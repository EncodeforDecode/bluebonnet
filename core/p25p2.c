/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* P25 Phase 2 voice channel decoder, streaming, a sample at a time: the firmware's version of tools/p25p2.py,
 * which is the reference (and tools/p25p2_tables.py, which names the source of every constant and layout).
 *
 * A Phase 2 channel is H-DQPSK at 6000 symbols a second: through the FM discriminator four levels, as
 * Phase 1 gives at 4800, so the radio's sample ring, its equaliser (16 taps a quarter symbol apart) and the
 * way that equaliser learns from known symbols are p25fe.c's, used here with another set of taps. At 19200
 * samples a second a symbol is 3.2 samples (3.21 as this radio's clock counts them).
 *
 *   bursts   The base station sends without pause, 180 symbols (30 ms) at a time: 20 of ISCH, then 160 of
 *            payload. Twelve bursts make a superframe; logical channel 0 has timeslots 0 2 4 6 8 and 11,
 *            channel 1 has 1 3 5 7 9 and 10 (the last of each is its signalling slot, the SACCH).
 *   sync     The ISCH before timeslots 2 3 6 7 10 11 is a fixed word of outer levels (S-ISCH). It is searched
 *            for by correlation (free of gain, offset and polarity) and then placed to 1/8 sample; from
 *            there on every burst starts where the last one ended. Noise correlates with that word more
 *            often than one would think (place() says why), so a sync must also have the word's shape and
 *            read as it, and nothing is believed of a channel before an information word has decoded.
 *   slots    The other ISCH is a (40,9,16) code word that says where in the superframe its burst is
 *            (I-ISCH). One that reads with 3 bits wrong or fewer sets the count; two in a row that disagree
 *            with the count set it again.
 *   placing  Every ISCH that is known (the sync; an information word once decoded, its twenty symbols
 *            then being as known as a sync's) places its burst: it is moved part of the way to where the
 *            word fits best, takes its gain and offset from that fit, and, with the last such fit, measures
 *            the symbol clock. The clock starts as the control channel measured it for Phase 1 (4/5 of that
 *            period); without one, from the usual period, or failing that from two syncs.
 *            No ISCH of any kind for a superframe: the search starts again.
 *   symbols  Read as they arrive through the equaliser, or as plain symbol means for a burst whose ISCH
 *            read better that way (a signal the taps do not fit must not be the reason nothing decodes);
 *            a burst's 160 are kept (1/16 level) until its last, then gain and offset are trimmed by
 *            the symbols' own decisions, as the reference does, and they are sliced.
 *   learning Known symbols go to p25fe.c's fit: every S-ISCH, every I-ISCH that agreed with the count, and of
 *            a signalling burst that passed Reed-Solomon and CRC the last symbols, as far as the ring still
 *            holds them (those are the ones with inner levels in number). The equaliser is judged by the
 *            bits of every ISCH, a fit that reads worse is taken back, and taps that read eight ISCH in a
 *            row worse than the code corrects are replaced by the built-in ones.
 *   payload  Only the wanted logical channel's bursts are read. DUID (four dibits, an (8,4,4) code): the
 *            kind of burst. Descrambling by a sequence seeded from WACN, system and NAC. Then:
 *              4V / 2V   four / two voice frames of 72 bits: Golay(24,12) on u0, Golay(23,12) under a mask
 *                        seeded by u0 on u1, 25 bits bare; 49 information bits and the corrected bits of the
 *                        two words (more than 3: not believed). A 4V carries 4 words of the encryption
 *                        sync, the 2V the 28 parity words of its RS(44,16) code: algorithm and key once a
 *                        superframe, with any 4V burst that was missed as erasures.
 *              SACCH / FACCH   a MAC PDU under RS(52,30) / RS(45,26) (the (63,35) code shortened, the end
 *                        of its parity not sent) and a CRC: MAC_PTT (talkgroup, source, algorithm: a call
 *                        begins), MAC_END_PTT (it ends), MAC_ACTIVE (talkgroup, source, service options),
 *                        MAC_HANGTIME (the talker has let go, the channel is held: whoever talks next is
 *                        a new call) and MAC_IDLE (the channel is given up: the end, if none was heard).
 *            A burst's kind must be one its timeslot can carry, noise passing the DUID's check as it does.
 *            A traffic burst of a call that cannot be read is bridged with frames marked lost, so that the
 *            sound keeps its timing; after ten in a row the call is taken to be over.
 *
 * What the reference does and this does not: a second pass over the capture with an equaliser fitted to all
 * of it, the LCCH (a control channel's bursts), messages after the first in a MAC PDU.
 * It reports through p25vc.h's structure and callback (p25p2.h says how the fields map). */
#include <string.h>
#include "p25ecc.h"
#include "p25fe.h"
#include "p25p2.h"

p25p2_t p25p2;
void (*p25p2_on_burst)(int slot, int isch, int duid, uint32_t sample, const uint8_t *pdu, int octets);

#define BURST        180                /* symbols */
#define PERIOD0      210329u            /* 4/5 of a Phase 1 symbol as this radio's clock makes it: 3.2094 samples */
#define SYNC         0x575D57F7FFull    /* S-ISCH: 20 dibits, ten of 01 (+3) and ten of 11 (-3) */
#define SYNC_NEG     0xFB848u           /* bit k: sync symbol k is -3 */
#define RHO2_COARSE  27689u             /* 0.65^2 in 0.16: worth a closer look */
#define RHO2_FIND    41943u             /* 0.80^2: bursts start here (p25p2.py SYNC_RHO) */
#define RHO2_TRACK   32113u             /* 0.70^2: an S-ISCH where one may be */
#define RHO2_STRONG  53084u             /* 0.90^2: good enough to measure the clock by, and to learn from */
#define ISCH_ERRS    7                  /* bits of 40 up to which an I-ISCH is believed (the code's distance is 16) */
#define ISCH_SURE    3                  /* ... and up to which it may set the slot count, and teach the equaliser */
#define LOST_BURSTS  12                 /* bursts without an ISCH before the search starts again */
#define LOST_NEW     3                  /* ... when the timeslot was never known */
#define FADE_BURSTS  2                  /* ... up to which the payload is still read */
#define GAP_MAX      10                 /* traffic bursts of a call bridged in a row */
#define EQ_BAD_RUN   8                  /* ISCH in a row read worse than the code corrects: back to the built-in taps */
#define NO_SLOT      0xFF
/* How far a burst is moved towards where its ISCH says it is, in quarters: all but all of the way (3) while
 * the clock is still being found, then half for a sync and a quarter for an information word, which on a
 * noisy signal loses fewer frames than following each placement (tried on generated calls at Eb/N0 12 to
 * 16 dB: 3 and 3 gave 83.1 / 92.0 / 94.3 / 100 % of frames right, 2 and 1 gave 85.6 / 93.7 / 96.1 / 100,
 * the reference with the whole capture to fit 87.6 / 94.3 / 96.5 / 100). */
#define TRK_S        2
#define TRK_I        1
enum { SEARCH, TRACK };
enum { DUID_4V = 0, DUID_SACCH_S = 3, DUID_2V = 6, DUID_FACCH_S = 9, DUID_SACCH = 12, DUID_FACCH = 15 };
enum { MAC_PTT = 1, MAC_END_PTT = 2, MAC_IDLE = 3, MAC_ACTIVE = 4, MAC_HANGTIME = 6 };

/* The equaliser: p25fe.h says what one is. Built-in taps: fitted by this decoder itself to
 * captures/p2/nac_tdma_1_19k2.u16 (a statewide Phase 2 system, NAC 1A0, through this radio; p25p2_host -taps prints them). */
#ifndef P25P2_EQ_PLAIN
#define EQ2_TAPS { 577, -927, -230, 844, -388, -1328, 904, 1967, 974, -433, -306, 873, -55, -1336, -395, 458 }
#define EQ2_SUM  1199
#define EQ2_DC0  (-30492053209088ll)    /* -0.4333 levels x 2^46 */
#else       /* what the fit above started from: the four quarters of the symbol itself, all but its plain mean */
#define EQ2_TAPS { 0, 0, 0, 0, 0, 0, 1024, 1024, 1024, 1024, 0, 0, 0, 0, 0, 0 }
#define EQ2_SUM  4096
#define EQ2_DC0  0ll
#endif
static const int16_t eq2_default[16] = EQ2_TAPS;
int16_t p25p2_eq_taps[16] = EQ2_TAPS;
static p25fe_eq_t eq2 = { p25p2_eq_taps, eq2_default, EQ2_DC0, EQ2_DC0, EQ2_SUM, 4 * 16, 0, 0, 0, { { 0 }, 0, 0, 0, 0 }, 0, 0 };   /* no tail: p25fe.c, "the tail" */
static uint16_t eq2_nac = 0xFFFF;       /* the system the taps were fitted to */

static struct {
    uint8_t  mode;                      /* SEARCH, TRACK */
    uint8_t  k;                         /* the next symbol of the burst to read: 19 (the ISCH, in one go), then 20..179 */
    uint8_t  kind;                      /* this burst's ISCH: 0 not read, 1 the sync, 2 an information word */
    uint8_t  miss;                      /* bursts in a row whose ISCH did not read */
    uint8_t  slot_bad;                  /* I-ISCH in a row that disagreed with the slot count */
    uint8_t  eq_bad;
    uint8_t  clock_n;
    uint8_t  s_ago;                     /* bursts since the last strong S-ISCH (0: none to measure from) */
    uint8_t  gaps;                      /* traffic bursts of the call in a row that could not be read */
    uint8_t  ess_have;                  /* bit i: the 4V burst in traffic place i of this superframe was read */
    bool     plain;                     /* this burst is read as plain symbol means */
    bool     in_call, first;            /* a call is up; it has begun and no voice frame has been handed over yet */
    bool     hang;                      /* the talker has let go and the channel is being held (MAC_HANGTIME) */
    bool     cand;                      /* a correlation peak is being followed */
    bool     clock_ok, have_first;      /* the symbol clock has been measured; (until it is) a first sync has been seen */
    uint32_t cand_rho, cand_n;
    uint32_t need;                      /* sample that completes symbol k */
    uint32_t base;                      /* the ring's count of the first sample fed since p25fe's reset */
    int32_t  inv_gain;                  /* 2^40 / gain, gain in ADC counts per level, 20.12 */
    int32_t  offset;                    /* ADC counts, 20.12 */
    int32_t  inv_period;                /* 2^32 / period */
    int64_t  b_pos;                     /* where the burst being read begins */
    int64_t  s_pos;                     /* where the last strong S-ISCH was found */
    uint64_t scr[6];                    /* the scrambling register where each of our timeslots' payload begins */
    uint8_t  ess_b[16];                 /* the encryption sync's 16 data words, four from each 4V burst */
    int8_t   y[160];                    /* the burst's payload symbols, 1/16 level */
} s;

/* ---------------- codes ---------------- */
static unsigned dibit_of(int y)                             /* 1/16 level -> dibit: +3 01, +1 00, -1 10, -3 11 */
{
    return y >= 32 ? 1u : y >= 0 ? 0u : y >= -32 ? 2u : 3u;
}

/* I-ISCH: 256 words of an affine code (tools/p25p2_tables.py ISCH_ROWS says where the eighth row is from).
 * The nearest to `word`; *dist = bits apart. All of them are tried, in an order in which each differs from
 * the one before by one row. Value: count (2 bits), free (1), location (2), channel (2), and bit 7. */
static unsigned isch_decode(uint64_t word, int *dist)
{
    static const uint64_t rows[8] = { 0x00343D8597ull, 0x0058CBAA4Eull, 0x009DA3A171ull, 0x09048D9B72ull, 0x020807F7FFull,
                                      0x0C00DED18Eull, 0x100F4B1758ull, 0xA867C5566Aull };
    uint64_t w = 0x184229D461ull ^ word;
    unsigned v = 0, best_v = 0;
    int best = 41;
    for (unsigned i = 1; ; i++) {
        int d = __builtin_popcountll(w);
        if (d < best) { best = d; best_v = v; }
        if (i == 256) break;
        unsigned b = (unsigned)__builtin_ctz(i);
        w ^= rows[b];
        v ^= 1u << b;
    }
    *dist = best;
    return best_v;
}

static uint64_t isch_word(unsigned v)
{
    static const uint64_t rows[8] = { 0x00343D8597ull, 0x0058CBAA4Eull, 0x009DA3A171ull, 0x09048D9B72ull, 0x020807F7FFull,
                                      0x0C00DED18Eull, 0x100F4B1758ull, 0xA867C5566Aull };
    uint64_t w = 0x184229D461ull;
    for (int b = 0; b < 8; b++) if (v >> b & 1) w ^= rows[b];
    return w;
}

/* DUID: (8,4,4), one wrong bit corrected. -1: two (or more that look like two). */
static int duid_decode(unsigned word)
{
    static const uint8_t rows[4] = { 0x8D, 0x4B, 0x2E, 0x17 };
    for (unsigned v = 0; v < 16; v++) {
        unsigned w = 0;
        for (int b = 0; b < 4; b++) if (v >> (3 - b) & 1) w ^= rows[b];
        if (__builtin_popcount(w ^ word) <= 1) return (int)v;
    }
    return -1;
}

/* The scrambling sequence: a 44-bit register, x^44 + x^40 + x^35 + x^29 + x^24 + x^10 + 1, its top bit out. */
#define SCR_TAPS (1ull << 40 | 1ull << 35 | 1ull << 29 | 1ull << 24 | 1ull << 10 | 1ull)
static unsigned scr_bit(uint64_t *reg)
{
    unsigned top = (unsigned)(*reg >> 43) & 1;
    *reg = (*reg << 1) & 0xFFFFFFFFFFFull;
    if (top) *reg ^= SCR_TAPS;
    return top;
}

/* Our timeslot -> its place in s.scr: the five traffic slots, then the SACCH. */
static unsigned scr_index(unsigned slot) { return slot < 10 ? slot / 2 : 5; }
static unsigned lch_of(unsigned slot) { return slot < 10 ? slot & 1 : slot == 10; }

/* ---------------- symbols ---------------- */
static int eq_symbol(unsigned k)
{
    int slope;
    return p25fe_eq_read(&eq2, s.b_pos + (int64_t)k * p25p2.period, p25p2.period >> 2, s.inv_gain, s.offset, 0, &slope);
}

static int plain_symbol(unsigned k)                         /* its mean, by the burst's gain and offset */
{
    int64_t a = s.b_pos + (int64_t)k * p25p2.period;
    int64_t mean = ((int64_t)p25fe_integral(a, a + p25p2.period) * s.inv_period) >> 12;       /* counts, 20.12 */
    int64_t y = ((mean - s.offset) * s.inv_gain) >> 36;
    return y > 112 ? 112 : y < -112 ? -112 : (int)y;
}

static void set_period(uint32_t period)
{
    p25p2.period = period;
    s.inv_period = (int32_t)((1ull << 32) / period);
}

static void symbol_due(void)
{
    /* the last tap of symbol k reaches 2.5 symbols past its start */
    s.need = (uint32_t)((s.b_pos + (int64_t)s.k * p25p2.period + 10 * (int64_t)(p25p2.period >> 2)) >> 16) + 1;
}

/* ---------------- sync ---------------- */
/* Correlation coefficient squared (0.16) of 20 symbol values with the sync, from their sum, sum of squares
 * and (sum over the +3 symbols) - (sum over the -3 symbols): the sync has ten of each. */
static uint32_t sync_rho2(int32_t sum, int64_t squares, int32_t diff)
{
    int64_t var = 20 * squares - (int64_t)sum * sum;
    if (var <= 0) return 0;
    int64_t r = ((int64_t)diff * diff << 16) / var;
    return r > 0xFFFF ? 0xFFFF : (uint32_t)r;
}

/* Every sample while searching: does a sync end here? Symbol values are three-sample sums at the whole
 * sample nearest each symbol; good enough to find the peak, which place() then measures properly. */
static void correlate(uint32_t n)
{
    const int16_t *x;
    unsigned mask = p25fe_ring(&x);
    int32_t sum = 0, diff = 0;
    uint32_t squares = 0, neg = SYNC_NEG, back = 19 * p25p2.period + 32768;
    for (int k = 0; k < 20; k++, neg >>= 1, back -= p25p2.period) {
        uint32_t i = n - (back >> 16);
        int32_t m = x[i & mask] + x[(i - 1) & mask] + x[(i - 2) & mask];
        sum += m;
        squares += (uint32_t)(m * m);
        diff += neg & 1 ? -m : m;
    }
    int64_t var = 20 * (int64_t)squares - (int64_t)sum * sum;
    if (((int64_t)diff * diff << 8) < ((var * RHO2_COARSE) >> 8)) return;       /* the common exit */
    uint32_t rho = sync_rho2(sum, squares, diff);
    if (!s.cand || rho > s.cand_rho) { s.cand = true; s.cand_rho = rho; s.cand_n = n; }
}

/* How far apart place() tries: 1/8 sample, ten either way. Until this radio's clock has been measured (by a
 * control channel, or here between two bursts), 5/16 sample: the usual period may be 0.4 % off, which is
 * 2.3 samples from one burst to the next. */
static int32_t place_step(void) { return s.clock_n || p25fe.locked ? 8192 : 20480; }
static bool steady(void) { return s.clock_n >= 4 || p25fe.locked; }

/* Twenty known symbols (`word`: their dibits, the first on top; the sync, or an information word once it
 * has decoded) near `base`, within ten steps either way: where they fit best (to a step, and between
 * two of those by a parabola through the fit's three best values), how well (the correlation coefficient
 * squared, 0.16, free of gain, offset and polarity), and the gain and offset that fit gives (ADC counts per
 * level and ADC counts, 20.12; p25dec.py sync_fit). 0: nothing there. */
static uint32_t place(int64_t base, uint64_t word, int64_t *start, int32_t *gain_out, int32_t *offset_out)
{
    static const int8_t level[4] = { 1, 3, -1, -3 };
    int32_t step = place_step();
    uint32_t rho[21], best = 0;
    int64_t best_cov = 0;
    int32_t best_sum = 0, sl = 0, sll = 0;
    int at = 0;
    for (int k = 0; k < 20; k++) {
        int l = level[word >> (38 - 2 * k) & 3];
        sl += l;
        sll += l * l;
    }
    int32_t var_l = 20 * sll - sl * sl;
    if (var_l <= 0) return 0;
    for (int i = -10; i <= 10; i++) {
        int64_t a = base + i * step, squares = 0, cov;
        int32_t sum = 0, svl = 0;
        for (int k = 0; k < 20; k++, a += p25p2.period) {
            int32_t v = p25fe_integral(a, a + p25p2.period) >> 4;       /* counts x samples x 16 */
            sum += v;
            squares += (int64_t)v * v;
            svl += v * level[word >> (38 - 2 * k) & 3];
        }
        int64_t var = 20 * squares - (int64_t)sum * sum;
        cov = 20 * (int64_t)svl - (int64_t)sum * sl;
        int64_t r = var > 0 ? ((cov * cov / var_l) << 16) / var : 0;
        rho[i + 10] = r > 0xFFFF ? 0xFFFF : (uint32_t)r;
        if (rho[i + 10] > best) { best = rho[i + 10]; best_cov = cov; best_sum = sum; at = i; }
    }
    int32_t frac = 0;
    if (at > -10 && at < 10) {
        int32_t y0 = (int32_t)rho[at + 9], y1 = (int32_t)rho[at + 10], y2 = (int32_t)rho[at + 11], den = y0 + y2 - 2 * y1;
        if (den < 0) frac = (y0 - y2) * (step / 2) / den;
        if (frac > step / 2) frac = step / 2;
        if (frac < -step / 2) frac = -step / 2;
    }
    *start = base + at * step + frac;
    if (word == SYNC) {
        /* Noise that swings slowly correlates with the sync as well as 0.85: the word is mostly high in its
         * first half and low in its second. What such noise does not have is the sync's three lone symbols,
         * each on the other side of both its neighbours: symbols 3 and 6 low among high ones, 14 high among
         * low ones. */
        static const uint8_t lone[3] = { 3, 6, 14 };
        for (int j = 0; j < 3; j++) {
            int32_t v[3];
            int64_t a = *start + (int64_t)(lone[j] - 1) * p25p2.period;
            for (int i = 0; i < 3; i++, a += p25p2.period) v[i] = p25fe_integral(a, a + p25p2.period);
            if ((j < 2) != (best_cov < 0)) { if (v[1] >= v[0] || v[1] >= v[2]) return 0; }
            else if (v[1] <= v[0] || v[1] <= v[2]) return 0;
        }
    }
    int64_t gain = (best_cov << 24) / ((int64_t)var_l * p25p2.period);
    if (gain > 0x7FFFFFF || gain < -0x7FFFFFF) return 0;
    if (gain > -1024 && gain < 1024) return 0;              /* under a quarter count per level: nothing to read */
    *gain_out = (int32_t)gain;
    *offset_out = (int32_t)((((int64_t)best_sum << 24) / (int64_t)p25p2.period - gain * sl) / 20);
    return best;
}

static void set_levels(int32_t gain, int32_t offset)
{
    s.offset = offset;
    s.inv_gain = (int32_t)((1ll << 40) / gain);
    int32_t mag = gain < 0 ? -gain : gain;
    p25p2.level = (uint16_t)(mag >> 8 > 0xFFFF ? 0xFFFF : mag >> 8);
}

/* A strong sync at `found`: with the one before it, a whole number of bursts back, it measures the clock. */
static void clock_measure(int64_t found, int64_t base)
{
    int64_t off = found - base, edge = 19 * (int64_t)place_step() / 2;
    if (off > edge || off < -edge) { s.s_ago = 200; return; }       /* at the end of where place() looked: it may be further */
    if (s.s_ago && s.s_ago <= 6) {
        int32_t meas = (int32_t)((found - s.s_pos) / (BURST * (int64_t)s.s_ago)), err = meas - (int32_t)p25p2.period;
        int32_t rel = (int32_t)(((int64_t)(err < 0 ? -err : err) << 16) / PERIOD0);    /* 0.16 */
        if (rel <= 262) {                                   /* 0.4 %: average, at first evenly, then over about 8 */
            if (s.clock_n < 8) s.clock_n++;
            set_period((uint32_t)((int32_t)p25p2.period + err / s.clock_n));
        }
    }
    s.s_pos = found;
    s.s_ago = 0;                                            /* symbol() counts the bursts from here */
}

static void burst_at(int64_t start)
{
    s.b_pos = start;
    s.k = 19;
    s.kind = 0;
    symbol_due();
}

/* A correlation peak at sample n while searching: place the sync, and start following bursts if it is one. */
static void acquire(uint32_t n)
{
    int64_t start;
    int32_t gain, offset;
    if (place(((int64_t)(n - 2) << 16) - 19 * (int64_t)p25p2.period, SYNC, &start, &gain, &offset) < RHO2_FIND) return;
    set_levels(gain, offset);
    s.b_pos = start;
    uint64_t pl = 0;                                        /* and it must read as the sync: isch() says why */
    for (unsigned k = 0; k < 20; k++) pl = pl << 2 | dibit_of(plain_symbol(k));
    if (__builtin_popcountll(pl ^ SYNC) > ISCH_ERRS) return;
    if (!s.clock_ok) {
        /* No control channel has measured this radio's clock (p25p2_start), and with the usual period the
         * bursts after a sync could not be followed: it may be 1 % off. Two syncs one to four bursts apart
         * measure it (they come in pairs, with two bursts between the pairs). */
        int64_t gap = start - s.s_pos, unit = BURST * (int64_t)p25p2.period, units = (gap + unit / 2) / unit;
        bool had = s.have_first;
        s.s_pos = start;
        s.have_first = true;
        if (!had || units < 1 || units > 4) return;
        int32_t meas = (int32_t)(gap / (units * BURST)), err = meas - (int32_t)PERIOD0;
        if (err > 4206 || err < -4206) return;              /* 2 % from the usual: no radio's clock */
        set_period((uint32_t)meas);
        s.clock_ok = true;
    }
    s.mode = TRACK;
    s.miss = s.slot_bad = s.s_ago = 0;
    s.s_pos = start;
    p25p2.slot = NO_SLOT;
    p25p2.locked = true;
    burst_at(start);
}

/* ---------------- the ISCH ---------------- */
static void learn(unsigned k, unsigned dibit)               /* symbol k of the burst was this dibit */
{
    static const int8_t level[4] = { 1, 3, -1, -3 };
    if (p25fe_eq_known(&eq2, s.b_pos + (int64_t)k * p25p2.period, p25p2.period >> 2, s.inv_gain, s.offset, 0, level[dibit])) p25p2.eq_fits++;
}

/* The burst's twenty ISCH symbols as dibits, read through the equaliser and as plain means. */
static void isch_read(uint64_t *eq, uint64_t *pl)
{
    uint64_t e = 0, p = 0;
    for (unsigned k = 0; k < 20; k++) {
        if (eq) e = e << 2 | dibit_of(eq_symbol(k));
        p = p << 2 | dibit_of(plain_symbol(k));
    }
    if (eq) *eq = e;
    *pl = p;
}

static void isch(void)
{
    int64_t found, was_pos = s.b_pos;
    int32_t gain, offset, was_gain = s.inv_gain, was_offset = s.offset;
    uint16_t was_level = p25p2.level;
    uint32_t rho = place(s.b_pos, SYNC, &found, &gain, &offset);
    /* (where the count says an information word is due, only a sync beyond doubt is one) */
    bool due = p25p2.slot == NO_SLOT || p25p2.slot % 4 >= 2;
    bool sync = rho >= (due ? RHO2_TRACK : RHO2_STRONG) && (gain < 0) == (s.inv_gain < 0);
    uint64_t eq, pl, word = SYNC;
    if (sync) {
        s.b_pos += (found - s.b_pos) * (steady() ? TRK_S : 3) / 4;
        set_levels(gain, offset);
    }
    isch_read(&eq, &pl);
    if (sync && __builtin_popcountll(eq ^ SYNC) > ISCH_ERRS && __builtin_popcountll(pl ^ SYNC) > ISCH_ERRS) {
        /* It correlates with the sync and does not read as it: noise with a slow swing in it does that (the
         * sync is mostly high in its first half and low in its second). Not a sync, and nothing to go by. */
        sync = false;
        s.b_pos = was_pos;
        s.inv_gain = was_gain;
        s.offset = was_offset;
        p25p2.level = was_level;
        isch_read(&eq, &pl);
    }
    if (sync && rho >= RHO2_STRONG) clock_measure(found, was_pos);
    unsigned value = 0;
    int dist = 0;
    s.kind = sync;
    if (!sync) {
        int d2;
        unsigned v2 = isch_decode(pl, &d2);
        value = isch_decode(eq, &dist);
        if (d2 < dist) { dist = d2; value = v2; }
        if (dist <= ISCH_ERRS) { s.kind = 2; word = isch_word(value); }
    }
    if (!s.kind) {
        /* (a sync that no information word followed was most likely none) */
        if (++s.miss >= (p25p2.slot == NO_SLOT ? LOST_NEW : LOST_BURSTS)) {
            /* ... or the clock is not what was assumed, when no control channel has measured it: acquire() does */
            if (p25p2.slot == NO_SLOT && !p25fe.locked) s.clock_ok = s.have_first = false;
            s.mode = SEARCH;
            s.cand = false;
            p25p2.locked = false;
            p25p2.slot = NO_SLOT;
        }
        return;
    }
    s.miss = 0;
    /* where in the superframe: the burst after I-ISCH (location l, channel c) is timeslot 4 l + c */
    unsigned loc = value >> 3 & 3, chan = value >> 5 & 3, seen = 4 * loc + chan;
    bool agrees = false;
    if (s.kind == 1) {
        p25p2.syncs++;
        if (p25p2.slot != NO_SLOT && p25p2.slot % 4 < 2 && ++s.slot_bad >= 3) p25p2.slot = NO_SLOT;
    } else {
        p25p2.ischs++;
        if (dist <= ISCH_SURE && loc < 3 && chan < 2) {
            if (p25p2.slot == NO_SLOT || (seen != p25p2.slot && ++s.slot_bad >= 2)) p25p2.slot = (uint8_t)seen;
            if (seen == p25p2.slot) { s.slot_bad = 0; agrees = true; }
        }
        /* its twenty symbols are known now, and place the burst as a sync does: so every burst is placed
         * by its own ISCH, has its own gain and offset, and the clock is measured from one burst to the next */
        if (agrees) {
            rho = place(s.b_pos, word, &found, &gain, &offset);
            if (rho >= RHO2_TRACK && (gain < 0) == (s.inv_gain < 0)) {
                if (rho >= RHO2_STRONG) clock_measure(found, s.b_pos);
                s.b_pos += (found - s.b_pos) * (steady() ? TRK_I : 3) / 4;
                set_levels(gain, offset);
            } else rho = 0;
        }
    }
    /* how the equaliser read it, against how the plain means did: this burst is read the better way */
    int e_eq = __builtin_popcountll(eq ^ word), e_pl = __builtin_popcountll(pl ^ word);
    s.plain = e_pl + 2 <= e_eq;
    /* The equaliser is judged, and taught, only where an information word has said which timeslot this is:
     * that cannot be noise, which a sync alone still can be. */
    if (p25p2.slot == NO_SLOT) return;
    if (p25fe_eq_judge(&eq2, e_eq)) p25p2.eq_back++;
    if (e_eq <= ISCH_ERRS) s.eq_bad = 0;
    else if (++s.eq_bad >= EQ_BAD_RUN) {
        s.eq_bad = 0;
        if (!p25p2_eq_builtin()) { p25fe_eq_default(&eq2); p25p2.eq_back++; }
    }
    if (!eq2.trial && (s.kind == 1 ? rho >= RHO2_STRONG : agrees))
        for (unsigned k = 0; k < 20; k++) learn(k, (unsigned)(word >> (38 - 2 * k)) & 3);
}

/* ---------------- the payload ---------------- */
static void frame_out(const uint8_t *bits, int errs)
{
    if (p25vc_on_frame) p25vc_on_frame(bits, errs, s.first);
    if (bits) s.first = false;
}

static void call_begin(void)
{
    p25vc.have = 0;
    p25vc.tg = p25vc.keyid = 0;
    p25vc.src = 0;
    p25vc.algid = p25vc.opts = 0;
    p25vc.es_ok = p25vc.es_bad = 0;
    p25vc.calls++;
    s.in_call = s.first = true;
    s.hang = false;
    s.gaps = 0;
}

static void call_end(void)
{
    p25vc.ends++;
    s.in_call = s.hang = false;
}

/* The dibits of stretches of the payload (start, length, ...) as six-bit words. */
static int collect(const uint8_t *d, const uint8_t *runs, int n_runs, uint8_t *hex)
{
    unsigned acc = 0;
    int nb = 0, n = 0;
    for (int r = 0; r < n_runs; r++)
        for (unsigned p = runs[2 * r]; p < (unsigned)runs[2 * r] + runs[2 * r + 1]; p++) {
            acc = acc << 2 | d[p];
            if ((nb += 2) == 6) { hex[n++] = (uint8_t)(acc & 63); nb = 0; }
        }
    return n;
}

static unsigned hex_bits(const uint8_t *hex, int at, int count)     /* `count` bits from bit `at` of the six-bit words */
{
    unsigned out = 0;
    for (int i = at; i < at + count; i++) out = out << 1 | (hex[i / 6] >> (5 - i % 6) & 1u);
    return out;
}

/* One voice frame: 36 dibits from d -> 49 bits (7 octets, the rest of out[] zero); returns the bits the two
 * Golay words corrected. The 72 bits c0 | c1 | c2 | c3 are sent down the columns of an 18 x 4 table read by rows. */
static int voice_frame(const uint8_t *d, uint8_t *out)
{
    uint32_t c[4] = { 0, 0, 0, 0 };
    static const uint8_t end[4] = { 23, 46, 57, 71 };       /* the last bit of each vector in the 72 */
    for (unsigned i = 0; i < 72; i++) {
        unsigned pos = (i & 3) * 18 + (i >> 2), bit = d[i >> 1] >> (1 - (i & 1)) & 1u, w = pos < 24 ? 0 : pos < 47 ? 1 : pos < 58 ? 2 : 3;
        c[w] |= bit << (end[w] - pos);
    }
    int e0, e1;
    unsigned u0 = p25_golay23(c[0] >> 1, &e0);              /* the 24th bit, a parity over the word, is not used */
    uint32_t pr = 16u * u0, mask = 0;                        /* the sequence c1 is sent under: as IMBE's, seeded by u0 */
    for (int k = 0; k < 23; k++) {
        pr = (173 * pr + 13849) & 0xFFFF;
        mask = mask << 1 | pr >> 15;
    }
    unsigned u1 = p25_golay23(c[1] ^ mask, &e1);
    uint64_t v = ((((uint64_t)u0 << 12 | u1) << 11 | c[2]) << 14 | c[3]) << 7;
    memset(out, 0, P25VC_BYTES);
    for (int i = 0; i < P25P2_BYTES; i++) out[i] = (uint8_t)(v >> (48 - 8 * i));
    return e0 + e1;
}

static void voice(const uint8_t *d, unsigned slot, bool four)
{
    static const uint8_t at[4] = { 1, 38, 86, 123 };
    static const uint8_t ess_a[4] = { 74, 48, 123, 36 }, ess_b[2] = { 74, 12 };
    /* voice with no call up, or after a silence longer than the bridging covers: a new call, with no MAC_PTT heard */
    if (!s.in_call || (!s.first && p25fe.samples - p25vc.last_voice > P25FE_RATE * 8u / 10u)) call_begin();
    s.gaps = 0;
    p25vc.ldus++;
    for (int i = 0; i < (four ? 4 : 2); i++) {
        uint8_t bits[P25VC_BYTES];
        int errs = voice_frame(d + at[i], bits);
        p25vc.frames++;
        p25vc.fec += (unsigned)errs;
        if (errs > 3) p25vc.bad++;
        p25vc.last_voice = p25fe.samples;
        frame_out(bits, errs > 3 ? P25P2_ERRS_BAD : errs);
    }
    if (slot >= 10) return;
    if (four && slot < 8) {
        collect(d, ess_b, 1, s.ess_b + 4 * (slot / 2));     /* traffic place slot / 2, four words each */
        s.ess_have |= (uint8_t)(1u << (slot / 2));
        return;
    }
    if (four) return;
    /* the encryption sync: 16 words from the superframe's 4V bursts, 28 of parity here */
    uint8_t w[44], erased[16];
    int n_erased = 0;
    for (unsigned i = 0; i < 4; i++) {
        if (s.ess_have >> i & 1) continue;
        for (unsigned j = 0; j < 4; j++) erased[n_erased++] = (uint8_t)(4 * i + j);
    }
    memcpy(w, s.ess_b, 16);
    collect(d, ess_a, 2, w + 16);
    s.ess_have = 0;
    if (n_erased == 16 || p25_rs_decode(w, 44, 28, erased, n_erased) < 0) { p25vc.es_bad++; return; }
    p25vc.es_ok++;
    p25vc.algid = (uint8_t)hex_bits(w, 0, 8);
    p25vc.keyid = (uint16_t)hex_bits(w, 8, 16);
    p25vc.have |= P25VC_ALG;
}

static unsigned crc12(const uint8_t *hex, int bits)         /* x^12 + x^11 + x^7 + x^4 + x^2 + x + 1, inverted */
{
    unsigned reg = 0;
    for (int i = 0; i < bits + 12; i++) {
        reg = reg << 1 | (i < bits ? hex_bits(hex, i, 1) : 0);
        if (reg & 0x1000) reg ^= 0x1897;
    }
    return reg ^ 0xFFF;
}

static void mac(const uint8_t *pdu)
{
    unsigned op = pdu[0] >> 5;
    if (op == MAC_PTT) {                                    /* 9 octets MI, algorithm, key (2), source (3), talkgroup (2) */
        if (!s.in_call || !s.first) call_begin();           /* (it is sent more than once) */
        p25vc.hdus++;
        p25vc.algid = pdu[10];
        p25vc.keyid = (uint16_t)(pdu[11] << 8 | pdu[12]);
        p25vc.src = (uint32_t)pdu[13] << 16 | (uint32_t)pdu[14] << 8 | pdu[15];
        p25vc.tg = (uint16_t)(pdu[16] << 8 | pdu[17]);
        p25vc.opts = p25vc.algid == P25VC_ALG_CLEAR ? 0 : 0x40;
        p25vc.have |= P25VC_ALG | P25VC_TG | P25VC_LC;
    } else if (op == MAC_END_PTT) {
        call_end();
    } else if (op == MAC_ACTIVE || op == MAC_HANGTIME || op == MAC_IDLE) {
        /* Nobody is talking. Hang time: the channel is being held for a reply, and so is the visit (whoever
         * talks next is a new call, with its own word on encryption). Idle: it has been given up, which is
         * the end if no MAC_END_PTT was heard. Neither means anything between a MAC_PTT and its voice. */
        if (op == MAC_HANGTIME) {
            if (s.in_call && !s.first) { s.in_call = false; s.hang = true; }
            return;
        }
        if (op == MAC_IDLE) {
            if (s.hang || (s.in_call && !s.first)) call_end();
            return;
        }
        if ((pdu[1] & 0xDF) != 0x01) return;                /* group voice channel user, short or with the source's network */
        uint16_t tg = (uint16_t)(pdu[3] << 8 | pdu[4]);
        uint32_t src = (uint32_t)pdu[5] << 16 | (uint32_t)pdu[6] << 8 | pdu[7];
        /* no call up (we came in the middle), or another talkgroup than before: two calls back to back and
         * no end heard. What the first said about itself (its encryption) does not hold for this one */
        if (!s.in_call || ((p25vc.have & P25VC_TG) && p25vc.tg != tg && !s.first)) call_begin();
        p25vc.tg = tg;
        p25vc.opts = pdu[2];
        if (src) p25vc.src = src;
        p25vc.have |= P25VC_TG | P25VC_LC;
    }
}

/* A signalling burst. True: its Reed-Solomon word and CRC passed, the PDU has been acted on, and its last
 * symbols have gone to the equaliser's fit. `mask`: the scrambling it was sent under (dibits; 0: none). */
static bool acch(const uint8_t *d, bool facch, const uint8_t *mask, int duid, uint8_t *pdu)
{
    static const uint8_t runs_s[6] = { 1, 36, 38, 84, 123, 36 }, runs_f[8] = { 1, 36, 38, 31, 90, 32, 123, 36 };
    const uint8_t *runs = facch ? runs_f : runs_s;
    int n_runs = facch ? 4 : 3, nd = facch ? 26 : 30, np = facch ? 19 : 22, octets = facch ? 18 : 21, n_erased = 0;
    uint8_t w[30 + 28], erased[9];
    collect(d, runs, n_runs, w);
    for (int i = nd + np; i < nd + 28; i++) { w[i] = 0; erased[n_erased++] = (uint8_t)i; }
    if (p25_rs_decode(w, nd + 28, 28, erased, n_erased) < 0) return false;
    if (crc12(w, octets * 8) != hex_bits(w, octets * 8, 12)) return false;
    for (int i = 0; i < octets; i++) pdu[i] = (uint8_t)hex_bits(w, 8 * i, 8);
    mac(pdu);
    /* what was sent is known now. Its last symbols are still in the ring: the DUID's, and the code word's
     * from its end back (bit 2 i of the word is the first bit of the i-th dibit collected) */
    if (eq2.trial) return true;
    static const uint8_t duid_rows[4] = { 0x8D, 0x4B, 0x2E, 0x17 };
    unsigned cw = 0;
    for (int b = 0; b < 4; b++) if (duid >> (3 - b) & 1) cw ^= duid_rows[b];
    learn(20 + 159, cw & 3);
    int i = (nd + np) * 3 - 1;
    for (int r = n_runs - 1; r >= 0; r--)
        for (int p = runs[2 * r] + runs[2 * r + 1] - 1; p >= runs[2 * r] && p >= 160 - 72; p--, i--)
            learn(20 + (unsigned)p, hex_bits(w, 2 * i, 2) ^ (mask ? mask[p] : 0));
    return true;
}

/* A traffic burst of ours that could not be read: in a call, frames marked lost keep the sound's timing. */
static void missed(unsigned slot)
{
    if (slot >= 10 || !s.in_call || s.first) return;
    if (++s.gaps > GAP_MAX) { s.in_call = false; return; }
    unsigned n = slot >= 8 ? 2 : 4;
    p25vc.lost += n;
    while (n--) frame_out(0, P25P2_ERRS_BAD);
}

/* The burst's 160 payload symbols are in. */
static void burst_done(void)
{
    unsigned slot = p25p2.slot;
    int duid = -1, octets = 0;
    uint8_t d[160], mask[160], pdu[21];
    bool ours = slot != NO_SLOT && lch_of(slot) == p25p2.lch, scrambled = false;
    p25p2.bursts++;
    if (ours && (s.kind || s.miss <= FADE_BURSTS)) {
        /* gain and offset once more, from the symbols' own decisions (p25p2.py read_bursts): y = a level + c */
        int32_t sd = 0, sy = 0, sdd = 0, sdy = 0;
        for (int i = 0; i < 160; i++) {
            int y = s.y[i], l = y >= 32 ? 48 : y >= 0 ? 16 : y >= -32 ? -16 : -48;
            sd += l; sy += y; sdd += l * l; sdy += l * y;
        }
        int32_t den = 160 * sdd - sd * sd, a = 256, c = 0;
        if (den > 0) {
            a = (int32_t)(((int64_t)(160 * sdy - sd * sy) << 8) / den);
            c = (int32_t)((((int64_t)sy << 8) - (int64_t)a * sd) / 160);
            if (a <= 154 || a >= 410) { a = 256; c = 0; }   /* 0.6 .. 1.6, or it is left alone */
        }
        for (int i = 0; i < 160; i++) d[i] = (uint8_t)dibit_of((s.y[i] * 256 - c) / a);
        duid = duid_decode(d[0] << 6 | d[37] << 4 | d[122] << 2 | d[159]);
        /* 9 words of 16 pass that check as one kind of burst or another: noise does, more often than not.
         * What a voice channel's timeslot can carry is narrower: voice or a FACCH in a traffic slot, a SACCH
         * in the signalling slot */
        bool sacch = duid == DUID_SACCH_S || duid == DUID_SACCH;
        if (slot >= 10 ? !sacch : !(duid == DUID_4V || duid == DUID_2V || duid == DUID_FACCH_S || duid == DUID_FACCH)) duid = -1;
    }
    if (ours && duid < 0) {
        if (s.kind || s.miss <= FADE_BURSTS) p25p2.duid_bad++;
        missed(slot);
    } else if (ours) {
        p25p2.ours++;
        p25vc.last_frame = p25fe.samples;
        scrambled = duid == DUID_4V || duid == DUID_2V || duid == DUID_SACCH_S || duid == DUID_FACCH_S;
        if (scrambled) {
            uint64_t reg = s.scr[scr_index(slot)];
            for (int i = 0; i < 160; i++) {
                unsigned hi = scr_bit(&reg);
                mask[i] = (uint8_t)(hi << 1 | scr_bit(&reg));
                d[i] ^= mask[i];
            }
        }
        if (duid == DUID_4V || duid == DUID_2V) voice(d, slot, duid == DUID_4V);
        else if (duid == DUID_SACCH_S || duid == DUID_SACCH || duid == DUID_FACCH_S || duid == DUID_FACCH) {
            bool facch = duid == DUID_FACCH_S || duid == DUID_FACCH;
            if (acch(d, facch, scrambled ? mask : 0, duid, pdu)) { p25vc.lc_ok++; octets = facch ? 18 : 21; }
            else p25vc.lc_bad++;
        }
    }
    if (ours && slot >= 10) s.ess_have = 0;                 /* the superframe is over */
    if (p25p2_on_burst)
        p25p2_on_burst(slot == NO_SLOT ? -1 : (int)slot, s.kind, duid, (uint32_t)(s.b_pos >> 16) - s.base, octets ? pdu : 0, octets);
}

/* ---------------- the stream ---------------- */
static void symbol(void)
{
    unsigned k = s.k;
    if (k == 19) {                                          /* the ISCH is in: all twenty at once */
        isch();
        if (s.mode != TRACK) return;
    } else {
        s.y[k - 20] = (int8_t)(s.plain ? plain_symbol(k) : eq_symbol(k));
        if (k == BURST - 1) {
            burst_done();
            if (p25p2.slot != NO_SLOT) p25p2.slot = (uint8_t)((p25p2.slot + 1) % 12);
            if (s.s_ago < 255) s.s_ago++;
            burst_at(s.b_pos + BURST * (int64_t)p25p2.period);
            return;
        }
    }
    s.k++;
    symbol_due();
}

int64_t p25p2_eq_dc(void) { return eq2.dc; }
bool p25p2_eq_builtin(void) { return !memcmp(p25p2_eq_taps, eq2_default, sizeof eq2_default) && eq2.dc == eq2.dc0; }

void p25p2_start(uint32_t wacn, unsigned sysid, unsigned nac, unsigned lch)
{
    memset(&p25p2, 0, sizeof p25p2);
    memset(&p25vc, 0, sizeof p25vc);
    memset(&s, 0, sizeof s);
    p25p2.lch = (uint8_t)(lch & 1);
    p25p2.slot = NO_SLOT;
    /* the radio's clock, as the control channel measured it: a Phase 2 symbol is 4/5 of a Phase 1 symbol */
    set_period(p25fe.locked ? (uint32_t)(((uint64_t)p25fe.period * 4 + 2) / 5) : PERIOD0);
    s.clock_ok = true;                                      /* ... or the usual one, until following bursts by it fails */
    if (nac != eq2_nac) {                                   /* another system: what was learned was the last one's */
        p25fe_eq_default(&eq2);
        eq2_nac = (uint16_t)nac;
    }
    /* the scrambling sequence runs through the superframe, 360 bits a timeslot; the payload's begins 20 in */
    uint64_t v = ((uint64_t)(wacn & 0xFFFFF) << 24 | (uint64_t)(sysid & 0xFFF) << 12 | (nac & 0xFFF));
    uint64_t reg = v ^ v >> 4 ^ v >> 9 ^ v >> 15 ^ v >> 20 ^ v >> 34;
    for (unsigned slot = 0, i = 0; slot < 12; slot++)
        for (unsigned b = 0; b < 360; b++, i++) {
            if (b == 20 && lch_of(slot) == p25p2.lch) s.scr[scr_index(slot)] = reg;
            scr_bit(&reg);
        }
    p25vc.last_voice = p25vc.last_frame = p25fe.samples;
}

void p25p2_feed(const int16_t *samples, int count)
{
    for (int i = 0; i < count; i++) {
        uint32_t n = p25fe_put(samples[i]);
        s.base = n + 1 - p25fe.samples;
        if (s.mode == SEARCH) {
            correlate(n);
            if (s.cand && n - s.cand_n >= 3) {              /* past the peak, and the samples around it are in */
                s.cand = false;
                acquire(s.cand_n);
            }
        }
        while (s.mode == TRACK && (int32_t)(n - s.need) >= 0) symbol();
    }
}

void p25p2_gap(void)
{
    s.mode = SEARCH;
    s.cand = false;
    p25p2.locked = false;
    p25p2.slot = NO_SLOT;
}
