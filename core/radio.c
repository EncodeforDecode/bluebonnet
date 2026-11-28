/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
#include "radio.h"
#include "app.h"

#define POLL_MS        20
#define OPEN_COUNT     2        /* consecutive "signal" reads before audio opens */
#define CLOSE_COUNT    15       /* consecutive "no signal" reads (300 ms) before it closes: rides through brief dropouts */
#define SCAN_SETTLE_MS 120      /* after a retune, before the squelch is trusted (the stock firmware waits 200) */
#define TONE_WAIT_MS   450      /* a carrier on a toned channel gets this long for its tone to be recognised */
#define SCAN_HANG_MS   ((uint32_t)(app.scan_hang ? app.scan_hang : 2) * 1000u)   /* stay after the signal drops */

static uint32_t next_poll, settle_until, hang_until, tone_deadline;
static int open_n, close_n;
static bool sq_open;            /* the squelch itself; app.rx_open is this or the monitor key */
static uint8_t away;            /* RADIO_HOME / RADIO_SAMPLING / RADIO_VISITING */
static bool sample_ok, sample_toned;
static cp_chan_t home_rec;      /* the selected channel, while a visit borrows app.chan_rec */

static void set_open(bool open)
{
    if (open == app.rx_open) return;
    app.rx_open = open;
    hal_radio_audio(open);
    hal_led(open, false);
    app_changed |= CH_RX;
}

static bool held;

void radio_hold(bool on)
{
    if (on) { set_open(false); sq_open = false; open_n = close_n = 0; }
    held = on;
}

static bool tune(const cp_chan_t *c)
{
    uint8_t sq = app.squelch == SQL_PER_CHANNEL ? c->squelch : app.squelch;
    hal_rx_t rx = { c->rx_hz, c->rx_tone, c->mod, sq };
    set_open(false);
    sq_open = false;
    bool ok = hal_radio_tune(&rx);
    open_n = close_n = 0;
    settle_until = hal_millis() + SCAN_SETTLE_MS;
    tone_deadline = settle_until + TONE_WAIT_MS;
    return ok;
}

void radio_retune(void)
{
    away = RADIO_HOME;              /* whoever retunes has chosen app.chan_rec: a sample or visit is over */
    app.tune_ok = tune(&app.chan_rec);
}

uint8_t radio_probe_settle_ms = 7;      /* console "scope settle <ms>"; hal_millis() counts whole milliseconds */

int radio_probe(uint32_t hz, uint8_t mod)
{
    hal_rx_t rx = { hz, 0, mod, 3 };
    /* A probe does not choose a channel, so a visit hands the selected one back first: the
     * caller's radio_retune() must land on it, not on the watch channel. */
    if (away == RADIO_VISITING) { app.chan_rec = home_rec; app_changed |= CH_CHANNEL; }
    away = RADIO_HOME;
    set_open(false);
    sq_open = false;
    open_n = close_n = 0;
    settle_until = hal_millis() + 250;             /* radio_poll stays out until the caller retunes or stops probing */
    if (!hal_radio_tune(&rx)) return -200;
    /* The chip's signal level follows a retune only after a few milliseconds: read at once it is still
     * at the bottom of its scale (on the radio, 2026-11-27: the scope drew no bars at all). */
    for (uint32_t t0 = hal_millis(); hal_millis() - t0 < radio_probe_settle_ms; ) { }
    return hal_radio_rssi();
}

/* ---------------- squelch state for features ---------------- */
bool radio_squelch_open(void) { return sq_open; }

bool radio_quiet(void)
{
    uint32_t now = hal_millis();
    if (app.rx_open || app.monitor || open_n || (int32_t)(now - hang_until) < 0) return false;
    /* same rule as the scan: a carrier on a toned channel may still turn out to be ours */
    return !(app.chan_rec.rx_tone && (int32_t)(now - tone_deadline) < 0 && hal_radio_carrier());
}

/* ---------------- sample and visit ---------------- */
int radio_away(void) { return away; }

bool radio_sample_begin(const cp_chan_t *c)
{
    sample_ok = tune(c);
    sample_toned = c->rx_tone != 0;
    away = RADIO_SAMPLING;
    if (!sample_ok) radio_retune();
    return sample_ok;
}

