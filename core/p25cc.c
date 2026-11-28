/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* P25 Phase 1 trunking control channel decoder, streaming and integer only.
 *
 * The front end (p25fe.c: frame sync, symbol clock, equaliser, network ID) finds the frames and hands
 * over their symbols; this file reads the trunking frames among them. tools/p25dec.py is the reference.
 *
 *   blocks   A trunking frame carries up to three 98-symbol blocks: status symbols out,
 *            de-interleave, 4-state Viterbi on the soft symbols, CRC-16, then the message fields.
 *            A block that fails is read again from the same symbols in three other ways (block_retry).
 *   length   A trunking frame says how long it is (the last block is marked), so the front end is told
 *            where the next one starts and reads it even when noise has taken its sync.
 *
 * What the Python decoder does and this does not: the soft search over every NID code word, PDU frames,
 * reading back from a sync into a frame whose own sync was missed, and decoding each stretch twice in
 * overlapping windows. On the recordings this verifies 0 to 8 % fewer messages.
 *
 * Signed values are shifted right throughout (arithmetic shifts: gcc and clang, as everywhere else in
 * this firmware). Constants and layouts: tools/p25_tables.py cites the source of each. */
#include <string.h>
#include "p25cc.h"

#define SOFT_CAP    64                  /* symbol error cap in the Viterbi metric: 4 levels */
#define CALL_OVER   (3 * P25CC_RATE)    /* a talkgroup not granted for this long has finished its call */

p25cc_t p25cc;
void (*p25cc_on_block)(const uint8_t *block);

static struct {
    int8_t   soft[98];                  /* the block being collected, 1/16 level: through the equaliser... */
    int8_t   plain[98];                 /* ...and as plain symbol means (integrate and dump) */
    uint32_t sec_msgs, sec_blocks;      /* the second being counted */
    bool     started;
} d;

/* The front end keeps the clock and the frame counters; they are shown as this decoder's. */
static void mirror(void)
{
    p25cc.samples = p25fe.samples;
    p25cc.syncs = p25fe.syncs;
    p25cc.nids = p25fe.nids;
    p25cc.period = p25fe.period;
    p25cc.level = p25fe.level;
}

/* ---------------- tables ---------------- */
static unsigned crc16(const uint8_t *p)     /* CCITT over the 12 octets; 0 = good */
{
    uint32_t crc = 0;
    for (int i = 0; i < 12; i++)
        for (int j = 7; j >= 0; j--) {
            crc = crc << 1 | (p[i] >> j & 1);
            if (crc & 0x10000) crc = (crc & 0xFFFF) ^ 0x1021;
        }
    return (crc ^ 0xFFFF) & 0xFFFF;
}

/* ---------------- what the messages say ---------------- */
uint32_t p25cc_chan_hz(uint16_t chan)
{
    const p25cc_iden_t *e = &p25cc.idens[chan >> 12];
    unsigned num = chan & 0xFFF;
    if (!e->known) return 0;
    if (e->tdma > 1) num /= e->tdma;
    return e->base_hz + (uint32_t)e->step_125 * 125u * num;
}

bool p25cc_chan_tdma(uint16_t chan)
{
    const p25cc_iden_t *e = &p25cc.idens[chan >> 12];
    return e->known && e->tdma > 1;
}

/* A TDMA identifier's channel numbers count slots: the carrier is the number divided by the slots per
 * carrier (p25cc_chan_hz), the slot what is left over, and on a two-slot (Phase 2) carrier that is the
 * logical channel. (OP25 trunking.py get_tdma_slot; tools/p25p2_tables.py channel_slot; and the recording in
 * captures/p2: the call granted channel 356B, an odd number, was on logical channel 1.) */
unsigned p25cc_chan_slot(uint16_t chan)
{
    const p25cc_iden_t *e = &p25cc.idens[chan >> 12];
    return e->known && e->tdma > 1 ? (chan & 0xFFFu) % e->tdma : 0;
}

/* The table is ordered by when each call began, newest first, and a call in progress keeps its row:
 * a channel repeats every active grant about once a second, and a list that reshuffled each time could
 * not be read. A talkgroup that speaks again after CALL_OVER of silence is a new call and goes to the
 * top; when the table is full the entry heard longest ago makes room.
 * opts: the grant's service options, or -1 if this message has none. extra: flags to add; FULL_GRANT (not
 * kept as a flag) marks the message that starts a call, as against the updates that repeat while it lasts
 * (and for a while after: trunkrx.c tells a new call by it). A grant of a TDMA (Phase 2) channel is the same
 * opcode with a channel of a two-slot band plan, so the two phases are told apart by the channel alone. */
