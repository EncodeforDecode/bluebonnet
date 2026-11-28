/* SPDX-License-Identifier: GPL-3.0-only */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* SPDX-FileCopyrightText: iradio_uv98_open_firmware contributors (github.com/macguyversmusic/iradio_uv98_open_firmware) */
/* The arithmetic behind the receiver extras in bk_features.c, kept free of hardware access so the
 * same code runs in a unit test on the Mac (port/rt880/tests/test_bk_features.c):
 *
 *   - DCS: the 23-bit Golay word the BK4819 reports -> the three-digit octal code
 *   - CTCSS: the chip's frequency word -> 0.1 Hz, snapped to the standard tone list
 *   - MDC1200: one 112-bit block as it comes off the air -> op, argument, unit ID
 *
 * Everything is static inline: only bk_features.c and the test include this file.
 */
#ifndef BK_FEATURES_H
#define BK_FEATURES_H
#include <stdbool.h>
#include <stdint.h>

/* ---------------- DCS ----------------
 * A DCS word is a (23,12) Golay codeword: bits 8-0 the code, bits 11-9 fixed 100, bits 22-12 parity
 * (generator 0xAE3). bkf_dcs_word() is the same mapping as dcs_codeword() in bk4819.c, which is the
 * stock routine at 0x800985C. The line repeats the word endlessly, so the chip may hand it over
 * starting at any bit: the stock firmware (0x80071C8) rotates it through all 23 positions and
 * compares against its code table. The code is cyclic, so a rotation of one codeword can be another
 * codeword; only table codes are accepted, which is what makes the answer unique. */
static inline uint32_t bkf_dcs_word(uint32_t code)
{
    uint32_t x = (code & 0x1FFu) + 0x800u, g = 0, r, c = 0;
    for (int i = 0; i < 12; i++) { g = (g << 1) | (x & 1u); x >>= 1; }
    g <<= 11;
    r = g;
    for (int i = 0; i < 12; i++)
        if (r >> (22 - i)) r ^= 0xAE3u << (11 - i);
    r += g;
    for (int i = 0; i < 23; i++) { c = (c << 1) | (r & 1u); r >>= 1; }
    return c & 0x7FFFFFu;
}

/* The stock table at 0x8026004 (105 codes: the usual 104 and 645), written in octal as on the dial. */
static const uint16_t bkf_dcs_codes[] = {
    0023, 0025, 0026, 0031, 0032, 0036, 0043, 0047, 0051, 0053, 0054, 0065, 0071, 0072, 0073, 0074,
    0114, 0115, 0116, 0122, 0125, 0131, 0132, 0134, 0143, 0145, 0152, 0155, 0156, 0162, 0165, 0172,
    0174, 0205, 0212, 0223, 0225, 0226, 0243, 0244, 0245, 0246, 0251, 0252, 0255, 0261, 0263, 0265,
    0266, 0271, 0274, 0306, 0311, 0315, 0325, 0331, 0332, 0343, 0346, 0351, 0356, 0364, 0365, 0371,
    0411, 0412, 0413, 0423, 0431, 0432, 0445, 0446, 0452, 0454, 0455, 0462, 0464, 0465, 0466, 0503,
    0506, 0516, 0523, 0526, 0532, 0546, 0565, 0606, 0612, 0624, 0627, 0631, 0632, 0645, 0654, 0662,
    0664, 0703, 0712, 0723, 0731, 0732, 0734, 0743, 0754,
};
#define BKF_NDCS ((int)(sizeof bkf_dcs_codes / sizeof bkf_dcs_codes[0]))

static inline bool bkf_dcs_listed(unsigned code)
{
    for (int i = 0; i < BKF_NDCS; i++) if (bkf_dcs_codes[i] == code) return true;
    return false;
}

