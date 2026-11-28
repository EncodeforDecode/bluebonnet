/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Receiver extras on BK4819 #1: tone scan, NOAA 1050 Hz alert tone, MDC1200 decode.
 *
 * NONE OF THIS HAS RUN ON A RADIO YET. Every register use is marked with where it comes from:
 *   [stock]    seen in the stock firmware V1.14 disassembly (address given): high confidence
 *   [k5]       from the open Quansheng UV-K5 firmwares, which document the same chip
 *              (DualTachyon/uv-k5-firmware and OneOfEleven/uv-k5-firmware-custom, both Apache-2.0):
 *              medium confidence, the chip is the same but this board has not confirmed it
 *   [inferred] my own reading: check it first when something does not work
 * The "bkf" console commands at the end of the file exist to settle these on the radio.
 *
 * RECEIVE ONLY. Every write goes through bkf_write(), which passes a short list of registers and
 * nothing else: register 0x30 only with the receive values 0x0200 / 0xBFF1, register 0x59 never
 * with its FSK-transmit bit. Registers 0x33 and 0x36 and all GPIO are out of this file's reach.
 *
 * No hook into bk4819.c is needed: each feature looks at register 0x51 (which hal_radio_tune
 * rewrites on every channel change) to notice a retune, and puts back what it found there.
 * This file is GPL-3.0 like bk4819.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "board.h"
#include "console.h"
#include "hal.h"
#include "bk_features.h"

#define rd(reg) bk1_read(reg)
static uint16_t blocked;                           /* writes refused by the list below: must stay 0 */

static void bkf_write(uint8_t reg, uint16_t val)
{
    switch (reg) {
    case 0x30:                                     /* receiver off-and-on again, never a transmit value */
        if (val != 0x0200 && val != 0xBFF1) { blocked++; return; }
        break;
    case 0x59:                                     /* FSK control: bit 11 would start an FSK transmission */
        if (val & 0x0800) { blocked++; return; }
        break;
    case 0x02: case 0x07: case 0x3F: case 0x51: case 0x58:
    case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x72:
        break;
    default:
        blocked++;
        return;
    }
    bk1_write(reg, val);
}
#define wr(reg, val) bkf_write(reg, val)

/* Restart the receiver's signal processing, as hal_radio_tune does after setting the frequency.
 * [stock] 0x8004FCE: 0x30 = 0x0200 then 0xBFF1. */
static void rx_restart(void)
{
    wr(0x30, 0x0200);
    wr(0x30, 0xBFF1);
}

/* ======================================================================================
 * 1. Tone scan
 *
 * [stock] 0x802266E calls 0x800438C then 0x8004264:
 *     0x51 = 0x0300, wait 200 ms, restart the receiver (0x37 = 0x1F0F, 0x30 = 0x0200, 0xBFF1),
 *     then every millisecond for up to a second:
 *       0x69 bit 15 clear = DCS found; bit 14 = it is a 24-bit code (not decoded);
 *            word = (0x69 & 0xFFF) << 12 | (0x6A & 0xFFF); 0x555555 / 0xAAAAAA mean "not DCS, look
 *            at CTCSS"; 0x800000 / 0xFFFFFF / 0x7FFFFF mean nothing; otherwise the low 23 bits are
 *            rotated and looked up in the code table (0x80071C8)
 *       0x68 bit 15 clear = CTCSS found; frequency in 0.1 Hz = (0x68 & 0x1FFF) * 200 / 413,
 *            accepted above 50.0 Hz
 * [k5] BK4819_SetScanFrequency / BK4819_GetCxCSSScanResult agree bit for bit (0x51 = 0x0300 is
 *     "both automatic tone bandwidth modes off"), and that firmware restarts the receiver and reads
 *     again until two readings agree. Here both CTCSS and DCS need two readings that agree, each
 *     from its own receiver restart: random noise decodes as a listed DCS code about once in 3000.
 * 0x37 is not rewritten: hal_radio_tune left it at 0x1F0F already.
 * [inferred] that register 0x51 reads back what was written (the fagci RT-880 firmware does
 *     read-modify-write on it, so very likely). "bk 51" on the console shows it.
 * ====================================================================================== */
