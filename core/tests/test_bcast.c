/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Host test for the broadcast receiver logic (core/bcast.c): band table, step raster, keypad entry,
 * presets, seek bookkeeping and the hold on the main receiver, against a fake chip.
 *
 *   cc -std=gnu11 -Wall -Wextra -Icore core/tests/test_bcast.c core/bcast.c core/util.c -o /tmp/test_bcast
 *   /tmp/test_bcast
 *
 * Exit status 0 and a last line "ok ..." mean every check passed.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "bcast.h"
#include "console.h"
#include "radio.h"

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL line %d: %s\n", __LINE__, #cond); } } while (0)

/* ---------------- the world around bcast.c ---------------- */
app_t app;
uint32_t app_changed;
static uint32_t now_ms = 1000;
uint32_t hal_millis(void) { return now_ms; }
static char last_reply[512];
void console_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(last_reply, sizeof last_reply, fmt, ap);
    va_end(ap);
}

/* main receiver */
static int away = RADIO_HOME, n_sample_begin, n_retune, n_visit_end;
int  radio_away(void) { return away; }
bool radio_sample_begin(const cp_chan_t *c) { (void)c; n_sample_begin++; away = RADIO_SAMPLING; return true; }
void radio_retune(void) { n_retune++; away = RADIO_HOME; }
void radio_visit_end(void) { n_visit_end++; away = RADIO_HOME; }

/* fake chip: tunes in 60 ms; a seek runs until the test says where it stopped */
static bool chip_on, chip_seeking;
static int chip_mode, n_power_on, n_power_off, n_tune, n_status, chip_seek_dir, chip_volume;
static uint32_t chip_hz, chip_ready_at, seek_lo, seek_hi, seek_step;
void hal_bcast_power(bool on) { chip_on = on; if (on) n_power_on++; else n_power_off++; }
bool hal_bcast_tune(uint32_t hz, int mode) { n_tune++; chip_hz = hz; chip_mode = mode; chip_seeking = false; chip_ready_at = now_ms + 60; return true; }
bool hal_bcast_seek(int dir, uint32_t lo, uint32_t hi, uint32_t step)
{
    chip_seeking = true; chip_seek_dir = dir; seek_lo = lo; seek_hi = hi; seek_step = step;
    return true;
}
void hal_bcast_seek_stop(void) { chip_seeking = false; }
int hal_bcast_state(uint32_t *hz)
{
    *hz = chip_hz;
    if (!chip_on) return BCAST_OFF;
    if (chip_seeking) return BCAST_SEEKING;
    return (int32_t)(now_ms - chip_ready_at) < 0 ? BCAST_BUSY : BCAST_READY;
}
bool hal_bcast_status(int *rssi, int *snr, bool *valid, bool *stereo)
{
    n_status++;
    *rssi = 40; *snr = 20; *valid = true; *stereo = chip_mode == BCAST_FM;
    return true;
}
void hal_bcast_volume(int vol) { chip_volume = vol; }
const char *hal_bcast_fault(void) { return ""; }

static void run(uint32_t ms)                    /* main-loop passes, one per millisecond */
{
    while (ms--) { now_ms++; feat_bcast.tick(); }
}

static int band_named(const char *name)
{
    for (int i = 0; i < bcast_n_bands; i++) if (!strcmp(bcast_bands[i].name, name)) return i;
    return -1;
}

/* ---------------- tests ---------------- */
static void test_table(void)
{
    CHECK(bcast_n_bands == 9);
    CHECK(band_named("fm") == 0 && bcast_bands[0].mode == BCAST_FM);
    for (int i = 0; i < bcast_n_bands; i++) {
        const bcast_band_t *b = &bcast_bands[i];
        CHECK(b->lo < b->hi && b->start >= b->lo && b->start <= b->hi && b->step);
        CHECK(i == 0 ? b->lo == 87500 && b->hi == 108000 : b->mode == BCAST_AM && b->lo >= 149 && b->hi <= 26100);
    }
    CHECK(bcast_bands[band_named("mw")].lo == 530 && bcast_bands[band_named("mw")].hi == 1710);
}

