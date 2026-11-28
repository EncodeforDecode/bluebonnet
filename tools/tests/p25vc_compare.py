# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""The firmware's voice-channel decoder (core/p25vc.c through tools/tests/p25vc_host.c) next to the Python
reference (tools/p25voice.py) on recordings of a voice channel: used by test_p25vc.py, and by hand:

    python tools/tests/p25vc_compare.py [--warm CONTROL.u16] FILE.u16 ...     a table, one row per file

Columns: voice frames recovered by each; of them the frames not believed (the error figure handed to the
IMBE decoder is above 5: it repeats the frame before); frames both recovered, and how many of those have the
same 88 bits; and how alike the sound is: the correlation of the two loudness envelopes (rms per 20 ms) with
each decoder's frames put where they were received (the firmware's through core/imbe, the reference's
through mbelib, so the samples themselves differ: the noise generators are not the same)."""
import array
import math
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(HERE, ".."))
import p25dec as D                                            # noqa: E402
import p25voice as V                                          # noqa: E402

CC = os.environ.get("CC", "cc")
FRAME = 160


def build(exe, defines=()):
    """defines: e.g. ["-DP25VC_SKEW=36"], the decoder reading every voice frame half a frame late (noise)."""
    core = os.path.join(ROOT, "core")
    src = [os.path.join(core, n) for n in ("p25fe.c", "p25cc.c", "p25vc.c", "p25ecc.c", "imbe/imbe_dec.c", "imbe/imbe_tab.c")]
    subprocess.run([CC, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-ffp-contract=off", "-fno-math-errno"] + list(defines) +
                   ["-I", core, "-I", os.path.join(core, "imbe")] + src + [os.path.join(HERE, "p25vc_host.c"), "-o", exe], check=True)


class Result:
    """frames: [(LDU's first sample or None for a bridged frame, k, 88 bits as hex or None, corrected bits,
    believed?)] in order; pcm: array('h'), 160 samples per frame; info: what else was learned."""

    def __init__(self):
        self.frames, self.pcm, self.info, self.units = [], array.array("h"), {}, []

    def recovered(self):
        return [f for f in self.frames if f[2] is not None]

    def bad(self):
        return [f for f in self.recovered() if not f[4]]

    def timeline(self):
        """The sound with every frame where it was received: {frame slot (20 ms): rms}."""
        out, cursor = {}, 0
        for i, (sample, k, _bits, _e, _ok) in enumerate(self.frames):
            if sample is not None:
                cursor = max(cursor, int(round(sample * 8000.0 / 19200.0 / FRAME)) + k)
            seg = self.pcm[i * FRAME:(i + 1) * FRAME]
            out[cursor] = math.sqrt(sum(v * v for v in seg) / float(FRAME)) if seg else 0.0
            cursor += 1
        return out


def run_firmware(exe, path, warm=None, chunk=None, tmp=None):
    pcm_path = os.path.join(tmp or tempfile.gettempdir(), "p25vc_%d.pcm" % os.getpid())
    args = [exe, "-o", pcm_path] + (["-w", warm] if warm else []) + (["-c", str(chunk)] if chunk else []) + [path]
    out = subprocess.run(args, check=True, capture_output=True, text=True).stdout
    r = Result()
    for line in out.splitlines():
        p = line.split()
        if p[0] == "F":
            lost = p[3] == "lost"
            r.frames.append((None if lost else int(p[1]), int(p[2]), None if lost else p[3], int(p[4]), int(p[5]) <= 5))
        elif p[0] == "U":
            r.units.append((int(p[1]), int(p[2]), p[3] == "1"))
        elif line.startswith("file="):
            r.info = dict(kv.split("=", 1) for kv in p)
    with open(pcm_path, "rb") as f:
        r.pcm.frombytes(f.read())
    os.remove(pcm_path)
    t0 = int(r.info.get("t0", 0))                              # the front end's clock ran through the warm-up
    r.frames = [(None if s is None else s - t0, k, b, e, ok) for s, k, b, e, ok in r.frames]
    r.units = [(d, s - t0, ok) for d, s, ok in r.units]
    return r


class _Recording(V.VoiceDecoder):
    """VoiceDecoder that remembers the error figure it handed to the vocoder for every frame."""

    def __init__(self, *a, **kw):
        V.VoiceDecoder.__init__(self, *a, **kw)
        self.figures = []

    def _errs2(self, f):
        e = V.VoiceDecoder._errs2(self, f)
        self.figures.append(e)
        return e


def run_reference(samples, fs=19200.0, eq="rt880", nac=None):
    """tools/p25voice.py as a live follower runs it (whole LDUs only), frames that it would play."""
    dec = _Recording(V.Vocoder())
    vs = V.VoiceStream(fs, eq=V.load_equaliser(eq) if eq else None, nac=nac, partial=False, decoder=dec)
    events = []
    step = int(fs * 0.1)
    for i in range(0, len(samples), step):
        events += vs.feed(samples[i:i + step])
    events += vs.finish()
    r = Result()
    for ev in events:
        if ev.kind != "audio":
            continue
        k = 0
        for f in ev.frames:
            if f is None:
                continue
            if f.lost:
                r.frames.append((None, -1, None, 0, False))
            else:
                r.frames.append((int(round(ev.sample)), k, "%022X" % int("".join(str(b) for b in f.bits), 2), f.errors, None))
                k += 1
        r.pcm.frombytes(ev.pcm)
    figures = iter(dec.figures)
    r.frames = [f if f[2] is None else f[:4] + (next(figures) <= 5,) for f in r.frames]
    c = vs.calls[-1] if vs.calls else None
    r.info = {"calls": len(vs.calls), "tg": c.talkgroup if c else None, "src": c.source if c else None,
              "algid": c.algid if c else None, "withheld": sum(x.withheld for x in vs.calls)}
    return r


def envelope_correlation(a, b):
    ta, tb = a.timeline(), b.timeline()
    slots = sorted(set(ta) | set(tb))
    if len(slots) < 2:
        return 0.0
    x, y = [ta.get(s, 0.0) for s in slots], [tb.get(s, 0.0) for s in slots]
    mx, my = sum(x) / len(x), sum(y) / len(y)
    sxy = sum((p - mx) * (q - my) for p, q in zip(x, y))
    sxx, syy = sum((p - mx) ** 2 for p in x), sum((q - my) ** 2 for q in y)
    return sxy / math.sqrt(sxx * syy) if sxx > 0 and syy > 0 else 0.0


def compare(fw, ref):
    """-> dict of the table's columns."""
    index = {}
    for s, k, bits, _e, _ok in ref.recovered():
        index.setdefault(k, []).append((s, bits))
    both = same = 0
    for s, k, bits, _e, _ok in fw.recovered():
        for s2, bits2 in index.get(k, ()):
            if abs(s - s2) <= 12:                             # the same LDU: its sync placed within 3 symbols
                both += 1
                same += bits == bits2
                break
    return {"fw": len(fw.recovered()), "fw_bad": len(fw.bad()), "ref": len(ref.recovered()), "ref_bad": len(ref.bad()),
            "both": both, "same": same, "env": envelope_correlation(fw, ref),
            "fw_s": len(fw.pcm) / 8000.0, "ref_s": len(ref.pcm) / 8000.0}