#define TS_REG51     0x0300
#define TS_SETTLE_MS 200u                          /* [stock] */
#define TS_POLL_MS   20u
#define TS_AGAIN_MS  100u                          /* after a restart, before the confirming read */
#define TS_RETRY_MS  1500u                         /* nothing found: restart and listen again ([stock] gives up at 1000) */
enum { TS_OFF, TS_SETTLE, TS_LISTEN, TS_FOUND };
static struct {
    uint8_t  phase;
    bool     by_console;                           /* started with "bkf tone start": the console polls it */
    uint16_t saved51;                              /* the channel's own tone configuration */
    uint16_t cand, found;
    uint16_t r68, r69, r6a;                        /* last readings, for the console */
    uint16_t wait, reads, restarts;
    uint32_t at, since;
} ts;

/* One look at the scan registers -> tone word, or 0. */
static uint16_t ts_read(void)
{
    bool try_ctcss = true;
    ts.reads++;
    ts.r69 = rd(0x69);
    if (!(ts.r69 & 0x8000)) {
        ts.r6a = rd(0x6A);
        uint32_t word = (uint32_t)(ts.r69 & 0xFFF) << 12 | (ts.r6a & 0xFFF);
        if (word != 0x555555 && word != 0xAAAAAA) {            /* [stock]: those two mean "a plain tone" */
            if (ts.r69 & 0x4000) return 0;                     /* 24-bit code: the stock does not decode it either */
            uint16_t t = bkf_dcs_from_word(word & 0x7FFFFF);
            if (t) return t;
            try_ctcss = false;                                 /* [stock]: an unknown DCS word ends the attempt */
        }
    }
    if (!try_ctcss) return 0;
    ts.r68 = rd(0x68);
    if (ts.r68 & 0x8000) return 0;
    return bkf_ctcss_tone(bkf_ctcss_tenths(ts.r68));
}

void hal_tonescan_start(void)
{
    uint16_t r51 = rd(0x51);
    if (r51 != TS_REG51) ts.saved51 = r51;
    else if (ts.phase == TS_OFF) ts.saved51 = 0;   /* a scan value left behind is not a channel's setting */
    ts.cand = ts.found = 0;
    ts.by_console = false;
    wr(0x51, TS_REG51);
    ts.phase = TS_SETTLE;
    ts.at = board_ticks;
    ts.wait = TS_SETTLE_MS;
}

bool hal_tonescan_result(uint16_t *tone)
{
    if (ts.phase == TS_OFF) return false;
    if (ts.phase == TS_FOUND) { *tone = ts.found; return true; }
    uint32_t now = board_ticks;
    if (now - ts.at < ts.wait) return false;
    ts.at = now;

    uint16_t r51 = rd(0x51);
    if (r51 != TS_REG51) {                         /* the channel changed under the scan: start over on the new one */
        ts.saved51 = r51;
        ts.cand = 0;
        wr(0x51, TS_REG51);
        ts.phase = TS_SETTLE;
        ts.wait = TS_SETTLE_MS;
        return false;
    }
    if (ts.phase == TS_SETTLE) {
        rx_restart();
        ts.restarts++;
        ts.phase = TS_LISTEN;
        ts.since = now;
        ts.wait = TS_AGAIN_MS;
        return false;
    }
    ts.wait = TS_POLL_MS;
    uint16_t t = ts_read();
    if (!t) {
        if (now - ts.since > TS_RETRY_MS) { rx_restart(); ts.restarts++; ts.since = now; ts.wait = TS_AGAIN_MS; }
        return false;
    }
    if (t == ts.cand) {
        ts.found = t;
        ts.phase = TS_FOUND;
        *tone = t;
        return true;
    }
    ts.cand = t;                                   /* first sighting: measure once more from scratch */
    rx_restart();
    ts.restarts++;
    ts.since = now;
    ts.wait = TS_AGAIN_MS;
    return false;
}

