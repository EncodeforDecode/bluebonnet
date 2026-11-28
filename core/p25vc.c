/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* P25 Phase 1 voice channel decoder, streaming and integer only. The front end (p25fe.c) finds the frames
 * and hands over their symbols one at a time; this file reads the five kinds a voice channel carries.
 * tools/p25dec.py (decode_voice), tools/p25_imbe.py and tools/p25voice.py (VoiceDecoder) are the reference,
 * and name the open-source implementation each table and layout was taken from.
 *
 *   HDU     36 words of Golay(18,6) under Reed-Solomon(36,20): talkgroup, encryption algorithm and key.
 *   LDU1/2  180 ms of speech: nine IMBE frames of 144 bits (72 symbols), each decoded as its last symbol
 *           arrives: de-interleave into eight vectors, Golay(23,12) on the first, whose 12 bits seed the
 *           pseudo-random sequence that unscrambles the other six (3 x Golay, 3 x Hamming(15,11)), the
 *           last 7 bits as they are. 88 information bits and the number of bits corrected.
 *           Between the frames, 24 words of Hamming(10,6) under Reed-Solomon: in an LDU1 the link control
 *           (talkgroup, source, service options; RS(24,12)), in an LDU2 the encryption sync (algorithm,
 *           key; RS(24,16)). They are complete after the seventh frame.
 *   TDU, TDULC   the end of the call. A TDULC's link control is not read.
 *
 * Which frames to believe (VoiceDecoder._errs2, "default"): a frame with 10 or more corrected bits, or any
 * frame while the smoothed error rate is above 8.75 %, is handed over as P25VC_ERRS_BAD and the voice
 * decoder repeats the one before; random bits show about 14 corrections, and a wrong first vector
 * scrambles the others so that they do too.
 * A frame the equaliser read with more than two corrections is read again in up to ten other ways and the
 * reading with the fewest corrections kept (voice_done(): the baseline taken out, the plain symbol means,
 * the symbol clock started elsewhere); the words under a Reed-Solomon code are collected two ways and the
 * plain reading tried when the equalised one does not decode (a signal that did not come through this
 * radio's audio path, such as some of the tests', reads wrongly through the equaliser wherever it holds one
 * level for long: a link control full of zeros).
 * The filler this system sends after a speaker's last word is handed over as silence (is_fill()), and in a
 * call the front end is told which frame comes next, for when a fade takes its network ID (on_expect()).
 * LDUs that never arrived (one to three in a row) are bridged with frames marked lost, so that the sound
 * keeps its timing; after a longer hole the next LDU starts a new call.
 *
 * What the Python decoder does and this does not: the frames of an LDU cut off by the start of the
 * capture, the link control of a TDULC, and the low speed data. */
#include <string.h>
#include "p25vc.h"
#include "p25ecc.h"

#define golay23(w, fixed)       p25_golay23(w, fixed)             /* shared with Phase 2: p25ecc.c */
#define rs_decode(w, n, roots)  p25_rs_decode(w, n, roots, 0, 0)

p25vc_t p25vc;
void (*p25vc_on_frame)(const uint8_t *bits, int errs, bool first);
void (*p25vc_on_unit)(int duid, uint32_t sample, bool decoded);

#define LDU_SYMBOLS 864
#define ER_MUTE     87500u              /* smoothed error rate above which nothing is believed, x 10^6 */
#define RETRY_ABOVE 2                   /* corrections in a frame from which other readings of it are tried too */
/* For the tests only (-DP25VC_SKEW=36): every voice frame is taken this many dibits late, which makes each
 * of them noise with exactly the real signal's statistics; whatever is believed then is believed wrongly. */
#ifndef P25VC_SKEW
#define P25VC_SKEW  0
#endif

