# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Tests of imbe_conceal() (core/imbe/imbe_dec.c): voice frames that cannot be used, made from the frames
around them, as core/trunkrx.c plays a stored call.

    python -m unittest discover -s tools/tests          (from the repository root; needs a C compiler)

tools/tests/conceal_host.c plays a file of stored frames the way trunkrx.c's pump() does, either repeating
as the IMBE standard does ("repeat") or with look-ahead ("look"). The first class works on the 5 s of real
speech in core/imbe/imbe_vec.c with frames taken out; the second, when the recordings are there (captures/,
not in git; or RADTEL_CAPTURES), is tools/conceal_eval.py: real speech with the real losses of two sites,
each way of filling the gaps held against the sound of the frames that were removed. Its figures are printed.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
import zlib

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(HERE, ".."))
import conceal_eval as E                                      # noqa: E402
import smooth_eval                                            # noqa: E402

CAPTURES = [os.path.join(ROOT, "captures"), os.environ.get("RADTEL_CAPTURES", "")]
BAD, LOST, FIRST = 8, 0x40, 0x80
HOST_CRC = 0x7978b4b5                                         # test_imbe.py: the built-in frames through imbe_decode()


# Real speech for the comparisons that need it (look-ahead against repeating): frames of a real call, kept
# outside the published tree (other people's speech). Without it those comparisons are skipped; everything
# else runs on the built-in frames, which are synthetic (tools/mkimbevec.py synth).
REAL = os.path.join(ROOT, "reference", "imbe_vec_real.c")


def builtin_frames(path=os.path.join(ROOT, "core", "imbe", "imbe_vec.c")):
    """core/imbe/imbe_vec.c (or another file in its format): [(11 bytes, error figure)]"""
    with open(path) as f:
        text = f.read()
    rows = re.findall(r"\{((?:\s*0x[0-9a-f]{2},?){12})\s*\}", text)
    out = [bytes(int(v, 16) for v in re.findall(r"0x([0-9a-f]{2})", r)) for r in rows]
    return [(b[:11], b[11]) for b in out]


