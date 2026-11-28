#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""p25voice: P25 Phase 1 voice (IMBE) out of FM-discriminator audio, on top of p25dec.

    p25voice.py FILE... [-o out.wav]             decode captures (.u16 / .json / .wav as p25dec takes them)
    p25voice.py --iq recording_IF.wav -o v.wav   a stereo WAV is complex baseband: FM-demodulate it first
    p25voice.py --play FILE                      ... and play the result (ffplay / ffmpeg)
    p25voice.py --metrics FILE                   objective speech measures of the decoded audio
    p25voice.py --eq rt880 FILE                  use the saved RT-880 equaliser (default for 19200 Hz .u16/.json)
    p25voice.py --selftest                       synthetic call through modulator, decoder and vocoder

For each call it prints NAC, talkgroup, source unit, encryption, frame counts and error-correction
statistics. Encrypted calls (algorithm ID other than 0x80) are reported and NOT turned into audio.

Stages
  frames      tools/p25dec.py: sync, NID, HDU, LDU1 link control, LDU2 encryption sync, TDU / TDULC
  voice bits  tools/p25_imbe.py: the nine 144-bit voice frames of each LDU, de-interleaved, descrambled,
              Golay(23,12) x4 + Hamming(15,11) x3 -> 88 bits and an error count per frame
  vocoder     mbelib (tools/imbe/, ISC licence), built with cc on first use and called through ctypes:
              88 bits -> 160 samples at 8 kHz. Frames with too many errors are replaced by a repeat of the
              last good frame and, after three repeats in a row, by silence (mbelib's mechanism,
              mbe_processImbe4400Dataf; which frames count as bad: VoiceDecoder._errs2); frames of an LDU
              that never arrived are treated the same way.

Live building blocks (import this file; nothing here opens the radio):
  VoiceStream   feed(samples) with discriminator samples in chunks of any size (19200 Hz from the radio);
                returns events: call_start, audio (PCM for one LDU = 180 ms), encrypted, call_end.
  VoiceDecoder  the same one level up: process_frame(p25dec.Frame) for a caller that runs p25dec itself.
  AudioPlayer   plays 8 kHz PCM as it arrives (ffplay or ffmpeg's AudioToolbox output through a pipe).
  Vocoder       the mbelib wrapper.

    vs, player = VoiceStream(fs=19200, eq=load_equaliser("rt880")), AudioPlayer()
    for chunk in radio_samples():                 # any chunk size
        for ev in vs.feed(chunk):
            if ev.kind == "audio":
                player.write(ev.pcm)
            elif ev.kind in ("call_start", "call_end", "encrypted"):
                print(ev.kind, ev.call.describe())
"""
import argparse
import collections
import ctypes
import json
import math
import os
import queue
import random
import shutil
import struct
import subprocess
import sys
import threading
import time
import wave

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import p25_imbe as I                                          # noqa: E402
import p25_tables as T                                        # noqa: E402
import p25dec as D                                            # noqa: E402
import p25scope as S                                          # noqa: E402

AUDIO_RATE = 8000
FRAME_SAMPLES = 160                    # 20 ms
LDU_SYMBOLS = 864                      # 180 ms, status symbols included
ALGID_CLEAR = 0x80
EQ_RT880 = os.path.join(HERE, "data", "eq_rt880_19k2.json")


# ---------------------------------------------------------------- the vocoder (mbelib through ctypes)

class VocoderUnavailable(RuntimeError):
    pass


class Vocoder:
    """mbelib's IMBE 7200x4400 decoder: 88 bits -> 160 samples (16-bit, 8 kHz).

    uvquality: mbelib's number of noise oscillators per unvoiced band (DSD's default is 3).
    gain: mbelib's own conversion to 16 bits multiplies by 7 and clips; that is the default here."""

    _lib = None

    def __init__(self, uvquality=3, gain=7.0):
        self.lib = self.library()
        self.uvquality, self.gain = uvquality, gain
        self.handle = self.lib.imbe_new()
        if not self.handle:
            raise VocoderUnavailable("imbe_new failed")
        self._out = (ctypes.c_short * FRAME_SAMPLES)()
        self._status = ctypes.create_string_buffer(16)
        self._muted = False

    @staticmethod
    def path():
        return os.path.join(HERE, "imbe", "libimbe.dylib" if sys.platform == "darwin" else "libimbe.so")

    @classmethod
    def library(cls):
        """Loads tools/imbe/libimbe; builds it with tools/imbe/build.sh if it is not there yet."""
        if cls._lib is not None:
            return cls._lib
        path = cls.path()
        if not os.path.exists(path):
            script = os.path.join(HERE, "imbe", "build.sh")
            try:
                done = subprocess.run(["sh", script], capture_output=True, text=True)
            except OSError as e:
                raise VocoderUnavailable("cannot run %s: %s" % (script, e))
            if done.returncode or not os.path.exists(path):
                raise VocoderUnavailable("building the vocoder failed (%s):\n%s%s" % (script, done.stdout, done.stderr))
        try:
            lib = ctypes.CDLL(path)
        except OSError as e:
            raise VocoderUnavailable("cannot load %s: %s (delete it and run tools/imbe/build.sh)" % (path, e))
        lib.imbe_new.restype = ctypes.c_void_p
        lib.imbe_free.argtypes = [ctypes.c_void_p]
        lib.imbe_reset.argtypes = [ctypes.c_void_p]
        lib.imbe_version.restype = ctypes.c_char_p
        lib.imbe_decode.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int, ctypes.c_float,
                                    ctypes.POINTER(ctypes.c_short), ctypes.c_char_p]
        lib.imbe_decode.restype = ctypes.c_int
        lib.imbe_fec.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.POINTER(ctypes.c_int)]
        lib.imbe_fec.restype = ctypes.c_int
        cls._lib = lib
        return lib

    def version(self):
        return self.lib.imbe_version().decode()

    def reset(self):
        self.lib.imbe_reset(self.handle)
        self._muted = False

    def decode(self, bits88, errs2=0):
        """One frame. bits88 = list of 88 bits, or None for a frame that was not received.
        errs2 = corrected information bits (more than 5: mbelib repeats the previous frame).
        Returns (160 samples as bytes (s16le), status) with status "" (used), "R" (repeated) or "M" (muted)."""
        if bits88 is None:
            raw, errs2 = bytes(88), 8
        else:
            raw = bytes(bits88)
        self.lib.imbe_decode(self.handle, raw, errs2, self.uvquality, self.gain, self._out, self._status)
        st = self._status.value
        # mbelib mutes on the fourth repeat and starts over from silent parameters, so the "repeats" that
        # follow a mute are silence too: they are reported as muted until a frame is used again
        st = "M" if b"M" in st or (b"R" in st and self._muted) else "R" if b"R" in st else ""
        self._muted = st == "M"
        return bytes(self._out), st

    def mbelib_fec(self, vectors):
        """mbelib's own error correction of the eight code vectors (integers, as p25_imbe.vectors_from_air
        gives them): (88 bits, errs2, errors in c0). Only for cross-checking p25_imbe."""
        fr = bytearray(8 * 23)
        for v, (c, n) in enumerate(zip(vectors, I.VECTOR_BITS)):
            for b in range(n):
                fr[23 * v + b] = c >> b & 1
        out = ctypes.create_string_buffer(88)
        e0 = ctypes.c_int(0)
        errs2 = self.lib.imbe_fec(bytes(fr), out, ctypes.byref(e0))
        return list(out.raw[:88]), errs2, e0.value

    def close(self):
        if self.handle:
            self.lib.imbe_free(self.handle)
            self.handle = None

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass


class NullVocoder:
    """Stands in when mbelib cannot be built: silence, so that everything but the sound still works."""

    def reset(self):
        pass

    def decode(self, bits88, errs2=0):
        return bytes(2 * FRAME_SAMPLES), ("R" if bits88 is None or errs2 > 5 else "")

    def version(self):
        return "none"

    def close(self):
        pass


# ---------------------------------------------------------------- calls and events

class Call:
    """What is known about one voice transmission, and its statistics."""

    def __init__(self, number, start_sample, fs):
        self.number, self.start_sample, self.end_sample, self.fs = number, start_sample, start_sample, fs
        self.nac = None
        self.talkgroup = self.source = self.target = None
        self.algid = self.keyid = self.mi = None
        self.encrypted = None                # None = not known yet; True / False
        self.lc_says_encrypted = None        # the service options of the link control (a hint only)
        self.emergency = False
        self.hdu = False
        self.ldu1 = self.ldu2 = 0
        self.lc_ok = self.lc_failed = self.es_ok = self.es_failed = 0
        self.frames = 0                      # voice frames received (20 ms each)
        self.lost = 0                        # frames of LDUs that never arrived
        self.played = self.repeated = self.muted = 0
        self.withheld = 0                    # frames not played: encrypted, or encryption never established
        self.fec_errors = 0                  # bits corrected in all received frames
        self.fec_hist = collections.Counter()   # errors per frame -> frames
        self.fec_worst = 0
        self.ended = ""
        self.audio_samples = 0
        self.lc_other = collections.Counter()
        self.b0 = []                         # pitch parameter of every received frame, in order

    @property
    def seconds(self):
        return (self.end_sample - self.start_sample) / float(self.fs)

    def ber(self):
        """Channel bit error rate estimated from the corrections (of 144 bits per frame)."""
        return self.fec_errors / (144.0 * self.frames) if self.frames else 0.0

    def encryption_text(self):
        if self.algid is not None:
            name = T.ALGID_NAMES.get(self.algid, "?")
            if self.algid == ALGID_CLEAR:
                return "clear (algorithm 0x80)"
            return "ENCRYPTED: algorithm 0x%02X (%s), key 0x%04X" % (self.algid, name, self.keyid or 0)
        if self.encrypted:
            return "ENCRYPTED according to the link control's service options (algorithm not received)"
        if self.encrypted is False:
            return "clear according to the link control's service options (no encryption sync decoded)"
        return "encryption not known (no HDU or LDU2 encryption sync received)"

    def describe(self):
        return "call %d: NAC %s talkgroup %s source %s, %s" % (
            self.number, "0x%03X" % self.nac if self.nac is not None else "?",
            self.talkgroup if self.talkgroup is not None else "?", self.source if self.source is not None else "?",
            self.encryption_text())

    def report(self):
        lines = ["%s" % self.describe()]
        lines.append("    at %.2f s, %.2f s long, ended by %s; %sLDU1 x%d, LDU2 x%d; link control decoded %d of %d, "
                     "encryption sync %d of %d" % (
                         self.start_sample / float(self.fs), self.seconds, self.ended or "?", "HDU, " if self.hdu else "",
                         self.ldu1, self.ldu2, self.lc_ok, self.lc_ok + self.lc_failed, self.es_ok, self.es_ok + self.es_failed))
        if self.emergency:
            lines.append("    EMERGENCY flag set in the service options")
        lines.append("    voice frames: %d received, %d lost (their LDU never arrived); %d played, %d replaced by a repeat, "
                     "%d muted, %d withheld" % (self.frames, self.lost, self.played, self.repeated, self.muted, self.withheld))
        if self.frames:
            hist = " ".join("%d:%d" % (k, self.fec_hist[k]) for k in sorted(self.fec_hist))
            clean = self.fec_hist[0]
            lines.append("    FEC: %d bits corrected in %d frames = %.2f per frame, channel bit error rate %.2f %%; "
                         "error-free frames %d (%.0f %%), worst frame %d" % (
                             self.fec_errors, self.frames, self.fec_errors / float(self.frames), 100 * self.ber(),
                             clean, 100.0 * clean / self.frames, self.fec_worst))
            lines.append("    corrected bits per frame -> frames: %s" % hist)
        for text, n in self.lc_other.most_common(4):
            lines.append("    also in the link control: %s (x%d)" % (text, n))
        return "\n".join(lines)


class VoiceEvent:
    """kind: "call_start", "call_update" (talkgroup / source / encryption became known), "audio" (pcm =
    s16le 8 kHz mono for the frames of one LDU), "encrypted" (an LDU that is not played), "call_end".
    frames = the LDU's p25_imbe.VoiceFrame list for "audio" / "encrypted"; sample = position in the stream."""
    __slots__ = ("kind", "call", "pcm", "frames", "sample", "text")

    def __init__(self, kind, call, pcm=b"", frames=None, sample=0, text=""):
        self.kind, self.call, self.pcm, self.frames, self.sample, self.text = kind, call, pcm, frames or [], sample, text

    def __repr__(self):
        return "<VoiceEvent %s call %d %d bytes %s>" % (self.kind, self.call.number if self.call else 0, len(self.pcm), self.text)


# ---------------------------------------------------------------- frames -> audio

