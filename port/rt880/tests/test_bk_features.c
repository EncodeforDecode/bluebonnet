/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Host test for the hardware-free half of the receiver extras (port/rt880/bk_features.h).
 *
 *   cc -std=gnu11 -Wall -Wextra -Iport/rt880 port/rt880/tests/test_bk_features.c -o /tmp/test_bk_features
 *   /tmp/test_bk_features
 *
 * Exit status 0 and a last line "ok ..." mean every check passed.
 */
#include <stdio.h>
#include <string.h>
#include "bk_features.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; printf("FAIL line %d: %s\n", __LINE__, #cond); } } while (0)

static uint32_t rng_state = 0x1234567u;
static uint32_t rng(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

/* ---------------- MDC1200 ---------------- */

/* Published example (OneOfEleven, mdc1200.c): "OP 01 ARG 80 ID 1234 CRC 2E3E STATUS 00 FEC 6580A862DD8808". */
static void test_mdc_reference_block(void)
{
    uint8_t b[BKF_MDC_BYTES] = { 0x01, 0x80, 0x12, 0x34 };
    uint16_t crc = bkf_mdc_crc(b, 4);
    CHECK(crc == 0x3E2E);
    b[4] = (uint8_t)crc;
    b[5] = (uint8_t)(crc >> 8);
    bkf_mdc_parity(b);
    static const uint8_t want[BKF_MDC_BYTES] = { 0x01, 0x80, 0x12, 0x34, 0x2E, 0x3E, 0x00, 0x65, 0x80, 0xA8, 0x62, 0xDD, 0x88, 0x08 };
    CHECK(!memcmp(b, want, sizeof want));
    CHECK(bkf_mdc_correct(b) == 0);                 /* a clean block needs no correction */
    CHECK(!memcmp(b, want, sizeof want));
}

/* The bytes a BK4819 FIFO carries for ID 1234, PTT press (01 80) and release (01 00), as derived
 * independently in YaziAranea's RT880 firmware (crates/signaling/src/mdc1200.rs, MIT) from the
 * same reference: the 14 bytes after ff ff ff fb 72 40 99 a7. */
static const uint8_t air_begin[BKF_MDC_BYTES] = { 0xb6, 0x21, 0xc0, 0xc6, 0xfa, 0x2a, 0x4c, 0xf9, 0xff, 0xed, 0xeb, 0x0c, 0xc5, 0x33 };
static const uint8_t air_end[BKF_MDC_BYTES]   = { 0xb3, 0x3e, 0x73, 0xf3, 0xfc, 0x29, 0x4a, 0xcf, 0xf9, 0xeb, 0xeb, 0x09, 0xc9, 0x0f };

static void test_mdc_known_air_bytes(void)
{
    uint8_t air[BKF_MDC_BYTES], op = 0, arg = 0;
    uint16_t id = 0;
    bkf_mdc_encode(0x01, 0x80, 0x1234, air);
    CHECK(!memcmp(air, air_begin, sizeof air));
    bkf_mdc_encode(0x01, 0x00, 0x1234, air);
    CHECK(!memcmp(air, air_end, sizeof air));

    CHECK(bkf_mdc_decode(air_begin, false, &op, &arg, &id) == 0);
    CHECK(op == 0x01 && arg == 0x80 && id == 0x1234);
    CHECK(bkf_mdc_decode(air_end, false, &op, &arg, &id) == 0);
    CHECK(op == 0x01 && arg == 0x00 && id == 0x1234);

    /* the complement convention decodes only when told so */
    uint8_t inv[BKF_MDC_BYTES];
    for (int i = 0; i < BKF_MDC_BYTES; i++) inv[i] = (uint8_t)~air_begin[i];
    CHECK(bkf_mdc_decode(inv, true, &op, &arg, &id) == 0);
    CHECK(op == 0x01 && arg == 0x80 && id == 0x1234);
    CHECK(bkf_mdc_decode(inv, false, &op, &arg, &id) < 0);
    CHECK(bkf_mdc_decode(air_begin, true, &op, &arg, &id) < 0);
}

/* Words as the BK4819 FIFO hands them over, in each of the four conventions the firmware allows
 * for, from every starting guess; and the block "bkf mdc test" uses on the radio. */
static void test_mdc_fifo_words(void)
{
    static const uint16_t block[BKF_MDC_WORDS] = { 0x21b6, 0xc6c0, 0x2afa, 0xf94c, 0xedff, 0x0ceb, 0x33c5 };
    for (unsigned conv = 0; conv < 4; conv++) {
        uint16_t w[BKF_MDC_WORDS];
        for (int i = 0; i < BKF_MDC_WORDS; i++) {
            uint8_t first = air_begin[2 * i], second = air_begin[2 * i + 1];
            if (conv & 1) { first = (uint8_t)~first; second = (uint8_t)~second; }
            w[i] = (conv & 2) ? (uint16_t)(first << 8 | second) : (uint16_t)(second << 8 | first);
        }
        if (conv == 0) CHECK(!memcmp(w, block, sizeof w));
        for (unsigned start = 0; start < 4; start++) {
            uint8_t hyp = (uint8_t)start, op = 0, arg = 0;
            uint16_t id = 0;
            CHECK(bkf_mdc_decode_words(w, &hyp, &op, &arg, &id) == 0);
            CHECK(hyp == conv && op == 0x01 && arg == 0x80 && id == 0x1234);
            uint16_t bad[BKF_MDC_WORDS];
            memcpy(bad, w, sizeof bad);
            bad[3] ^= 0x0100;                       /* one misjudged tone, as "bkf mdc test" does */
            hyp = (uint8_t)start;
            CHECK(bkf_mdc_decode_words(bad, &hyp, &op, &arg, &id) == BKF_MDC_TONE_REPAIR);
            CHECK(hyp == conv && op == 0x01 && arg == 0x80 && id == 0x1234);
        }
    }
}

/* The 40-bit sync, differentially coded and complemented the same way, gives the modem's sync
 * words: the last four bytes are what bk_features.c writes to registers 0x5A and 0x5B. */
static void test_mdc_sync_words(void)
{
    static const uint8_t sync[5] = { 0x07, 0x09, 0x2a, 0x44, 0x6f };
    uint8_t out[5] = { 0 };
    unsigned prev = 0;
    for (int p = 0; p < 40; p++) {
        unsigned bit = (sync[p >> 3] >> (7 - (p & 7))) & 1u;
        if (bit == prev) out[p >> 3] |= (uint8_t)(0x80u >> (p & 7));
        prev = bit;
    }
    static const uint8_t want[5] = { 0xfb, 0x72, 0x40, 0x99, 0xa7 };
    CHECK(!memcmp(out, want, 5));
    CHECK(prev == 1);                               /* the decoder starts from this bit */
}

static void test_mdc_round_trip(void)
{
    int n = 0;
    for (unsigned op = 0; op < 256; op += 5)
        for (unsigned arg = 0; arg < 256; arg += 17)
            for (unsigned id = 0; id < 65536; id += 257) {
                uint8_t air[BKF_MDC_BYTES], o = 0, a = 0;
                uint16_t u = 0;
                bkf_mdc_encode((uint8_t)op, (uint8_t)arg, (uint16_t)id, air);
                int r = bkf_mdc_decode(air, false, &o, &a, &u);
                if (r != 0 || o != op || a != arg || u != id) { failures++; printf("FAIL round trip %02x %02x %04x\n", op, arg, id); return; }
                n++;
            }
    printf("  mdc round trip: %d packets\n", n);
}

/* Damage. One wrong air bit is two wrong data bits (the coding is differential). Whatever the
 * decoder does with a damaged block, it must never hand back a different packet. */
static void test_mdc_corruption(void)
{
    uint8_t op, arg;
    uint16_t id;
    int repaired = 0, rejected = 0, wrong = 0;
    for (int bit = 0; bit < BKF_MDC_BYTES * 8; bit++) {
        uint8_t air[BKF_MDC_BYTES];
        memcpy(air, air_begin, sizeof air);
        air[bit >> 3] ^= (uint8_t)(0x80u >> (bit & 7));
        int r = bkf_mdc_decode(air, false, &op, &arg, &id);
        if (r < 0) rejected++;
        else if (op == 0x01 && arg == 0x80 && id == 0x1234) repaired++;
        else wrong++;
    }
    printf("  mdc one air bit wrong: %d repaired, %d rejected, %d wrong\n", repaired, rejected, wrong);
    CHECK(wrong == 0 && repaired == 112);           /* every single misjudged tone is repaired */

    /* two misjudged tones anywhere in the block */
    repaired = rejected = wrong = 0;
    for (int b1 = 0; b1 < BKF_MDC_BYTES * 8; b1++)
        for (int b2 = b1 + 1; b2 < BKF_MDC_BYTES * 8; b2++) {
            uint8_t air[BKF_MDC_BYTES];
            memcpy(air, air_begin, sizeof air);
            air[b1 >> 3] ^= (uint8_t)(0x80u >> (b1 & 7));
            air[b2 >> 3] ^= (uint8_t)(0x80u >> (b2 & 7));
            int r = bkf_mdc_decode(air, false, &op, &arg, &id);
            if (r < 0) rejected++;
            else if (op == 0x01 && arg == 0x80 && id == 0x1234) repaired++;
            else wrong++;
        }
    printf("  mdc two air bits wrong: %d repaired, %d rejected, %d wrong\n", repaired, rejected, wrong);
    CHECK(wrong == 0);

    /* one wrong data bit in each position of the block before differential coding: all 56
     * information-bit errors short of the last seven are within the code's reach */
    repaired = rejected = wrong = 0;
    for (int bit = 0; bit < 112; bit++) {
        uint8_t b[BKF_MDC_BYTES] = { 0x01, 0x80, 0x12, 0x34, 0x2E, 0x3E, 0x00 };
        bkf_mdc_parity(b);
        b[bit >> 3] ^= (uint8_t)(1u << (bit & 7));
        bkf_mdc_correct(b);
        if (bkf_mdc_crc(b, 4) != (uint16_t)(b[4] | b[5] << 8)) rejected++;
        else if (b[0] == 0x01 && b[1] == 0x80 && b[2] == 0x12 && b[3] == 0x34) repaired++;
        else wrong++;
    }
    printf("  mdc one block bit wrong: %d repaired, %d rejected, %d wrong\n", repaired, rejected, wrong);
    CHECK(wrong == 0 && rejected == 0);

    /* a burst of up to 8 air bits in a row, which the interleaver spreads across the block */
    repaired = rejected = wrong = 0;
    for (int len = 2; len <= 8; len++)
        for (int start = 0; start + len <= BKF_MDC_BYTES * 8; start++) {
            uint8_t air[BKF_MDC_BYTES];
            memcpy(air, air_begin, sizeof air);
            for (int k = 0; k < len; k++) air[(start + k) >> 3] ^= (uint8_t)(0x80u >> ((start + k) & 7));
            int r = bkf_mdc_decode(air, false, &op, &arg, &id);
            if (r < 0) rejected++;
            else if (op == 0x01 && arg == 0x80 && id == 0x1234) repaired++;
            else wrong++;
        }
    printf("  mdc bursts of 2-8 air bits: %d repaired, %d rejected, %d wrong\n", repaired, rejected, wrong);
    CHECK(wrong == 0);

    /* noise: random blocks pass a 16-bit CRC about once in 65536 */
    int accepted = 0;
    const int trials = 200000;
    for (int t = 0; t < trials; t++) {
        uint8_t air[BKF_MDC_BYTES];
        for (int i = 0; i < BKF_MDC_BYTES; i++) air[i] = (uint8_t)rng();
        if (bkf_mdc_decode(air, false, &op, &arg, &id) >= 0) accepted++;
    }
    printf("  mdc random blocks: %d of %d accepted (CRC alone would pass about %d)\n", accepted, trials, trials / 65536);
    CHECK(accepted < 40);

    /* a corrupted CRC field is rejected */
    uint8_t air[BKF_MDC_BYTES];
    uint8_t b[BKF_MDC_BYTES] = { 0x01, 0x80, 0x12, 0x35, 0x2E, 0x3E, 0x00 };    /* ID changed, CRC not */
    bkf_mdc_parity(b);
    unsigned prev = 1;
    memset(air, 0, sizeof air);
    for (unsigned p = 0; p < 112; p++) {
        unsigned j = (p % 16) * 7 + p / 16, bit = (b[j >> 3] >> (j & 7)) & 1u;
        if (bit == prev) air[p >> 3] |= (uint8_t)(0x80u >> (p & 7));
        prev = bit;
    }
    CHECK(bkf_mdc_decode(air, false, &op, &arg, &id) < 0);
}

/* ---------------- DCS ---------------- */
static void test_dcs(void)
{
    CHECK(BKF_NDCS == 105);
    CHECK(bkf_dcs_word(0023) == 0x763813);          /* the usual published word for D023N */
    CHECK((bkf_dcs_word(0754) & 0xFFF) == (0x800 | 0754));

    int inverted_alias = 0, inverted_own = 0;
    for (int i = 0; i < BKF_NDCS; i++) {
        unsigned code = bkf_dcs_codes[i];
        uint32_t w = bkf_dcs_word(code);
        for (int rot = 0; rot < 23; rot++) {
            uint16_t t = bkf_dcs_from_word(w);
            unsigned want = code;                   /* 526 and 645 are one sequence: as reported, else 526 */
            if (code == 0526 || code == 0645) want = w == bkf_dcs_word(0645) ? 0645 : 0526;
            if (t != (0x2000 | want)) { failures++; printf("FAIL dcs %03o rot %d -> %04x\n", code, rot, t); break; }
            w = ((w << 1) | (w >> 22)) & 0x7FFFFF;
        }
        uint16_t t = bkf_dcs_from_word(~bkf_dcs_word(code) & 0x7FFFFF);
        if ((t & 0x3000) == 0x2000) inverted_alias++;
        else if (t == (0x3000 | code)) inverted_own++;
        else { failures++; printf("FAIL dcs %03o inverted -> %04x\n", code, t); }
    }
    printf("  dcs: %d codes, all 23 rotations each; inverted: %d read as another listed code, %d as themselves inverted\n",
           BKF_NDCS, inverted_alias, inverted_own);
    CHECK(bkf_dcs_from_word(~bkf_dcs_word(0023) & 0x7FFFFF) == (0x2000 | 0047));   /* well-known pair */

    /* what the chip shows without a DCS signal, and plain damage */
    CHECK(bkf_dcs_from_word(0x000000) == 0);
    CHECK(bkf_dcs_from_word(0x7FFFFF) == 0);
    CHECK(bkf_dcs_from_word(0x555555) == 0);
    CHECK(bkf_dcs_from_word(0x2AAAAA) == 0);
    int accepted = 0;
    for (int i = 0; i < BKF_NDCS; i++)
        for (int bit = 0; bit < 23; bit++)
            if (bkf_dcs_from_word(bkf_dcs_word(bkf_dcs_codes[i]) ^ (1u << bit))) accepted++;
    CHECK(accepted == 0);                           /* one wrong bit never decodes: Golay distance is 7 */
    accepted = 0;
    for (int t = 0; t < 200000; t++) if (bkf_dcs_from_word(rng() & 0x7FFFFF)) accepted++;
    printf("  dcs random words: %d of 200000 accepted\n", accepted);
}

/* ---------------- CTCSS ---------------- */
static void test_ctcss(void)
{
    CHECK(BKF_NCTCSS == 50);
    for (int i = 0; i < BKF_NCTCSS; i++) {
        unsigned tone = bkf_ctcss_tones[i];
        unsigned word = tone * 413u / 200u;         /* how bk4819.c programs it */
        CHECK(bkf_ctcss_tone(bkf_ctcss_tenths(word)) == (0x1000 | tone));
        /* the chip measuring 0.8 Hz either side still lands on the tone */
        CHECK(bkf_ctcss_tone(tone + 8) == (0x1000 | tone));
        CHECK(bkf_ctcss_tone(tone - 8) == (0x1000 | tone));
    }
    CHECK(bkf_ctcss_tenths(2065) == 1000);
    CHECK(bkf_ctcss_tone(500) == 0);
    CHECK(bkf_ctcss_tone(0) == 0);
    CHECK(bkf_ctcss_tone(1300) == (0x1000 | 1300)); /* a non-standard tone is reported as measured */
}

int main(void)
{
    test_mdc_reference_block();
    test_mdc_known_air_bytes();
    test_mdc_sync_words();
    test_mdc_fifo_words();
    test_mdc_round_trip();
    test_mdc_corruption();
    test_dcs();
    test_ctcss();
    if (failures) { printf("FAILED: %d checks\n", failures); return 1; }
    printf("ok all bk_features checks passed\n");
    return 0;
}
