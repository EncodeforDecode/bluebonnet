/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* P25 Phase 1 front end, streaming and integer only: what the control-channel and the voice-channel
 * decoders have in common (see p25fe.h for who uses it and how).
 *
 * The radio's receive audio (the FM discriminator, flat) arrives 19200 times a second; P25 Phase 1 is
 * C4FM at 4800 symbols a second, four levels, in frames that start with a fixed 24-symbol sync.
 * tools/p25dec.py is the reference this follows; it works on whole captures in floating point, this works
 * a sample at a time and keeps 256 samples of history:
 *
 *   sync     Every sample, the correlation coefficient (free of gain and offset, either polarity) of
 *            the last 24 symbol-long sums with the sync. A peak is then placed to 1/8 sample by the
 *            same measure on exact symbol integrals, and that fit gives the frame's gain and offset:
 *            nothing is assumed about the signal's size (a quiet radio gives 9 ADC counts rms).
 *   clock    Frames follow each other without a gap and are a multiple of 36 symbols long, so the
 *            distance between two syncs measures the symbol period far better than one frame can.
 *            The radio's clock has no crystal: the period is tracked, not assumed.
 *   symbols  Read as they arrive through a 16-tap equaliser at quarter-symbol spacing (fitted on the
 *            Mac to this radio's audio path, which smears each symbol over its neighbours; without it
 *            little decodes), in units of 1/16 level; plus the tail (the symbols already decided, for what
 *            the audio path's high-pass took from this one) and the trim (the frame's offset, followed by
 *            the symbols' own decisions). Both are below.
 *   follow   For the user with long frames (voice: 180 ms from one sync to the next), the symbol clock is
 *            steered through the frame by the symbols themselves (follow()).
 *   NID      64 bits after the sync: NAC, frame type, BCH parity. No BCH decoder: the first 16 bits
 *            are encoded again and compared (the code's distance is 23, so 7 wrong bits or fewer
 *            cannot be another word); once the NAC is known the seven frame types are simply tried, and
 *            the one the user expects here (the next frame of a voice call) is given more room still.
 *   frames   What follows the NID belongs to the user: it is told the frame's type and handed the symbols.
 *   no sync  When the user has said how long a frame is, the next one's place is known: when no sync
 *            turns up there (noise over those 24 symbols), up to three frames in a row are read on
 *            from where they must be, each only as far as its NID if that does not decode.
 *
 * What the Python decoder does and this does not: the soft search over every NID code word, reading back
 * from a sync into a frame whose own sync was missed, and decoding each stretch twice in overlapping
 * windows.
 *
 * Positions are 48.16 fixed point in samples; sample i covers [i, i+1), as p25scope.Integrator has it.
 * Signed values are shifted right throughout (arithmetic shifts: gcc and clang, as everywhere else in
 * this firmware). Constants and layouts: tools/p25_tables.py cites the source of each. */
#include <string.h>
#include "p25fe.h"

#ifndef RING
#ifdef P25VC_LEARN
#define RING        512                 /* samples of history: a voice frame (72 symbols and the equaliser's reach, 305), for p25vc.c's experiment */
#else
#define RING        256                 /* samples of history: sync and network ID (225), which the equaliser learns from */
#endif
#endif
#define MASK        (RING - 1)
#define BOX_RING    256                 /* the symbol-long sums the sync search reads: 24 symbols back (100) */
#define BMASK       (BOX_RING - 1)
#define TAU_MAX     98304               /* how far the symbol clock may be moved inside a frame: 1.5 samples */
#define PERIOD0     262911u             /* 19200 / 4786 symbols/s as the radio's clock makes it: 4.0117 samples */
#define SYNC_WORD   0x5575F5FF77FFull   /* 24 dibits, all 01 (+3) or 11 (-3) */
#define SYNC_VAR24  5148                /* 24^2 x the variance of the sync's levels (11 of +3, 13 of -3) */
#define RHO2_COARSE 27689u              /* 0.65^2 in 0.16: worth a closer look */
#define RHO2_SYNC   36864u              /* 0.75^2: a frame starts here (p25dec.py: SYNC_REPORT - 0.05) */
#define RHO2_STRONG 53084u              /* 0.90^2: believed even where no frame should start */
#define NID_GOOD    7                   /* bit distance up to which a NID is trusted on its own */
#define NID_ASSIST  14                  /* ... when only the frame types of the known NAC are tried */
#define NID_EXPECT  24                  /* ... when it is the one frame type the user says must come here */
#define CORR_FROM   150                 /* symbols into a frame of unknown length before the next sync is looked for (shortest: 180) */
#define CORR_EARLY  8                   /* ... and before the end of one whose length is known */
#define FLY_MAX     3                   /* frames in a row read without having seen their sync */
#define COLD_UNITS  20                  /* 36-symbol units between two syncs that may set a clock not yet locked */
#define COLD_LONG   24                  /* ... when the frames are voice frames (864 symbols) */

/* tools/data/eq_rt880_19k2.json x 4096: taps for the quarter symbols -6 .. +9 around a symbol's start,
 * applied to the signal in level units; EQ_DC0 is its constant term, scaled for p25fe_eq_read(). */
static const int16_t eq_default[16] = { 636, -1216, 348, -298, 1240, -2644, 1520, 606, 1892, -643, 153, -335, 863, -1203, 68, -26 };
#define EQ_DC0  (-18108288553455ll)     /* -0.25733 levels x 2^46 */
#ifndef EQ_FB0
#define EQ_FB0  0                       /* the tail's weight, 4.12 */
#endif
int16_t p25fe_eq_taps[16] = { 636, -1216, 348, -298, 1240, -2644, 1520, 606, 1892, -643, 153, -335, 863, -1203, 68, -26 };
/* Phase 1's equaliser. Phase 2 (p25p2.c) has one of its own, of the same form, and everything below serves both. */
static p25fe_eq_t eq1 = { p25fe_eq_taps, eq_default, EQ_DC0, EQ_DC0, 961, 4 * 16, 0, 0, 0, { { 0 }, 0, 0, 0, 0 }, EQ_FB0, EQ_FB0 };

/* ---------------- the tail ----------------
 * Between the receiver's discriminator and the sampler the audio path is not flat to DC: something in it (a
 * coupling capacitor, or the chip's DC cancellation; the 300 Hz filter is off) acts as a high-pass of about
 * 120 Hz. Measured 2026-11-26 on every recording through this radio (tools/p25diag.py, on the symbols of
 * frames that decoded): what the equaliser's 16 taps leave is not noise but the low frequencies of the
 * symbols just sent, gone: the error of a symbol is the decided levels of the ones before it, each weighted
 * 0.85 of the next nearer one (lag 1 0.13, 2 0.12, 3 0.09, ... 16 0.01; the same 0.85 at both sites, voice and
 * control). Four symbols of taps cannot undo a decay that long. Site A (a single-site system), strong signal: 0.49 levels rms
 * left by the best 16 taps, 0.24 once the tail is added back (symbols read wrong 3.5 % -> 0.4 %); its control
 * channel 0.45 -> 0.24. Phase 2 through the same radio leaves 0.28 with 16 taps already: its equaliser finds
 * taps that all but ignore the low frequencies (their sum 0.13; Phase 1 at site A needs 0.8), so it loses
 * little to the high-pass.
 * So every symbol read through the equaliser gets fb x tail added, tail = sum of 0.85^(n-1) x the decided
 * level n symbols back (the status symbols included), fed by the sync's known levels at the start of each
 * frame. A symbol that reads beyond 4 levels feeds nothing: it is a fade or a click and its decision would be
 * the wrong one (site B voice: 0.64 % of the symbols read wrong when they fed it, 0.47 % when not). fb is fitted with
 * the taps, the 17th weight of the same least squares. */
#define TAIL_A  218                     /* 0.85 x 256 */
/* Where most decisions are wrong the tail adds more error than it takes away: a control channel under noise
 * of 2 levels rms (two blocks in three failing) verified 1372 messages with it, 1468 without. So while the
 * network IDs read with more than TAIL_GATE of their 64 bits wrong on average (p25fe_eq_t err), it is left
 * out; on every recording and down to 1 level rms of noise that never happens. */
#define TAIL_GATE 8
static int32_t tail_step(int32_t tail, int y_decided)
{
    return ((tail * TAIL_A + 128) >> 8) + y_decided;
}

static int tail_decide(int y)           /* 1/16 level -> the level fed to the tail, 1/16 level */
{
    return y > 64 || y < -64 ? 0 : y >= 32 ? 48 : y >= 0 ? 16 : y >= -32 ? -16 : -48;
}

/* The trim. The sync gives each frame its gain and offset from 24 symbols; with the tail added back, what is
 * left of the error is still not white: it correlates 0.5 with itself 16 symbols away (site A voice and
 * control channel, site B 0.35), an offset of about 0.17 levels rms that holds through the frame. Phase 2 trims
 * each burst's offset by the symbols' own decisions; here the frame's offset follows them as they come: every
 * symbol within half a level of a level moves it by 1/32 of its error (after 24 symbols of sync and NID it has
 * settled). Measured 2026-11-26 on the recordings (tools/p25eval.py): site A voice 0.64 -> 0.27 %
 * unusable, site B voice_raw 7.9 -> 7.8 %, and with noise of 0.7 level rms added 1.2 -> 0.3 % and 11.6 -> 9.4 %;
 * 1/16 and 1/64 lost more of the site B frames, with noise and without. */
#define TRIM_SHIFT 5
#define TRIM_NEAR  8                    /* 1/16 level: how near a level a symbol must read to move it */

/* ---------------- the equaliser learns ----------------
 * The taps above were fitted to recordings of one site (site B, a simulcast site that modulates the phase).
 * Recordings of another (site A, a single-site system, 2026-11-25) read through them lost 24 % of their voice frames on a
 * strong signal; through taps fitted to those recordings, 5 %, and those taps lose 26 % at site B. What a
 * symbol looks like after this receiver depends on how the site modulates, so the taps are fitted here,
 * to the site being heard, the way tools/p25dec.py fits them: least squares on symbols whose value is known.
 * The known symbols are those of every network ID that decoded with few errors (its 64 bits are then
 * certain), as far back as the sample ring still holds them: about 28 of the 32, inner and outer levels
 * both, and the sync's 24 before them. EQ_BLOCK of them (some 2 s of control channel, 4 s of voice) make one fit:
 *     minimise  sum (level - taps . v - fb x tail - dc)^2  +  EQ_RIDGE x n x (|taps - taps now|^2 + (fb - fb now)^2)
 * v being the 16 quarter-symbol readings p25fe_eq_read() takes, in levels by the frame's own gain and offset,
 * and tail what the tail (above) was for that symbol, from the known levels before it.
 * The second term keeps a block from throwing away what the blocks before it learned (and holds the fit steady
 * when a block's symbols are few of a kind). Solved by elimination in single precision: the one place in the
 * front end that is not integer (18 x 19 numbers, static). A result with a wild tap, or a tail weight beyond
 * half a level, is dropped. The taps stay as they are across calls and channels; a new system starts again
 * from the taps above (and fb 0: until the first fit, exactly what was read before the tail existed).
 * Is a sync and a network ID enough to learn from? Without the tail they were not: least squares on them alone
 * read site A voice at 0.94 levels rms where the same on verified voice symbols gave 0.49, the sync's long
 * runs of one level being where the missing low frequencies show most. With the tail in the model they are:
 * learned from them, site A voice read with 0.64 % of its frames unusable; learned from the voice frames
 * as well (p25vc.c, P25VC_LEARN), 0.70 %, and site B 9.3 % against 7.9 %. Leaving the sync out (EQ_FROM 24,
 * or 8 for the tail's sake) lost frames at both sites.
 * There is one set of normal equations for both equalisers (the receiver is on one signal at a time): the
 * block one of them had begun is dropped when the other brings a symbol. */
#ifndef EQ_FROM
#define EQ_FROM 0                       /* first known symbol used: 0 the sync too, 24 the network ID only */
#endif
#ifndef EQ_BLOCK
#define EQ_BLOCK 448
#endif
#ifndef EQ_RIDGE
#define EQ_RIDGE 0.4f
#endif
static uint16_t eq_nac = 0xFFFF;        /* the system the taps were fitted to */
#define NW 18                           /* unknowns: 16 taps, the tail's weight, the constant */
static struct {
    float    a[NW][NW + 1];             /* normal equations: [v, tail, 1] outer products | right-hand side */
    uint16_t n;
    const p25fe_eq_t *owner;            /* whose symbols these are */
} fit;

/* A fit is on trial. How well the taps read is measured where it matters: the bits of each network ID as
 * the equaliser read them against the word it turned out to be (err, a running mean x 16). The taps a
 * fit replaces are kept; if the next EQ_TRIAL network IDs read worse through the new ones by more than a
 * bit and a half each, the old ones come back. And if nothing decodes at all for EQ_LOST syncs while the
 * taps are not the built-in ones, the built-in ones are loaded: learned taps must never be the reason a
 * signal that is there cannot be read (seen on the radio on the first evening of learning: a strong
 * control channel, every sync found, no network ID for six seconds at a time).
 * (Phase 2 judges by the 40 bits of each slot's ISCH instead of a network ID's 64.) */
#define EQ_TRIAL 16
#define EQ_LOST  40

static void eq_fit_reset(void) { memset(&fit, 0, sizeof fit); }

void p25fe_eq_default(p25fe_eq_t *e)
{
    memcpy(e->taps, e->builtin, sizeof eq_default);
    e->sum = 0;
    for (int i = 0; i < 16; i++) e->sum += e->builtin[i];
    e->dc = e->dc0;
    e->fb = e->fb0;
    if (fit.owner == e || !fit.owner) eq_fit_reset();
    e->trial = 0;
    e->err = 4 * 16;
}

bool p25fe_eq_builtin(void) { return !memcmp(p25fe_eq_taps, eq_default, sizeof eq_default) && eq1.fb == eq1.fb0; }
int p25fe_eq_fb(void) { return eq1.fb; }
static bool eq_is_default(const p25fe_eq_t *e) { return !memcmp(e->taps, e->builtin, sizeof eq_default) && e->dc == e->dc0 && e->fb == e->fb0; }

/* A word of known bits decoded: `errs` of them were wrong as the equaliser read them. True: the last fit
 * has been taken back. */
bool p25fe_eq_judge(p25fe_eq_t *e, int errs)
{
    e->miss = 0;
    if (errs > 32) errs = 32;
    e->err = (uint16_t)(e->err + errs - e->err / 16);
    if (!e->trial) return false;
    e->trial_err = (uint16_t)(e->trial_err + errs);
    if (--e->trial) return false;
    if (e->trial_err * 2u > e->back.err * 2u + 3u * EQ_TRIAL) {            /* worse by 1.5 bits a word */
        memcpy(e->taps, e->back.taps, sizeof e->back.taps);
        e->sum = e->back.sum;
        e->dc = e->back.dc;
        e->fb = e->back.fb;
        e->err = e->back.err;
        if (fit.owner == e) eq_fit_reset();
        return true;
    }
    return false;
}

/* A sync was accepted. Called for every one; p25fe_eq_judge() clears the count. True: the built-in taps are back. */
bool p25fe_eq_lost(p25fe_eq_t *e)
{
    if (++e->miss < EQ_LOST) return false;
    e->miss = 0;
    if (eq_is_default(e)) return false;
    p25fe_eq_default(e);
    return true;
}

static bool eq_fit_solve(p25fe_eq_t *e)
{
    float prior[NW];
    for (int i = 0; i < 16; i++) prior[i] = (float)e->taps[i] / 4096.0f;
    prior[16] = (float)e->fb / 4096.0f;
    prior[NW - 1] = (float)e->dc / 70368744177664.0f;       /* 2^46 */
    float ridge = EQ_RIDGE * (float)fit.n;
    for (int i = 0; i < NW; i++) {
        for (int j = 0; j < i; j++) fit.a[i][j] = fit.a[j][i];              /* only the upper half was summed */
        fit.a[i][i] += i < NW - 1 ? ridge : 0.0f;
        fit.a[i][NW] += i < NW - 1 ? ridge * prior[i] : 0.0f;
    }
    for (int c = 0; c < NW; c++) {                          /* elimination with pivoting */
        int best = c;
        for (int r = c + 1; r < NW; r++)
            if ((fit.a[r][c] < 0 ? -fit.a[r][c] : fit.a[r][c]) > (fit.a[best][c] < 0 ? -fit.a[best][c] : fit.a[best][c])) best = r;
        float piv = fit.a[best][c];
        if (piv < 1e-6f && piv > -1e-6f) { eq_fit_reset(); return false; }
        if (best != c) for (int j = c; j <= NW; j++) { float t = fit.a[c][j]; fit.a[c][j] = fit.a[best][j]; fit.a[best][j] = t; }
        for (int r = c + 1; r < NW; r++) {
            float m = fit.a[r][c] / piv;
            for (int j = c; j <= NW; j++) fit.a[r][j] -= m * fit.a[c][j];
        }
    }
    float t[NW];
    for (int i = NW - 1; i >= 0; i--) {
        float v = fit.a[i][NW];
        for (int j = i + 1; j < NW; j++) v -= fit.a[i][j] * t[j];
        t[i] = v / fit.a[i][i];
    }
    eq_fit_reset();
    for (int i = 0; i < NW; i++) if (!(t[i] > -4.0f && t[i] < 4.0f)) return false; /* wild, or not a number */
    if (!(t[16] > -0.5f && t[16] < 0.5f)) return false;    /* a tail weight no high-pass gives */
    memcpy(e->back.taps, e->taps, sizeof e->back.taps);                            /* what it replaces, in case */
    e->back.sum = e->sum;
    e->back.dc = e->dc;
    e->back.fb = e->fb;
    e->back.err = e->err;
    e->trial = EQ_TRIAL;
    e->trial_err = 0;
    int32_t sum = 0;
    for (int i = 0; i < 16; i++) {
        e->taps[i] = (int16_t)(t[i] * 4096.0f + (t[i] < 0 ? -0.5f : 0.5f));
        sum += e->taps[i];
    }
    e->sum = sum;
    e->fb = (int16_t)(t[16] * 4096.0f + (t[16] < 0 ? -0.5f : 0.5f));
    e->dc = (int64_t)(t[NW - 1] * 70368744177664.0f);
    return true;
}

p25fe_t p25fe;

static struct {
    int16_t  x[RING];                   /* the samples */
    int16_t  box[BOX_RING];             /* sum of each sample and the three before it: about one symbol */
    uint32_t n;                         /* index of the next sample */
    uint32_t period;                    /* samples per symbol, 16.16 */
    uint32_t sync_neg;                  /* bit k: sync symbol k is -3 */
    uint8_t  tap[24];                   /* how far back sync symbol k ends, for the running correlation */
    const p25fe_user_t *user;
    bool     keep_nac, follow;
    uint8_t  cold_units;
    /* a correlation peak being followed */
    uint32_t cand_rho, cand_n;
    bool     cand;
    /* the frame being read */
    bool     in_frame;
    uint16_t k;                         /* next symbol of the frame (status symbols counted) */
    uint16_t len;                       /* its length, when the user has said (0: not known) */
    uint16_t corr_from;                 /* the symbol from which the next sync is looked for */
    uint16_t cur;                       /* the symbol being handed to the user */
    int8_t   slope;                     /* ... and what one sample later would have added to it */
    int64_t  f_pos;                     /* where its sync starts */
    int32_t  tau;                       /* how far its symbols have moved since (follow()), samples 16.16 */
    int32_t  tail;                      /* the decided levels so far, for the next symbol (the tail, above), 1/16 level */
    int32_t  trim;                      /* the frame's offset as its symbols have shown it since the sync, 1/16 level x 256 */
    int16_t  stat_tail;                 /* what the status symbol inside the NID (symbol 35) fed it */
#ifdef P25VC_LEARN
    p25fe_mark_t mark;                  /* the symbol being handed to the user: its tau and tail */
#endif
    uint32_t need;                      /* sample that completes symbol k */
    int32_t  inv_gain;                  /* 2^40 / gain, gain in ADC counts per level, 20.12 */
    int32_t  offset;                    /* ADC counts, 20.12 */
    uint64_t nid, nid_plain;            /* hard decisions of the NID: equalised, and plain */
    int8_t   plain[32];                 /* the NID as plain symbol means (integrate and dump), 1/16 level */
    int32_t  inv_period;                /* 2^32 / period */
    int16_t  sync_p, sync_pl;           /* plain reading of the sync: sum, and sum of value x level */
    int32_t  pl_gain, pl_offset;        /* the plain reading's own fit on the 56 known symbols: 1 / gain 4.12, offset x 256 */
    int32_t  pl_inner;                  /* where its +-1 levels really sit, 1/16 level x 256 */
    /* the symbol clock */
    int64_t  prev_sync;
    bool     have_prev;
    uint8_t  clock_n, clock_bad, trial;
    uint32_t last_sync;                 /* p25fe.samples at the last accepted sync */
    /* what the frames so far say about the next one */
    bool     trk, expect;
    uint8_t  fly_n;                     /* frames started without a sync, in a row */
    int32_t  trk_gain, trk_offset;      /* levels of the last frame that had a sync */
    int64_t  exp_pos;                   /* where the next frame should start */
    uint32_t exp_at;                    /* sample by which its sync would have been found */
    /* NAC seen in good NIDs that is not the one in use */
    uint16_t nac_cand, nid_nac;         /* nid_nac: the NAC of the NID just decoded */
    uint8_t  nac_cand_n;
} d;

/* ---------------- NID ---------------- */
/* BCH(63,16,23) generator, bit i = coefficient of x^i (octal 6331141367235453). */
#define BCH_POLY 0xCD930BDD3B2Bull

uint64_t p25fe_nid_word(unsigned nac, unsigned duid)
{
    uint64_t data = (uint64_t)((nac & 0xFFF) << 4 | (duid & 15)), rem = data << 47;
    for (int bit = 62; bit >= 47; bit--)
        if (rem >> bit & 1) rem ^= BCH_POLY << (bit - 47);
    /* the 64th bit: 1 for the two voice frame types, 0 for the others */
    return (data << 47 | rem) << 1 | (duid == 5 || duid == 10);
}

static bool duid_valid(unsigned duid)
{
    return (0x94A9u >> duid) & 1;       /* 0 HDU, 3 TDU, 5 LDU1, 7 TSBK, 10 LDU2, 12 PDU, 15 TDULC */
}

static void new_system(unsigned nac)
{
    p25fe.nac = (uint16_t)nac;
    p25fe.have_nac = true;
#ifdef P25FE_KEEP_TAPS
    eq_nac = (uint16_t)nac;                                 /* for the tests: a site starts from another one's taps */
#endif
    if (nac != eq_nac) {                                    /* another system: what was learned was the last one's */
        p25fe_eq_default(&eq1);
        eq_nac = (uint16_t)nac;
    }
    if (d.user && d.user->system) d.user->system();
}

/* The frame type (DUID), or -1 if the 64 bits are not a NID we can trust. */
static int nid_decode(uint64_t hard)
{
    unsigned data = (unsigned)(hard >> 48), nac = data >> 4, duid = data & 15;
    bool ours = !(d.keep_nac && p25fe.have_nac && nac != p25fe.nac);
    if (ours && duid_valid(duid) && __builtin_popcountll(hard ^ p25fe_nid_word(nac, duid)) <= NID_GOOD) {
        if (!p25fe.have_nac) new_system(nac);
        else if (nac != p25fe.nac) {                        /* another system: believed the third time running */
            if (nac != d.nac_cand) { d.nac_cand = (uint16_t)nac; d.nac_cand_n = 0; }
            if (++d.nac_cand_n >= 3) new_system(nac);
        } else d.nac_cand_n = 0;
        d.nid_nac = (uint16_t)nac;
        return (int)duid;
    }
    if (p25fe.have_nac) {
        int best = 65, best_duid = -1;
        for (duid = 0; duid < 16; duid++) {
            if (!duid_valid(duid)) continue;
            int dist = __builtin_popcountll(hard ^ p25fe_nid_word(p25fe.nac, duid));
            if (dist < best) { best = dist; best_duid = (int)duid; }
        }
        d.nid_nac = p25fe.nac;
        if (best <= NID_ASSIST) return best_duid;
        /* A fade over these 7 ms: when the user knows what this frame is (the next 180 ms of a call, exactly
         * where the last ended), three bits in eight may be wrong: noise is that close to one given word
         * 3 times in 100, and then the frame's own error correction still has to pass what it carries */
        int want = d.user && d.user->expect ? d.user->expect() : -1;
        if (want >= 0 && __builtin_popcountll(hard ^ p25fe_nid_word(p25fe.nac, (unsigned)want)) <= NID_EXPECT) return want;
    }
    return -1;
}

/* ---------------- symbols ---------------- */
/* Integral of the signal from a to b (under 8 samples apart), in counts x samples, 24.8. */
static int32_t integral(int64_t a, int64_t b)
{
    uint32_t ia = (uint32_t)(a >> 16), ib = (uint32_t)(b >> 16);
    int32_t sum = 0;
    for (uint32_t i = ia; i != ib; i++) sum += d.x[i & MASK];
    return sum * 256 - d.x[ia & MASK] * (int32_t)(a >> 8 & 255) + d.x[ib & MASK] * (int32_t)(b >> 8 & 255);
}

/* One symbol through the equaliser, in 1/16 level; `start` is where the symbol begins. Each tap takes the
 * signal over one quarter symbol, which at this rate is one sample period: two neighbouring samples,
 * weighted. *slope gets what one sample later would have added, the same unit: follow() steers by it. */
int p25fe_eq_read(const p25fe_eq_t *e, int64_t start, uint32_t q, int32_t inv_gain, int32_t offset, int tail, int *slope)
{
    int64_t a = start - 6 * (int64_t)q, acc = 0, der = 0;
    const int16_t *taps = e->taps;
    for (int i = 0; i < 16; i++, a += q) {
        uint32_t idx = (uint32_t)(a >> 16);
        int32_t f = (int32_t)(a >> 10 & 63), x0 = d.x[idx & MASK], dx = d.x[(idx + 1) & MASK] - x0;
        acc += taps[i] * (x0 * 64 + dx * f);                /* counts, 14.18 */
        der += taps[i] * dx;
    }
    acc -= ((int64_t)offset * e->sum) >> 6;
    int64_t y = (acc * inv_gain + e->dc + ((int64_t)e->fb * tail << 30) + (1ll << 41)) >> 42, s = (der * inv_gain) >> 36;
    *slope = s > 127 ? 127 : s < -127 ? -127 : (int)s;
    return y > 112 ? 112 : y < -112 ? -112 : (int)y;        /* past 7 levels every branch costs the cap anyway */
}

static int eq_at(int64_t start, int *slope)
{
    return p25fe_eq_read(&eq1, start, d.period >> 2, d.inv_gain, d.offset, eq1.err > TAIL_GATE * 16 ? 0 : d.tail, slope);
}

/* A symbol whose level is known (start, q, inv_gain and offset as p25fe_eq_read() took them, or would have)
 * goes into the fit, if the ring still holds, and already holds, all that the equaliser reads of it. True:
 * that completed a block, and the taps are new ones (on trial). */
bool p25fe_eq_known(p25fe_eq_t *e, int64_t start, uint32_t q, int32_t inv_gain, int32_t offset, int tail, int level)
{
    int64_t a = start - 6 * (int64_t)q;
    if ((uint32_t)(a >> 16) + RING <= d.n + 1) return false;                               /* gone from the ring */
    if ((uint32_t)((a + 15 * (int64_t)q) >> 16) + 1 >= d.n) return false;                  /* not there yet */
    if (fit.owner != e) { eq_fit_reset(); fit.owner = e; }
    float scale = (float)inv_gain / 268435456.0f, off = (float)offset / 4096.0f;           /* 2^28: levels per count */
    float v[NW];
    for (int i = 0; i < 16; i++, a += q) {
        uint32_t idx = (uint32_t)(a >> 16);
        int32_t f = (int32_t)(a >> 10 & 63), x0 = d.x[idx & MASK], dx = d.x[(idx + 1) & MASK] - x0;
        v[i] = ((float)(x0 * 64 + dx * f) / 64.0f - off) * scale;
    }
    v[16] = (float)tail / 16.0f;
    v[NW - 1] = 1.0f;
    float l = (float)level;
    for (int r = 0; r < NW; r++) {
        for (int c = r; c < NW; c++) fit.a[r][c] += v[r] * v[c];
        fit.a[r][NW] += v[r] * l;
    }
    return ++fit.n >= EQ_BLOCK && eq_fit_solve(e);
}

/* The symbol clock inside a frame. The sync places a frame's symbols to an eighth of a sample, and on a
 * quiet channel that holds for the 180 ms of a voice frame. On a simulcast system it does not: the strongest
 * transmitter changes from one moment to the next and each is a different distance away, so the symbols
 * move by up to a sample (52 us, 16 km) within a frame, and a symbol read a quarter of a sample off already
 * leans on its neighbours. Every symbol that is near one of the four levels says which way: its error
 * times the slope of the equaliser's output is the gradient of the squared error (early-late). The step
 * averages over about 50 symbols; a symbol nowhere near a level (noise, or a symbol outside the outer
 * levels the wrong way) says nothing. Only for the user with long frames: a control channel's are a fifth as
 * long at most, each with its own sync, and there the follower costs a weak signal more messages than it
 * gains a strong one (60 for 76 on the weakest of the recordings). */
static int32_t follow_step(int y, int slope)
{
    int level = y >= 32 ? 48 : y >= 0 ? 16 : y >= -32 ? -16 : -48, e = y - level;
    if (e <= -16 || e >= 16) {
        if (!(level == 48 && e < 32) && !(level == -48 && e > -32)) return 0;
    }
    return -e * slope * 5;                                  /* 0.02 samples per (level x level per sample) */
}

static void follow(int32_t *tau, int y, int slope)
{
    int32_t t = *tau + follow_step(y, slope);
    *tau = t > TAU_MAX ? TAU_MAX : t < -TAU_MAX ? -TAU_MAX : t;
}

int p25fe_slope(void) { return d.slope; }

/* What the follower would have read had it started `tau` away from where it did: the same symbols once more
 * without the samples, each moved along its own slope by the distance between the two paths (which the
 * follower's rule gives from the symbols alone). Good for half a sample: that far the equaliser's output is
 * all but straight. */
void p25fe_retrack(const int8_t *y, const int8_t *slope, int count, int tau, int8_t *out)
{
    int32_t gap = tau * 256;
    for (int i = 0; i < count; i++) {
        int v = y[i] + (int)((gap * slope[i]) >> 16);
        v = v > 112 ? 112 : v < -112 ? -112 : v;
        gap += follow_step(v, slope[i]) - follow_step(y[i], slope[i]);
        gap = gap > TAU_MAX ? TAU_MAX : gap < -TAU_MAX ? -TAU_MAX : gap;
        out[i] = (int8_t)v;
    }
}

/* The same symbol without the equaliser: its mean, in 1/16 level by the sync's gain and offset. */
static int plain_symbol(unsigned k)
{
    int64_t a = d.f_pos + (int64_t)k * d.period;
    int64_t mean = ((int64_t)integral(a, a + d.period) * d.inv_period) >> 12;      /* counts, 20.12 */
    int64_t y = ((mean - d.offset) * d.inv_gain) >> 36;
    return y > 127 ? 127 : y < -127 ? -127 : (int)y;
}

int p25fe_plain(void) { return plain_symbol(d.cur); }

/* The NID is known now, so 56 symbols of this frame are. As p25dec.py does for its plain reader: gain
 * and offset again from the outer ones among them, and where the inner levels sit from the others (this
 * receiver squeezes the outer levels of simulcast signals: the inner ones come out near 1.3). */
static void plain_fit(uint64_t word)
{
    static const int8_t level[4] = { 1, 3, -1, -3 };
    int32_t n = 24, sp = d.sync_p, spl = d.sync_pl, sl = -6, sll = 216, inner = 0, n_inner = 0;
    d.pl_gain = 4096;
    d.pl_offset = 0;
    d.pl_inner = 16 * 256;
    for (int i = 0; i < 32; i++) {
        int l = level[word >> (62 - 2 * i) & 3];
        if (l != 3 && l != -3) continue;
        n++;
        sp += d.plain[i];
        spl += d.plain[i] * l;
        sl += l;
        sll += 9;
    }
    int32_t den = n * sll - sl * sl, num = n * spl - sp * sl;       /* p = g (16 l) + o */
    if (den <= 0 || num < den * 8 || num > den * 32) return;        /* gain outside 0.5 .. 2: leave it alone */
    d.pl_gain = (int32_t)(((int64_t)den << 16) / num);
    d.pl_offset = (int32_t)(((int64_t)sp * 256 - (int64_t)num * 256 / den * sl) / n);
    for (int i = 0; i < 32; i++) {
        int l = level[word >> (62 - 2 * i) & 3];
        if (l != 1 && l != -1) continue;
        inner += (int32_t)((((int64_t)d.plain[i] * 256 - d.pl_offset) * d.pl_gain) >> 12) * l;
        n_inner++;
    }
    if (n_inner >= 8) {
        inner /= n_inner;
        d.pl_inner = inner < 154 * 16 ? 154 * 16 : inner > 435 * 16 ? 435 * 16 : inner;     /* 0.6 .. 1.7 levels */
    }
}

int p25fe_plain_map(int p)
{
    int32_t v = (int32_t)((((int64_t)p * 256 - d.pl_offset) * d.pl_gain) >> 12);   /* 1/16 level x 256 */
    int32_t mag = v < 0 ? -v : v, a = d.pl_inner;
    mag = mag <= a ? mag * 16 / a : 16 + 32 * (mag - a) / (48 * 256 - a);
    if (mag > 112) mag = 112;
    return v < 0 ? -mag : mag;
}

/* The network ID just decoded as `word`: its symbols, where the ring still holds what eq_at() reads of
 * them, go into the fit. Only when one of the two readings was within NID_GOOD bits of the word, so that
 * the word is not in doubt. */
static void eq_learn(uint64_t word)
{
    static const int8_t level[4] = { 1, 3, -1, -3 };
    if (__builtin_popcountll(d.nid ^ word) > NID_ASSIST && __builtin_popcountll(d.nid_plain ^ word) > NID_ASSIST) return;
    if (d.fly_n || eq1.trial) return;   /* a frame placed by guesswork is not where its symbols are; one fit at a time */
    uint32_t q = d.period >> 2;
    int32_t tail = 0;
    for (unsigned j = 0; j < 56; j++) {
        unsigned k = j < 35 ? j : j + 1;                    /* the status symbol sits at 35 */
        int l = level[j < 24 ? SYNC_WORD >> (46 - 2 * j) & 3 : word >> (62 - 2 * (j - 24)) & 3];
        if (j == 35) tail = tail_step(tail, d.stat_tail);
        bool was = fit.owner == &eq1 && fit.n == EQ_BLOCK - 1;
        if ((int)j >= EQ_FROM && p25fe_eq_known(&eq1, d.f_pos + (int64_t)k * d.period + d.tau, q, d.inv_gain, d.offset, (int)tail, l)) p25fe.eq_fits++;
        if (was && !fit.n) return;                          /* the block is complete, whatever came of it */
        tail = tail_step(tail, 16 * l);
    }
}

#ifdef P25VC_LEARN
p25fe_mark_t p25fe_mark(void) { return d.mark; }

bool p25fe_learn(unsigned j, p25fe_mark_t m, int level)
{
#ifndef P25FE_NOADAPT
    if (eq1.trial || !d.in_frame) return false;
    unsigned k = j + j / 35;
    if (p25fe_eq_known(&eq1, d.f_pos + (int64_t)k * d.period + (int64_t)m.tau * 1024, d.period >> 2, d.inv_gain, d.offset, m.tail, level)) {
        p25fe.eq_fits++;
        return true;
    }
#endif
    return false;
}
#endif

static void symbol_due(void)
{
    /* the last tap of symbol k reaches 2.5 symbols past its start */
    d.need = (uint32_t)((d.f_pos + d.tau + (int64_t)d.k * d.period + 10 * (int64_t)(d.period >> 2)) >> 16) + 1;
}

/* Frames follow each other at once: the next one starts where this one ends. */
void p25fe_frame_end(unsigned symbols)
{
    d.in_frame = false;
    d.exp_pos = d.f_pos + d.tau + (int64_t)symbols * d.period;
    d.exp_at = (uint32_t)((d.exp_pos + 24 * (int64_t)d.period) >> 16) + 5;
    d.expect = true;
}

static int trim(int y)
{
    y -= d.trim >> 8;
    int e = y - (y >= 32 ? 48 : y >= 0 ? 16 : y >= -32 ? -16 : -48);
    if (e > -TRIM_NEAR && e < TRIM_NEAR) d.trim += (e * 256) >> TRIM_SHIFT;
    return y;
}

#ifdef P25_TRACE
void (*p25_trace_frame)(int64_t start);
void (*p25_trace_sym)(int64_t pos, uint32_t q, int32_t inv_gain, int32_t offset, unsigned j, int y);
void (*p25_trace_truth)(unsigned j0, unsigned count, const uint8_t *dibits, int quality, int kind);
#endif

static void frame_symbol(void)
{
    unsigned k = d.k++;
    int slope, y = eq_at(d.f_pos + (int64_t)k * d.period + d.tau, &slope);
    y = trim(y);
    if ((k + 1) % 36 == 0) {                                /* a status symbol after every 35 dibits: only the tail wants it */
        P25_TRACE_HOOK(p25_trace_sym, d.f_pos + (int64_t)k * d.period + d.tau, d.period >> 2, d.inv_gain, d.offset, 0x8000u | k, y);
        if (k == 35) d.stat_tail = (int16_t)tail_decide(y);
        d.tail = tail_step(d.tail, tail_decide(y));
        symbol_due();
        return;
    }
    unsigned j = k - (k + 1) / 36;                          /* its place with the status symbols taken out */
    P25_TRACE_HOOK(p25_trace_sym, d.f_pos + (int64_t)k * d.period + d.tau, d.period >> 2, d.inv_gain, d.offset, j, y);
#ifdef P25VC_LEARN
    d.mark.tau = (int8_t)(d.tau >> 10);
    d.mark.tail = (int16_t)d.tail;
#endif
    d.tail = tail_step(d.tail, tail_decide(y));
    if (d.follow) follow(&d.tau, y, slope);
    symbol_due();
    if (j >= 56) {
        d.cur = (uint16_t)k;
        d.slope = (int8_t)slope;
        if (d.user->symbol) d.user->symbol(j, y);
        return;
    }
    /* NID: dibits 24..55 */
    d.nid = d.nid << 2 | (y >= 32 ? 1u : y >= 0 ? 0u : y >= -32 ? 2u : 3u);
    int p = plain_symbol(k);
    d.plain[j - 24] = (int8_t)p;
    d.nid_plain = d.nid_plain << 2 | (p >= 32 ? 1u : p >= 0 ? 0u : p >= -32 ? 2u : 3u);
    if (j < 55) return;
    int duid = nid_decode(d.nid);
    if (duid < 0) duid = nid_decode(d.nid_plain);           /* a signal this radio's audio path has not smeared */
    if (duid < 0) {                                         /* nothing: wait for the next sync */
        d.in_frame = false;
        if (d.fly_n) d.trk = false;                         /* we were guessing, and guessed wrong */
        return;
    }
    p25fe.nids++;
    plain_fit(p25fe_nid_word(d.nid_nac, (unsigned)duid));
#ifdef P25_TRACE
    {
        uint8_t t[56];
        uint64_t w = p25fe_nid_word(d.nid_nac, (unsigned)duid);
        for (int i = 0; i < 56; i++) t[i] = (uint8_t)(i < 24 ? SYNC_WORD >> (46 - 2 * i) & 3 : w >> (62 - 2 * (i - 24)) & 3);
        P25_TRACE_HOOK(p25_trace_truth, 0, 56, t, __builtin_popcountll(d.nid ^ w), d.fly_n ? 9 : 0);
    }
#endif
#ifndef P25FE_NOADAPT
    if (p25fe_eq_judge(&eq1, __builtin_popcountll(d.nid ^ p25fe_nid_word(d.nid_nac, (unsigned)duid)))) p25fe.eq_back++;
    eq_learn(p25fe_nid_word(d.nid_nac, (unsigned)duid));
#endif
    unsigned len = d.user && d.user->frame ? d.user->frame(duid) : 0;
    if (!len) { d.in_frame = false; return; }               /* not a frame the user reads: wait for the next sync */
    if (len != P25FE_OPEN) {
        d.len = (uint16_t)len;
        d.corr_from = (uint16_t)(len > CORR_EARLY ? len - CORR_EARLY : 0);
    }
}

/* ---------------- frame sync ---------------- */
static void set_period(uint32_t period)
{
    d.period = p25fe.period = period;
    d.inv_period = (int32_t)((1ull << 32) / period);
    for (int k = 0; k < 24; k++) d.tap[k] = (uint8_t)(((uint32_t)(23 - k) * period + 32768) >> 16);
}

/* Correlation coefficient squared (0.16) of 24 symbol values with the sync, from their sum, sum of
 * squares and (sum over the +3 symbols) - (sum over the -3 symbols). *cov gets 24^2 x the covariance. */
static uint32_t sync_rho2(int32_t sum, int64_t squares, int32_t diff, int32_t *cov)
{
    int64_t var = 24 * squares - (int64_t)sum * sum;
    *cov = 3 * (24 * diff + 2 * sum);                       /* the sync's levels add up to -6 */
    if (var <= 0) return 0;
    int64_t den = (var * SYNC_VAR24) >> 16;
    return den > 0 ? (uint32_t)((int64_t)*cov * *cov / den) : 0;
}

/* Every sample: does a sync end here? Symbol values are the four-sample sums, taken at the whole
 * sample nearest each symbol; good enough to find the peak, which sync_place() then measures properly. */
static void correlate(uint32_t n)
{
    int32_t sum = 0, diff = 0, cov;
    uint32_t squares = 0, neg = d.sync_neg;
    for (int k = 0; k < 24; k++, neg >>= 1) {
        int32_t m = d.box[(n - d.tap[k]) & BMASK];
        sum += m;
        squares += (uint32_t)(m * m);
        diff += neg & 1 ? -m : m;
    }
    cov = 3 * (24 * diff + 2 * sum);
    int64_t var = 24 * (int64_t)squares - (int64_t)sum * sum;
    /* rho^2 >= 0.65^2, without dividing: this is the common exit */
    if ((int64_t)cov * cov < (var * ((SYNC_VAR24 * RHO2_COARSE) >> 8)) >> 8) return;
    uint32_t rho = sync_rho2(sum, squares, diff, &cov);
    if (rho < RHO2_COARSE) return;
    if (!d.cand || rho > d.cand_rho) { d.cand = true; d.cand_rho = rho; d.cand_n = n; }
}

/* Two syncs a whole number of 36-symbol units apart measure the symbol period between them. Only
 * strong syncs are used: a stretch of data that merely resembles one would measure nonsense. */
static void clock_measure(int64_t start)
{
    int64_t gap = start - d.prev_sync, unit = 36 * (int64_t)d.period;
    bool had = d.have_prev;
    d.prev_sync = start;
    d.have_prev = true;
    if (!had || gap <= 0) return;
    int64_t units = (gap + unit / 2) / unit;
    if (units < 2 || units > (p25fe.locked ? 50 : d.cold_units)) return;
    if (units < 5 && !d.len) return;                        /* 180 symbols is the shortest frame that does not say its length */
    int32_t meas = (int32_t)(gap / (units * 36)), err = meas - (int32_t)(p25fe.locked ? d.period : PERIOD0);
    int32_t rel = (int32_t)(((int64_t)(err < 0 ? -err : err) << 16) / PERIOD0);    /* 0.16 */
    if (!p25fe.locked) {
        if (rel > 1050) return;                             /* 1.6 % from the usual: no radio's clock */
        p25fe.locked = true;
        d.clock_n = 1;
        d.clock_bad = 0;
        set_period((uint32_t)meas);
    } else if (rel <= 66) {                                 /* 0.1 %: average, at first evenly, then over about 8 */
        if (d.clock_n < 8) d.clock_n++;
        d.clock_bad = 0;
        set_period((uint32_t)((int32_t)d.period + err / d.clock_n));
    } else if (++d.clock_bad >= 4) {
        p25fe.locked = false;                               /* the clock we held is not this signal's */
        d.trial = 0;
        set_period(PERIOD0);
    }
}

static void frame_start(int64_t start, int32_t gain, int32_t offset);

/* A correlation peak at sample n: place the sync to 1/8 sample, and start a frame if it is one. */
static void sync_place(uint32_t n)
{
    int64_t base = ((int64_t)(n - 3) << 16) - 23 * (int64_t)d.period, start = 0;
    uint32_t best = 0;
    int32_t best_cov = 0, best_sum = 0;
    for (int i = -10; i <= 10; i++) {
        int64_t a = base + i * 8192;
        int32_t sum = 0, diff = 0, cov;
        int64_t squares = 0;
        for (int k = 0; k < 24; k++, a += d.period) {
            int32_t v = integral(a, a + d.period) >> 4;     /* counts x samples x 16 */
            sum += v;
            squares += (int64_t)v * v;
            diff += d.sync_neg >> k & 1 ? -v : v;
        }
        uint32_t rho = sync_rho2(sum, squares, diff, &cov);
        if (rho > best) { best = rho; best_cov = cov; best_sum = sum; start = base + i * 8192; }
    }
    if (best < RHO2_SYNC) return;
    if (d.in_frame) {
        /* a frame is being read: the next one starts a multiple of 36 symbols after it, or this is data
         * that looks like a sync (unless it is too good for that: then we are the ones who are wrong) */
        int64_t gap = start - d.f_pos, unit = 36 * (int64_t)d.period, units = (gap + unit / 2) / unit;
        int64_t off = gap - units * unit;
        if (off < 0) off = -off;
        if ((units < 5 || off > 3 * (int64_t)d.period / 2) && best < RHO2_STRONG) return;
    }
    /* least-squares gain and offset of the symbol means against the sync's levels (p25dec.py sync_fit) */
    int64_t gain = (int64_t)best_cov * (1 << 24) / ((int64_t)SYNC_VAR24 * d.period);
    if (gain > -1024 && gain < 1024) return;                /* under a quarter count per level: nothing to read */
    if (gain > 0x7FFFFFF || gain < -0x7FFFFFF) return;
    int32_t offset = (int32_t)((int64_t)best_sum * (1 << 28) / (384 * (int64_t)d.period) + gain / 4);
    if (best >= RHO2_STRONG) clock_measure(start);
    d.fly_n = 0;
    d.trk = true;
    d.trk_gain = (int32_t)gain;
    d.trk_offset = offset;
    p25fe.syncs++;
#ifndef P25FE_NOADAPT
    if (p25fe_eq_lost(&eq1)) p25fe.eq_back++;
#endif
    frame_start(start, (int32_t)gain, offset);
}

static void frame_start(int64_t start, int32_t gain, int32_t offset)
{
    d.expect = false;
    d.offset = offset;
    d.inv_gain = (int32_t)((1ll << 40) / gain);
    p25fe.level = (uint16_t)((gain < 0 ? -gain : gain) >> 8 > 0xFFFF ? 0xFFFF : (gain < 0 ? -gain : gain) >> 8);
    d.f_pos = start;
    d.tau = 0;
    p25fe.frame_at = (uint32_t)(start >> 16) - (d.n - p25fe.samples);
    d.k = 24;
    d.len = 0;
    d.corr_from = CORR_FROM;
    d.nid = 0;
    d.in_frame = true;
    d.sync_p = d.sync_pl = 0;
    for (unsigned k = 0; k < 24; k++) {
        int v = plain_symbol(k);
        d.sync_p = (int16_t)(d.sync_p + v);
        d.sync_pl = (int16_t)(d.sync_pl + (d.sync_neg >> k & 1 ? -3 * v : 3 * v));
    }
    d.last_sync = p25fe.samples;
    d.tail = 0;                                             /* the tail through the sync, whose levels are known */
    d.trim = 0;
    for (unsigned k = 0; k < 24; k++) d.tail = tail_step(d.tail, d.sync_neg >> k & 1 ? -48 : 48);
    P25_TRACE_HOOK(p25_trace_frame, start);
#ifdef P25_TRACE
    for (unsigned k = 0; k < 24; k++) P25_TRACE_HOOK(p25_trace_sym, start + (int64_t)k * d.period, d.period >> 2, d.inv_gain, d.offset, k, 0);
#endif
    symbol_due();
}

/* ---------------- the stream ---------------- */
void p25fe_reset(void)
{
    const p25fe_user_t *user = d.user;
    bool keep = d.keep_nac, fol = d.follow;
    uint8_t cold = d.cold_units;
    memset(&p25fe, 0, sizeof p25fe);
    memset(&d, 0, sizeof d);
    d.user = user;
    d.keep_nac = keep;
    d.follow = fol;
    d.cold_units = cold ? cold : COLD_UNITS;
    d.n = 4096;                                             /* so that nothing ever reaches back before sample 0 */
    for (int k = 0; k < 24; k++)
        if ((SYNC_WORD >> (46 - 2 * k) & 3) == 3) d.sync_neg |= 1u << k;
    set_period(PERIOD0);
}

void p25fe_gap(void)
{
    d.in_frame = d.cand = d.have_prev = d.trk = d.expect = false;
}

void p25fe_use(const p25fe_user_t *user, bool keep_nac, bool long_frames)
{
    d.user = user;
    d.keep_nac = keep_nac;
    d.cold_units = long_frames ? COLD_LONG : COLD_UNITS;
    d.follow = long_frames;
    p25fe_gap();
}

/* No sync for a second and no clock held: the radio's oscillator may be further off than the running
 * correlation tolerates, so try the period 0.6 and 1.2 % either side of the usual one in turn. */
static void clock_hunt(void)
{
    static const int16_t trial[5] = { 0, -1577, 1577, -3155, 3155 };
    d.trial = (uint8_t)((d.trial + 1) % 5);
    set_period((uint32_t)((int32_t)PERIOD0 + trial[d.trial]));
    d.have_prev = false;
}

/* ---------------- for the other kind of signal (p25p2.c) ---------------- */
/* One sample into the ring without reading it as Phase 1: the ring and the sample clock go on (and the
 * symbol clock stays what the control channel taught), the frame in progress is forgotten. */
uint32_t p25fe_put(int v)
{
    if (!d.sync_neg) p25fe_reset();
    uint32_t n = d.n++;
    if (v > 2047) v = 2047;
    if (v < -2048) v = -2048;
    d.x[n & MASK] = (int16_t)v;
    d.box[n & BMASK] = (int16_t)(v + d.x[(n - 1) & MASK] + d.x[(n - 2) & MASK] + d.x[(n - 3) & MASK]);
    p25fe.samples++;
    d.in_frame = d.cand = d.expect = false;
    return n;
}

unsigned p25fe_ring(const int16_t **x) { *x = d.x; return MASK; }
int32_t p25fe_integral(int64_t a, int64_t b) { return integral(a, b); }

void p25fe_feed(const int16_t *samples, int count)
{
    if (!d.sync_neg) p25fe_reset();
    for (int i = 0; i < count; i++) {
        uint32_t n = d.n++;
        int v = samples[i];
        if (v > 2047) v = 2047;
        if (v < -2048) v = -2048;
        d.x[n & MASK] = (int16_t)v;
        d.box[n & BMASK] = (int16_t)(v + d.x[(n - 1) & MASK] + d.x[(n - 2) & MASK] + d.x[(n - 3) & MASK]);
        p25fe.samples++;
        if (!d.in_frame || d.k >= d.corr_from) correlate(n);
        if (d.cand && n - d.cand_n >= 3) {                  /* past the peak, and the samples around it are in */
            d.cand = false;
            sync_place(d.cand_n);
        }
        if (d.expect && (int32_t)(n - d.exp_at) >= 0) {
            /* No sync where the next frame starts: a burst of noise over those 24 symbols, most likely.
             * Read on from where it must be with the levels we had; its NID says whether that was right. */
            d.expect = false;
            if (!d.in_frame && d.trk && d.fly_n < FLY_MAX) { d.fly_n++; frame_start(d.exp_pos, d.trk_gain, d.trk_offset); }
        }
        while (d.in_frame && (int32_t)(n - d.need) >= 0) {
            frame_symbol();
            if (d.in_frame && d.len && d.k >= d.len) p25fe_frame_end(d.len);
        }
        if (p25fe.samples % P25FE_RATE == 0) {
            if (d.user && d.user->second) d.user->second();
            if (!p25fe.locked && p25fe.samples - d.last_sync >= P25FE_RATE) clock_hunt();
        }
    }
}