class VoiceDecoder:
    """Takes p25dec frames in the order they were sent and returns VoiceEvents.

    Encryption: a frame is only turned into sound once the call is known to be clear, i.e. the HDU or an
    LDU2 said algorithm 0x80. Until then frames are held (at most `hold` LDUs: joining a call late, the
    first LDU2 comes within 360 ms). If the LDU2s of a call cannot be decoded at all, a link control whose
    service options say "not encrypted" is accepted instead. Encrypted frames are counted and dropped.
    play_unknown=True plays held frames anyway when the call ends without an answer (analysis only)."""

    def __init__(self, vocoder=None, play_unknown=False, hold=3, sabotage=None, force=False, conceal="default"):
        if vocoder is None:
            try:
                vocoder = Vocoder()
            except VocoderUnavailable as e:
                sys.stderr.write("p25voice: no vocoder, audio will be silent: %s\n" % e)
                vocoder = NullVocoder()
        self.vocoder = vocoder
        self.play_unknown, self.hold = play_unknown, hold
        self.sabotage, self.force, self.conceal = sabotage, force, conceal
        self.calls = []
        self.call = None
        self.pending = []                    # [(frames, sample)] while the encryption state is unknown
        self.er = 0.0                        # smoothed error rate (OP25 software_imbe_decoder.cc: ER)
        self.last_end = None                 # where the last LDU ended (stream sample)
        self.last_period = None

    # -- extraction

    def extract(self, fr, reader=None):
        """The nine voice frames of an LDU as p25_imbe.VoiceFrame (None where the capture does not hold
        the whole frame). With an equaliser in use, a bad result is tried again through plain
        integrate-and-dump and the better of the two kept (as p25dec does for the link control)."""
        best = self._extract(reader or fr.reader)
        if reader is None and fr.reader.eq is not None:
            got = [f for f in best if f is not None]
            if got and sum(f.errors for f in got) > 2 * len(got):
                plain = D.FrameReader(fr.reader.integ, fr.sample, fr.period, fr.gain, fr.offset)
                if fr.inner_known is not None:
                    plain.inner = min(1.7, max(0.6, fr.inner_known))
                alt = self._extract(plain)
                got2 = [f for f in alt if f is not None]
                if len(got2) == len(got) and sum(f.errors for f in got2) < sum(f.errors for f in got):
                    best = alt
        return best

    def _extract(self, reader):
        out = []
        whole = reader.bits(112, T.LDU_BITS)
        for k in range(I.VOICE_FRAMES):
            s = I.VOICE_STARTS[k]
            bits = whole[s - 112:s - 112 + 144] if whole is not None else reader.bits(s, s + 144)
            if bits is None:
                out.append(None)
            elif self.sabotage == "pn":
                out.append(I.decode_frame(bits, descramble=False))
            elif self.sabotage == "interleave":
                out.append(I.decode_frame(bits, order=list(range(144))))
            elif self.sabotage == "shift":
                out.append(I.decode_frame(bits[2:] + bits[:2]))
            else:
                out.append(I.decode_frame(bits))
        return out

    # -- calls

    def _start(self, sample, fs, nac):
        ev = self._end("a new call") if self.call else []
        self.call = Call(len(self.calls) + 1, sample, fs)
        self.call.nac = nac
        self.calls.append(self.call)
        self.vocoder.reset()
        self.er = 0.0
        self.pending = []
        ev.append(VoiceEvent("call_start", self.call, sample=sample))
        return ev

    def _end(self, why, sample=None):
        call = self.call
        if call is None:
            return []
        ev = []
        if self.pending:
            if self.play_unknown and call.encrypted is None:
                ev += self._flush(play=True)
            else:
                ev += self._flush(play=False)
        call.ended = why
        if sample is not None:
            call.end_sample = max(call.end_sample, sample)
        self.call = None
        self.last_end = None
        ev.append(VoiceEvent("call_end", call, sample=call.end_sample, text=why))
        return ev

    def end_of_input(self):
        return self._end("the end of the input")

    def _synth(self, frames, sample):
        call, pcm = self.call, []
        for f in frames:
            if f is None:
                continue                                      # not in the capture at all (a partial LDU)
            if f.lost:
                data, st = self.vocoder.decode(None)
                call.lost += 1
            else:
                data, st = self.vocoder.decode(f.bits, 0 if self.force else self._errs2(f))
            if st == "M":
                call.muted += 1
            elif st == "R":
                call.repeated += 1
            else:
                call.played += 1
            pcm.append(data)
        data = b"".join(pcm)
        call.audio_samples += len(data) // 2
        return VoiceEvent("audio", call, data, frames, sample)

    def _errs2(self, f):
        """The error figure handed to mbelib: above 5 it repeats the last good frame (and mutes after three
        repeats in a row). Which frames are bad:
          "mbelib"    mbelib's own rule: more than 5 corrected information bits. Weak: half the
                      corrections land on parity bits and are not counted, so a frame whose scrambling
                      is wrong passes one time in four and pure noise one time in twenty.
          "standard"  TIA-102.BABA 7.7 / 7.8 as OP25 software_imbe_decoder.cc decode_fullrate() has them,
                      with ET = all corrected bits and ER = 0.95 ER + 0.000365 ET: repeat if E0 >= 2 or
                      ET >= 10 + 40 ER, mute while ER > 0.0875. Strict where it need not be (at 4 % bit
                      errors E0 >= 2 alone discards a quarter of the frames, nearly all of them correctly
                      decoded) and lax where it should not be (ER raises the ET threshold above what
                      noise produces).
          "default"   mbelib's rule, or ET >= 10, or ER > 0.0875. What Golay and Hamming could correct is
                      played; noise is not (a wrong c0 scrambles c1..c6, which then show 11 corrections
                      or more, and random bits 14)."""
        self.er = 0.95 * self.er + 0.000365 * f.errors
        if self.conceal == "mbelib":
            return f.data_errors
        if self.conceal == "standard":
            bad = self.er > 0.0875 or f.e0 >= 2 or f.errors >= 10 + 40 * self.er
        else:
            bad = self.er > 0.0875 or f.errors >= 10
        return 8 if bad else f.data_errors

    def _flush(self, play):
        ev = []
        for frames, sample in self.pending:
            if play:
                ev.append(self._synth(frames, sample))
            else:
                self.call.withheld += sum(1 for f in frames if f is not None and not f.lost)
        self.pending = []
        return ev

    def _count(self, frames):
        call = self.call
        for f in frames:
            if f is None or f.lost:
                continue
            call.frames += 1
            call.fec_errors += f.errors
            call.fec_hist[f.errors] += 1
            call.fec_worst = max(call.fec_worst, f.errors)
            call.b0.append(I.pitch_b0(f.bits))

    def _route(self, frames, sample):
        """Play, hold or drop the frames of one LDU according to what is known about the call's encryption."""
        call = self.call
        if call.encrypted is True:
            call.withheld += sum(1 for f in frames if f is not None and not f.lost)
            ev = self._flush(play=False)
            return ev + [VoiceEvent("encrypted", call, frames=frames, sample=sample, text=call.encryption_text())]
        if call.encrypted is False:
            return self._flush(play=True) + [self._synth(frames, sample)]
        self.pending.append((frames, sample))
        while len(self.pending) > self.hold:
            old, _ = self.pending.pop(0)
            call.withheld += sum(1 for f in old if f is not None and not f.lost)
        return []

    def _set_algid(self, algid, keyid, mi):
        call = self.call
        changed = call.algid != algid or call.encrypted is None
        call.algid, call.keyid, call.mi = algid, keyid, mi
        call.encrypted = algid != ALGID_CLEAR
        return changed

    # -- the frames

    def process_frame(self, fr, sample=None, fs=None, partial=False):
        """One p25dec.Frame (as p25dec.analyse / decode_frame return them). `sample` = where its sync starts
        in the stream (default fr.sample), `fs` the sample rate. Frames whose NID did not decode are
        ignored. partial=True also uses the voice frames of an LDU that is cut off by the end of the
        capture (offline, short captures). Returns a list of VoiceEvents."""
        if fr.nid is None or fr.conf not in ("good", "assisted"):
            return []
        sample = fr.sample if sample is None else sample
        fs = fs or (self.call.fs if self.call else 19200.0)
        duid, nac, v = fr.nid["duid"], fr.nid["nac"], fr.voice
        end = sample + fr.needed * fr.period
        ev = []
        if duid == 0x0:
            ev += self._start(sample, fs, nac)
            call = self.call
            call.hdu = True
            call.end_sample = end
            if v and v["ok"]:
                call.talkgroup = v["talkgroup"]
                self._set_algid(v["algid"], v["keyid"], v["mi"])
                ev.append(VoiceEvent("call_update", call, sample=sample, text=call.encryption_text()))
            return ev
        if duid in (0x3, 0xF):
            if self.call is None:
                return []
            if duid == 0xF and v and v["ok"]:
                self._link_control(v["lc"])
            return self._end(T.DUID_NAMES[duid], end)
        if duid not in (0x5, 0xA):
            return []
        whole = fr.available >= fr.needed
        if not whole and not partial:
            return []
        # a new call without a header: none running, a long silence since the last LDU, or another NAC
        gap = (sample - self.last_end) / (LDU_SYMBOLS * fr.period) if self.last_end is not None else None
        if self.call is not None and (self.call.nac != nac or (gap is not None and gap > 3.3)):
            ev += self._end("loss of signal" if self.call.nac == nac else "another NAC", self.last_end)
        if self.call is None:
            ev += self._start(sample, fs, nac)
            gap = None
        call = self.call
        frames = self.extract(fr)
        before = (call.talkgroup, call.source, call.encrypted)
        if duid == 0x5:
            call.ldu1 += 1
            if v is not None:
                if v["ok"]:
                    call.lc_ok += 1
                    tg = v["lc"].get("talkgroup") if v["lc"].get("lco") == 0 and "options" in v["lc"] else None
                    if tg is not None and call.talkgroup is not None and tg != call.talkgroup and (call.ldu1 + call.ldu2) > 1:
                        ev += self._end("a change of talkgroup", sample)       # two calls back to back, no TDU seen
                        ev += self._start(sample, fs, nac)
                        call = self.call
                        call.ldu1, call.lc_ok, before, gap = 1, 1, (None, None, None), None
                    self._link_control(v["lc"])
                else:
                    call.lc_failed += 1
        else:
            call.ldu2 += 1
            if v is not None:
                if v["ok"]:
                    call.es_ok += 1
                    self._set_algid(v["algid"], v["keyid"], v["mi"])
                else:
                    call.es_failed += 1
        if call.encrypted is None and call.lc_says_encrypted is not None:
            if call.lc_says_encrypted:
                call.encrypted = True                         # never play on the strength of a guess
            elif call.es_failed >= 2 and call.es_ok == 0:
                call.encrypted = False                        # the LDU2s do not decode: take the link control's word
        if (call.talkgroup, call.source, call.encrypted) != before:
            ev.append(VoiceEvent("call_update", call, sample=sample, text=call.encryption_text()))
        # LDUs that never arrived: let the vocoder repeat / mute across the hole (up to three LDUs)
        if gap is not None and 0.5 < gap <= 3.3:
            missing = [I.VoiceFrame() for _ in range(9 * int(round(gap)))]
            ev += self._route(missing, int(self.last_end))
        self._count(frames)
        ev += self._route(frames, sample)
        call.end_sample = end if whole else sample + fr.available * fr.period
        self.last_end, self.last_period = end, fr.period
        return ev

    def process_orphans(self, frames, sample, fs, nac=None):
        """Voice frames recovered without their LDU's header (read backwards from the sync that follows;
        see VoiceStream). They can only be played with play_unknown, since nothing says they are clear."""
        ev = []
        if self.call is None:
            ev += self._start(sample, fs, nac)
        self._count(frames)
        ev += self._route(frames, sample)
        return ev

    def _link_control(self, lc):
        call = self.call
        lco = lc.get("lco")
        if lco == 0 and "options" in lc:
            call.talkgroup, call.source = lc["talkgroup"], lc["source"]
            call.lc_says_encrypted = bool(lc["options"] & 0x40)
            call.emergency = call.emergency or bool(lc["options"] & 0x80)
        elif lco == 3 and "target" in lc:
            call.target, call.source = lc["target"], lc["source"]
        elif lc.get("text"):
            call.lc_other[lc["text"]] += 1