static struct {
    uint8_t  duid;                      /* the frame being read */
    bool     in_call, have_end, first;
    uint8_t  vf;                        /* LDU: the voice frame being collected, 0..8 */
    uint8_t  n_hex;
    uint32_t acc, acc2;                 /* bits of the word being collected: equalised, and plain */
    uint32_t c[8];                      /* the voice frame's vectors as sent, de-interleaved */
    int8_t   y[72];                     /* its symbols as the equaliser read them, 1/16 level */
    int8_t   slope[72];                 /* ... and how each changes with the symbol clock (p25fe_slope) */
    int8_t   plain[72];                 /* ... and as plain means */
#ifdef P25VC_LEARN
    p25fe_mark_t mark[72];              /* ... and what the front end needs to learn from them (p25fe_learn) */
#endif
    uint8_t  hex[36];                   /* 6-bit words under the Reed-Solomon code */
    uint8_t  hex2[36];                  /* ... as the plain symbol means read them */
    uint32_t er;                        /* smoothed error rate x 10^6 (OP25 software_imbe_decoder.cc: ER) */
    uint32_t last_end;                  /* p25fe.samples where the last LDU ended */
    uint32_t unit_at;
} v;

/* ---------------- tables ---------------- */
/* Where each bit of a voice frame as sent belongs: vector << 5 | bit number in the vector (its top bit is
 * sent first). tools/p25_imbe.py AIR_TO_VECTOR, which is DSD's interleave schedule (iW, iX, iY, iZ). */
static const uint8_t air[144] = {
    22, 53, 84, 115, 138, 161, 52, 21, 114, 83, 160, 137, 20, 51, 82, 113, 136, 206, 50, 19, 112, 81, 205, 135,
    18, 49, 80, 111, 134, 204, 48, 17, 110, 79, 203, 133, 16, 47, 78, 109, 132, 202, 46, 15, 108, 77, 201, 131,
    14, 45, 76, 107, 130, 200, 44, 13, 106, 75, 199, 129, 12, 43, 74, 105, 128, 198, 42, 11, 104, 73, 197, 174,
    10, 41, 72, 103, 173, 196, 40, 9, 102, 71, 195, 172, 8, 39, 70, 101, 171, 194, 38, 7, 100, 69, 193, 170,
    6, 37, 68, 99, 169, 192, 36, 5, 98, 67, 230, 168, 4, 35, 66, 97, 167, 229, 34, 3, 96, 65, 228, 166,
    2, 33, 64, 142, 165, 227, 32, 1, 141, 118, 226, 164, 0, 86, 117, 140, 163, 225, 85, 54, 139, 116, 224, 162 };
/* Dibit (status symbols not counted) at which each voice frame of an LDU starts; the link control words
 * are the 20 dibits from 200 + 92 i (p25_imbe.VOICE_STARTS, p25_tables.LDU_LC_STARTS, in bits there). */
static const uint16_t voice_at[9] = { 56, 128, 220, 312, 404, 496, 588, 680, 768 };
#define LC_AT    200
#define LC_EVERY 92
/* Hamming(15,11): mbelib's four checks as masks over the word, and the bit a syndrome points at. */
static const uint16_t ham15_check[4] = { 0x7F08, 0x78E4, 0x66D2, 0x55B1 };
static const uint8_t ham15_bit[16] = { 15, 0, 1, 4, 2, 5, 6, 7, 3, 8, 9, 10, 11, 12, 13, 14 };
/* Hamming(10,6,3): parity of each 6-bit value, and the data bit a syndrome flips (OP25 op25_hamming.h). */
static const uint8_t ham10_par[64] = {
    0, 12, 3, 15, 7, 11, 4, 8, 11, 7, 8, 4, 12, 0, 15, 3, 13, 1, 14, 2, 10, 6, 9, 5, 6, 10, 5, 9, 1, 13, 2, 14,
    14, 2, 13, 1, 9, 5, 10, 6, 5, 9, 6, 10, 2, 14, 1, 13, 3, 15, 0, 12, 4, 8, 7, 11, 8, 4, 11, 7, 15, 3, 12, 0 };
static const uint8_t ham10_fix[16] = { 0, 0, 0, 2, 0, 0, 0, 4, 0, 0, 0, 8, 1, 16, 32, 0 };
/* ---------------- error correction ---------------- */
#define BITS(x) __builtin_popcount(x)

