/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* P25 Phase 1 front end: receive-audio samples in, frames out as soft symbols. The part that the
 * control-channel decoder (p25cc.c) and the voice-channel decoder (p25vc.c) share: frame sync, the symbol
 * clock, gain and offset, the equaliser and the network ID. Integer only, no hardware access; see p25fe.c.
 *
 * There is one front end (the radio has one receiver to sample) and one user of it at a time. The symbol
 * clock and the NAC survive a change of user: it is the radio's sample clock that is off, not the
 * transmitter's, so what the control channel taught is right for the voice channel from its first frame. */
#ifndef P25FE_H
#define P25FE_H
#include <stdbool.h>
#include <stdint.h>

#define P25FE_RATE 19200u           /* samples per second the front end is built for */
#define P25FE_OPEN 0xFFFF           /* frame(): read on until p25fe_frame_end() says how long the frame was */

enum { P25_HDU = 0, P25_TDU = 3, P25_LDU1 = 5, P25_TSBK = 7, P25_LDU2 = 10, P25_PDU = 12, P25_TDULC = 15 };

/* Called from p25fe_feed(). Any of them may be 0. */
typedef struct {
    /* A frame's network ID has decoded: its type. Return how many symbols the frame has (status symbols
     * counted, the sync is symbol 0), P25FE_OPEN if that is not known yet, or 0 to leave the frame alone.
     * With a length the next frame is expected right behind it and is read even if its sync is lost. */
    unsigned (*frame)(int duid);
    /* One symbol after the NID, through the equaliser, in 1/16 level (+48 = level +3, dibit 01).
     * j counts dibits without the status symbols: the sync is 0..23, the NID 24..55, the first j here 56. */
    void (*symbol)(unsigned j, int y);
    void (*second)(void);           /* every P25FE_RATE samples */
    void (*system)(void);           /* p25fe.nac has changed: what was learned belongs to another system */
    /* A network ID did not decode (p25fe.frame_at says where its frame began): the type the frame must have
     * if the user knows, else -1. It is then believed with up to 24 of its 64 bits wrong. */
    int (*expect)(void);
} p25fe_user_t;

typedef struct {
    uint32_t samples;               /* fed since the reset: the clock everything here is timed by */
    uint32_t syncs;                 /* frame syncs accepted */
    uint32_t nids;                  /* ... whose network ID decoded */
    uint32_t period;                /* samples per symbol, 16.16: the symbol clock as this radio sees it */
    uint32_t frame_at;              /* p25fe.samples where the frame being read began (its sync) */
    uint16_t level;                 /* signal size: ADC counts between two adjacent symbol levels, x8 */
    uint16_t nac;
    bool     have_nac;
    bool     locked;                /* the symbol clock has been measured between two syncs */
    uint16_t eq_fits;               /* times the equaliser has been fitted again to the signal being heard */
    uint16_t eq_back;               /* ... and times a fit was taken back, or the built-in taps were loaded again */
} p25fe_t;
extern p25fe_t p25fe;

void p25fe_reset(void);
/* Hand the frames to another user and drop the one in progress (as p25fe_gap). keep_nac: frames of any
 * other NAC are not this user's and must not change the system (a voice channel shared with a neighbour);
 * long_frames: the clock may be measured across a voice frame even before it is locked, and is followed
 * through each frame (voice frames are 180 ms from one sync to the next). */
void p25fe_use(const p25fe_user_t *user, bool keep_nac, bool long_frames);
/* Samples at P25FE_RATE: ADC codes with mid-scale taken off (-2048 .. 2047). Level and offset do not
 * matter, each frame measures its own. */
void p25fe_feed(const int16_t *samples, int count);
void p25fe_gap(void);               /* samples were lost (or the receiver retuned) before the next feed */

/* For the user, from inside symbol(): */
void p25fe_frame_end(unsigned symbols);     /* the frame being read is this long: stop, expect the next behind it */
int  p25fe_plain(void);             /* the same symbol without the equaliser: its mean, by the sync's gain and offset */
int  p25fe_plain_map(int p);        /* ... put on the equaliser's scale (the fit on the frame's 56 known symbols) */
int  p25fe_slope(void);             /* what one sample later would have added to the symbol just handed over, 1/16 level */
#ifdef P25VC_LEARN
/* For p25vc.c's experiment of learning from voice frames (not built: p25vc.c says why). What the user must keep
 * of a symbol it may later learn that it knows: where the clock follower read it, and the tail that went in. */
typedef struct { int8_t tau; int16_t tail; } p25fe_mark_t;
p25fe_mark_t p25fe_mark(void);      /* for the symbol just handed over */
/* Symbol j of the frame being read (handed over earlier, `m` kept from then) was `level` (-3, -1, 1, 3): it
 * goes to the equaliser's fit if the sample ring still holds it. True: that completed a block (new taps). */
