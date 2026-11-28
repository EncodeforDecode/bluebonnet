# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""p25_tables: the constants and block codes of APCO P25 Phase 1 (FDMA, TIA-102.BAAA), for p25dec.py.

Nothing here comes from memory. Every table was read out of a public GPL implementation and is cited
where it stands; the references were cloned on 2026-11-24:

  OP25      github.com/boatbod/op25         (commit 38a37491), files under op25/gr-op25_repeater/
  DSD-FME   github.com/lwvmobile/dsd-fme    (commit d6b64f35), files under src/

Both are GPL (v3 / v2+), as is this project. The codes are small enough that the decoders below are
written from the tables rather than ported: `verify()` cross-checks them against each other (BCH
codewords against the field arithmetic, minimum distances, encode/decode round trips) and
p25dec.py --selftest runs it.
"""

# ------------------------------------------------------------------ frame sync, symbols, DUIDs

# OP25 lib/frame_sync_magics.h: P25_FRAME_SYNC_MAGIC = 0x5575F5FF77FF (48 bits = 24 dibits, first bit sent first)
FRAME_SYNC = 0x5575F5FF77FF
FRAME_SYNC_DIBITS = [(FRAME_SYNC >> (46 - 2 * i)) & 3 for i in range(24)]

# OP25 lib/fsk4_slicer_fb_impl.cc with OP25's default slice levels (-2, 0, 2): below -2 -> dibit 3,
# -2..0 -> dibit 2, 0..2 -> dibit 0, above 2 -> dibit 1. DSD-FME src/p25_12.c says the same in words:
# "0 = +1; 1 = +3; 2 = -1; 3 = -3". Levels in units of 600 Hz deviation (+3 = +1800 Hz).
DIBIT_LEVEL = {0: 1, 1: 3, 2: -1, 3: -3}
LEVEL_DIBIT = {v: k for k, v in DIBIT_LEVEL.items()}
FRAME_SYNC_LEVELS = [DIBIT_LEVEL[d] for d in FRAME_SYNC_DIBITS]

# OP25 lib/p25p1_fdma.cc process_blocks(): "if ((d+1) % 36 == 0) continue" with d counted in dibits from the
# first dibit of the frame sync: one status symbol after every 35 dibits (dibits 35, 71, 107, ...).
STATUS_PERIOD = 36

# OP25 lib/p25_framer.cc max_frame_lengths[] (bits, status symbols included) and the DUID comments there.
DUID_NAMES = {0x0: "HDU", 0x3: "TDU", 0x5: "LDU1", 0x7: "TSBK/TSDU", 0xA: "LDU2", 0xC: "PDU", 0xF: "TDULC"}
DUID_FRAME_BITS = {0x0: 792, 0x3: 144, 0x5: 1728, 0x7: 720, 0xA: 1728, 0xC: 962, 0xF: 432}
# OP25 lib/p25_framer.cc nid_codeword(): the 64th NID bit is 0 for DUID 0, 3, 7, 12, 15 and 1 for 5 and 10
# ("Validate duid and parity bit (TIA-102-BAAC)"). The other DUIDs are not defined; 0 is assumed for them.
DUID_PARITY = {0x0: 0, 0x3: 0, 0x7: 0, 0xC: 0, 0xF: 0, 0x5: 1, 0xA: 1}

# ------------------------------------------------------------------ NID: BCH(63,16,23) + 1 bit

# OP25 lib/bch.cc bchG[48]: the generator polynomial, coefficient of x^0 first
# (= octal 6331141367235453 read from x^47 down). The same file's bchGFexp[] is GF(64) with x^6 = x + 1.
BCH_G = [1, 1, 0, 1, 0, 1, 0, 0, 1, 1, 0, 1, 1, 1, 0, 0,
         1, 0, 1, 1, 1, 0, 1, 1, 1, 1, 0, 1, 0, 0, 0, 0,
         1, 1, 0, 0, 1, 0, 0, 1, 1, 0, 1, 1, 0, 0, 1, 1]
BCH_POLY = sum(b << i for i, b in enumerate(BCH_G))          # bit i = coefficient of x^i, degree 47

# GF(64), primitive polynomial x^6 + x + 1 (OP25 lib/bch.cc bchGFexp; ezpwd RS<63,k> uses 0x43 as well)
GF_EXP = [1] * 126
for _i in range(1, 126):
    _v = GF_EXP[_i - 1] << 1
    GF_EXP[_i] = _v ^ 0x43 if _v & 0x40 else _v
GF_LOG = [0] * 64
for _i in range(63):
    GF_LOG[GF_EXP[_i]] = _i


def bch_encode(data16):
    """63-bit codeword, the 16 data bits on top (x^62..x^47), as OP25's p25_framer::nid_codeword() lays
    it out: cw[i] is bit i+1 of the 64-bit NID, so the NAC's first bit is x^62."""
    rem = data16 << 47
    for bit in range(62, 46, -1):
        if rem >> bit & 1:
            rem ^= BCH_POLY << (bit - 47)
    return data16 << 47 | rem