static unsigned hamming15(unsigned w, int *fixed)
{
    unsigned s = 0;
    for (int i = 0; i < 4; i++) s = s << 1 | (BITS(w & ham15_check[i]) & 1);
    *fixed = s != 0;
    if (s) w ^= 1u << ham15_bit[s];
    return w >> 4;
}

static uint8_t hamming10(unsigned word)                    /* 6 data bits, then 4 parity */
{
    unsigned data = word >> 4;
    return (uint8_t)(data ^ ham10_fix[ham10_par[data] ^ (word & 15)]);
}

/* The words collected, through their code: as the equaliser read them, or else as the plain means did. */
static bool words_decode(int n, int roots)
{
    if (rs_decode(v.hex, n, roots) >= 0) return true;
    memcpy(v.hex, v.hex2, (size_t)n);
    return rs_decode(v.hex, n, roots) >= 0;
}

static uint32_t hex_bits(int at, int count)                /* `count` bits from bit `at` of the 6-bit words */
{
    uint32_t out = 0;
    for (int i = at; i < at + count; i++) out = out << 1 | (v.hex[i / 6] >> (5 - i % 6) & 1);
    return out;
}

/* ---------------- one voice frame ---------------- */
/* The eight vectors as sent -> 88 bits; returns the bits corrected, *data = how many were information bits. */
static int vectors_decode(const uint32_t *c, uint8_t *out, int *data)
{
    static const uint8_t width[8] = { 12, 12, 12, 12, 11, 11, 11, 7 };
    uint16_t u[8];
    int errs = 0, fixed, at = 0;
    u[0] = (uint16_t)golay23(c[0], &fixed);
    errs += fixed;
    *data = BITS(u[0] ^ (c[0] >> 11));
    /* mbelib mbe_demodulateImbe7200x4400Data: pr[0] = 16 u0, pr[n] = 173 pr[n-1] + 13849 mod 65536; the
     * top bit of pr[n] unscrambles the n-th bit of c1..c6 (114 in all), c1's first bit first */
    uint32_t pr = 16u * u[0];
    for (int i = 1; i < 7; i++) {
        int n = i < 4 ? 23 : 15;
        uint32_t mask = 0;
        for (int k = 0; k < n; k++) {
            pr = (173 * pr + 13849) & 0xFFFF;
            mask = mask << 1 | pr >> 15;
        }
        uint32_t w = c[i] ^ mask;
        u[i] = (uint16_t)(i < 4 ? golay23(w, &fixed) : hamming15(w, &fixed));
        errs += fixed;
        *data += BITS(u[i] ^ (w >> (i < 4 ? 11 : 4)));
    }
    u[7] = (uint16_t)c[7];
    memset(out, 0, P25VC_BYTES);
    for (int i = 0; i < 8; i++)
        for (int k = width[i] - 1; k >= 0; k--, at++)
            if (u[i] >> k & 1) out[at >> 3] |= (uint8_t)(0x80 >> (at & 7));
    return errs;
}

#if defined P25VC_LEARN || defined P25_TRACE
/* The other way: 88 bits -> the eight vectors they were sent as (the code words again, under the same
 * scrambling), and from those the dibit of each of the frame's 72 symbols. */
static void vectors_encode(const uint8_t *bits, uint32_t *c)
{
    static const uint8_t width[8] = { 12, 12, 12, 12, 11, 11, 11, 7 };
    unsigned u[8], at = 0;
    for (int i = 0; i < 8; i++) {
        u[i] = 0;
        for (int k = 0; k < width[i]; k++, at++) u[i] = u[i] << 1 | (bits[at >> 3] >> (7 - (at & 7)) & 1);
    }
    c[0] = p25_golay23_encode(u[0]);
    uint32_t pr = 16u * u[0];
    for (int i = 1; i < 7; i++) {
        int n = i < 4 ? 23 : 15;
        uint32_t mask = 0, w;
        for (int k = 0; k < n; k++) {
            pr = (173 * pr + 13849) & 0xFFFF;
            mask = mask << 1 | pr >> 15;
        }
        if (i < 4) w = p25_golay23_encode(u[i]);
        else {
            w = u[i] << 4;
            for (int b = 0; b < 4; b++) w |= (uint32_t)(BITS(w & ham15_check[b]) & 1) << (3 - b);
        }
        c[i] = w ^ mask;
    }
    c[7] = u[7];
}

