/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Following a trunked call: the receiver on the voice channel, the voice decoded and played, and back.
 * trunk.c decides which call (it reads the control channel); this module does the visit. See trunkrx.c. */
#ifndef TRUNKRX_H
#define TRUNKRX_H
#include <stdbool.h>
#include <stdint.h>

enum {
    TRUNKRX_OFF,                    /* on the control channel, silent */
    TRUNKRX_WAIT,                   /* on the voice channel, nothing heard yet */
    TRUNKRX_HOLD,                   /* voice is arriving; nothing has said yet that it is not encrypted, so it is kept, not played */
    TRUNKRX_PLAY,                   /* ... the call is clear: its frames are being stored */
    TRUNKRX_TAIL,                   /* back on the control channel, playing what was stored: deaf meanwhile */
};
enum { TRUNKRX_NONE, TRUNKRX_ENDED, TRUNKRX_SILENCE, TRUNKRX_NO_VOICE, TRUNKRX_ENCRYPTED, TRUNKRX_OTHER, TRUNKRX_STOPPED, TRUNKRX_TUNE,
       TRUNKRX_FULL };              /* the last: the store was full, so the visit was cut short to play it */

typedef struct {
    uint8_t  state;                 /* TRUNKRX_* */
    uint8_t  why;                   /* how the last visit ended: TRUNKRX_ENDED ... */
    bool     audio;                 /* the port is in voice mode: what is decoded is heard */
    int8_t   slot;                  /* -1: its voice channel is FDMA (Phase 1); 0, 1: the logical channel of a TDMA (Phase 2) one */
    uint16_t tg;                    /* the call being followed (or the last one) */
    uint32_t hz, src;               /* its voice channel; the unit talking (0: not heard yet) */
    char     name[16];
    /* since power-on */
    uint32_t followed;              /* visits to a voice channel */
    uint32_t voiced;                /* ... on which voice was played */
    uint32_t frames;                /* voice frames (20 ms) through the IMBE decoder */
    uint32_t frames_bad;            /* ... that it did not believe (repeated or muted) */
    uint32_t underruns;             /* times the sound ran dry while voice frames were still arriving */
    uint32_t dropped;               /* frames thrown away: more arrived than could be kept (the visit is left before) */
    uint32_t trimmed;               /* unusable frames cut from the start and end of a transmission, not played */
    uint32_t encrypted;             /* visits left because the call was encrypted */
    uint32_t no_voice;              /* ... because nothing was heard */
} trunkrx_t;
extern trunkrx_t trunkrx;
extern bool trunkrx_log;            /* console "trunk log on": report each visit as it ends */

/* Go to a voice channel for this talkgroup's call (the control-channel monitor must be running). slot: -1
 * for an FDMA (Phase 1) channel, or the logical channel, 0 or 1, of a TDMA (Phase 2) one; chan: the channel
 * word the control channel gave. lag_ms: how old the message that sent us is, by_grant: it was a full grant
 * (not an update); both for the visit's log line. false: the frequency cannot be tuned; the talkgroup is
 * then left alone for a while. */
bool trunkrx_follow(uint16_t tg, uint32_t hz, const char *name, int slot, uint16_t chan, uint16_t lag_ms, bool by_grant);
void trunkrx_rename(uint16_t tg, const char *name);     /* the name of that talkgroup is known only now */
void trunkrx_tick(void);            /* every main-loop pass; comes back to the control channel by itself */
void trunkrx_stop(void);            /* now, silently: the channel was changed or the receiver taken. Does not retune */
/* The receiver is on a voice channel (the control channel is not being read meanwhile). */
unsigned trunkrx_stored(void);     /* voice frames received and not yet played */
static inline bool trunkrx_away(void) { return trunkrx.state >= TRUNKRX_WAIT && trunkrx.state <= TRUNKRX_PLAY; }
/* A call on this talkgroup was left a moment ago and should not be gone back to. chan: the channel word the
 * control channel gives it now; granted: p25cc.samples at its last full grant (0: none seen), which is what
 * tells a new call from the tail of the old one; seen: ... at its last grant or update. */
bool trunkrx_avoiding(uint16_t tg, uint16_t chan, uint32_t granted, uint32_t seen);
void trunkrx_forget(void);          /* another channel was selected: nothing is avoided any more */
const char *trunkrx_why(void);      /* trunkrx.why as a word, for the console */
#endif