/* 23-bit word from the chip -> tone word (0x2000 | code, or 0x3000 | code when only the inverted
 * word decodes), 0 if it is not a listed code in either polarity. Normal polarity is tried first:
 * every listed code inverted is another listed code (023 inverted is 047), and "normal as this
 * receiver sees it" is what the tone squelch in bk4819.c will then be programmed with.
 * 526 and 645 are the same bit sequence one place apart, so no receiver can tell them apart; the
 * word exactly as reported wins, otherwise the answer is 526, the one on the usual 104-code list. */
static inline uint16_t bkf_dcs_from_word(uint32_t word)
{
    for (int pol = 0; pol < 2; pol++) {
        uint32_t w = (pol ? ~word : word) & 0x7FFFFFu;
        uint16_t type = pol ? 0x3000u : 0x2000u, spare = 0;
        for (int rot = 0; rot < 23; rot++) {
            if ((w & 0xE00u) == 0x800u && bkf_dcs_word(w & 0x1FFu) == w && bkf_dcs_listed(w & 0x1FFu)) {
                if (rot == 0 || (w & 0x1FFu) != 0645) return (uint16_t)(type | (w & 0x1FFu));
                spare = (uint16_t)(type | 0645);
            }
            w = ((w << 1) | (w >> 22)) & 0x7FFFFFu;
        }
        if (spare) return spare;
    }
    return 0;
}

/* ---------------- CTCSS ----------------
 * The chip counts tone frequency in units of 1/20.64888 Hz (26 MHz crystal). The stock firmware
 * uses 413/200 per 0.1 Hz both ways (0x80043CA to program a tone, 0x8004338 to read the scan). */
static const uint16_t bkf_ctcss_tones[] = {
    670, 693, 719, 744, 770, 797, 825, 854, 885, 915, 948, 974, 1000, 1035, 1072, 1109, 1148, 1188,
    1230, 1273, 1318, 1365, 1413, 1462, 1514, 1567, 1598, 1622, 1655, 1679, 1713, 1738, 1773, 1799,
    1835, 1862, 1899, 1928, 1966, 1995, 2035, 2065, 2107, 2181, 2257, 2291, 2336, 2418, 2503, 2541,
};
#define BKF_NCTCSS ((int)(sizeof bkf_ctcss_tones / sizeof bkf_ctcss_tones[0]))

static inline unsigned bkf_ctcss_tenths(unsigned word13)
{
    return ((word13 & 0x1FFFu) * 2000u / 413u + 5u) / 10u;
}

/* Measured tenths of a hertz -> tone word 0x1000 | tenths, 0 if out of range (the stock firmware
 * ignores anything at or below 50.0 Hz). A reading within 1.2 Hz of a standard tone becomes that
 * tone (neighbours are at least 2.3 Hz apart); anything else is reported as measured. */
static inline uint16_t bkf_ctcss_tone(unsigned tenths)
{
    if (tenths <= 500 || tenths > 3000) return 0;
    for (int i = 0; i < BKF_NCTCSS; i++) {
        int d = (int)tenths - (int)bkf_ctcss_tones[i];
        if (d >= -12 && d <= 12) return (uint16_t)(0x1000u | bkf_ctcss_tones[i]);
    }
    return (uint16_t)(0x1000u | tenths);
}

/* ---------------- MDC1200 ----------------
 * Format as documented by Matthew Kaufman's mdc-encode-decode and by OneOfEleven's
 * uv-k5-firmware-custom (mdc1200.c, Apache-2.0), whose bit conventions and majority-logic decoder
 * this follows; the code here is rewritten, not copied.
 *
 *   information, 7 bytes:  op, argument, ID high, ID low, CRC low, CRC high, 0
 *     CRC: reflected CCITT (0x8408), start 0, inverted, over the first four bytes
 *   parity, 7 bytes: rate 1/2 systematic convolutional code, bits taken LSB first,
 *     p[n] = u[n] ^ u[n-2] ^ u[n-5] ^ u[n-6]
 *   interleave: bit j of those 112 goes out at position (j % 7) * 16 + j / 7
 *   on the air after the 40-bit sync 07 09 2A 44 6F, differentially: a data bit that differs from
 *     the one before is sent as 1800 Hz, one that repeats as 1200 Hz
 *
 * "Air bits" below are in the BK4819 modem's convention as OneOfEleven found it: MSB first, 1 for
 * 1200 Hz (no change), 0 for 1800 Hz (change). Whether a given chip really delivers that or its
 * complement is settled on the radio, so the decoder takes it as a parameter. */