static unsigned vector_dibit(const uint32_t *c, unsigned p)
{
    unsigned a = air[2 * p], b = air[2 * p + 1];
    return (c[a >> 5] >> (a & 31) & 1) << 1 | (c[b >> 5] >> (b & 31) & 1);
}

#endif

#ifdef P25VC_LEARN
/* An experiment, not built: the equaliser learning from the voice frames themselves. A frame whose error
 * correction had nothing to do is known symbol by symbol (vectors_encode: its code words again, under the
 * same scrambling): 66 symbols in every 20 ms with every succession of levels the speech makes, where the
 * sync and network ID give 56 in 180 ms, half of them in long runs of the outer levels. The symbols that carry
 * the last vector's 7 bits are left out (no code covers them); the ring (p25fe.c RING) must then hold a whole
 * voice frame, 512 samples, and this decoder the place and tail of each symbol: 728 bytes more.
 * Measured 2026-11-26 with the tail in place (tools/p25eval.py): site A 0.64 % unusable with the network
 * IDs alone, 0.70 % with this as well; site B 7.9 / 7.5 % against 9.3 / 8.5 %; with noise added no better, and
 * no faster from the built-in taps (frames do not decode cleanly until the network IDs have taught the
 * equaliser). Frames taken as known that were wrong (against the same frame of the clean recording; noise of
 * 0.7 and 1 level rms added): with 0 corrections none in 5900, with 1 correction 0.4 % and 3 %. */
#ifndef LEARN_MAX
#define LEARN_MAX 0                     /* corrections up to which a frame is taken as known */
#endif
static void learn(const uint8_t *bits)
{
    static const int8_t level[4] = { 1, 3, -1, -3 };
    uint32_t c[8];
    vectors_encode(bits, c);
    for (unsigned p = 0; p < 72; p++) {
        if (air[2 * p] >> 5 == 7 || air[2 * p + 1] >> 5 == 7) continue;
        if (p25fe_learn(voice_at[v.vf] + p, v.mark[p], level[vector_dibit(c, p)])) return;
    }
}
#endif

#ifndef P25VC_WRAP_AT
#define P25VC_WRAP_AT 64
#endif
static unsigned dibit_of(int y)                             /* 1/16 level -> dibit: +3 01, +1 00, -1 10, -3 11 */
{
#ifdef P25VC_WRAP
    /* A phase-modulated transmitter (simulcast sites, and every site that also carries Phase 2) steps the
     * phase by +-1 or +-3 quarter turns per symbol, and the discriminator sometimes goes the long way round:
     * a step of +3 arrives as -5, eight levels off. Nothing is sent beyond +-3, so what reads beyond +-4 is
     * such a step and is brought back by a whole turn. */
    if (y > P25VC_WRAP_AT) y -= 128;
    else if (y < -P25VC_WRAP_AT) y += 128;
#endif
    return y >= 32 ? 1u : y >= 0 ? 0u : y >= -32 ? 2u : 3u;
}

static void vector_put(uint32_t *c, unsigned p, unsigned dibit)
{
    unsigned a = air[2 * p], b = air[2 * p + 1];
    c[a >> 5] |= (uint32_t)(dibit >> 1) << (a & 31);
    c[b >> 5] |= (uint32_t)(dibit & 1) << (b & 31);
}

/* The baseline under a stretch of symbols, taken out. On the simulcast system this was written against, the
 * four levels keep their spacing but move together, by up to a level for a few milliseconds at a time
 * (after every deep fade, as far as can be told), and a frame read with fixed thresholds then fails although
 * its eye is open. For every four symbols the offset is chosen that brings the 24 symbols around them closest
 * to levels two apart (tried in steps of 1/8 level up to one level either way, a small price on large
 * offsets so that a clean stretch stays where it is), and then every symbol loses what is left of the mean
 * error of the symbols near a level around it. How far a symbol is from the nearest level depends only on
 * the symbol less the offset modulo two levels: one table look-up for each of the 17 x 72 tries. */