@unittest.skipUnless(shutil.which(E.CC), "no C compiler")
class Conceal(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="conceal_")
        cls.ch = E.build(cls.tmp)[1]
        cls.builtin = builtin_frames()
        cls.real = os.path.exists(REAL)
        # the longest stretch of the speech with nothing wrong
        best, cur = [], []
        for bits, errs in (builtin_frames(REAL) if cls.real else cls.builtin) + [(None, 9)]:
            if errs <= 2:
                cur.append(bits)
            else:
                best, cur = max(best, cur, key=len), []
        cls.speech = best
        assert len(best) >= 60, len(best)
        cls.truth = cls.play_frames("repeat", [(b, 0) for b in best])

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    @classmethod
    def play_frames(cls, mode, frames, flat=True):
        """frames: [(11 bytes, flags)] -> (pcm as int array, rows [(input frame or None for a pause, how, w0, L)])"""
        path, out = os.path.join(cls.tmp, "t.q"), os.path.join(cls.tmp, "t.pcm")
        with open(path, "wb") as f:
            for i, (bits, flags) in enumerate(frames):
                f.write(bits + bytes([flags | (FIRST if i == 0 else 0)]))
        text = subprocess.run([cls.ch, mode, "-o", out, path] + (["-flat"] if flat else []), check=True, capture_output=True, text=True).stdout
        rows = []
        for line in text.splitlines():
            p = line.split()
            rows.append((None, 2, 0.0, 0) if p[0] == "G" else (int(p[1]), int(p[2]), float(p[3]), int(p[4])))
        pcm = np.fromfile(out, dtype="<i2").astype(np.int64)
        assert len(pcm) == 160 * len(rows)
        return pcm, rows

    def with_gaps(self, gaps, flags=BAD):
        """The speech with the frames of `gaps` [(first, length)] made unusable."""
        frames = [(b, 0) for b in self.speech]
        for first, length in gaps:
            for i in range(first, first + length):
                frames[i] = (frames[i][0], flags)
        return frames

    @staticmethod
    def env(pcm):
        return np.sqrt(np.mean(pcm.reshape(-1, 160).astype(float) ** 2, axis=1))

    def lsd(self, pcm, frames):
        n = len(pcm) // 160
        d = np.sqrt(np.mean((E.band_levels(self.truth[0].astype(float), n) - E.band_levels(pcm.astype(float), n)) ** 2, axis=1))
        return float(d[list(frames)].mean())

    def steady(self, length):
        """A place in the speech for a gap of `length` frames with loud speech on both sides and nearly the
        same pitch before and after: where look-ahead should glide."""
        env, rows = self.env(self.truth[0]), self.truth[1]
        for at in range(8, len(self.speech) - length - 8):
            a, b = rows[at - 1], rows[at + length]
            if env[at - 1] > 800 and env[at + length] > 800 and env[at:at + length].min() > 800 \
                    and 0.03 < abs(np.log2(b[2] / a[2])) < 0.2:
                return at
        self.fail("no such place")

    def loud(self, length):
        """A place for a gap of `length` frames with loud speech before it and speech after it."""
        env = self.env(self.truth[0])
        for at in range(8, len(self.speech) - length - 8):
            if env[at - 1] > 800 and env[at + length] > 300 and env[at + length + 1] > 300:
                return at
        self.fail("no such place")

    # ---- nothing wrong: nothing changes
    def test_frames_that_can_be_used_decode_as_before(self):
        """imbe_decode() is what it was (the checksum test_imbe.py knows, its repeats and mutes included),
        and a call without a bad frame sounds the same, sample for sample, with look-ahead."""
        pcm, rows = self.play_frames("repeat", [(b, min(e, 8)) for b, e in self.builtin])
        self.assertEqual(zlib.crc32(pcm.astype("<i2").tobytes()), HOST_CRC)
        self.assertEqual([r[1] for r in rows].count(1), 8)
        self.assertEqual([r[1] for r in rows].count(2), 2)
        look, rows = self.play_frames("look", [(b, 0) for b in self.speech])
        self.assertTrue(np.array_equal(look, self.truth[0]))
        self.assertEqual({r[1] for r in rows}, {0})

    # ---- gaps between two frames
    def test_a_gap_of_one(self):
        at = self.steady(1)
        frames = self.with_gaps([(at, 1)])
        rep, _ = self.play_frames("repeat", frames)
        look, rows = self.play_frames("look", frames)
        t = self.truth[1]
        self.assertTrue(np.array_equal(look[:160 * at], self.truth[0][:160 * at]))       # nothing is heard before the gap
        self.assertFalse(np.array_equal(look[160 * at:160 * (at + 1)], rep[160 * at:160 * (at + 1)]))
        self.assertEqual([r[1] for r in rows[at - 1:at + 2]], [0, 1, 0])
        # the pitch lies between its neighbours' (the geometric mean), where repeating stays on the first
        self.assertAlmostEqual(rows[at][2], (t[at - 1][2] * t[at + 1][2]) ** 0.5, delta=1e-4)
        self.assertEqual(rows[at + 1][2:], t[at + 1][2:])                                 # the next frame's own pitch
        # nearer to the truth than the repeat, in the gap and after it: a question for real speech only
        if not self.real:
            self.skipTest("look-ahead against repeating needs real speech (%s, not published)" % os.path.relpath(REAL, ROOT))
        self.assertLess(self.lsd(look, range(at, at + 3)), self.lsd(rep, range(at, at + 3)))
        print("\n  conceal: one frame missing in steady speech: log-spectral distance to the truth over it and the two after "
              "%.2f dB (repeated: %.2f dB)" % (self.lsd(look, range(at, at + 3)), self.lsd(rep, range(at, at + 3))))

    def test_a_gap_of_three(self):
        at = self.steady(3)
        frames = self.with_gaps([(at, 3)])
        rep, _ = self.play_frames("repeat", frames)
        look, rows = self.play_frames("look", frames)
        t = self.truth[1]
        self.assertEqual([r[1] for r in rows[at - 1:at + 4]], [0, 1, 1, 1, 0])
        w = [t[at - 1][2]] + [rows[i][2] for i in range(at, at + 3)] + [t[at + 3][2]]
        steps = np.diff(np.log2(w))
        self.assertTrue(np.all(steps > 0) or np.all(steps < 0), w)                        # a glide from one to the other
        self.assertLess(np.ptp(steps), 1e-4, w)                                           # in equal steps
        if not self.real:
            self.skipTest("look-ahead against repeating needs real speech (%s, not published)" % os.path.relpath(REAL, ROOT))
        self.assertLess(self.lsd(look, range(at, at + 5)), self.lsd(rep, range(at, at + 5)))
        # the loudness stays between its neighbours' (repeating holds the first one's)
        e, et = self.env(look), self.env(self.truth[0])
        lo, hi = min(et[at - 1], et[at + 3]), max(et[at - 1], et[at + 3])
        self.assertTrue(np.all(e[at:at + 3] > 0.5 * lo) and np.all(e[at:at + 3] < 2 * hi), (e[at - 1:at + 4], et[at - 1:at + 4]))

    def test_a_pitch_jump_is_not_glided_over(self):
        """Where the pitch before and after a gap differ by more than a quarter, the gap takes the first
        pitch, then the second: never one in between."""
        t = self.truth[1]
        env = self.env(self.truth[0])
        found = 0
        for at in range(8, len(self.speech) - 12):
            a, b = t[at - 1][2], t[at + 2][2]
            if abs(np.log2(b / a)) > 0.4 and env[at - 1] > 300 and env[at + 2] > 300:
                _, rows = self.play_frames("look", self.with_gaps([(at, 2)]))
                for i in (at, at + 1):
                    self.assertTrue(min(abs(rows[i][2] - a), abs(rows[i][2] - b)) < 1e-6, (a, rows[i][2], b))
                found += 1
                if found == 5:
                    break
        self.assertGreater(found, 0)

    def test_six_frames_are_bridged_and_seven_are_not(self):
        at = self.loud(7)
        _, rows = self.play_frames("look", self.with_gaps([(at, 6)]))
        self.assertEqual([r[1] for r in rows[at:at + 7]], [1] * 6 + [0])
        look, rows = self.play_frames("look", self.with_gaps([(at, 7)]))
        e = self.env(look)
        # the frame before fades (the frame after is in reach from the second frame on, but too far to
        # draw a line to), and the last two frames lead in to the frame after the gap
        self.assertEqual([r[1] for r in rows[at:at + 8]], [1] * 7 + [0])
        self.assertEqual([r[2] for r in rows[at:at + 5]], [self.truth[1][at - 1][2]] * 5)
        self.assertEqual([r[2] for r in rows[at + 5:at + 7]], [self.truth[1][at + 7][2]] * 2)
        self.assertTrue(np.all(np.diff(e[at:at + 5]) < 0), e[at - 1:at + 8])

    def test_a_long_gap_fades_out_and_in(self):
        at, length = self.loud(14), 14
        frames = self.with_gaps([(at, length)])
        look, rows = self.play_frames("look", frames)
        rep, rep_rows = self.play_frames("repeat", frames)
        e = self.env(look)
        how = [r[1] for r in rows[at:at + length + 1]]
        self.assertEqual(how, [1] * 7 + [2] * 5 + [1, 1, 0])                              # fading, silence, leading in, speech
        self.assertEqual([r[1] for r in rep_rows[at:at + length + 1]], [1, 1, 1] + [2] + [1, 1, 1] + [2] + [1, 1, 1] + [2] + [1, 1, 0])
        self.assertTrue(np.all(np.diff(e[at:at + 7]) < 0), e[at:at + 7])                  # down all the way
        self.assertLess(e[at + 6], 0.05 * e[at])
        self.assertEqual(int(np.abs(look[160 * (at + 7):160 * (at + 12)]).max()), 0)
        self.assertTrue(0 < e[at + 12] < e[at + 13], e[at + 12:at + 15])                  # and up
        self.assertEqual(rows[at + 13][2:], self.truth[1][at + 14][2:])                   # on the next frame's pitch
        # the repeat's largest step in level is its cut from full level to silence: 40 dB and more
        step = np.abs(np.diff(20 * np.log10(e[at - 1:at + 9] + 30)))
        rep_step = np.abs(np.diff(20 * np.log10(self.env(rep)[at - 1:at + 9] + 30)))
        self.assertLess(step.max(), 0.6 * rep_step.max(), (step, rep_step))

    # ---- one neighbour only
    def test_a_gap_at_the_start(self):
        frames = self.with_gaps([(0, 2)])
        look, rows = self.play_frames("look", frames)
        e = self.env(look)
        self.assertEqual([r[1] for r in rows[:3]], [1, 1, 0])
        self.assertTrue(0 < e[0] < e[1] < e[2], e[:3])                                    # leads in to the first frame there is
        self.assertEqual([r[2:] for r in rows[:3]], [self.truth[1][2][2:]] * 3)           # on its pitch
        look, rows = self.play_frames("look", self.with_gaps([(0, 5)]))
        self.assertEqual(int(np.abs(look[:3 * 160]).max()), 0)                            # and before that, silence
        # as trunkrx plays it, unusable frames at the start of a transmission are cut
        cut, rows = self.play_frames("look", frames, flat=False)
        self.assertEqual([r[0] for r in rows[:2]], [2, 3])
        self.assertEqual(rows[0][1], 0)
        self.assertEqual(len(cut), len(look) - 320)

    def test_a_gap_at_the_end(self):
        n = len(self.speech)
        frames = self.with_gaps([(n - 5, 5)])
        look, rows = self.play_frames("look", frames)
        e = self.env(look)
        self.assertEqual([r[1] for r in rows[n - 5:]], [1] * 5)
        self.assertEqual([r[2] for r in rows[n - 5:]], [self.truth[1][n - 6][2]] * 5)     # the last frame, again
        if e[n - 6] > 100:
            self.assertTrue(np.all(np.diff(e[n - 5:]) < 0), e[n - 6:])                    # and fading
        # as trunkrx plays it: all but one of them are cut
        cut, rows = self.play_frames("look", frames, flat=False)
        self.assertEqual([r[0] for r in rows[-2:]], [n - 6, n - 1])
        self.assertEqual(rows[-1][1], 1)

    def test_nothing_is_taken_from_the_next_transmission(self):
        """A gap that ends where another transmission begins has no frame after it: what is made of it
        must not depend on the other transmission at all."""
        at = 30
        frames = self.with_gaps([(at, 2)])
        frames[at + 2] = (frames[at + 2][0], FIRST)
        alone, _ = self.play_frames("look", frames[:at + 2])
        both, rows = self.play_frames("look", frames)
        self.assertTrue(np.array_equal(both[:160 * (at + 2)], alone))
        self.assertEqual([r[2] for r in rows[at:at + 2]], [self.truth[1][at - 1][2]] * 2)
        # ... whereas with the same frames in one transmission it does
        joined, _ = self.play_frames("look", self.with_gaps([(at, 2)]))
        self.assertFalse(np.array_equal(joined[160 * at:160 * (at + 2)], alone[160 * at:]))
        # as trunkrx plays it: the unusable end of the first is cut, and there is a pause
        cut, rows = self.play_frames("look", frames, flat=False)
        self.assertEqual([r[0] for r in rows[at - 1:at + 1]], [at - 1, None])
        self.assertEqual(rows[at + [r[0] for r in rows[at:]].index(at + 2)][1], 0)

    def test_a_hole_of_lost_frames_is_one_frame(self):
        at = self.steady(1)
        frames = self.with_gaps([(at, 4)], flags=LOST | BAD)
        pcm, rows = self.play_frames("look", frames, flat=False)
        self.assertEqual([r[0] for r in rows[at - 1:at + 2]], [at - 1, at + 3, at + 4])
        self.assertEqual([r[1] for r in rows[at - 1:at + 2]], [0, 1, 0])
        self.assertAlmostEqual(rows[at][2], (self.truth[1][at - 1][2] * self.truth[1][at + 4][2]) ** 0.5, delta=2e-3)

    def test_unusable_frames_of_any_kind_never_crash_or_overflow(self):
        """Random bits, random flags: every path, and the sound stays finite and the state sane."""
        rnd = np.random.RandomState(4)
        frames = []
        for i in range(3000):
            flags = int(rnd.choice([0, 0, 0, 0, 3, 6, 8, LOST | 8])) | (FIRST if rnd.randint(40) == 0 else 0)
            frames.append((bytes(rnd.randint(0, 256, 11).tolist()), flags))
        for mode in ("look", "repeat"):
            for flat in (True, False):
                pcm, rows = self.play_frames(mode, frames, flat=flat)
                self.assertLessEqual(int(np.abs(pcm).max()), 32760)
                self.assertTrue(all(r[1] == 2 or 0.05 < r[2] < 0.32 for r in rows))
                self.assertTrue(all(r[0] is None or 9 <= r[3] <= 56 for r in rows))


