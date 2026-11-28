# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""End-to-end tests of following a P25 Phase 2 (TDMA) call (core/trunk.c, core/trunkrx.c, core/p25p2.c,
core/imbe with the AMBE+2 dequantiser) in the headless simulator, as tools/tests/test_trunkrx.py does for
Phase 1: a control channel that announces a two-slot band plan and grants a channel of it, the voice
channel as a recording, the sound into a WAV file.

    python -m unittest discover -s tools/tests          (from the repository root; needs a C compiler and numpy)

The network is the real one the only real recording is of (a statewide system: WACN BEE00, system 1A7, NAC 1A0,
talkgroup 20067 on channel 356B = 770.66875 MHz, slot 1), so the same control channel serves the generated
calls and, when captures/ is there (not in git; RADTEL_CAPTURES), the recording made through the radio.
The simulator plays in real time: each test takes as long as the call it follows, and the playing of it.
"""
import array
import os
import shutil
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import p25dec as D1                                           # noqa: E402
import p25p2 as D                                             # noqa: E402
import p25p2_compare as C                                     # noqa: E402
import simrig                                                 # noqa: E402
from test_trunkrx import CLOCK, read_wav, write_u16           # noqa: E402

CAPTURES = [os.path.join(ROOT, "captures"), os.environ.get("RADTEL_CAPTURES", "")]
NAC, WACN, SYSID = 0x1A0, 0xBEE00, 0x1A7
TG, TG_ENC, SRC = 20067, 20068, 4165974
BASE_FDMA, BASE_TDMA = 851006250, 762006250      # identifier 1: FDMA; identifier 3: the 700 MHz plan, two slots a carrier
CH_SLOT0, CH_SLOT1 = 0x3000 | 0x56A, 0x3000 | 0x56B          # the same carrier, 770.66875 MHz: its two logical channels
CODEPLUG = """alias = "TEST"

[[system]]
name = "STATEWIDE"
type = "P25"
nac = 0x1A0
control = [770.34375]

[[zone]]
name = "HOME"
channel = [
  { name = "NOAA WX1", rx = 162.5500, mode = "FM" },
]

