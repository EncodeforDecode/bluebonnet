/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* P25 Phase 1 voice channel decoder: receive-audio samples in; IMBE voice frames (88 bits and an error
 * figure each, nine per 180 ms), the talkgroup and source, the encryption algorithm and the end of the
 * call out. Integer only, no hardware access. See p25vc.c; p25fe.c is the front end it shares with the
 * control-channel decoder. Nothing here makes sound: core/imbe/ does, and trunkrx.c decides whether to. */
#ifndef P25VC_H
#define P25VC_H
#include <stdbool.h>
#include <stdint.h>
#include "p25fe.h"

#define P25VC_BYTES      11         /* 88 bits: u0..u3 (12 bits each), u4..u6 (11 each), u7 (7), as imbe_decode() takes them */
#define P25VC_ALG_CLEAR  0x80       /* the algorithm ID of a call that is not encrypted */
#define P25VC_ERRS_BAD   8          /* the error figure of a frame not to be believed: imbe_decode() repeats the one before */

enum {
    P25VC_TG   = 1,                 /* tg is known (header or link control) */
    P25VC_LC   = 2,                 /* src and opts are (an LDU1's link control: "group voice channel user") */
    P25VC_ALG  = 4,                 /* algid and keyid are (header, or an LDU2's encryption sync) */
};

typedef struct {
    /* the call being heard; forgotten at p25vc_start(), at a header and when a new call begins without one.
     * (The Phase 2 decoder, p25p2.c, fills this same structure for a call on a TDMA channel, and calls
     * p25vc_on_frame: p25p2.h says what each field is there.) */
    uint8_t  have;                  /* P25VC_* */
    uint8_t  algid;
    uint8_t  opts;                  /* the link control's service options: 0x40 encrypted, 0x80 emergency */
    uint16_t tg, keyid;
    uint32_t src;
    uint16_t es_bad;                /* LDU2s of this call whose encryption sync did not decode... */
    uint16_t es_ok;                 /* ... and that did */
    /* counters since p25vc_start() */
    uint16_t calls;                 /* calls begun (a header, or voice with none running) */
    uint16_t ends;                  /* terminators (TDU, TDULC) */
    uint16_t hdus, ldus;
    uint16_t lc_ok, lc_bad;         /* LDU1 link control words decoded, and not */
    uint32_t frames;                /* voice frames handed over (20 ms each) */
    uint32_t bad;                   /* ... of them with P25VC_ERRS_BAD */
    uint32_t fill;                  /* ... of them the transmitter's filler after the last word, handed over as silence */
    uint32_t lost;                  /* frames of LDUs that never arrived, bridged */
    uint32_t fec;                   /* bits corrected in all of them (of 144 each) */
    uint32_t last_voice;            /* p25fe.samples at the last voice frame */
    uint32_t last_frame;            /* ... at the last frame of any kind (a carrier of ours is there) */
} p25vc_t;
extern p25vc_t p25vc;

/* Take the front end (from the control-channel decoder, whose clock and NAC it keeps) and forget the call. */
void p25vc_start(void);
void p25vc_feed(const int16_t *samples, int count);     /* as p25fe_feed */
void p25vc_gap(void);                                   /* samples were lost before the next feed */

/* Called from p25vc_feed() for every voice frame, in order, as soon as it is complete (they arrive about
 * 20 ms apart, the first two of an LDU together). bits: P25VC_BYTES octets, or 0 for a frame that was
 * never received (an LDU lost between two that arrived: play a repeat). errs: what imbe_decode() wants,
 * the information bits the error correction changed, or P25VC_ERRS_BAD. first: a new call begins with
 * this frame, the voice decoder should start afresh.
 * The frames of an LDU2 come before p25vc.algid is known from that LDU: the caller holds or plays. */
extern void (*p25vc_on_frame)(const uint8_t *bits, int errs, bool first);
/* Optional, for the tests: every frame the decoder used ("H", "1", "2", "T", "C") with where it began. */
extern void (*p25vc_on_unit)(int duid, uint32_t sample, bool decoded);
#endif