#define BKF_MDC_BYTES 14

static inline uint16_t bkf_mdc_crc(const uint8_t *d, int n)
{
    uint16_t crc = 0;
    for (int i = 0; i < n; i++) {
        crc ^= d[i];
        for (int k = 0; k < 8; k++) crc = (crc & 1u) ? (uint16_t)((crc >> 1) ^ 0x8408u) : (uint16_t)(crc >> 1);
    }
    return (uint16_t)~crc;
}

static inline void bkf_mdc_parity(uint8_t b[BKF_MDC_BYTES])
{
    unsigned sr = 0;
    for (int n = 0; n < 56; n++) {
        sr = (sr << 1) | ((b[n >> 3] >> (n & 7)) & 1u);
        unsigned p = ((sr >> 6) ^ (sr >> 5) ^ (sr >> 2) ^ sr) & 1u;
        if (n % 8 == 0) b[7 + (n >> 3)] = 0;
        b[7 + (n >> 3)] |= (uint8_t)(p << (n & 7));
    }
}

/* Majority-logic correction of the information bits. An error in u[t] shows in the syndromes of
 * t, t+2, t+5 and t+6; when at least three of those four are set, u[t] is flipped and its
 * contribution taken back out. Returns the number of bits changed. */
static inline int bkf_mdc_correct(uint8_t b[BKF_MDC_BYTES])
{
    unsigned sr = 0, syn = 0;
    int fixed = 0;
    for (int n = 0; n < 56; n++) {
        sr = (sr << 1) | ((b[n >> 3] >> (n & 7)) & 1u);
        unsigned p = ((sr >> 6) ^ (sr >> 5) ^ (sr >> 2) ^ sr) & 1u;
        syn = ((syn << 1) | (p ^ ((b[7 + (n >> 3)] >> (n & 7)) & 1u))) & 0xFFu;
        unsigned votes = ((syn >> 7) & 1u) + ((syn >> 5) & 1u) + ((syn >> 2) & 1u) + ((syn >> 1) & 1u);
        if (votes >= 3) {
            int t = n - 7;
            if (t >= 0) { b[t >> 3] ^= (uint8_t)(1u << (t & 7)); fixed++; }
            syn ^= 0xA6u;
        }
    }
    return fixed;
}

static inline bool bkf_mdc_consistent(const uint8_t b[BKF_MDC_BYTES])
{
    unsigned sr = 0;
    for (int n = 0; n < 56; n++) {
        sr = (sr << 1) | ((b[n >> 3] >> (n & 7)) & 1u);
        if ((((sr >> 6) ^ (sr >> 5) ^ (sr >> 2) ^ sr) & 1u) != ((b[7 + (n >> 3)] >> (n & 7)) & 1u)) return false;
    }
    return bkf_mdc_crc(b, 4) == (uint16_t)(b[4] | b[5] << 8);
}

#define BKF_MDC_TONE_REPAIR 100

/* One block of air bits -> packet. complemented: the bits are the complement of the convention
 * above. The data bit before the block is the last sync bit, a one.
 *
 * The modem reports tones, and the data is their running sum, so one misjudged tone inverts every
 * data bit after it - damage the convolutional code cannot touch. When the ordinary decode fails
 * the CRC, each of the 112 places such an inversion could start is tried, and accepted only if
 * the block is then perfect (all 56 parity bits and the CRC).
 *
 * Returns -1 when nothing decodes, else how it was repaired: 0 untouched, 1..56 that many bits
 * by the code, BKF_MDC_TONE_REPAIR one misjudged tone. */