#define BASE_W     12                   /* symbols either side */
#define BASE_MAX   16                   /* offsets tried: up to this, 1/16 level */
#define BASE_STEP  2
#define BASE_EVERY 4                    /* symbols that share an offset */
static void baseline(const int8_t *y, int8_t *out)
{
    static const uint8_t square[32] = { 0, 1, 4, 9, 16, 25, 36, 49, 64, 81, 100, 121, 144, 169, 196, 225,
                                        255, 225, 196, 169, 144, 121, 100, 81, 64, 49, 36, 25, 16, 9, 4, 1 };
    uint16_t sum[73], best[72 / BASE_EVERY];
    int8_t off[72 / BASE_EVERY];
    for (int g = 0; g < 72 / BASE_EVERY; g++) best[g] = 0xFFFF;
    for (int c = -BASE_MAX; c <= BASE_MAX; c += BASE_STEP) {
        sum[0] = 0;
        for (int i = 0; i < 72; i++) sum[i + 1] = (uint16_t)(sum[i] + square[(unsigned)(y[i] - 16 - c) & 31]);
        int price = (c < 0 ? -c : c) * 21;                  /* 0.02 level^2 per level, x 64 */
        for (int g = 0; g < 72 / BASE_EVERY; g++) {
            int mid = g * BASE_EVERY + BASE_EVERY / 2, lo = mid > BASE_W ? mid - BASE_W : 0, hi = mid + BASE_W < 72 ? mid + BASE_W : 72;
            unsigned cost = (unsigned)(sum[hi] - sum[lo]) + (unsigned)((price * (hi - lo)) >> 6);
            if (cost < best[g]) { best[g] = (uint16_t)cost; off[g] = (int8_t)c; }
        }
    }
    int16_t *esum = (int16_t *)sum;                         /* the first pass's sums are done with */
    uint8_t n[73];
    esum[0] = 0;
    n[0] = 0;
    for (int i = 0; i < 72; i++) {
        int v = y[i] - off[i / BASE_EVERY], e = v - (v >= 32 ? 48 : v >= 0 ? 16 : v >= -32 ? -16 : -48);
        bool near = e > -13 && e < 13;
        esum[i + 1] = (int16_t)(esum[i] + (near ? e : 0));
        n[i + 1] = (uint8_t)(n[i] + near);
    }
    for (int i = 0; i < 72; i++) {
        int lo = i > BASE_W ? i - BASE_W : 0, hi = i + BASE_W + 1 < 72 ? i + BASE_W + 1 : 72;
        int count = n[hi] - n[lo], v = y[i] - off[i / BASE_EVERY] - (esum[hi] - esum[lo]) / (count < 4 ? 4 : count);
        out[i] = (int8_t)(v > 127 ? 127 : v < -127 ? -127 : v);
    }
}

/* One reading of the frame through the error correction; kept if it needs fewer corrections than the best so far. */
typedef struct { uint8_t bits[P25VC_BYTES]; int errs, data; } reading_t;

static void reading_try(reading_t *r, const int8_t *y)
{
    uint32_t c[8] = { 0 };
    uint8_t bits[P25VC_BYTES];
    int data, errs;
    for (unsigned p = 0; p < 72; p++) vector_put(c, p, dibit_of(y[p]));
    errs = vectors_decode(c, bits, &data);
    if (errs < r->errs) { r->errs = errs; r->data = data; memcpy(r->bits, bits, sizeof bits); }
}

/* A frame that needs more than two corrections is read again, and the reading with the fewest corrections
 * kept: with the baseline taken out; from the plain symbol means (a signal that did not come through this
 * radio's audio path); and as the clock follower would have read it starting a quarter and half a sample
 * to either side (p25fe_retrack: a fade leads it astray, and it holds on to the wrong place as happily as to
 * the right one), each with and without the baseline. Noise read eleven ways is still noise: a frame of it
 * comes out with 10 corrections or more whichever way it is read (the tests hold that: none in 1900), and
 * none of this is done for a frame that reads well, which most do. */
