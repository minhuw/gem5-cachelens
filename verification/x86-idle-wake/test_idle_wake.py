#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""X86O3CPU HLT/MWAIT wakeup regression; needs an X86 gem5 and host cc.

Run: X86_IDLE_WAKE_GEM5='/path/to/gem5.fast' \
         python3 verification/x86-idle-wake/test_idle_wake.py
X86_IDLE_WAKE_GEM5 is a command prefix (shlex-split), so it may wrap gem5 in
a container that mounts this checkout and the temp directory.

An interrupt posted while IF = 0 and pending at STI; HLT / STI; MWAIT must be
taken without halting (quiesceCycles 0). Before the fix, O3 suspended at the
halt micro-op with the interrupt pending and never woke (limit reached).
"""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
INCLUDE = HERE.parents[1] / "include"
EXIT = "'m5_exit instruction encountered'"
LIMIT = "'simulate() limit reached'"


def run_case(defines, workdir):
    guest = workdir / "guest.elf"
    subprocess.run(
        ["cc", "-m64", "-nostdlib", "-static", "-no-pie",
         "-Wl,--build-id=none,-Ttext=0x200000", f"-I{INCLUDE}"]
        + [f"-D{d}" for d in defines]
        + [str(HERE / "idle_wake.S"), "-o", str(guest)],
        check=True)
    out = workdir / "m5out"
    result = subprocess.run(
        shlex.split(os.environ["X86_IDLE_WAKE_GEM5"])
        + [f"--outdir={out}", str(HERE / "idle_wake.py"), str(guest)],
        capture_output=True, text=True, timeout=600)
    match = re.search(r"^RESULT (.+) (-?\d+)$", result.stdout, re.M)
    assert result.returncode == 0 and match, result.stdout + result.stderr
    stats = (out / "stats.txt").read_text()

    def stat(name):
        # Zero is not printed for stats that are their own prereq.
        found = re.search(rf"^system\.cpu\.{name}\s+(\d+)", stats, re.M)
        return int(found.group(1)) if found else 0

    # quiesceCycles accrue when a halted thread wakes; numCycles stop
    # while it is halted.
    return (match.group(1), int(match.group(2)), stat("quiesceCycles"),
            stat("numCycles"))


@unittest.skipUnless(os.environ.get("X86_IDLE_WAKE_GEM5"),
                     "set X86_IDLE_WAKE_GEM5 to an X86 gem5 command")
class IdleWakeTest(unittest.TestCase):
    def case(self, *defines):
        with tempfile.TemporaryDirectory() as tmp:
            return run_case(defines, Path(tmp))

    def test_pending_interrupt_prevents_halt(self):
        for idle in ("HLT", "MWAIT"):
            with self.subTest(idle=idle):
                self.assertEqual(self.case(idle)[:3], (EXIT, 0, 0))

    def test_interrupt_wakes_halted_core(self):
        for idle in ("HLT", "MWAIT"):
            with self.subTest(idle=idle):
                cause, code, quiesce, _ = self.case(idle, "SLEEP")
                self.assertEqual((cause, code), (EXIT, 0))
                self.assertGreater(quiesce, 0)

    def test_masked_pending_interrupt_halts(self):
        cause, _, _, cycles = self.case("MASKED")
        self.assertEqual(cause, LIMIT)
        # Halted for good: far fewer than the 100k cycles of the limit.
        self.assertLess(cycles, 50_000)


if __name__ == "__main__":
    unittest.main()
