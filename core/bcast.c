/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Broadcast receiver: bands, tuning, seek and presets for the second receiver chip.
 *
 * The chip has its own audio output, so while it plays the main receiver has to stay quiet. radio.c
 * already has a state for "the receiver is busy elsewhere, leave the squelch alone": a sample
 * (radio_sample_begin), during which radio_poll() stands still with the audio closed. This feature
 * starts one on the selected channel and simply never polls or ends it; the scan and the monitor
 * key wait with it and carry on afterwards. Whatever takes the receiver back meanwhile (the dual
 * watch ending a sample of its own, a console "tune") is noticed on the next pass and the hold is
 * put back; a dual watch visit is ended at once. That is why this feature must come after
 * feat_watch in core/features.c. bcast_stop() ends the hold with radio_retune().
 *
 * Frequencies are in kHz throughout (FM 87 500 - 108 000). Presets live in RAM only. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bcast.h"
#include "console.h"
#include "radio.h"
#include "util.h"

/* The shortwave limits are the ITU broadcast allocations rounded to what stations actually use.
 * WWV: 5, 10 and 15 MHz (Fort Collins; WWVH shares them) - the step makes the rocker hop between them. */
const bcast_band_t bcast_bands[] = {
    { "fm",  "FM BROADCAST", BCAST_FM, 87500, 108000, 87500,  100, 200 },   /* 200 kHz = US channels (odd tenths) */
    { "mw",  "MEDIUM WAVE",  BCAST_AM,   530,   1710,   530,   10,   9 },   /* 9 kHz = outside the Americas */
    { "49m", "SW 49 m",      BCAST_AM,  5900,   6200,  5900,    5,   1 },
    { "41m", "SW 41 m",      BCAST_AM,  7200,   7450,  7200,    5,   1 },
    { "31m", "SW 31 m",      BCAST_AM,  9400,   9900,  9400,    5,   1 },
    { "25m", "SW 25 m",      BCAST_AM, 11600,  12100, 11600,    5,   1 },
    { "19m", "SW 19 m",      BCAST_AM, 15100,  15830, 15100,    5,   1 },
    { "wwv", "WWV TIME",     BCAST_AM,  5000,  15000, 10000, 5000,   0 },
    { "sw",  "SHORTWAVE",    BCAST_AM,  2300,  26100,  2300,    5,   1 },   /* everything: where a typed frequency lands */
};
const int bcast_n_bands = (int)(sizeof bcast_bands / sizeof bcast_bands[0]);
#define NBANDS (int)(sizeof bcast_bands / sizeof bcast_bands[0])

#define FAST_POLL_MS 300        /* signal figures just after tuning... */
#define SLOW_POLL_MS 2000       /* ...and once things are steady: talking to the chip can tick in its audio */
#define FAST_FOR_MS  3000

bcast_t bcast = { .preset = -1 };
uint32_t bcast_changed;

static uint32_t last_khz[NBANDS];               /* where each band was left; 0 = never used */
static uint32_t preset_khz[BCAST_PRESETS];      /* 0 = empty */
static uint16_t alt_mask;                       /* bands using their second step */
static uint8_t  preset_next;                    /* slot the next store goes to once all are full */
static uint32_t next_status, fast_until, seek_from;
static bool status_stale;                       /* the status row still shows the main receiver as it was */

#define BAND (&bcast_bands[bcast.band])

/* ---------------- helpers ---------------- */
void bcast_format(char *out, int size, uint32_t khz, int mode)
{
    if (mode == BCAST_FM) snprintf(out, (size_t)size, "%lu.%lu", (unsigned long)(khz / 1000), (unsigned long)(khz % 1000 / 100));
    else snprintf(out, (size_t)size, "%lu", (unsigned long)khz);
}

void bcast_note(const char *text)
{
    str_copy(bcast.note, text, sizeof bcast.note);
    bcast.note_until = hal_millis() + 2000;
    bcast_changed |= BC_NOTE;
}

uint32_t bcast_step_khz(void)
{
    return (alt_mask & 1u << bcast.band) && BAND->alt_step ? BAND->alt_step : BAND->step;
}

/* The next frequency on the step raster in dir, wrapping at the band edges. The raster starts at 0
 * except for the US FM channels, which are the odd tenths (87.9, 88.1 ...). */
