# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""What a voice frame that cannot be used sounds like, measured: tools/tests/conceal_host.c (the frame player
of core/trunkrx.c with the firmware's IMBE decoder) on real recordings with real losses.

    python tools/conceal_eval.py [--captures DIR] [--wav DIR] [--cases simulcast,singlesite,1,2,...]
    python -m unittest tools/tests/test_conceal.py           the same figures, held to limits

From the recordings (captures/voice700: a single-site system; captures/voice_raw and voice_raw2: a simulcast system)
the firmware's voice decoder (tools/tests/p25vc_host.c) lists every frame with its error figure. Then:

  speech    every stretch of at least MIN_STRETCH frames in a row with error figure 0..2: the truth.
  losses    each set's own sequence of usable / unusable frames (lost, or error figure above 5), one
            transmission after the other, without the unusable frames at a transmission's two ends (the
            player cuts those). Kept in tools/data/conceal_losses.json as the decoder of 2026-11-25 lost them
            (the single site 4 %, as the radio did overnight; the simulcast 9.7 %): since the front end's tail and trim
            (core/p25fe.c) the decoder loses next to nothing of the single site's recordings, and the losses are
            what the concealment is measured against, not what is being measured. "simulcast" and "singlesite" lay that sequence over the speech, from several
            starting points; "gap N" removes N frames in a row every N + 12.
  played    by conceal_host: all frames (truth); the losses repeated as imbe_decode() does (the previous
            frame up to three times, then silence: "repeat"); with look-ahead (imbe_conceal(): "look");
            and "carry": look-ahead, but the first frame after a gap decoded from the last believed
            frame's amplitudes as the standard's decoder would (the decoder built with -DIMBE_CARRY_LAST).

Measures, each against the truth (the sound of the same frames with nothing removed):
  lsd       log-spectral distance, dB: per 20 ms frame the rms over sixteen 250 Hz bands of the difference
            of the band levels (256 samples around the frame, Hann window). "gap" = the frames removed,
            "+k" = the k-th frame after a gap (IMBE codes each frame's amplitudes as a difference to the
            frame before, so a gap is heard after it has ended), "floor" = frames a long way from any gap:
            what the same sound measures when only the decoder's noise generator is elsewhere.
  env       segmental signal-to-noise ratio of the loudness envelope (rms per 20 ms), dB, per gap over its
            frames and the two after, each limited to -10..40; the mean over the gaps where there is sound.
  jumps     frames at a gap (its frames, the first two after) whose loudness differs from the frame before
            by more than JUMP_DB, or whose pitch differs by more than JUMP_PITCH: the stutter. Counted per
            100 gaps; "truth" is how many the speech itself has at the same places.
  state     rms difference in dB between the spectral amplitudes the decoder carries after the k-th frame
            after a gap and the truth's: how long the decoder is off after a gap.
"""
import argparse
import array
import glob
import json
import os
import random
import subprocess
import sys
import tempfile
import wave

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
CC = os.environ.get("CC", "cc")
FRAME = 160
MIN_STRETCH = 20
GUARD = 4                       # frames at the start of a stretch that are never removed
AFTER = 8                       # frames after a gap that are looked at
JUMP_DB = 12.0
JUMP_PITCH = 0.2                # log2: 15 %
SETS = {"simulcast": ("voice_raw/*.u16", "voice_raw2/*.u16"), "singlesite": ("voice700/nac_[1-6].u16",)}
FLAGS = ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wdouble-promotion", "-ffp-contract=off", "-fno-math-errno"]


def build(tmp, carry=False):
    """-> (p25vc_host, conceal_host); carry: the decoder built with -DIMBE_CARRY_LAST"""
    core = os.path.join(ROOT, "core")
    inc = ["-I", core, "-I", os.path.join(core, "imbe")]
    vc = os.path.join(tmp, "p25vc_host")
    if not os.path.exists(vc):
        src = [os.path.join(core, n) for n in ("p25fe.c", "p25cc.c", "p25vc.c", "p25ecc.c", "imbe/imbe_dec.c", "imbe/imbe_tab.c")]
        subprocess.run([CC] + FLAGS + inc + src + [os.path.join(HERE, "tests", "p25vc_host.c"), "-o", vc], check=True)
    ch = os.path.join(tmp, "conceal_host_carry" if carry else "conceal_host")
    if not os.path.exists(ch):
        src = [os.path.join(core, "imbe", n) for n in ("imbe_dec.c", "imbe_tab.c")]
        subprocess.run([CC] + FLAGS + (["-DIMBE_CARRY_LAST"] if carry else []) + inc + src + [os.path.join(HERE, "tests", "conceal_host.c"), "-o", ch],
                       check=True)
    return vc, ch


def harvest(vc, files):
    """The transmissions of some recordings: [[(11 bytes, error figure, lost?, bits corrected of the 144)]]"""
    out = []
    if not files:
        return out
    text = subprocess.run([vc] + list(files), check=True, capture_output=True, text=True).stdout
    for line in text.splitlines():
        p = line.split()
        if p[0] == "file=" or line.startswith("file="):
            out.append([])                                    # the next recording does not continue this one
        if p[0] != "F":
            continue
        if p[6] == "1" or not out:
            out.append([])
        out[-1].append((bytes(11), 8, True, 0) if p[3] == "lost" else (bytes.fromhex(p[3]), int(p[5]), False, int(p[4])))
    return [t for t in out if t]


def loss_pattern(calls):
    """One set's losses: 1 = a frame that cannot be used; the ends of each transmission trimmed."""
    out = []
    for t in calls:
        bad = [1 if lost or errs > 5 else 0 for _b, errs, lost, _c in t]
        while bad and bad[0]:
            bad.pop(0)
        while bad and bad[-1]:
            bad.pop()
        out += bad
    return out