static const int8_t retry_tau[4] = { 64, -64, 127, -128 }; /* 1/256 sample */

/* What the transmitters of the system this was written against (a regional simulcast system) put in the voice frames
 * left over in a call's last LDU once the speaker has let go: the same 144 bits every time, on every
 * talkgroup, and not a code word (15 corrections, were it read as one). It follows the coder's own silence
 * frames and means the same, so that is what is handed over: the eight vectors as sent, and the 88 bits of a
 * silence frame (pitch code 216, nothing else). Up to 12 of its bits may be wrong. */
static const uint32_t fill_c[8] = { 0x3E4628, 0x79E182, 0x1F1611, 0x54A2FC, 0x5562, 0x2082, 0x221E, 0 };
static const uint8_t silence[P25VC_BYTES] = { 0xD8 };

static bool is_fill(const uint32_t *c)
{
    int diff = 0;
    for (int i = 0; i < 8; i++) diff += BITS(c[i] ^ fill_c[i]);
    return diff <= 12;
}

static void voice_done(void)
{
    reading_t r;
    int8_t y[72];
    if (is_fill(v.c)) {
        p25vc.frames++;
        p25vc.fill++;
        p25vc.last_voice = p25fe.samples;
        if (p25vc_on_frame) p25vc_on_frame(silence, 0, v.first);
        v.first = false;
        return;
    }
    r.errs = vectors_decode(v.c, r.bits, &r.data);
#ifdef P25_TRACE
    int first_errs = r.errs;
#endif
    bool retry = v.er <= ER_MUTE;                           /* above it nothing will be believed, however it reads */
    if (retry && r.errs > RETRY_ABOVE) {
        baseline(v.y, y);
        reading_try(&r, y);
    }
    if (retry && r.errs > RETRY_ABOVE) {
        for (unsigned p = 0; p < 72; p++) y[p] = (int8_t)p25fe_plain_map(v.plain[p]);
        reading_try(&r, y);
    }
    for (int i = 0; retry && i < 4 && r.errs > RETRY_ABOVE; i++) {
        int8_t y2[72];
        p25fe_retrack(v.y, v.slope, 72, retry_tau[i], y);
        reading_try(&r, y);
        if (r.errs <= RETRY_ABOVE) break;
        baseline(y, y2);
        reading_try(&r, y2);
    }
    int errs = r.errs, data = r.data;
    const uint8_t *bits = r.bits;
#ifdef P25_TRACE
    {
        uint32_t c[8];
        uint8_t t[72];
        vectors_encode(bits, c);
        for (unsigned p = 0; p < 72; p++) t[p] = (uint8_t)vector_dibit(c, p);
        P25_TRACE_HOOK(p25_trace_truth, voice_at[v.vf], 72, t, errs, 100 + v.vf + 16 * (first_errs < 63 ? first_errs : 63));
    }
#endif
#ifdef P25VC_LEARN
    if (errs <= LEARN_MAX && !P25VC_SKEW) learn(bits);
#endif
    v.er = v.er * 19 / 20 + 365u * (unsigned)errs;
    if (v.er > ER_MUTE || errs >= 10) data = P25VC_ERRS_BAD;
    p25vc.frames++;
    p25vc.fec += (unsigned)errs;
    if (data > 5) p25vc.bad++;                              /* imbe_decode's own limit */
    p25vc.last_voice = p25fe.samples;
    if (p25vc_on_frame) p25vc_on_frame(bits, data, v.first);
    v.first = false;
}

/* ---------------- the frames ---------------- */
static void call_begin(void)
{
    p25vc.have = 0;
    p25vc.tg = p25vc.keyid = 0;
    p25vc.src = 0;
    p25vc.algid = p25vc.opts = 0;
    p25vc.es_ok = p25vc.es_bad = 0;
    p25vc.calls++;
    v.in_call = v.first = true;
    v.er = 0;
}

