# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Tests for core/p25vc.c, the firmware's P25 voice-channel decoder, built for the host with its IMBE decoder.

    python -m unittest discover -s tools/tests          (from the repository root; needs a C compiler)

Signals come from the Python reference's own generator (p25dec.build_hdu / modulate, p25voice.synthetic_call),
so the firmware's tables, error correction and field layouts are checked against tools/p25_imbe.py and
tools/p25dec.py. The recordings of real voice channels (captures/voice_raw, not in git) are decoded by both
when they are there: tools/tests/p25vc_compare.py prints the table this test checks.
"""
import math
import os
import random
import shutil
import struct
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import p25_imbe as I                                          # noqa: E402
import p25_tables as T                                        # noqa: E402
import p25dec as D                                            # noqa: E402
import p25voice as V                                          # noqa: E402
import p25vc_compare as C                                     # noqa: E402

CAPTURES = [os.path.join(ROOT, "captures"), os.environ.get("RADTEL_CAPTURES", "")]
NAC = 0x137
CLOCK = 0.0029                  # the radio's sample clock runs this much fast: what the decoder expects until it has measured


def voice_recordings():
    for d in CAPTURES:
        folder = os.path.join(d, "voice_raw") if d else ""
        if folder and os.path.isdir(folder):
            return sorted(os.path.join(folder, n) for n in os.listdir(folder) if n.endswith(".u16"))
    return []


def hex88(bits):
    return "%022X" % int("".join(str(b) for b in bits), 2)


# A stand-in for the radio's audio path. The firmware's equaliser was fitted to that path and to the linear
# transmitters of the system it listens to, and reads p25dec.modulate()'s ideal C4FM badly (those signals
# decode through the decoder's plain reading, which has no part in what the tests below are about). These 17
# taps (samples -8 .. +8 at 19200 Hz), applied to modulate(cqpsk=True), give a signal that the equaliser reads
# to 0.26 level rms and the plain reading to 0.37, about what both do on the radio: least squares over 6000
# random symbols of (equaliser output - level) and 0.06 x (symbol mean - level), ridge 0.003.
RADIO_PATH = [-0.04641, 0.13572, -0.14503, 0.21688, -0.04418, -0.06504, -0.01888, 0.27023, 0.63658, 0.17133, 0.21872,
              -0.05336, 0.10571, -0.13178, 0.14548, -0.18031, 0.10038]
# What the system's transmitters send in the voice frames left over when the speaker lets go, as dibits
# (captures/voice_raw, the last LDU of four of the calls); core/p25vc.c fill_c holds it as the eight vectors.
FILLER = [int(c) for c in "123330322112232301110202320001030010213322111022030120002100130010010110"]
FILLER_VECTORS = [0x3E4628, 0x79E182, 0x1F1611, 0x54A2FC, 0x5562, 0x2082, 0x221E, 0]
SILENCE = "D8" + "00" * 10


def radio_path(x):
    n = len(x)
    return [sum(RADIO_PATH[m + 8] * x[i - m] for m in range(-8, 9) if 0 <= i - m < n) for i in range(n)]


def delayed(x, depth, hz, fs=19200.0):
    """x arriving late by depth x sin(2 pi hz t) samples: the transmitter in front changing as one moves."""
    out, last = [], len(x) - 1
    for i in range(len(x)):
        p = i - depth * math.sin(2 * math.pi * hz * i / fs)
        j = int(math.floor(p))
        fr = p - j
        out.append(x[min(max(j, 0), last)] * (1 - fr) + x[min(max(j + 1, 0), last)] * fr)
    return out


def ldu_with_errors(nac, duid, payload_int, frames88, rnd, flips, word_flips=0, raw=None, nid_flips=0):
    """p25voice.build_voice_ldu, with `flips[k]` bits of voice frame k inverted on the air and `word_flips` of
    the 24 link control words hit by two wrong bits each (more than their Hamming code corrects).
    raw: {k: 72 dibits} sent in place of voice frame k; nid_flips: bits of the network ID inverted.
    Returns (dibits as sent, the 144 bits of each frame as sent)."""
    if duid == 0x5:
        word = T.rs_encode([payload_int >> (66 - 6 * i) & 63 for i in range(12)], 12)
    else:
        word = T.rs_encode([payload_int >> (90 - 6 * i) & 63 for i in range(16)], 8)
    words = [hb << 4 | T.HMG1063_ENC[hb] for hb in word]
    for i in rnd.sample(range(24), word_flips):
        a, b = rnd.sample(range(4, 10), 2)                    # two of the six data bits: the word comes out wrong for sure
        words[i] ^= 1 << a | 1 << b
    bits = [0] * (T.LDU_BITS - 112)
    for i, start in enumerate(T.LDU_LC_STARTS):
        chunk = []
        for w in words[4 * i:4 * i + 4]:
            chunk += D.int_bits(w, 10)
        bits[start - 112:start - 112 + 40] = chunk
    air = []
    for k, f in enumerate(frames88):
        a = I.encode_frame(f)
        if raw and k in raw:
            a = [b for d in raw[k] for b in (d >> 1, d & 1)]
        for p in rnd.sample(range(144), flips[k]):
            a[p] ^= 1
        air.append(a)
        s = I.VOICE_STARTS[k] - 112
        bits[s:s + 144] = a
    dibits = D.build_frame(nac, duid, D.bits_to_dibits(bits))
    for b in rnd.sample(range(64), nid_flips):                # the NID is dibits 24..55; a status symbol sits at 35
        j = 24 + b // 2
        dibits[j + (j >= 35)] ^= 2 >> (b & 1)
    return dibits, air


@unittest.skipUnless(shutil.which(C.CC), "no C compiler")
class P25vc(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="p25vc_")
        cls.exe = os.path.join(cls.tmp, "p25vc_host")
        C.build(cls.exe)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def decode(self, samples, name="x.u16", chunk=None):
        path = os.path.join(self.tmp, name)
        with open(path, "wb") as f:
            f.write(struct.pack("<%dH" % len(samples), *[max(0, min(4095, int(v))) for v in samples]))
        return C.run_firmware(self.exe, path, chunk=chunk, tmp=self.tmp)

    def call(self, ldus=6, algid=V.ALGID_CLEAR, seed=5, lead=200, **mod):
        """A synthetic call as the radio samples it, after `lead` symbols of something else."""
        rnd = random.Random(seed)
        dibits, sent = V.synthetic_call(nac=NAC, talkgroup=2403, source=10550075, algid=algid, ldus=ldus, seed=seed)
        stream = [rnd.randrange(4) for _ in range(lead)] + dibits + [rnd.randrange(4) for _ in range(100)]
        mod.setdefault("clock_error", CLOCK)
        return D.modulate(stream, 19200, seed=seed, **mod), sent

    # ---- a clean call
    def test_clean_call(self):
        samples, sent = self.call(ldus=6)
        r = self.decode(samples)
        got = r.recovered()
        self.assertEqual([f[2] for f in got], [hex88(b) for b in sent])
        self.assertEqual([f[3] for f in got], [0] * len(sent))                 # no bit needed correcting
        self.assertTrue(all(f[4] for f in got))
        self.assertEqual([f[1] for f in got], list(range(9)) * 6)
        i = r.info
        self.assertEqual((i["tg"], i["src"], i["algid"], i["opts"], i["nac"]), ("2403", "10550075", "80", "0", "137"))
        self.assertEqual((i["calls"], i["hdus"], i["ldus"], i["ends"], i["lost"]), ("1", "1", "6", "1", "0"))
        self.assertEqual((i["lc_ok"], i["lc_bad"], i["es_ok"], i["es_bad"]), ("3", "0", "3", "0"))
        self.assertEqual([d for d, _s, ok in r.units if ok], [0, 5, 10, 5, 10, 5, 10, 15])
        self.assertEqual(len(r.pcm), 160 * len(sent))
        self.assertGreater(max(abs(v) for v in r.pcm), 1000)                   # the IMBE decoder made sound of it

    def test_encrypted_call_is_reported(self):
        samples, sent = self.call(ldus=4, algid=0x84)
        i = self.decode(samples).info
        self.assertEqual((i["algid"], i["keyid"], i["opts"], i["tg"]), ("84", "1234", "64", "2403"))
        self.assertEqual(int(i["have"]), 7)

    def test_header_alone_gives_the_algorithm(self):
        dibits = D.build_hdu(NAC, 1479, algid=0xAA, keyid=0x0102)
        rnd = random.Random(2)
        stream = [rnd.randrange(4) for _ in range(100)] + dibits + [rnd.randrange(4) for _ in range(100)]
        i = self.decode(D.modulate(stream, 19200, clock_error=CLOCK)).info
        self.assertEqual((i["hdus"], i["algid"], i["keyid"], i["tg"], i["have"]), ("1", "AA", "0102", "1479", "5"))

    def test_chunking_does_not_matter(self):
        samples, sent = self.call(ldus=3, noise=25.0)
        a, b = self.decode(samples, chunk=1), self.decode(samples, chunk=4096)
        self.assertEqual(a.frames, b.frames)
        self.assertEqual(a.pcm, b.pcm)
        self.assertEqual(len(a.recovered()), 27)

    # ---- error correction, against the Python reference bit for bit
    def test_error_correction_matches_the_reference(self):
        """Voice frames with 0 to 14 wrong bits each: the same 88 bits and the same number of corrections
        as p25_imbe.decode_frame (Golay by search here, by table there), and the same verdict as
        VoiceDecoder._errs2 on which frames to believe."""
        rnd = random.Random(11)
        pool = [I.bits_from_hex(h) for h in V.SAMPLE_FRAMES]
        lcw = int.from_bytes(bytes([0, 0, 4, 0]) + (554).to_bytes(2, "big") + (10560776).to_bytes(3, "big"), "big")
        stream, air = D.build_hdu(NAC, 554), []
        counts = [0, 1, 2, 3, 4, 5, 6, 7, 3, 2, 9, 1, 0, 14, 3, 6, 2, 1, 0, 4, 12, 3, 2, 1, 5, 0, 8, 2, 3, 1, 6, 0, 2, 4, 1, 3]
        for n in range(4):
            frames = [[rnd.getrandbits(1) for _ in range(88)] if k % 2 else pool[k] for k in range(9)]
            dibits, sent = ldu_with_errors(NAC, 0x5 if n % 2 == 0 else 0xA, lcw if n % 2 == 0 else 0x80 << 16, frames, rnd,
                                           counts[9 * n:9 * n + 9])
            stream += dibits
            air += sent
        stream += D.build_frame(NAC, 0x3, [0] * 14)
        r = self.decode(D.modulate([0, 1, 2, 3] * 30 + stream + [0] * 60, 19200, clock_error=CLOCK))
        got = r.recovered()
        self.assertEqual(len(got), 36)
        want = [I.decode_frame(a) for a in air]
        self.assertEqual([f[2] for f in got], [hex88(f.bits) for f in want])
        self.assertEqual([f[3] for f in got], [f.errors for f in want])
        ref = V.VoiceDecoder(V.NullVocoder())
        self.assertEqual([f[4] for f in got], [ref._errs2(f) <= 5 for f in want])
        self.assertIn(False, [f[4] for f in got])
        self.assertEqual((r.info["tg"], r.info["src"], r.info["opts"], r.info["algid"], r.info["ends"]), ("554", "10560776", "4", "80", "1"))

    def test_reed_solomon_corrects_the_link_control(self):
        """Six of an LDU1's 24 words and four of an LDU2's beyond what their Hamming code corrects: the
        Reed-Solomon codes (24,12) and (24,16) still give the talkgroup and the algorithm; one more and
        they say so instead of making something up."""
        pool = [I.bits_from_hex(h) for h in V.SAMPLE_FRAMES]
        lcw = int.from_bytes(bytes([0, 0, 0, 0]) + (1291).to_bytes(2, "big") + (10550054).to_bytes(3, "big"), "big")
        for hits1, hits2, ok in ((6, 4, True), (7, 5, False)):
            rnd = random.Random(21)
            stream = []
            for n in range(4):
                duid = 0x5 if n % 2 == 0 else 0xA
                dibits, _ = ldu_with_errors(NAC, duid, lcw if duid == 0x5 else 0x84 << 16 | 0x4321, pool, rnd, [0] * 9,
                                            hits1 if duid == 0x5 else hits2)
                stream += dibits
            i = self.decode(D.modulate([0, 1, 2, 3] * 30 + stream + [0] * 60, 19200, clock_error=CLOCK)).info
            if ok:
                self.assertEqual((i["tg"], i["src"], i["algid"], i["keyid"]), ("1291", "10550054", "84", "4321"))
                self.assertEqual((i["lc_ok"], i["lc_bad"], i["es_ok"], i["es_bad"]), ("2", "0", "2", "0"))
            else:
                self.assertEqual((i["lc_ok"], i["es_ok"], i["have"], i["tg"], i["algid"]), ("0", "0", "0", "0", "00"))
                self.assertEqual((i["lc_bad"], i["es_bad"]), ("2", "2"))
            self.assertEqual(i["frames"], "36")

    # ---- the radio's signal
    def test_noisy_signal(self):
        samples, sent = self.call(ldus=8, amplitude=40.0, noise=9.0)
        r = self.decode(samples)
        got = r.recovered()
        self.assertEqual(len(got), 72)
        good = sum(1 for f, b in zip(got, sent) if f[2] == hex88(b))
        self.assertGreaterEqual(good, 60)
        self.assertGreater(sum(f[3] for f in got), 0)                          # and bits were corrected to get there
        self.assertEqual((r.info["tg"], r.info["algid"]), ("2403", "80"))

    def test_inverted_quiet_and_offset(self):
        samples, sent = self.call(ldus=4, polarity=-1, amplitude=15.0, dc=900.0, noise=0.5)
        r = self.decode(samples)
        self.assertEqual([f[2] for f in r.recovered()], [hex88(b) for b in sent])

    def test_a_nominal_clock_is_learned(self):
        """A source whose clock is exact (not the radio's 0.29 % fast one): the symbols of the first frames
        slide, the distance between two syncs gives the period, and from then on every frame is right."""
        samples, sent = self.call(ldus=8, clock_error=0.0)
        r = self.decode(samples)
        got = [f[2] for f in r.recovered()]
        self.assertEqual(got[-45:], [hex88(b) for b in sent][-45:])
        self.assertEqual(r.info["locked"], "1")
        self.assertAlmostEqual(float(r.info["period"]), 4.0, delta=0.002)

    def test_a_lost_ldu_is_bridged(self):
        """Noise over one LDU of a call: nine frames marked lost in its place, the call goes on."""
        rnd = random.Random(4)
        dibits, sent = V.synthetic_call(nac=NAC, talkgroup=101, source=10555100, ldus=5)
        hdu = len(D.build_hdu(NAC, 101))
        hole = hdu + 2 * 864
        dibits[hole:hole + 864] = [rnd.randrange(4) for _ in range(864)]
        r = self.decode(D.modulate([0] * 80 + dibits + [0] * 80, 19200, clock_error=CLOCK))
        kinds = "".join("L" if f[2] is None else "v" for f in r.frames)
        self.assertEqual(kinds, "v" * 18 + "L" * 9 + "v" * 18)
        self.assertEqual([f[2] for f in r.recovered()], [hex88(b) for b in sent[:18] + sent[27:]])
        self.assertEqual((r.info["calls"], r.info["lost"]), ("1", "9"))

    def test_a_long_silence_starts_a_new_call(self):
        rnd = random.Random(8)
        a, sent_a = V.synthetic_call(nac=NAC, talkgroup=101, source=1, ldus=2)
        b, sent_b = V.synthetic_call(nac=NAC, talkgroup=2676, source=2, ldus=2)
        b = b[len(D.build_hdu(NAC, 2676)):]                                     # joined late: no header
        a = a[:len(a) - 216]                                                    # and the first one's end was not heard
        gap = [rnd.randrange(4) for _ in range(5000)]
        r = self.decode(D.modulate([0] * 80 + a + gap + b + [0] * 80, 19200, clock_error=CLOCK))
        self.assertEqual((r.info["calls"], r.info["lost"], r.info["tg"], r.info["src"]), ("2", "0", "2676", "2"))
        self.assertEqual(len(r.recovered()), 36)

    def test_another_systems_frames_are_not_ours(self):
        """Once the NAC is known (the control channel taught it), a voice channel's frames with another NAC
        are a neighbour's: p25vc_host -w runs a control channel through the control decoder first."""
        rnd = random.Random(3)
        cc, _ = D.control_channel(NAC, rnd, frames=12)
        control = os.path.join(self.tmp, "cc.u16")
        with open(control, "wb") as f:
            x = D.modulate(cc, 19200, clock_error=CLOCK)
            f.write(struct.pack("<%dH" % len(x), *[int(v) for v in x]))
        for nac, frames in ((NAC, 36), (0x293, 0)):
            dibits, sent = V.synthetic_call(nac=nac, talkgroup=77, ldus=4)
            path = os.path.join(self.tmp, "v.u16")
            x = D.modulate([0] * 80 + dibits + [0] * 80, 19200, clock_error=CLOCK)
            with open(path, "wb") as f:
                f.write(struct.pack("<%dH" % len(x), *[int(v) for v in x]))
            r = C.run_firmware(self.exe, path, warm=control, tmp=self.tmp)
            self.assertEqual(len(r.recovered()), frames, "NAC %03X" % nac)
            self.assertEqual(r.info["nac"], "137")

    def test_noise_decodes_nothing(self):
        rnd = random.Random(1)
        r = self.decode([2048 + int(rnd.gauss(0, 200)) for _ in range(19200 * 20)])
        self.assertEqual(r.frames, [])
        self.assertEqual((r.info["calls"], r.info["ends"], r.info["have"]), ("0", "0", "0"))

    def test_a_control_channel_is_not_voice(self):
        rnd = random.Random(6)
        cc, _ = D.control_channel(NAC, rnd, frames=20)
        r = self.decode(D.modulate(cc, 19200, clock_error=CLOCK))
        self.assertEqual((r.frames, r.info["calls"], r.info["ends"]), ([], "0", "0"))

    # ---- what a simulcast system does to the signal (and what the decoder does about it)
    def radio_call(self, ldus=8, seed=5, noise=0.0, shape=None, dibits=None, sent=None):
        """A call as the radio's audio path delivers it (RADIO_PATH), outer symbols near +-400 codes.
        shape(samples) -> samples is applied before the 12-bit conversion."""
        rnd = random.Random(seed)
        if dibits is None:
            dibits, sent = V.synthetic_call(nac=NAC, talkgroup=2403, source=10550075, ldus=ldus, seed=seed)
        stream = [rnd.randrange(4) for _ in range(200)] + dibits + [rnd.randrange(4) for _ in range(100)]
        x = radio_path(D.modulate(stream, 19200, seed=seed, amplitude=200.0, dc=0.0, clock_error=CLOCK, quantise=False, cqpsk=True))
        if shape:
            x = shape(x)
        return [2048 + v + (rnd.gauss(0, noise) if noise else 0.0) for v in x], sent

    def right(self, r, sent):
        """Frames handed over as believable that are what was sent."""
        want = set(hex88(b) for b in sent)
        return sum(1 for f in r.recovered() if f[4] and f[2] in want)

    def test_the_stand_in_for_the_radio_reads_clean(self):
        samples, sent = self.radio_call()
        r = self.decode(samples)
        self.assertEqual([f[2] for f in r.recovered()], [hex88(b) for b in sent])
        self.assertLessEqual(sum(f[3] for f in r.recovered()), 4)              # and through the equaliser, not the plain reading
        self.assertEqual((r.info["tg"], r.info["algid"], r.info["lost"], r.info["fill"]), ("2403", "80", "0", "0"))

    def test_the_symbol_clock_is_followed_inside_a_frame(self):
        """The signal arrives up to a sample (a quarter symbol) early and late, three times a second: the
        sync at the head of each 180 ms frame no longer says where its last symbols are. Without the
        follower and the second readings 45 of the 72 frames come out right, and 58 at 0.8 samples."""
        for depth, least in ((0.8, 64), (1.0, 60)):
            samples, sent = self.radio_call(shape=lambda x: delayed(x, depth, 3.0))
            r = self.decode(samples)
            self.assertEqual(len(r.recovered()), 72)
            self.assertGreaterEqual(self.right(r, sent), least, depth)

    def test_a_moving_baseline_is_followed(self):
        """The four levels moving together, by 0.45 and by 0.75 of the distance between two of them, 60 times
        a second (what follows a fade on the real system, there without any regularity). With fixed
        thresholds 52 and 26 of the 72 frames come out right."""
        for codes, least in ((60.0, 66), (100.0, 52)):
            samples, sent = self.radio_call(shape=lambda x: [v + codes * math.sin(2 * math.pi * 60.0 * i / 19200.0) for i, v in enumerate(x)])
            r = self.decode(samples)
            self.assertGreaterEqual(self.right(r, sent), least, codes)

    def lcw(self):
        return int.from_bytes(bytes([0, 0, 4, 0]) + (554).to_bytes(2, "big") + (10560776).to_bytes(3, "big"), "big")

    def call_of(self, ldu_args):
        """HDU, one LDU per entry of ldu_args (keyword arguments of ldu_with_errors), TDU -> (dibits, frames sent)."""
        rnd = random.Random(31)
        pool = [I.bits_from_hex(h) for h in V.SAMPLE_FRAMES]
        stream, sent = D.build_hdu(NAC, 554), []
        for n, kw in enumerate(ldu_args):
            kw = dict(kw)
            frames = [[rnd.getrandbits(1) for _ in range(88)] if k % 2 else pool[k] for k in range(9)]
            dibits, _ = ldu_with_errors(NAC, 0x5 if n % 2 == 0 else 0xA, self.lcw() if n % 2 == 0 else 0x80 << 16, frames, rnd,
                                        kw.pop("flips", [0] * 9), **kw)
            stream += dibits
            sent += frames
        return stream + D.build_frame(NAC, 0x3, [0] * 14), sent

    def test_a_fade_over_the_network_id(self):
        """20 of the 64 bits of an LDU's network ID wrong, in the middle of a call: it is the LDU that must
        come there, and its voice is read (it used to be nine frames lost). With 28 wrong, or at the head of
        the call's first LDU, nothing says so and the frames are lost as before."""
        for flips, lost in (([0, 0, 20, 0, 20, 0], 0), ([0, 0, 28, 0, 0, 0], 9), ([20, 0, 0, 0, 0, 0], None)):
            stream, sent = self.call_of([{"nid_flips": n} for n in flips])
            r = self.decode(D.modulate([0, 1, 2, 3] * 30 + stream + [0] * 60, 19200, clock_error=CLOCK))
            if lost is None:                                  # no LDU before it: the call starts with the second
                self.assertEqual([f[2] for f in r.recovered()], [hex88(b) for b in sent[9:]])
                continue
            self.assertEqual(r.info["lost"], str(lost), flips)
            self.assertEqual([f[2] for f in r.recovered()], [hex88(b) for b in (sent if not lost else sent[:18] + sent[27:])])
            self.assertTrue(all(f[4] for f in r.recovered()))
            self.assertEqual((r.info["tg"], r.info["ends"], r.info["calls"]), ("554", "1", "1"))

    def test_noise_where_an_ldu_should_be_is_not_voice(self):
        """A call that stops without a terminator, noise after it: whatever is read where the next LDUs would
        have been (their network ID is looked at kindly), none of it is handed over as believable."""
        rnd = random.Random(12)
        for seed in range(6):
            dibits, sent = V.synthetic_call(nac=NAC, talkgroup=101, source=10555100, ldus=3, seed=seed)
            dibits = dibits[:len(dibits) - 216] + [rnd.randrange(4) for _ in range(4000)]
            r = self.decode(D.modulate([0] * 80 + dibits, 19200, clock_error=CLOCK, seed=seed))
            believed = [f[2] for f in r.recovered() if f[4]]
            self.assertEqual(believed, [hex88(b) for b in sent], seed)

    def test_the_filler_after_the_last_word_is_silence(self):
        """The last LDU of a call as this system's transmitters send it: speech, then the same 144 bits in
        every frame that is left. They are no code word (15 corrections); the decoder knows them, with a few
        bits wrong too, and hands over silence."""
        self.assertEqual(I.vectors_from_air([b for d in FILLER for b in (d >> 1, d & 1)]), FILLER_VECTORS)
        self.assertGreaterEqual(I.decode_frame([b for d in FILLER for b in (d >> 1, d & 1)]).errors, 10)
        fill = {k: FILLER for k in range(4, 9)}
        stream, sent = self.call_of([{}, {}, {"raw": fill, "flips": [0, 0, 0, 0, 0, 3, 8, 0, 12]}])
        samples, _ = self.radio_call(dibits=stream, sent=sent)
        r = self.decode(samples)
        got = r.recovered()
        self.assertEqual(len(got), 27)
        self.assertEqual([f[2] for f in got[:22]], [hex88(b) for b in sent[:22]])
        self.assertEqual([(f[2], f[3], f[4]) for f in got[22:]], [(SILENCE, 0, True)] * 5)
        self.assertEqual((r.info["fill"], r.info["bad"]), ("5", "0"))
        self.assertLess(max(abs(v) for v in r.pcm[-4 * 160:]), 500)             # the voice decoder is quiet there (speech: thousands)

    def test_noise_is_not_believed_however_often_it_is_read(self):
        """The decoder built to take every voice frame half a frame late (-DP25VC_SKEW=36): each of them is
        then noise with exactly the statistics of the signal, read the eleven ways a frame that fails is
        read. None may come out believable: on a clean call, on a troubled one, and (when they are there) on
        the recordings no more than 3 frames in 1000."""
        exe = os.path.join(self.tmp, "p25vc_skew")
        C.build(exe, ["-DP25VC_SKEW=36"])
        frames = believed = 0
        for kw in ({}, {"noise": 20.0, "shape": lambda x: delayed(x, 0.8, 3.0)}):
            samples, _ = self.radio_call(**kw)
            path = os.path.join(self.tmp, "skew.u16")
            with open(path, "wb") as f:
                f.write(struct.pack("<%dH" % len(samples), *[max(0, min(4095, int(v))) for v in samples]))
            r = C.run_firmware(exe, path, tmp=self.tmp)
            frames += len(r.recovered())
            believed += sum(1 for f in r.recovered() if f[4])
        self.assertGreaterEqual(frames, 120)
        self.assertEqual(believed, 0)
        frames = believed = 0
        for path in voice_recordings():
            r = C.run_firmware(exe, path, tmp=self.tmp)
            frames += len(r.recovered())
            believed += sum(1 for f in r.recovered() if f[4])
        self.assertLessEqual(believed * 1000, frames * 3, (believed, frames))

    # ---- the real thing
    def test_recordings(self):
        """Every recording in captures/voice_raw through the firmware's decoder and through tools/p25voice.py.
        The firmware finds the talkgroup the file is named after and algorithm 0x80, recovers about as many
        frames as the reference, does not discard many more of them, and its sound has the same shape."""
        files = voice_recordings()
        if not files:
            self.skipTest("no recordings in captures/voice_raw (set RADTEL_CAPTURES to the captures folder)")
        try:
            V.Vocoder.library()
        except V.VocoderUnavailable as e:
            self.skipTest("no mbelib for the reference: %s" % e)
        total, rows, named = {}, [C.HEAD], 0
        for path in files:
            x, fs, _ = D.load(path, 19200.0, False)
            fw, ref = C.run_firmware(self.exe, path, tmp=self.tmp), C.run_reference(x, fs)
            c = C.compare(fw, ref)
            name = os.path.basename(path).replace("_voice.u16", "")
            rows.append(C.row(name, len(x) / fs, c, fw))
            for k, v in c.items():
                total[k] = total.get(k, 0) + v
            # what the last call of the file said about itself (a file can end in the header of the next call,
            # which the reference reads more often than the firmware does)
            if int(fw.info["have"]) & 1:
                self.assertEqual(fw.info["tg"], name.split("_tg")[1], name)
                named += 1
            if int(fw.info["have"]) & 4:
                self.assertEqual(fw.info["algid"], "80", name)
            self.assertGreaterEqual(c["fw"], 0.9 * c["ref"], name)
            self.assertGreaterEqual(c["both"], 0.9 * c["ref"], name)
            self.assertGreaterEqual(c["env"], 0.5, name)
        table = "\n".join(rows)
        if os.environ.get("P25VC_TABLE"):
            sys.stderr.write("\n" + table + "\n")
        self.assertGreaterEqual(named, len(files) - 2, table)
        self.assertGreaterEqual(total["fw"], total["ref"], table)
        self.assertLessEqual(total["fw_bad"] / float(total["fw"]), total["ref_bad"] / float(total["ref"]) + 0.03, table)
        self.assertGreaterEqual(total["same"], 0.8 * total["both"], table)
        self.assertGreaterEqual(total["env"] / len(files), 0.85, table)

    def test_recordings_bad_frames(self):
        """The 17 calls recorded off a simulcast system (2224 voice frames on the air), totals. Before the
        clock and the baseline were followed, frames read a second time, lost network IDs expected and the
        filler known: 2125 frames found, 294 of them not believable (13.8 %), 99 lost with their LDU. Now 2179,
        176 (8.1 %) and 45: what is still bad is 5 to 20 ms of closed eye at a time, which no reading opens."""
        files = voice_recordings()
        if len(files) < 17:
            self.skipTest("no recordings in captures/voice_raw (set RADTEL_CAPTURES to the captures folder)")
        t = {"frames": 0, "bad": 0, "lost": 0, "fill": 0, "lc_ok": 0, "lc_bad": 0, "es_ok": 0, "es_bad": 0}
        for path in files[:17]:
            info = C.run_firmware(self.exe, path, tmp=self.tmp).info
            for k in t:
                t[k] += int(info[k])
        self.assertGreaterEqual(t["frames"], 2160, t)
        self.assertLessEqual(t["bad"], 195, t)
        self.assertLessEqual(t["lost"], 54, t)
        self.assertGreaterEqual(t["fill"], 24, t)
        self.assertGreaterEqual(t["lc_ok"] + t["es_ok"], 218, t)
        self.assertLessEqual(t["lc_bad"] + t["es_bad"], 17, t)


if __name__ == "__main__":
    unittest.main()
