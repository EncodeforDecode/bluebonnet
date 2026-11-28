# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""P25 Phase 1 IMBE voice frames: where they sit in an LDU, their interleaving, scrambling and error correction.

Nothing here makes sound: this turns the 144 bits a voice frame occupies on the air into the 88 information
bits of the IMBE vocoder (and back, for the tests). tools/p25voice.py hands those to mbelib (tools/imbe/).

Every table and constant is taken from an open-source implementation, named where it is defined:

  DSD      https://github.com/szechyjs/dsd      include/p25p1_const.h (iW, iX, iY, iZ), src/p25p1_ldu.c
           (process_IMBE), src/p25p1_ldu1.c / p25p1_ldu2.c (the order of the LDU's parts)   [ISC]
  mbelib   https://github.com/szechyjs/mbelib   imbe7200x4400.c (mbe_demodulateImbe7200x4400Data,
           mbe_eccImbe7200x4400Data), ecc_const.h (hammingGenerator)                        [ISC]
  OP25     https://github.com/boatbod/op25      op25/gr-op25_repeater/lib/op25_imbe_frame.h
           (voice_codeword_bits, pngen15/pngen23, imbe_header_decode), op25_hamming.h,
           software_imbe_decoder.cc (frame repeat / muting thresholds)                      [GPL: read, not copied]

DSD's and OP25's descriptions of the interleaving are independent of each other (DSD: a schedule per
dibit; OP25: a list of frame bit numbers per code-word bit). verify() derives OP25's list from DSD's
schedule and compares a digest of all 1296 numbers, and the tests decode real off-air frames.

A voice frame (TIA-102.BABA) is 8 bit vectors:
    c0..c3  Golay(23,12)    carrying u0..u3, 12 bits each
    c4..c6  Hamming(15,11)  carrying u4..u6, 11 bits each
    c7      7 bits, unprotected (u7)