static uint32_t raster(const bcast_band_t *b, uint32_t step, uint32_t khz, int dir)
{
    uint32_t origin = b->mode == BCAST_FM && step == 200 ? 100 : 0;
    uint32_t first = (b->lo - origin + step - 1) / step * step + origin;
    uint32_t last = (b->hi - origin) / step * step + origin;
    if (khz < b->lo) khz = b->lo;
    if (khz > b->hi) khz = b->hi;
    if (dir > 0) khz = ((khz - origin) / step + 1) * step + origin;
    else khz = ((khz - origin + step - 1) / step - 1) * step + origin;
    if (khz > last) return first;
    if (khz < first) return last;
    return khz;
}

static void find_preset(void)
{
    bcast.preset = -1;
    for (int i = 0; i < BCAST_PRESETS; i++) if (preset_khz[i] == bcast.khz) bcast.preset = (int8_t)i;
}

/* Keep the main receiver silent while this one plays (see the top of the file). Starting the
 * sample retunes it, which closes its audio through hal_radio_audio(false). An untunable channel
 * needs no hold: nothing opens the audio on one. */
static void hold_main_receiver(void)
{
    if (radio_away() == RADIO_SAMPLING) return;
    if (radio_away() == RADIO_VISITING) radio_visit_end();
    if (app.tune_ok) radio_sample_begin(&app.chan_rec);
    app.bars = 0;                                        /* nothing is being received on it now */
    status_stale = true;
}

static void go(uint32_t khz)
{
    if (bcast.seek_dir) { bcast.seek_dir = 0; hal_bcast_seek_stop(); }
    bcast.khz = khz;
    last_khz[bcast.band] = khz;
    find_preset();
    bcast.valid = bcast.stereo = false;
    bcast.rssi = bcast.snr = 0;
    bcast_changed |= BC_FREQ | BC_SIGNAL;
    if (bcast.on) hal_bcast_tune(khz * 1000u, BAND->mode);
}

/* A band of spot frequencies (WWV) holds only those, not everything between them. */
static bool in_band(const bcast_band_t *b, uint32_t khz)
{
    return khz >= b->lo && khz <= b->hi && (b->step < 1000 || (khz - b->lo) % b->step == 0);
}

/* ---------------- control ---------------- */
void bcast_start(void)
{
    if (bcast.on) return;
    bcast.on = true;
    bcast.state = BCAST_BUSY;
    hold_main_receiver();
    hal_bcast_power(true);
    hal_bcast_volume(63);
    go(last_khz[bcast.band] ? last_khz[bcast.band] : BAND->start);
    bcast_changed |= BC_STATE | BC_BAND;
}

void bcast_stop(void)
{
    if (!bcast.on) return;
    bcast.on = false;
    bcast.seek_dir = 0;
    hal_bcast_power(false);
    radio_retune();                                      /* the main receiver again, on app.chan_rec */
    app_changed |= CH_CHANNEL | CH_RX | CH_STATUS;
    bcast_changed |= BC_STATE;
}

void bcast_set_band(int band)
{
    bcast.band = (uint8_t)((band % NBANDS + NBANDS) % NBANDS);
    bcast_changed |= BC_BAND;
    go(last_khz[bcast.band] ? last_khz[bcast.band] : BAND->start);
}

void bcast_step(int dir)
{
    go(raster(BAND, bcast_step_khz(), bcast.khz, dir));
}

bool bcast_tune(uint32_t khz)
{
    int band = -1;
    if (in_band(BAND, khz)) band = bcast.band;                       /* stay in the band if it fits */
    for (int i = 0; band < 0 && i < NBANDS; i++) if (in_band(&bcast_bands[i], khz)) band = i;
    if (band < 0) return false;
    if (band != bcast.band) { bcast.band = (uint8_t)band; bcast_changed |= BC_BAND; }
    go(khz);
    return true;
}

bool bcast_enter(const char *digits)
{
    size_t n = strlen(digits);
    uint32_t v = (uint32_t)strtoul(digits, 0, 10);
    if (!n || n > 5) return false;
    /* FM is typed in tenths of a MHz without the point ("981", "1011"); two digits are whole MHz */
    if (BAND->mode == BCAST_FM) return bcast_tune(n <= 2 ? v * 1000u : v * 100u);
    return bcast_tune(v);
}

