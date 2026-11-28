# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Constants and codes of the APCO P25 Phase 2 (TDMA) air interface, as far as a receive-only voice decoder
needs them. Written for this project; each item names the open implementation its values were checked
against (nothing here is copied code: the layouts and constants are the standard's, TIA-102.BBAC / BBAD /
BABA-1, which none of us has; "OP25" below is boatbod/op25, op25/gr-op25_repeater/lib and apps/tdma).

    burst     180 dibits (30 ms at 6000 symbols/s): 20 of ISCH, then 160: DUID dibits at 0, 37, 122, 159 of
              those and 156 dibits of payload between them.
    ISCH      S-ISCH = the 40-bit sync 0x575D57F7FF (only dibits 01 and 11: the outer levels), or I-ISCH =
              a (40,9,16) code word of 7 bits: channel (2), location in the superframe (2), free (1),
              ultraframe count (2).
    superframe 12 bursts, 360 ms. The burst after I-ISCH(location l, channel c) is timeslot 4 l + c; the
              ISCH before timeslots 2, 3, 6, 7, 10, 11 is the S-ISCH. Logical channel 0 has timeslots
              0, 2, 4, 6, 8 and its SACCH in 11; logical channel 1 has 1, 3, 5, 7, 9 and 10 (OP25 p25p2_sync.cc
              expected_sync, p25p2_tdma.cc which_slot).
    scrambling 4320 bits per superframe from a 44-bit shift register seeded with WACN, system ID and colour
              code (= NAC); bit 360 s + 20 + 2 j belongs to the first bit of payload dibit j of timeslot s.

Plain Python, no numpy: the firmware port reads this file as its reference, like p25_tables.py.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import p25_tables as T

SYMBOL_RATE = 6000.0
BURST_DIBITS = 180
ISCH_DIBITS = 20
PAYLOAD_DIBITS = 160                    # what follows the ISCH, DUID dibits included
SLOTS = 12
SUPERFRAME_DIBITS = SLOTS * BURST_DIBITS

# dibit -> phase step in units of pi/4, the same mapping as Phase 1 (Viavi/Aeroflex application note
# "Understanding and Testing P25 Phase 2 TDMA", table 2: 00 +pi/4, 01 +3pi/4, 10 -pi/4, 11 -3pi/4)
DIBIT_LEVEL = T.DIBIT_LEVEL
LEVEL_DIBIT = T.LEVEL_DIBIT

# ------------------------------------------------------------------ ISCH
S_ISCH = 0x575D57F7FF                   # OP25 frame_sync_magics.h P25P2_FRAME_SYNC_MAGIC
S_ISCH_DIBITS = [(S_ISCH >> (38 - 2 * i)) & 3 for i in range(20)]
S_ISCH_LEVELS = [DIBIT_LEVEL[d] for d in S_ISCH_DIBITS]
# The 128 I-ISCH code words of OP25 p25p2_isch.cc are an affine code: word(v) = ISCH_OFFSET ^ the rows of
# the bits set in v (found by fitting the list; all 128 reproduce, minimum distance 16, and no word is
# nearer than 14 to the S-ISCH).
ISCH_OFFSET = 0x184229D461
ISCH_ROWS = [0x00343D8597, 0x0058CBAA4E, 0x009DA3A171, 0x09048D9B72, 0x020807F7FF, 0x0C00DED18E, 0x100F4B1758,
             0xA867C5566A]
# The eighth row is not in OP25's list. It was read off a real signal: in the Signal Identification Wiki's
# recording of a Phase 2 control channel (P25_Phase_2_TDMA_CC.wav) the ISCH before timeslots 0, 4 and 8 (the
# ones that carry the LCCH there) is the 7-bit word for that place XOR this, every time. The 256 words
# still keep a distance of 16. What the bit means is not confirmed (the code has 9 information bits; the
# ninth row is unknown, and a word that uses it will not decode here).
ISCH_MAX_ERRS = 7                       # what a distance of 16 corrects


def isch_encode(value8):
    w = ISCH_OFFSET
    for b in range(8):
        if value8 >> b & 1:
            w ^= ISCH_ROWS[b]
    return w