static void unit(bool decoded)
{
    if (p25vc_on_unit) p25vc_on_unit(v.duid, v.unit_at, decoded);
}

static void hdu_done(void)
{
    bool ok = words_decode(36, 16);
    if (ok) {                                               /* 72 bits MI, 8 MFID, 8 ALGID, 16 KID, 16 talkgroup */
        p25vc.algid = (uint8_t)hex_bits(80, 8);
        p25vc.keyid = (uint16_t)hex_bits(88, 16);
        p25vc.tg = (uint16_t)hex_bits(104, 16);
        p25vc.have |= P25VC_ALG | (p25vc.tg ? P25VC_TG : 0);
    }
    unit(ok);
}

static void lc_done(void)
{
    bool ok;
    if (v.duid == P25_LDU1) {
        ok = words_decode(24, 12);
        if (!ok) p25vc.lc_bad++;
        else {
            p25vc.lc_ok++;
            if (hex_bits(0, 8) == 0) {                      /* group voice channel user: options, talkgroup, source */
                /* another talkgroup than before: two calls back to back and no terminator heard. What the
                 * first one said about itself (its encryption) does not hold for this one */
                if ((p25vc.have & P25VC_TG) && p25vc.tg != (uint16_t)hex_bits(32, 16)) call_begin();
                p25vc.opts = (uint8_t)hex_bits(16, 8);
                p25vc.tg = (uint16_t)hex_bits(32, 16);
                p25vc.src = hex_bits(48, 24);
                p25vc.have |= P25VC_TG | P25VC_LC;
            }
        }
    } else {
        ok = words_decode(24, 8);
        if (!ok) p25vc.es_bad++;
        else {                                              /* 72 bits MI, 8 ALGID, 16 KID */
            p25vc.es_ok++;
            p25vc.algid = (uint8_t)hex_bits(72, 8);
            p25vc.keyid = (uint16_t)hex_bits(80, 16);
            p25vc.have |= P25VC_ALG;
        }
    }
#ifdef P25_TRACE
    if (ok) {
        for (int w = 0; w < 24; w++) {
            unsigned word = (unsigned)v.hex[w] << 4 | ham10_par[v.hex[w]];
            uint8_t t[5];
            for (int i = 0; i < 5; i++) t[i] = (uint8_t)(word >> (8 - 2 * i) & 3);
            P25_TRACE_HOOK(p25_trace_truth, LC_AT + LC_EVERY * (unsigned)(w / 4) + 5u * (unsigned)(w % 4), 5, t, 0, v.duid == P25_LDU1 ? 20 : 21);
        }
    }
#endif
    unit(ok);
}

static unsigned on_frame(int duid)
{
    v.duid = (uint8_t)duid;
    v.unit_at = p25fe.frame_at;
    v.n_hex = 0;
    p25vc.last_frame = p25fe.samples;
    if (duid == P25_HDU) {
        p25vc.hdus++;
        call_begin();
        v.have_end = false;
        return 396;
    }
    if (duid == P25_TDU || duid == P25_TDULC) {
        p25vc.ends++;
        v.in_call = v.have_end = false;
        unit(true);
        return duid == P25_TDU ? 72 : 216;
    }
    if (duid != P25_LDU1 && duid != P25_LDU2) return 0;
    uint32_t length = (uint32_t)(((uint64_t)LDU_SYMBOLS * p25fe.period) >> 16);
    int32_t gap = v.have_end ? (int32_t)(p25fe.frame_at - v.last_end) : 0;
    if (!v.in_call || gap > (int32_t)(length * 33 / 10)) call_begin();     /* no header heard, or a long silence */
    else if (gap > (int32_t)(length / 2)) {
        /* LDUs that never arrived: let the voice decoder repeat (and then mute) across the hole */
        unsigned lost = 9u * (((uint32_t)gap + length / 2) / length);
        p25vc.lost += lost;
        while (lost-- && p25vc_on_frame) p25vc_on_frame(0, P25VC_ERRS_BAD, false);
    }
    p25vc.ldus++;
    v.last_end = p25fe.frame_at + length;
    v.have_end = true;
    v.vf = 0;
    memset(v.c, 0, sizeof v.c);
    return LDU_SYMBOLS;
}