void hal_tonescan_stop(void)
{
    if (ts.phase == TS_OFF) return;
    /* Only 0x51 was changed (0x07 and 0x08 still hold the channel's tone), and only put it back if
     * it is still ours: after a retune it already holds the new channel's setting. */
    if (rd(0x51) == TS_REG51) wr(0x51, ts.saved51);
    ts.phase = TS_OFF;
    ts.by_console = false;
}

/* ======================================================================================
 * 2. NOAA 1050 Hz warning alarm tone
 *
 * The chip has a mode for exactly this: register 0x51 bit 10, "1050 Hz detection mode: CTC1 should
 * be set to 1050/4 Hz" (Beken's own wording, quoted in the UV-K5 sources). The ordinary CTCSS
 * detector then answers for 1050 Hz, on the same flag the tone squelch uses.
 * [k5] BK4819_SetCTCSSFrequency(2625): 0x51 = 0x944A, 0x07 = 262.5 Hz * 20.64888 = 5420, and the
 *     weather-alert code acts on "CTCSS found". That is the stock Quansheng weather alert.
 * [stock] RT-880: CTCSS receive is 0x51 = 0x9041 with 0x07 = tenths * 413 / 200 (0x80043CA) and
 *     "found" is 0x0C bit 10, as bk4819.c uses. The RT-880 stock never sets bit 10 itself, so the
 *     1050 Hz mode is [k5] only. The value here is the stock CTCSS value plus bit 10: 0x9441.
 * If the radio never reports the tone, the control word and the mode bit can be changed from the
 * console ("bkf wx cw", "bkf wx mode") while a 1050 Hz tone is on the air.
 *
 * Arming needs registers 0x51 and 0x07, which belong to the channel's tone squelch. So the
 * detector arms itself only where the channel has no tone (0x51 reads 0, as hal_radio_tune leaves
 * it - every weather channel), and every retune disarms it, which the next call notices.
 * ====================================================================================== */
#define WX_SETTLE_MS  250u                         /* after arming, before the flag means anything */
#define WX_ON_MS      300u                         /* the flag must hold this long ... */
#define WX_OFF_MS     400u                         /* ... and be gone this long (the alarm lasts 8-10 s) */
static struct {
    uint16_t cfg, cw;
    bool     running, present;
    uint16_t arms;
    uint32_t armed_at, since, last_hit;
} wx = { .cfg = 0x9441, .cw = 5420 };

bool hal_radio_wx_tone(void)
{
    uint32_t now = board_ticks;
    uint16_t r51 = rd(0x51);
    if (r51 != wx.cfg) {
        wx.running = wx.present = false;
        if (r51 == 0x0000) {                       /* a channel without a tone: the detector is free */
            wr(0x51, wx.cfg);
            wr(0x07, wx.cw & 0x1FFF);              /* bits 14-13 = 0 select CTC1 [k5] */
            wx.armed_at = now;
            wx.arms++;
        }
        return false;
    }
    if (now - wx.armed_at < WX_SETTLE_MS) return false;
    bool hit = (rd(0x0C) >> 10) & 1;
    if (hit && !hal_radio_carrier()) hit = false;  /* noise on an empty channel is not an alarm */
    if (hit) {
        if (!wx.running) { wx.running = true; wx.since = now; }
        wx.last_hit = now;
        if (now - wx.since >= WX_ON_MS) wx.present = true;
    } else {
        wx.running = false;
        if (wx.present && now - wx.last_hit >= WX_OFF_MS) wx.present = false;
    }
    return wx.present;
}

