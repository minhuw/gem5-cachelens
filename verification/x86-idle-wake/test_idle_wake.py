#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""X86 HLT/MWAIT wakeup regressions; need an X86 gem5 and host cc.

Run: X86_IDLE_WAKE_GEM5='/path/to/gem5.fast' \
         python3 verification/x86-idle-wake/test_idle_wake.py
X86_IDLE_WAKE_GEM5 is a command prefix (shlex-split), so it may wrap gem5 in
a container that mounts this checkout and the temp directory.

An interrupt posted while IF = 0 and pending at STI; HLT / STI; MWAIT must be
taken without halting (quiesceCycles 0), on O3, Timing and Atomic CPUs.
Before the fix, O3 suspended at the halt micro-op with the interrupt pending
and never woke (limit reached); the simple CPUs took the interrupt between
STI and the halt (no STI interrupt shadow) and halted on its return.

ACCEPTED (O3): commit accepts an interrupt right after STI (the squash after
an STI that re-enables one masked before it was taken). Without the STI
shadow and with a speculative MWAIT, the refetched MWAIT suspended the core
before the trap squash (a lost NIC MSI-X in Linux mwait_idle); with only a
non-speculative MWAIT, the interrupt returned to MWAIT, which halted.

MonitorStoreTest (monitor_store.S, two-core SE, MESI_Three_Level Ruby and
classic caches): a store to the MONITORed line between MONITOR and MWAIT
must keep MWAIT from halting. Before the fix the monitor fired only while
the core was already in MWAIT, so the waiter halted for good (limit
reached); Linux's mwait_idle lost remote need_resched stores this way.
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


def build_and_run(source, defines, workdir, config_args):
    guest = workdir / "guest.elf"
    subprocess.run(
        ["cc", "-m64", "-nostdlib", "-static", "-no-pie",
         "-Wl,--build-id=none,-Ttext=0x200000", f"-I{INCLUDE}"]
        + [f"-D{d}" for d in defines]
        + [str(HERE / source), "-o", str(guest)],
        check=True)
    out = workdir / "m5out"
    config = HERE / source.replace(".S", ".py")
    result = subprocess.run(
        shlex.split(os.environ["X86_IDLE_WAKE_GEM5"])
        + [f"--outdir={out}", str(config), str(guest)] + config_args,
        capture_output=True, text=True, timeout=600)
    assert result.returncode == 0, result.stdout + result.stderr
    stats = (out / "stats.txt").read_text()

    def stat(name):
        # Zero is not printed for stats that are their own prereq.
        found = re.search(rf"^{re.escape(name)}\s+(\d+)", stats, re.M)
        return int(found.group(1)) if found else 0

    return result.stdout, stat


def run_case(defines, workdir, cpu="o3"):
    stdout, stat = build_and_run("idle_wake.S", defines, workdir, [cpu])
    match = re.search(r"^RESULT (.+) (-?\d+)$", stdout, re.M)
    assert match, stdout

    # quiesceCycles (O3 only) accrue when a halted thread wakes; numCycles
    # stop while it is halted.
    return (match.group(1), int(match.group(2)),
            stat("system.cpu.quiesceCycles"), stat("system.cpu.numCycles"))


def run_monitor_store(case, cpu, hierarchy, workdir):
    stdout, stat = build_and_run("monitor_store.S", [case], workdir,
                                 [cpu, hierarchy])
    match = re.search(r"^RESULT (.+)$", stdout, re.M)
    assert match, stdout
    # Simple CPUs have no quiesceCycles; a waiter that halts until the
    # WAKE store exits after the writer's delay loop. mwaitTriggered
    # counts the waiter's MWAITs skipped for a triggered monitor.
    return (match.group(1), stat("simTicks"),
            stat("board.processor.cores0.core.numCycles"),
            stat("board.processor.cores0.core.mwaitTriggered"))


# CPUs of the bare-metal idle_wake.S cases (classic caches).
IDLE_CPUS = ("o3", "timing", "atomic")


