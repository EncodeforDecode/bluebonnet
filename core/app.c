/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
#include <string.h>
#include "app.h"
#include "audio.h"
#include "console.h"
#include "feature.h"
#include "radio.h"
#include "ui.h"
#include "util.h"

app_t app;
const uint8_t app_light_secs[APP_LIGHT_STEPS] = { 0, 5, 15, 30, 60 };
uint32_t app_changed;

/* ---------------- settings: an append-only log in one flash sector ----------------
 * Only used when the codeplug lives in flash, i.e. after the Mac tool has claimed the
 * storage region; with the built-in codeplug nothing is ever written. */
#define SET_OFF   0x1F000u
typedef struct __attribute__((packed)) {
    uint16_t magic, zone, chan;
    uint8_t  night, muted, light, squelch;
    uint8_t  bright, scan_hang, watch_on, wx_alert;
    uint16_t watch_zone, watch_chan;
    uint8_t  gps_on, mdc_on, show_enc, tx;       /* tx: bit 0 transmit enabled, bits 2-1 time-out index, bit 3 speech not levelled,
                                                  * bit 4 speech levelled but not boosted, bit 5 busy lock OFF (0: the default, on) */
    uint16_t roam_site;
    uint8_t  accepted, p2_voice;                /* accepted: the disclaimer version the user accepted (DISCLAIMER_VERSION) */
    uint32_t crc;
} settings_t;
#define SET_SLOTS (HAL_STORE_SECTOR / sizeof(settings_t))
/* Every layout this record has had: each one adds fields at the end, and the newest comes first. Older
 * records are read (the fields they lack stay 0) and never written: the next save starts the sector afresh. */
static const struct { uint16_t magic, body; } set_versions[] = {
    { 0x534Bu, offsetof(settings_t, crc) },
    { 0x534Au, offsetof(settings_t, accepted) },
    { 0x5349u, offsetof(settings_t, roam_site) },
};
static uint32_t set_slot, save_at;

static void settings_load(void)
{
    settings_t s, last = { 0 };
    set_slot = 0;
    if (!cp_from_store()) return;
    for (unsigned v = 0; v < sizeof set_versions / sizeof set_versions[0] && !set_slot; v++) {
        uint32_t body = set_versions[v].body, size = body + 4, crc;
        for (uint32_t i = 0; i < HAL_STORE_SECTOR / size; i++) {
            memset(&s, 0, sizeof s);
            if (!hal_store_read(SET_OFF + i * size, &s, size)) break;
            memcpy(&crc, (const uint8_t *)&s + body, 4);
            if (s.magic != set_versions[v].magic || crc != crc32_update(0, &s, body)) break;
            memset((uint8_t *)&s + body, 0, sizeof s - body);
            last = s;
            set_slot = i + 1;
        }
        if (v && set_slot) set_slot = SET_SLOTS;
    }
    if (!set_slot) return;
    app.zone = last.zone;
    app.chan = last.chan;
    app.night = last.night;
    app.muted = last.muted;
    app.light = last.light % APP_LIGHT_STEPS;
    app.squelch = last.squelch <= 9 ? last.squelch : SQL_PER_CHANNEL;
    app.bright = last.bright % 5;
    app.scan_hang = last.scan_hang ? last.scan_hang : 2;
    app.watch_on = last.watch_on;
    app.watch_zone = last.watch_zone;
    app.watch_chan = last.watch_chan;
    app.wx_alert = last.wx_alert;
    app.gps_on = last.gps_on;
    app.mdc_on = last.mdc_on;
    app.show_enc = last.show_enc == 1;
    app.tx_enable = last.tx & 1;
    app.tx_tot = (last.tx >> 1) & 3;
    app.voice_raw = (last.tx >> 3) & 1;
    app.voice_soft = (last.tx >> 4) & 1;
    app.busy_lock = !((last.tx >> 5) & 1);
    app.roam_site = last.roam_site;
    app.accepted = last.accepted;
    app.p2_voice = last.p2_voice == 1;
}

static void settings_save(void)
{
    if (!cp_from_store()) return;
    settings_t s = { set_versions[0].magic, (uint16_t)app.zone, (uint16_t)app.chan, app.night, app.muted, app.light, app.squelch,
                     app.bright, app.scan_hang, app.watch_on, app.wx_alert, app.watch_zone, app.watch_chan,
                     app.gps_on, app.mdc_on, app.show_enc,
                     (uint8_t)((app.tx_enable ? 1 : 0) | (app.tx_tot & 3) << 1 | (app.voice_raw ? 8 : 0) | (app.voice_soft ? 16 : 0)
                               | (app.busy_lock ? 0 : 32)),
                     app.roam_site, app.accepted, app.p2_voice, 0 };
    s.crc = crc32_update(0, &s, offsetof(settings_t, crc));
    settings_t probe;
    bool blank = set_slot < SET_SLOTS && hal_store_read(SET_OFF + set_slot * sizeof s, &probe, sizeof probe);
    for (unsigned i = 0; blank && i < sizeof probe; i++) blank = ((const uint8_t *)&probe)[i] == 0xFF;
    if (!blank) {                                /* sector full, or the next slot holds something else */
        hal_store_erase(SET_OFF, HAL_STORE_SECTOR);
        set_slot = 0;
    }
    hal_store_write(SET_OFF + set_slot * sizeof s, &s, sizeof s);
    set_slot++;
}