# ---------------------------------------------------------------- samples -> frames -> audio

class VoiceStream:
    """Discriminator samples in, VoiceEvents out. feed() takes chunks of any length; the result does not
    depend on how the samples were cut into chunks.

    It works through the stream in windows of `window` seconds (default 0.22 s: one LDU of 180 ms plus the
    sync and NID of the frame after it, which is what fixes the LDU's symbol clock). Each window is handed
    to p25dec.analyse(); every frame that lies wholly inside is used, and the next window starts at the
    first frame that does not (or 32 symbols before the end when there is none), so an LDU is never cut
    in two. Audio for an LDU is therefore returned about 40 ms of signal after its last symbol.

    fs       sample rate of the samples (the radio streams 19200 Hz; the nominal figure is fine)
    eq       a p25dec.Equaliser (see load_equaliser), or None
    nac      a NAC known beforehand (weak NIDs are then tried against it); learned otherwise
    partial  offline only: also use LDUs cut off by the start or end of the input
    decoder  a VoiceDecoder to use (default: a new one; kwargs are passed on to it)"""

    def __init__(self, fs=19200.0, eq=None, nac=None, window=0.22, partial=False, decoder=None, **kwargs):
        self.fs = float(fs)
        self.sps = self.fs / D.SYMBOL_RATE
        self.eq, self.nac, self.partial = eq, nac, partial
        self.window = int(round(window * self.fs))
        if self.window < (LDU_SYMBOLS + 110) * self.sps:
            raise ValueError("the window must hold an LDU and the next frame's NID (at least %.3f s)" % ((LDU_SYMBOLS + 110) / D.SYMBOL_RATE))
        self.decoder = decoder or VoiceDecoder(**kwargs)
        self.buf = []
        self.base = 0                        # stream position of buf[0]
        self.last_start = None               # stream position of the last frame used (its sync)
        self.idens = {}
        self.period = None                   # symbol period (samples) measured between syncs
        self.run = []                        # [(sync position, symbols since the run began)] of contiguous frames
        self.nacs = collections.Counter()
        self.stats = collections.Counter()
        self.frames_log = []                 # (sample, DUID name, text) of every frame used
        self.seconds_cpu = 0.0
        self.first = True
        self.voice_end = None                # stream position where the last voice LDU ended

    @property
    def calls(self):
        return self.decoder.calls

    def feed(self, samples):
        """Add samples (any sequence of numbers); returns the VoiceEvents they complete."""
        self.buf.extend(samples)
        out = []
        while len(self.buf) >= self.window:
            out += self._step(self.buf[:self.window], False)
        return out

    def finish(self):
        """The input has ended: decode what is left and close the call."""
        out = []
        if len(self.buf) > 60 * self.sps:
            out += self._step(self.buf, True)
        self.buf = []
        return out + self.decoder.end_of_input()

    def reset(self):
        """The receiver was retuned: forget the samples in hand and close the call. The symbol clock (it is
        the radio's sample clock that is off, not the transmitter's) is kept; the NAC is kept too, so pass
        nac=None afterwards if the new channel belongs to another site."""
        out = self.decoder._end("retuning")
        self.base += len(self.buf)
        self.buf = []
        self.run = []
        self.last_start = None
        return out

    def since_voice(self):
        """Seconds of stream since the last voice LDU ended (None while a call has produced none yet and
        none is running): what a trunk follower compares with its hang time before leaving the channel."""
        end = self.decoder.last_end if self.decoder.last_end is not None else self.voice_end
        if end is None:
            return None
        return max(0.0, (self.base + len(self.buf) - end) / self.fs)

    def _clock(self, start, fr):
        """Keep the symbol period measured over runs of frames that follow each other without a gap (a
        sync is placed to about half a sample, so the longer the baseline the better)."""
        if self.run:
            last, syms, need = self.run[-1]
            n = (start - last) / (self.period or fr.period)
            if abs(n - need) < 2.0 and need:
                self.run.append((start, syms + need, fr.needed))
            else:
                self.run = [(start, 0, fr.needed)]
        else:
            self.run = [(start, 0, fr.needed)]
        self.run = self.run[-12:]
        if len(self.run) >= 3:
            span = self.run[-1][1] - self.run[0][1]
            if span >= 1700:
                p = (self.run[-1][0] - self.run[0][0]) / float(span)
                if abs(p / self.sps - 1) <= D.CLOCK_SPAN:
                    self.period = p

    def _step(self, chunk, final):
        t0 = time.time()
        n = len(chunk)
        r = D.analyse(chunk, self.fs, "", self.idens, nac_assist=self.nac, period_hint=self.period, eq=self.eq)
        self.stats["windows"] += 1
        out, cut = [], None
        margin = 4                                            # symbols past the frame the equaliser looks at
        for fr in r["frames"]:
            start = self.base + fr.sample
            if self.last_start is not None and start < self.last_start + 12 * self.sps:
                continue                                      # used already, in the window before
            if fr.nid is None:                                # the window ends inside the NID
                cut = fr.sample
                break
            if fr.conf not in ("good", "assisted") or not fr.needed:
                continue
            whole = fr.available >= fr.needed + margin or (final and fr.available >= fr.needed)
            if not whole and not final:
                cut = fr.sample
                break
            name = T.DUID_NAMES.get(fr.nid["duid"], "?")
            if self.first and self.partial and abs(fr.rho) >= D.SYNC_STRONG:
                out += self._before(fr, r["integ"], start)
            self.first = False
            if whole or (self.partial and fr.nid["duid"] in (0x5, 0xA)):
                if whole:
                    self._clock(start, fr)
                    if fr.conf == "good":
                        self.nacs[fr.nid["nac"]] += 1
                        top, count = self.nacs.most_common(1)[0]
                        if self.nac is None and count >= 3:
                            self.nac = top
                self.stats[name] += 1
                self.stats["frames"] += 1
                v = fr.voice
                self.frames_log.append((start, name, (v.get("text", "not decoded") if v else "")))
                out += self.decoder.process_frame(fr, start, self.fs, partial=not whole)
                if fr.nid["duid"] in (0x5, 0xA):
                    self.voice_end = start + min(fr.needed, fr.available) * fr.period
                self.last_start = start
            else:
                self.stats["cut off: " + name] += 1
        if cut is None:
            cut = n - int(32 * self.sps)
        else:
            cut = int(cut - 8 * self.sps)
        if cut < n // 8:                                      # always move on
            cut = n - int(32 * self.sps)
        if final:
            cut = n
        self.base += cut
        del self.buf[:cut]
        self.seconds_cpu += time.time() - t0
        return out

    def _before(self, fr, integ, start):
        """Offline, at the very start of the input: the frame before the first sync may have been an LDU
        whose last voice frames are in the capture. Read them backwards from the sync (an LDU is exactly
        864 symbols) and keep those the error correction vouches for: 6 or fewer corrected bits, where
        bits that are not a voice frame need about 14."""
        if fr.sample < 80 * fr.period:
            return []
        reader = D.FrameReader(integ, fr.sample - LDU_SYMBOLS * fr.period, fr.period, fr.gain, fr.offset, fr.reader.eq)
        reader.eq_gain, reader.eq_offset = fr.sync_gain, fr.sync_offset
        reader.inner = fr.reader.inner
        frames = self.decoder._extract(reader)
        frames = [f if f is not None and f.errors <= 6 else None for f in frames]
        if not any(frames):
            return []
        self.stats["voice frames before the first sync"] += sum(1 for f in frames if f)
        self.frames_log.append((start - LDU_SYMBOLS * fr.period, "LDU?", "frame before the first sync: voice frames %s recovered" % (
            ",".join(str(k + 1) for k, f in enumerate(frames) if f))))
        return self.decoder.process_orphans(frames, start - LDU_SYMBOLS * fr.period, self.fs, fr.nid["nac"])