def nid_encode(nac, duid):
    """The 64-bit NID as sent: NAC(12) DUID(4) BCH parity(47) and the last bit."""
    return bch_encode((nac & 0xFFF) << 4 | (duid & 0xF)) << 1 | DUID_PARITY.get(duid & 0xF, 0)


_nid_rows = None


def nid_codewords():
    """All 65536 64-bit NIDs, indexed by NAC << 4 | DUID (built once, about 0.1 s)."""
    global _nid_rows
    if _nid_rows is None:
        basis = [bch_encode(1 << i) << 1 for i in range(16)]
        cw = [0] * 65536
        for d in range(1, 65536):
            low = d & -d
            cw[d] = cw[d ^ low] ^ basis[low.bit_length() - 1]
        for d in range(65536):
            cw[d] |= DUID_PARITY.get(d & 0xF, 0)
        _nid_rows = cw
    return _nid_rows


# ------------------------------------------------------------------ trunking blocks: trellis, interleave, CRC

# OP25 lib/p25p1_fdma.cc block_deinterleave() deinterleave_tb[196] (after wireshark's packet-p25cai.c,
# Michael Ossmann): bit b of the trellis-coded block is bit INTERLEAVE_BITS[b] of the block as sent.
# DSD-FME src/p25_12.c p25_interleave[98] is the same permutation written per dibit (checked in verify()).
INTERLEAVE_BITS = [
    0, 1, 2, 3, 52, 53, 54, 55, 100, 101, 102, 103, 148, 149, 150, 151,
    4, 5, 6, 7, 56, 57, 58, 59, 104, 105, 106, 107, 152, 153, 154, 155,
    8, 9, 10, 11, 60, 61, 62, 63, 108, 109, 110, 111, 156, 157, 158, 159,
    12, 13, 14, 15, 64, 65, 66, 67, 112, 113, 114, 115, 160, 161, 162, 163,
    16, 17, 18, 19, 68, 69, 70, 71, 116, 117, 118, 119, 164, 165, 166, 167,
    20, 21, 22, 23, 72, 73, 74, 75, 120, 121, 122, 123, 168, 169, 170, 171,
    24, 25, 26, 27, 76, 77, 78, 79, 124, 125, 126, 127, 172, 173, 174, 175,
    28, 29, 30, 31, 80, 81, 82, 83, 128, 129, 130, 131, 176, 177, 178, 179,
    32, 33, 34, 35, 84, 85, 86, 87, 132, 133, 134, 135, 180, 181, 182, 183,
    36, 37, 38, 39, 88, 89, 90, 91, 136, 137, 138, 139, 184, 185, 186, 187,
    40, 41, 42, 43, 92, 93, 94, 95, 140, 141, 142, 143, 188, 189, 190, 191,
    44, 45, 46, 47, 96, 97, 98, 99, 144, 145, 146, 147, 192, 193, 194, 195,
    48, 49, 50, 51]
