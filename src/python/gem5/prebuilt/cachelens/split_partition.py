# Copyright (c) 2026 minhuw
# SPDX-License-Identifier: BSD-3-Clause

"""SplitSim thread partitions of the CacheLens CHI and MESI hierarchies.

``attach`` assigns CPUs with their private caches, LLC slices (CHI HNFs,
MESI_Three_Level L3 controllers) with their own SimpleNetwork routers, peer
boards and whole SimObject subtrees to gem5 event queues, and creates the
``SplitRubyThreadBridge`` that runs those queues as threads of one process.
Everything not assigned stays on queue 0. Only network int links between
routers on different queues are cut: the bridge stages their messages and
delivers them, with their native issue tick and latency, at a global fence
every quantum, so the quantum must not exceed any cut link's latency.

Call it after ``board._pre_instantiate()`` (the network is connected) and
before ``m5.instantiate()``. With the simulation stopped, call
``root.split_hnf.activate()`` before and ``root.split_hnf.deactivate()``
after the partitioned ``m5.simulate``. Activation must be cold (before the
first ``m5.simulate``) or follow a consumed workbegin exit.

Fenced mode keeps one event queue but stages cut-link messages and IO
crossings exactly as thread mode does, delivering them at the same fence ticks
in the same canonical order: it is the thread schedule on one host thread, so
a fenced and a thread run of the same layout are identical (DPDK, RDMA and
Linux on both ISAs). Model state shared across partitions outside the bridge
breaks this: libc rand() in the O3 indirect predictor did, until it got a
per-predictor Random.

Only message transport differs by protocol: MESI_Three_Level crosses through
its checked wire codec, CHI (no codec) through shared-process value clones.
Moving a CPU requires ``System.partition_timing``: its interrupt controller
and the shared devices (ARM GIC/timers, x86 IOAPIC/MSI/IPI into the local
APIC) then meet over wires of ``partition_wire_latency``, the lookahead the
quantum must not exceed. Devices, DMA requestors, memory controllers and
directories remain on their board's base queue; their crossings use the
timed handoffs.

In thread mode a cut buffer holds a message only from its delivery at the
fence; the staging time before is reported per buffer by ``SPLIT_FS_STAGE``
(``occupancy_contract``). The raw ``m_buf_msgs`` average of a cut buffer
therefore differs from an unpartitioned run by the staged ticks divided by
the measured interval; fenced and thread runs stage identically.
"""

from m5.objects import (
    DerivedClockDomain,
    SrcClockDomain,
)
from m5.proxy import BaseProxy
from m5.ticks import fixGlobalFrequency

from gem5.coherence_protocol import CoherenceProtocol

MODES = ("native", "codec", "fenced", "thread")
OCCUPANCY_CONTRACT = "physical-buffer-plus-explicit-staging-v1"


def _clock_period(obj):
    """Ticks per cycle of ``obj``'s fixed clock domain."""
    domain = obj.clk_domain
    divider = 1
    while True:
        while isinstance(domain, BaseProxy):
            domain = domain.unproxy(obj)
        if isinstance(domain, DerivedClockDomain):
            divider *= int(domain.clk_divider)
            obj, domain = domain, domain.clk_domain
            continue
        if not isinstance(domain, SrcClockDomain) or len(domain.clock) != 1:
            raise ValueError(
                f"{obj.path()}: cut links need one fixed source clock"
            )
        return int(domain.clock[0].getValue()) * divider


def _private_caches(hierarchy, cpu, chi):
    """(trees moved with one CPU, those of them with a network router)."""
    if chi:
        cluster = hierarchy.core_clusters[cpu]
        caches = [cluster.l1i, cluster.l1d, cluster.l2]
        return caches, caches
    # MESI_Three_Level: the private L1 (L0Cache) reaches its private L2
    # (L1Cache) over direct buffers; only the L2 has a router.
    return ([hierarchy.l1_controllers[cpu], hierarchy.l2_controllers[cpu]],
            [hierarchy.l2_controllers[cpu]])