static inline int bkf_mdc_decode(const uint8_t air[BKF_MDC_BYTES], bool complemented,
                                 uint8_t *op, uint8_t *arg, uint16_t *unit_id)
{
    uint8_t b[BKF_MDC_BYTES] = { 0 }, t[BKF_MDC_BYTES];
    unsigned prev = 1;
    for (unsigned p = 0; p < BKF_MDC_BYTES * 8; p++) {
        unsigned same = (air[p >> 3] >> (7 - (p & 7))) & 1u;
        if (complemented) same ^= 1u;
        prev ^= same ^ 1u;
        unsigned j = (p % 16) * 7 + p / 16;
        if (prev) b[j >> 3] |= (uint8_t)(1u << (j & 7));
    }
    for (int i = 0; i < BKF_MDC_BYTES; i++) t[i] = b[i];
    int how = bkf_mdc_correct(t);
    if (bkf_mdc_crc(t, 4) != (uint16_t)(t[4] | t[5] << 8)) {
        how = -1;
        for (int p = BKF_MDC_BYTES * 8 - 1; p >= 0 && how < 0; p--) {
            unsigned j = ((unsigned)p % 16) * 7 + (unsigned)p / 16;
            b[j >> 3] ^= (uint8_t)(1u << (j & 7));             /* now everything from p on is inverted */
            if (bkf_mdc_consistent(b)) how = BKF_MDC_TONE_REPAIR;
        }
        if (how < 0) return -1;
        for (int i = 0; i < BKF_MDC_BYTES; i++) t[i] = b[i];
    }
    *op = t[0];
    *arg = t[1];
    *unit_id = (uint16_t)(t[2] << 8 | t[3]);
    return how;
}

/* Seven words from the BK4819 FIFO -> packet. Which half of a word came first and whether the
 * modem's ones are 1200 Hz or 1800 Hz are conventions taken from other people's firmware, so all
 * four combinations are tried and the CRC decides. hyp bit 0: bits complemented; bit 1: high byte
 * first. *hyp says where to start and returns what worked. Returns as bkf_mdc_decode(). */
#define BKF_MDC_WORDS (BKF_MDC_BYTES / 2)
static inline int bkf_mdc_decode_words(const uint16_t w[BKF_MDC_WORDS], uint8_t *hyp,
                                       uint8_t *op, uint8_t *arg, uint16_t *unit_id)
{
    for (unsigned k = 0; k < 4; k++) {
        unsigned h = (*hyp + k) & 3u;
        uint8_t air[BKF_MDC_BYTES];
        for (int i = 0; i < BKF_MDC_WORDS; i++) {
            air[2 * i]     = (uint8_t)((h & 2u) ? w[i] >> 8 : w[i]);
            air[2 * i + 1] = (uint8_t)((h & 2u) ? w[i] : w[i] >> 8);
        }
        int how = bkf_mdc_decode(air, h & 1u, op, arg, unit_id);
        if (how >= 0) { *hyp = (uint8_t)h; return how; }
    }
    return -1;
}

/* The reverse, for the tests: packet -> the 14 bytes of air bits that follow the sync. */
static inline void bkf_mdc_encode(uint8_t op, uint8_t arg, uint16_t unit_id, uint8_t air[BKF_MDC_BYTES])
{
    uint8_t b[BKF_MDC_BYTES] = { op, arg, (uint8_t)(unit_id >> 8), (uint8_t)unit_id };
    uint16_t crc = bkf_mdc_crc(b, 4);
    b[4] = (uint8_t)crc;
    b[5] = (uint8_t)(crc >> 8);
    bkf_mdc_parity(b);
    unsigned prev = 1;
    for (unsigned p = 0; p < BKF_MDC_BYTES * 8; p++) {
        unsigned j = (p % 16) * 7 + p / 16;
        unsigned bit = (b[j >> 3] >> (j & 7)) & 1u;
        if (p % 8 == 0) air[p >> 3] = 0;
        if (bit == prev) air[p >> 3] |= (uint8_t)(0x80u >> (p & 7));
        prev = bit;
    }
}

#endif
