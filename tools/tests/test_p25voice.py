# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Unit tests for tools/p25_imbe.py and tools/p25voice.py (standard library only; the vocoder tests need cc).

    python -m unittest discover -s tools/tests          (from the repository root)
"""
import os
import random
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import p25_tables as T                                        # noqa: E402
import p25_imbe as I                                          # noqa: E402
import p25dec as D                                            # noqa: E402
import p25voice as V                                          # noqa: E402

try:
    V.Vocoder.library()
    HAVE_VOCODER = True
except V.VocoderUnavailable:
    HAVE_VOCODER = False

# The 1568 bits after the NID (status symbols removed) of an LDU1 received error-free in the public
# recording P25-C4FM-VC_IF.wav (Signal Identification Wiki; complex baseband, FM-demodulated and framed
# by p25dec), at 2.30 s. Its nine voice frames are p25voice.SAMPLE_FRAMES. This is the tie between the
# tables in p25_imbe and a transmitter this project did not write: with any table wrong the frames below
# do not come out with zero corrections.
REAL_LDU_BITS = (
    "5A4415A6B070EAD72E9A2DC88F33AAAD48F15AA3B1140FC427B4C7862DFAE70C6EFD2FE70000000000548DAAF24F81AE78BB"
    "310A0361D9AD89C550000000001CF490F3413CD559E0783EA69CCAF127877D6A000000001C1B0896C76D366E884AE115C448"
    "8B513A43BDB797552ADE11AA21A86FB821D599A9139871A6BA89DBA2A141C2D2BA795EECF9AC8BBF02FDE5B90B49BEEA1D9C"
    "F84CBEC08D697111B11F7C2735EA2EE4251B71097D642BA3AA42AA4249337A0218613B165977E7526C6E9FC19A49")


def real_ldu_bits():
    v = int(REAL_LDU_BITS, 16)
    return [0] * 112 + [v >> (1567 - i) & 1 for i in range(1568)]


def flip_in_vector(air, vector, count, rnd):
    """Flip `count` different bits of one code vector in the frame as sent."""
    where = [p for p, (v, _) in enumerate(I.AIR_TO_VECTOR) if v == vector]
    for p in rnd.sample(where, count):
        air[p] ^= 1


class Tables(unittest.TestCase):
    def test_cross_checks(self):
        for name, ok, detail in I.verify():
            self.assertTrue(ok, "%s %s" % (name, detail))

    def test_voice_frame_positions(self):
        # DSD p25p1_ldu1.c: IMBE 1, IMBE 2, then four hex words after each of IMBE 2..7, LSD after IMBE 8
        self.assertEqual(I.VOICE_STARTS, [112, 256, 440, 624, 808, 992, 1176, 1360, 1536])
        used = set()
        for s in I.VOICE_STARTS:
            used |= set(range(s, s + 144))
        for s in T.LDU_LC_STARTS:
            self.assertFalse(used & set(range(s, s + 40)))
        self.assertFalse(used & set(range(T.LDU_LSD_START, T.LDU_LSD_START + 32)))
        self.assertEqual(len(used) + 6 * 40 + 32 + 112, T.LDU_BITS)

    def test_pn_sequence(self):
        # mbelib mbe_demodulateImbe7200x4400Data, by hand for u0 = 0: pr = 0, 13849, 37194, ...
        pr, bits = 0, []
        for _ in range(114):
            pr = (173 * pr + 13849) % 65536
            bits.append(pr // 32768)
        masks = I.pn_masks(0)
        got = []
        for m, n in zip(masks, I.VECTOR_BITS[1:7]):
            got += [m >> (n - 1 - i) & 1 for i in range(n)]
        self.assertEqual(got, bits)
        self.assertNotEqual(I.pn_masks(0), I.pn_masks(1))


class FEC(unittest.TestCase):
    def frames(self):
        rnd = random.Random(2)
        return [I.bits_from_hex(h) for h in V.SAMPLE_FRAMES] + [[rnd.getrandbits(1) for _ in range(88)] for _ in range(30)]

    def test_round_trip_clean(self):
        for bits in self.frames():
            air = I.encode_frame(bits)
            self.assertEqual(len(air), 144)
            f = I.decode_frame(air)
            self.assertEqual((f.bits, f.errors, f.data_errors), (bits, 0, 0))
            self.assertEqual(I.bits_from_hex(I.bits_to_hex(bits)), bits)

    def test_round_trip_with_the_most_errors_each_code_corrects(self):
        rnd = random.Random(3)
        for bits in self.frames():
            air = I.encode_frame(bits)
            for v in range(4):
                flip_in_vector(air, v, 3, rnd)                # Golay(23,12) corrects 3
            for v in (4, 5, 6):
                flip_in_vector(air, v, 1, rnd)                # Hamming(15,11) corrects 1
            f = I.decode_frame(air)
            self.assertEqual(f.bits, bits)
            self.assertEqual((f.errors, f.e0, f.per_vector), (15, 3, [3, 3, 3, 3, 1, 1, 1]))

    def test_random_error_patterns(self):
        rnd = random.Random(4)
        for bits in self.frames():
            air = I.encode_frame(bits)
            want = []
            for v in range(7):
                k = rnd.randrange(4) if v < 4 else rnd.randrange(2)
                flip_in_vector(air, v, k, rnd)
                want.append(k)
            f = I.decode_frame(air)
            self.assertEqual((f.bits, f.per_vector), (bits, want))

    def test_unprotected_bits_pass_through(self):
        bits = I.bits_from_hex(V.SAMPLE_FRAMES[0])
        air = I.encode_frame(bits)
        flip_in_vector(air, 7, 1, random.Random(5))
        f = I.decode_frame(air)
        self.assertEqual(f.errors, 0)
        self.assertEqual(f.bits[:81], bits[:81])
        self.assertEqual(sum(a != b for a, b in zip(f.bits[81:], bits[81:])), 1)

    def test_a_wrong_first_word_is_noticed_by_the_others(self):
        # four errors in c0 are beyond Golay: u0 comes out wrong, the scrambling sequence with it, and the
        # six words it covers then need many corrections. That is what makes the frame recognisably bad.
        rnd = random.Random(6)
        totals = []
        for bits in self.frames():
            air = I.encode_frame(bits)
            flip_in_vector(air, 0, 4, rnd)
            f = I.decode_frame(air)
            self.assertNotEqual(f.bits[:12], bits[:12])
            totals.append(f.errors)
        self.assertGreaterEqual(sorted(totals)[len(totals) // 10], 10)

    def test_real_ldu(self):
        ldu = real_ldu_bits()
        for k in range(9):
            f = I.decode_frame(I.ldu_voice_bits(ldu, k))
            self.assertEqual((I.bits_to_hex(f.bits), f.errors), (V.SAMPLE_FRAMES[k], 0))
            self.assertLessEqual(I.pitch_b0(f.bits), 207)        # every one a valid pitch

    def test_real_ldu_decoded_wrongly_fails(self):
        ldu = real_ldu_bits()
        for kw in ({"descramble": False}, {"order": list(range(144))}):
            errs = [I.decode_frame(I.ldu_voice_bits(ldu, k), **kw).errors for k in range(9)]
            self.assertGreaterEqual(min(errs), 8, kw)
        shifted = [I.decode_frame(ldu[s + 2:s + 146]).errors for s in I.VOICE_STARTS[:8]]
        self.assertGreaterEqual(min(shifted), 8)

    def test_real_ldu_link_control_sits_between_the_voice_frames(self):
        # the same bits, read by p25dec's own layout: the link control decodes (talkgroup 1, source 1)
        ldu = real_ldu_bits()
        hexbits = []
        for start in T.LDU_LC_STARTS:
            for i in range(4):
                w = 0
                for b in ldu[start + 10 * i:start + 10 * i + 10]:
                    w = w << 1 | b
                hexbits.append(T.hamming1063_decode(w)[0])
        word, fixed = T.rs_decode(hexbits, 12)
        self.assertEqual(fixed, 0)
        lc = D.decode_lcw(D.hexbits_to_bytes(word[:12]))
        self.assertEqual((lc["talkgroup"], lc["source"]), (1, 1))

    @unittest.skipUnless(HAVE_VOCODER, "no C compiler / vocoder library")
    def test_agrees_with_mbelib(self):
        voc = V.Vocoder()
        rnd = random.Random(7)
        for bits in self.frames():
            air = I.encode_frame(bits)
            got, errs2, e0 = voc.mbelib_fec(I.vectors_from_air(air))
            self.assertEqual((got, errs2), (bits, 0))
            for v in range(4):                                # Golay errors: both implementations correct them
                flip_in_vector(air, v, rnd.randrange(4), rnd)
            got, errs2, e0 = voc.mbelib_fec(I.vectors_from_air(air))
            f = I.decode_frame(air)
            self.assertEqual(got, bits)
            self.assertEqual(f.bits, bits)
            self.assertEqual(errs2, f.data_errors)            # mbelib counts corrected information bits only


def clean_call(fs=19200.0, ldus=4, algid=V.ALGID_CLEAR, noise=6.0, **kw):
    dibits, sent = V.synthetic_call(ldus=ldus, algid=algid)
    return D.modulate(dibits, fs, noise=noise, skip_symbols=-40.0, **kw), sent


def run_stream(x, fs=19200.0, chunk=None, **kw):
    vs = V.VoiceStream(fs, **kw)
    events = []
    if chunk is None:
        events += vs.feed(x)
    else:
        for i in range(0, len(x), chunk):
            events += vs.feed(x[i:i + chunk])
    events += vs.finish()
    return vs, events


def signature(events):
    return [(ev.kind, ev.call.number, ev.sample, ev.pcm, [None if f is None else f.bits for f in ev.frames]) for ev in events]


class Extraction(unittest.TestCase):
    def test_synthetic_ldu_through_the_modulator(self):
        frames = [I.bits_from_hex(h) for h in V.SAMPLE_FRAMES]
        lcw = bytes([0, 0, 0, 0]) + (11825).to_bytes(2, "big") + (1234567).to_bytes(3, "big")
        dibits = V.build_voice_ldu(0x293, 0x5, int.from_bytes(lcw, "big"), frames)
        self.assertEqual(len(dibits), V.LDU_SYMBOLS)
        dibits += V.build_voice_ldu(0x293, 0xA, 0x80 << 16, frames[::-1])
        x = D.modulate(dibits, 48000.0, noise=5.0, clock_error=0.003, skip_symbols=-5.0)
        r = D.analyse(x, 48000.0, "ldu")
        got = [fr for fr in r["frames"] if fr.conf == "good"]
        self.assertEqual([fr.nid["duid"] for fr in got], [0x5, 0xA])
        dec = V.VoiceDecoder(V.NullVocoder())
        self.assertEqual([f.bits for f in dec.extract(got[0])], frames)
        self.assertEqual([f.bits for f in dec.extract(got[1])], frames[::-1])
        self.assertTrue(all(f.errors == 0 for fr in got for f in dec.extract(fr)))
        self.assertEqual((got[0].voice["lc"]["talkgroup"], got[1].voice["algid"]), (11825, 0x80))

    def test_noisy_ldu_is_corrected_and_counted(self):
        frames = [I.bits_from_hex(h) for h in V.SAMPLE_FRAMES]
        dibits = V.build_voice_ldu(0x293, 0x5, 0, frames) + V.build_voice_ldu(0x293, 0xA, 0x80 << 16, frames)
        x = D.modulate(dibits, 48000.0, noise=0.21 * 200 * (48000.0 / 4800) ** 0.5, skip_symbols=-5.0, seed=9)
        r = D.analyse(x, 48000.0, "noisy")
        dec = V.VoiceDecoder(V.NullVocoder())
        out = [f for fr in r["frames"] if fr.conf == "good" and fr.nid["duid"] in (5, 10) for f in dec.extract(fr)]
        self.assertEqual(len(out), 18)
        self.assertGreater(sum(f.errors for f in out), 0)     # the noise did flip bits ...
        good = [f for f in out if f.errors < 10]
        self.assertGreaterEqual(len(good), 15)
        # ... and where no Golay word was at its limit of 3, the 48 bits Golay protects are exact. (The
        # other 40 are weaker by design: Hamming mis-corrects two errors, and u7 has no protection.)
        sure = [f for f in good if max(f.per_vector[:4]) <= 2]
        self.assertGreaterEqual(len(sure), 12)
        self.assertTrue(all(any(f.bits[:48] == w[:48] for w in frames) for f in sure))


class Stream(unittest.TestCase):
    def test_chunked_feed_equals_whole(self):
        x, sent = clean_call(clock_error=0.003)
        whole_vs, whole = run_stream(x)
        self.assertEqual([f.bits for ev in whole for f in ev.frames], sent)
        self.assertEqual([ev.kind for ev in whole].count("audio"), 4)
        self.assertEqual(sum(len(ev.pcm) for ev in whole), 2 * 160 * len(sent))
        for chunk in (1, 777, 1920, 5000):
            vs, ev = run_stream(x, chunk=chunk)
            self.assertEqual(signature(ev), signature(whole), "chunks of %d" % chunk)
        call = whole_vs.calls[0]
        self.assertEqual((call.nac, call.talkgroup, call.source, call.algid, call.hdu, call.ldu1, call.ldu2, call.ended),
                         (0x293, 11825, 1234567, 0x80, True, 2, 2, "TDULC"))
        self.assertEqual((call.frames, call.fec_errors, call.lost, call.withheld), (36, 0, 0, 0))

    def test_24k_and_48k(self):
        for fs in (24000.0, 48000.0):
            x, sent = clean_call(fs=fs, ldus=2)
            vs, ev = run_stream(x, fs=fs, chunk=4000)
            self.assertEqual([f.bits for e in ev for f in e.frames], sent)

    def test_encrypted_call_is_reported_not_played(self):
        x, sent = clean_call(algid=0x84)
        vs, ev = run_stream(x, chunk=3000)
        call = vs.calls[0]
        self.assertEqual((call.algid, call.keyid, call.encrypted), (0x84, 0x1234, True))
        self.assertEqual(sum(len(e.pcm) for e in ev), 0)
        self.assertEqual((call.withheld, call.played), (len(sent), 0))
        self.assertEqual([e.kind for e in ev].count("encrypted"), 4)
        self.assertIn("ENCRYPTED", call.report())

    def late_entry(self, algid, ldus=3):
        """The stream without its HDU: the first thing heard is an LDU1."""
        dibits, sent = V.synthetic_call(ldus=ldus, algid=algid)
        hdu = len(D.build_hdu(0x293, 11825))
        return D.modulate(dibits[hdu:], 19200.0, noise=6.0, skip_symbols=-40.0), sent

    def test_late_entry_waits_for_the_encryption_sync(self):
        x, sent = self.late_entry(V.ALGID_CLEAR)
        vs, ev = run_stream(x, chunk=2000)
        kinds = [e.kind for e in ev]
        # the LDU1 is held until the LDU2 says "clear"; then both are played, in order
        self.assertEqual(kinds.index("audio"), max(i for i, e in enumerate(ev) if e.kind == "call_update") + 1)
        self.assertEqual([f.bits for e in ev for f in e.frames], sent)
        self.assertEqual(vs.calls[0].withheld, 0)
        x, sent = self.late_entry(0xAA)
        vs, ev = run_stream(x, chunk=2000)
        self.assertEqual(sum(len(e.pcm) for e in ev), 0)
        self.assertEqual(vs.calls[0].withheld, len(sent))

    def test_unknown_encryption_is_withheld(self):
        x, sent = self.late_entry(V.ALGID_CLEAR, ldus=1)      # one LDU1, then the call ends: nothing says "clear"
        vs, ev = run_stream(x)
        self.assertEqual(sum(len(e.pcm) for e in ev), 0)
        self.assertEqual((vs.calls[0].withheld, vs.calls[0].encrypted), (9, None))
        vs, ev = run_stream(x, play_unknown=True)
        self.assertEqual(sum(len(e.pcm) for e in ev), 2 * 160 * 9)

    def test_a_lost_ldu_is_bridged(self):
        dibits, sent = V.synthetic_call(ldus=5)
        x = D.modulate(dibits, 19200.0, noise=6.0, skip_symbols=-40.0)
        hdu = len(D.build_hdu(0x293, 11825))
        a = int((40 + hdu + 2 * 864 - 10) * 4)                # the third LDU, sync and all, replaced by noise
        b = int((40 + hdu + 3 * 864 - 10) * 4)
        rnd = random.Random(1)
        x[a:b] = [2000.0 + rnd.gauss(0, 150) for _ in range(b - a)]
        vs, ev = run_stream(x, chunk=2500)
        call = vs.calls[0]
        self.assertEqual(len(vs.calls), 1)
        self.assertEqual((call.frames, call.lost), (36, 9))
        self.assertEqual(sum(len(e.pcm) for e in ev), 2 * 160 * 45)       # the hole is filled: the timeline is kept
        if HAVE_VOCODER:
            self.assertEqual((call.repeated, call.muted, call.played), (3, 6, 36))    # mbelib: three repeats, then mute

    def test_partial_ldu_and_frames_before_the_first_sync(self):
        # a capture too short for an LDU, starting inside one (what the radio's 128 ms captures are)
        dibits, sent = V.synthetic_call(ldus=4)
        hdu = len(D.build_hdu(0x293, 11825))
        skip = hdu + 864 - 250                                # 250 symbols before the second LDU's sync
        x = D.modulate(dibits, 48000.0, n=6144, noise=5.0, skip_symbols=float(skip))
        vs, ev = run_stream(x, fs=48000.0, partial=True, play_unknown=True)
        got = [f.bits for e in ev for f in e.frames if f is not None]
        self.assertGreaterEqual(len(got), 5)
        self.assertTrue(all(g in sent for g in got))
        self.assertGreaterEqual(vs.stats["voice frames before the first sync"], 2)
        live_vs, live = run_stream(x, fs=48000.0)             # the live path only takes whole LDUs
        self.assertEqual(sum(len(e.pcm) for e in live), 0)

    def test_reset_and_time_since_voice(self):
        x, sent = clean_call(ldus=2)
        vs = V.VoiceStream(19200.0)
        self.assertIsNone(vs.since_voice())
        ev = vs.feed(x[:len(x) * 2 // 3])
        self.assertTrue(any(e.kind == "audio" for e in ev))
        self.assertLess(vs.since_voice(), 0.3)
        ev = vs.reset()                                       # retuned in the middle of the call
        self.assertEqual([e.kind for e in ev], ["call_end"])
        self.assertEqual(vs.buf, [])
        vs.feed([2000.0] * 9600)
        self.assertGreater(vs.since_voice(), 0.5)
        ev = vs.feed(x) + vs.finish()                         # and the next channel decodes from scratch
        self.assertEqual([f.bits for e in ev for f in e.frames], sent)

    def test_noise_gives_no_call(self):
        rnd = random.Random(8)
        vs, ev = run_stream([2000.0 + rnd.gauss(0, 200) for _ in range(19200)], chunk=1000)
        self.assertEqual((vs.calls, ev), ([], []))


@unittest.skipUnless(HAVE_VOCODER, "no C compiler / vocoder library")
class Vocoder(unittest.TestCase):
    def test_frames_in_samples_out(self):
        voc = V.Vocoder()
        self.assertTrue(voc.version())
        pcm = b""
        for h in V.SAMPLE_FRAMES * 3:
            data, st = voc.decode(I.bits_from_hex(h))
            self.assertEqual((len(data), st), (320, ""))
            pcm += data
        m = V.speech_metrics(pcm)
        self.assertGreater(m["rms"], 300)
        voc.reset()
        again = b"".join(voc.decode(I.bits_from_hex(h))[0] for h in V.SAMPLE_FRAMES * 3)
        self.assertEqual(again, pcm)                          # repeatable

    def test_repeat_then_mute(self):
        voc = V.Vocoder()
        for h in V.SAMPLE_FRAMES:
            voc.decode(I.bits_from_hex(h))
        status = [voc.decode(None)[1] for _ in range(5)]
        self.assertEqual(status, ["R", "R", "R", "M", "M"])
        data, st = voc.decode(None)
        self.assertEqual((data, st), (bytes(320), "M"))
        self.assertEqual(voc.decode(I.bits_from_hex(V.SAMPLE_FRAMES[0]), 6)[1], "M")   # too many errors: not used
        self.assertEqual(voc.decode(I.bits_from_hex(V.SAMPLE_FRAMES[0]), 5)[1], "")

    def test_concealment_rules(self):
        dec = V.VoiceDecoder(V.NullVocoder())
        ok = I.VoiceFrame([0] * 88, None, [1, 1, 0, 0, 1, 0, 0], 2)
        noisy = I.VoiceFrame([0] * 88, None, [3, 3, 3, 1, 1, 0, 0], 4)
        self.assertEqual(dec._errs2(ok), 2)
        self.assertGreater(dec._errs2(noisy), 5)              # 11 corrections: noise, whatever mbelib's count says
        self.assertEqual(V.VoiceDecoder(V.NullVocoder(), conceal="mbelib")._errs2(noisy), 4)
        self.assertGreater(V.VoiceDecoder(V.NullVocoder(), conceal="standard")._errs2(
            I.VoiceFrame([0] * 88, None, [2, 0, 0, 0, 0, 0, 0], 1)), 5)


class Metrics(unittest.TestCase):
    def test_pitch_parameter_statistics(self):
        rnd = random.Random(1)
        speech = V.parameter_metrics([100 + int(10 * (i % 7)) // 7 for i in range(200)])
        noise = V.parameter_metrics([rnd.randrange(256) for _ in range(2000)])
        self.assertEqual(speech["valid"], 1.0)
        self.assertLess(speech["b0_step"], 5)
        self.assertLess(noise["valid"], 0.9)
        self.assertGreater(noise["b0_step"], 40)

    def test_speech_measures_tell_noise_from_a_pitched_sound(self):
        import math
        import struct
        rnd = random.Random(2)
        noise = struct.pack("<16000h", *[int(rnd.gauss(0, 3000)) for _ in range(16000)])
        # a 120 Hz pulse train with a syllable-rate (4 Hz) envelope
        buzz = struct.pack("<16000h", *[int(6000 * (0.5 + 0.5 * math.sin(2 * math.pi * 4 * i / 8000.0))
                                            * sum(math.sin(2 * math.pi * 120 * h * i / 8000.0) / h for h in range(1, 9)))
                                        for i in range(16000)])
        mn, mb = V.speech_metrics(noise), V.speech_metrics(buzz)
        self.assertGreater(mn["flatness"], 0.7)
        self.assertLess(mb["flatness"], 0.2)
        self.assertLess(mn.get("voiced", 0), 0.1)
        self.assertGreater(mb["voiced"], 0.8)
        self.assertAlmostEqual(mb["pitch_hz"], 120, delta=4)
        self.assertGreater(mb["syllabic"], 0.8)
        self.assertGreater(mb["below_1k"], 0.9)


if __name__ == "__main__":
    unittest.main()