def _llc_groups(llcs, queues):
    """Split the LLC slices into contiguous, equal groups, one per queue."""
    if len(llcs) % len(queues):
        raise ValueError(
            f"{len(llcs)} LLC slices cannot be split evenly across {len(queues)} queues"
        )
    per_queue = len(llcs) // len(queues)
    return [(llc, queues[index // per_queue]) for index, llc in enumerate(llcs)]


def _partition_board(board, cpus, llc_queues, base, quantum, own_into):
    """Assign one board's objects to queues; return its routed controllers,
    routers and cut links. CPUs in ``cpus`` (index -> queue) move with their
    private caches and routers, LLC slices spread over ``llc_queues``, and
    everything else to ``base`` (0: stays where unlisted objects stay)."""
    hierarchy = board.get_cache_hierarchy()
    protocol = hierarchy.get_coherence_protocol()
    chi = protocol == CoherenceProtocol.CHI
    if not chi and protocol != CoherenceProtocol.MESI_THREE_LEVEL:
        raise ValueError("attach supports the CacheLens CHI and MESI hierarchies")
    network = hierarchy.ruby_system.network
    if not network.ext_links or not network.int_links:
        raise ValueError("attach after board._pre_instantiate()")
    cores = board.get_processor().get_cores()
    if any(not isinstance(c, int) or not 0 <= c < len(cores) for c in cpus):
        raise ValueError("cpus must name existing CPU indices")
    if cpus and not bool(getattr(board, "partition_timing", False)):
        raise ValueError("CPU partitions require System.partition_timing=True")

    pinned = {}
    for index, core in enumerate(cores):
        if index not in cpus:
            for obj in core.get_simobject().descendants():
                pinned[obj.path()] = "CPUs outside the layout stay on the board's queue"
            for tree in _private_caches(hierarchy, index, chi)[0]:
                for obj in tree.descendants():
                    pinned[obj.path()] = "private caches of unmoved CPUs stay on the board's queue"
    stay = (list(hierarchy.memory_controllers) + list(hierarchy.dma_requestors)
            + list(hierarchy.misc_nodes)) if chi else (
            list(hierarchy.directory_controllers) + list(hierarchy.dma_controllers))
    for controller in stay:
        for obj in controller.descendants():
            pinned[obj.path()] = "controllers with device or memory ports cannot move"

    def own(tree, role):
        for obj in tree.descendants():
            if obj.path() in pinned:
                raise ValueError(f"partition would move {obj.path()}: {pinned[obj.path()]}")
        own_into(tree, role)

    routed = []
    for cpu, role in sorted(cpus.items()):
        own(cores[cpu].get_simobject(), role)
        trees, with_router = _private_caches(hierarchy, cpu, chi)
        for tree in trees:
            own(tree, role)
        routed.extend((controller, role) for controller in with_router)
    if llc_queues:
        llcs = list(hierarchy.hnfs if chi else hierarchy.l3_controllers)
        for llc, role in _llc_groups(llcs, list(llc_queues)):
            own(llc, role)
            routed.append((llc, role))

    routers, router_role = [], {}
    for controller, role in routed:
        ext = [e for e in network.ext_links if e.ext_node is controller]
        if len(ext) != 1:
            raise ValueError(f"{controller.path()}: expected one ext link")
        router = ext[0].int_node
        own(router, role)
        routers.append(router)
        router_role[router.path()] = role
    moved = {c.path(): role for c, role in routed}
    for link in network.ext_links:
        role = router_role.get(link.int_node.path())
        if role is not None and moved.get(link.ext_node.path(), base) != role:
            raise ValueError(f"{link.int_node.path()} serves controllers on two queues")

    fixGlobalFrequency()
    ruby_period = _clock_period(hierarchy.ruby_system)
    if cpus:
        # Ruby PIO handoffs have one Ruby cycle of lookahead, the interrupt
        # wires partition_wire_latency, the ARM GIC its int_latency.
        lookahead = [ruby_period, int(board.partition_wire_latency.getValue())]
        if hasattr(board, "realview"):
            lookahead.append(int(board.realview.gic.int_latency.getValue()))
        if quantum > min(lookahead):
            raise ValueError(f"quantum {quantum} exceeds the CPU partition lookahead {min(lookahead)}")
    links = []
    for index, link in enumerate(network.int_links):
        source = router_role.get(link.src_node.path(), base)
        destination = router_role.get(link.dst_node.path(), base)
        if destination:
            # Link buffers are parented under int_links, not their consumers.
            own(link, destination)
        if source == destination:
            continue
        period = _clock_period(link.src_node)
        if period != ruby_period or _clock_period(link.dst_node) != ruby_period:
            raise ValueError(f"{link.path()}: cut endpoints must use the Ruby clock")
        latency = int(link.latency) * period
        if quantum > latency:
            raise ValueError(
                f"quantum {quantum} exceeds the {latency}-tick lookahead of {link.path()}"
            )
        if any(int(buffer.buffer_size) != 0 for buffer in link.buffers):
            raise ValueError(f"{link.path()}: bounded cut buffers unsupported")
        links.append(dict(index=index, link=link.path(), source=source,
                          destination=destination, latency=latency,
                          buffers=list(link.buffers)))
    if base:
        # The rest of the board (devices, memory, LLC, idle CPUs) moves whole.
        own_into(board, base, keep_owned=True)
    return dict(routed=routed, routers=routers, router_role=router_role, links=links,
                ruby=hierarchy.ruby_system, ruby_period=ruby_period, chi=chi)


def attach(
    root,
    board,
    mode,
    cpus=None,
    llc_queues=(),
    peers=(),
    systems=(),
    quantum=1000,
    value_transport=None,
    spin_wait=False,
    fuse_sync=False,
    mailbox_fence=False,
):
    """Partition one board's CPUs and LLC, peer boards and whole systems.

    ``cpus`` maps CPU index to queue: each listed CPU moves with its private
    caches and their routers, and the network links between queues are cut.
    ``llc_queues`` lists the queues the LLC slices (CHI HNFs, MESI L3) spread
    over, in equal contiguous groups. ``peers`` lists ``(board, cpus, queue)``:
    another board of the same protocol whose listed CPUs move as above and
    whose remaining objects move whole to ``queue``. ``systems`` lists
    ``(simobject, queue)``: each subtree moves whole, with no Ruby cut inside
    it. Boards and systems may cross each other only through timed handoffs
    (for example the two ends of a SplitEtherLink). Everything else,
    including the first board's devices, DMA, directories/memory and unlisted
    CPUs, stays on queue 0. ``value_transport`` defaults to clones for CHI (no
    wire codec) and to the checked wire codec for MESI_Three_Level.
    """
    cpus = dict(cpus or {})
    if mode not in MODES:
        raise ValueError(f"mode must be one of {', '.join(MODES)}")
    if spin_wait and mode != "thread":
        raise ValueError("spin_wait requires thread mode")
    if fuse_sync and mode != "thread":
        raise ValueError("fuse_sync requires thread mode")
    if mailbox_fence and not (mode == "thread" and spin_wait and fuse_sync):
        raise ValueError("mailbox_fence requires thread, spin_wait and fuse_sync")
    if not isinstance(quantum, int) or quantum <= 0:
        raise ValueError("quantum must be a positive number of ticks")
    if getattr(root, "split_hnf", None) is not None:
        raise ValueError("root already has a thread bridge")
    if (cpus or any(peer_cpus for _, peer_cpus, _ in peers)) and mode == "native":
        raise ValueError("CPU partitions require codec, fenced or thread mode")

    managers = {}

    def own_into(tree, role, keep_owned=False):
        if not isinstance(role, int) or role < 1:
            raise ValueError(f"{tree.path()}: queue must be >= 1")
        for obj in tree.descendants():
            path = obj.path()
            previous = managers.get(path)
            if previous and keep_owned:
                continue
            if previous and previous[1] != role:
                raise ValueError(f"Conflicting ownership: {path}")
            managers[path] = (obj, role)

    parts = [_partition_board(board, cpus, llc_queues, 0, quantum, own_into)]
    for peer, peer_cpus, base in peers:
        if not isinstance(base, int) or base < 1:
            raise ValueError(f"{peer.path()}: peer board queue must be >= 1")
        parts.append(_partition_board(peer, dict(peer_cpus), (), base, quantum, own_into))
    if len({part["chi"] for part in parts}) != 1:
        raise ValueError("partitioned boards must share one coherence protocol")
    chi = parts[0]["chi"]
    if value_transport is None:
        value_transport = chi
    if chi and mode in ("codec", "thread") and not value_transport:
        raise ValueError("CHI has no wire codec; codec and thread modes need value_transport")

    board_paths = [b.path() for b in [board, *(peer for peer, _, _ in peers)]]
    for system, role in systems:
        path = system.path()
        if any((path + ".").startswith(b + ".") or (b + ".").startswith(path + ".") for b in board_paths):
            raise ValueError(f"{path} overlaps a partitioned board")
        own_into(system, role)

    roles = sorted({role for _, role in managers.values()})
    queue_count = max(roles, default=0) + 1
    if roles != list(range(1, queue_count)) or not 2 <= queue_count <= 16:
        raise ValueError("queues must be numbered 1..N-1 (N <= 16) without gaps")

    routed = [entry for part in parts for entry in part["routed"]]
    links = [dict(link, ruby=part["ruby"]) for part in parts for link in part["links"]]
    buffers = [buffer for link in links for buffer in link["buffers"]]
    if not buffers and not peers and not systems:
        raise ValueError("layout cuts no network links")
    from m5.objects import SplitRubyThreadBridge

    ordered = sorted(managers.values(), key=lambda entry: entry[0].path())
    root.sim_quantum = quantum
    root.split_hnf = SplitRubyThreadBridge(
        ruby_system=board.get_cache_hierarchy().ruby_system,
        control_cpu=board.get_processor().get_cores()[0].get_simobject(),
        mode=mode,
        quantum=quantum,
        spin_wait=spin_wait,
        fuse_sync=fuse_sync,
        mailbox_fence=mailbox_fence,
        queue_count=queue_count,
        managers=[obj for obj, _ in ordered],
        manager_roles=[role for _, role in ordered],
        controllers=[controller for controller, _ in routed],
        routers=[router for part in parts for router in part["routers"]],
        router_roles=[role for _, role in routed],
        value_transport=value_transport,
        buffers=buffers,
        buffer_ruby_systems=[link["ruby"] for link in links for _ in link["buffers"]] if peers else [],
        source_roles=[link["source"] for link in links for _ in link["buffers"]],
        destination_roles=[link["destination"] for link in links for _ in link["buffers"]],
    )
    return dict(
        mode=mode,
        queue_count=queue_count,
        quantum=quantum,
        value_transport=value_transport,
        cpu_roles={int(cpu): role for cpu, role in sorted(cpus.items())},
        llc_queues=list(llc_queues),
        peers={peer.path(): dict(cpu_roles={int(c): r for c, r in sorted(dict(peer_cpus).items())}, queue=base)
               for peer, peer_cpus, base in peers},
        systems={system.path(): role for system, role in systems},
        links=[dict({k: v for k, v in link.items() if k != "ruby"},
                    buffers=[buffer.path() for buffer in link["buffers"]]) for link in links],
        cut_buffers=len(buffers),
    )