c1..c6 are XORed with a pseudo-random sequence seeded by u0, so that a wrongly decoded u0 turns the rest
into noise that the other code words then reject (the frame is repeated instead of played).
"""
import hashlib

import p25_tables as T

# ------------------------------------------------------------------ where the voice frames are in an LDU

# Bit numbers count the frame WITHOUT status symbols (as tools/p25_tables.py does), the sync at 0.
# DSD src/p25p1_ldu1.c processLDU1(): after sync and NID come IMBE 1, IMBE 2, four link control words (40
# bits), IMBE 3, four words, ... IMBE 8, the low speed data (32 bits), IMBE 9. With p25_tables.LDU_LC_STARTS
# (OP25's imbe_ldu_ls_data_bits) that puts the nine 144-bit frames here:
VOICE_FRAME_BITS = 144
VOICE_STARTS = [112, 256] + [s + 40 for s in T.LDU_LC_STARTS] + [T.LDU_LSD_START + 32]
VOICE_FRAMES = len(VOICE_STARTS)            # 9 per LDU, 20 ms each
VECTOR_BITS = [23, 23, 23, 23, 15, 15, 15, 7]
VECTOR_DATA = [12, 12, 12, 12, 11, 11, 11, 7]
INFO_BITS = 88

# DSD include/p25p1_const.h "P25 Phase1 IMBE interleave schedule". For the j-th dibit of a voice frame,
# DSD src/p25p1_ldu.c process_IMBE() does
#     imbe_fr[iW[j]][iX[j]] = first bit of the dibit;   imbe_fr[iY[j]][iZ[j]] = second bit
# where imbe_fr[v][b] is bit b of vector c_v and the highest bit number is the vector's first (most
# significant) bit: mbelib reads the 12 data bits of a Golay word from bits 22..11.
DSD_IW = [
    0, 2, 4, 1, 3, 5, 0, 2, 4, 1, 3, 6, 0, 2, 4, 1, 3, 6, 0, 2, 4, 1, 3, 6,
    0, 2, 4, 1, 3, 6, 0, 2, 4, 1, 3, 6, 0, 2, 5, 1, 3, 6, 0, 2, 5, 1, 3, 6,
    0, 2, 5, 1, 3, 7, 0, 2, 5, 1, 3, 7, 0, 2, 5, 1, 4, 7, 0, 3, 5, 2, 4, 7,
]
DSD_IX = [
    22, 20, 10, 20, 18, 0, 20, 18, 8, 18, 16, 13, 18, 16, 6, 16, 14, 11, 16, 14, 4, 14, 12, 9,
    14, 12, 2, 12, 10, 7, 12, 10, 0, 10, 8, 5, 10, 8, 13, 8, 6, 3, 8, 6, 11, 6, 4, 1,
    6, 4, 9, 4, 2, 6, 4, 2, 7, 2, 0, 4, 2, 0, 5, 0, 13, 2, 0, 21, 3, 21, 11, 0,
]
DSD_IY = [
    1, 3, 5, 0, 2, 4, 1, 3, 6, 0, 2, 4, 1, 3, 6, 0, 2, 4, 1, 3, 6, 0, 2, 4,
    1, 3, 6, 0, 2, 4, 1, 3, 6, 0, 2, 5, 1, 3, 6, 0, 2, 5, 1, 3, 6, 0, 2, 5,
    1, 3, 6, 0, 2, 5, 1, 3, 7, 0, 2, 5, 1, 4, 7, 0, 3, 5, 2, 4, 7, 1, 3, 5,
]
DSD_IZ = [
    21, 19, 1, 21, 19, 9, 19, 17, 14, 19, 17, 7, 17, 15, 12, 17, 15, 5, 15, 13, 10, 15, 13, 3,
    13, 11, 8, 13, 11, 1, 11, 9, 6, 11, 9, 14, 9, 7, 4, 9, 7, 12, 7, 5, 2, 7, 5, 10,
    5, 3, 0, 5, 3, 8, 3, 1, 5, 3, 1, 6, 1, 14, 3, 1, 22, 4, 22, 12, 1, 22, 20, 2,
]

# position in the frame as sent (0..143) -> (vector, bit number within the vector)
AIR_TO_VECTOR = []
for _j in range(72):
    AIR_TO_VECTOR += [(DSD_IW[_j], DSD_IX[_j]), (DSD_IY[_j], DSD_IZ[_j])]
_VECTOR_OFFSET = [sum(VECTOR_BITS[:v]) for v in range(8)]
# the same as OP25 holds it: code word bit (c0 first, each vector most significant bit first) -> position
# in the frame as sent. CODEWORD_FROM_AIR[i] is where bit i of the code word is found.
CODEWORD_FROM_AIR = [0] * VOICE_FRAME_BITS
for _p, (_v, _b) in enumerate(AIR_TO_VECTOR):
    CODEWORD_FROM_AIR[_VECTOR_OFFSET[_v] + VECTOR_BITS[_v] - 1 - _b] = _p

# sha256 of OP25's voice_codeword_bits[9][144] written as decimal numbers joined by commas (computed from
# OP25's op25_imbe_frame.h; see op25_voice_codeword_bits() for the same numbers derived from the above)
OP25_VOICE_BITS_SHA256 = "3e93fcdbb8dd9d61cc66ef052bc81464098a6d44704169984d91d6cbf7d4a654"
OP25_VOICE_BITS_FIRST = [114, 121, 126, 133, 138, 147, 152, 159, 164, 171, 176, 183]      # frame 1, first 12


def op25_voice_codeword_bits():
    """OP25's table, derived from DSD's schedule and VOICE_STARTS: for each of the 9 frames, the frame bit
    number (status symbols counted, as OP25 counts) of each of the 144 code word bits."""
    out = []
    for start in VOICE_STARTS:
        row = []
        for p in CODEWORD_FROM_AIR:
            s = start + p                                     # without status symbols
            row.append(s + 2 * (s // 70))                     # a status dibit follows every 35 dibits
        out.append(row)
    return out


# ------------------------------------------------------------------ Hamming(15,11)

# mbelib ecc_const.h hammingGenerator[4]: the four parity checks as masks over the 15-bit word (bit 14 is
# sent first; data = bits 14..4, parity = bits 3..0). The syndrome's top bit is the first mask's parity.
HAMMING_CHECKS = [0x7F08, 0x78E4, 0x66D2, 0x55B1]
# OP25 op25_hamming.h hamming_15_decode() encoding[]: parity of the data words 0..15 (the table's first
# row), which the masks above must reproduce
OP25_HAMMING_FIRST = [0, 3, 5, 6, 6, 5, 3, 0, 7, 4, 2, 1, 1, 2, 4, 7]


def _parity(v):
    return bin(v).count("1") & 1


def hamming15_syndrome(word15):
    s = 0
    for mask in HAMMING_CHECKS:
        s = s << 1 | _parity(word15 & mask)
    return s


# syndrome -> the single bit that causes it. (mbelib's hammingMatrix gets six of these wrong; see
# tools/imbe/README.md. This table is derived from the checks themselves.)
HAMMING_FIX = {hamming15_syndrome(1 << b): 1 << b for b in range(15)}
HAMMING_FIX[0] = 0


def hamming15_encode(data11):
    return data11 << 4 | hamming15_syndrome(data11 << 4)


def hamming15_decode(word15):
    """-> (11 data bits, bits corrected (0 or 1))"""
    e = HAMMING_FIX[hamming15_syndrome(word15)]
    return (word15 ^ e) >> 4, 1 if e else 0


# ------------------------------------------------------------------ the scrambling sequence

def pn_masks(u0):
    """The masks XORed onto c1..c6. mbelib mbe_demodulateImbe7200x4400Data(): pr[0] = 16 * u0,
    pr[n] = (173 * pr[n-1] + 13849) mod 65536, and the n-th scrambled bit (c1's bit 22 first, c6's bit 0
    last, 114 in all) is XORed with the top bit of pr[n], n = 1..114. (OP25 pngen23 / pngen15: the same.)"""
    pr = (16 * u0) & 0xFFFF
    masks = []
    for n in VECTOR_BITS[1:7]:
        m = 0
        for _ in range(n):
            pr = (173 * pr + 13849) & 0xFFFF
            m = m << 1 | pr >> 15
        masks.append(m)
    return masks


# ------------------------------------------------------------------ one voice frame

def vectors_from_air(bits144, order=None):
    """The 144 bits as sent -> [c0..c7] as integers (first bit sent of each vector = its top bit).
    `order` replaces CODEWORD_FROM_AIR (only for showing what a wrong interleave gives)."""
    order = order or CODEWORD_FROM_AIR
    out, i = [], 0
    for n in VECTOR_BITS:
        v = 0
        for k in range(n):
            v = v << 1 | bits144[order[i + k]]
        out.append(v)
        i += n
    return out


def decode_vectors(c, descramble=True):
    """[c0..c7] -> (u = [u0..u7], errors per vector [e0..e6], data-bit errors).
    errors = bits the Golay / Hamming decoders changed (Golay corrects up to 3, Hamming 1; more than that
    is silently mis-corrected, which is what the thresholds in p25voice are for).
    data-bit errors = how many of those were information bits: the figure mbelib calls errs2."""
    u, errs, data_errs = [], [], 0
    u0, e = T.golay23_decode(c[0])
    u.append(u0)
    errs.append(e)
    data_errs += bin(u0 ^ c[0] >> 11).count("1")
    masks = pn_masks(u0) if descramble else [0] * 6
    for i in (1, 2, 3):
        w = c[i] ^ masks[i - 1]
        d, e = T.golay23_decode(w)
        u.append(d)
        errs.append(e)
        data_errs += bin(d ^ w >> 11).count("1")
    for i in (4, 5, 6):
        w = c[i] ^ masks[i - 1]
        d, e = hamming15_decode(w)
        u.append(d)
        errs.append(e)
        data_errs += bin(d ^ w >> 4).count("1")
    u.append(c[7])
    return u, errs, data_errs


def info_bits(u):
    """[u0..u7] -> the 88 bits in mbelib's order (u0 first, each most significant bit first)."""
    out = []
    for v, n in zip(u, VECTOR_DATA):
        out += [v >> (n - 1 - i) & 1 for i in range(n)]
    return out


