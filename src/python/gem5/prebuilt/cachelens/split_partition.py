# Copyright (c) 2026 minhuw
# SPDX-License-Identifier: BSD-3-Clause

"""SplitSim thread partitions of the CacheLens CHI hierarchy.

``attach_chi`` assigns whole Ruby controllers, together with their own
SimpleNetwork routers, to gem5 event queues and creates the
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

Fenced mode keeps one event queue and captures no Ruby messages. It dispatches
forced IO crossings in the same canonical order as thread mode.

CHI has no wire codec, so codec and thread modes use value transport
(shared-process message clones). CPU layouts require ARM partition_timing and
move whole CPU/private-cache subtrees. Devices, MiscNode, DMA requestors and
memory controllers remain on queue 0; their crossings use the timed handoffs.

In thread mode a cut buffer holds a message only from its delivery at the
fence; the staging time before is reported per buffer by ``SPLIT_FS_STAGE``
(``occupancy_contract``). The raw ``m_buf_msgs`` average of a cut buffer
therefore differs from a serial run by exactly the staged ticks divided by
the measured interval; every other statistic is expected to be identical.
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


def _hnf_queues(hierarchy, queues):
    """Split the HNFs into ``queues`` contiguous, equal groups (queues 1..)."""
    hnfs = list(hierarchy.hnfs)
    if not hnfs or len(hnfs) % queues:
        raise ValueError(
            f"{len(hnfs)} HNFs cannot be split evenly across {queues} queues"
        )
    per_queue = len(hnfs) // queues
    return [(hnf, 1 + index // per_queue) for index, hnf in enumerate(hnfs)]


# Each layout maps the hierarchy to (controller, queue) pairs, queue >= 1.
LAYOUTS = {
    "hnf1": lambda hierarchy: _hnf_queues(hierarchy, 1),
    "hnf2": lambda hierarchy: _hnf_queues(hierarchy, 2),
}


# (number of RX cores, expected total cores, number of HNF queues, whether
# CPU0 gets its own queue). Unmoved CPUs and HNFs stay on queue 0.
CPU_LAYOUTS = {
    "cpu4": (4, 8, 0, False),
    "cpu4-control-hnf1": (4, 8, 1, True),
    "cpu4-control-hnf2": (4, 8, 2, True),
    "cpu3-control-hnf1": (3, 4, 1, True),
    "cpu3-control-hnf2": (3, 4, 2, True),
    "cpu1-control-hnf1": (1, 2, 1, True),
}


def _cpu_roles(board, layout):
    workers, total, groups, control = CPU_LAYOUTS[layout]
    cores = board.get_processor().get_cores()
    hierarchy = board.get_cache_hierarchy()
    if len(cores) != total or len(hierarchy.core_clusters) != total:
        raise ValueError(f"{layout} requires {total} complete CPU/cache clusters")
    cpu_roles = {i: i for i in range(1, workers + 1)}
    if control:
        cpu_roles[0] = workers + 1
    controllers = []
    for cpu, role in cpu_roles.items():
        cluster = hierarchy.core_clusters[cpu]
        controllers.extend((cache, role) for cache in (cluster.l1i, cluster.l1d, cluster.l2))
    if groups:
        controllers.extend((hnf, role + max(cpu_roles.values()))
                           for hnf, role in _hnf_queues(hierarchy, groups))
    return cpu_roles, controllers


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


def _pinned_objects(board, hierarchy, cpu_roles):
    """Objects that must stay on queue 0, with the reason."""
    pinned = {}

    def pin(tree, reason):
        for obj in tree.descendants():
            pinned[obj.path()] = reason

    cpu = "CPUs and private caches outside the layout stay on queue 0"
    for index, core in enumerate(board.get_processor().get_cores()):
        if index not in cpu_roles:
            pin(core.get_simobject(), cpu)
    for index, cluster in enumerate(hierarchy.core_clusters):
        if index not in cpu_roles:
            for cache in (cluster.l1i, cluster.l1d, cluster.l2):
                pin(cache, cpu)
    port = "controllers with device or memory ports cannot move"
    for controller in (
        list(hierarchy.memory_controllers)
        + list(hierarchy.dma_requestors)
        + list(hierarchy.misc_nodes)
    ):
        pin(controller, port)
    return pinned


def attach_roles(
    root,
    board,
    mode,
    layout,
    roles,
    quantum=1000,
    value_transport=True,
    spin_wait=False,
    fuse_sync=False,
    mailbox_fence=False,
):
    """Partition CHI controllers by an explicit ``(controller, queue)`` map.

    Each listed controller moves, with all of its descendants and its own
    router, to its queue (>= 1); queues must be numbered 1..N-1 without
    gaps. Returns metadata describing the partition and its cut links.
    """
    if mode not in MODES:
        raise ValueError(f"mode must be one of {', '.join(MODES)}")
    if mode in ("codec", "thread") and not value_transport:
        raise ValueError(
            "CHI has no wire codec; codec and thread modes need "
            "value_transport=True"
        )
    if spin_wait and mode != "thread":
        raise ValueError("spin_wait requires thread mode")
    if not isinstance(quantum, int) or quantum <= 0:
        raise ValueError("quantum must be a positive number of ticks")
    if getattr(root, "split_hnf", None) is not None:
        raise ValueError("root already has a thread bridge")
    if fuse_sync and mode != "thread":
        raise ValueError("fuse_sync requires thread mode")
    if mailbox_fence and not (mode == "thread" and spin_wait and fuse_sync):
        raise ValueError("mailbox_fence requires thread, spin_wait and fuse_sync")
    hierarchy = board.get_cache_hierarchy()
    cpu_roles = {}
    if layout in CPU_LAYOUTS:
        if mode not in ("codec", "fenced", "thread"):
            raise ValueError("CPU layouts require codec, fenced or thread mode")
        if not bool(getattr(board, "partition_timing", False)):
            raise ValueError("CPU layouts require ArmSystem.partition_timing=True")
        cpu_roles, expected = _cpu_roles(board, layout)
        roles = list(roles)
        if {(c.path(), q) for c, q in roles} != {(c.path(), q) for c, q in expected}:
            raise ValueError("Partial CPU/cache ownership is unsupported")
    if hierarchy.get_coherence_protocol() != CoherenceProtocol.CHI or not (
        hasattr(hierarchy, "hnfs") and hasattr(hierarchy, "core_clusters")
    ):
        raise ValueError("attach requires the CacheLens CHI hierarchy")
    network = hierarchy.ruby_system.network
    if not network.ext_links or not network.int_links:
        raise ValueError("attach after board._pre_instantiate()")

    controllers, role_of = [], {}
    for controller, role in roles:
        if not isinstance(role, int) or not 1 <= role <= 15:
            raise ValueError(f"{controller.path()}: queue must be in 1..15")
        if controller.path() in role_of:
            raise ValueError(f"{controller.path()}: assigned twice")
        role_of[controller.path()] = role
        controllers.append((controller, role))
    queue_count = max(role_of.values(), default=0) + 1
    if sorted(set(role_of.values())) != list(range(1, queue_count)):
        raise ValueError("queues must be numbered 1..N-1 without gaps")

    pinned = _pinned_objects(board, hierarchy, cpu_roles)
    managers = {}

    def own(tree, role):
        for obj in tree.descendants():
            path = obj.path()
            if path in pinned:
                raise ValueError(f"{layout} would move {path}: {pinned[path]}")
            previous = managers.get(path)
            if previous and previous[1] != role:
                raise ValueError(f"Conflicting ownership: {path}")
            managers[path] = (obj, role)

    for cpu, role in cpu_roles.items():
        own(board.get_processor().get_cores()[cpu].get_simobject(), role)
        own(hierarchy.core_clusters[cpu], role)

    routers, router_role = [], {}
    for controller, role in controllers:
        own(controller, role)
        ext = [e for e in network.ext_links if e.ext_node is controller]
        if len(ext) != 1:
            raise ValueError(f"{controller.path()}: expected one ext link")
        router = ext[0].int_node
        own(router, role)
        routers.append(router)
        router_role[router.path()] = role
    # A moved router must not also serve a controller left on another queue.
    for link in network.ext_links:
        role = router_role.get(link.int_node.path())
        if role is not None and role_of.get(link.ext_node.path(), 0) != role:
            raise ValueError(
                f"{link.int_node.path()} serves controllers on two queues"
            )

    fixGlobalFrequency()
    ruby_period = _clock_period(hierarchy.ruby_system) if cpu_roles else None
    if cpu_roles:
        wire_latency = int(board.partition_wire_latency.getValue())
        gic_latency = int(board.realview.gic.int_latency.getValue())
        if ruby_period != 1000 or quantum > min(ruby_period, wire_latency, gic_latency):
            raise ValueError("CPU partitions require 1GHz Ruby and quantum <= wire/PIO/GIC lookahead")
    buffers, sources, destinations, links = [], [], [], []
    for index, link in enumerate(network.int_links):
        source = router_role.get(link.src_node.path(), 0)
        destination = router_role.get(link.dst_node.path(), 0)
        if cpu_roles and destination:
            # Link buffers are parented under int_links, not their consumers.
            own(link, destination)
        if source == destination:
            continue
        # The source router's throttle enqueues with the link latency.
        period = _clock_period(link.src_node)
        if cpu_roles and (period != ruby_period or _clock_period(link.dst_node) != ruby_period):
            raise ValueError(f"{link.path()}: cut endpoints must use the Ruby clock")
        latency = int(link.latency) * period
        if quantum > latency:
            raise ValueError(
                f"quantum {quantum} exceeds the {latency}-tick lookahead of "
                f"{link.path()}"
            )
        if any(int(buffer.buffer_size) != 0 for buffer in link.buffers):
            raise ValueError(f"{link.path()}: bounded cut buffers unsupported")
        buffers.extend(link.buffers)
        sources.extend([source] * len(link.buffers))
        destinations.extend([destination] * len(link.buffers))
        links.append(
            dict(
                index=index,
                link=link.path(),
                source=source,
                destination=destination,
                latency=latency,
                buffers=[buffer.path() for buffer in link.buffers],
            )
        )
    if not buffers:
        raise ValueError(f"{layout} cuts no network links")

    from m5.objects import SplitRubyThreadBridge

    ordered = sorted(managers.values(), key=lambda entry: entry[0].path())
    root.sim_quantum = quantum
    root.split_hnf = SplitRubyThreadBridge(
        ruby_system=hierarchy.ruby_system,
        control_cpu=board.get_processor().get_cores()[0].get_simobject(),
        mode=mode,
        quantum=quantum,
        spin_wait=spin_wait,
        fuse_sync=fuse_sync,
        mailbox_fence=mailbox_fence,
        queue_count=queue_count,
        managers=[obj for obj, _ in ordered],
        manager_roles=[role for _, role in ordered],
        controllers=[controller for controller, _ in controllers],
        routers=routers,
        router_roles=[role for _, role in controllers],
        value_transport=value_transport,
        buffers=buffers,
        source_roles=sources,
        destination_roles=destinations,
    )
    return dict(
        layout=layout,
        mode=mode,
        queue_count=queue_count,
        quantum=quantum,
        value_transport=value_transport,
        spin_wait=spin_wait,
        cpu_roles=cpu_roles,
        ruby_period=ruby_period,
        fuse_sync=fuse_sync,
        mailbox_fence=mailbox_fence,
        roles={controller.path(): role for controller, role in controllers},
        routers=dict(router_role),
        links=links,
        cut_buffers=len(buffers),
        managers={path: role for path, (_, role) in sorted(managers.items())},
        occupancy_contract=OCCUPANCY_CONTRACT,
    )


def attach_chi(
    root,
    board,
    mode,
    layout,
    quantum=1000,
    value_transport=True,
    spin_wait=False,
    fuse_sync=False,
    mailbox_fence=False,
):
    """Partition the CacheLens CHI hierarchy with a named layout.

    hnf1: every HNF and its router on queue 1, the rest on queue 0.
    hnf2: the first half of the HNFs on queue 1, the second half on queue 2.
    """
    if layout not in (*LAYOUTS, *CPU_LAYOUTS):
        raise ValueError(f"layout must be one of {', '.join((*LAYOUTS, *CPU_LAYOUTS))}")
    hierarchy = board.get_cache_hierarchy()
    if not hasattr(hierarchy, "hnfs"):
        raise ValueError("attach requires the CacheLens CHI hierarchy")
    return attach_roles(
        root,
        board,
        mode,
        layout,
        _cpu_roles(board, layout)[1] if layout in CPU_LAYOUTS else LAYOUTS[layout](hierarchy),
        quantum=quantum,
        value_transport=value_transport,
        spin_wait=spin_wait,
        fuse_sync=fuse_sync,
        mailbox_fence=mailbox_fence,
    )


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


def _partition_board(board, cpus, llc_queue, base, quantum, own_into):
    """Assign one board's objects to queues; return its routed controllers,
    routers and cut links. CPUs in ``cpus`` (index -> queue) move with their
    private caches and routers, LLC slices to ``llc_queue`` if nonzero, and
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
    if chi and cpus and not bool(getattr(board, "partition_timing", False)):
        raise ValueError("CHI CPU partitions require ArmSystem.partition_timing=True")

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
    if llc_queue:
        for llc in (hierarchy.hnfs if chi else hierarchy.l3_controllers):
            own(llc, llc_queue)
            routed.append((llc, llc_queue))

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
    if routed and quantum > ruby_period:
        raise ValueError("Ruby PIO handoffs need quantum <= one Ruby cycle")
    if chi and cpus:
        wire_latency = int(board.partition_wire_latency.getValue())
        gic_latency = int(board.realview.gic.int_latency.getValue())
        if ruby_period != 1000 or quantum > min(ruby_period, wire_latency, gic_latency):
            raise ValueError("CPU partitions require 1GHz Ruby and quantum <= wire/PIO/GIC lookahead")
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
    cpus,
    llc_queue=0,
    systems=(),
    peers=(),
    quantum=1000,
    value_transport=None,
    spin_wait=False,
    fuse_sync=False,
    mailbox_fence=False,
):
    """Partition one board's CPUs (MESI_Three_Level or CHI), peer boards and
    whole systems.

    ``cpus`` maps CPU index to queue: each listed CPU moves with its private
    caches and their routers, and the network links between queues are cut.
    ``llc_queue`` moves every LLC slice (MESI L3 / CHI HNF) with its router.
    ``peers`` lists ``(board, cpus, queue)``: another board of the same
    protocol whose listed CPUs move as above and whose remaining objects move
    whole to ``queue``. ``systems`` lists ``(simobject, queue)``: each subtree
    moves whole, with no Ruby cut inside it. Boards and systems may cross
    each other only through timed handoffs (for example the two ends of a
    SplitEtherLink). Everything else, including the first board's devices,
    DMA, directories/memory and unlisted CPUs, stays on queue 0.
    ``value_transport`` defaults to clones for CHI (no wire codec) and to
    the checked wire codec for MESI_Three_Level.
    """
    if mode not in ("fenced", "thread"):
        raise ValueError("attach partitions need fenced or thread mode")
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

    parts = [_partition_board(board, cpus, llc_queue, 0, quantum, own_into)]
    for peer, peer_cpus, base in peers:
        if not isinstance(base, int) or base < 1:
            raise ValueError(f"{peer.path()}: peer board queue must be >= 1")
        parts.append(_partition_board(peer, peer_cpus, 0, base, quantum, own_into))
    if len({part["chi"] for part in parts}) != 1:
        raise ValueError("partitioned boards must share one coherence protocol")
    chi = parts[0]["chi"]
    if value_transport is None:
        value_transport = chi
    if chi and mode == "thread" and not value_transport:
        raise ValueError("CHI has no wire codec; thread mode needs value_transport")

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
        spin_wait=spin_wait,
        fuse_sync=fuse_sync,
        mailbox_fence=mailbox_fence,
        cpu_roles={int(cpu): role for cpu, role in sorted(cpus.items())},
        llc_queue=llc_queue,
        peers={peer.path(): dict(cpu_roles={int(c): r for c, r in sorted(peer_cpus.items())}, queue=base)
               for peer, peer_cpus, base in peers},
        systems={system.path(): role for system, role in systems},
        ruby_period=parts[0]["ruby_period"],
        roles={controller.path(): role for controller, role in routed},
        routers={path: role for part in parts for path, role in part["router_role"].items()},
        links=[dict({k: v for k, v in link.items() if k != "ruby"},
                    buffers=[buffer.path() for buffer in link["buffers"]]) for link in links],
        cut_buffers=len(buffers),
        managers={path: role for path, (_, role) in sorted(managers.items())},
        occupancy_contract=OCCUPANCY_CONTRACT,
    )
