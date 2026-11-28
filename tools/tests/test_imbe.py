# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Tests for core/imbe/imbe_dec.c, the firmware's IMBE voice decoder, against unmodified mbelib.

    python -m unittest discover -s tools/tests          (from the repository root; needs a C compiler)

tools/tests/imbe_host.c is built twice with the firmware's decoder and with mbelib (tools/imbe/mbelib):

  as the firmware has it      its own random numbers, the noise of a frame drawn in one go. The sound must
                              be mbelib's, but the samples cannot be (the noise differs), so the measure is
                              spectral: the log-spectral distance to mbelib's output, held against the
                              distance between two runs of mbelib with different random numbers.
  with -DIMBE_RAND_LIBC       random numbers from rand() in mbelib's order. Now the two can be compared
                              sample by sample: signal-to-noise ratio of mbelib's output against the
                              difference. It is not infinite because the arithmetic differs (oscillators
                              for cos(), single precision where mbelib strays into double), and it falls
                              slowly as a call goes on because mbelib lets its phases grow without bound
                              (after 5 s they are of the order 1e5 radians, in a float).

The frames are the 5 s of a real call in core/imbe/imbe_vec.c (what "imbe bench" decodes on the radio), and
frames of random bits, which reach every pitch and bit allocation. HOST_CRC below is the checksum "imbe
bench" must print on the radio and in the simulator: the PCM is the same bit for bit when the decoder is
built with -ffp-contract=off (it uses no library function, so nothing else can differ).
"""
import os
import re
import shutil
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
CC = os.environ.get("CC", "cc")
IMBE = os.path.join(ROOT, "core", "imbe")
MBELIB = os.path.join(ROOT, "tools", "imbe", "mbelib")

HOST_CRC = {1: "7978b4b5", 2: "c3b038db"}                     # "imbe bench" and "imbe bench 2"
FRAMES = {"frames": 250, "used": 240, "repeated": 8, "muted": 2}


def fields(line):
    return {k: v for k, v in re.findall(r"(\w+)=(\S+)", line)}


@unittest.skipUnless(shutil.which(CC), "no C compiler")
class Imbe(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="imbe_")
        # mbelib as it is (its 2010 sources warn a lot: -w), the decoder under test with every warning an error
        objs = []
        for name in ("imbe7200x4400.c", "ambe3600x2450.c", "mbelib.c", "ecc.c"):
            obj = os.path.join(cls.tmp, name[:-2] + ".o")
            subprocess.run([CC, "-std=gnu11", "-O2", "-w", "-c", os.path.join(MBELIB, name), "-o", obj], check=True)
            objs.append(obj)
        cls.flags = ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wdouble-promotion", "-ffp-contract=off",
                     "-I", IMBE, "-I", MBELIB]
        src = [os.path.join(IMBE, n) for n in ("imbe_dec.c", "imbe_tab.c", "ambe_deq.c", "ambe_tab.c", "imbe_vec.c")] + [os.path.join(HERE, "imbe_host.c")]
        cls.exe = os.path.join(cls.tmp, "imbe_host")
        cls.exe_libc = os.path.join(cls.tmp, "imbe_host_libc")
        subprocess.run([CC] + cls.flags + src + objs + ["-lm", "-o", cls.exe], check=True)
        subprocess.run([CC] + cls.flags + ["-DIMBE_RAND_LIBC"] + src + objs + ["-lm", "-o", cls.exe_libc], check=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def run_host(self, exe, *args):
        return subprocess.run([exe] + list(args), check=True, capture_output=True, text=True).stdout.splitlines()

    @staticmethod
    def undefined(nm, obj):
        out = subprocess.run([nm, "-u", obj], check=True, capture_output=True, text=True).stdout
        return [line.split()[-1] for line in out.splitlines() if line.strip()]

    @staticmethod
    def rest_symbols(gcc, obj):
        """Names defined in the imbe_rest section (and the section itself)."""
        out = subprocess.run([gcc[:-3] + "objdump", "-t", obj], check=True, capture_output=True, text=True).stdout
        return {line.split()[-1] for line in out.splitlines() if " imbe_rest" in line and line.split()} | {"imbe_rest"}

    def test_checksum_of_the_builtin_frames(self):
        """What "imbe bench [n]" must print on the radio."""
        for reps, crc in HOST_CRC.items():
            f = fields(self.run_host(self.exe, "crc", str(reps))[0])
            self.assertEqual(f["crc"], crc, "PCM checksum for %d pass(es); if the decoder was changed on purpose, update HOST_CRC" % reps)
            for k, v in FRAMES.items():
                self.assertEqual(int(f[k]), v * reps)
        print("\n  imbe: host checksum of the built-in frames (imbe bench) = %s" % HOST_CRC[1])

    def test_same_samples_as_mbelib_with_its_random_numbers(self):
        out = self.run_host(self.exe_libc, "cmp")
        f = fields(out[1])
        print("\n  imbe: built-in frames, mbelib's random numbers: SNR %s dB, segmental %s dB (worst frame %s), "
              "largest difference %s of 32768" % (f["snr"], f["segsnr"], f["segsnr_min"], f["maxdiff"]))
        self.assertGreater(float(f["snr"]), 38)
        self.assertGreater(float(f["segsnr"]), 50)
        self.assertGreater(float(f["segsnr_min"]), 28)
        self.assertLess(float(f["lsd"]), 0.3)

    def test_random_frames(self):
        """Every pitch and bit allocation, repeats and mutes: 300 frames of random bits at a time."""
        worst = 1e9
        for seed in range(1, 7):
            f = fields(self.run_host(self.exe_libc, "random", "300", str(seed))[1])
            worst = min(worst, float(f["segsnr"]))
            self.assertGreater(float(f["snr"]), 30, "seed %d" % seed)
            self.assertGreater(float(f["segsnr"]), 48, "seed %d" % seed)
            self.assertLess(float(f["lsd"]), 0.2, "seed %d" % seed)
        print("\n  imbe: random frames, mbelib's random numbers: segmental SNR at least %.1f dB" % worst)

    def test_same_sound_as_mbelib_with_its_own_noise(self):
        out = self.run_host(self.exe, "cmp")
        ours, ref = fields(out[1]), fields(out[2])
        print("\n  imbe: built-in frames as the radio decodes them: log-spectral distance to mbelib %s dB "
              "(mbelib against itself with other random numbers: %s dB)" % (ours["lsd"], ref["lsd"]))
        self.assertLess(float(ours["lsd"]), 1.3 * float(ref["lsd"]) + 0.1)
        self.assertLess(float(ours["ltas"]), 3.0)

    def test_no_library_and_no_doubles(self):
        """The decoder may refer to its tables and to nothing else (the compiler's own memset and stack
        check apart): no cos, pow, sqrt, rand, printf."""
        obj = os.path.join(self.tmp, "dec_only.o")
        subprocess.run([CC] + self.flags + ["-fno-math-errno", "-c", os.path.join(IMBE, "imbe_dec.c"), "-o", obj], check=True)
        nm = shutil.which("nm")
        if not nm:
            self.skipTest("no nm")
        names = [n.lstrip("_") for n in self.undefined(nm, obj)]
        allowed = re.compile(r"^(imbe_\w+|memset\w*|memcpy|memmove|bzero|stack_chk_\w+|GLOBAL_OFFSET_TABLE_)$")
        self.assertEqual([n for n in names if not allowed.match(n)], [])

    def test_firmware_build_has_no_soft_float(self):
        """With the radio's compiler, when it is there (RADTEL_HOME or the checkout's toolchain/)."""
        import glob
        homes = [os.environ.get("RADTEL_HOME", ""), ROOT]
        gcc = next((g for h in homes if h for g in glob.glob(os.path.join(h, "toolchain", "*", "bin", "arm-none-eabi-gcc"))), None)
        if not gcc:
            self.skipTest("no arm-none-eabi-gcc")
        obj = os.path.join(self.tmp, "dec_arm.o")
        subprocess.run([gcc, "-mcpu=cortex-m4", "-mthumb", "-mfpu=fpv4-sp-d16", "-mfloat-abi=hard", "-O2", "-std=gnu11",
                        "-Wall", "-Wextra", "-Werror", "-Wdouble-promotion", "-ffp-contract=off", "-fno-math-errno",
                        "-fno-tree-loop-distribute-patterns", "-I", IMBE, "-c", os.path.join(IMBE, "imbe_dec.c"), "-o", obj],
                       check=True)
        names = self.undefined(gcc[:-3] + "nm", obj)
        self.assertEqual([n for n in names if not re.match(r"^(imbe_\w+|__(start|stop)_imbe_(hot|rest))$", n)], [])
        # The code that imbe_code_to_ram() moves: the hot section must not name any address; the rest may
        # name the tables (absolute: they stay where they are) and branch within itself, nothing else.
        objdump = gcc[:-3] + "objdump"
        relocs = subprocess.run([objdump, "-r", "-j", "imbe_hot", obj], check=True, capture_output=True, text=True).stdout
        self.assertNotIn("R_ARM", relocs)
        relocs = subprocess.run([objdump, "-r", "-j", "imbe_rest", obj], check=True, capture_output=True, text=True).stdout
        for line in relocs.splitlines():
            p = line.split()
            if len(p) == 3 and p[1].startswith("R_ARM"):
                ok = (p[1] == "R_ARM_ABS32" and p[2].startswith("imbe_") and "+" not in p[2] and p[2] not in ("imbe_hot", "imbe_rest")) \
                    or (p[1] in ("R_ARM_THM_CALL", "R_ARM_THM_JUMP24") and p[2].split("+")[0] in self.rest_symbols(gcc, obj))
                self.assertTrue(ok, "imbe_rest cannot be moved with this in it: " + line)

    # ---------------- AMBE+2 half rate (P25 Phase 2): the same decoder behind another dequantiser ----------------
    # tools/data/p2_call.ambe: the 130 voice frames (2.6 s, no bit corrected in any) of the call on talkgroup
    # 20067 in captures/p2/nac_tdma_1.u16, a Phase 2 voice channel recorded through this radio, as
    # tools/p25p2.py --frames writes them. Random frames reach every pitch code (erasure, tone and silence
    # among them), every vector of every codebook and the repeat and mute rules.
    CALL = os.path.join(ROOT, "tools", "data", "p2_call.ambe")
    NO_CALL = "no tools/data/p2_call.ambe (the frames of a recorded call: private, not in the public release)"

    def test_ambe_parameters_are_mbelibs(self):
        """Frame by frame: used / repeated / muted, the number of harmonics and every voicing decision exactly;
        the fundamental to a rounding; the log2 amplitudes to what storing the codebooks in 16 bits costs
        (0.0005 = 0.003 dB), and the enhanced amplitudes to 0.1 %."""
        real = os.path.exists(self.CALL)
        runs = [self.run_host(self.exe, "ambe", "params", self.CALL)[0]] if real else []
        runs += [self.run_host(self.exe, "ambe", "random", "400", str(seed), "params")[0] for seed in range(1, 7)]
        for line in runs:
            f = fields(line)
            self.assertEqual((f["wrong_how"], f["wrong_L"], f["wrong_voicing"]), ("0", "0", "0"), line)
            self.assertGreater(int(f["harmonics"]), 4000)
            self.assertLess(float(f["w0_diff"]), 1e-7)
            self.assertLess(float(f["log2m_diff"]), 5e-4)
            self.assertLess(float(f["m_reldiff"]), 1e-3)
        if not real:
            self.skipTest(self.NO_CALL + "; the random frames passed")
        f = fields(runs[0])
        self.assertEqual((f["frames"], f["used"]), ("130", "130"))
        print("\n  ambe: real call, 130 frames, 4771 harmonics: voicing and harmonics exact, log2 amplitudes within %s of mbelib's" % f["log2m_diff"])

    def test_ambe_same_samples_as_mbelib_with_its_random_numbers(self):
        if not os.path.exists(self.CALL):
            self.skipTest(self.NO_CALL)
        out = self.run_host(self.exe_libc, "ambe", "cmp", self.CALL)
        d, f = fields(out[0]), fields(out[1])
        print("\n  ambe: real call, mbelib's random numbers: SNR %s dB, segmental %s dB (worst frame %s), "
              "largest difference %s of 32768" % (f["snr"], f["segsnr"], f["segsnr_min"], f["maxdiff"]))
        self.assertEqual((d["used"], d["repeated"], d["muted"]), ("130", "0", "0"))
        self.assertGreater(float(f["snr"]), 50)
        self.assertGreater(float(f["segsnr"]), 55)
        self.assertGreater(float(f["segsnr_min"]), 40)
        self.assertLess(float(f["lsd"]), 0.2)

    def test_ambe_random_frames(self):
        worst = 1e9
        for seed in range(1, 7):
            out = self.run_host(self.exe_libc, "ambe", "random", "300", str(seed))
            d, f = fields(out[0]), fields(out[1])
            self.assertEqual((d["used"], d["repeated"], d["muted"]), (d["mbelib_used"], d["mbelib_repeated"], d["mbelib_muted"]))
            self.assertGreater(int(d["repeated"]), 3)
            self.assertGreater(int(d["muted"]), 0)
            worst = min(worst, float(f["segsnr"]))
            self.assertGreater(float(f["snr"]), 40, "seed %d" % seed)
            self.assertGreater(float(f["segsnr"]), 55, "seed %d" % seed)
            self.assertLess(float(f["lsd"]), 0.2, "seed %d" % seed)
        print("\n  ambe: random frames, mbelib's random numbers: segmental SNR at least %.1f dB" % worst)

    def test_ambe_same_sound_as_mbelib_with_its_own_noise(self):
        if not os.path.exists(self.CALL):
            self.skipTest(self.NO_CALL)
        out = self.run_host(self.exe, "ambe", "cmp", self.CALL)
        ours, ref = fields(out[1]), fields(out[2])
        print("\n  ambe: real call as the radio decodes it: log-spectral distance to mbelib %s dB "
              "(mbelib against itself with other random numbers: %s dB)" % (ours["lsd"], ref["lsd"]))
        self.assertLess(float(ours["lsd"]), 1.3 * float(ref["lsd"]) + 0.1)
        self.assertLess(float(ours["ltas"]), 1.3 * float(ref["ltas"]) + 0.5)

    def test_ambe_concealment_bridges_a_gap(self):
        """Three frames of the real call marked unusable (4 corrected bits or more). imbe_decode() repeats
        exactly as mbelib does; imbe_conceal() makes them from the frames around them (the radio's way with a
        stored call), which is another sound for 60 ms and then the same call again (after it the samples
        differ, the random numbers being used up differently: the spectra are compared)."""
        if not os.path.exists(self.CALL):
            self.skipTest(self.NO_CALL)
        with open(self.CALL, "rb") as f:
            data = bytearray(f.read())
        for i in (60, 61, 62):
            data[8 * i + 7] = 6
        path = os.path.join(self.tmp, "gap.ambe")
        with open(path, "wb") as f:
            f.write(data)
        out = self.run_host(self.exe_libc, "ambe", "cmp", path)
        d, f = fields(out[0]), fields(out[1])
        self.assertEqual((d["used"], d["repeated"], d["muted"]), ("127", "3", "0"))
        self.assertEqual((d["mbelib_used"], d["mbelib_repeated"], d["mbelib_muted"]), ("127", "3", "0"))
        self.assertGreater(float(f["snr"]), 50)
        out = self.run_host(self.exe_libc, "ambe", "cmp", "-conceal", path)
        d, f, ref = fields(out[0]), fields(out[1]), fields(out[2])
        self.assertEqual((d["used"], d["repeated"], d["muted"]), ("127", "3", "0"))
        self.assertLess(float(f["lsd"]), 1.3 * float(ref["lsd"]) + 0.1)

    def test_ambe_dequantiser_has_no_library_and_no_doubles(self):
        obj = os.path.join(self.tmp, "deq_only.o")
        subprocess.run([CC] + self.flags + ["-fno-math-errno", "-c", os.path.join(IMBE, "ambe_deq.c"), "-o", obj], check=True)
        nm = shutil.which("nm")
        if not nm:
            self.skipTest("no nm")
        names = [n.lstrip("_") for n in self.undefined(nm, obj)]
        allowed = re.compile(r"^(imbe_\w+|ambe_\w+|stack_chk_\w+|GLOBAL_OFFSET_TABLE_)$")
        self.assertEqual([n for n in names if not allowed.match(n)], [])


if __name__ == "__main__":
    unittest.main()
