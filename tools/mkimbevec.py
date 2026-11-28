#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Voice frames out of the radio's recordings, for the IMBE decoder's benchmark and tests.

    python tools/mkimbevec.py list FILE.u16 ...                 what is in each recording
    python tools/mkimbevec.py bin OUT.vec FILE.u16 ...          every voice frame of the recordings
    python tools/mkimbevec.py c FILE.u16 FIRST COUNT OUT.c      frames of a recording as C (for local use only)
    python tools/mkimbevec.py synth [SEED]                      writes core/imbe/imbe_vec.c (committed)

The committed vector is synthetic: made-up parameters (a gliding pitch, voiced syllables that swell and
fade, pauses), quantised into frames the way the decoder reads them. Recordings of real calls are kept out
of the repository: they are other people's speech.

A frame is 12 bytes: the 88 information bits (u0..u7 as mbelib takes them, first bit = bit 7 of the first
byte) and one byte with the number of information bits the error correction changed (8 = frame lost),
which is what tools/p25voice.py hands to the vocoder. The frames are taken exactly as p25voice.py decodes
the recording, by listening in on its vocoder calls.
"""
import os
import sys
import types

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import p25voice as V                                          # noqa: E402

OUT_C = os.path.join(HERE, "..", "core", "imbe", "imbe_vec.c")


def bit_order():
    """imbe_bit_order[L - 9][i] from core/imbe/imbe_tab.c: which parameter b[k] frame bit 6 + i belongs to."""
    import re
    with open(os.path.join(HERE, "..", "core", "imbe", "imbe_tab.c")) as f:
        text = f.read()
    body = text[text.index("imbe_bit_order[48][79]"):]
    body = body[body.index("{") + 1:]
    rows = re.findall(r"\{([^{}]*)\}", body[:body.index("};")])
    return [[int(x) for x in r.split(",") if x.strip()] for r in rows]


def synth_frames(n, seed=1):
    """n frames of made-up speech. Syllables of 5-14 frames, each with its own pitch (a jump from the last,
    then a glide), its own spectral shape (every other parameter moving smoothly from one value to another
    across the syllable) and voicing (the low bands voiced, the top ones voiced or not), the gain swelling
    and fading; pauses of 1-6 quiet unvoiced frames, some with a breath of noise."""
    import math
    import random
    rnd = random.Random(seed)
    order = bit_order()
    out = []
    while len(out) < n:
        syl, pause = rnd.randint(5, 14), rnd.randint(1, 6)
        pitch = rnd.uniform(40.0, 140.0)                     # a new talker's pitch, or a jump
        glide = rnd.uniform(-3.0, 3.0)
        peak = rnd.randint(36, 56)
        shape = {}                                           # the syllable's spectrum: parameter -> offset
        top_voiced = rnd.random() < 0.6
        for k in range(syl + pause):
            voiced = k < syl
            pitch = min(190.0, max(25.0, pitch + (glide if voiced else 0.0)))
            b0 = int(pitch)
            L = ((2 * b0 + 81) // 8) * 9254 // 10000
            row = order[L - 9]
            width = {}
            for which in row:
                width[which] = width.get(which, 0) + 1
            b = {}
            for which, w in width.items():
                if w == 1:
                    b[which] = rnd.randint(0, 1)
                    continue
                span = 1 << (w - 1)
                start, end = shape.setdefault(which, (rnd.uniform(-0.6, 0.6), rnd.uniform(-0.6, 0.6)))
                f = min(k, syl - 1) / max(1, syl - 1)       # from the syllable's start to its end, smoothly
                b[which] = max(0, min((1 << w) - 1, int(round(span + (start + (end - start) * f) * span))))
            if 1 in width:                                   # voicing, low bands first
                nv = width[1]
                if voiced:
                    keep = nv if top_voiced else max(1, nv - rnd.randint(1, max(1, nv // 2)))
                    b[1] = ((1 << keep) - 1) << (nv - keep)
                else:
                    b[1] = 0
            if 2 in width:                                   # gain: swell and fade; a pause is quiet
                env = math.sin(math.pi * (k + 0.5) / syl) if voiced else (0.25 if rnd.random() < 0.3 else 0.0)
                b[2] = max(0, min((1 << width[2]) - 1, int(4 + (peak - 4) * env)))
            bits = [0] * 88
            for i in range(6):
                bits[i] = b0 >> (7 - i) & 1
            bits[85], bits[86] = b0 >> 1 & 1, b0 & 1
            seen = {}
            for i, which in enumerate(row):
                c = seen.get(which, 0)
                seen[which] = c + 1
                bits[6 + i] = b[which] >> (width[which] - 1 - c) & 1
            v = 0
            for x in bits:
                v = v << 1 | x
            out.append(v.to_bytes(11, "big") + b"\x00")
            if len(out) == n:
                break
    # some frames as a weak signal leaves them, for the repeat and mute rules: two isolated frames with too
    # many corrected bits (each repeated) and a run of eight (three repeats and a mute, twice: the mute
    # starts the count again)
    for i, errs in [(10, 6), (22, 6)] + [(30 + k, 7) for k in range(8)]:
        if i < len(out):
            out[i] = out[i][:11] + bytes([errs])
    return out


class Recorder(V.NullVocoder):
    """Stands in for the vocoder and keeps what it is given."""

    def __init__(self):
        self.frames = []

    def decode(self, bits88, errs2=0):
        if bits88 is None:
            self.frames.append(bytes(11) + bytes([8]))
        else:
            v = 0
            for b in bits88:
                v = v << 1 | b
            self.frames.append(v.to_bytes(11, "big") + bytes([max(0, min(15, errs2))]))
        return bytes(2 * V.FRAME_SAMPLES), ""


def frames_of(path):
    a = types.SimpleNamespace(rate=19200.0, iq=False, eq="rt880", nac=None, play_unknown=False, sabotage=None,
                              force=False, conceal="default")
    rec = Recorder()
    V.decode_file(path, a, rec)
    return rec.frames


def harmonics(frame):
    """L of a frame, or 0 if its pitch field is not a pitch."""
    v = int.from_bytes(frame[:11], "big")
    bit = lambda i: v >> (87 - i) & 1                         # noqa: E731
    b0 = 0
    for i in (0, 1, 2, 3, 4, 5, 85, 86):
        b0 = b0 << 1 | bit(i)
    return 0 if b0 > 207 else ((2 * b0 + 81) // 8) * 9254 // 10000


def main():
    if len(sys.argv) < (2 if sys.argv[1:2] == ["synth"] else 3):
        print(__doc__)
        return 2
    cmd = sys.argv[1]
    if cmd == "list":
        for path in sys.argv[2:]:
            fr = frames_of(path)
            Ls = [harmonics(f) for f in fr]
            bad = sum(1 for f in fr if f[11] > 5)
            print("%-60s %4d frames  L min %d mean %.1f max %d  invalid pitch %d  errors>5 %d" % (
                os.path.basename(path), len(fr), min([x for x in Ls if x] or [0]),
                sum(Ls) / max(1, len(Ls)), max(Ls or [0]), Ls.count(0), bad))
    elif cmd == "bin":
        with open(sys.argv[2], "wb") as f:
            n = 0
            for path in sys.argv[3:]:
                fr = frames_of(path)
                f.write(b"".join(fr))
                n += len(fr)
        print("wrote %d frames to %s" % (n, sys.argv[2]))
    elif cmd == "synth":
        fr = synth_frames(250, int(sys.argv[2]) if len(sys.argv) > 2 else 1)
        with open(OUT_C, "w") as f:
            f.write("/* SPDX-License-Identifier: GPL-3.0-or-later */\n"
                    "/* Voice frames for the IMBE benchmark and tests: %.1f s of SYNTHETIC speech-like frames (a\n"
                    " * gliding pitch, voiced syllables that swell and fade, pauses), GENERATED by tools/mkimbevec.py\n"
                    " * synth. 11 bytes of information bits, then the number of bits the error correction changed\n"
                    " * (ten frames as a weak signal leaves them, for the repeat and mute rules). Do not edit. */\n"
                    '#include "imbe_vec.h"\n\n'
                    "const uint8_t imbe_vec[][IMBE_VEC_BYTES] = {\n" % (len(fr) * 0.02))
            for x in fr:
                f.write("    { " + ", ".join("0x%02x" % c for c in x) + " },\n")
            f.write("};\nconst int imbe_vec_count = %d;\n" % len(fr))
        print("wrote %d synthetic frames to %s" % (len(fr), os.path.normpath(OUT_C)))
    elif cmd == "c":
        path, first, count, out = sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), sys.argv[5]
        fr = frames_of(path)[first:first + count]
        with open(out, "w") as f:
            f.write("/* Voice frames for the IMBE benchmark and tests: %.1f s of a clear call received by this radio.\n"
                    " * GENERATED by tools/mkimbevec.py (frames %d..%d of one recording). 11 bytes of information\n"
                    " * bits, then the number of bits the error correction changed. Do not edit. */\n"
                    '#include "imbe_vec.h"\n\n'
                    "const uint8_t imbe_vec[][IMBE_VEC_BYTES] = {\n" % (len(fr) * 0.02, first, first + len(fr) - 1))
            for x in fr:
                f.write("    { " + ", ".join("0x%02x" % c for c in x) + " },\n")
            f.write("};\nconst int imbe_vec_count = %d;\n" % len(fr))
        print("wrote %d frames to %s" % (len(fr), out))
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