static void test_start_stop(void)
{
    app.tune_ok = true;
    app.bars = 3;
    CHECK(!bcast.on);
    bcast_start();
    CHECK(bcast.on && chip_on && n_power_on == 1 && n_tune == 1);
    CHECK(chip_hz == 87500000u && chip_mode == BCAST_FM && chip_volume == 63);
    CHECK(n_sample_begin == 1 && away == RADIO_SAMPLING);       /* main receiver held, its audio closed by the retune */
    CHECK(app.bars == 0 && app.tune_ok);                         /* and no "out of range" look on the other screens */
    bcast_start();                                               /* showing the screen again (theme change) is harmless */
    CHECK(n_power_on == 1 && n_tune == 1);
    run(30);
    CHECK(bcast.state == BCAST_BUSY);
    run(100);
    CHECK(bcast.state == BCAST_READY && bcast.valid && bcast.rssi == 40 && bcast.snr == 20 && bcast.stereo);

    /* the dual watch ends a sample of its own: the hold comes back on the next pass */
    away = RADIO_HOME;
    run(1);
    CHECK(n_sample_begin == 2 && away == RADIO_SAMPLING);
    /* ...or finds a signal and starts a visit: ended at once, hold back */
    away = RADIO_VISITING;
    run(1);
    CHECK(n_visit_end == 1 && n_sample_begin == 3 && away == RADIO_SAMPLING);
    /* an untunable channel needs no hold and must not be retuned on every pass */
    away = RADIO_HOME;
    app.tune_ok = false;
    run(50);
    CHECK(n_sample_begin == 3);
    app.tune_ok = true;
    run(1);

    int retunes = n_retune;
    bcast_stop();
    CHECK(!bcast.on && !chip_on && n_power_off == 1 && n_retune == retunes + 1 && away == RADIO_HOME);
    CHECK(app_changed & CH_RX);
    bcast_stop();
    CHECK(n_power_off == 1);
    run(5);
    CHECK(bcast.state == BCAST_OFF && away == RADIO_HOME);       /* no hold while it is off */
}

static void test_status_cadence(void)
{
    bcast_start();
    run(100);
    n_status = 0;
    run(2000);                                  /* often just after tuning... */
    CHECK(n_status >= 5 && n_status <= 9);
    run(2000);
    n_status = 0;
    run(10000);                                 /* ...then rarely: bus traffic can tick in the audio */
    CHECK(n_status >= 4 && n_status <= 6);
}

static void test_raster(void)
{
    bcast_set_band(band_named("fm"));
    CHECK(bcast_step_khz() == 100);
    CHECK(bcast_tune(87500));
    bcast_step(-1); CHECK(bcast.khz == 108000);                 /* wraps */
    bcast_step(1);  CHECK(bcast.khz == 87500);
    bcast_step(1);  CHECK(bcast.khz == 87600);
    CHECK(bcast_toggle_step() && bcast_step_khz() == 200);      /* US channels: the odd tenths */
    CHECK(bcast_tune(101000));
    bcast_step(1);  CHECK(bcast.khz == 101100);
    bcast_step(1);  CHECK(bcast.khz == 101300);
    bcast_step(-1); bcast_step(-1); CHECK(bcast.khz == 100900);
    CHECK(bcast_tune(107900));
    bcast_step(1);  CHECK(bcast.khz == 87500);
    bcast_step(-1); CHECK(bcast.khz == 107900);
    CHECK(bcast_toggle_step() && bcast_step_khz() == 100);

    bcast_set_band(band_named("mw"));
    CHECK(bcast.khz == 530 && chip_mode == BCAST_AM && chip_hz == 530000u);
    bcast_step(-1); CHECK(bcast.khz == 1710);
    bcast_step(1);  CHECK(bcast.khz == 530);
    CHECK(bcast_tune(1015));                                    /* off the raster: the next step lands on it */
    bcast_step(1);  CHECK(bcast.khz == 1020);
    CHECK(bcast_tune(1015));
    bcast_step(-1); CHECK(bcast.khz == 1010);
    CHECK(bcast_toggle_step() && bcast_step_khz() == 9);        /* 9 kHz channels */
    CHECK(bcast_tune(530));
    bcast_step(1);  CHECK(bcast.khz == 531);
    bcast_step(-1); CHECK(bcast.khz == 1710);                   /* 190 * 9 */
    bcast_step(1);  CHECK(bcast.khz == 531);
    bcast_toggle_step();

    bcast_set_band(band_named("wwv"));
    CHECK(bcast.khz == 10000 && !bcast_toggle_step());
    bcast_step(1);  CHECK(bcast.khz == 15000);
    bcast_step(1);  CHECK(bcast.khz == 5000);
    bcast_step(-1); CHECK(bcast.khz == 15000);
    bcast_seek(-1); CHECK(bcast.khz == 10000 && !chip_seeking); /* spot frequencies: a seek is a step */

    bcast_set_band(band_named("31m"));
    CHECK(bcast.khz == 9400 && bcast_step_khz() == 5);
    bcast_step(-1); CHECK(bcast.khz == 9900);
    bcast_set_band(band_named("mw"));
    CHECK(bcast.khz == 531);                                    /* each band remembers where it was left */
    bcast_set_band(bcast_n_bands);                              /* past the end: round to the first */
    CHECK(bcast.band == 0);
    bcast_set_band(-1);
    CHECK(bcast.band == bcast_n_bands - 1);
}