int radio_sample_poll(void)
{
    uint32_t now = hal_millis();
    if (away != RADIO_SAMPLING) return SAMPLE_QUIET;
    if ((int32_t)(now - settle_until) < 0 || (int32_t)(now - next_poll) < 0) return SAMPLE_WAIT;
    next_poll = now + POLL_MS;
    if (hal_radio_signal()) return ++open_n >= OPEN_COUNT ? SAMPLE_SIGNAL : SAMPLE_WAIT;
    open_n = 0;
    /* The one case worth more deaf time: a carrier is there and its tone is still being decoded. */
    if (sample_toned && (int32_t)(now - tone_deadline) < 0 && hal_radio_carrier()) return SAMPLE_WAIT;
    return SAMPLE_QUIET;
}

void radio_sample_end(void)
{
    if (away == RADIO_SAMPLING) radio_retune();
}

void radio_visit_begin(const cp_chan_t *c)
{
    if (away != RADIO_SAMPLING) return;
    /* The receiver is already tuned and settled there, with OPEN_COUNT readings behind it: no second
     * retune, the next poll opens the audio. */
    home_rec = app.chan_rec;
    app.chan_rec = *c;
    app.tune_ok = true;
    away = RADIO_VISITING;
    app_changed |= CH_CHANNEL | CH_STATUS;
}

void radio_visit_end(void)
{
    if (away != RADIO_VISITING) return;
    app.chan_rec = home_rec;
    radio_retune();
    app_changed |= CH_CHANNEL | CH_RX | CH_STATUS;
}

static void scan_advance(void)
{
    cp_chan_t c;
    for (int i = 1; i <= app.zone_rec.count; i++) {
        int n = (app.chan + i) % app.zone_rec.count;
        bool skipped = n < 256 && (app.scan_skip[n >> 3] & 1u << (n & 7));
        if (skipped || !cp_chan(&app.zone_rec, n, &c) || !(c.flags & CP_FLAG_SCAN)) continue;
        /* The antenna relay is mechanical: scan only channels on the side the radio is already on. */
        if (hal_radio_relay_side(c.rx_hz) != hal_radio_relay_side(app.chan_rec.rx_hz)) continue;
        {
            app.chan = n;
            app.chan_rec = c;
            radio_retune();
            app_changed |= CH_CHANNEL;
            return;
        }
    }
    app_set_scan(false);            /* nothing scannable in this zone */
}

void radio_poll(void)
{
    uint32_t now = hal_millis();
    if (held) return;                           /* transmitting */
    if (away == RADIO_SAMPLING) return;         /* the receiver is elsewhere: radio_sample_poll() reads it */
    if ((int32_t)(now - next_poll) < 0) return;
    next_poll = now + POLL_MS;
    if ((int32_t)(now - settle_until) < 0) return;

    bool sig = app.tune_ok && hal_radio_signal();
    if (sig) { open_n++; close_n = 0; } else { close_n++; open_n = 0; }

    app.rssi = hal_radio_rssi();

    if (open_n >= OPEN_COUNT) sq_open = true;
    if (close_n >= CLOSE_COUNT) sq_open = false;
    bool want = sq_open || (app.rx_open && close_n < CLOSE_COUNT);
    if (app.monitor && app.tune_ok) want = true;
    if (app.chan_rec.flags & CP_FLAG_TRUNK) want = false;      /* a control channel: only data, never to the speaker */
    if (want && !app.rx_open) hang_until = 0;
    if (!want && app.rx_open) hang_until = now + SCAN_HANG_MS;
    set_open(want);

    /* Bars are shown only while receiving, and move only when the level is clearly in another
     * step (2 dB of hysteresis), so idle noise never repaints the status bar. */
    int bars = 0;
    if (app.rx_open) {
        static const int step[4] = { -115, -103, -90, -75 };
        bars = app.bars;
        while (bars < 4 && app.rssi > step[bars] + 2) bars++;
        while (bars > 0 && app.rssi < step[bars - 1] - 2) bars--;
    }
    if (bars != app.bars) { app.bars = bars; app_changed |= CH_STATUS; }

    /* Move on only from a channel that is quiet right now: a first "signal" reading must be allowed
     * to reach OPEN_COUNT, or the scan would leave every channel before the squelch could open.
     * A visit to the watch channel is not part of the scan: it resumes when the visit ends. */
    bool waiting_for_tone = !sig && app.chan_rec.rx_tone && (int32_t)(now - tone_deadline) < 0 && hal_radio_carrier();
    if (app.scanning && away == RADIO_HOME && !sig && !waiting_for_tone && !app.rx_open && !app.monitor && (int32_t)(now - hang_until) >= 0)
        scan_advance();
}