/* ======================================================================================
 * 3. MDC1200
 *
 * The stock firmware's "MDC" is not MDC1200: it is Radtel's own 16-byte packet through the chip's
 * FFSK modem with the chip's scrambler and CRC. Its receive flow is still the pattern to follow,
 * and the modem settings for 1200/1800 Hz FFSK are the same ones MDC1200 needs:
 * [stock] 0x8004AE8: 0x72 = 0x3065 (1200 Hz), 0x58 = 0x37C3 (FFSK 1200/1800 both ways, enabled),
 *         0x5C = 0x5665, 0x5D = 0x0F00 (16 bytes: length - 1 in the high byte)
 *         0x80049DC: 0x3F = 0x2800, 0x59 = 0x4028 (clear receive FIFO), 0x59 = 0x3028 (receive on,
 *         scrambled); then tone 2 is switched off again (0x70 = 0), so 0x70 is left alone here
 *         0x8004460 / 0x801D6F4: 0x0C bit 0 = an interrupt is waiting; 0x02 = 0 acknowledges it;
 *         then eight words are read from 0x5F in one go - the FIFO holds a whole packet
 *         0x80049C0: off = 0x3F = 0, 0x59 = 0x0028 (and 0x58 = 0)
 * [k5] OneOfEleven BK4819_enable_mdc1200_rx / MDC1200_process_rx, which receives real MDC1200:
 *         0x5A / 0x5B = 0x7240 / 0x99A7: the last four sync bytes as the modem sees them (the
 *         40-bit sync, differentially coded, complemented; the host test recomputes them)
 *         0x5C = 0x5625: as stock but with the chip's CRC off (bit 6)
 *         0x5D = 0x0D00: 14 bytes, one MDC block
 *         0x5E = 0x0201: "almost full" after one word
 *         0x59 without bit 13: no scrambling
 *         0x3F / 0x02 bits: 1 = sync found, 12 = FIFO almost full, 13 = receive finished
 *         0x0B bit 7 / 6 = the sync matched complemented / as written
 *         after an acknowledge, reading 0x02 gives the interrupts that were waiting
 *         FIFO words carry the earlier byte in the low half
 * [inferred] taking one word per "almost full" and the rest at "receive finished", so that it
 *     works whether this is polled every millisecond or every 50 ms; and trying both bit senses
 *     and both byte orders in software, the CRC choosing, so that neither [k5] convention has to
 *     be right. What the modem cannot be relied on for is MDC's preamble, which carries no bit
 *     reversals the way the modem's own preamble does: reception has to be proven on the air.
 *
 * The modem is switched on by the first hal_mdc_poll() and stays on across retunes (bk4819.c never
 * writes these registers); it is checked every two seconds and reprogrammed if something reset it.
 * ====================================================================================== */
#define MDC_REG58   0x37C3
#define MDC_REG59   0x0028                         /* [stock] low bits: preamble length, 4-byte sync */
#define MDC_FIFO_CLEAR 0x4000
#define MDC_RX_ON   0x1000
#define MDC_IRQ_SYNC 0x0002
#define MDC_IRQ_WORD 0x1000
#define MDC_IRQ_DONE 0x2000
#define MDC_WORDS   BKF_MDC_WORDS
#define MDC_STALL_MS 400u                          /* a block lasts 93 ms */
static struct {
    bool     on, disabled, neg;
    uint8_t  n, hyp, op, arg;
    int8_t   how;
    uint16_t w[MDC_WORDS], last_w[MDC_WORDS];
    uint16_t id, irq, r0b;
    uint16_t syncs, words, dones, good, bad, stalls, setups;
    uint32_t check_at, sync_at;
} mdc;

static void mdc_listen(void)
{
    wr(0x59, MDC_FIFO_CLEAR | MDC_REG59);
    wr(0x59, MDC_RX_ON | MDC_REG59);
    mdc.n = 0;
}

static void mdc_setup(void)
{
    wr(0x72, 0x3065);
    wr(0x58, MDC_REG58);
    wr(0x5A, 0x7240);
    wr(0x5B, 0x99A7);
    wr(0x5C, 0x5625);
    wr(0x5D, (BKF_MDC_BYTES - 1) << 8);
    wr(0x5E, 0x0201);
    mdc_listen();
    wr(0x02, 0);
    wr(0x3F, MDC_IRQ_SYNC | MDC_IRQ_WORD | MDC_IRQ_DONE);
    mdc.on = true;
    mdc.setups++;
}

static void mdc_shutdown(void)
{
    wr(0x3F, 0x0000);
    wr(0x59, MDC_REG59);
    wr(0x58, 0x0000);
    mdc.on = false;
    mdc.n = 0;
}

