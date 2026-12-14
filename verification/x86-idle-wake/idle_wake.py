# SPDX-License-Identifier: BSD-3-Clause
"""gem5 config: run one idle_wake.S case on a bare-metal x86 system.

Usage: gem5 idle_wake.py ELF [o3|timing|atomic]
Runs that CPU (default X86O3CPU), prints 'RESULT <exit cause> <code>' and
dumps stats.txt.
"""

import sys

import m5
from m5.objects import (
    AddrRange,
    Cache,
    Root,
    SimpleMemory,
    SrcClockDomain,
    System,
    SystemXBar,
    VoltageDomain,
    X86AtomicSimpleCPU,
    X86FsWorkload,
    X86O3CPU,
    X86TimingSimpleCPU,
)


def l1():
    return Cache(
        size="16KiB",
        assoc=2,
        tag_latency=1,
        data_latency=1,
        response_latency=1,
        mshrs=4,
        tgts_per_mshr=4,
    )


guest, cpu = (sys.argv[1:] + ["o3"])[:2]
system = System(
    mem_mode="atomic" if cpu == "atomic" else "timing",
    mem_ranges=[AddrRange("64MiB")],
    clk_domain=SrcClockDomain(clock="1GHz", voltage_domain=VoltageDomain()),
    cpu={"o3": X86O3CPU, "timing": X86TimingSimpleCPU,
         "atomic": X86AtomicSimpleCPU}[cpu](),
    bus=SystemXBar(),
)
system.system_port = system.bus.cpu_side_ports
system.memory = SimpleMemory(range=system.mem_ranges[0])
system.memory.port = system.bus.mem_side_ports
system.cpu.createThreads()
system.cpu.createInterruptController()
system.cpu.addPrivateSplitL1Caches(l1(), l1())
system.cpu.connectBus(system.bus)
system.workload = X86FsWorkload(object_file=guest)
root = Root(full_system=True, system=system)
m5.instantiate()

# 100 us: the SLEEP timer fires after 4 us; a lost wakeup never ends.
event = m5.simulate(100_000_000)
print(f"RESULT {event.getCause()!r} {event.getCode()}")
m5.stats.dump()
