/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Transmit: see tx.h for the rules. One feature: its tick reads the push-to-talk key and runs the
 * state machine; hal_tx_start() / hal_tx_stop() do the hardware. */
#include <string.h>
#include "app.h"
#include "audio.h"
#include "bcast.h"
#include "console.h"
#include "feature.h"
#include "hal.h"
#include "p25mon.h"
#include "radio.h"
#include "tx.h"
#include "txband.h"
#include "ui.h"

tx_t tx = { .why = "" };
const uint8_t tx_tot_secs[TX_TOT_STEPS] = { 60, 30, 120, 180 };   /* index 0 is what a blank setting gives */

#define LOW_BATTERY_PCT 5           /* below this the supply sags under the amplifier: refuse */
#define REKEY_MS        300         /* after a transmission ends, this long before the next may start */

static bool released;               /* push-to-talk has been seen up since power-on / since the last transmission */
static uint32_t ended_at;

uint8_t tx_power_cap(uint32_t hz, uint8_t want)
{
    uint8_t cap = txband_max_power(txband_of(hz));
    return want < cap ? want : cap;
}

static const char *refusal(const cp_chan_t *c)
{
    if (!app.tx_enable) return "TX OFF (MENU)";
    if (ui_current() != &scr_home) return "HOME SCREEN ONLY";
    if (bcast.on) return "RX ONLY";
    if (app.direct) return "CHANNEL ONLY";
    if ((c->flags & CP_FLAG_TRUNK) || p25mon.on) return "RX ONLY";
    if (c->mod == MOD_AM || !c->tx_hz || txband_of(c->tx_hz) == TXB_NONE) return "RX ONLY";
    if (app.scanning) return "SCAN IS ON";
    if (radio_away() != RADIO_HOME) return "BUSY";
    if (hal_battery_pct() <= LOW_BATTERY_PCT) return "LOW BATTERY";
    if (app.busy_lock && app.rx_open) return "CHANNEL BUSY";
    return 0;
}

static void end(uint8_t next)
{
    hal_tx_stop();
    tx.state = next;
    ended_at = hal_millis();
    released = false;                               /* the key must come up before anything else happens */
    radio_hold(false);
    radio_retune();
    hal_led(app.rx_open, false);                    /* the red light off: a retune only touches it when the squelch moves */
    app_changed |= CH_RX | CH_STATUS | CH_NOTICE;
}

static void key_up(void)
{
    const cp_chan_t *c = &app.chan_rec;
    const char *no = refusal(c);
    if (no) {
        tx.refused++;
        tx.why = no;
        audio_play(SND_DENIED);
        app_notice(no, 1500);
        return;
    }
    hal_tx_t t = { .freq_hz = c->tx_hz, .tone = c->tx_tone, .mod = c->mod, .power = tx_power_cap(c->tx_hz, c->power) };
    if (txband_narrow(txband_of(t.freq_hz))) t.mod = MOD_NFM;
    radio_hold(true);                               /* the receiver logic stands still and the speaker closes */
    if (!hal_tx_start(&t)) {
        radio_hold(false);
        radio_retune();
        tx.refused++;
        tx.why = "PORT REFUSED";
        audio_play(SND_DENIED);
        app_notice("TX FAILED", 1500);
        return;
    }
    tx.state = TX_ON;
    hal_led(false, true);
    tx.freq_hz = t.freq_hz;
    tx.power = t.power;
    tx.mod = t.mod;
    tx.tone = t.tone;
    tx.since = hal_millis();
    tx.count++;
    tx.why = "";
    app_changed |= CH_RX | CH_STATUS | CH_NOTICE;
}

static void tick(void)
{
    bool ptt = (hal_keys() >> K_PTT) & 1;
    uint32_t now = hal_millis();
    switch (tx.state) {
    case TX_ON:
        if (!hal_tx_on()) { tx.dropped++; end(TX_IDLE); app_notice("TX STOPPED", 1500); break; }   /* the port's own guard */
        if (!ptt) { end(TX_IDLE); break; }
        if (app.direct || app.chan_rec.tx_hz != tx.freq_hz || ui_current() != &scr_home) {   /* the channel was changed under it */
            end(TX_IDLE);
            break;
        }
        if (now - tx.since >= (uint32_t)tx_tot_secs[app.tx_tot % TX_TOT_STEPS] * 1000u) {
            tx.timeouts++;
            end(TX_TIMED_OUT);
            audio_play(SND_BONK);
            app_notice("TIME OUT", 3000);
        }
        break;
    case TX_TIMED_OUT:
        if (!ptt) { tx.state = TX_IDLE; app_changed |= CH_STATUS; }
        break;
    default:
        if (!ptt) { released = true; break; }
        if (!released || now - ended_at < REKEY_MS) break;
        released = false;                           /* one attempt per press */
        key_up();
        break;
    }
}

static bool console(char *s)
{
    if (strcmp(s, "tx")) return false;              /* status only: nothing on the console can key the radio */
    static const char *const st[] = { "idle", "on", "timeout" };
    console_printf("ok tx state=%s enable=%d tot=%u freq=%lu power=%u mod=%u tone=%04x secs=%lu count=%lu timeouts=%lu refused=%lu dropped=%lu why=\"%s\"\r\n",
                   st[tx.state % 3], app.tx_enable, tx_tot_secs[app.tx_tot % TX_TOT_STEPS], (unsigned long)tx.freq_hz, tx.power, tx.mod,
                   tx.tone, tx.state == TX_ON ? (unsigned long)((hal_millis() - tx.since) / 1000u) : 0ul,
                   (unsigned long)tx.count, (unsigned long)tx.timeouts, (unsigned long)tx.refused, (unsigned long)tx.dropped, tx.why);
    return true;
}

const feature_t feat_tx = { "tx", 0, tick, console };