/* The hypothesis that last worked is tried first; before that, the modem's own sync-polarity flag. */
static bool mdc_decode_words(const uint16_t *w, uint8_t *op, uint8_t *arg, uint16_t *id)
{
    uint8_t hyp = mdc.good ? mdc.hyp : (mdc.neg ? 1u : 0u);
    int how = bkf_mdc_decode_words(w, &hyp, op, arg, id);
    if (how < 0) return false;
    mdc.hyp = hyp;
    mdc.how = (int8_t)how;
    return true;
}

bool hal_mdc_poll(uint8_t *op, uint8_t *arg, uint16_t *unit_id)
{
    if (mdc.disabled) return false;
    uint32_t now = board_ticks;
    if (!mdc.on || (!mdc.n && (int32_t)(now - mdc.check_at) >= 0)) {
        mdc.check_at = now + 2000;
        if (!mdc.on || rd(0x58) != MDC_REG58 || !(rd(0x59) & MDC_RX_ON)) mdc_setup();
    }
    if (mdc.n && now - mdc.sync_at > MDC_STALL_MS) { mdc.stalls++; mdc_listen(); }
    if (!(rd(0x0C) & 1)) return false;

    wr(0x02, 0);
    uint16_t irq = rd(0x02);
    mdc.irq = irq;
    mdc.r0b = rd(0x0B);
    if (irq & MDC_IRQ_SYNC) {
        mdc.n = 0;
        mdc.neg = (mdc.r0b >> 7) & 1;
        mdc.sync_at = now;
        mdc.syncs++;
    }
    if ((irq & MDC_IRQ_WORD) && mdc.n < MDC_WORDS) {
        if (!mdc.n && !(irq & MDC_IRQ_SYNC)) mdc.sync_at = now;
        mdc.w[mdc.n++] = rd(0x5F);
        mdc.words++;
    }
    if (irq & MDC_IRQ_DONE) {
        while (mdc.n < MDC_WORDS) mdc.w[mdc.n++] = rd(0x5F);
        mdc.dones++;
    }
    if (mdc.n < MDC_WORDS) return false;

    memcpy(mdc.last_w, mdc.w, sizeof mdc.last_w);
    mdc_listen();
    if (!mdc_decode_words(mdc.last_w, &mdc.op, &mdc.arg, &mdc.id)) { mdc.bad++; return false; }
    mdc.good++;
    *op = mdc.op;
    *arg = mdc.arg;
    *unit_id = mdc.id;
    return true;
}

/* ======================================================================================
 * Console. Reading only, one "ok" line each:
 *   bkf              the raw registers behind all three features
 *   bkf tone         scan registers decoded as they stand, and the scan's own state
 *   bkf wx           the alert-tone detector (this is also one poll of it, as the firmware does)
 *   bkf mdc          modem registers, counters, the last block received and how it decoded
 *   bkf mdc test     runs a known MDC1200 block through the decoder on this processor
 * Driving a feature by hand when no screen does it yet:
 *   bkf tone start | bkf tone stop     then "bkf tone" repeatedly: each one is a poll
 *   bkf mdc poll                       one hal_mdc_poll(); send it a few times a second
 *   bkf mdc on | bkf mdc off           modem on, or off and left off (if it disturbs the audio)
 *   bkf wx cw <hex> | bkf wx mode 0|1  try another CTC1 control word / plain CTCSS detection
 * ====================================================================================== */
static void tone_text(uint16_t tone, char *out, size_t size)
{
    unsigned v = TONE_VALUE(tone);
    switch (TONE_TYPE(tone)) {
    case 1: snprintf(out, size, "%u.%uHz", v / 10, v % 10); break;
    case 2: snprintf(out, size, "D%03oN", v); break;
    case 3: snprintf(out, size, "D%03oI", v); break;
    default: snprintf(out, size, "none");
    }
}

