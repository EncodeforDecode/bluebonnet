# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""End-to-end tests of trunk following (core/trunk.c, core/trunkrx.c, core/p25vc.c, core/imbe) in the
headless simulator: a control channel on one frequency, voice channels on the others, sound into a WAV file.

    python -m unittest discover -s tools/tests          (from the repository root; needs a C compiler)

The simulator replays SIM_STREAM_FILE while the receiver is on the control channel and the next file of
SIM_VOICE_DIR whenever it is retuned (port/sim/sim_stream.c), in real time, so each test takes as long as
the calls it follows. The signals are made here with the Python reference's generator; the last test uses
the recordings from the radio (captures/, not in git) when they are there.
"""
import array
import math
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import wave

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import p25dec as D                                            # noqa: E402
import p25voice as V                                          # noqa: E402
import p25vc_compare as C                                     # noqa: E402
import simrig                                                 # noqa: E402
import conceal_eval                                           # noqa: E402

CAPTURES = [os.path.join(ROOT, "captures"), os.environ.get("RADTEL_CAPTURES", "")]
NAC, WACN, SYSID = 0x137, 0xBEE09, 0x13E
CLOCK = 0.0029
BASE_HZ = 851006250             # the band plan the synthetic control channel announces: identifier 1, 12.5 kHz steps
TG, TG_ENC, TG_OTHER = 2403, 2450, 999
CH, CH_ENC, CH_OTHER = 0x1000 | 77, 0x1000 | 78, 0x1000 | 79
CODEPLUG = """alias = "TEST"

[[system]]
name = "SYS"
type = "P25"
nac = 0x137
control = [851.3875]

[[zone]]
name = "HOME"
channel = [
  { name = "NOAA WX1", rx = 162.5500, mode = "FM" },
]