#define FULL_GRANT 0x100
static void call_seen(unsigned tg, unsigned chan, int opts, unsigned extra)
{
    p25cc_call_t e = { (uint16_t)tg, 0, 0, 0, 0, 0 };
    int i, n = p25cc.n_calls, oldest = 0;
    for (i = 0; i < n && p25cc.calls[i].tg != tg; i++)
        if (p25cc.samples - p25cc.calls[i].seen > p25cc.samples - p25cc.calls[oldest].seen) oldest = i;
    if (i < n) e = p25cc.calls[i];
    else if (n < P25CC_CALLS) p25cc.n_calls++;
    else i = oldest;
    if (e.grants && p25cc.samples - e.seen < CALL_OVER) {
        e.grants += e.grants < 0xFFFF;
    } else {
        memmove(&p25cc.calls[1], &p25cc.calls[0], (size_t)i * sizeof e);
        i = 0;
        e.grants = 1;
        e.flags &= (uint8_t)~P25CC_MARK;
    }
    e.chan = (uint16_t)chan;
    e.seen = p25cc.samples;
    if (extra & FULL_GRANT) e.granted = p25cc.samples;
    extra &= ~(unsigned)FULL_GRANT;
    if (opts >= 0) e.flags = (uint8_t)((e.flags & (P25CC_PATCH | P25CC_MARK)) | P25CC_OPTS | (opts & 0x40 ? P25CC_ENC : 0) | (opts & 0x80 ? P25CC_EMERG : 0));
    e.flags |= (uint8_t)extra;
    p25cc.calls[i] = e;
    p25cc.serial++;
}

static void iden_seen(unsigned id, uint32_t base5, unsigned step_125, unsigned tdma)
{
    p25cc_iden_t *e = &p25cc.idens[id & 15];
    if (!step_125 || base5 > 800000000u) return;            /* nothing above 4 GHz: not a band plan */
    e->base_hz = base5 * 5u;
    e->step_125 = (uint16_t)step_125;
    e->tdma = (uint8_t)tdma;
    e->known = 1;
}

/* Field layouts as p25dec.py decode_tsbk() (after OP25): a is octets 2..9, i.e. bits 79..16 of the block. */
static void message(const uint8_t *b)
{
    static const uint8_t slots[16] = { 1, 1, 1, 2, 4, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2 };
    unsigned op = b[0] & 0x3F, mfid = b[1];
    uint64_t a = 0;
    for (int i = 2; i < 10; i++) a = a << 8 | b[i];
#define F(shift, bits) ((uint32_t)(a >> ((shift) - 16)) & ((1u << (bits)) - 1))
    if (b[0] & 0x40) return;                                /* protected: the fields are encrypted */
    if (mfid == 0x90) {                                     /* Motorola: patch (supergroup) grants, and their updates */
        if (op == 0x02) call_seen(F(40, 16), F(56, 16), -1, P25CC_PATCH | FULL_GRANT);
        else if (op == 0x03) {
            call_seen(F(48, 16), F(64, 16), -1, P25CC_PATCH);
            if (F(16, 16) != F(48, 16)) call_seen(F(16, 16), F(32, 16), -1, P25CC_PATCH);
        }
        return;
    }
    if (mfid > 1) return;
    switch (op) {
    case 0x00: call_seen(F(40, 16), F(56, 16), (int)F(72, 8), FULL_GRANT); break;       /* group voice grant */
    case 0x02:                                                               /* grant update: two calls */
        call_seen(F(48, 16), F(64, 16), -1, 0);
        if (F(16, 16) != F(48, 16)) call_seen(F(16, 16), F(32, 16), -1, 0);
        break;
    case 0x03: call_seen(F(16, 16), F(48, 16), (int)F(72, 8), 0); break;       /* grant update, explicit channel */
    case 0x33: iden_seen(F(76, 4), (uint32_t)a, F(48, 10), slots[F(72, 4)]); break;
    case 0x34:
    case 0x3D: iden_seen(F(76, 4), (uint32_t)a, F(48, 10), 1); break;
    case 0x3A:                                                               /* RFSS status */
        p25cc.sysid = (uint16_t)F(56, 12);
        p25cc.rfss = (uint8_t)F(48, 8);
        p25cc.site = (uint8_t)F(40, 8);
        p25cc.cc_chan = (uint16_t)F(24, 16);
        p25cc.have |= P25CC_HAVE_SITE;
        break;
    case 0x3B:                                                               /* network status */
        p25cc.wacn = F(52, 20);
        p25cc.sysid = (uint16_t)F(40, 12);
        p25cc.cc_chan = (uint16_t)F(24, 16);
        p25cc.have |= P25CC_HAVE_NET;
        break;
    default: break;
    }
#undef F
}