def info_from_bits(bits88):
    u, i = [], 0
    for n in VECTOR_DATA:
        v = 0
        for b in bits88[i:i + n]:
            v = v << 1 | b
        u.append(v)
        i += n
    return u


class VoiceFrame:
    """One decoded 20 ms frame. bits = 88 information bits (None for a frame that was never received);
    e0 = bits corrected in c0, errors = bits corrected in all seven code words (of 144 sent),
    data_errors = corrected information bits (mbelib's errs2)."""
    __slots__ = ("bits", "u", "e0", "errors", "data_errors", "per_vector")

    def __init__(self, bits=None, u=None, per_vector=None, data_errors=0):
        self.bits, self.u, self.per_vector = bits, u, per_vector or []
        self.e0 = self.per_vector[0] if self.per_vector else 0
        self.errors = sum(self.per_vector)
        self.data_errors = data_errors

    @property
    def lost(self):
        return self.bits is None


def decode_frame(bits144, descramble=True, order=None):
    """144 bits as sent -> VoiceFrame."""
    u, errs, data_errs = decode_vectors(vectors_from_air(bits144, order), descramble)
    return VoiceFrame(info_bits(u), u, errs, data_errs)


def encode_frame(bits88):
    """88 information bits -> the 144 bits as sent (Golay, Hamming, scrambling, interleaving)."""
    u = info_from_bits(bits88)
    masks = pn_masks(u[0])
    c = [T.golay23_encode(u[0])]
    c += [T.golay23_encode(u[i]) ^ masks[i - 1] for i in (1, 2, 3)]
    c += [hamming15_encode(u[i]) ^ masks[i - 1] for i in (4, 5, 6)]
    c.append(u[7])
    cw = []
    for v, n in zip(c, VECTOR_BITS):
        cw += [v >> (n - 1 - i) & 1 for i in range(n)]
    air = [0] * VOICE_FRAME_BITS
    for i, p in enumerate(CODEWORD_FROM_AIR):
        air[p] = cw[i]
    return air