def captures():
    for d in CAPTURES:
        if d and os.path.isdir(os.path.join(d, "voice700")) and os.path.isdir(os.path.join(d, "voice_raw")):
            return d
    return None


@unittest.skipUnless(shutil.which(E.CC), "no C compiler")
@unittest.skipUnless(captures(), "no recordings in captures/ (set RADTEL_CAPTURES to their folder)")
class ConcealMeasured(unittest.TestCase):
    """Real speech, real losses: tools/conceal_eval.py says what is measured."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="conceal_")
        cls.bench = E.Bench(captures(), cls.tmp)
        assert cls.bench.ok()

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_the_recordings_losses(self):
        b = self.bench
        for name, share in (("simulcast", (0.06, 0.13)), ("singlesite", (0.03, 0.07))):
            p = b.pattern[name]
            self.assertTrue(share[0] < sum(p) / len(p) < share[1], (name, sum(p), len(p)))
            lengths = [n for _a, n in E.runs(p)]
            print("\n  conceal: %s: %d of %d frames unusable (%.1f %%), %d gaps: %d of one frame, %d of 2..6, %d longer"
                  % (name, sum(p), len(p), 100.0 * sum(p) / len(p), len(lengths), lengths.count(1),
                     sum(1 for n in lengths if 2 <= n <= 6), sum(1 for n in lengths if n > 6)))
        self.assertGreater(sum(len(s) for s in b.speech), 1500)

    def test_look_ahead_is_nearer_the_truth_than_repeating(self):
        for case in ("simulcast", "singlesite"):
            rep, look = self.bench.run(case, "repeat"), self.bench.run(case, "look")
            print("\n  conceal: %s losses on %d frames of clean speech, %d gaps (repeat -> look-ahead): log-spectral distance in the "
                  "gaps %.2f -> %.2f dB, in the two frames after %.2f -> %.2f dB (far from any gap %.2f); loudness envelope SNR "
                  "%.2f -> %.2f dB; per 100 gaps, jumps in level over %g dB %.1f -> %.1f (the speech itself: %.1f), in pitch %.1f -> %.1f (%.1f)"
                  % (case, rep["frames"], rep["gaps"], rep["lsd_gap"], look["lsd_gap"], np.mean(rep["lsd_after"][:2]),
                     np.mean(look["lsd_after"][:2]), look["lsd_floor"], rep["env_snr"], look["env_snr"], E.JUMP_DB, rep["jumps_level"],
                     look["jumps_level"], look["jumps_level_truth"], rep["jumps_pitch"], look["jumps_pitch"], look["jumps_pitch_truth"]))
            self.assertLess(look["lsd_gap"], 0.9 * rep["lsd_gap"], case)
            self.assertLess(look["lsd_after"][0], 0.95 * rep["lsd_after"][0], case)
            self.assertGreater(look["env_snr"], rep["env_snr"] + 1.0, case)
            self.assertLess(look["jumps_level"], 0.75 * rep["jumps_level"], case)
            self.assertLessEqual(look["jumps_pitch"], rep["jumps_pitch"], case)

    def test_by_length_of_gap(self):
        for n in (1, 2, 3, 4, 6, 9):
            rep, look = self.bench.run(("gap", n), "repeat", rounds=2), self.bench.run(("gap", n), "look", rounds=2)
            print("\n  conceal: gaps of %d (repeat -> look-ahead): distance in the gap %.2f -> %.2f dB, envelope SNR %.2f -> %.2f dB, "
                  "level jumps per 100 gaps %.1f -> %.1f" % (n, rep["lsd_gap"], look["lsd_gap"], rep["env_snr"], look["env_snr"],
                                                         rep["jumps_level"], look["jumps_level"]))
            self.assertLess(look["lsd_gap"], rep["lsd_gap"], n)
            self.assertGreater(look["env_snr"], rep["env_snr"], n)

    def test_the_decoder_after_a_gap(self):
        """How far the amplitudes the decoder carries are from the truth's in the frames after a gap:
        with the frame made by look-ahead as the previous frame, and with the last believed frame as the
        standard has it. Both halve per frame; the first starts lower."""
        for n in (1, 3):
            rep = self.bench.run(("gap", n), "repeat", lm=True)["state"]
            look = self.bench.run(("gap", n), "look", lm=True)["state"]
            carry = self.bench.run(("gap", n), "carry", lm=True)["state"]
            back = [next(k + 1 for k, v in enumerate(s) if v < 0.5) for s in (rep, look, carry)]
            print("\n  conceal: after a gap of %d, rms error of the decoder's amplitudes in the frames that follow, dB: repeat %s; "
                  "look-ahead %s; look-ahead predicting from the last believed frame %s (under 0.5 dB at frame %d / %d / %d)"
                  % (n, " ".join("%.2f" % v for v in rep[:5]), " ".join("%.2f" % v for v in look[:5]),
                     " ".join("%.2f" % v for v in carry[:5]), back[0], back[1], back[2]))
            self.assertLess(look[0], carry[0])
            self.assertLess(look[0], rep[0])
            self.assertLessEqual(back[1], 5)

    def test_adaptive_smoothing_is_not_worth_having(self):
        """The standard's adaptive smoothing (tools/smooth_eval.py), which the decoder does not have, on
        frames that are believed but had errors: the gain is a few hundredths of a dB on one frame in
        twenty, its amplitude limit never acts, and it would need each stored frame's count of corrected
        bits (a byte more per frame: 1 KB). If this ever fails the other way, it is worth another look."""
        for case in ("simulcast", "singlesite"):
            res, _ = smooth_eval.evaluate(self.bench, case)
            today, voicing, both = (res[name] for name, _m in smooth_eval.MODES)
            print("\n  conceal: adaptive smoothing, %s errors: %d of %d believed frames have error figure 3..5; their log-spectral "
                  "distance to the truth %.2f dB as today, %.2f dB with the voicing forced; frames with wrong bits %.2f -> %.2f dB; "
                  "all believed frames %.2f -> %.2f dB" % (case, today["3-5"][0], today["all"][0], today["3-5"][1], voicing["3-5"][1],
                                                           today["wrong"][1], voicing["wrong"][1], today["all"][1], voicing["all"][1]))
            self.assertEqual(voicing, both)                                             # the amplitude limit never acts
            self.assertGreater(today["3-5"][0], 80)          # 2026-11-26: the single site 92 (was over 100: the decoder now corrects fewer bits)
            self.assertLess(abs(today["3-5"][1] - voicing["3-5"][1]), 0.25)
            self.assertLess(abs(today["all"][1] - voicing["all"][1]), 0.05)

    def test_cost(self):
        out = subprocess.run([self.bench.ch, "time", "20", os.path.join(self.tmp, "play.q")], check=False, capture_output=True, text=True).stdout
        if "believed=" not in out:                            # no play.q yet: this test ran first
            self.bench.run("simulcast", "look")
            out = subprocess.run([self.bench.ch, "time", "20", os.path.join(self.tmp, "play.q")], check=True, capture_output=True, text=True).stdout
        f = {k: float(v) for k, v in re.findall(r"(\w+)=(\S+)", out)}
        print("\n  conceal: on this machine a believed frame takes %.0f ns, the same frame repeated %.0f, made by look-ahead %.0f "
              "(%.2f of a believed frame, which takes 2.15 ms on the radio)" % (f["believed"], f["repeated"], f["made"], f["made"] / f["believed"]))
        self.assertLess(f["made"], 1.5 * f["believed"])


if __name__ == "__main__":
    unittest.main()