/* ---------------- trunking block: 98 soft symbols -> 12 octets ---------------- */
/* trellis[state] holds, for input dibit i, the two dibits sent in nibble i (OP25 next_words) */
static const uint16_t trellis[4] = { 0xF1C2, 0x3D0E, 0x4A79, 0x86B5 };
static const uint8_t group[4] = { 0, 26, 50, 74 };          /* the interleaver: where coded dibit pair g was sent */

#ifdef P25_TRACE
static void block_encode(const uint8_t *msg, uint8_t *dibits)
{
    unsigned state = 0;
    for (int t = 0; t < 49; t++) {
        unsigned in = t < 48 ? (unsigned)(msg[t >> 2] >> (6 - 2 * (t & 3)) & 3) : 0, w = trellis[state] >> (4 * in) & 15;
        dibits[group[t & 3] + 2 * (t >> 2)] = (uint8_t)(w >> 2);
        dibits[group[t & 3] + 2 * (t >> 2) + 1] = (uint8_t)(w & 3);
        state = in;
    }
}
#endif

static bool block_decode(const int8_t *soft, uint8_t *out)
{
    static const int8_t level[4] = { 16, 48, -16, -48 };    /* dibit 0 +1, 1 +3, 2 -1, 3 -3 */
    uint16_t metric[4] = { 0, 0x4000, 0x4000, 0x4000 };
    uint8_t back[49];

    for (int t = 0; t < 49; t++) {
        const int8_t *v = &soft[group[t & 3] + 2 * (t >> 2)];
        uint8_t cost[2][4];
        uint16_t best[4] = { 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF };
        unsigned from = 0;
        for (int i = 0; i < 2; i++)
            for (int j = 0; j < 4; j++) {
                int e = v[i] - level[j];
                if (e < 0) e = -e;
                cost[i][j] = (uint8_t)(e < SOFT_CAP ? e : SOFT_CAP);
            }
        for (unsigned s = 0; s < 4; s++) {
            if (metric[s] >= 0x4000) continue;
            for (unsigned in = 0; in < 4; in++) {
                unsigned w = trellis[s] >> (4 * in) & 15;
                uint16_t m = (uint16_t)(metric[s] + cost[0][w >> 2] + cost[1][w & 3]);
                if (m < best[in]) { best[in] = m; from = (from & ~(3u << (2 * in))) | s << (2 * in); }
            }
        }
        memcpy(metric, best, sizeof metric);
        back[t] = (uint8_t)from;
    }
    unsigned state = 0;                                     /* the 49th dibit is a flush: it ends in state 0 */
    memset(out, 0, 12);
    for (int t = 48; t >= 0; t--) {
        if (t < 48) out[t >> 2] |= (uint8_t)(state << (6 - 2 * (t & 3)));
        state = back[t] >> (2 * state) & 3;
    }
    return crc16(out) == 0;
}

/* The block did not verify as the equaliser read it. The equaliser is right on average, not for every
 * stretch of every frame, and the same symbols read another way are a second, largely independent try:
 *   1  the mean of the equalised and the plain reading
 *   2  the plain reading
 *   3  the equalised one with its slow drift taken out: the error against the nearest level, averaged
 *      over the 12 symbols either side (the baseline wanders by up to a level over tens of symbols)
 * On the recordings these add 5 % to what verifies. The price is three more draws at the CRC's one in
 * 65536 for every block that is beyond saving: about one false message an hour on a fair signal, and
 * it has to carry one of the dozen opcodes message() acts on to be seen at all. */