void bcast_seek(int dir)
{
    uint32_t step = bcast_step_khz();
    if (!bcast.on) return;
    if (step >= 1000) { bcast_step(dir); return; }       /* spot frequencies: the next one is the seek */
    if (bcast.seek_dir) hal_bcast_seek_stop();
    seek_from = bcast.khz;
    if (hal_bcast_seek(dir, BAND->lo * 1000u, BAND->hi * 1000u, step * 1000u)) {
        bcast.seek_dir = (int8_t)(dir > 0 ? 1 : -1);
        bcast.valid = bcast.stereo = false;              /* no figures until it stops somewhere */
        bcast.rssi = bcast.snr = 0;
        bcast_changed |= BC_STATE | BC_SIGNAL;
    }
}

void bcast_seek_stop(void)
{
    if (!bcast.seek_dir) return;
    hal_bcast_seek_stop();                               /* the tick sees the state change and tidies up */
}

bool bcast_toggle_step(void)
{
    if (!BAND->alt_step) return false;
    alt_mask ^= (uint16_t)(1u << bcast.band);
    bcast_changed |= BC_BAND;
    return true;
}

int bcast_preset_store(void)
{
    char text[sizeof bcast.note];
    int slot = bcast.preset;
    for (int i = 0; slot < 0 && i < BCAST_PRESETS; i++) if (!preset_khz[i]) slot = i;
    if (slot < 0) {                                      /* all in use: replace them in turn */
        slot = preset_next;
        preset_next = (uint8_t)((preset_next + 1) % BCAST_PRESETS);
    }
    preset_khz[slot] = bcast.khz;
    bcast.preset = (int8_t)slot;
    snprintf(text, sizeof text, "STORED P%d", slot + 1);
    bcast_note(text);
    bcast_changed |= BC_FREQ;
    return slot + 1;
}

int bcast_preset_next(void)
{
    for (int i = 1; i <= BCAST_PRESETS; i++) {
        int slot = (bcast.preset + i + BCAST_PRESETS) % BCAST_PRESETS;
        if (preset_khz[slot] && bcast_tune(preset_khz[slot])) return slot + 1;
    }
    bcast_note("NO PRESETS: HOLD SIDE 2");
    return 0;
}

/* ---------------- main loop ---------------- */
static void tick(void)
{
    uint32_t hz = 0, now = hal_millis();
    int state = hal_bcast_state(&hz);                    /* every pass: this is what moves the chip driver along */
    if (bcast.note[0] && (int32_t)(now - bcast.note_until) >= 0) { bcast.note[0] = 0; bcast_changed |= BC_NOTE; }
    if (!bcast.on) { bcast.state = (uint8_t)state; return; }
    hold_main_receiver();
    /* Said here and not in bcast_start(): the screen starts us from its enter(), and the framework
     * forgets every change flag raised while a screen is being entered. */
    if (status_stale) { status_stale = false; app_changed |= CH_RX | CH_STATUS; }

    if (state != bcast.state) {
        bool was_seeking = bcast.seek_dir != 0;
        bcast.state = (uint8_t)state;
        bcast_changed |= BC_STATE;
        if (state == BCAST_READY) {
            next_status = now;                           /* fresh figures at once, then often for a while */
            fast_until = now + FAST_FOR_MS;
        }
        if (state != BCAST_SEEKING && was_seeking) {
            bcast.seek_dir = 0;
            if (state == BCAST_READY && hz / 1000u == seek_from) bcast_note("NO OTHER STATION");
        }
        if (state == BCAST_FAULT) { bcast.valid = bcast.stereo = false; bcast.rssi = bcast.snr = 0; bcast_changed |= BC_SIGNAL; }
    }
    /* a seek moves the chip by itself: follow it */
    if ((state == BCAST_SEEKING || (state == BCAST_READY && hz)) && hz / 1000u != bcast.khz) {
        bcast.khz = hz / 1000u;
        last_khz[bcast.band] = bcast.khz;
        find_preset();
        bcast_changed |= BC_FREQ;
    }
    if (state == BCAST_READY && (int32_t)(now - next_status) >= 0) {
        int rssi = 0, snr = 0;
        bool valid = false, stereo = false;
        next_status = now + ((int32_t)(now - fast_until) < 0 ? FAST_POLL_MS : SLOW_POLL_MS);
        if (hal_bcast_status(&rssi, &snr, &valid, &stereo)) {
            if (rssi < 0) rssi = 0;
            if (snr < 0) snr = 0;
            if (rssi != bcast.rssi || snr != bcast.snr || valid != bcast.valid || stereo != bcast.stereo) bcast_changed |= BC_SIGNAL;
            bcast.rssi = (uint8_t)(rssi > 127 ? 127 : rssi);
            bcast.snr = (uint8_t)(snr > 127 ? 127 : snr);
            bcast.valid = valid;
            bcast.stereo = stereo;
        }
    }
}