def runs(bad):
    """[(first, length)] of the runs of 1s"""
    out, i = [], 0
    while i < len(bad):
        if bad[i]:
            j = i
            while j < len(bad) and bad[j]:
                j += 1
            out.append((i, j - i))
            i = j
        else:
            i += 1
    return out


def stretches(calls):
    """Speech with nothing wrong: [[11 bytes]], each at least MIN_STRETCH frames"""
    out = []
    for t in calls:
        cur = []
        for bits, errs, lost, _c in t + [(None, 9, True, 0)]:
            if not lost and errs <= 2:
                cur.append(bits)
            else:
                if len(cur) >= MIN_STRETCH:
                    out.append(cur)
                cur = []
    return out


def lay(pattern, n, start):
    m = [pattern[(start + j) % len(pattern)] for j in range(n)]
    for j in list(range(min(GUARD, n))) + [n - 2, n - 1]:
        m[j] = 0
    return m


def fixed_gaps(n, gap, phase):
    m = [0] * n
    at = GUARD + phase
    while at + gap + 2 <= n:
        for j in range(at, at + gap):
            m[j] = 1
        at += gap + 12
    return m


class Played:
    def __init__(self, pcm, rows):
        self.pcm, self.rows = pcm, rows


def play(ch, mode, speech, masks, tmp, lm=False):
    """speech: [[11 bytes]]; masks: one list per stretch (or None: nothing removed). -> Played, the
    stretches one after the other."""
    q = bytearray()
    for i, frames in enumerate(speech):
        for j, bits in enumerate(frames):
            q += bits + bytes([(8 if masks and masks[i][j] else 0) | (0x80 if j == 0 else 0)])
    path = os.path.join(tmp, "play.q")
    out = os.path.join(tmp, "play.pcm")
    with open(path, "wb") as f:
        f.write(q)
    text = subprocess.run([ch, mode, "-flat", "-o", out, path] + (["-lm"] if lm else []), check=True, capture_output=True, text=True).stdout
    rows = []
    for line in text.splitlines():
        p = line.split()
        rows.append((int(p[2]), float(p[3]), int(p[4]), np.array(p[5:], dtype=np.float32) if lm else None))
    return Played(np.fromfile(out, dtype="<i2").astype(np.float64), rows)


def band_levels(pcm, n):
    """dB per frame and 250 Hz band: (n, 16)"""
    x = np.concatenate([np.zeros(48), pcm, np.zeros(256)])
    idx = np.arange(n)[:, None] * FRAME + np.arange(256)[None, :]
    spec = np.abs(np.fft.rfft(x[idx] * np.hanning(256), axis=1)) ** 2
    bands = spec[:, 1:129].reshape(n, 16, 8).sum(axis=2)
    return 10 * np.log10(bands + 2e4)