[[zone]]
name = "SHERIFF"
system = "SYS"
talkgroup = [
  { id = 2403, name = "SHERIFF DISP" },
  { id = 2450, name = "SHERIFF TAC" },
]
"""


def find_capture(*parts):
    for d in CAPTURES:
        if d and os.path.exists(os.path.join(d, *parts)):
            return os.path.join(d, *parts)
    return None


def write_u16(path, samples):
    with open(path, "wb") as f:
        f.write(struct.pack("<%dH" % len(samples), *[max(0, min(4095, int(v))) for v in samples]))


def control_channel(seconds, grant_s, update_s, opts=0x04):
    """A control channel: the band plan and the site all the time; for the first `grant_s` seconds the full
    grant of TG on CH (service options `opts`), one of TG_ENC marked encrypted and one of a talkgroup the
    codeplug does not have; then until `update_s` only the updates that repeat while a call lasts."""
    cc = 0x1000 | 0x1E
    iden = D.tsbk_body(0x3D, 0x1 << 60 | 100 << 51 | (0x100 | 180) << 42 | 100 << 32 | BASE_HZ // 5)
    net = D.tsbk_body(0x3B, 0x01 << 56 | WACN << 36 | SYSID << 24 | cc << 8 | 0x70)
    rfss = D.tsbk_body(0x3A, 0x01 << 56 | 0x1 << 52 | SYSID << 40 | 1 << 32 | 7 << 24 | cc << 8 | 0x70)
    grant = D.tsbk_body(0x00, opts << 56 | CH << 40 | TG << 24 | 10550075)
    grant_enc = D.tsbk_body(0x00, 0x44 << 56 | CH_ENC << 40 | TG_ENC << 24 | 10550076)
    grant_other = D.tsbk_body(0x00, 0x04 << 56 | CH_OTHER << 40 | TG_OTHER << 24 | 10550077)
    update = D.tsbk_body(0x02, CH << 48 | TG << 32 | CH_ENC << 16 | TG_ENC)
    dibits, t = [], 0.0
    while t < seconds:
        if t < grant_s:
            trio = [[iden, grant, grant_enc], [net, grant_other, grant]][len(dibits) // 360 % 2]
        elif t < update_s:
            trio = [[update, net, rfss], [iden, update, net]][len(dibits) // 360 % 2]
        else:
            trio = [iden, net, rfss]
        dibits += D.build_tsdu(NAC, trio)
        t = len(dibits) / 4800.0
    return D.modulate(dibits, 19200, clock_error=CLOCK, seed=7)


def timeline_control(seconds, segments):
    """A control channel: the band plan and the site all the time, and during each (from, to, kind) of
    `segments` (seconds) the full grant (kind "grant", opcode 0) or the update ("update", opcode 2) of TG on CH."""
    cc = 0x1000 | 0x1E
    iden = D.tsbk_body(0x3D, 0x1 << 60 | 100 << 51 | (0x100 | 180) << 42 | 100 << 32 | BASE_HZ // 5)
    net = D.tsbk_body(0x3B, 0x01 << 56 | WACN << 36 | SYSID << 24 | cc << 8 | 0x70)
    rfss = D.tsbk_body(0x3A, 0x01 << 56 | 0x1 << 52 | SYSID << 40 | 1 << 32 | 7 << 24 | cc << 8 | 0x70)
    said = {"grant": D.tsbk_body(0x00, 0x04 << 56 | CH << 40 | TG << 24 | 10550075),
            "update": D.tsbk_body(0x02, CH << 48 | TG << 32 | CH << 16 | TG)}
    dibits, t = [], 0.0
    while t < seconds:
        msg = next((said[k] for t0, t1, k in segments if t0 <= t < t1), None)
        trio = [iden, net, rfss] if msg is None else [[iden, msg, net], [rfss, msg, iden]][len(dibits) // 360 % 2]
        dibits += D.build_tsdu(NAC, trio)
        t = len(dibits) / 4800.0
    return D.modulate(dibits, 19200, clock_error=CLOCK, seed=7)


def voice_call(ldus, algid=V.ALGID_CLEAR, header=True, talkgroup=TG, seed=5):
    """A call on a voice channel as the radio would sample it from the moment it gets there. Without the
    header the receiver arrives in the middle of the first LDU, as it mostly does."""
    rnd = random.Random(seed)
    dibits, _ = V.synthetic_call(nac=NAC, talkgroup=talkgroup, source=10550075, algid=algid, ldus=ldus, seed=seed)
    if not header:
        dibits = dibits[len(D.build_hdu(NAC, talkgroup)) + 500:]
    stream = [rnd.randrange(4) for _ in range(150)] + dibits + [rnd.randrange(4) for _ in range(200)]
    return D.modulate(stream, 19200, clock_error=CLOCK, seed=seed)


def damaged_call(ldus, bad, seed=5):
    """voice_call() with a header, and the voice frames `bad` (0 = the call's first) hit so hard that their
    error correction gives up: the frames the radio cannot use."""
    rnd = random.Random(seed)
    pool = [V.I.bits_from_hex(h) for h in V.SAMPLE_FRAMES]
    lcw = bytes([0, 0, 0, 0]) + TG.to_bytes(2, "big") + (10550075).to_bytes(3, "big")
    stream = D.build_hdu(NAC, TG)
    for n in range(ldus):
        nine = [pool[(9 * n + k) % len(pool)] for k in range(9)]
        ldu = V.build_voice_ldu(NAC, 0x5, int.from_bytes(lcw, "big"), nine) if n % 2 == 0 \
            else V.build_voice_ldu(NAC, 0xA, V.ALGID_CLEAR << 16, nine)
        for k in range(9):
            if 9 * n + k in bad:
                first = V.I.VOICE_STARTS[k] // 2                             # dibits from the sync, before the status symbols
                for d in range(first, first + 72):
                    if rnd.random() < 0.5:
                        ldu[d + d // 35] ^= rnd.randrange(1, 4)
        stream += ldu
    stream += D.build_tdulc(NAC, bytes([0x4F, 0, 0, 0, 0, 0]) + (10550075).to_bytes(3, "big"))
    stream = [rnd.randrange(4) for _ in range(150)] + stream + [rnd.randrange(4) for _ in range(200)]
    return D.modulate(stream, 19200, clock_error=CLOCK, seed=seed)


def read_wav(path):
    if not os.path.exists(path):
        return array.array("h")
    with wave.open(path, "rb") as w:
        assert (w.getframerate(), w.getnchannels(), w.getsampwidth()) == (8000, 1, 2)
        out = array.array("h")
        out.frombytes(w.readframes(w.getnframes()))
    return out


def envelope(pcm, frame=160):
    return [math.sqrt(sum(v * v for v in pcm[i:i + frame]) / float(frame)) for i in range(0, len(pcm) - frame + 1, frame)]


def best_correlation(a, b, lags=40):
    """Correlation of two loudness envelopes at the lag (in 20 ms frames) where they fit best."""
    best = -1.0
    for lag in range(-lags, lags + 1):
        x, y = (a[lag:], b) if lag >= 0 else (a, b[-lag:])
        n = min(len(x), len(y))
        if n < 25:
            continue
        x, y = x[:n], y[:n]
        mx, my = sum(x) / n, sum(y) / n
        sxx, syy = sum((p - mx) ** 2 for p in x), sum((q - my) ** 2 for q in y)
        if sxx > 0 and syy > 0:
            best = max(best, sum((p - mx) * (q - my) for p, q in zip(x, y)) / math.sqrt(sxx * syy))
    return best


@unittest.skipUnless(shutil.which(simrig.CC), "no C compiler")
class TrunkRx(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="trunkrx_")
        cls.exe = os.path.join(cls.tmp, "sim")
        simrig.build(cls.exe)
        cls.host = os.path.join(cls.tmp, "p25vc_host")
        C.build(cls.host)
        cls.codeplug = os.path.join(cls.tmp, "test.toml")
        with open(cls.codeplug, "w") as f:
            f.write(CODEPLUG)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def rig(self, name, control, voices, extra=None, exe=None):
        """Start the simulator on a control recording and a folder of voice recordings; select the zone's
        "ALL" channel. Returns (sim, path of the WAV it will write)."""
        folder = os.path.join(self.tmp, name)
        vdir = os.path.join(folder, "voice")
        os.makedirs(vdir)
        cc = os.path.join(folder, "control.u16")
        if isinstance(control, str):
            cc = control
        else:
            write_u16(cc, control)
        for i, v in enumerate(voices):
            if isinstance(v, str):
                os.symlink(v, os.path.join(vdir, "%02d.u16" % i))
            else:
                write_u16(os.path.join(vdir, "%02d.u16" % i), v)
        wav = os.path.join(folder, "voice.wav")
        env = {"SIM_STREAM_FILE": cc, "SIM_VOICE_DIR": vdir, "SIM_P25_WAV": wav}
        env.update(extra or {})
        sim = simrig.Sim(exe or self.exe, env=env, cwd=folder)
        self.addCleanup(sim.close)
        sim.push_codeplug(self.codeplug)
        sim.ask("set level 0")                                             # the audio is compared with the bare decoder's
        zone = [z for z in sim.zones() if z[1] == "SHERIFF"]
        self.assertTrue(zone, sim.zones())
        self.assertEqual(zone[0][2], 3)                                    # "SHERIFF ALL" and the two talkgroups
        self.zone = zone[0][0]
        return sim, wav

    def followed(self, sim, timeout=8.0, then_stop=False):
        """Wait until the receiver has been to a voice channel and is back, silent. Returns `trunk`'s fields."""
        went = sim.wait_for("trunk", lambda f: f["rx"] != "off", timeout, every=0.03)
        self.assertIsNotNone(went, sim.ask("trunk") + "\n" + sim.ask("p25"))
        back = sim.wait_for("trunk", lambda f: f["rx"] == "off", 30.0)
        self.assertIsNotNone(back, sim.ask("trunk"))
        if then_stop:
            sim.ask("trunk follow off")                                     # no further calls: only this one is played
        # record first, play afterwards: the call is played once the talkgroup has been quiet for a moment
        back = sim.wait_for("trunk", lambda f: f["rx"] == "off" and f.get("stored", "0") == "0", 30.0)
        self.assertIsNotNone(back, sim.ask("trunk"))
        return went, back

    # ---- the whole loop
    def test_follows_a_clear_call_and_plays_it(self):
        """Control channel -> grant for a talkgroup of the zone -> voice channel, joined after the header ->
        held until an LDU2 says "clear" -> every frame played -> back at the terminator -> the updates
        that linger for two seconds after the call do not take us there again."""
        voice = voice_call(ldus=16, header=False)
        sim, wav = self.rig("clear", control_channel(30.0, grant_s=1.0, update_s=5.2), [voice])
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        t0 = time.time()
        states = []
        f = None
        while time.time() - t0 < 12.0:
            f = sim.fields("trunk")
            if not states or states[-1] != f["rx"]:
                states.append(f["rx"])
                if f["rx"] == "play":
                    self.assertEqual((f["rxtg"], f["rxname"], f["rxfreq"], f["alg"], f["audio"]),
                                     ("2403", "SHERIFF DISP", "851.9687", "80", "0"), f)     # recording: silent until played
                    self.assertEqual((f["state"], f["tg"]), ("active", "2403"))
                    get = sim.fields("get")
                    shot = os.path.join(self.tmp, "clear", "rx.bmp")
                    self.assertEqual(sim.ask("shot " + shot), "ok")
                    self.assertGreater(os.path.getsize(shot), 200000, get)
            if states[-1] == "off" and "play" in states and f.get("stored") == "0" and time.time() - t0 > 7.5:
                break
            time.sleep(0.03)
        self.assertEqual(states, ["off", "wait", "hold", "play", "off", "tail", "off"], f)   # received, then played
        self.assertEqual((f["followed"], f["voiced"], f["encrypted"], f["novoice"], f["last"]), ("1", "1", "0", "0", "ended"), f)
        self.assertEqual((f["bad"], f["dropped"]), ("0", "0"), f)
        self.assertLessEqual(int(f["underruns"]), 1, f)                    # none, but for a hiccup of the test machine
        self.assertIn(f["state"], ("idle", "active"))
        # the sound: exactly what the same decoder makes of the same recording off line
        path = os.path.join(self.tmp, "clear", "voice", "00.u16")
        ref = C.run_firmware(self.host, path, tmp=self.tmp)
        pcm = read_wav(wav)
        self.assertEqual(int(f["frames"]), len(ref.frames))
        self.assertGreaterEqual(len(ref.frames), 15 * 9)
        self.assertEqual(len(pcm), 160 * len(ref.frames))
        self.assertEqual(pcm, ref.pcm)
        self.assertGreater(max(abs(v) for v in pcm), 1000)
        pc = sim.fields("p25pcm")
        self.assertEqual((int(pc["written"]), int(pc["played"]), pc["voice_plays"]), (len(pcm), len(pcm), "1"), pc)
        # and the control channel was being read again afterwards
        p25 = sim.fields("p25")
        self.assertEqual((p25["on"], p25["nac"], p25["freq"]), ("1", "137", "851.387500"))
        self.assertGreater(int(p25["rate"]), 20)

    def test_a_single_talkgroup_channel_and_a_header(self):
        """The channel of one talkgroup; the call is heard from its header, which says "clear" at once."""
        sim, wav = self.rig("single", control_channel(30.0, grant_s=1.0, update_s=2.0), [voice_call(ldus=6)])
        self.assertEqual(sim.ask("sel %d 1" % self.zone), "ok")
        went, back = self.followed(sim)
        self.assertEqual((back["followed"], back["voiced"], back["frames"], back["bad"], back["last"]), ("1", "1", "54", "0", "ended"), back)
        self.assertEqual(len(read_wav(wav)), 54 * 160)

    def test_frames_that_cannot_be_used(self):
        """A call with one frame, three frames and a whole LDU of frames destroyed. The radio plays the
        gaps with look-ahead (core/imbe imbe_conceal): its sound is, sample for sample, what
        tools/tests/conceal_host.c makes of the frames the voice decoder lists for the same recording,
        which is what tools/conceal_eval.py measures. Built with -DTRUNKRX_CONCEAL_REPEAT it repeats frames
        as the IMBE standard does, and that sound is the same host program's too."""
        bad = {12} | {25, 26, 27} | set(range(45, 54))
        voice = damaged_call(ldus=8, bad=bad)
        repeat_exe = os.path.join(self.tmp, "sim_repeat")
        simrig.build(repeat_exe, defines=["-DTRUNKRX_CONCEAL_REPEAT"])
        player = conceal_eval.build(self.tmp)[1]
        sounds = {}
        for mode, exe in (("look", self.exe), ("repeat", repeat_exe)):
            sim, wav = self.rig("bad_" + mode, control_channel(30.0, grant_s=1.0, update_s=2.0), [voice], exe=exe)
            self.assertEqual(sim.ask("sel %d 1" % self.zone), "ok")
            went, back = self.followed(sim)
            path = os.path.join(self.tmp, "bad_" + mode, "voice", "00.u16")
            rows = [line.split() for line in subprocess.run([self.host, path], check=True, capture_output=True, text=True).stdout.splitlines()]
            frames = [r for r in rows if r[0] == "F"]
            self.assertEqual(len(frames), 72)
            unusable = [i for i, r in enumerate(frames) if r[3] == "lost" or int(r[5]) > 5]
            self.assertTrue(bad <= set(unusable), unusable)
            self.assertLessEqual(len(unusable), len(bad) + 4, unusable)     # the error rate may condemn a frame or two after the LDU
            q = os.path.join(self.tmp, "bad_%s.q" % mode)
            with open(q, "wb") as f:
                for r in frames:
                    lost = r[3] == "lost"
                    f.write((bytes(11) if lost else bytes.fromhex(r[3])) + bytes([min(int(r[5]), 8) | (0x40 if lost else 0) | (0x80 if r[6] == "1" else 0)]))
            out = os.path.join(self.tmp, "bad_%s.pcm" % mode)
            played = subprocess.run([player, mode, "-o", out, q], check=True, capture_output=True, text=True).stdout.splitlines()
            ref = array.array("h")
            with open(out, "rb") as f:
                ref.frombytes(f.read())
            pcm = read_wav(wav)
            self.assertEqual(len(pcm), len(ref))
            self.assertEqual(pcm, ref, mode)
            self.assertEqual(int(back["frames"]), len(played))
            self.assertEqual(int(back["bad"]), sum(1 for line in played if line.split()[2] != "0"), back)
            self.assertEqual(back["last"], "ended")
            sounds[mode] = pcm
        self.assertEqual(len(sounds["look"]), len(sounds["repeat"]))
        self.assertNotEqual(sounds["look"], sounds["repeat"])
        self.assertEqual(sounds["look"][:12 * 160], sounds["repeat"][:12 * 160])     # the same until the first gap

    def test_the_other_talkgroup_channel_ignores_the_call(self):
        """The zone's second talkgroup is selected: its only grant says encrypted, the clear call is not its."""
        sim, wav = self.rig("other", control_channel(30.0, grant_s=1.5, update_s=3.0), [voice_call(ldus=4)])
        self.assertEqual(sim.ask("sel %d 2" % self.zone), "ok")
        sim.ask("set enc 1")                                                # encrypted calls are hidden by default
        seen = sim.wait_for("trunk", lambda f: f["state"] == "active", 6.0, every=0.05)
        self.assertIsNotNone(seen, sim.ask("trunk"))
        self.assertEqual((seen["tg"], seen["name"], seen["rx"]), ("2450", "SHERIFF TAC", "off"), seen)
        self.assertIn(" encrypted ", sim.ask("trunk"))
        time.sleep(3.0)
        f = sim.fields("trunk")
        self.assertEqual((f["followed"], f["frames"]), ("0", "0"), f)
        self.assertFalse(os.path.exists(wav))

    # ---- encryption
    def test_an_encrypted_call_is_never_played(self):
        """The grant said clear and the voice channel says otherwise: in the header, or (joined late) in the
        link control's service options and the encryption sync. Left at once, nothing reaches the output,
        and the talkgroup is left alone although its grant keeps coming."""
        for name, header in (("enc_header", True), ("enc_late", False)):
            voice = voice_call(ldus=12, algid=0x84, header=header)
            sim, wav = self.rig(name, control_channel(30.0, grant_s=30.0, update_s=30.0), [voice, voice])
            self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
            went, back = self.followed(sim)
            self.assertEqual((back["followed"], back["voiced"], back["encrypted"], back["frames"], back["last"]),
                             ("1", "0", "1", "0", "encrypted"), (name, back))
            pc = sim.fields("p25pcm")
            self.assertEqual((pc["written"], pc["on"]), ("0", "0"), pc)
            self.assertEqual(len(read_wav(wav)), 0)
            time.sleep(2.5)                                                 # the grant is still there: not gone back to
            f = sim.fields("trunk")
            self.assertEqual((f["followed"], f["rx"]), ("1", "off"), (name, f))
            sim.close()

    def test_clear_is_one_calls_word(self):
        """A clear call whose terminator is lost, and right behind it on the same channel an encrypted one:
        the first is played, the second's header ends the visit, and none of its frames is decoded."""
        rnd = random.Random(9)
        a, _ = V.synthetic_call(nac=NAC, talkgroup=TG, source=10550075, ldus=4)
        b, _ = V.synthetic_call(nac=NAC, talkgroup=TG, source=10550099, algid=0x84, ldus=6)
        stream = [rnd.randrange(4) for _ in range(150)] + a[:len(a) - 216] + b + [rnd.randrange(4) for _ in range(200)]
        voice = D.modulate(stream, 19200, clock_error=CLOCK, seed=9)
        sim, wav = self.rig("two", control_channel(30.0, grant_s=1.0, update_s=2.0), [voice])
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        went, back = self.followed(sim)
        self.assertEqual((back["followed"], back["voiced"], back["encrypted"], back["last"]), ("1", "1", "1", "encrypted"), back)
        self.assertLessEqual(int(back["frames"]), 36)
        self.assertGreaterEqual(int(back["frames"]), 30)                    # the last few were still waiting when we left
        pcm = read_wav(wav)
        self.assertEqual(len(pcm), 160 * int(back["frames"]))
        ref = C.run_firmware(self.host, os.path.join(self.tmp, "two", "voice", "00.u16"), tmp=self.tmp)
        self.assertEqual(pcm, ref.pcm[:len(pcm)])                           # the clear call's sound and nothing else

    def test_a_grant_that_says_encrypted_is_not_followed(self):
        sim, wav = self.rig("enc_grant", control_channel(30.0, grant_s=30.0, update_s=30.0, opts=0x44), [voice_call(ldus=4)])
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        sim.ask("set enc 1")                                                # encrypted calls are hidden by default
        seen = sim.wait_for("trunk", lambda f: f["state"] == "active", 6.0, every=0.05)
        self.assertIsNotNone(seen, sim.ask("trunk"))
        time.sleep(2.5)
        f = sim.fields("trunk")
        self.assertEqual((f["followed"], f["rx"], f["state"]), ("0", "off", "active"), f)
        self.assertEqual(sim.fields("p25pcm")["voice_plays"], "0")

    # ---- nothing there, no sound, switched off
    def test_no_voice_on_the_channel(self):
        """The grant is followed and the channel is empty: back within two seconds, and not again for five
        although the grant repeats."""
        rnd = random.Random(1)
        noise = [2048 + int(rnd.gauss(0, 40)) for _ in range(19200 * 4)]
        sim, wav = self.rig("empty", control_channel(30.0, grant_s=30.0, update_s=30.0), [noise])
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        went = sim.wait_for("trunk", lambda f: f["rx"] != "off", 8.0, every=0.03)
        self.assertIsNotNone(went)
        t0 = time.time()
        back = sim.wait_for("trunk", lambda f: f["rx"] == "off", 5.0, every=0.03)
        self.assertIsNotNone(back)
        self.assertLess(time.time() - t0, 2.2)
        self.assertGreater(time.time() - t0, 1.2)
        self.assertEqual((back["followed"], back["novoice"], back["voiced"], back["last"]), ("1", "1", "0", "novoice"), back)
        time.sleep(3.0)
        self.assertEqual(sim.fields("trunk")["followed"], "1")
        again = sim.wait_for("trunk", lambda f: f["followed"] == "2", 4.0)
        self.assertIsNotNone(again, sim.ask("trunk"))                       # after the five seconds: the grant is still up

    def test_a_port_without_voice_follows_silently(self):
        """hal_p25_voice() says no (the radio before its hardware layer is there): the call is followed and
        counted, shown as received, and nothing is decoded or written."""
        sim, wav = self.rig("mute", control_channel(30.0, grant_s=1.0, update_s=2.0), [voice_call(ldus=6)],
                            extra={"SIM_P25_NO_VOICE": "1"})
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        went, back = self.followed(sim)
        self.assertEqual((back["followed"], back["voiced"], back["frames"], back["audio"], back["last"]), ("1", "1", "54", "0", "ended"), back)
        self.assertEqual(sim.fields("p25pcm")["written"], "0")

    def test_follow_off_only_shows_the_call(self):
        sim, wav = self.rig("off", control_channel(30.0, grant_s=30.0, update_s=30.0), [voice_call(ldus=4)])
        self.assertEqual(sim.ask("trunk follow off"), "ok")
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        seen = sim.wait_for("trunk", lambda f: f["state"] == "active", 6.0, every=0.05)
        self.assertIsNotNone(seen, sim.ask("trunk"))
        time.sleep(1.5)
        f = sim.fields("trunk")
        self.assertEqual((f["follow"], f["followed"], f["rx"], f["tg"]), ("off", "0", "off", "2403"), f)
        # and on again: the next grant is followed; a channel change in the middle of the call ends it at once
        self.assertEqual(sim.ask("trunk follow on"), "ok")
        went = sim.wait_for("trunk", lambda f: f["rx"] in ("hold", "play"), 6.0, every=0.03)
        self.assertIsNotNone(went, sim.ask("trunk"))
        self.assertEqual(sim.ask("sel 0 0"), "ok")
        time.sleep(0.3)
        f = sim.fields("trunk")
        self.assertEqual((f["state"], f["rx"], f["audio"], f["last"]), ("off", "off", "0", "stopped"), f)
        self.assertEqual((sim.fields("p25")["on"], sim.fields("p25pcm")["on"]), ("0", "0"))

    # ---- coming back to a talkgroup
    def watch(self, sim, seconds):
        """`trunk`'s receiver states, one entry per change, for `seconds`; and the last fields."""
        states, f, t0 = [], None, time.time()
        while time.time() - t0 < seconds:
            f = sim.fields("trunk")
            if not states or states[-1] != f["rx"]:
                states.append(f["rx"])
            time.sleep(0.03)
        return states, f

    def test_updates_after_the_call_do_not_bring_it_back(self):
        """The call ends (its terminator) and its updates go on for six seconds more, past the playing of it:
        the radio does not go back to the channel for them (before, it went once the 2.5 s were over, and
        found nothing: 45 of the 63 empty visits of a day's log)."""
        rnd = random.Random(2)
        noise = [2048 + int(rnd.gauss(0, 40)) for _ in range(19200 * 4)]
        control = timeline_control(30.0, [(0.0, 1.0, "grant"), (1.0, 9.5, "update")])
        sim, wav = self.rig("trailing", control, [voice_call(ldus=16, header=False), noise])
        self.assertEqual(sim.ask("trunk log on"), "ok trunk log 1")
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        states, f = self.watch(sim, 14.0)
        self.assertEqual(states, ["off", "wait", "hold", "play", "off", "tail", "off"], f)
        self.assertEqual((f["followed"], f["voiced"], f["novoice"], f["last"]), ("1", "1", "0", "ended"), f)
        visit = [line for line in sim.lines if line.startswith("!visit")]
        self.assertEqual(len(visit), 1, visit)
        self.assertRegex(visit[0], r" why=1 .* ph=1 by=g lag=\d+$")

    def test_a_new_grant_soon_after_the_call_is_followed(self):
        """The call ends; two seconds later a new full grant for the same talkgroup, on the same channel (the
        next transmission on a dispatch talkgroup): it is followed at once, before the first call is played
        (the radio waits PLAY_HOLD_MS for that: it hears nothing while it plays), and both are played in order."""
        control = timeline_control(30.0, [(0.0, 1.0, "grant"), (1.0, 4.0, "update"), (5.6, 6.6, "grant"), (6.6, 9.0, "update")])
        second = voice_call(ldus=6, seed=8)
        sim, wav = self.rig("reply", control, [voice_call(ldus=16, header=False), second])
        self.assertEqual(sim.ask("trunk log on"), "ok trunk log 1")
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        states, f = self.watch(sim, 17.0)
        self.assertEqual((f["followed"], f["voiced"], f["novoice"], f["dropped"], f["stored"]), ("2", "2", "0", "0", "0"), f)
        self.assertEqual(states.count("wait"), 2, states)
        self.assertGreater(states.index("tail"), [i for i, s in enumerate(states) if s == "wait"][1], states)     # recorded, then both played
        visits = [line for line in sim.lines if line.startswith("!visit")]
        self.assertEqual(len(visits), 2, visits)
        self.assertRegex(visits[1], r" why=1 .* ph=1 by=g lag=\d+$")
        self.assertLess(int(visits[1].split("lag=")[1]), 1000)
        pause = len(read_wav(wav)) - 160 * int(f["frames"])                # the two calls' sound, and the short pause between them
        self.assertTrue(0 < pause <= 6 * 160, (pause, f))

    # ---- more than the store holds
    def test_a_call_longer_than_the_store(self):
        """Built with a store of 200 frames (4 s), a call of 40 LDUs (7.2 s): the visit is left when the store is
        full and what it holds is played at once, whole; nothing is dropped (before, the oldest frames were
        thrown away while the call went on: the start of it was lost, and the playing began later)."""
        small = os.path.join(self.tmp, "sim_small")
        simrig.build(small, defines=["-DTRUNKRX_QUEUE=200"])
        control = timeline_control(30.0, [(0.0, 1.0, "grant"), (1.0, 4.0, "update")])
        sim, wav = self.rig("full", control, [voice_call(ldus=40, header=False)], exe=small)
        self.assertEqual(sim.ask("trunk log on"), "ok trunk log 1")
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        states, f = self.watch(sim, 11.0)
        self.assertEqual([s for s in states if s != "off"], ["wait", "hold", "play", "tail"], f)     # (played in the same breath)
        self.assertEqual(states[-1], "off", f)
        self.assertEqual((f["followed"], f["voiced"], f["dropped"], f["stored"], f["last"]), ("1", "1", "0", "0", "full"), f)
        self.assertTrue(180 <= int(f["frames"]) + int(f["trimmed"]) <= 200, f)
        self.assertEqual(len(read_wav(wav)), 160 * int(f["frames"]))
        visit = [line for line in sim.lines if line.startswith("!visit")]
        self.assertEqual(len(visit), 1, visit)
        self.assertIn(" why=8 ", visit[0])

    # ---- the real thing
    def test_recordings(self):
        """The radio's own recordings: a simulcast system's control channel, and a call recorded on a voice channel
        from the moment the receiver arrived. Every clear grant is followed ("trunk follow any": the
        recorded grants are for whoever was talking that minute); the sound that comes out is held against
        tools/p25voice.py's decode of the same recording (mbelib): the same loudness over time."""
        control = find_capture("live_cc_first.u16")
        voice = find_capture("voice_raw", "173124_tg2676_voice.u16")
        if not control or not voice:
            self.skipTest("no recordings in captures/ (set RADTEL_CAPTURES to their folder)")
        sim, wav = self.rig("real", control, [voice])
        self.assertEqual(sim.ask("trunk follow any"), "ok")
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        went, back = self.followed(sim, timeout=25.0, then_stop=True)
        self.assertEqual((back["voiced"], back["encrypted"], back["last"]), ("1", "0", "ended"), back)
        self.assertGreaterEqual(int(back["frames"]), 126)                   # 3.1 s recorded: 16 LDUs, of which at least 14
        self.assertLessEqual(int(back["bad"]), 5)
        pcm = read_wav(wav)
        self.assertEqual(len(pcm), 160 * int(back["frames"]))
        try:
            V.Vocoder.library()
        except V.VocoderUnavailable as e:
            self.skipTest("no mbelib for the reference: %s" % e)
        x, fs, _ = D.load(voice, 19200.0, False)
        ref = C.run_reference(x, fs)
        self.assertGreaterEqual(len(ref.pcm), 100 * 160)
        self.assertGreaterEqual(best_correlation(envelope(pcm), envelope(ref.pcm)), 0.8)


if __name__ == "__main__":
    unittest.main()