static void test_entry(void)
{
    bcast_set_band(band_named("fm"));
    CHECK(bcast_enter("981") && bcast.khz == 98100);
    CHECK(bcast_enter("1011") && bcast.khz == 101100 && chip_hz == 101100000u);
    CHECK(bcast_enter("98") && bcast.khz == 98000);
    CHECK(bcast_enter("875") && bcast.khz == 87500);
    CHECK(bcast_enter("1080") && bcast.khz == 108000);
    CHECK(!bcast_enter("1081") && !bcast_enter("87") && !bcast_enter("874") && !bcast_enter("") && !bcast_enter("123456"));
    CHECK(bcast.khz == 108000 && bcast.band == band_named("fm"));       /* a refused entry changes nothing */

    bcast_set_band(band_named("mw"));
    CHECK(bcast_enter("1010") && bcast.khz == 1010 && bcast.band == band_named("mw"));
    CHECK(bcast_enter("9580") && bcast.band == band_named("31m") && chip_mode == BCAST_AM);
    CHECK(bcast_enter("10000") && bcast.band == band_named("wwv"));
    CHECK(bcast_enter("6070") && bcast.band == band_named("49m"));      /* inside 5-15 MHz but not a WWV frequency */
    CHECK(bcast_enter("6500") && bcast.band == band_named("sw"));       /* in no named band: general coverage */
    CHECK(bcast_enter("6070") && bcast.band == band_named("sw"));       /* stays where it fits */
    CHECK(!bcast_enter("400") && !bcast_enter("30000") && !bcast_enter("2000"));
    CHECK(bcast_tune(98100) && bcast.band == band_named("fm") && chip_mode == BCAST_FM);
}

static void test_presets(void)
{
    char reply_has[32];
    bcast_tune(98100);
    CHECK(bcast.preset == -1 && bcast_preset_next() == 0);
    CHECK(strstr(bcast.note, "NO PRESETS"));
    CHECK(bcast_preset_store() == 1 && bcast.preset == 0 && !strcmp(bcast.note, "STORED P1"));
    CHECK(bcast_preset_store() == 1);                           /* same frequency: same slot */
    bcast_tune(1010);
    CHECK(bcast.preset == -1 && bcast_preset_store() == 2);
    bcast_tune(10000);
    CHECK(bcast_preset_store() == 3);
    CHECK(bcast_preset_next() == 1 && bcast.khz == 98100 && bcast.band == band_named("fm") && bcast.preset == 0);
    CHECK(bcast_preset_next() == 2 && bcast.khz == 1010 && bcast.band == band_named("mw"));
    CHECK(bcast_preset_next() == 3 && bcast.khz == 10000 && bcast.band == band_named("wwv"));
    CHECK(bcast_preset_next() == 1);
    bcast_step(1);
    CHECK(bcast.preset == -1);
    bcast_step(-1);
    CHECK(bcast.preset == 0);
    for (uint32_t f = 88100; f <= 88500; f += 200) { bcast_tune(f); bcast_preset_store(); }   /* slots 4, 5, 6 */
    bcast_tune(90100); CHECK(bcast_preset_store() == 1);        /* full: the oldest slots go first */
    bcast_tune(90300); CHECK(bcast_preset_store() == 2);
    feat_bcast.console((char[]){ "bcast" });
    snprintf(reply_has, sizeof reply_has, "presets=90100,90300,10000");
    CHECK(strstr(last_reply, reply_has));
    run(2500);
    CHECK(!bcast.note[0]);                                      /* notes go away by themselves */
}