def isch_value(chan, loc, free=0, count=0):
    """OP25 p25p2_sync.cc: count = v & 3, free = v >> 2 & 1, location = v >> 3 & 3, channel = v >> 5."""
    return (chan & 3) << 5 | (loc & 3) << 3 | (free & 1) << 2 | (count & 3)


_ISCH_WORDS = None


def isch_decode(word40):
    """-> (value, bit errors): value 0..255 for an I-ISCH (bit 7: see ISCH_ROWS), -2 for the S-ISCH, -1 when nothing is within
    ISCH_MAX_ERRS bits."""
    global _ISCH_WORDS
    if _ISCH_WORDS is None:
        _ISCH_WORDS = [(isch_encode(v), v) for v in range(256)] + [(S_ISCH, -2)]
    best, value = 41, -1
    for w, v in _ISCH_WORDS:
        d = bin(w ^ word40).count("1")
        if d < best:
            best, value = d, v
    return (value, best) if best <= ISCH_MAX_ERRS else (-1, best)


def slot_of_isch(value7):
    """Timeslot (0, 1, 4, 5, 8, 9) of the burst that follows this I-ISCH."""
    return (value7 >> 3 & 3) * 4 + (value7 >> 5 & 3)


LCH_OF_SLOT = [0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 1, 0]      # the SACCH slots are swapped (OP25 which_slot)

# ------------------------------------------------------------------ DUID
# (8,4,4) code, generator rows from OP25 apps/tdma/duid.py; its dibits sit at payload dibits 0, 37, 122, 159
DUID_AT = (0, 37, 122, 159)
DUID_ROWS = [0x8D, 0x4B, 0x2E, 0x17]
DUID_4V, DUID_SACCH_S, DUID_LCCH_S, DUID_2V, DUID_FACCH_S, DUID_SACCH, DUID_LCCH, DUID_FACCH = 0, 3, 4, 6, 9, 12, 13, 15
DUID_NAMES = {0: "4V", 3: "SACCH", 4: "LCCH", 6: "2V", 9: "FACCH", 12: "SACCH-clear", 13: "LCCH-clear", 15: "FACCH-clear"}
DUID_SCRAMBLED = (0, 3, 4, 6, 9)


def duid_encode(duid):
    w = 0
    for b in range(4):
        if duid >> (3 - b) & 1:
            w ^= DUID_ROWS[b]
    return w


_DUID_WORDS = [duid_encode(d) for d in range(16)]


def duid_decode(word8):
    """-> (duid, bit errors) with one error corrected, or (-1, 2) (two errors are seen, not corrected)."""
    for d, w in enumerate(_DUID_WORDS):
        e = bin(w ^ word8).count("1")
        if e <= 1:
            return d, e
    return -1, 2


# Payload dibits (0..159, DUID dibits included) of each field. OP25 p25p2_tdma.cc counts from 10 dibits
# before the payload ("burstp"): its 11, 48, 84, 96, 133 are 1, 38, 74, 86, 123 here.
VOICE_AT_4V = (1, 38, 86, 123)          # four voice frames of 36 dibits
VOICE_AT_2V = (1, 38)
ESS_B_AT = 74                           # 4V: 12 dibits = 4 hexbits of the encryption sync's data
ESS_A_AT = [74 + i for i in range(48)] + [123 + i for i in range(36)]      # 2V: 28 hexbits of its parity
SACCH_AT = list(range(1, 37)) + list(range(38, 122)) + list(range(123, 159))                  # 312 bits
FACCH_AT = list(range(1, 37)) + list(range(38, 69)) + list(range(90, 122)) + list(range(123, 159))   # 270 bits
FACCH_GAP = list(range(69, 90))         # 21 dibits OP25 skips; what the base station puts there: not confirmed

# ------------------------------------------------------------------ scrambling