static void console_tone(void)
{
    static const char *const phase[] = { "off", "settle", "listen", "found" };
    uint16_t polled = 0;
    if (ts.by_console) hal_tonescan_result(&polled);
    uint16_t r51 = rd(0x51), r69 = rd(0x69), r6a = rd(0x6A), r68 = rd(0x68), r0c = rd(0x0C);
    uint32_t word = (uint32_t)(r69 & 0xFFF) << 12 | (r6a & 0xFFF);
    char dcs[12], ct[12], cand[12], found[12];
    tone_text((r69 & 0xC000) ? 0 : bkf_dcs_from_word(word & 0x7FFFFF), dcs, sizeof dcs);
    tone_text((r68 & 0x8000) ? 0 : bkf_ctcss_tone(bkf_ctcss_tenths(r68)), ct, sizeof ct);
    tone_text(ts.cand, cand, sizeof cand);
    tone_text(ts.found, found, sizeof found);
    console_printf("ok tone phase=%s r51=%04x saved51=%04x | r69=%04x r6a=%04x word=%06lx dcs=%s | r68=%04x raw=%u ctcss=%s | "
                   "cand=%s found=%s(%04x) reads=%u restarts=%u r0c=%04x\r\n",
                   phase[ts.phase & 3], r51, ts.saved51, r69, r6a, (unsigned long)word, dcs, r68,
                   (r68 & 0x8000) ? 0 : bkf_ctcss_tenths(r68), ct, cand, found, ts.found, ts.reads, ts.restarts, r0c);
}

static void console_wx(void)
{
    bool present = hal_radio_wx_tone();
    uint16_t r51 = rd(0x51), r0c = rd(0x0C);
    uint32_t now = board_ticks;
    console_printf("ok wx present=%d armed=%d flag=%d squelch=%d held_ms=%lu | r51=%04x want51=%04x cw=%u r07=%04x r0c=%04x arms=%u\r\n",
                   present, r51 == wx.cfg, (r0c >> 10) & 1, (r0c >> 1) & 1,
                   wx.running ? (unsigned long)(now - wx.since) : 0ul, r51, wx.cfg, wx.cw, rd(0x07), r0c, wx.arms);
}

static void console_mdc(void)
{
    const uint16_t *w = mdc.last_w;
    console_printf("ok mdc on=%d disabled=%d | r58=%04x r59=%04x r5a=%04x r5b=%04x r5c=%04x r5d=%04x r5e=%04x r3f=%04x r0c=%04x | "
                   "irq=%04x r0b=%04x sync=%u word=%u done=%u stall=%u setup=%u partial=%u | good=%u bad=%u how=%d hyp=%u "
                   "last=%02x/%02x/%04x raw=%04x %04x %04x %04x %04x %04x %04x\r\n",
                   mdc.on, mdc.disabled, rd(0x58), rd(0x59), rd(0x5A), rd(0x5B), rd(0x5C), rd(0x5D), rd(0x5E), rd(0x3F), rd(0x0C),
                   mdc.irq, mdc.r0b, mdc.syncs, mdc.words, mdc.dones, mdc.stalls, mdc.setups, mdc.n,
                   mdc.good, mdc.bad, mdc.how, mdc.hyp, mdc.op, mdc.arg, mdc.id, w[0], w[1], w[2], w[3], w[4], w[5], w[6]);
}

/* ID 1234 PTT press as a BK4819 FIFO would deliver it (low byte first); the same block is in the
 * host test. Run backwards through both byte orders and bit senses the way a live block is. */
static void console_mdc_test(void)
{
    static const uint16_t block[MDC_WORDS] = { 0x21b6, 0xc6c0, 0x2afa, 0xf94c, 0xedff, 0x0ceb, 0x33c5 };
    uint8_t op = 0, arg = 0, hyp = mdc.hyp;
    int8_t how = mdc.how;
    uint16_t id = 0, flipped[MDC_WORDS];
    bool a = mdc_decode_words(block, &op, &arg, &id) && op == 0x01 && arg == 0x80 && id == 0x1234 && mdc.how == 0;
    unsigned ha = mdc.hyp;
    for (int i = 0; i < MDC_WORDS; i++) flipped[i] = (uint16_t)~(block[i] << 8 | block[i] >> 8);
    flipped[3] ^= 0x0100;                          /* and one misjudged tone */
    bool b = mdc_decode_words(flipped, &op, &arg, &id) && op == 0x01 && arg == 0x80 && id == 0x1234;
    unsigned hb = mdc.hyp;
    int howb = mdc.how;
    mdc.hyp = hyp;
    mdc.how = how;
    if (a && b && hb == 3 && howb == BKF_MDC_TONE_REPAIR)
        console_printf("ok mdc test pass hyp=%u then hyp=%u repair=%d\r\n", ha, hb, howb);
    else
        console_printf("err mdc test a=%d b=%d hyp=%u/%u how=%d\r\n", a, b, ha, hb, howb);
}