static void test_seek(void)
{
    bcast_set_band(band_named("fm"));
    bcast_tune(98100);
    run(200);
    CHECK(bcast.state == BCAST_READY && bcast.valid);
    bcast_seek(1);
    CHECK(chip_seeking && chip_seek_dir == 1 && seek_lo == 87500000u && seek_hi == 108000000u && seek_step == 100000u);
    CHECK(bcast.seek_dir == 1 && !bcast.valid && bcast.rssi == 0);
    chip_hz = 99300000u;                        /* the chip is moving */
    run(10);
    CHECK(bcast.state == BCAST_SEEKING && bcast.khz == 99300 && bcast.seek_dir == 1);
    chip_hz = 101100000u;                       /* and stops on a station */
    chip_seeking = false;
    run(10);
    CHECK(bcast.state == BCAST_READY && bcast.khz == 101100 && bcast.seek_dir == 0 && bcast.valid && !bcast.note[0]);

    bcast_seek(-1);
    CHECK(chip_seek_dir == -1 && bcast.seek_dir == -1);
    run(5);
    chip_hz = 100500000u;
    run(5);
    bcast_seek_stop();                          /* a key press: stay where it has got to */
    CHECK(!chip_seeking);
    run(5);
    CHECK(bcast.seek_dir == 0 && bcast.khz == 100500 && bcast.state == BCAST_READY && !bcast.note[0]);

    bcast_seek(1);                              /* all the way round without finding anything */
    run(5);
    chip_seeking = false;
    run(5);
    CHECK(bcast.seek_dir == 0 && !strcmp(bcast.note, "NO OTHER STATION"));

    bcast_seek(1);                              /* tuning by hand ends a seek */
    run(5);
    bcast_step(1);
    CHECK(!chip_seeking && bcast.seek_dir == 0 && bcast.khz == 100600);
    run(100);
    CHECK(bcast.state == BCAST_READY);

    bcast_toggle_step();                        /* the seek uses the step in force */
    bcast_seek(1);
    CHECK(seek_step == 200000u);
    bcast_seek_stop();
    bcast_toggle_step();
    run(5);
}

static void test_console(void)
{
    char line[40];
    CHECK(!feat_bcast.console(strcpy(line, "bcastx")) && !feat_bcast.console(strcpy(line, "bc")));
    CHECK(feat_bcast.console(strcpy(line, "bcast band 41m")) && bcast.band == band_named("41m") && !strncmp(last_reply, "ok ", 3));
    CHECK(feat_bcast.console(strcpy(line, "bcast band nope")) && !strncmp(last_reply, "err ", 4));
    CHECK(feat_bcast.console(strcpy(line, "bcast tune 101100")) && bcast.khz == 101100 && strstr(last_reply, "freq=101.1 "));
    CHECK(feat_bcast.console(strcpy(line, "bcast tune 99")) && !strncmp(last_reply, "err ", 4) && bcast.khz == 101100);
    CHECK(feat_bcast.console(strcpy(line, "bcast off")) && !bcast.on && strstr(last_reply, "on=0"));
}

int main(void)
{
    test_table();
    test_start_stop();
    test_status_cadence();
    test_raster();
    test_entry();
    test_presets();
    test_seek();
    test_console();
    if (failures) { printf("%d of %d checks FAILED\n", failures, checks); return 1; }
    printf("ok %d checks\n", checks);
    return 0;
}