# the same per dibit: coded dibit j was sent as dibit DEINTERLEAVE_DIBIT[j] of the block
DEINTERLEAVE_DIBIT = [INTERLEAVE_BITS[2 * j] // 2 for j in range(98)]
# DSD-FME src/p25_12.c p25_interleave[98]: deinterleaved[p25_interleave[i]] = sent[i]
DSD_INTERLEAVE = [
    0, 1, 8, 9, 16, 17, 24, 25, 32, 33, 40, 41, 48, 49, 56, 57, 64, 65, 72, 73, 80, 81, 88, 89, 96, 97,
    2, 3, 10, 11, 18, 19, 26, 27, 34, 35, 42, 43, 50, 51, 58, 59, 66, 67, 74, 75, 82, 83, 90, 91,
    4, 5, 12, 13, 20, 21, 28, 29, 36, 37, 44, 45, 52, 53, 60, 61, 68, 69, 76, 77, 84, 85, 92, 93,
    6, 7, 14, 15, 22, 23, 30, 31, 38, 39, 46, 47, 54, 55, 62, 63, 70, 71, 78, 79, 86, 87, 94, 95]

# Rate 1/2 trellis. OP25 lib/p25p1_fdma.cc next_words[4][4] and DSD-FME src/p25_12.c p25_dtm[16]
# ("dibit-pair to trellis dibit transition matrix (SDRTrunk and Ossmann)") are the same table:
# TRELLIS_OUT[state][input dibit] = the four bits (two dibits) sent; the next state is the input dibit;
# the encoder starts in state 0 and a 49th dibit of 0 flushes it.
TRELLIS_OUT = [[0x2, 0xC, 0x1, 0xF],
               [0xE, 0x0, 0xD, 0x3],
               [0x9, 0x7, 0xA, 0x4],
               [0x5, 0xB, 0x6, 0x8]]


def crc16(data):
    """OP25 lib/p25p1_fdma.cc crc16(): CCITT polynomial x^16 + x^12 + x^5 + 1, bits MSB first, plain
    division of the whole 12-octet block, result inverted. A good block gives 0."""
    poly = (1 << 12) + (1 << 5) + 1
    crc = 0
    for byte in data:
        for j in range(8):
            crc = ((crc << 1) | (byte >> (7 - j) & 1)) & 0x1FFFF
            if crc & 0x10000:
                crc = (crc & 0xFFFF) ^ poly
    return (crc ^ 0xFFFF) & 0xFFFF


def crc16_append(body10):
    """The two CRC octets that make crc16(body + crc) == 0."""
    rem = crc16(bytes(body10) + b"\0\0") ^ 0xFFFF            # remainder of body * x^16
    field = rem ^ 0xFFFF
    return bytes(body10) + bytes([field >> 8, field & 0xFF])


def trellis_encode(block12):
    """12 octets -> 98 dibits as sent (trellis coded, then interleaved)."""
    dibits = [(block12[i // 4] >> (6 - 2 * (i % 4))) & 3 for i in range(48)] + [0]
    state, bits = 0, []
    for d in dibits:
        w = TRELLIS_OUT[state][d]
        bits += [w >> 3 & 1, w >> 2 & 1, w >> 1 & 1, w & 1]
        state = d
    sent = [0] * 196
    for b in range(196):
        sent[INTERLEAVE_BITS[b]] = bits[b]
    return [sent[2 * i] << 1 | sent[2 * i + 1] for i in range(98)]


# expected symbol levels of each branch: TRELLIS_LEVELS[state][input] = (level of 1st dibit, level of 2nd)
TRELLIS_LEVELS = [[(DIBIT_LEVEL[w >> 2], DIBIT_LEVEL[w & 3]) for w in row] for row in TRELLIS_OUT]


def trellis_decode(soft, cap=4.0):
    """Viterbi over the 4-state trellis. `soft` = 98 symbol values in level units (nominally -3, -1, 1, 3)
    in the order sent. The branch metric is the absolute error of each symbol capped at `cap` levels: a
    discriminator's errors have heavy tails (clicks), and one wild symbol must not steer the path.
    Returns (12 octets, path metric per symbol in levels, number of symbols whose hard decision the
    decoder overruled)."""
    d = [soft[DEINTERLEAVE_DIBIT[j]] for j in range(98)]
    # cost of each symbol against each of the four levels
    costs = []
    for v in d:
        c = {}
        for lvl in (-3, -1, 1, 3):
            e = abs(v - lvl)
            c[lvl] = e if e < cap else cap
        costs.append(c)
    INF = 1e18
    metric = [0.0, INF, INF, INF]
    back = []
    for t in range(49):
        c0, c1 = costs[2 * t], costs[2 * t + 1]
        new, prev = [INF] * 4, [0] * 4
        for s in range(4):
            m = metric[s]
            if m >= INF:
                continue
            row = TRELLIS_LEVELS[s]
            for inp in range(4):
                a, b = row[inp]
                cand = m + c0[a] + c1[b]
                if cand < new[inp]:
                    new[inp] = cand
                    prev[inp] = s
        metric = new
        back.append(prev)
    state = 0 if metric[0] < INF else min(range(4), key=lambda s: metric[s])     # the flush dibit is 0
    total = metric[state]
    path = [0] * 49
    for t in range(48, -1, -1):
        path[t] = state
        state = back[t][state]
    out = bytearray(12)
    for i in range(48):
        out[i // 4] |= path[i] << (6 - 2 * (i % 4))
    # how many received symbols disagree with the chosen path
    flips, state = 0, 0
    for t in range(49):
        a, b = TRELLIS_LEVELS[state][path[t]]
        flips += (slice_level(d[2 * t]) != a) + (slice_level(d[2 * t + 1]) != b)
        state = path[t]
    return bytes(out), total / 98.0, flips


def slice_level(v):
    return 3 if v >= 2 else 1 if v >= 0 else -1 if v >= -2 else -3


# ------------------------------------------------------------------ voice frames: where the bits are

# OP25 lib/op25_imbe_frame.h hdu_codeword_bits[658]: simply every frame bit from 114 on, the status
# symbols skipped (checked against the original list when this file was written). In terms of the frame
# with status symbols removed, the HDU's 36 Golay(18,6) words and the TDULC's 12 Golay(24,12) words
# start at bit 112.
# OP25 lib/op25_imbe_frame.h imbe_ldu_ls_data_bits[272]: the LDU's link control / encryption sync words
# (24 Hamming(10,6) words, 40 bits after each of IMBE frames 2..7) and the 32 low speed data bits.
# With status symbols removed those are bits 400.., 584.., 768.., 952.., 1136.., 1320.. (40 each),
# then 1504.. (32); converting back gives OP25's list exactly (410.., 600.., 788, 789, 792.., ...).
LDU_LC_STARTS = [400 + 184 * i for i in range(6)]
LDU_LSD_START = 1504
LDU_BITS = 1568 + 112            # sync + NID + 9 x 144 voice + 240 + 32, without status symbols
HDU_BITS = 112 + 36 * 18         # without status symbols (10 null bits follow)
TDULC_BITS = 112 + 12 * 24

# OP25 lib/op25_hamming.h hmg1063EncTbl[64]: the 4 parity bits of each 6-bit value, Hamming(10,6,3)
HMG1063_ENC = [0, 12, 3, 15, 7, 11, 4, 8, 11, 7, 8, 4, 12, 0, 15, 3,
               13, 1, 14, 2, 10, 6, 9, 5, 6, 10, 5, 9, 1, 13, 2, 14,
               14, 2, 13, 1, 9, 5, 10, 6, 5, 9, 6, 10, 2, 14, 1, 13,
               3, 15, 0, 12, 4, 8, 7, 11, 8, 4, 11, 7, 15, 3, 12, 0]
# OP25 lib/op25_hamming.h hmg1063DecTbl[16]: syndrome -> data bit to flip
HMG1063_DEC = [0, 0, 0, 2, 0, 0, 0, 4, 0, 0, 0, 8, 1, 16, 32, 0]


def hamming1063_decode(word10):
    """10 bits (6 data then 4 parity) -> (6 data bits, corrected?)"""
    dat, par = word10 >> 4, word10 & 15
    syn = HMG1063_ENC[dat] ^ par
    return dat ^ HMG1063_DEC[syn], 1 if syn else 0


# Golay(23,12) with generator 0xC75 (OP25 lib/rs.cc gly23127GetSyn: "generator is C75"); the (24,12)
# word adds an overall parity bit that OP25 drops, and the HDU's (18,6) word is the same code with the
# top six data bits absent (OP25 process_HDU feeds 18 bits to gly24128Dec and keeps the low 6).
GOLAY_POLY = 0xC75


def golay23_syndrome(word23):
    for bit in range(22, 10, -1):
        if word23 >> bit & 1:
            word23 ^= GOLAY_POLY << (bit - 11)
    return word23


def golay23_encode(data12):
    return data12 << 11 | golay23_syndrome(data12 << 11)


_golay_fix = None


def golay23_decode(word23):
    """-> (12 data bits, bit errors corrected (0..3))"""
    global _golay_fix
    if _golay_fix is None:
        fix = {0: 0}
        for i in range(23):
            fix[golay23_syndrome(1 << i)] = 1 << i
            for j in range(i):
                fix[golay23_syndrome(1 << i | 1 << j)] = 1 << i | 1 << j
                for k in range(j):
                    e = 1 << i | 1 << j | 1 << k
                    fix[golay23_syndrome(e)] = e
        _golay_fix = fix
    e = _golay_fix[golay23_syndrome(word23)]
    return (word23 ^ e) >> 11, bin(e).count("1")


def golay24_encode(data12):
    w = golay23_encode(data12)
    return w << 1 | (bin(w).count("1") & 1)


# Reed-Solomon over GF(64): ezpwd RS<63,k> as OP25 lib/p25p1_fdma.h instantiates it (rs8 = RS<63,55>,
# rs12 = RS<63,51>, rs16 = RS<63,47>; ezpwd/rs: polynomial 0x43, first consecutive root 1, primitive
# element 1). The P25 words are shortened: OP25 puts the 24 (or 36) hexbits at the end of a 63-symbol
# vector of zeros, first hexbit = highest power of x, parity last.

def _gf_mul(a, b):
    return 0 if a == 0 or b == 0 else GF_EXP[GF_LOG[a] + GF_LOG[b]]


def rs_generator(nroots):
    g = [1]
    for i in range(1, nroots + 1):
        g = [(g[j] if j < len(g) else 0) ^ _gf_mul(g[j - 1] if j else 0, GF_EXP[i]) if True else 0
             for j in range(len(g) + 1)]
        # the line above computes g(x) * (x + alpha^i) with g[0] the highest power
    return g


def rs_encode(data, nroots):
    """Systematic: returns data + parity (hexbits, highest power first)."""
    g = rs_generator(nroots)
    rem = list(data) + [0] * nroots
    for i in range(len(data)):
        c = rem[i]
        if c:
            for j in range(1, len(g)):
                rem[i + j] ^= _gf_mul(g[j], c)
    return list(data) + rem[len(data):]


def rs_decode(word, nroots):
    """Errors-only Berlekamp-Massey. `word` = hexbits, highest power first (a shortened code word).
    Returns (corrected word, number of symbols corrected) or (None, -1) when it cannot be decoded."""
    n = len(word)
    syn = []
    for i in range(1, nroots + 1):
        s = 0
        for c in word:                                   # Horner at alpha^i
            s = _gf_mul(s, GF_EXP[i]) ^ c
        syn.append(s)
    if not any(syn):
        return list(word), 0
    # Berlekamp-Massey: error locator sigma(x), lowest power first
    sigma, prev, L, m, b = [1], [1], 0, 1, 1
    for r in range(nroots):
        d = syn[r]
        for i in range(1, L + 1):
            if i < len(sigma):
                d ^= _gf_mul(sigma[i], syn[r - i])
        if d == 0:
            m += 1
            continue
        coef = _gf_mul(d, GF_EXP[63 - GF_LOG[b]])
        new = sigma + [0] * max(0, len(prev) + m - len(sigma))
        for i, p in enumerate(prev):
            new[i + m] ^= _gf_mul(coef, p)
        if 2 * L <= r:
            L, prev, b, m = r + 1 - L, sigma, d, 1
        else:
            m += 1
        sigma = new
    while sigma and sigma[-1] == 0:
        sigma.pop()
    if len(sigma) - 1 != L or L > nroots // 2:
        return None, -1
    # Chien search over the positions of the shortened word: position p (from the end) has locator alpha^p
    out, found = list(word), 0
    omega = [0] * nroots                                  # omega(x) = syn(x) * sigma(x) mod x^nroots
    for i in range(nroots):
        v = 0
        for j in range(min(i, L) + 1):
            v ^= _gf_mul(sigma[j], syn[i - j])
        omega[i] = v
    for p in range(n):
        xinv = GF_EXP[(63 - p) % 63]                      # alpha^-p
        v = 0
        for c in reversed(sigma):
            v = _gf_mul(v, xinv) ^ c
        if v:
            continue
        num = 0
        for c in reversed(omega):
            num = _gf_mul(num, xinv) ^ c
        den = 0                                           # sigma'(xinv): odd powers only (characteristic 2)
        for i in range(1, len(sigma), 2):
            den ^= _gf_mul(sigma[i], GF_EXP[(GF_LOG[xinv] * (i - 1)) % 63])
        if den == 0:
            return None, -1
        # Forney with first root alpha^1: e = omega(X^-1) / sigma'(X^-1)
        e = _gf_mul(num, GF_EXP[63 - GF_LOG[den]])
        out[n - 1 - p] ^= e
        found += 1
    if found != L:
        return None, -1
    for i in range(1, nroots + 1):                        # make sure the result is a code word
        s = 0
        for c in out:
            s = _gf_mul(s, GF_EXP[i]) ^ c
        if s:
            return None, -1
    return out, found


# ------------------------------------------------------------------ names

# Opcode names: OP25 apps/tk_p25.py decode_tsbk() comments, DSD-FME src/p25p1_pdu_trunking.c / p25_frequency.c
TSBK_OPCODES = {
    0x00: "GRP_V_CH_GRANT (group voice channel grant)",
    0x02: "GRP_V_CH_GRANT_UPDT (group voice channel grant update)",
    0x03: "GRP_V_CH_GRANT_UPDT_EXP (group voice channel grant update, explicit)",
    0x04: "UU_V_CH_GRANT (unit to unit voice channel grant)",
    0x05: "UU_ANS_REQ (unit to unit answer request)",
    0x06: "UU_V_CH_GRANT_UPDT (unit to unit voice channel grant update)",
    0x08: "TELE_INT_CH_GRANT (telephone interconnect grant)",
    0x09: "TELE_INT_CH_GRANT_UPDT",
    0x0A: "TELE_INT_ANS_REQ",
    0x14: "SN_DATA_CHN_GNT (SNDCP data channel grant)",
    0x15: "SN_DATA_PAGE_REQ",
    0x16: "SN_DATA_CHN_ANN_EXP (SNDCP data channel announcement)",
    0x18: "STS_UPDT (status update)",
    0x1A: "STS_Q (status query)",
    0x1C: "MSG_UPDT (message update)",
    0x1D: "RAD_MON_CMD (radio unit monitor command)",
    0x1F: "CALL_ALRT (call alert)",
    0x20: "ACK_RSP_FNE (acknowledge response)",
    0x21: "QUE_RSP (queued response)",
    0x24: "EXT_FNCT_CMD (extended function command)",
    0x27: "DENY_RSP (deny response)",
    0x28: "GRP_AFF_RSP (group affiliation response)",
    0x29: "SCCB_EXP (secondary control channel broadcast, explicit)",
    0x2A: "GRP_AFF_Q (group affiliation query)",
    0x2B: "LOC_REG_RSP (location registration response)",
    0x2C: "U_REG_RSP (unit registration response)",
    0x2D: "U_REG_CMD (unit registration command)",
    0x2E: "AUTH_CMD (authentication command)",
    0x2F: "U_DE_REG_ACK (unit deregistration acknowledge)",
    0x30: "SYNC_BCST (TDMA sync broadcast)",
    0x31: "AUTH_DMD (authentication demand)",
    0x32: "AUTH_FNE_RESP",
    0x33: "IDEN_UP_TDMA (channel identifier update, TDMA)",
    0x34: "IDEN_UP_VU (channel identifier update, VHF/UHF)",
    0x35: "TIME_DATE_ANN (time and date announcement)",
    0x36: "ROAM_ADDR_CMD",
    0x37: "ROAM_ADDR_UPDT",
    0x38: "SYS_SRV_BCST (system service broadcast)",
    0x39: "SCCB (secondary control channel broadcast)",
    0x3A: "RFSS_STS_BCST (RFSS status broadcast)",
    0x3B: "NET_STS_BCST (network status broadcast)",
    0x3C: "ADJ_STS_BCST (adjacent site status broadcast)",
    0x3D: "IDEN_UP (channel identifier update)",
    0x3E: "P_PARM_BCST (protection parameter broadcast)",
    0x3F: "P_PARM_UPDT (protection parameter update)",
}
# Motorola (MFID 0x90) opcodes that OP25 apps/tk_p25.py decodes
TSBK_OPCODES_MOT = {
    0x00: "MOT_GRG_ADD_CMD (Motorola patch: add groups to supergroup)",
    0x01: "MOT_GRG_DEL_CMD (Motorola patch: delete groups from supergroup)",
    0x02: "MOT_GRG_CN_GRANT (Motorola supergroup channel grant)",
    0x03: "MOT_GRG_CN_GRANT_UPDT (Motorola supergroup channel grant update)",
    0x05: "MOT_TRAFFIC_CHANNEL_ID",
    0x09: "MOT_SYSTEM_LOADING",
    0x0B: "MOT_BSI_GRANT (Motorola base station identification)",
}
MFID_NAMES = {0x00: "standard", 0x01: "standard", 0x90: "Motorola", 0xA4: "Harris", 0x10: "Relm/BK", 0xD8: "Tait"}
ALGID_NAMES = {0x80: "clear", 0x81: "DES-OFB", 0x83: "3DES", 0x84: "AES-256", 0x85: "AES-128", 0xAA: "ADP/RC4",
               0x00: "ACCORDION", 0x01: "BATON", 0x02: "FIREFLY", 0x03: "MAYFLY", 0x04: "SAVILLE", 0x9F: "DES-XL"}


# ------------------------------------------------------------------ cross-checks

def verify():
    """Checks that the tables hang together. Returns a list of (name, ok, detail)."""
    out = []
    cws = nid_codewords()
    # 1. every BCH codeword has the roots alpha^1..alpha^22 (the definition OP25's bchDec checks)
    bad = 0
    for d in (1, 2, 0x293 << 4 | 7, 0xFFFF, 0x1235, 0x8000):
        cw = cws[d] >> 1
        for i in range(1, 23):
            s = 0
            for j in range(63):
                if cw >> j & 1:
                    s ^= GF_EXP[(i * j) % 63]
            bad += s != 0
    out.append(("BCH codewords have roots alpha^1..alpha^22 in GF(64)", bad == 0, "%d nonzero syndromes" % bad))
    wmin = min(bin(c >> 1).count("1") for c in cws[1:])
    out.append(("BCH(63,16) minimum distance is 23", wmin == 23, "found %d" % wmin))
    out.append(("generator is octal 6331141367235453", BCH_POLY == 0o6331141367235453, oct(BCH_POLY)))
    out.append(("frame sync has 24 dibits, all +3 or -3", sorted(set(FRAME_SYNC_LEVELS)) == [-3, 3],
                "".join("+" if v > 0 else "-" for v in FRAME_SYNC_LEVELS)))
    # 2. the interleaver is a permutation and agrees with DSD-FME's dibit table
    ok = sorted(INTERLEAVE_BITS) == list(range(196))
    ok2 = all(DSD_INTERLEAVE[DEINTERLEAVE_DIBIT[j]] == j for j in range(98))
    out.append(("interleave table is a permutation (OP25) and equals DSD-FME's", ok and ok2, ""))
    # 3. trellis: 16 distinct words; encode/decode round trip; CRC
    words = sorted(w for row in TRELLIS_OUT for w in row)
    out.append(("trellis table uses each 4-bit word once", words == list(range(16)), ""))
    body = bytes([0xBB, 0x00, 0x12, 0xBE, 0xE0, 0x01, 0x4C, 0x01, 0x23, 0x70])
    block = crc16_append(body)
    dib = trellis_encode(block)
    dec, metric, flips = trellis_decode([DIBIT_LEVEL[d] for d in dib])
    out.append(("TSBK encode -> decode round trip, CRC 0", dec == block and crc16(dec) == 0 and metric == 0, ""))
    soft = [DIBIT_LEVEL[d] for d in dib]
    for i in (3, 20, 41, 60, 77, 90):                    # six symbol errors, spread out
        soft[i] = -soft[i]
    dec2, _, _ = trellis_decode(soft)
    out.append(("trellis corrects six scattered symbol errors", dec2 == block, ""))
    # 4. Hamming, Golay, Reed-Solomon
    ok = all(hamming1063_decode((d << 4 | HMG1063_ENC[d]) ^ (1 << e))[0] == d for d in range(64) for e in range(4, 10))
    out.append(("Hamming(10,6,3) corrects every single data-bit error", ok, ""))
    ok = True
    for d in (0, 1, 0xABC, 0xFFF, 0x03F, 0x555):
        w = golay23_encode(d)
        ok &= golay23_decode(w ^ 0x40011)[0] == d and golay23_decode(w)[1] == 0
    out.append(("Golay(23,12,7) corrects three errors", ok, ""))
    ok = True
    for nroots, k in ((12, 12), (8, 16), (16, 20)):
        data = [(7 * i + 3 * nroots) % 64 for i in range(k)]
        cw = rs_encode(data, nroots)
        bad = list(cw)
        for i in range(nroots // 2):
            bad[(5 * i + 1) % len(cw)] ^= (i + 9)
        fixed, n = rs_decode(bad, nroots)
        ok &= fixed == cw and n == nroots // 2 and rs_decode(cw, nroots) == (cw, 0)
    out.append(("Reed-Solomon (24,12,13) (24,16,9) (36,20,17) correct 6, 4, 8 symbol errors", ok, ""))
    return out