def ldu_voice_bits(ldu_bits, k):
    """The 144 bits of voice frame k (0..8) out of an LDU's bits (status symbols removed, sync at bit 0)."""
    s = VOICE_STARTS[k]
    return ldu_bits[s:s + VOICE_FRAME_BITS]


def pitch_b0(bits88):
    """The frame's 8-bit pitch parameter b0. mbelib mbe_decodeImbe4400Parms(): bits 0..5 and 85, 86 of
    the 88; 0..207 is a pitch (fundamental = 16000 / (b0 + 39.5) Hz at 8 kHz sampling: w0 = 4 pi /
    (b0 + 39.5)), 216..219 is the silence frame, anything else is invalid and the frame is repeated."""
    v = 0
    for i in (0, 1, 2, 3, 4, 5, 85, 86):
        v = v << 1 | bits88[i]
    return v


def pitch_hz(b0):
    return 16000.0 / (b0 + 39.5)


def bits_from_hex(text):
    """'04 0C FD ...' (11 octets) -> 88 bits."""
    v = int(text.replace(" ", ""), 16)
    return [v >> (87 - i) & 1 for i in range(88)]


def bits_to_hex(bits88):
    v = 0
    for b in bits88:
        v = v << 1 | b
    return "%022X" % v


# ------------------------------------------------------------------ self-checks (used by the unit tests)

def verify():
    """Cross-checks of the tables against each other and against OP25's. Returns [(name, ok, detail)]."""
    out = []
    pairs = sorted(AIR_TO_VECTOR)
    want = sorted((v, b) for v in range(8) for b in range(VECTOR_BITS[v]))
    out.append(("DSD interleave schedule uses each of the 144 vector bits exactly once", pairs == want, ""))
    out.append(("nine voice frames, none overlapping the link control or low speed data words",
                VOICE_STARTS == [112, 256, 440, 624, 808, 992, 1176, 1360, 1536]
                and VOICE_STARTS[-1] + VOICE_FRAME_BITS == T.LDU_BITS, str(VOICE_STARTS)))
    table = op25_voice_codeword_bits()
    digest = hashlib.sha256(",".join(str(v) for row in table for v in row).encode()).hexdigest()
    out.append(("OP25 voice_codeword_bits[9][144] follows from DSD's schedule (digest of all 1296 numbers)",
                digest == OP25_VOICE_BITS_SHA256 and table[0][:12] == OP25_VOICE_BITS_FIRST, digest))
    out.append(("Hamming(15,11): mbelib's check masks give OP25's parity table",
                [hamming15_encode(d) & 15 for d in range(16)] == OP25_HAMMING_FIRST, ""))
    out.append(("Hamming(15,11): the 15 single-bit errors have 15 different syndromes", len(HAMMING_FIX) == 16, ""))
    ok = all(hamming15_decode(hamming15_encode(d) ^ 1 << b) == (d, 1) for d in (0, 1, 0x555, 0x7FF, 0x2A3) for b in range(15))
    out.append(("Hamming(15,11) corrects every single-bit error", ok, ""))
    # mbelib ecc_const.h golayGenerator[12]: parity of each data bit, first data bit first
    mbelib_golay = [0x63A, 0x31D, 0x7B4, 0x3DA, 0x1ED, 0x6CC, 0x366, 0x1B3, 0x6E3, 0x54B, 0x49F, 0x475]
    out.append(("Golay(23,12): p25_tables' generator 0xC75 gives mbelib's golayGenerator",
                [T.golay23_encode(1 << (11 - i)) & 0x7FF for i in range(12)] == mbelib_golay, ""))
    return out
