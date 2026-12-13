# SPDX-License-Identifier: BSD-3-Clause
"""gem5 config: run one monitor_store.S case on a two-core x86 SE board.

Usage: gem5 monitor_store.py ELF {o3,timing,atomic} {classic,ruby}
ruby is the MESI_Three_Level hierarchy (needs that protocol in the build).
Prints 'RESULT <exit cause>' and dumps stats.txt.
"""

import sys

import m5

from gem5.components.boards.simple_board import SimpleBoard
from gem5.components.memory.simple import SingleChannelSimpleMemory
from gem5.components.processors.cpu_types import CPUTypes
from gem5.components.processors.simple_processor import SimpleProcessor
from gem5.isas import ISA
from gem5.resources.resource import BinaryResource
from gem5.simulate.simulator import Simulator

guest, cpu, hierarchy = sys.argv[1:]
if hierarchy == "ruby":
    from gem5.components.cachehierarchies.ruby.mesi_three_level_cache_hierarchy import (
        MESIThreeLevelCacheHierarchy,
    )

    caches = MESIThreeLevelCacheHierarchy(
        l1i_size="16KiB",
        l1i_assoc=2,
        l1d_size="16KiB",
        l1d_assoc=2,
        l2_size="64KiB",
        l2_assoc=4,
        l3_size="256KiB",
        l3_assoc=8,
        num_l3_banks=1,
    )
else:
    from gem5.components.cachehierarchies.classic.private_l1_cache_hierarchy import (
        PrivateL1CacheHierarchy,
    )

    caches = PrivateL1CacheHierarchy(l1d_size="16KiB", l1i_size="16KiB")

board = SimpleBoard(
    clk_freq="1GHz",
    processor=SimpleProcessor(
        cpu_type=CPUTypes[cpu.upper()], isa=ISA.X86, num_cores=2
    ),
    memory=SingleChannelSimpleMemory(
        latency="30ns", latency_var="0ns", bandwidth="12.8GiB/s", size="64MiB"
    ),
    cache_hierarchy=caches,
)
board.set_se_binary_workload(BinaryResource(local_path=guest))

# 100 us: WAKE's writer stores after ~10 us; a halted waiter never wakes.
simulator = Simulator(board=board)
simulator.run(max_ticks=100_000_000)
print(f"RESULT {simulator.get_last_exit_event_cause()!r}")
m5.stats.dump()