@unittest.skipUnless(os.environ.get("X86_IDLE_WAKE_GEM5"),
                     "set X86_IDLE_WAKE_GEM5 to an X86 gem5 command")
class IdleWakeTest(unittest.TestCase):
    def case(self, *defines, cpu="o3"):
        with tempfile.TemporaryDirectory() as tmp:
            return run_case(defines, Path(tmp), cpu)

    def test_pending_interrupt_prevents_halt(self):
        for cpu in IDLE_CPUS:
            for idle in ("HLT", "MWAIT"):
                with self.subTest(cpu=cpu, idle=idle):
                    cause, code, quiesce, cycles = self.case(idle, cpu=cpu)
                    self.assertEqual((cause, code, quiesce), (EXIT, 0, 0))
                    # Not halted until the SLEEP cases' 4 us timer.
                    self.assertLess(cycles, 4_000)

    def test_accepted_interrupt_is_taken_after_mwait(self):
        self.assertEqual(self.case("ACCEPTED")[:3], (EXIT, 0, 0))

    def test_interrupt_wakes_halted_core(self):
        for cpu in IDLE_CPUS:
            for idle in ("HLT", "MWAIT"):
                with self.subTest(cpu=cpu, idle=idle):
                    cause, code, quiesce, cycles = self.case(idle, "SLEEP",
                                                             cpu=cpu)
                    self.assertEqual((cause, code), (EXIT, 0))
                    if cpu == "o3":
                        self.assertGreater(quiesce, 0)

    def test_masked_pending_interrupt_halts(self):
        for cpu in IDLE_CPUS:
            with self.subTest(cpu=cpu):
                cause, _, _, cycles = self.case("MASKED", cpu=cpu)
                self.assertEqual(cause, LIMIT)
                # Halted for good: far fewer than the 100k cycles of the
                # limit.
                self.assertLess(cycles, 50_000)


# (cpu, hierarchy): Ruby needs a timing CPU.
MONITOR_SYSTEMS = (("o3", "ruby"), ("timing", "ruby"), ("o3", "classic"),
                   ("timing", "classic"), ("atomic", "classic"))


@unittest.skipUnless(os.environ.get("X86_IDLE_WAKE_GEM5"),
                     "set X86_IDLE_WAKE_GEM5 to an X86 gem5 command")
class MonitorStoreTest(unittest.TestCase):
    def case(self, case, cpu, hierarchy):
        with tempfile.TemporaryDirectory() as tmp:
            return run_monitor_store(case, cpu, hierarchy, Path(tmp))

    def test_store_before_mwait_prevents_halt(self):
        for cpu, hierarchy in MONITOR_SYSTEMS:
            with self.subTest(cpu=cpu, hierarchy=hierarchy):
                cause, _, _, skipped = self.case("STORE", cpu, hierarchy)
                self.assertEqual((cause, skipped), (EXIT, 1))

    def test_store_wakes_mwait(self):
        for cpu, hierarchy in MONITOR_SYSTEMS:
            with self.subTest(cpu=cpu, hierarchy=hierarchy):
                cause, ticks, _, skipped = self.case("WAKE", cpu, hierarchy)
                self.assertEqual((cause, skipped), (EXIT, 0))
                # Halted in MWAIT until the store after the writer's 10k
                # iteration delay (~10 us at 1 GHz); no halt exits < 1 us.
                self.assertGreater(ticks, 5_000_000)

    def test_mwait_halts_without_store(self):
        # NOSTORE: nothing triggers the monitor. REARM: the store came
        # before a second MONITOR, which clears the trigger.
        for case in ("NOSTORE", "REARM"):
            for cpu, hierarchy in MONITOR_SYSTEMS:
                with self.subTest(case=case, cpu=cpu, hierarchy=hierarchy):
                    cause, _, cycles, skipped = self.case(case, cpu,
                                                          hierarchy)
                    self.assertEqual((cause, skipped), (LIMIT, 0))
                    # Halted for good: far fewer than the limit's 100k.
                    self.assertLess(cycles, 50_000)


if __name__ == "__main__":
    unittest.main()