bool bk_features_console(char *line)
{
    if (strncmp(line, "bkf", 3) || (line[3] && line[3] != ' ')) return false;
    const char *arg = line[3] ? line + 4 : "";
    if (!*arg) {
        console_printf("ok bkf 0c=%04x 02=%04x 0b=%04x 30=%04x 3f=%04x | 51=%04x 07=%04x 68=%04x 69=%04x 6a=%04x | "
                       "58=%04x 59=%04x 5a=%04x 5b=%04x 5c=%04x 5d=%04x 5e=%04x 70=%04x 72=%04x | scan=%u wx=%d mdc=%d blocked=%u\r\n",
                       rd(0x0C), rd(0x02), rd(0x0B), rd(0x30), rd(0x3F), rd(0x51), rd(0x07), rd(0x68), rd(0x69), rd(0x6A),
                       rd(0x58), rd(0x59), rd(0x5A), rd(0x5B), rd(0x5C), rd(0x5D), rd(0x5E), rd(0x70), rd(0x72),
                       ts.phase, wx.present, mdc.on, blocked);
    } else if (!strcmp(arg, "tone")) {
        console_tone();
    } else if (!strcmp(arg, "tone start")) {
        hal_tonescan_start();
        ts.by_console = true;
        console_printf("ok tone scan started, saved51=%04x\r\n", ts.saved51);
    } else if (!strcmp(arg, "tone stop")) {
        hal_tonescan_stop();
        console_printf("ok tone scan stopped, r51=%04x\r\n", rd(0x51));
    } else if (!strcmp(arg, "wx")) {
        console_wx();
    } else if (!strncmp(arg, "wx cw ", 6) || !strncmp(arg, "wx mode ", 8)) {
        uint16_t was = wx.cfg;
        if (arg[3] == 'c') wx.cw = (uint16_t)(strtoul(arg + 6, 0, 16) & 0x1FFF);
        else wx.cfg = arg[8] == '0' ? 0x9040 : 0x9441;         /* 0x9040: plain CTCSS detection, told apart from a channel's 0x9041 */
        if (rd(0x51) == was) wr(0x51, 0x0000);                 /* armed: let the next poll arm again with the new values */
        unsigned long tenths = (unsigned long)wx.cw * 800ul / 413ul;
        console_printf("ok wx want51=%04x cw=%04x: %lu.%lu Hz in 1050 mode, a quarter of that in plain mode\r\n",
                       wx.cfg, wx.cw, tenths / 10, tenths % 10);
    } else if (!strcmp(arg, "mdc")) {
        console_mdc();
    } else if (!strcmp(arg, "mdc test")) {
        console_mdc_test();
    } else if (!strcmp(arg, "mdc poll")) {
        uint8_t op, a;
        uint16_t id;
        if (hal_mdc_poll(&op, &a, &id)) console_printf("ok mdc packet op=%02x arg=%02x id=%04x how=%d hyp=%u\r\n", op, a, id, mdc.how, mdc.hyp);
        else console_printf("ok mdc none on=%d sync=%u word=%u done=%u good=%u bad=%u partial=%u\r\n",
                            mdc.on, mdc.syncs, mdc.words, mdc.dones, mdc.good, mdc.bad, mdc.n);
    } else if (!strcmp(arg, "mdc on")) {
        mdc.disabled = false;
        mdc_setup();
        console_printf("ok mdc modem on r58=%04x r59=%04x\r\n", rd(0x58), rd(0x59));
    } else if (!strcmp(arg, "mdc off")) {
        mdc.disabled = true;
        mdc_shutdown();
        console_printf("ok mdc modem off r58=%04x r59=%04x\r\n", rd(0x58), rd(0x59));
    } else {
        console_printf("err bkf [tone [start|stop] | wx [cw <hex> | mode 0|1] | mdc [test|poll|on|off]]\r\n");
    }
    return true;
}