static bool block_retry(unsigned reading, uint8_t *msg)
{
    int8_t alt[98];
    if (reading < 3) {
        for (int i = 0; i < 98; i++) {
            int v = p25fe_plain_map(d.plain[i]);
            alt[i] = (int8_t)(reading == 1 ? (v + d.soft[i]) / 2 : v);
        }
    } else {
        int8_t err[98];
        int sum = 0;
        for (int i = 0; i < 98; i++) {
            int y = d.soft[i], e = y - (y >= 32 ? 48 : y >= 0 ? 16 : y >= -32 ? -16 : -48);
            err[i] = (int8_t)(e > 16 ? 16 : e < -16 ? -16 : e);
            if (i <= 12) sum += err[i];
        }
        for (int i = 0; i < 98; i++) {
            int lo = i > 12 ? i - 12 : 0, hi = i < 85 ? i + 12 : 97;
            alt[i] = (int8_t)(d.soft[i] - (sum - err[i]) / (hi - lo));
            if (i + 13 < 98) sum += err[i + 13];
            if (i >= 12) sum -= err[i - 12];
        }
    }
    return block_decode(alt, msg);
}

/* ---------------- the front end's calls ---------------- */
/* Another system on this frequency: what was learned belongs to the old one. */
static void on_system(void)
{
    p25cc.nac = p25fe.nac;
    p25cc.have = P25CC_HAVE_NAC;
    p25cc.n_calls = 0;
    p25cc.serial++;
    memset(p25cc.idens, 0, sizeof p25cc.idens);
}

static unsigned on_frame(int duid)
{
    return duid == P25_TSBK ? P25FE_OPEN : 0;               /* voice, data: wait for the next sync */
}

/* A trunking frame of 1, 2 or 3 blocks is padded to 180, 288 or 360 symbols, and the next follows at once. */
static void on_symbol(unsigned j, int y)
{
    static const uint16_t length[3] = { 180, 288, 360 };
    unsigned i = (j - 56) % 98, block = (j - 56) / 98;
    bool ended = false;
    d.soft[i] = (int8_t)y;
    d.plain[i] = (int8_t)p25fe_plain();
    if (i < 97) return;
    mirror();
    uint8_t msg[12];
    bool ok = block_decode(d.soft, msg);
    for (unsigned r = 1; r <= 3 && !ok; r++) {
        ok = block_retry(r, msg);
        if (ok) p25cc.rescued++;
    }
    if (ok) {
#ifdef P25_TRACE
        uint8_t t[98];
        block_encode(msg, t);
        P25_TRACE_HOOK(p25_trace_truth, 56 + 98 * block, 98, t, 0, 30);
#endif
        p25cc.msgs++;
        p25cc.last_msg = p25cc.samples;
        message(msg);
        if (p25cc_on_block) p25cc_on_block(msg);
        if (msg[0] & 0x80) { p25fe_frame_end(length[block]); ended = true; }   /* the frame's last block */
    } else {
        p25cc.crc_fail++;
    }
    if (block == 2 && !ended) p25fe_frame_end(length[2]);
}

static void on_second(void)
{
    mirror();
    uint32_t blocks = p25cc.msgs + p25cc.crc_fail;
    unsigned rate = p25cc.msgs - d.sec_msgs;
    p25cc.rate = (uint8_t)(rate > 255 ? 255 : rate);
    p25cc.good_pct = (uint8_t)(blocks != d.sec_blocks ? rate * 100u / (blocks - d.sec_blocks) : 0);
    d.sec_msgs = p25cc.msgs;
    d.sec_blocks = blocks;
}

static const p25fe_user_t user = { on_frame, on_symbol, on_second, on_system, 0 };

/* ---------------- the stream ---------------- */
void p25cc_reset(void)
{
    memset(&p25cc, 0, sizeof p25cc);
    memset(&d, 0, sizeof d);
    d.started = true;
    p25fe_reset();
    p25fe_use(&user, false, false);
    mirror();
}

void p25cc_gap(void)
{
    if (!d.started) { p25cc_reset(); return; }
    p25fe_use(&user, false, false);                         /* the voice decoder may have had the front end */
    mirror();                                               /* ... and the clock ran on meanwhile: the calls have aged */
}

void p25cc_feed(const int16_t *samples, int count)
{
    if (!d.started) p25cc_reset();
    p25fe_feed(samples, count);
    mirror();
}
