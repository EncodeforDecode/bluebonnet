/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* P25 Phase 1 trunking control channel decoder: receive-audio samples in, site identity, band plan
 * and talkgroup activity out. Integer only, no hardware access (see p25cc.c, and p25fe.c for the front
 * end it shares with the voice-channel decoder). */
#ifndef P25CC_H
#define P25CC_H
#include <stdbool.h>
#include <stdint.h>
#include "p25fe.h"

#define P25CC_RATE  P25FE_RATE      /* samples per second the decoder is built for */
#define P25CC_IDENS 16
#define P25CC_CALLS 8

/* One announced band plan: a channel word is identifier (4 bits) + number (12 bits). */
typedef struct {
    uint32_t base_hz;
    uint16_t step_125;              /* channel spacing in units of 125 Hz */
    uint8_t  tdma;                  /* slots per channel (1 = FDMA): the number is divided by it */
    uint8_t  known;
} p25cc_iden_t;

enum {
    P25CC_OPTS  = 1,                /* a full grant has been seen, so the two bits below mean something */
    P25CC_ENC   = 2,                /* ... and said the call is encrypted */
    P25CC_EMERG = 4,                /* ... and said it is an emergency call */
    P25CC_PATCH = 8,                /* a Motorola patch (supergroup) */
    P25CC_MARK  = 16,               /* the reader's own: set by whoever reads the table (trunk.c: "counted"), cleared
                                     * when the talkgroup's next call begins */
};
typedef struct {
    uint16_t tg, chan;              /* talkgroup and channel word */
    uint32_t seen;                  /* p25cc.samples when it was last granted or updated */
    uint32_t granted;               /* ... when a full grant (one that carries the service options) last named it */
    uint16_t grants;                /* messages seen for this call */
    uint8_t  flags;
} p25cc_call_t;

enum { P25CC_HAVE_NAC = 1, P25CC_HAVE_NET = 2, P25CC_HAVE_SITE = 4 };
typedef struct {
    /* identity */
    uint8_t  have;                  /* P25CC_HAVE_* */
    uint8_t  rfss, site;
    uint16_t nac, sysid, cc_chan;
    uint32_t wacn;
    /* counters since the reset */
    uint32_t samples;               /* doubles as the clock: seconds = samples / P25CC_RATE */
    uint32_t syncs;                 /* frame syncs accepted */
    uint32_t nids;                  /* ... whose network ID decoded */
    uint32_t msgs;                  /* trunking messages that passed their checksum */
    uint32_t crc_fail;              /* ... and that did not */
    uint32_t rescued;               /* of msgs: verified only on a second reading of the symbols */
    uint32_t last_msg;              /* p25cc.samples at the last verified message */
    /* the last whole second */
    uint8_t  rate;                  /* verified messages (a clean channel carries about 40) */
    uint8_t  good_pct;              /* share of the message blocks read that verified */
    uint16_t level;                 /* signal size: ADC counts between two adjacent symbol levels, x8 */
    uint32_t period;                /* samples per symbol, 16.16: the symbol clock as this radio sees it */
    /* what the channel said */
    p25cc_iden_t idens[P25CC_IDENS];
    p25cc_call_t calls[P25CC_CALLS];   /* by when the call began, newest first */
    uint8_t  n_calls;
    uint16_t serial;                /* changes whenever calls[] does */
} p25cc_t;
extern p25cc_t p25cc;

void p25cc_reset(void);
/* Samples at P25CC_RATE: ADC codes with mid-scale taken off (-2048 .. 2047). Level and offset do not
 * matter, each frame measures its own. */
void p25cc_feed(const int16_t *samples, int count);
/* Samples were lost before the next feed, or the receiver is back on the control channel after the voice
 * decoder had the front end: drop the frame in progress (and take the front end back). */
void p25cc_gap(void);
uint32_t p25cc_chan_hz(uint16_t chan);   /* 0 until that identifier's band plan has been announced */
bool p25cc_chan_tdma(uint16_t chan);     /* that band plan is TDMA (Phase 2): the frequency of two or more slots */
unsigned p25cc_chan_slot(uint16_t chan); /* ... and which of them this channel is (0 on an FDMA plan) */
/* Optional: called for every message block that passed its checksum (12 octets). */
extern void (*p25cc_on_block)(const uint8_t *block);
#endif
