# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""The headless simulator as a test rig: build it, start it, talk to its console.

    with simrig.Sim(exe, env={"SIM_STREAM_FILE": ...}) as sim:
        sim.push_codeplug("codeplug/default.toml")
        print(sim.ask("trunk"))

The console is the simulator's stdin / stdout (one command per line, the reply is the line that starts
"ok" or "err"); the codeplug goes in through its pseudo-terminal with tools/bluebonnet.py, as onto a radio.
Used by test_trunkrx.py; run this file to follow calls by hand (see main())."""
import os
import re
import select
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
CC = os.environ.get("CC", "cc")


def build(exe, defines=()):
    """The simulator without SDL (no window, no sound device): what a test machine can always build.
    defines: e.g. ["-DTRUNKRX_CONCEAL_REPEAT"]."""
    src = []
    for d in ("core", "core/gen", "core/imbe", "port/sim"):
        full = os.path.join(ROOT, d)
        src += sorted(os.path.join(full, n) for n in os.listdir(full) if n.endswith(".c"))
    subprocess.run([CC, "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Wno-unused-parameter", "-ffp-contract=off", "-fno-math-errno",
                    "-DSIM_NO_SDL", "-I", os.path.join(ROOT, "core")] + list(defines) + src + ["-o", exe], check=True)


class Sim:
    def __init__(self, exe, env=None, cwd=None):
        self.dir = cwd or tempfile.mkdtemp(prefix="simrig_")
        os.makedirs(os.path.join(self.dir, "build"), exist_ok=True)       # the simulator writes build/sim_port there
        full = dict(os.environ)
        full["SIM_ACCEPTED"] = "1"                  # past the disclaimer (test_disclaimer.py passes "0")
        full.update(env or {})
        self.err = open(os.path.join(self.dir, "stderr.txt"), "w+")
        self.p = subprocess.Popen([exe, "--headless", "--store", os.path.join(self.dir, "store.bin")], cwd=self.dir, env=full,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.err)
        self.buf = b""
        self.lines = []                     # everything the console said
        deadline = time.time() + 5
        self.port = None
        while self.port is None and time.time() < deadline:
            try:
                with open(os.path.join(self.dir, "build", "sim_port")) as f:
                    self.port = f.read().strip() or None
            except OSError:
                pass
            if self.port is None:
                time.sleep(0.05)
        if not self.port:
            raise RuntimeError("the simulator did not start")
        time.sleep(0.3)
        self.ask("key red")                 # the first key only dismisses the boot splash
        time.sleep(0.2)

    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.close()

    def close(self):
        if self.p.poll() is None:
            try:
                self.p.stdin.write(b"quit\n")
                self.p.stdin.flush()
                self.p.wait(timeout=3)
            except Exception:
                self.p.kill()
                self.p.wait()
        for f in (self.p.stdin, self.p.stdout):         # the pipes: closed here, not left to the garbage collector
            if f and not f.closed:
                f.close()
        if not self.err.closed:
            self.err.close()

    def stderr(self):
        self.err.flush()
        self.err.seek(0)
        return self.err.read()

    def _read(self, timeout):
        r, _, _ = select.select([self.p.stdout], [], [], timeout)
        if not r:
            return False
        data = os.read(self.p.stdout.fileno(), 65536)
        if not data:
            raise RuntimeError("the simulator has gone:\n" + self.stderr())
        self.buf += data
        return True

    def ask(self, command, timeout=5.0):
        """Send one command; return its reply line ("ok ..." / "err ..."); rows before it are in .rows."""
        self.p.stdin.write(command.encode() + b"\n")
        self.p.stdin.flush()
        self.rows = []
        deadline = time.time() + timeout
        while True:
            while b"\n" in self.buf:
                line, self.buf = self.buf.split(b"\n", 1)
                text = line.decode("latin-1").strip()
                self.lines.append(text)
                if text.startswith("ok") or text.startswith("err"):
                    return text
                if text.startswith("="):
                    self.rows.append(text)
            if time.time() > deadline:
                raise RuntimeError("no reply to %r" % command)
            self._read(0.2)

    def fields(self, command):
        """The key=value pairs of a one-line reply (quoted values keep their spaces)."""
        reply = self.ask(command)
        return dict((k, v.strip('"')) for k, v in re.findall(r'(\w+)=("[^"]*"|\S+)', reply))

    def push_codeplug(self, path):
        py = sys.executable
        done = subprocess.run([py, os.path.join(ROOT, "tools", "bluebonnet.py"), "codeplug", "push", path, "-p", self.port],
                              capture_output=True, text=True, timeout=120)
        if done.returncode:
            raise RuntimeError("codeplug push failed:\n" + done.stdout + done.stderr)
        # the headless console copies what it says on the pseudo-terminal to stdout: that conversation is not ours
        time.sleep(0.3)
        while self._read(0.2):
            pass
        self.buf = b""

    def zones(self):
        """[(index, name, channels)] from the console's `ls`."""
        self.ask("ls")
        out = []
        for row in self.rows:
            m = re.match(r'=\s*(\d+)\s+(\d+)\s+"(.*)"\s*$', row)
            if m:
                out.append((int(m.group(1)), m.group(3), int(m.group(2))))
        return out

    def wait_for(self, command, test, timeout, every=0.1):
        """Poll a one-line command until test(fields) is true; returns the fields, or None on timeout."""
        deadline = time.time() + timeout
        while time.time() < deadline:
            f = self.fields(command)
            if test(f):
                return f
            time.sleep(every)
        return None


def main():
    """simrig.py CONTROL.u16 VOICE_DIR CODEPLUG.toml ZONE: follow every clear call of that trunked zone for a minute,
    print the state."""
    if len(sys.argv) != 5:
        sys.exit("usage: simrig.py CONTROL.u16 VOICE_DIR CODEPLUG.toml ZONE")
    control, voice, codeplug, want = sys.argv[1:5]
    tmp = tempfile.mkdtemp(prefix="simrig_")
    exe = os.path.join(tmp, "sim")
    build(exe)
    wav = os.path.join(tmp, "voice.wav")
    with Sim(exe, env={"SIM_STREAM_FILE": control, "SIM_VOICE_DIR": voice, "SIM_P25_WAV": wav}, cwd=tmp) as sim:
        sim.push_codeplug(codeplug)
        zone = next(z for z in sim.zones() if z[1] == want)
        print(sim.ask("sel %d 0" % zone[0]))
        print(sim.ask("trunk follow any"))
        last = None
        t0 = time.time()
        while time.time() - t0 < 60:
            f = sim.fields("trunk")
            key = (f.get("state"), f.get("rx"), f.get("rxtg"), f.get("alg"), f.get("last"))
            if key != last:
                print("%6.2f %s" % (time.time() - t0, sim.lines[-1]))
                last = key
            time.sleep(0.05)
        print(sim.ask("trunk"))
        print(sim.ask("p25pcm"))
        print(sim.ask("p25"))
    print("sound:", wav)
    print(open(os.path.join(tmp, "stderr.txt")).read()[-2000:])


if __name__ == "__main__":
    main()
