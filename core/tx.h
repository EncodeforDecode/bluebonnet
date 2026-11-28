/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Transmit: the rules for when the radio may key up, and the push-to-talk state machine.
 *
 * Policy (all of it is checked again on every key-up, whatever the codeplug says):
 *   - only where core/txband.h allows (amateur 2 m / 1.25 m / 70 cm, GMRS, MURS), only from a codeplug
 *     channel that carries a transmit frequency, never from a trunked or AM channel, never while the receiver is lent to
 *     something else (P25 monitor, dual-watch sample, scan, broadcast receiver);
 *   - the "Transmit" setting must be on (off by default and after a settings reset);
 *   - with "Busy lock" (on by default), not while the channel's squelch is open;
 *   - power and bandwidth are capped by the band (txband.h): GMRS 467 interstitials and MURS low power,
 *     the 462 interstitials at most medium, 1.25 m low; 467 interstitials and three MURS channels narrow;
 *   - a time-out timer ends every transmission; push-to-talk must be released before the next;
 *   - push-to-talk is read from the key itself (hal_keys), never from a console "key ptt": a program on
 *     the cable cannot key the transmitter, and a key held since power-on does nothing until released.
 * The port has its own last line of defence (frequency list, time limit, key state) in hal_tx_start(). */
#ifndef TX_H
#define TX_H
#include <stdbool.h>
#include <stdint.h>

enum { TX_IDLE, TX_ON, TX_TIMED_OUT };
enum { TX_POWER_LOW, TX_POWER_MID, TX_POWER_HIGH };

typedef struct {
    uint8_t  state;
    uint32_t freq_hz;               /* of the transmission in progress, or the last one */
    uint8_t  power, mod;            /* as sent to the port, after the caps */
    uint16_t tone;
    uint32_t since;                 /* hal_millis() at key-up */
    uint32_t count, timeouts, refused, dropped;   /* key-ups, ended by the timer, refused, ended by the port */
    const char *why;                /* the last refusal, for the console; "" if none */
} tx_t;
extern tx_t tx;

#define TX_TOT_STEPS 4
extern const uint8_t tx_tot_secs[TX_TOT_STEPS];

uint8_t tx_power_cap(uint32_t hz, uint8_t want);    /* the power level allowed there (txband.h), at most `want` */
static inline bool tx_active(void) { return tx.state == TX_ON; }
#endif