def load_equaliser(name):
    """"rt880" = the equaliser saved for the RT-880's 19200 Hz stream; else a file written by
    p25dec --save-eq. Returns a p25dec.Equaliser, or None for "none" / a missing rt880 file."""
    if not name or name == "none":
        return None
    path = EQ_RT880 if name == "rt880" else name
    if name == "rt880" and not os.path.exists(path):
        return None
    return D.Equaliser.from_json(json.load(open(path)))


# ---------------------------------------------------------------- playing 8 kHz PCM as it arrives

class AudioPlayer:
    """Plays s16le mono PCM written to it, through a child process fed by a pipe:
    ffplay (SDL audio, started with its input buffering off) or, failing that, ffmpeg writing to the
    AudioToolbox output device. write() never blocks the caller: a thread drains a queue into the pipe.
    Latency is the player's own output buffer (about 0.1 s); the audio arrives in 180 ms pieces anyway."""

    def __init__(self, rate=AUDIO_RATE, volume=100, backend=None):
        self.rate = rate
        self.proc = None
        self.backend = None
        ffplay, ffmpeg = self.find("ffplay"), self.find("ffmpeg")
        if backend in (None, "ffplay") and ffplay:
            cmd = [ffplay, "-hide_banner", "-loglevel", "error", "-nodisp", "-autoexit", "-fflags", "nobuffer",
                   "-flags", "low_delay", "-probesize", "32", "-analyzeduration", "0", "-volume", str(volume),
                   "-f", "s16le", "-ar", str(rate), "-ch_layout", "mono", "-i", "pipe:0"]
            self.backend = "ffplay"
        elif backend in (None, "ffmpeg") and ffmpeg:
            cmd = [ffmpeg, "-hide_banner", "-loglevel", "error", "-fflags", "nobuffer", "-f", "s16le", "-ar", str(rate),
                   "-ac", "1", "-i", "pipe:0", "-filter:a", "volume=%.2f" % (volume / 100.0), "-f", "audiotoolbox", "-"]
            self.backend = "ffmpeg"
        else:
            raise RuntimeError("no audio player: neither ffplay nor ffmpeg found (looked in PATH and /opt/homebrew/bin)")
        self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        self.q = queue.Queue()
        self.written = 0
        self.thread = threading.Thread(target=self._pump, daemon=True)
        self.thread.start()

    @staticmethod
    def find(name):
        return shutil.which(name) or next((p for p in ("/opt/homebrew/bin/" + name, "/usr/local/bin/" + name) if os.path.exists(p)), None)

    def _pump(self):
        while True:
            data = self.q.get()
            if data is None:
                break
            try:
                self.proc.stdin.write(data)
                self.proc.stdin.flush()
            except (BrokenPipeError, ValueError, OSError):
                break

    def write(self, pcm):
        if pcm and self.proc and self.proc.poll() is None:
            self.q.put(pcm)
            self.written += len(pcm) // 2

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def close(self, wait=True):
        """wait=True lets everything written play out first."""
        if not self.proc:
            return ""
        self.q.put(None)
        self.thread.join(timeout=5)
        try:
            self.proc.stdin.close()
        except OSError:
            pass
        try:
            self.proc.wait(timeout=(self.written / float(self.rate) + 5) if wait else 0.2)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        err = self.proc.stderr.read().decode(errors="replace").replace("\x1b[2K", "").strip()
        self.proc = None
        return err


def write_wav(path, pcm, rate=AUDIO_RATE):
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(pcm)


# ---------------------------------------------------------------- is it speech? objective measures