def scramble_bits(wacn, sysid, nac):
    """The 4320 bits of one superframe. Shift register x^44 + x^40 + x^35 + x^29 + x^24 + x^10 + 1 in
    Galois form, output its top bit; the start value is the 44 bits WACN (20) | system (12) | colour code
    (12) passed through the fixed linear map v ^ v>>4 ^ v>>9 ^ v>>15 ^ v>>20 ^ v>>34. Both read off OP25
    apps/tdma/lfsr.py (cyc_reg, and the rows of its 44 x 44 matrix); not run against it here."""
    v = ((wacn & 0xFFFFF) << 24 | (sysid & 0xFFF) << 12 | (nac & 0xFFF))
    reg = v ^ v >> 4 ^ v >> 9 ^ v >> 15 ^ v >> 20 ^ v >> 34
    taps = 1 << 40 | 1 << 35 | 1 << 29 | 1 << 24 | 1 << 10 | 1
    out = []
    for _ in range(SUPERFRAME_DIBITS * 2):
        top = reg >> 43 & 1
        out.append(top)
        reg = (reg << 1) & ((1 << 44) - 1)
        if top:
            reg ^= taps
    return out


def scramble_mask(wacn, sysid, nac):
    """Per timeslot, the 160 dibits to XOR onto the payload (the DUID dibits are sent unscrambled: OP25
    reads them before it descrambles, so the mask's dibits there are simply not used)."""
    bits = scramble_bits(wacn, sysid, nac)
    dib = [bits[2 * i] << 1 | bits[2 * i + 1] for i in range(SUPERFRAME_DIBITS)]
    return [dib[s * BURST_DIBITS + 10:s * BURST_DIBITS + 10 + PAYLOAD_DIBITS] for s in range(SLOTS)]