static void on_symbol(unsigned j, int y)
{
    unsigned dibit = dibit_of(y);
    if (v.duid == P25_HDU) {                                /* 36 words of 18 bits from dibit 56 */
        unsigned i = j - 56;
        if (i >= 36 * 9) return;
        v.acc = v.acc << 2 | dibit;
        v.acc2 = v.acc2 << 2 | dibit_of(p25fe_plain_map(p25fe_plain()));
        if (i % 9 != 8) return;
        int fixed;
        v.hex[v.n_hex] = (uint8_t)(golay23((v.acc & 0x3FFFF) >> 1, &fixed) & 63);     /* (18,6): the top six data bits are not sent */
        v.hex2[v.n_hex++] = (uint8_t)(golay23((v.acc2 & 0x3FFFF) >> 1, &fixed) & 63);
        if (v.n_hex == 36) hdu_done();
        return;
    }
    if (v.duid != P25_LDU1 && v.duid != P25_LDU2) return;
    if (v.vf < 9 && j >= voice_at[v.vf] + P25VC_SKEW) {
        unsigned p = j - voice_at[v.vf] - P25VC_SKEW;
        if (p >= 72) return;
        vector_put(v.c, p, dibit);
        v.y[p] = (int8_t)y;
        v.slope[p] = (int8_t)p25fe_slope();
        v.plain[p] = (int8_t)p25fe_plain();
#ifdef P25VC_LEARN
        v.mark[p] = p25fe_mark();
#endif
        if (p < 71) return;
        voice_done();
        v.vf++;
        memset(v.c, 0, sizeof v.c);
        return;
    }
    unsigned r = j - LC_AT;
    if (j < LC_AT || r / LC_EVERY >= 6 || r % LC_EVERY >= 20 || v.n_hex >= 24) return;    /* the rest: low speed data */
    v.acc = v.acc << 2 | dibit;
    v.acc2 = v.acc2 << 2 | dibit_of(p25fe_plain_map(p25fe_plain()));
    if (r % LC_EVERY % 5 != 4) return;
    v.hex[v.n_hex] = hamming10(v.acc & 0x3FF);
    v.hex2[v.n_hex++] = hamming10(v.acc2 & 0x3FF);
    if (v.n_hex == 24) lc_done();
}

/* The network ID of a frame did not decode. In a call, a frame that begins where the last LDU ended (or one
 * or two LDUs later: those were lost) is an LDU, and they alternate. If the call has in fact ended there, the
 * nine voice frames read from it are noise and are handed over as such. */
static int on_expect(void)
{
    if (!v.in_call || !v.have_end || (v.duid != P25_LDU1 && v.duid != P25_LDU2)) return -1;
    int32_t length = (int32_t)(((uint64_t)LDU_SYMBOLS * p25fe.period) >> 16), gap = (int32_t)(p25fe.frame_at - v.last_end);
    int32_t n = (gap + length / 2) / length, off = gap - n * length;
    if (gap < -8 || n > 2 || off < -8 || off > 8) return -1;
    return (n & 1) == (v.duid == P25_LDU1) ? P25_LDU1 : P25_LDU2;
}

static const p25fe_user_t user = { on_frame, on_symbol, 0, 0, on_expect };

/* ---------------- the stream ---------------- */
void p25vc_start(void)
{
    memset(&p25vc, 0, sizeof p25vc);
    memset(&v, 0, sizeof v);
    v.duid = 0xFF;
    p25fe_use(&user, true, true);
    p25vc.last_voice = p25vc.last_frame = p25fe.samples;
}

void p25vc_feed(const int16_t *samples, int count)
{
    p25fe_feed(samples, count);
}

void p25vc_gap(void)
{
    v.duid = 0xFF;                                          /* the frame in progress is gone */
    p25fe_gap();
}