bool p25fe_learn(unsigned j, p25fe_mark_t m, int level);
#endif
/* `count` symbols y[] with their slopes, as the clock follower would have read them had it started `tau`
 * (1/256 sample, up to half a sample either way) from where it did: another reading of a stretch that did
 * not decode, without the samples. */
void p25fe_retrack(const int8_t *y, const int8_t *slope, int count, int tau, int8_t *out);

/* ---- For the decoder of the other signal a voice channel can carry (p25p2.c: Phase 2, 6000 symbols/s):
 * the sample ring, and the equaliser with all that makes it learn. An equaliser is 16 taps a quarter symbol
 * apart applied to the signal in level units, a constant, and the state of its learning (p25fe.c, "the
 * equaliser learns"); Phase 1 has one inside p25fe.c, p25p2.c brings its own, with its own built-in taps.
 * Positions are 48.16 fixed point in samples, counted as p25fe_put() returns them. */
typedef struct {
    int16_t *taps;                  /* 16, 4.12: for the quarter symbols -6 .. +9 around a symbol's start */
    const int16_t *builtin;         /* what they are before anything is learned, and again when learning fails */
    int64_t  dc, dc0;               /* the constant term x 2^46, and the built-in one */
    int32_t  sum;                   /* of the taps */
    uint16_t err, trial_err, miss;
    uint8_t  trial;
    struct { int16_t taps[16]; int32_t sum; int64_t dc; uint16_t err; int16_t fb; } back;   /* what the last fit replaced */
    /* The tail (Phase 1 only; 0 for an equaliser that is not given one): what the receiver's high-pass took
     * away, as the decided levels of the symbols before this one, each 0.85 of the one after it (p25fe.c,
     * "the tail"), times fb (4.12). fb0: the built-in value. */
    int16_t  fb, fb0;
} p25fe_eq_t;
uint32_t p25fe_put(int v);          /* a sample (as p25fe_feed takes them) into the ring; returns its index */
unsigned p25fe_ring(const int16_t **x);     /* the ring: sample i is (*x)[i & the mask returned] */
int32_t  p25fe_integral(int64_t a, int64_t b);      /* of the signal from a to b (under 8 samples apart), counts x samples, 24.8 */
/* One symbol through an equaliser, in 1/16 level. start: where the symbol begins; q: a quarter symbol in
 * samples, 16.16; inv_gain = 2^40 / (ADC counts per level, 20.12); offset: ADC counts, 20.12; tail: the
 * decided levels before it as p25fe.c's tail sums them, 1/16 level (0: none). *slope gets what one sample
 * later would have added. */
int  p25fe_eq_read(const p25fe_eq_t *e, int64_t start, uint32_t q, int32_t inv_gain, int32_t offset, int tail, int *slope);
/* A symbol just read turned out to be `level` (-3, -1, 1, 3): it goes into the fit, if the ring still holds
 * what was read of it. True: that completed a block and the taps are new ones, on trial. */
bool p25fe_eq_known(p25fe_eq_t *e, int64_t start, uint32_t q, int32_t inv_gain, int32_t offset, int tail, int level);
bool p25fe_eq_judge(p25fe_eq_t *e, int errs);       /* a word of known bits decoded with `errs` of them read wrongly; true: the fit on trial was taken back */
bool p25fe_eq_lost(p25fe_eq_t *e);  /* a sync was accepted (judge() answers it); true: nothing decoded for too long, the built-in taps are back */
void p25fe_eq_default(p25fe_eq_t *e);       /* the built-in taps */

#ifdef P25_TRACE
/* For the Mac's diagnosis harness only (tools/tests/p25trace_host.c, built with -DP25_TRACE): every symbol
 * as it was read (where it began, 48.16 in the ring's count; the frame's gain and offset as p25fe_eq_read
 * takes them; j as the user's symbol() counts; y through the equaliser), every frame start, and what a run
 * of a frame's symbols turned out to be once something verified them (dibits, `quality`: bits the code
 * corrected to get there). */
extern void (*p25_trace_frame)(int64_t start);
extern void (*p25_trace_sym)(int64_t pos, uint32_t q, int32_t inv_gain, int32_t offset, unsigned j, int y);
extern void (*p25_trace_truth)(unsigned j0, unsigned count, const uint8_t *dibits, int quality, int kind);
#define P25_TRACE_HOOK(hook, ...) do { if (hook) hook(__VA_ARGS__); } while (0)
#else
#define P25_TRACE_HOOK(hook, ...) ((void)0)
#endif

/* For the tests: the equaliser (16 taps, 4.12) and the NID code word of a NAC and DUID. */
bool p25fe_eq_builtin(void);         /* the taps in use are the built-in ones: nothing learned (yet, or any more) */
int  p25fe_eq_fb(void);              /* the tail weight in use, 4.12 */
extern int16_t p25fe_eq_taps[16];     /* as fitted last (p25fe.c: "the equaliser learns") */
uint64_t p25fe_nid_word(unsigned nac, unsigned duid);
#endif