# ------------------------------------------------------------------ half-rate voice frame (AMBE+2, 72 bits)
# Four vectors: c0 = Golay(24,12) of u0, c1 = Golay(23,12) of u1 XOR a 23-bit sequence seeded by u0,
# c2 = u2 (11 bits) and c3 = u3 (14 bits) unprotected. On the air the 72 bits c0 | c1 | c2 | c3 (top bits
# first) are written down the four columns of an 18 x 4 table and sent row by row (this reproduces the 72
# assignments of OP25 p25p2_vf.cc extract_vcw).
VF_BITS = 72
VF_LEN = (24, 23, 11, 14)
VF_AIR = [(i % 4) * 18 + i // 4 for i in range(VF_BITS)]      # air bit i = bit VF_AIR[i] of c0|c1|c2|c3


def vf_pn(u0):
    """The 23 bits XORed onto c1 (OP25 process_vcw: pr[0] = 16 u0, pr[n] = (173 pr[n-1] + 13849) mod 65536,
    bit n-1 from the top = pr[n] >> 15)."""
    pr, m = 16 * u0, 0
    for _ in range(23):
        pr = (173 * pr + 13849) & 0xFFFF
        m = m << 1 | pr >> 15
    return m


def vf_encode(u):
    """u = (u0 12 bits, u1 12, u2 11, u3 14) -> 72 air bits."""
    c0 = T.golay24_encode(u[0])
    c1 = T.golay23_encode(u[1]) ^ vf_pn(u[0])
    word = ((c0 << 23 | c1) << 11 | u[2]) << 14 | u[3]
    return [word >> (71 - VF_AIR[i]) & 1 for i in range(VF_BITS)]


def vf_decode(bits72):
    """72 air bits -> (u0, u1, u2, u3), corrected bits in c0 (0..3; the parity bit is dropped as OP25 does),
    corrected bits in c1. Both Golay words always decode to something: the counts are the only warning."""
    word = 0
    for i in range(VF_BITS):
        if bits72[i]:
            word |= 1 << (71 - VF_AIR[i])
    c0, c1 = word >> 48, word >> 25 & 0x7FFFFF
    u0, e0 = T.golay23_decode(c0 >> 1)
    u1, e1 = T.golay23_decode(c1 ^ vf_pn(u0))
    return (u0, u1, word >> 14 & 0x7FF, word & 0x3FFF), e0, e1


def vf_frame49(u):
    """The 49 information bits in the order mbelib's AMBE 3600x2450 decoder takes them (ambe_d[49]):
    u0, u1, u2, u3, top bit first. 7 bytes, the last 7 bits zero."""
    v = ((u[0] << 12 | u[1]) << 11 | u[2]) << 14 | u[3]
    return (v << 7).to_bytes(7, "big")


def vf_from49(frame7):
    v = int.from_bytes(frame7, "big") >> 7
    return (v >> 37 & 0xFFF, v >> 25 & 0xFFF, v >> 14 & 0x7FF, v & 0x3FFF)


def vf_params(u):
    """The nine quantiser values b0..b8 (7, 5, 5, 9, 7, 5, 4, 4, 3 bits; OP25 p25p2_vf.cc unpack_b, the same
    bit assignment as mbelib ambe3600x2450.c mbe_decodeAmbe2450Parms): b0 pitch (120..123 erasure, 124/125
    silence, 126/127 tone), b1 voicing, b2 gain, b3 b4 the PRBA vectors, b5..b8 the higher-order ones."""
    u0, u1, u2, u3 = u
    return [(u0 >> 5 & 0x78) | (u3 >> 9 & 7), (u0 >> 3 & 0x1E) | (u3 >> 13 & 1), (u0 << 1 & 0x1E) | (u3 >> 12 & 1),
            (u1 >> 3 & 0x1FE) | (u3 >> 8 & 1), (u1 << 3 & 0x78) | (u3 >> 5 & 7), (u2 >> 6 & 0x1E) | (u3 >> 4 & 1),
            (u2 >> 3 & 0x0E) | (u3 >> 3 & 1), (u2 & 0x0E) | (u3 >> 2 & 1), (u2 << 2 & 0x04) | (u3 & 3)]


# ------------------------------------------------------------------ Reed-Solomon (63,35,29) over GF(64)
# One mother code for everything in Phase 2 (ezpwd RS<63,35> in OP25: polynomial 0x43, roots alpha^1..28),
# shortened and, for the ACCH, punctured at the end of the parity:
#   ESS    (44,16,29): 16 data hexbits (ESS-B, four per 4V burst) + 28 parity (ESS-A in the 2V burst)
#   SACCH  (52,30,23): 30 data + the first 22 parity hexbits      (LCCH the same)
#   FACCH  (45,26,20): 26 data + the first 19
RS_PARITY = 28


def rs_decode(word, erased=()):
    """Errors and erasures. `word`: hexbits, highest power first, parity last, all 28 parity symbols present
    (put 0 where one was not sent and list its index in `erased`). 2 x errors + erasures <= 28.
    -> (corrected word, symbols in error that were not erasures) or (None, -1)."""
    R, n = RS_PARITY, len(word)
    mul, EXP, LOG = T._gf_mul, T.GF_EXP, T.GF_LOG
    word = list(word)
    for i in erased:
        word[i] = 0
    syn = []
    for i in range(1, R + 1):
        s = 0
        for c in word:
            s = mul(s, EXP[i]) ^ c
        syn.append(s)
    if not any(syn):
        return word, 0
    gamma = [1]                                             # erasure locator, lowest power first
    for i in erased:
        x = EXP[(n - 1 - i) % 63]
        gamma = [(gamma[j] if j < len(gamma) else 0) ^ (mul(gamma[j - 1], x) if j else 0) for j in range(len(gamma) + 1)]
    e = len(erased)
    if e > R:
        return None, -1

    def polymul(a, b):
        out = [0] * min(R, len(a) + len(b) - 1)
        for i, x in enumerate(a):
            if x:
                for j, y in enumerate(b):
                    if i + j < R:
                        out[i + j] ^= mul(x, y)
        return out

    t = (polymul(syn, gamma) + [0] * R)[e:R]                # modified syndromes
    sigma, prev, L, m, b = [1], [1], 0, 1, 1
    for r in range(len(t)):
        d = t[r]
        for i in range(1, L + 1):
            if i < len(sigma):
                d ^= mul(sigma[i], t[r - i])
        if d == 0:
            m += 1
            continue
        coef = mul(d, EXP[63 - LOG[b]])
        new = sigma + [0] * max(0, len(prev) + m - len(sigma))
        for i, p in enumerate(prev):
            new[i + m] ^= mul(coef, p)
        if 2 * L <= r:
            L, prev, b, m = r + 1 - L, sigma, d, 1
        else:
            m += 1
        sigma = new
    while len(sigma) > 1 and sigma[-1] == 0:
        sigma.pop()
    if len(sigma) - 1 != L or 2 * L + e > R:
        return None, -1
    psi = polymul(sigma, gamma) if e else list(sigma)
    while len(psi) > 1 and psi[-1] == 0:
        psi.pop()
    omega = polymul(syn, psi)
    out, found = list(word), 0
    for p in range(n):
        xinv = EXP[(63 - p) % 63]
        v = 0
        for c in reversed(psi):
            v = mul(v, xinv) ^ c
        if v:
            continue
        num = 0
        for c in reversed(omega):
            num = mul(num, xinv) ^ c
        den = 0
        for i in range(1, len(psi), 2):
            den ^= mul(psi[i], EXP[(LOG[xinv] * (i - 1)) % 63])
        if den == 0:
            return None, -1
        fix = mul(num, EXP[63 - LOG[den]])
        if fix:
            out[n - 1 - p] ^= fix
        found += 1
    if found != L + e:
        return None, -1
    for i in range(1, R + 1):
        s = 0
        for c in out:
            s = mul(s, EXP[i]) ^ c
        if s:
            return None, -1
    gone = set(erased)
    return out, sum(1 for i, (a, b2) in enumerate(zip(out, word)) if a != b2 and i not in gone)


def bits_to_hex(bits):
    return [int("".join(str(b) for b in bits[i:i + 6]), 2) for i in range(0, len(bits) - 5, 6)]


def hex_to_bits(hexbits):
    return [h >> (5 - j) & 1 for h in hexbits for j in range(6)]


def int_bits(v, n):
    return [v >> (n - 1 - i) & 1 for i in range(n)]


def bits_int(bits):
    v = 0
    for b in bits:
        v = v << 1 | b
    return v


# ------------------------------------------------------------------ ACCH: MAC PDUs
def crc12(bits):
    """x^12 + x^11 + x^7 + x^4 + x^2 + x + 1 over the bits, inverted (OP25 p25p2_tdma.cc crc12)."""
    reg = 0
    for b in list(bits) + [0] * 12:
        reg = reg << 1 | b
        if reg & 0x1000:
            reg ^= 0x1897
    return reg ^ 0xFFF


def crc16_bits(bits):
    """CCITT x^16 + x^12 + x^5 + 1 over the bits, inverted (the LCCH's check); `bits` without the CRC."""
    reg = 0
    for b in list(bits) + [0] * 16:
        reg = reg << 1 | b
        if reg & 0x10000:
            reg ^= 0x11021
    return reg ^ 0xFFFF


ACCH = {                                # kind: (data hexbits, parity hexbits sent, payload bits, CRC bits, dibit positions)
    "SACCH": (30, 22, 168, 12, SACCH_AT),
    "FACCH": (26, 19, 144, 12, FACCH_AT),
    "LCCH": (30, 22, 164, 16, SACCH_AT),
}


def acch_encode(kind, pdu):
    """MAC PDU octets (21 for a SACCH, 18 for a FACCH; an LCCH takes 164 bits as a list) -> channel bits."""
    nd, npar, nbits, ncrc, _ = ACCH[kind]
    bits = list(pdu) if kind == "LCCH" else [b >> (7 - j) & 1 for b in pdu for j in range(8)]
    assert len(bits) == nbits
    bits += int_bits(crc12(bits) if ncrc == 12 else crc16_bits(bits), ncrc)
    word = T.rs_encode(bits_to_hex(bits), RS_PARITY)
    return hex_to_bits(word[:nd + npar])


def acch_decode(kind, bits):
    """Channel bits -> (PDU octets (an LCCH's 164 bits packed, the last 4 bits zero), hexbits corrected), or
    (None, -1) when the Reed-Solomon word or the CRC fails."""
    nd, npar, nbits, ncrc, _ = ACCH[kind]
    word = bits_to_hex(bits) + [0] * (RS_PARITY - npar)
    fixed, n = rs_decode(word, erased=range(nd + npar, nd + RS_PARITY))
    if fixed is None:
        return None, -1
    out = hex_to_bits(fixed[:nd])
    body, check = out[:nbits], bits_int(out[nbits:nbits + ncrc])
    if check != (crc12(body) if ncrc == 12 else crc16_bits(body)):
        return None, -1
    body = body + [0] * (-len(body) % 8)
    return bytes(bits_int(body[i:i + 8]) for i in range(0, len(body), 8)), n


def ess_encode(algid, keyid, mi):
    """-> (16 data hexbits for the four 4V bursts, 28 parity hexbits for the 2V burst). 96 bits: algorithm
    (8), key (16), message indicator (72)."""
    bits = int_bits(algid, 8) + int_bits(keyid, 16) + [b >> (7 - j) & 1 for b in mi for j in range(8)]
    word = T.rs_encode(bits_to_hex(bits), RS_PARITY)
    return word[:16], word[16:]


def ess_decode(ess_b, ess_a, missing=()):
    """16 + 28 hexbits -> (algid, keyid, mi, hexbits corrected) or None. `missing`: indices 0..3 of 4V bursts
    that were not received (their four hexbits become erasures)."""
    erased = [4 * m + i for m in missing for i in range(4)]
    fixed, n = rs_decode(list(ess_b) + list(ess_a), erased=erased)
    if fixed is None:
        return None
    bits = hex_to_bits(fixed[:16])
    return bits_int(bits[:8]), bits_int(bits[8:24]), bytes(bits_int(bits[24 + 8 * i:32 + 8 * i]) for i in range(9)), n


# MAC PDU: octet 0 = opcode (3 bits), offset to the next 4V burst (3), 2 reserved (OP25 process_mac_pdu).
MAC_SIGNAL, MAC_PTT, MAC_END_PTT, MAC_IDLE, MAC_ACTIVE, MAC_HANGTIME = 0, 1, 2, 3, 4, 6
MAC_NAMES = {0: "MAC_SIGNAL", 1: "MAC_PTT", 2: "MAC_END_PTT", 3: "MAC_IDLE", 4: "MAC_ACTIVE", 6: "MAC_HANGTIME"}
MSG_GROUP_VOICE_USER = 0x01             # abbreviated: service options, group (16), source (24); 7 octets
MSG_GROUP_VOICE_USER_EXT = 0x21         # extended: the same, then the source's WACN and system; 14 octets
MSG_NULL = 0x00


def mac_ptt(talkgroup, source, algid=0x80, keyid=0, mi=bytes(9), offset=0, octets=18):
    p = bytearray(octets)
    p[0] = MAC_PTT << 5 | (offset & 7) << 2
    p[1:10] = mi
    p[10] = algid
    p[11:13] = keyid.to_bytes(2, "big")
    p[13:16] = source.to_bytes(3, "big")
    p[16:18] = talkgroup.to_bytes(2, "big")
    return bytes(p)


def mac_end_ptt(talkgroup, source, nac, octets=18):
    p = bytearray(octets)
    p[0] = MAC_END_PTT << 5
    p[1:3] = (nac & 0xFFF).to_bytes(2, "big")
    p[13:16] = source.to_bytes(3, "big")
    p[16:18] = talkgroup.to_bytes(2, "big")
    return bytes(p)


def mac_active(talkgroup, source, service=0, opcode=MAC_ACTIVE, offset=0, octets=21):
    p = bytearray(octets)
    p[0] = opcode << 5 | (offset & 7) << 2
    p[1] = MSG_GROUP_VOICE_USER
    p[2] = service
    p[3:5] = talkgroup.to_bytes(2, "big")
    p[5:8] = source.to_bytes(3, "big")
    return bytes(p)


def mac_parse(pdu):
    """-> dict: opcode, name, offset, and what a voice receiver wants of it (talkgroup, source, algid, keyid,
    mi, service, nac)."""
    op = pdu[0] >> 5
    out = {"opcode": op, "name": MAC_NAMES.get(op, "MAC_%d" % op), "offset": pdu[0] >> 2 & 7}
    if op == MAC_PTT:
        out.update(mi=bytes(pdu[1:10]), algid=pdu[10], keyid=int.from_bytes(pdu[11:13], "big"),
                   source=int.from_bytes(pdu[13:16], "big"), talkgroup=int.from_bytes(pdu[16:18], "big"))
    elif op == MAC_END_PTT:
        out.update(nac=int.from_bytes(pdu[1:3], "big") & 0xFFF, source=int.from_bytes(pdu[13:16], "big"),
                   talkgroup=int.from_bytes(pdu[16:18], "big"))
    else:
        if op == MAC_SIGNAL and len(pdu) >= 21:
            out["nac"] = pdu[19] << 4 | pdu[20] >> 4
        msg = pdu[1] if len(pdu) > 1 else 0
        out["message"] = msg
        if msg == MSG_GROUP_VOICE_USER or msg == MSG_GROUP_VOICE_USER_EXT:
            out.update(service=pdu[2], talkgroup=int.from_bytes(pdu[3:5], "big"), source=int.from_bytes(pdu[5:8], "big"))
    return out


# ------------------------------------------------------------------ grant -> frequency and slot
def channel_slot(channel12, slots_per_carrier):
    """A TDMA channel number counts slots: carrier = number // slots, slot = number % slots; the frequency is
    base + carrier x spacing of the channel's identifier (core/p25cc.c chan_hz does the division already)."""
    return channel12 // slots_per_carrier, channel12 % slots_per_carrier


def verify():
    """Internal consistency of everything above. Returns a list of failures (empty = fine)."""
    import random
    bad = []
    rnd = random.Random(5)
    words = [isch_encode(v) for v in range(256)]
    if min(bin(a ^ b).count("1") for i, a in enumerate(words) for b in words[:i]) != 16:
        bad.append("I-ISCH distance")
    if (words[5], words[77], words[127]) != (0x18EBB7F087, 0x01E0717CAD, 0x0FB063F092):       # OP25's list
        bad.append("I-ISCH words")
    # ... and as received from a real control channel (see ISCH_ROWS): timeslots 1, 5, 9, and 0
    real = [(0x1442F705EF, 1), (0x1DB72F1035, 5), (0x164AF0F210, 9), (0xB025EC820B, 0), (0xB921611979, 4), (0xB219D6F063, 8)]
    if any(isch_decode(w) != (isch_decode(w)[0], 0) or slot_of_isch(isch_decode(w)[0]) != s for w, s in real):
        bad.append("I-ISCH real words")
    if isch_decode(words[77] ^ 0x8040201008)[0] != 77 or isch_decode(S_ISCH ^ 7)[0] != -2:
        bad.append("I-ISCH decode")
    if duid_encode(6) != 0x65 or duid_encode(13) != 0xD1 or duid_decode(0xD1 ^ 4) != (13, 1):
        bad.append("DUID")
    for _ in range(200):
        u = (rnd.getrandbits(12), rnd.getrandbits(12), rnd.getrandbits(11), rnd.getrandbits(14))
        bits = vf_encode(u)
        for i in rnd.sample(range(72), 3):
            if VF_AIR[i] < 47:
                bits[i] ^= 1
        if vf_decode(bits)[0] != u or vf_from49(vf_frame49(u)) != u:
            bad.append("voice frame")
            break
    # the 72 assignments as OP25 lists them: a few spot values
    if [VF_AIR[i] for i in (0, 1, 2, 3, 19, 25, 46, 71)] != [0, 18, 36, 54, 58, 24, 47, 71]:
        bad.append("voice interleave")
    for kind, n in (("SACCH", 21), ("FACCH", 18)):
        for trial in range(20):
            pdu = bytes(rnd.getrandbits(8) for _ in range(n))
            bits = acch_encode(kind, pdu)
            nerr = (ACCH[kind][1] - 1) // 2 if trial else 0
            for h in rnd.sample(range(len(bits) // 6), nerr):
                bits[6 * h + rnd.randrange(6)] ^= 1
            got, fixed = acch_decode(kind, bits)
            if got != pdu or fixed != nerr:
                bad.append("%s Reed-Solomon (%d errors)" % (kind, nerr))
                break
    b, a = ess_encode(0x84, 0x1234, bytes(range(9)))
    a2 = list(a)
    for i in range(14):
        a2[i] ^= 1 + i
    if ess_decode(b, a2) != (0x84, 0x1234, bytes(range(9)), 14):
        bad.append("ESS")
    if ess_decode(b[:4] + [0] * 4 + b[8:], a, missing=[1]) is None:
        bad.append("ESS erasures")
    if len(scramble_bits(0xBEE00, 0x1A7, 0x1A5)) != 4320 or scramble_bits(1, 1, 1) == scramble_bits(1, 1, 2):
        bad.append("scrambler")
    return bad


if __name__ == "__main__":
    problems = verify()
    print("p25p2_tables: %s" % ("ok" if not problems else "; ".join(problems)))
    sys.exit(1 if problems else 0)