def speech_metrics(pcm, rate=AUDIO_RATE):
    """Measures on 16-bit mono audio that separate speech from noise and from silence, without listening:

    active            share of 20 ms frames within 35 dB of the loudest tenth (speech has pauses: 0.3-0.9)
    below_1k          share of the active frames' energy under 1 kHz (speech: most of it; white noise: 0.25)
    centroid_hz       spectral centroid of the active frames (speech 400-1200 Hz; white noise 2000)
    flatness          spectral flatness, geometric / arithmetic mean of the spectrum (noise -> 1, speech << 1)
    voiced            share of active frames with a clear pitch: autocorrelation peak >= 0.5 at 2.5-12.5 ms
    pitch_hz          median pitch of the voiced frames
    pitch_jump        median |change| of pitch between neighbouring voiced frames, relative (speech: a few %;
                      chance peaks in noise: tens of %)
    harmonic          median autocorrelation peak of the active frames (1 = perfectly periodic)
    syllabic          share of the envelope's modulation energy (0.5-25 Hz) that lies at 2-8 Hz, the
                      syllable rate of speech (speech > 0.5; steady noise or tone: the band's share, 0.24)
    env_depth         standard deviation of the frame level in dB over active frames (speech 6-12; noise 1)
    vuv_per_s         voiced <-> unvoiced changes per second of active signal (speech 2-10)
    flux_db           median change of the spectrum's shape (eight bands, dB rms, level removed) from one
                      20 ms frame to the next over active frames: speech moves slowly, frames synthesised
                      from random parameters jump
    clipped           share of samples at full scale"""
    n = len(pcm) // 2
    x = struct.unpack("<%dh" % n, pcm[:2 * n])
    hop = rate // 50
    win = 2 * hop
    out = {"seconds": n / float(rate), "peak": max((abs(v) for v in x), default=0)}
    if n:
        out["clipped"] = sum(1 for v in x if abs(v) >= 32760) / float(n)
    frames = [x[i:i + hop] for i in range(0, n - hop + 1, hop)]
    if len(frames) < 25:
        return out
    energy = [sum(v * v for v in f) / float(hop) for f in frames]
    out["rms"] = math.sqrt(sum(energy) / len(energy))
    top = sorted(energy)[int(len(energy) * 0.9)]
    if top <= 0:
        out["active"] = 0.0
        return out
    floor = top * 10 ** -3.5
    act = [e > floor for e in energy]
    out["active"] = sum(act) / float(len(act))
    # spectrum of the active frames (256-point periodograms, Hann)
    nfft = 256
    hann = [0.5 - 0.5 * math.cos(2 * math.pi * i / nfft) for i in range(nfft)]
    psd, used = [0.0] * (nfft // 2), 0
    for i in range(0, n - nfft, nfft // 2):
        if not act[min(len(act) - 1, (i + nfft // 2) // hop)]:
            continue
        re = [x[i + k] * hann[k] for k in range(nfft)]
        im = [0.0] * nfft
        S.fft(re, im)
        for k in range(nfft // 2):
            psd[k] += re[k] * re[k] + im[k] * im[k]
        used += 1
    if used:
        psd[0] = 0.0
        total = sum(psd) or 1.0
        hz = rate / float(nfft)
        out["below_1k"] = sum(psd[:int(1000 / hz)]) / total
        out["below_2k"] = sum(psd[:int(2000 / hz)]) / total
        out["centroid_hz"] = sum(k * hz * p for k, p in enumerate(psd)) / total
        body = [p / used for p in psd[int(200 / hz):int(3400 / hz)] if p > 0]
        if body:
            out["flatness"] = math.exp(sum(math.log(p) for p in body) / len(body)) / (sum(body) / len(body))
    # how fast the spectrum's shape changes: eight bands of 500 Hz per 20 ms frame
    shapes = []
    for j, f in enumerate(frames):
        if not act[j]:
            shapes.append(None)
            continue
        re = [f[k] * hann[(k * nfft) // hop] for k in range(hop)] + [0.0] * (nfft - hop)
        im = [0.0] * nfft
        S.fft(re, im)
        p = [re[k] * re[k] + im[k] * im[k] for k in range(nfft // 2)]
        bands = [10 * math.log10(sum(p[b * 16:b * 16 + 16]) + 1.0) for b in range(8)]
        m = sum(bands) / 8.0
        shapes.append([v - m for v in bands])
    flux = [math.sqrt(sum((p - q) ** 2 for p, q in zip(a, b)) / 8.0) for a, b in zip(shapes, shapes[1:]) if a and b]
    if flux:
        out["flux_db"] = sorted(flux)[len(flux) // 2]
    # pitch by autocorrelation, 40 ms windows every 20 ms
    lo, hi = int(rate * 0.0025), int(rate * 0.0125)
    peaks, pitches, track = [], [], []
    for j in range(len(frames) - 1):
        if not act[j]:
            track.append(None)
            continue
        seg = x[j * hop:j * hop + win]
        m = sum(seg) / float(len(seg))
        seg = [v - m for v in seg]
        best, lag = 0.0, 0
        for l in range(lo, hi + 1):
            a, b = seg[:win - l], seg[l:]
            den = math.sqrt(sum(v * v for v in a) * sum(v * v for v in b))
            if den > 0:
                c = sum(p * q for p, q in zip(a, b)) / den
                if c > best:
                    best, lag = c, l
        peaks.append(best)
        if best >= 0.5:
            pitches.append(rate / float(lag))
            track.append(rate / float(lag))
        else:
            track.append(0.0)
    if peaks:
        out["harmonic"] = sorted(peaks)[len(peaks) // 2]
        out["voiced"] = len(pitches) / float(len(peaks))
    if pitches:
        out["pitch_hz"] = sorted(pitches)[len(pitches) // 2]
        jumps = [abs(b - a) / a for a, b in zip(track, track[1:]) if a and b]
        if jumps:
            out["pitch_jump"] = sorted(jumps)[len(jumps) // 2]
    changes = sum(1 for a, b in zip(track, track[1:]) if a is not None and b is not None and bool(a) != bool(b))
    active_s = sum(act) * hop / float(rate)
    if active_s > 0:
        out["vuv_per_s"] = changes / active_s
    # envelope: level per 20 ms frame, its depth, and where its modulation energy lies
    db = [10 * math.log10(e + 1.0) for e, a in zip(energy, act) if a]
    if len(db) > 10:
        m = sum(db) / len(db)
        out["env_depth"] = math.sqrt(sum((v - m) ** 2 for v in db) / len(db))
    env = [math.sqrt(e) for e in energy]
    seg_len, acc, count = 256, None, 0                        # 5.12 s segments of the 50 Hz envelope
    if len(env) < seg_len:
        seg_len = 1 << (len(env).bit_length() - 1)
    w = [0.5 - 0.5 * math.cos(2 * math.pi * i / seg_len) for i in range(seg_len)]
    for i in range(0, len(env) - seg_len + 1, seg_len // 2):
        seg = env[i:i + seg_len]
        m = sum(seg) / seg_len
        re = [(v - m) * w[k] for k, v in enumerate(seg)]
        im = [0.0] * seg_len
        S.fft(re, im)
        p = [re[k] * re[k] + im[k] * im[k] for k in range(seg_len // 2)]
        acc = p if acc is None else [a + b for a, b in zip(acc, p)]
        count += 1
    if acc:
        hz = 50.0 / seg_len
        band = sum(acc[int(math.ceil(0.5 / hz)):int(25 / hz)]) or 1.0
        out["syllabic"] = sum(acc[int(math.ceil(2 / hz)):int(8 / hz) + 1]) / band
    return out


def parameter_metrics(b0):
    """Speech structure in the bit stream itself, before any vocoder: b0 = the pitch parameter of each
    frame in order (p25_imbe.pitch_b0).
    valid       share of frames whose b0 is a pitch (0..207) or the silence code (216..219); random bits: 0.83
    silence     share of silence frames
    pitch_hz    median fundamental of the pitch frames
    b0_step     median |b0 - previous b0| between neighbouring pitch frames. A talker's pitch moves a few
                steps per 20 ms; random bits give about 60."""
    out = {"frames": len(b0)}
    if not b0:
        return out
    pitch = [v for v in b0 if v <= 207]
    out["valid"] = (len(pitch) + sum(1 for v in b0 if 216 <= v <= 219)) / float(len(b0))
    out["silence"] = sum(1 for v in b0 if 216 <= v <= 219) / float(len(b0))
    if pitch:
        out["pitch_hz"] = I.pitch_hz(sorted(pitch)[len(pitch) // 2])
    steps = sorted(abs(b - a) for a, b in zip(b0, b0[1:]) if a <= 207 and b <= 207)
    if steps:
        out["b0_step"] = steps[len(steps) // 2]
        out["b0_step_mean"] = sum(steps) / float(len(steps))
    return out


def parameter_text(m):
    return "  ".join("%s %s" % (k, ("%d" if k == "frames" else "%.0f" if k == "pitch_hz" else "%.2f") % m[k])
                     for k in ("frames", "valid", "silence", "pitch_hz", "b0_step", "b0_step_mean") if k in m)


METRIC_ORDER = ["seconds", "rms", "peak", "clipped", "active", "below_1k", "below_2k", "centroid_hz", "flatness", "voiced", "pitch_hz",
                "pitch_jump", "harmonic", "syllabic", "env_depth", "vuv_per_s", "flux_db"]


def metrics_text(m):
    return "  ".join("%s %s" % (k, ("%.0f" if k in ("rms", "peak", "centroid_hz", "pitch_hz") else "%.4f" if k == "clipped" else "%.2f") % m[k])
                     for k in METRIC_ORDER if k in m)


# ---------------------------------------------------------------- synthetic LDUs (tests, self-test)

def build_voice_ldu(nac, duid, payload_int, frames88):
    """An LDU1 (payload = 72-bit link control) or LDU2 (96 bits: MI, ALGID, KID) carrying nine IMBE frames
    (each a list of 88 bits). The counterpart of p25dec.build_ldu, whose voice bits are random.
    Returns dibits as sent (status symbols included)."""
    if duid == 0x5:
        word = T.rs_encode([payload_int >> (66 - 6 * i) & 63 for i in range(12)], 12)
    else:
        word = T.rs_encode([payload_int >> (90 - 6 * i) & 63 for i in range(16)], 8)
    bits = [0] * (T.LDU_BITS - 112)
    for i, start in enumerate(T.LDU_LC_STARTS):
        chunk = []
        for hb in word[4 * i:4 * i + 4]:
            chunk += D.int_bits(hb << 4 | T.HMG1063_ENC[hb], 10)
        bits[start - 112:start - 112 + 40] = chunk
    for k, f in enumerate(frames88):
        s = I.VOICE_STARTS[k] - 112
        bits[s:s + 144] = I.encode_frame(f)
    return D.build_frame(nac, duid, D.bits_to_dibits(bits))


# Nine consecutive voice frames (88 bits each, as hex) received error-free in the public recording
# P25-C4FM-VC_IF.wav (Signal Identification Wiki), LDU1 at 2.30 s: real speech parameters for the tests.
SAMPLE_FRAMES = [
    "198A7B735D28040A0BE85A", "124CE7472BC50C0E8817BF", "2ABFA02A8E5D02E7894702",
    "9753FAC25E31F7FDEBD35F", "7F2C642CBE438008EF24A0", "6B5E60D1F808FFFA916B51",
    "6EDB8647738AE1DE6052FA", "5668CC567F9A80288CA22D", "52587B01A89E902326E052",
]


def synthetic_call(nac=0x293, talkgroup=11825, source=1234567, algid=ALGID_CLEAR, ldus=4, frames=None, seed=5):
    """HDU + `ldus` LDUs (1, 2, 1, ...) + TDULC as dibits, and the list of 88-bit frames that went in."""
    rnd = random.Random(seed)
    pool = [I.bits_from_hex(h) for h in SAMPLE_FRAMES] if frames is None else frames
    lcw = bytes([0x00, 0x00, 0x40 if algid != ALGID_CLEAR else 0x00, 0x00]) + talkgroup.to_bytes(2, "big") + source.to_bytes(3, "big")
    stream = D.build_hdu(nac, talkgroup, algid=algid, keyid=0x1234 if algid != ALGID_CLEAR else 0)
    sent = []
    for n in range(ldus):
        nine = [pool[(9 * n + k) % len(pool)] if pool else [rnd.getrandbits(1) for _ in range(88)] for k in range(9)]
        sent += nine
        if n % 2 == 0:
            stream += build_voice_ldu(nac, 0x5, int.from_bytes(lcw, "big"), nine)
        else:
            stream += build_voice_ldu(nac, 0xA, algid << 16 | (0x1234 if algid != ALGID_CLEAR else 0), nine)
    stream += D.build_tdulc(nac, bytes([0x4F, 0, 0, 0, 0, 0]) + source.to_bytes(3, "big"))
    return stream, sent


def selftest():
    failed = 0

    def check(name, ok, detail=""):
        nonlocal failed
        print("  %-6s %s%s" % ("ok" if ok else "FAILED", name, "  [%s]" % detail if detail and not ok else ""))
        failed += not ok

    print("1. tables (p25_imbe.verify)")
    for name, ok, detail in I.verify():
        check(name, ok, detail if not ok else "")
    print("2. vocoder")
    try:
        voc = Vocoder()
        check("mbelib %s built and loaded (%s)" % (voc.version(), Vocoder.path()), True)
    except VocoderUnavailable as e:
        check("mbelib", False, str(e))
        voc = None
    print("3. a synthetic clear call at 19200 Hz, sample clock 0.3 % off, fed in 1000-sample chunks")
    dibits, sent = synthetic_call(ldus=6)
    x = D.modulate(dibits, 19200.0, noise=6.0, clock_error=0.003, skip_symbols=-40.0)
    vs = VoiceStream(19200.0)
    pcm, got = b"", []
    t = time.time()
    for i in range(0, len(x), 1000):
        for ev in vs.feed(x[i:i + 1000]):
            if ev.kind == "audio":
                pcm += ev.pcm
                got += [f.bits for f in ev.frames]
    for ev in vs.finish():
        pcm += ev.pcm
    el = time.time() - t
    call = vs.calls[0] if vs.calls else None
    check("one call, talkgroup 11825, source 1234567, clear", bool(call) and len(vs.calls) == 1 and call.talkgroup == 11825
          and call.source == 1234567 and call.algid == ALGID_CLEAR, call.describe() if call else "no call")
    check("all %d voice frames come back bit-exact, no corrections" % len(sent), got == sent and call.fec_errors == 0)
    check("%d samples of audio (%.2f s), %.2f s to decode %.2f s of signal = %.1f x real time" % (
        len(pcm) // 2, len(pcm) / 16000.0, el, len(x) / 19200.0, len(x) / 19200.0 / el), len(pcm) == 2 * 160 * len(sent))
    if voc:
        m = speech_metrics(pcm)
        check("the audio is not silence (rms %.0f)" % m.get("rms", 0), m.get("rms", 0) > 100)
    print("4. the same call encrypted (algorithm 0x84): reported, no audio")
    dibits, sent = synthetic_call(algid=0x84, ldus=4)
    vs = VoiceStream(19200.0)
    evs = vs.feed(D.modulate(dibits, 19200.0, noise=6.0, skip_symbols=-40.0)) + vs.finish()
    call = vs.calls[0]
    check("algorithm 0x84 seen, %d frames withheld, no audio" % call.withheld,
          call.algid == 0x84 and call.withheld == len(sent) and not any(ev.pcm for ev in evs), call.describe())
    print("selftest: %s" % ("all passed" if not failed else "%d FAILED" % failed))
    return 1 if failed else 0


# ---------------------------------------------------------------- command line

def decode_file(path, a, vocoder):
    x, fs, meta = D.load(path, a.rate, a.iq)
    name = a.eq
    if name == "auto":
        name = "rt880" if (not path.lower().endswith(".wav") and abs(fs - 19200) < 1) else "none"
    eq = load_equaliser(name)
    dec = VoiceDecoder(vocoder, play_unknown=a.play_unknown, sabotage=a.sabotage, force=a.force, conceal=a.conceal)
    vs = VoiceStream(fs, eq=eq, nac=a.nac, partial=True, decoder=dec)
    events = []
    t0 = time.time()
    step = int(fs * 0.1)                                      # as a live stream would deliver it
    for i in range(0, len(x), step):
        events += vs.feed(x[i:i + step])
    events += vs.finish()
    return vs, events, len(x) / fs, time.time() - t0, (eq is not None)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="*", help="captures: .json / .u16 from the radio, or .wav")
    ap.add_argument("-o", "--out", help="WAV to write (8 kHz, 16 bit, mono); default: <first file>_voice.wav when there is audio")
    ap.add_argument("--rate", type=float, help="sample rate override (Hz)")
    ap.add_argument("--iq", action="store_true", help="stereo WAV = complex baseband (I, Q): FM-demodulate first")
    ap.add_argument("--nac", type=lambda s: int(s, 16), help="NAC known beforehand (hex)")
    ap.add_argument("--eq", default="auto", metavar="FILE|rt880|none",
                    help="equaliser: a p25dec --save-eq file, the saved RT-880 one, or none (default: rt880 for 19200 Hz radio captures)")
    ap.add_argument("--play", action="store_true", help="play the decoded audio")
    ap.add_argument("--gap", type=float, default=0.25, help="silence between calls in the WAV, seconds (default 0.25)")
    ap.add_argument("--metrics", action="store_true", help="print objective speech measures of the decoded audio")
    ap.add_argument("--frames", action="store_true", help="list every frame used and every voice frame's error count")
    ap.add_argument("--play-unknown", action="store_true",
                    help="also synthesise calls whose encryption state was never received (default: withheld)")
    ap.add_argument("--sabotage", choices=("pn", "interleave", "shift"),
                    help="deliberately decode wrongly, to show what that gives: no descrambling / no de-interleaving / one dibit late")
    ap.add_argument("--force", action="store_true", help="synthesise every frame however many errors it has (no repeat / mute)")
    ap.add_argument("--conceal", choices=("default", "mbelib", "standard"), default="default",
                    help="which frames are replaced by a repeat (see VoiceDecoder._errs2)")
    ap.add_argument("--selftest", action="store_true", help="synthetic call through modulator, decoder and vocoder")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.files:
        ap.print_usage()
        return 2
    try:
        vocoder = Vocoder()
        print("vocoder: mbelib %s (%s)" % (vocoder.version(), os.path.relpath(Vocoder.path())))
    except VocoderUnavailable as e:
        print("vocoder: NOT AVAILABLE, the audio will be silence: %s" % e)
        vocoder = NullVocoder()
    silence = bytes(2 * int(a.gap * AUDIO_RATE))
    pcm_all, total_audio, total_cpu = [], 0.0, 0.0
    for path in a.files:
        try:
            vs, events, seconds, cpu, used_eq = decode_file(path, a, vocoder)
        except Exception as e:                                # a bad file must not stop the batch
            print("== %s\n  cannot decode: %s" % (path, e))
            continue
        total_audio += seconds
        total_cpu += cpu
        st = vs.stats
        print("== %s" % path)
        kinds = "  ".join("%s x%d" % (k, st[k]) for k in ("HDU", "LDU1", "LDU2", "TDU", "TDULC", "TSBK/TSDU", "PDU") if st[k])
        print("  %.2f s at %.0f Hz%s; frames used: %s; decoded in %.2f s = %.1f x real time%s" % (
            seconds, vs.fs, ", RT-880 equaliser" if used_eq else "", kinds or "none", cpu, seconds / cpu if cpu else 0,
            "; symbol clock %.2f/s" % (vs.fs / vs.period) if vs.period else ""))
        for k in sorted(st):
            if k.startswith("cut off") or k.startswith("voice frames before"):
                print("  %s: %d" % (k, st[k]))
        if a.frames:
            for sample, name, text in vs.frames_log:
                print("    %8.3f s  %-6s %s" % (sample / vs.fs, name, text))
        if not vs.calls:
            print("  no voice frames (no LDU with a decodable NID lies wholly in this capture)")
        per_call = collections.OrderedDict((c.number, []) for c in vs.calls)
        for ev in events:
            if ev.kind == "audio":
                per_call[ev.call.number].append(ev.pcm)
            if a.frames and ev.kind in ("audio", "encrypted"):
                print("    %8.3f s  voice  corrected bits per frame: %s%s" % (
                    ev.sample / vs.fs, " ".join("-" if f is None else "lost" if f.lost else str(f.errors) for f in ev.frames),
                    "  (not played)" if ev.kind == "encrypted" else ""))
        for c in vs.calls:
            print("  " + c.report().replace("\n", "\n  "))
            data = b"".join(per_call[c.number])
            if a.metrics and c.b0:
                print("      pitch parameter of the received frames: " + parameter_text(parameter_metrics(c.b0)))
            if data:
                if a.metrics:
                    print("      audio: " + metrics_text(speech_metrics(data)))
                pcm_all.append(data)
            elif c.encrypted:
                print("      not played: the call is encrypted")
            elif c.withheld:
                print("      not played: nothing received says this call is clear (--play-unknown synthesises it anyway)")
    pcm = silence.join(pcm_all)
    if len(a.files) > 1 and total_cpu:
        print("== total: %.2f s of signal decoded in %.2f s = %.1f x real time" % (total_audio, total_cpu, total_audio / total_cpu))
    if pcm:
        out = a.out or os.path.splitext(a.files[0])[0] + "_voice.wav"
        write_wav(out, pcm)
        print("wrote %s: %.2f s of audio in %d call(s)" % (out, len(pcm) / 2.0 / AUDIO_RATE, len(pcm_all)))
        if a.metrics and len(pcm_all) > 1:
            print("  all audio: " + metrics_text(speech_metrics(b"".join(pcm_all))))
        if a.play:
            player = AudioPlayer()
            print("playing through %s ..." % player.backend)
            player.write(pcm)
            err = player.close(wait=True)
            if err:
                print("  player: %s" % err)
    else:
        print("no audio decoded%s" % (" (nothing to play)" if a.play else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