def measure(truth, test, masks):
    """-> dict of the measures; masks as given to play()"""
    n = sum(len(m) for m in masks)
    bad = np.array([b for m in masks for b in m], dtype=bool)
    start = np.zeros(n, dtype=bool)
    at = 0
    for m in masks:
        start[at] = True
        at += len(m)
    lsd = np.sqrt(np.mean((band_levels(truth.pcm, n) - band_levels(test.pcm, n)) ** 2, axis=1))
    env_t = np.sqrt(np.mean(truth.pcm.reshape(n, FRAME) ** 2, axis=1))
    env_c = np.sqrt(np.mean(test.pcm.reshape(n, FRAME) ** 2, axis=1))
    w_t = np.array([r[1] for r in truth.rows])
    w_c = np.array([r[1] for r in test.rows])

    def jumps(env, w):
        level = 20 * np.log10(env + 30.0)
        d = np.abs(np.diff(level, prepend=level[0]))
        with np.errstate(divide="ignore", invalid="ignore"):
            p = np.abs(np.log2(w / np.roll(w, 1)))
        p[~np.isfinite(p)] = 0
        loud = (env > 100) & (np.roll(env, 1) > 100)
        return (d > JUMP_DB), (p > JUMP_PITCH) & loud

    je_t, jp_t = jumps(env_t, w_t)
    je_c, jp_c = jumps(env_c, w_c)
    # how far each frame is behind the last gap: 0 in a gap, 1 for the first frame after, ...
    since = np.zeros(n, dtype=int)
    k = 10 ** 6
    for i in range(n):
        k = 10 ** 6 if start[i] else 0 if bad[i] else k + 1
        since[i] = k
    out = {"frames": n, "removed": int(bad.sum()), "lsd_gap": float(lsd[bad].mean()) if bad.any() else 0.0}
    out["lsd_after"] = [float(lsd[since == k].mean()) if (since == k).any() else 0.0 for k in range(1, AFTER + 1)]
    far = (since > 20) & (since < 10 ** 6) & (env_t > 30)
    out["lsd_floor"] = float(lsd[far].mean()) if far.any() else 0.0
    sound = env_t > 30
    out["lsd_gap_sound"] = float(lsd[bad & sound].mean()) if (bad & sound).any() else 0.0
    # per gap
    snrs, gaps, ne_t, ne_c, np_t, np_c = [], 0, 0, 0, 0, 0
    at = 0
    for m in masks:
        for a, length in runs(m):
            a += at
            b = min(a + length + 2, at + len(m))
            gaps += 1
            et, ec = env_t[a:b], env_c[a:b]
            if et.max() > 30:
                err = float(((et - ec) ** 2).sum())
                snrs.append(max(-10.0, min(40.0, 10 * np.log10(float((et ** 2).sum()) / err) if err > 0 else 40.0)))
            ne_t += int(je_t[a:b].sum())
            ne_c += int(je_c[a:b].sum())
            np_t += int(jp_t[a:b].sum())
            np_c += int(jp_c[a:b].sum())
        at += len(m)
    out.update(gaps=gaps, env_snr=float(np.mean(snrs)) if snrs else 0.0,
               jumps_level=100.0 * ne_c / max(gaps, 1), jumps_level_truth=100.0 * ne_t / max(gaps, 1),
               jumps_pitch=100.0 * np_c / max(gaps, 1), jumps_pitch_truth=100.0 * np_t / max(gaps, 1))
    if truth.rows and truth.rows[0][3] is not None:
        state = [[] for _ in range(AFTER)]
        for i in range(n):
            if 1 <= since[i] <= AFTER and len(truth.rows[i][3]) == len(test.rows[i][3]) and test.rows[i][0] == 0:
                d = (truth.rows[i][3] - test.rows[i][3]) * 6.0206
                state[since[i] - 1].append(float(np.sqrt(np.mean(d * d))))
        out["state"] = [float(np.mean(s)) if s else 0.0 for s in state]
    return out


class Bench:
    """The recordings, harvested once."""

    def __init__(self, captures, tmp):
        self.tmp = tmp
        self.vc, self.ch = build(tmp)
        self.calls = {}
        for name, patterns in SETS.items():
            files = sorted(f for p in patterns for f in glob.glob(os.path.join(captures, p)))
            # one run per folder, in order: the equaliser has learned the site by the later files
            self.calls[name] = harvest(self.vc, files) if name == "singlesite" else [t for f in files for t in harvest(self.vc, [f])]
        self.pattern = {name: loss_pattern(c) for name, c in self.calls.items()}
        kept = os.path.join(ROOT, "tools", "data", "conceal_losses.json")
        if os.path.exists(kept):
            with open(kept) as f:
                self.pattern.update({name: [int(c) for c in v] for name, v in json.load(f).items()})
        self.speech = [s for name in sorted(self.calls) for s in stretches(self.calls[name])]
        self._truth = {}

    def ok(self):
        return all(sum(p) >= 20 for p in self.pattern.values()) and sum(len(s) for s in self.speech) >= 1000

    def masks(self, case, rounds=6, seed=1):
        """case: "simulcast", "singlesite" or ("gap", N). -> (speech, masks): the speech `rounds` times over"""
        rnd = random.Random(seed)
        speech, masks = [], []
        for r in range(rounds):
            for s in self.speech:
                speech.append(s)
                if isinstance(case, tuple):
                    masks.append(fixed_gaps(len(s), case[1], (r * 5) % (case[1] + 12)))
                else:
                    masks.append(lay(self.pattern[case], len(s), rnd.randrange(len(self.pattern[case]))))
        return speech, masks

    def run(self, case, mode, lm=False, rounds=6):
        """mode: "repeat", "look" or "carry" -> measure()'s dict"""
        speech, masks = self.masks(case, rounds)
        key = (rounds, lm)
        if key not in self._truth:                            # the same speech whatever is removed
            self._truth[key] = play(self.ch, "repeat", speech, None, self.tmp, lm=lm)
        ch = build(self.tmp, carry=True)[1] if mode == "carry" else self.ch
        test = play(ch, "repeat" if mode == "repeat" else "look", speech, masks, self.tmp, lm=lm)
        return measure(self._truth[key], test, masks)