void app_settings_changed(void)
{
    save_at = hal_millis() + 3000;
    if (!save_at) save_at = 1;
}

/* ---------------- selection ---------------- */
bool app_select(int zone, int chan)
{
    cp_zone_t z;
    cp_chan_t c;
    if (!cp_zone(zone, &z) || !cp_chan(&z, chan, &c)) return false;
    if (zone != app.zone) memset(app.scan_skip, 0, sizeof app.scan_skip);
    app.direct = false;
    app.zone = zone;
    app.chan = chan;
    app.zone_rec = z;
    app.chan_rec = c;
    radio_retune();
    app_changed |= CH_CHANNEL | CH_RX | CH_STATUS;
    app_settings_changed();
    return true;
}

bool app_tune_direct(uint32_t hz, uint8_t mod, uint16_t tone)
{
    cp_chan_t c, old_chan = app.chan_rec;
    cp_zone_t old_zone = app.zone_rec;
    bool old_direct = app.direct;
    memset(&c, 0, sizeof c);
    fmt_freq(c.name, hz);
    c.rx_hz = hz;
    c.rx_tone = tone;
    c.mod = mod;
    c.squelch = 3;
    app.direct = true;
    app.chan_rec = c;
    str_copy(app.zone_rec.name, "VFO", sizeof app.zone_rec.name);
    app_set_scan(false);
    radio_retune();
    if (!app.tune_ok) {                          /* not receivable: go back to where we were */
        app.chan_rec = old_chan;
        app.zone_rec = old_zone;
        app.direct = old_direct;
        radio_retune();
        app_changed |= CH_CHANNEL | CH_RX | CH_STATUS;
        return false;
    }
    app_changed |= CH_CHANNEL | CH_RX | CH_STATUS;
    return true;
}

void app_step_channel(int dir)
{
    if (app.direct) {                            /* direct mode: the rocker steps the frequency */
        uint32_t hz = app.chan_rec.rx_hz, s = app.step_hz ? app.step_hz : 12500;
        if (s == 8333) {                         /* thirds of 25 kHz */
            uint32_t n = (uint32_t)(((uint64_t)hz * 3 + 12500) / 25000);
            n = dir > 0 ? n + 1 : n - 1;
            hz = (uint32_t)(((uint64_t)n * 25000 + 1) / 3);
        } else {
            uint32_t n = (hz + s / 2) / s;
            hz = (dir > 0 ? n + 1 : n - 1) * s;
        }
        app_tune_direct(hz, app.chan_rec.mod, app.chan_rec.rx_tone);
        return;
    }
    int n = app.zone_rec.count;
    app_select(app.zone, (app.chan + dir + n) % n);
}

void app_notice(const char *text, uint32_t ms)
{
    str_copy(app.notice, text, sizeof app.notice);
    app.notice_until = hal_millis() + ms;
    app_changed |= CH_NOTICE;
}

void app_set_scan(bool on)
{
    if (on == app.scanning) return;
    app.scanning = on;
    audio_play(on ? SND_SCAN_ON : SND_SCAN_OFF);
    app_changed |= CH_STATUS;
}

void app_set_monitor(bool on)
{
    if (on == app.monitor) return;
    app.monitor = on;
    app_changed |= CH_STATUS;
}

void app_reload_codeplug(void)
{
    cp_load();
    settings_load();
    if (!app_select(app.zone, app.chan)) app_select(0, 0);
    app_changed = CH_ALL | CH_THEME;             /* CH_THEME makes the framework redraw the whole screen */
}

/* ---------------- main loop ---------------- */
void app_init(void)
{
    memset(&app, 0, sizeof app);
    app.rssi = -130;
    app.light = 4;                   /* 60 s */
    app.squelch = SQL_PER_CHANNEL;
    app.bright = 4;
    app.scan_hang = 2;
    app.busy_lock = true;
    app.step_hz = 12500;
    cp_load();
    settings_load();
    audio_set_muted(app.muted);
    if (!app_select(app.zone, app.chan)) app_select(0, 0);
    save_at = 0;
    ui_init();
    for (int i = 0; i < n_features; i++) if (features[i]->init) features[i]->init();
    audio_play(SND_STARTUP);
    console_printf("\r\n# %s %s on %s, codeplug: %s\r\n", FW_ID, FW_VERSION, hal_name(),
                   cp_from_store() ? "flash" : "built-in");
}

void app_run_once(void)
{
    uint32_t now = hal_millis();
    console_poll();
    input_poll(ui_key);
    radio_poll();
    for (int i = 0; i < n_features; i++) if (features[i]->tick) features[i]->tick();
    audio_poll();
    if (app.notice[0] && (int32_t)(now - app.notice_until) >= 0) {
        app.notice[0] = 0;
        app_changed |= CH_NOTICE;
    }
    if (save_at && (int32_t)(now - save_at) >= 0) {
        save_at = 0;
        settings_save();
    }
    ui_tick();
    hal_idle();
}