[[zone]]
name = "STATEWIDE"
system = "STATEWIDE"
talkgroup = [
  { id = 20067, name = "STATE DISPATCH" },
  { id = 20068, name = "STATE TAC" },
]
"""


def find_capture(*parts):
    for d in CAPTURES:
        if d and os.path.exists(os.path.join(d, *parts)):
            return os.path.join(d, *parts)
    return None


def control_channel(seconds, chan, tg=TG, grant_s=1.2, update_s=4.0, opts=0x04, net=True):
    """A Phase 1 control channel of that network: both band plans (identifier 3 as IDEN_UP_TDMA, channel
    type 3 = two slots), the network and the site; for the first `grant_s` seconds the full grant of `tg`
    on `chan`, then until `update_s` its updates. net=False: the network status (WACN, system) is never sent."""
    cc = 0x1000 | 0x1E
    iden = D1.tsbk_body(0x3D, 0x1 << 60 | 100 << 51 | (0x100 | 180) << 42 | 100 << 32 | BASE_FDMA // 5)
    iden_tdma = D1.tsbk_body(0x33, 0x3 << 60 | 0x3 << 56 | 100 << 32 | BASE_TDMA // 5)
    rfss = D1.tsbk_body(0x3A, 0x01 << 56 | 0x1 << 52 | SYSID << 40 | 1 << 32 | 7 << 24 | cc << 8 | 0x70)
    netw = D1.tsbk_body(0x3B, 0x01 << 56 | WACN << 36 | SYSID << 24 | cc << 8 | 0x70) if net else rfss
    grant = D1.tsbk_body(0x00, opts << 56 | chan << 40 | tg << 24 | SRC)
    update = D1.tsbk_body(0x02, chan << 48 | tg << 32 | chan << 16 | tg)
    dibits, t = [], 0.0
    while t < seconds:
        if t < grant_s:
            trio = [[iden_tdma, grant, netw], [iden, grant, rfss]][len(dibits) // 360 % 2]
        elif t < update_s:
            trio = [[update, netw, iden_tdma], [iden, update, rfss]][len(dibits) // 360 % 2]
        else:
            trio = [[iden_tdma, netw, rfss], [iden, netw, rfss]][len(dibits) // 360 % 2]
        dibits += D1.build_tsdu(NAC, trio)
        t = len(dibits) / 4800.0
    return D1.modulate(dibits, 19200, clock_error=CLOCK, seed=7)


def voice_channel(superframes=8, other_talkgroup=TG_ENC, **chain):
    """A Phase 2 voice channel as the radio samples it (its clock 0.29 % fast, as the control channel's):
    a clear call of TG on logical channel 0, an encrypted one of `other_talkgroup` on channel 1."""
    call = D.build_call(superframes=superframes, wacn=WACN, sysid=SYSID, nac=NAC, talkgroup=TG, source=SRC, other_talkgroup=other_talkgroup)
    chain.setdefault("rate", 19200)
    chain.setdefault("audio", "wide")
    chain.setdefault("clock_error", CLOCK)
    return D.generate(call, **chain)[0], call[1]


@unittest.skipUnless(shutil.which(simrig.CC), "no C compiler")
class TrunkRxP2(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="trunkrx_p2_")
        cls.exe = os.path.join(cls.tmp, "sim")
        simrig.build(cls.exe)
        cls.host = os.path.join(cls.tmp, "p25p2_host")
        C.build(cls.host)
        cls.codeplug = os.path.join(cls.tmp, "test.toml")
        with open(cls.codeplug, "w") as f:
            f.write(CODEPLUG)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def rig(self, name, control, voices):
        """As test_trunkrx.py's: the simulator on a control recording and a folder of voice recordings.
        Returns (sim, the WAV it will write, the folder)."""
        folder = os.path.join(self.tmp, name)
        vdir = os.path.join(folder, "voice")
        os.makedirs(vdir)
        cc = os.path.join(folder, "control.u16")
        write_u16(cc, control)
        for i, v in enumerate(voices):
            if isinstance(v, str):
                os.symlink(v, os.path.join(vdir, "%02d.u16" % i))
            else:
                C.write_u16(os.path.join(vdir, "%02d.u16" % i), v)
        wav = os.path.join(folder, "voice.wav")
        sim = simrig.Sim(self.exe, env={"SIM_STREAM_FILE": cc, "SIM_VOICE_DIR": vdir, "SIM_P25_WAV": wav}, cwd=folder)
        self.addCleanup(sim.close)
        sim.push_codeplug(self.codeplug)
        self.assertEqual(sim.ask("trunk p2 on"), "ok trunk p2 1")          # Phase 2 voice is off until switched on
        sim.ask("set level 0")                                             # the audio is compared with the bare decoder's
        zone = [z for z in sim.zones() if z[1] == "STATEWIDE"]
        self.assertTrue(zone, sim.zones())
        self.zone = zone[0][0]
        return sim, wav, folder

    def follow(self, sim, timeout=10.0):
        """Select the zone's "ALL" channel and watch the visit: the states the receiver went through, the
        `trunk` fields while it was recording a clear call (None if it never was) and at the end, when the
        receiver is back and what was stored has been played."""
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        t0 = time.time()
        states, during, f = [], None, None
        while time.time() - t0 < 40.0:
            f = sim.fields("trunk")
            if not states or states[-1] != f["rx"]:
                states.append(f["rx"])
                if f["rx"] == "play":
                    during = f
            if len(states) > 1 and states[-1] == "off" and f.get("stored") == "0" and time.time() - t0 > timeout:
                break
            time.sleep(0.03)
        return states, during, f

    def host_pcm(self, folder, lch):
        """What the firmware's decoders make of the same voice recording off line, with the clock the
        control channel gives: the frames and the sound."""
        out = os.path.join(folder, "host.pcm")
        r = C.run(self.host, os.path.join(folder, "voice", "00.u16"), WACN, SYSID, NAC, lch,
                  ["-w", os.path.join(folder, "control.u16"), "-o", out])
        pcm = array.array("h")
        with open(out, "rb") as f:
            pcm.frombytes(f.read())
        return r, pcm

    def test_follows_a_clear_tdma_call_and_plays_it(self):
        """Control channel -> grant of a talkgroup of the zone on a two-slot channel -> the carrier's
        frequency, logical channel 0 -> held until the MAC_PTT (or the superframe's encryption sync) says
        "clear" -> every frame stored -> back at MAC_END_PTT -> played through the AMBE+2 decoder: the
        sound is, sample for sample, the host decoder's of the same recording."""
        voice, truth = voice_channel(superframes=8)
        sim, wav, folder = self.rig("clear", control_channel(40.0, CH_SLOT0), [voice])
        states, during, f = self.follow(sim)
        # (the MAC_PTT says "clear" before the first voice: "hold" may be over between two looks)
        self.assertEqual([s for s in states if s != "hold"], ["off", "wait", "play", "off", "tail", "off"], f)
        self.assertEqual((during["rxtg"], during["rxname"], during["rxfreq"], during["rxslot"], during["alg"], during["audio"]),
                         (str(TG), "STATE DISPATCH", "770.6687", "0", "80", "0"), during)
        self.assertEqual((during["state"], during["tg"]), ("active", str(TG)))
        self.assertEqual((f["followed"], f["voiced"], f["encrypted"], f["novoice"], f["last"]), ("1", "1", "0", "0", "ended"), f)
        self.assertLessEqual(int(f["tdma"]), 1)               # the grant may come before the network status does: counted once, then followed
        # the generator's voice frames are random bits: those whose pitch field says "erasure" or "tone"
        # (6 codes of 128) are played as silence, which the radio counts as frames it did not use
        silent = sum(1 for fr in truth["frames"] if ((fr[0] >> 4) << 3 | (fr[4] & 7)) in (120, 121, 122, 123, 126, 127))
        self.assertEqual((f["bad"], f["dropped"], f["trimmed"]), (str(silent), "0", "0"), f)
        ref, ref_pcm = self.host_pcm(folder, 0)
        want = [fr.hex() for fr in truth["frames"]]
        self.assertEqual([h for h, _, _ in ref.frames], want)              # the host decoder has the call, all of it
        self.assertEqual(len(want), 8 * 18)
        pcm = read_wav(wav)
        self.assertEqual(int(f["frames"]), len(want))
        self.assertEqual(len(pcm), 160 * len(want))
        self.assertEqual(pcm, ref_pcm)
        self.assertGreater(max(abs(v) for v in pcm), 300)
        p2 = sim.fields("p25 p2")
        self.assertEqual((p2["lch"], p2["frames"], p2["bad"], p2["lost"], p2["macbad"]), ("0", str(len(want)), "0", "0", "0"), p2)
        self.assertGreaterEqual(int(p2["esok"]), 7)
        # and the control channel was being read again afterwards, with nothing of it forgotten
        p25 = sim.fields("p25")
        self.assertEqual((p25["on"], p25["nac"], p25["wacn"], p25["sys"], p25["freq"]), ("1", "1A0", "BEE00", "1A7", "770.343750"))
        self.assertGreater(int(p25["rate"]), 20)

    def test_the_slot_comes_from_the_channel_number(self):
        """The same carrier, the odd channel number: logical channel 1, whose call (here of the same
        talkgroup) is encrypted. The voice channel says so itself (MAC_ACTIVE's service options, the
        encryption sync's algorithm): nothing is played, and the talkgroup is left alone for a while."""
        voice, truth = voice_channel(superframes=8, other_talkgroup=TG)
        sim, wav, folder = self.rig("slot1", control_channel(40.0, CH_SLOT1), [voice])
        states, during, f = self.follow(sim, timeout=6.0)
        self.assertIsNone(during)
        self.assertEqual(states[:2], ["off", "wait"], f)
        self.assertNotIn("play", states)
        self.assertNotIn("tail", states)
        self.assertEqual((f["followed"], f["voiced"], f["encrypted"], f["frames"], f["last"]), ("1", "0", "1", "0", "encrypted"), f)
        self.assertEqual(len(read_wav(wav)), 0)
        p2 = sim.fields("p25 p2")
        self.assertEqual(p2["lch"], "1")

    def test_not_followed_before_the_network_is_known_or_when_switched_off(self):
        """Without WACN and system ID the bursts cannot be unscrambled: a TDMA grant is then counted, not
        followed. And "trunk p2 off" does the same whatever is known."""
        voice, _ = voice_channel(superframes=4)
        sim, wav, folder = self.rig("nonet", control_channel(40.0, CH_SLOT0, grant_s=3.0, net=False), [voice])
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        seen = sim.wait_for("trunk", lambda f: f["state"] == "active", 8.0, every=0.05)
        self.assertIsNotNone(seen, sim.ask("trunk"))
        time.sleep(1.5)
        f = sim.fields("trunk")
        self.assertEqual((f["tg"], f["followed"], f["rx"], f["tdma"], f["p2"]), (str(TG), "0", "off", "1", "1"), f)
        sim.close()
        sim, wav, folder = self.rig("off", control_channel(40.0, CH_SLOT0, grant_s=3.0), [voice])
        self.assertEqual(sim.ask("trunk p2 off"), "ok trunk p2 0")
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        seen = sim.wait_for("trunk", lambda f: f["state"] == "active", 8.0, every=0.05)
        self.assertIsNotNone(seen, sim.ask("trunk"))
        time.sleep(1.5)
        reply = sim.ask("trunk")
        f = sim.fields("trunk")
        self.assertEqual((f["tg"], f["freq"], f["followed"], f["rx"], f["tdma"], f["p2"]), (str(TG), "770.6687", "0", "off", "1", "0"), f)
        self.assertIn(" clear slots=2 ", reply)

    def test_the_real_recording(self):
        """captures/p2/nac_tdma_1_19k2.u16, recorded through the radio: the call on talkgroup 20067 that was
        granted channel 356B. Followed on slot 1 as the channel number says, recorded until its
        MAC_END_PTT, played: 130 frames, 2.6 s, the same samples as the host decoder's."""
        path = find_capture("p2", "nac_tdma_1_19k2.u16")
        if not path:
            self.skipTest("no recordings in captures/ (set RADTEL_CAPTURES to their folder)")
        sim, wav, folder = self.rig("real", control_channel(40.0, CH_SLOT1), [path])
        states, during, f = self.follow(sim)
        self.assertEqual(states, ["off", "wait", "hold", "play", "off", "tail", "off"], f)
        self.assertEqual((during["rxtg"], during["rxfreq"], during["rxslot"], during["alg"]), ("20067", "770.6687", "1", "80"), during)
        self.assertEqual((f["followed"], f["voiced"], f["frames"], f["bad"], f["trimmed"], f["last"]), ("1", "1", "130", "0", "0", "ended"), f)
        ref, ref_pcm = self.host_pcm(folder, 1)
        self.assertEqual(len(ref.frames), 130)
        pcm = read_wav(wav)
        self.assertEqual(len(pcm), 130 * 160)
        self.assertEqual(pcm, ref_pcm)
        self.assertGreater(max(abs(v) for v in pcm), 1000)
        p2 = sim.fields("p25 p2")
        self.assertEqual((p2["lch"], p2["frames"], p2["bad"], p2["lost"]), ("1", "130", "0", "0"), p2)
        print("\n  trunkrx: the real Phase 2 call followed in the simulator: 130 frames stored and played, the sound the host decoder's")


if __name__ == "__main__":
    unittest.main()