/* bcast | bcast on | off | band <name or number> | tune <kHz> | enter <digits> | up | down |
 * seek up | seek down | seek stop | step | store | preset | vol <0-63> */
static bool console(char *line)
{
    static const char *const state_name[] = { "off", "busy", "ready", "seeking", "fault" };
    const char *a = line + 5;
    char f[12];
    if (strncmp(line, "bcast", 5) || (line[5] && line[5] != ' ')) return false;
    while (*a == ' ') a++;
    if (!strcmp(a, "on")) bcast_start();
    else if (!strcmp(a, "off")) bcast_stop();
    else if (!strncmp(a, "band ", 5)) {
        int band = -1;
        for (int i = 0; i < NBANDS; i++) if (!strcmp(a + 5, bcast_bands[i].name)) band = i;
        if (band < 0 && a[5] >= '0' && a[5] <= '9') band = atoi(a + 5);
        if (band < 0 || band >= NBANDS) { console_printf("err band: fm mw 49m 41m 31m 25m 19m wwv sw\r\n"); return true; }
        bcast_set_band(band);
    } else if (!strncmp(a, "tune ", 5)) {
        if (!bcast_tune((uint32_t)strtoul(a + 5, 0, 10))) { console_printf("err out of range (kHz)\r\n"); return true; }
    } else if (!strncmp(a, "enter ", 6)) {
        if (!bcast_enter(a + 6)) { console_printf("err out of range\r\n"); return true; }
    } else if (!strcmp(a, "up")) bcast_step(1);
    else if (!strcmp(a, "down")) bcast_step(-1);
    else if (!strcmp(a, "seek up")) bcast_seek(1);
    else if (!strcmp(a, "seek down")) bcast_seek(-1);
    else if (!strcmp(a, "seek stop")) bcast_seek_stop();
    else if (!strcmp(a, "step")) bcast_toggle_step();
    else if (!strcmp(a, "store")) bcast_preset_store();
    else if (!strcmp(a, "preset")) bcast_preset_next();
    else if (!strncmp(a, "vol ", 4)) hal_bcast_volume(atoi(a + 4));
    else if (*a) { console_printf("err bcast [on|off|band <b>|tune <kHz>|enter <digits>|up|down|seek up|seek down|seek stop|step|store|preset|vol <n>]\r\n"); return true; }
    bcast_format(f, sizeof f, bcast.khz, BAND->mode);
    console_printf("ok on=%d state=%s band=%s freq=%s khz=%lu step=%lu rssi=%d snr=%d valid=%d stereo=%d seek=%d preset=%d "
                   "presets=%lu,%lu,%lu,%lu,%lu,%lu main_rx_held=%d\r\n",
                   bcast.on, state_name[bcast.state % 5], BAND->name, f, (unsigned long)bcast.khz, (unsigned long)bcast_step_khz(),
                   bcast.rssi, bcast.snr, bcast.valid, bcast.stereo, bcast.seek_dir, bcast.preset + 1,
                   (unsigned long)preset_khz[0], (unsigned long)preset_khz[1], (unsigned long)preset_khz[2],
                   (unsigned long)preset_khz[3], (unsigned long)preset_khz[4], (unsigned long)preset_khz[5],
                   bcast.on && !app.rx_open && (radio_away() == RADIO_SAMPLING || !app.tune_ok));
    return true;
}

const feature_t feat_bcast = { "bcast", 0, tick, console };
