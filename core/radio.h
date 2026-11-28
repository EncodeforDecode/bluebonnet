/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Receiver logic: squelch handling, monitor, zone scan. Hardware access goes through hal_radio_*. */
#ifndef RADIO_H
#define RADIO_H
#include <stdbool.h>
#include <stdint.h>
#include "codeplug.h"
void radio_retune(void);        /* apply app.chan_rec */
void radio_poll(void);          /* main loop */
/* Transmit policy. This firmware cannot transmit at all; when transmit is added, every key-up must
 * pass this check first, whatever the codeplug says. Only the GMRS channels are allowed. */
/* While held (a transmission), the receiver logic stands still: the speaker is closed, radio_poll() does
 * nothing and samples cannot start. Release, then radio_retune(). */
void radio_hold(bool on);
/* Tune briefly to a frequency and return its level in dBm (or -200 if it cannot be tuned). The audio is
 * closed first; call radio_retune() when done to go back to the selected channel. Takes about 15 ms. */
extern uint8_t radio_probe_settle_ms;          /* how long radio_probe waits for the level after a retune */
int  radio_probe(uint32_t hz, uint8_t mod);

/* ---- squelch events, for features ---- */
/* The squelch proper: a signal is being received on the tuned channel. Unlike app.rx_open this is
 * not forced by the monitor key, so it is the one to log activity from. */
bool radio_squelch_open(void);
/* Nothing is being heard and nothing is about to be: audio closed, monitor off, no first "signal"
 * reading pending, no tone being waited for, and the hang time after the last signal has run out. */
bool radio_quiet(void);

/* ---- leaving the selected channel for a moment (dual watch) ----
 * A sample tunes another channel without touching app.chan_rec or the screen; while it runs
 * radio_poll() stands still. A visit lends app.chan_rec to that channel so the squelch, the screens
 * and the log treat it as the current one; scan stands still meanwhile. A radio_retune() from anyone
 * else (channel change, direct tune) ends either: app.chan_rec is then the caller's. */
enum { RADIO_HOME, RADIO_SAMPLING, RADIO_VISITING };
enum { SAMPLE_WAIT, SAMPLE_QUIET, SAMPLE_SIGNAL };
int  radio_away(void);
bool radio_sample_begin(const cp_chan_t *c);   /* false: cannot be tuned (the selected channel is restored) */
int  radio_sample_poll(void);                  /* call every pass until it is not SAMPLE_WAIT */
void radio_sample_end(void);                   /* back to the selected channel */
void radio_visit_begin(const cp_chan_t *c);    /* after SAMPLE_SIGNAL: stay on the sampled channel */
void radio_visit_end(void);                    /* give app.chan_rec back and retune */
#endif