HEAD = "%-26s %5s | %5s %4s | %5s %4s | %5s %5s | %5s | %s" % (
    "file", "s", "fw", "bad", "ref", "bad", "both", "same", "env", "firmware: tg source algid")


def row(name, seconds, c, fw):
    i = fw.info
    return "%-26s %5.1f | %5d %4d | %5d %4d | %5d %5d | %5.2f | %s %s %s" % (
        name, seconds, c["fw"], c["fw_bad"], c["ref"], c["ref_bad"], c["both"], c["same"], c["env"],
        i.get("tg", ""), i.get("src", ""), i.get("algid", ""))


def main():
    args, warm = sys.argv[1:], None
    if args[:1] == ["--warm"]:
        warm, args = args[1], args[2:]
    tmp = tempfile.mkdtemp(prefix="p25vc_")
    try:
        exe = os.path.join(tmp, "p25vc_host")
        build(exe)
        print(HEAD)
        total = {}
        for path in args:
            x, fs, _ = D.load(path, 19200.0, False)
            fw, ref = run_firmware(exe, path, warm=warm, tmp=tmp), run_reference(x, fs)
            c = compare(fw, ref)
            for k, v in c.items():
                total[k] = total.get(k, 0) + v
            print(row(os.path.basename(path).replace("_voice.u16", ""), len(x) / fs, c, fw))
        if len(args) > 1:
            total["env"] /= len(args)
            print(row("total (env: mean)", 0, total, Result()))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