def write_wav(path, pcm):
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(8000)
        w.writeframes(array.array("h", [int(v) for v in pcm]).tobytes())


def line(name, m):
    after = " ".join("%4.1f" % v for v in m["lsd_after"][:6])
    return ("%-22s gaps %4d frames %5d | lsd gap %5.2f (sound %5.2f) after %s floor %4.2f | env %5.2f dB | jumps/100 gaps: level %5.1f "
            "(truth %5.1f) pitch %5.1f (truth %5.1f)" % (name, m["gaps"], m["removed"], m["lsd_gap"], m["lsd_gap_sound"], after, m["lsd_floor"],
                                                      m["env_snr"], m["jumps_level"], m["jumps_level_truth"], m["jumps_pitch"],
                                                      m["jumps_pitch_truth"])) + \
        ("  state " + " ".join("%4.2f" % v for v in m["state"]) if "state" in m else "")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--captures", default=os.environ.get("RADTEL_CAPTURES", os.path.join(ROOT, "captures")))
    ap.add_argument("--wav", help="write WAV files to listen to into this folder: NAME_speech_{truth,repeat,lookahead}.wav (clean "
                    "speech with the set's losses) and NAME_recorded_{repeat,lookahead}.wav (the recordings as the radio plays them); "
                    "8 kHz, without the radio's levelling")
    ap.add_argument("--cases", default="simulcast,singlesite,1,2,3,4,5,6,8,12")
    a = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="conceal_")
    b = Bench(a.captures, tmp)
    if not b.ok():
        sys.exit("no recordings under %s" % a.captures)
    for name in sorted(b.pattern):
        p = b.pattern[name]
        r = [length for _a, length in runs(p)]
        hist = {k: r.count(k) for k in sorted(set(r))}
        print("%s: %d frames, %d unusable (%.1f %%) in %d gaps, by length %s" % (name, len(p), sum(p), 100.0 * sum(p) / len(p), len(r), hist))
    print("speech: %d stretches, %d frames" % (len(b.speech), sum(len(s) for s in b.speech)))
    for case in a.cases.split(","):
        case = ("gap", int(case)) if case.isdigit() else case
        name = case if isinstance(case, str) else "gap %d" % case[1]
        for mode in ("repeat", "look", "carry"):
            print(line(name + " " + mode, b.run(case, mode, lm=True)))
    if a.wav:
        os.makedirs(a.wav, exist_ok=True)
        for case in ("simulcast", "singlesite"):
            # clean speech with the set's losses laid over it: the six stretches that lose most, and the truth
            speech, masks = b.masks(case, rounds=1, seed=7)
            order = sorted(range(len(speech)), key=lambda i: -sum(masks[i]))[:6]
            speech, masks = [speech[i] for i in order], [masks[i] for i in order]
            for mode, m in (("truth", None), ("repeat", masks), ("lookahead", masks)):
                p = play(b.ch, "look" if mode == "lookahead" else "repeat", speech, m, tmp)
                path = os.path.join(a.wav, "%s_speech_%s.wav" % (case, mode))
                write_wav(path, p.pcm)
                print("wrote", path, "(%d frames, %d removed in %d gaps)" % (len(p.pcm) // FRAME, sum(sum(x) for x in masks),
                                                                              sum(len(runs(x)) for x in masks)))
            # the recordings themselves, as the radio would play them: the four transmissions with most gaps
            calls = sorted(b.calls[case], key=lambda t: -len(runs(loss_pattern([t]))))[:4]
            q = bytearray()
            for t in calls:
                for j, (bits, errs, lost, _c) in enumerate(t):
                    q += bits + bytes([min(errs, 8) | (0x40 if lost else 0) | (0x80 if j == 0 else 0)])
            qpath = os.path.join(tmp, "real.q")
            with open(qpath, "wb") as f:
                f.write(q)
            for mode in ("repeat", "lookahead"):
                out = os.path.join(tmp, "real.pcm")
                subprocess.run([b.ch, "look" if mode == "lookahead" else "repeat", "-o", out, qpath], check=True, capture_output=True)
                path = os.path.join(a.wav, "%s_recorded_%s.wav" % (case, mode))
                write_wav(path, np.fromfile(out, dtype="<i2"))
                print("wrote", path, "(%d frames, %d unusable in %d gaps)" % (len(q) // 12, sum(loss_pattern(calls)), len(runs(loss_pattern(calls)))))


if __name__ == "__main__":
    main()
