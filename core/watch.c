/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Dual watch: while the selected channel is idle, look at a second channel now and then and move
 * there for as long as someone is talking on it.
 *
 * Every WATCH_PERIOD_MS, and only when radio_quiet() says nothing is being heard (squelch closed,
 * monitor off, the scan hang time after the last signal over), the receiver is tuned to the watch
 * channel, given the settle time and read. That costs about 140 ms away plus the 120 ms settle on
 * the way back, during which the selected channel is deaf, which is why it is not done more often.
 * A signal turns the sample into a visit: the watch channel becomes app.chan_rec (app.zone and
 * app.chan still name the selected channel), the audio opens, and the radio goes back once the
 * channel has been quiet for the scan hang time. Changing channel in any way ends the visit there
 * and then, as does the rocker on a screen where it does not change channel.
 *
 * It works during a scan too: the scan is idle whenever it is stepping, a sample fits between two
 * steps, and a visit pauses the scan just as a busy scan channel would.
 *
 * The antenna relay is mechanical. If the watch channel needs the other relay position than the
 * selected channel, nothing is sampled at all: clicking a relay every 1.5 s would wear it out. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "console.h"
#include "bcast.h"
#include "feature.h"
#include "p25mon.h"
#include "radio.h"
#include "ui.h"
#include "util.h"

#define WATCH_PERIOD_MS  1500   /* between samples, start to start */
#define WATCH_RETRY_MS   50     /* a sample is due but the radio is busy: ask again this soon */
#define WATCH_CANCEL_MS  10000  /* after the user leaves a visit, leave that conversation alone this long */

static enum { W_IDLE, W_SAMPLE, W_VISIT } state;
static uint32_t next_sample;
static bool other_band;         /* the "OTHER BAND" notice has been shown for this pairing */
static uint16_t n_samples, n_hits;

static bool watch_chan(cp_chan_t *c)
{
    cp_zone_t z;
    return cp_zone(app.watch_zone, &z) && cp_chan(&z, app.watch_chan, c);
}

static void show(void)
{
    char text[sizeof app.notice];
    snprintf(text, sizeof text, "WATCH: %s", app.chan_rec.name);
    app_notice(text, 60000);                    /* cleared when the visit ends */
}

static void unshow(void)
{
    if (!strncmp(app.notice, "WATCH: ", 7)) app_notice("", 0);
}

static void tick(void)
{
    uint32_t now = hal_millis();
    cp_chan_t c;

    if (state == W_SAMPLE) {
        if (radio_away() != RADIO_SAMPLING) { state = W_IDLE; return; }     /* the channel was changed meanwhile */
        int r = radio_sample_poll();
        if (r == SAMPLE_WAIT) return;
        if (r == SAMPLE_SIGNAL && app.watch_on && watch_chan(&c)) {
            radio_visit_begin(&c);
            state = W_VISIT;
            n_hits++;
            show();
        } else {
            radio_sample_end();
            state = W_IDLE;
        }
        return;
    }

    if (state == W_VISIT) {
        bool rocker = hal_keys() & (1u << K_UP | 1u << K_DOWN);
        if (radio_away() != RADIO_VISITING) {   /* a channel change took the receiver: stay where the user went */
            state = W_IDLE;
            next_sample = now + WATCH_CANCEL_MS;
            unshow();
        } else if (rocker || !app.watch_on) {
            radio_visit_end();
            state = W_IDLE;
            next_sample = now + WATCH_CANCEL_MS;
            unshow();
        } else if (radio_quiet()) {
            radio_visit_end();
            state = W_IDLE;
            next_sample = now + WATCH_PERIOD_MS;
            unshow();
        } else if (!app.notice[0]) {
            show();                             /* another notice (a caller ID) has had its time */
        }
        return;
    }

    if (!app.watch_on) { other_band = false; return; }
    if ((int32_t)(now - next_sample) < 0) return;
    next_sample = now + WATCH_RETRY_MS;
    /* The scope and the tone scan drive the receiver themselves; the P25 monitor must not miss 140 ms of its channel. */
    if (ui_current() == &scr_scope || ui_current() == &scr_tonescan || ui_current() == &scr_bcast || p25mon.on) return;
    if (!watch_chan(&c) || c.rx_hz == app.chan_rec.rx_hz) return;
    if (hal_radio_relay_side(c.rx_hz) != hal_radio_relay_side(app.chan_rec.rx_hz)) {
        if (!other_band) app_notice("WATCH: OTHER BAND", 3000);
        other_band = true;
        return;
    }
    other_band = false;
    if (!radio_quiet()) return;
    next_sample = now + WATCH_PERIOD_MS;
    n_samples++;
    if (radio_sample_begin(&c)) state = W_SAMPLE;
}

/* watch | watch set <zone> <chan> */
static bool console(char *line)
{
    cp_chan_t c;
    char f[12];
    if (!strncmp(line, "watch set ", 10)) {
        char *p;
        cp_zone_t z;
        long zone = strtol(line + 10, &p, 10), chan = strtol(p, 0, 10);
        if (zone < 0 || chan < 0 || !cp_zone((int)zone, &z) || !cp_chan(&z, (int)chan, &c)) {
            console_printf("err no such channel\r\n");
            return true;
        }
        if (state == W_VISIT) { radio_visit_end(); unshow(); }
        else if (state == W_SAMPLE) radio_sample_end();
        state = W_IDLE;
        app.watch_zone = (uint16_t)zone;
        app.watch_chan = (uint16_t)chan;
        other_band = false;
        app_settings_changed();
    } else if (strcmp(line, "watch")) {
        return false;
    }
    if (!watch_chan(&c)) {
        console_printf("ok on=%d zone=%d chan=%d state=unset\r\n", app.watch_on, app.watch_zone, app.watch_chan);
        return true;
    }
    fmt_freq(f, c.rx_hz);
    console_printf("ok on=%d zone=%d chan=%d freq=%s name=\"%s\" state=%s samples=%u hits=%u\r\n", app.watch_on,
                   app.watch_zone, app.watch_chan, f, c.name,
                   state == W_VISIT ? "visit" : state == W_SAMPLE ? "sample" : !app.watch_on ? "off" :
                   other_band ? "otherband" : "idle", n_samples, n_hits);
    return true;
}

const feature_t feat_watch = { "watch", 0, tick, console };
