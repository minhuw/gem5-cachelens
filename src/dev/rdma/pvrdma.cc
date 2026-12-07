// SPDX-License-Identifier: BSD-3-Clause

#include "dev/rdma/pvrdma.hh"

#include <cstring>
#include <string>

#include "base/logging.hh"
#include "mem/packet_access.hh"
#include "sim/core.hh"
#include "sim/serialize.hh"

namespace gem5
{

Pvrdma::DmaStats::DmaStats(statistics::Group *parent)
    : statistics::Group(parent, "dma"),
      ADD_STAT(descDmaReads, statistics::units::Count::get(), "descDmaReads issued by device"),
      ADD_STAT(descDmaWrites, statistics::units::Count::get(), "descDmaWrites issued by device"),
      ADD_STAT(descDmaRdBytes, statistics::units::Byte::get(), "descDmaRdBytes issued by device"),
      ADD_STAT(descDmaWrBytes, statistics::units::Byte::get(), "descDmaWrBytes issued by device"),
      ADD_STAT(payloadDmaReads, statistics::units::Count::get(), "payloadDmaReads issued by device"),
      ADD_STAT(payloadDmaWrites, statistics::units::Count::get(), "payloadDmaWrites issued by device"),
      ADD_STAT(payloadDmaRdBytes, statistics::units::Byte::get(), "payloadDmaRdBytes issued by device"),
      ADD_STAT(payloadDmaWrBytes, statistics::units::Byte::get(), "payloadDmaWrBytes issued by device"),
      ADD_STAT(datapathMaxOutstanding, statistics::units::Count::get(),
               "Maximum datapath DMA requests in flight"),
      ADD_STAT(datapathMaxQueued, statistics::units::Count::get(),
               "Maximum datapath DMA requests waiting to issue")
{
}

Pvrdma::TransportStats::TransportStats(Pvrdma &parent)
    : statistics::Group(&parent, "transport"), device(parent),
      ADD_STAT(txDataFramesAccepted, statistics::units::Count::get(),
               "DATA frames accepted by the downstream Ethernet peer"),
      ADD_STAT(txDataEncodedBytesAccepted, statistics::units::Byte::get(),
               "Encoded DATA bytes accepted for Ethernet serialization"),
      ADD_STAT(txDataPayloadBytesAccepted, statistics::units::Byte::get(),
               "DATA payload bytes accepted, including retries"),
      ADD_STAT(txNewDataSegmentsAccepted, statistics::units::Count::get(),
               "First accepted transmissions of logical DATA segments"),
      ADD_STAT(txNewDataPayloadBytesAccepted,
               statistics::units::Byte::get(),
               "Payload bytes in first accepted DATA transmissions"),
      ADD_STAT(txRetransmittedSegmentsAccepted,
               statistics::units::Count::get(),
               "Accepted retransmissions of logical DATA segments"),
      ADD_STAT(txRetransmittedPayloadBytesAccepted,
               statistics::units::Byte::get(),
               "Payload bytes in accepted retransmissions"),
      ADD_STAT(txControlFramesAccepted, statistics::units::Count::get(),
               "ACK, NAK, and RNR frames accepted downstream"),
      ADD_STAT(txControlEncodedBytesAccepted,
               statistics::units::Byte::get(),
               "Encoded control bytes accepted for serialization"),
      ADD_STAT(txDataSerializationTicks, statistics::units::Tick::get(),
               "Observed downstream DATA serialization busy ticks"),
      ADD_STAT(txControlSerializationTicks, statistics::units::Tick::get(),
               "Observed downstream control serialization busy ticks"),
      ADD_STAT(txSegmentsInFlight, statistics::units::Count::get(),
               "Live unique sent DATA segments not cumulatively retired"),
      ADD_STAT(txSegmentsInFlightAtReset, statistics::units::Count::get(),
               "Live sent DATA segments at statistics reset"),
      ADD_STAT(txSegmentsAcknowledged, statistics::units::Count::get(),
               "Unique DATA segments cumulatively acknowledged"),
      ADD_STAT(txSegmentsAbandoned, statistics::units::Count::get(),
               "Unique in-flight DATA segments abandoned by terminal error"),
      ADD_STAT(txMaxSegmentsInFlight, statistics::units::Count::get(),
               "Maximum live unique DATA segments after reset"),
      ADD_STAT(txSegmentsInFlightTicks, statistics::units::Count::get(),
               "Integral of live DATA segments over ticks"),
      ADD_STAT(txAckTimeouts, statistics::units::Count::get(),
               "Requester ACK timeouts"),
      ADD_STAT(txSequenceNaksReceived, statistics::units::Count::get(),
               "Sequence NAKs received by the requester"),
      ADD_STAT(txRnrNaksReceived, statistics::units::Count::get(),
               "RNR NAKs received by the requester"),
      ADD_STAT(txQpPayloadBytes, statistics::units::Byte::get(),
               "DATA payload bytes transmitted per QP handle"),
      ADD_STAT(rxDataFramesReceived, statistics::units::Count::get(),
               "Routed decoded DATA frames accepted by the device"),
      ADD_STAT(rxDataEncodedBytesReceived, statistics::units::Byte::get(),
               "Encoded bytes in accepted routed DATA frames"),
      ADD_STAT(rxDataPayloadBytesReceived, statistics::units::Byte::get(),
               "Payload bytes in accepted routed DATA frames"),
      ADD_STAT(rxNewDataSegmentsCommitted, statistics::units::Count::get(),
               "Unique in-order DATA segments committed by payload DMA"),
      ADD_STAT(rxNewDataPayloadBytesCommitted,
               statistics::units::Byte::get(),
               "Unique in-order payload bytes committed by DMA"),
      ADD_STAT(rxDuplicateDataFrames, statistics::units::Count::get(),
               "Accepted DATA frames classified as duplicate or replay"),
      ADD_STAT(rxOutOfOrderDataFrames, statistics::units::Count::get(),
               "Accepted DATA frames classified as future sequence"),
      ADD_STAT(rxQueuedSegments, statistics::units::Count::get(),
               "Live DATA frames in the bounded receive backlog"),
      ADD_STAT(rxQueuedSegmentsAtReset, statistics::units::Count::get(),
               "Receive backlog at statistics reset"),
      ADD_STAT(rxSegmentsEnqueued, statistics::units::Count::get(),
               "DATA frames admitted to the receive backlog"),
      ADD_STAT(rxSegmentsDequeued, statistics::units::Count::get(),
               "DATA frames removed from the receive backlog"),
      ADD_STAT(rxSegmentsDiscarded, statistics::units::Count::get(),
               "Queued DATA frames discarded by reset or cleanup"),
      ADD_STAT(rxMaxQueuedSegments, statistics::units::Count::get(),
               "Maximum live receive backlog after reset"),
      ADD_STAT(rxSegmentsOverflowed, statistics::units::Count::get(),
               "In-order DATA frames dropped on a full receive buffer"),
      ADD_STAT(rxRnrNaksSent, statistics::units::Count::get(),
               "RNR NAKs sent by the responder"),
      ADD_STAT(rxSequenceNaksSent, statistics::units::Count::get(),
               "Sequence NAKs sent by the responder"),
      ADD_STAT(rxAcksSent, statistics::units::Count::get(),
               "Coalesced cumulative ACKs queued by the responder"),
      ADD_STAT(rxQpPayloadBytes, statistics::units::Byte::get(),
               "Payload bytes placed per QP handle")
{
    txQpPayloadBytes.init(pvrdma::ObjectTableEntries);
    rxQpPayloadBytes.init(pvrdma::ObjectTableEntries);
}

void
Pvrdma::TransportStats::preDumpStats()
{
    statistics::Group::preDumpStats();
    device.sampleTransportSerialization();
    device.sampleInFlight();
}

Pvrdma::QueueStats::QueueStats(Pvrdma &parent)
    : statistics::Group(&parent, "queues"), device(parent),
      ADD_STAT(sqDepth, statistics::units::Count::get(),
               "Aggregate live SQ depth"),
      ADD_STAT(rqDepth, statistics::units::Count::get(),
               "Aggregate live RQ depth"),
      ADD_STAT(cqDepth, statistics::units::Count::get(),
               "Aggregate live CQ depth"),
      ADD_STAT(sqOutstanding, statistics::units::Count::get(),
               "Observed outstanding SQ entries"),
      ADD_STAT(rqAvailable, statistics::units::Count::get(),
               "Observed available RQ entries"),
      ADD_STAT(cqOutstanding, statistics::units::Count::get(),
               "Observed outstanding CQ entries"),
      ADD_STAT(sqOutstandingAtReset, statistics::units::Count::get(),
               "SQ occupancy at statistics reset"),
      ADD_STAT(rqAvailableAtReset, statistics::units::Count::get(),
               "RQ occupancy at statistics reset"),
      ADD_STAT(cqOutstandingAtReset, statistics::units::Count::get(),
               "CQ occupancy at statistics reset"),
      ADD_STAT(sqPosted, statistics::units::Count::get(),
               "Observed SQ producer advances"),
      ADD_STAT(rqPosted, statistics::units::Count::get(),
               "Observed RQ producer advances"),
      ADD_STAT(sqConsumed, statistics::units::Count::get(),
               "Completed SQ consumer advances"),
      ADD_STAT(rqConsumed, statistics::units::Count::get(),
               "Completed RQ consumer advances"),
      ADD_STAT(cqReclaimed, statistics::units::Count::get(),
               "Observed CQ consumer advances"),
      ADD_STAT(cqPublished, statistics::units::Count::get(),
               "Published completion queue entries"),
      ADD_STAT(cqErrorPublished, statistics::units::Count::get(),
               "Published error completion queue entries"),
      ADD_STAT(cqPublicationRejected, statistics::units::Count::get(),
               "Rejected completion publication requests"),
      ADD_STAT(cqPublicationBackpressured, statistics::units::Count::get(),
               "Completion publications blocked by full rings"),
      ADD_STAT(cqBatches, statistics::units::Count::get(),
               "CQ producer publications (one per CQE batch)"),
      ADD_STAT(sqResetDiscarded, statistics::units::Count::get(),
               "SQ occupancy discarded by reset or removal"),
      ADD_STAT(rqResetDiscarded, statistics::units::Count::get(),
               "RQ occupancy discarded by reset or removal"),
      ADD_STAT(cqResetDiscarded, statistics::units::Count::get(),
               "CQ occupancy discarded by reset or removal"),
      ADD_STAT(doorbellWrites, statistics::units::Count::get(),
               "BAR2 doorbell writes"),
      ADD_STAT(sqDoorbells, statistics::units::Count::get(),
               "Accepted SQ doorbells"),
      ADD_STAT(rqDoorbells, statistics::units::Count::get(),
               "Accepted RQ doorbells"),
      ADD_STAT(cqPollDoorbells, statistics::units::Count::get(),
               "Accepted CQ poll doorbells"),
      ADD_STAT(cqArmDoorbells, statistics::units::Count::get(),
               "Accepted CQ arm doorbells"),
      ADD_STAT(cqArmSolicitedDoorbells, statistics::units::Count::get(),
               "Accepted solicited-only CQ arm doorbells"),
      ADD_STAT(doorbellWritesRejected, statistics::units::Count::get(),
               "Rejected BAR2 accesses"),
      ADD_STAT(ringObservationsRejected, statistics::units::Count::get(),
               "Rejected coherent ring snapshots"),
      ADD_STAT(conservationViolations, statistics::units::Count::get(),
               "Queue accounting conservation violations"),
      ADD_STAT(sqOccupancy, statistics::units::Count::get(),
               "Time-weighted aggregate SQ occupancy"),
      ADD_STAT(rqOccupancy, statistics::units::Count::get(),
               "Time-weighted aggregate RQ occupancy"),
      ADD_STAT(cqOccupancy, statistics::units::Count::get(),
               "Time-weighted aggregate CQ occupancy")
{
    sqOccupancy.init(0, 65534, 255);
    rqOccupancy.init(0, 65534, 255);
    cqOccupancy.init(0, 65534, 255);
}

void
Pvrdma::QueueStats::preDumpStats()
{
    statistics::Group::preDumpStats();
    device.sampleQueueOccupancy();
    device.checkQueueConservation();
}

Pvrdma::Pvrdma(const Params &p)
    : PciDevice(p), interface(name() + ".interface", *this),
      companionMacWordSwap(p.companion_mac_word_swap),
      controlCompletionLatency(p.control_completion_latency),
      maxOutstandingDma(p.max_outstanding_dma),
      rxBufferSegments(p.rx_buffer_segments),
      ackCoalesceSegments(p.ack_coalesce_segments),
      rqPrefetch(p.rq_prefetch),
      transportWindowSegments(p.transport_window_segments),
      dmaStats(this), transportStats(*this), queueStats(*this),
      dsrReadEvent([this] { dsrReadDone(); }, name() + ".dsrRead"),
      capsWriteEvent([this] { capsWriteDone(); }, name() + ".capsWrite"),
      commandReadEvent([this] { commandReadDone(); }, name() + ".commandRead"),
      objectDirectoryReadEvent([this] { objectDirectoryReadDone(); },
                               name() + ".objectDirectoryRead"),
      objectTableReadEvent([this] { objectTableReadDone(); },
                           name() + ".objectTableRead"),
      responseWriteEvent([this] { responseWriteDone(); },
                         name() + ".responseWrite"),
      observationEvent([this] { startObservation(); },
                       name() + ".queueObservation"),
      queueDmaEvent([this] { queueDmaDone(); }, name() + ".queueDma"),
      datapathEvent([this] { runDatapath(); }, name() + ".datapath")
{
    if (!p.ring_trace.empty()) {
        ringTrace = simout.create(p.ring_trace, false, true);
        fatal_if(!ringTrace, "%s: cannot create %s", name(), p.ring_trace);
        *ringTrace->stream() << "timestamp_ps,event,queue_id,index,head,len,"
                                "buffer_address,bytes\n";
        registerExitCallback([this] { ringTrace->stream()->flush(); });
    }
    fatal_if(!transportWindowSegments ||
                 transportWindowSegments >= pvrdma::PsnHalfRange,
             "PVRDMA transport_window_segments must be in [1, %u]",
             pvrdma::PsnHalfRange - 1);
    fatal_if(!maxOutstandingDma || !rxBufferSegments ||
                 !ackCoalesceSegments || !rqPrefetch,
             "PVRDMA max_outstanding_dma, rx_buffer_segments, "
             "ack_coalesce_segments and rq_prefetch must be nonzero");
    for (uint32_t handle = 1; handle < pvrdma::ObjectTableEntries;
         ++handle) {
        requesters[handle].timer = std::make_unique<EventFunctionWrapper>(
            [this, handle] { requesterTimer(handle); },
            name() + ".ackTimer" + std::to_string(handle));
        responders[handle].idleTimer =
            std::make_unique<EventFunctionWrapper>(
                [this, handle] { responderIdle(handle); },
                name() + ".receiveIdle" + std::to_string(handle));
    }
    const auto *mac = p.hardware_address.bytes();
    regs.macLow = static_cast<uint32_t>(mac[0]) |
                  (static_cast<uint32_t>(mac[1]) << 8) |
                  (static_cast<uint32_t>(mac[2]) << 16) |
                  (static_cast<uint32_t>(mac[3]) << 24);
    regs.macHigh = static_cast<uint32_t>(mac[4]) |
                   (static_cast<uint32_t>(mac[5]) << 8);
    regs.reset();
    capabilities = pvrdma::makeCapabilities(regs.macLow, regs.macHigh);
    queueStatsReset();
    transportStatsReset();
    statistics::registerResetCallback([this] {
        queueStatsReset();
        transportStatsReset();
    });
}

Port &
Pvrdma::getPort(const std::string &if_name, PortID idx)
{
    if (if_name == "interface")
        return interface;
    return PciDevice::getPort(if_name, idx);
}

void
Pvrdma::startup()
{
    PciDevice::startup();
    queueStatsReset();
    transportStatsReset();
}

Tick
Pvrdma::read(PacketPtr pkt)
{
    int bar;
    Addr offset;
    panic_if(!getBAR(pkt->getAddr(), bar, offset),
             "PVRDMA read from unmapped PCI address %#x", pkt->getAddr());
    if (bar == pvrdma::UarBar) {
        std::memset(pkt->getPtr<uint8_t>(), 0, pkt->getSize());
        queueStats.doorbellWritesRejected++;
        pkt->makeAtomicResponse();
        return pioDelay;
    }
    panic_if(bar != pvrdma::RegisterBar,
             "PVRDMA datapath BAR%d read is not implemented", bar);
    panic_if(!pvrdma::validRegisterAccess(offset, pkt->getSize()),
             "Invalid PVRDMA register read at offset %#x size %u", offset,
             pkt->getSize());

    const auto reg = pvrdma::decodeRegister(offset);
    panic_if(!pvrdma::registerReadable(reg),
             "Read from write-only PVRDMA register at offset %#x", offset);

    uint32_t value = 0;
    switch (reg) {
      case pvrdma::Register::Version:
        value = pvrdma::Version;
        break;
      case pvrdma::Register::Error:
        value = regs.error;
        break;
      case pvrdma::Register::InterruptCause:
        value = regs.acknowledgeInterrupts();
        updateInterrupt();
        break;
      case pvrdma::Register::InterruptMask:
        value = regs.interruptMask;
        break;
      case pvrdma::Register::MacLow:
        value = regs.macLow;
        break;
      case pvrdma::Register::MacHigh:
        value = regs.macHigh;
        break;
      default:
        panic("Invalid readable PVRDMA register at offset %#x", offset);
    }

    pkt->setLE<uint32_t>(value);
    pkt->makeAtomicResponse();
    return pioDelay;
}

Tick
Pvrdma::write(PacketPtr pkt)
{
    int bar;
    Addr offset;
    panic_if(!getBAR(pkt->getAddr(), bar, offset),
             "PVRDMA write to unmapped PCI address %#x", pkt->getAddr());
    if (bar == pvrdma::UarBar) {
        writeDoorbell(offset, pkt);
        pkt->makeAtomicResponse();
        return pioDelay;
    }
    panic_if(bar != pvrdma::RegisterBar,
             "PVRDMA datapath BAR%d write is not implemented", bar);
    panic_if(!pvrdma::validRegisterAccess(offset, pkt->getSize()),
             "Invalid PVRDMA register write at offset %#x size %u", offset,
             pkt->getSize());

    const auto reg = pvrdma::decodeRegister(offset);
    panic_if(!pvrdma::registerWritable(reg),
             "Write to read-only PVRDMA register at offset %#x", offset);

    const uint32_t value = pkt->getLE<uint32_t>();
    Tick delay = pioDelay;
    switch (reg) {
      case pvrdma::Register::DsrLow:
        if (controlState == pvrdma::ControlState::Unconfigured)
            regs.writeDsrLow(value);
        else
            operationError.set(regs.error, pvrdma::CommandError);
        break;
      case pvrdma::Register::DsrHigh:
        if (controlState != pvrdma::ControlState::Unconfigured ||
            !regs.writeDsrHigh(value)) {
            operationError.set(regs.error, pvrdma::CommandError);
        } else {
            startDsr();
        }
        // ponytail: this unloaded-probe delay is a ceiling; use deferred PIO
        // completion if loaded Ruby paths can exceed it.
        delay = controlCompletionLatency;
        break;
      case pvrdma::Register::Control:
        writeControl(value);
        break;
      case pvrdma::Register::Request:
        startCommand(value);
        delay = controlCompletionLatency;
        break;
      case pvrdma::Register::InterruptMask:
        regs.interruptMask = value;
        updateInterrupt();
        break;
      case pvrdma::Register::MacLow:
        if (transportActive())
            operationError.set(regs.error, pvrdma::CommandError);
        else
            regs.macLow = value;
        break;
      case pvrdma::Register::MacHigh:
        if (transportActive())
            operationError.set(regs.error, pvrdma::CommandError);
        else
            regs.writeMacHigh(value);
        break;
      default:
        panic("Invalid writable PVRDMA register at offset %#x", offset);
    }

    pkt->makeAtomicResponse();
    return delay;
}

bool
Pvrdma::observationQueued() const
{
    return sqDirty || rqDirty || cqDirty || observationEvent.scheduled();
}

bool
Pvrdma::validDoorbell(const pvrdma::Doorbell &doorbell) const
{
    return pvrdma::validDoorbell(doorbell, controlState, completionQueues,
                                 queuePairs);
}

void
Pvrdma::writeDoorbell(uint64_t offset, PacketPtr pkt)
{
    queueStats.doorbellWrites++;
    pvrdma::Doorbell doorbell;
    if (pkt->getSize() != sizeof(uint32_t) ||
        !pvrdma::decodeDoorbell(offset, pkt->getSize(),
                               pkt->getLE<uint32_t>(), doorbell) ||
        !validDoorbell(doorbell)) {
        queueStats.doorbellWritesRejected++;
        return;
    }

    switch (doorbell.action) {
      case pvrdma::DoorbellAction::Sq:
        queueStats.sqDoorbells++;
        break;
      case pvrdma::DoorbellAction::Rq:
        queueStats.rqDoorbells++;
        break;
      case pvrdma::DoorbellAction::CqPoll:
        queueStats.cqPollDoorbells++;
        if (cqEngines[doorbell.handle].stage == CqEngine::Stage::Full) {
            cqEngines[doorbell.handle].stage = CqEngine::Stage::Idle;
            markCq(doorbell.handle);
        }
        if (!pvrdma::cqPollNeedsObservation(
                completionQueues.entries[doorbell.handle]) &&
            cqEngines[doorbell.handle].stage != CqEngine::Stage::Publish)
            return;
        break;
      case pvrdma::DoorbellAction::CqArmSolicited:
        queueStats.cqArmDoorbells++;
        queueStats.cqArmSolicitedDoorbells++;
        completionQueues.entries[doorbell.handle].armFlags =
            static_cast<uint32_t>(pvrdma::CqArmMode::Solicited);
        break;
      case pvrdma::DoorbellAction::CqArmAny:
        queueStats.cqArmDoorbells++;
        completionQueues.entries[doorbell.handle].armFlags =
            static_cast<uint32_t>(pvrdma::CqArmMode::Any);
        break;
      default:
        panic("PVRDMA accepted invalid doorbell action");
    }
    markDirty(pvrdma::queueKind(doorbell.action), doorbell.handle);
}

void
Pvrdma::markDirty(pvrdma::QueueKind kind, uint32_t handle)
{
    const uint64_t bit = uint64_t{1} << handle;
    if (kind == pvrdma::QueueKind::Sq)
        sqDirty |= bit;
    else if (kind == pvrdma::QueueKind::Rq)
        rqDirty |= bit;
    else
        cqDirty |= bit;
    scheduleObservation();
}

void
Pvrdma::scheduleObservation()
{
    if (controlState == pvrdma::ControlState::Active &&
        !queueDma.active() && observationQueued() &&
        !observationEvent.scheduled())
        schedule(observationEvent, nextCycle());
}

bool
Pvrdma::selectObservation()
{
    for (uint32_t i = 0; i < 3 * pvrdma::ObjectTableEntries; ++i) {
        const uint32_t index = (observationCursor + i) %
            (3 * pvrdma::ObjectTableEntries);
        const uint32_t handle = index % pvrdma::ObjectTableEntries;
        if (!handle)
            continue;
        const auto kind = static_cast<pvrdma::QueueKind>(
            index / pvrdma::ObjectTableEntries + 1);
        uint64_t *mask = kind == pvrdma::QueueKind::Sq ? &sqDirty :
            kind == pvrdma::QueueKind::Rq ? &rqDirty : &cqDirty;
        const uint64_t bit = uint64_t{1} << handle;
        if (!(*mask & bit))
            continue;
        *mask &= ~bit;
        if (kind == pvrdma::QueueKind::Cq &&
            cqEngines[handle].stage == CqEngine::Stage::Publish) {
            // The guest may already see the CQEs being published; observe
            // once the producer is committed.
            cqEngines[handle].observeAfterPublish = true;
            continue;
        }
        observationCursor = (index + 1) %
            (3 * pvrdma::ObjectTableEntries);
        queueDma.kind = kind;
        queueDma.handle = handle;
        if (kind == pvrdma::QueueKind::Cq) {
            const auto &cq = completionQueues.entries[handle];
            queueDma.generation = cq.generation;
            queueDma.uar = cq.uar;
            queueDma.depth = cq.cqe;
            queueDma.ringAddress = cq.pages.empty() ? 0 :
                cq.pages[0] + offsetof(pvrdma::RingState, rx);
        } else {
            const auto &qp = queuePairs.entries[handle];
            queueDma.generation = qp.generation;
            queueDma.uar = qp.uar;
            queueDma.depth = kind == pvrdma::QueueKind::Sq ?
                qp.capabilities.maxSendWr : qp.capabilities.maxRecvWr;
            queueDma.ringAddress = qp.pages.empty() ? 0 : qp.pages[0] +
                (kind == pvrdma::QueueKind::Sq ?
                     offsetof(pvrdma::RingState, tx) :
                     offsetof(pvrdma::RingState, rx));
        }
        return true;
    }
    return false;
}

bool
Pvrdma::revalidateObservation() const
{
    const auto kind = queueDma.kind;
    const uint32_t handle = queueDma.handle;
    if (!handle || handle >= pvrdma::ObjectTableEntries)
        return false;
    if (kind == pvrdma::QueueKind::Cq) {
        const auto &cq = completionQueues.entries[handle];
        return cq.valid && cq.cqHandle == handle &&
            cq.generation == queueDma.generation &&
            cq.uar == queueDma.uar && cq.cqe == queueDma.depth &&
            !cq.pages.empty() && queueDma.ringAddress ==
                cq.pages[0] + offsetof(pvrdma::RingState, rx);
    }
    const auto &qp = queuePairs.entries[handle];
    const uint32_t depth = kind == pvrdma::QueueKind::Sq ?
        qp.capabilities.maxSendWr : qp.capabilities.maxRecvWr;
    const uint64_t address = qp.pages.empty() ? 0 : qp.pages[0] +
        (kind == pvrdma::QueueKind::Sq ?
             offsetof(pvrdma::RingState, tx) :
             offsetof(pvrdma::RingState, rx));
    return qp.valid && qp.qpHandle == handle &&
        qp.generation == queueDma.generation && qp.uar == queueDma.uar &&
        depth == queueDma.depth && address == queueDma.ringAddress &&
        (kind == pvrdma::QueueKind::Sq ?
             qp.state == pvrdma::QpState::ReadyToSend :
             (qp.state == pvrdma::QpState::Init ||
              qp.state == pvrdma::QpState::ReadyToReceive ||
              qp.state == pvrdma::QpState::ReadyToSend));
}

void
Pvrdma::startObservation()
{
    if (controlState != pvrdma::ControlState::Active ||
        queueDma.active() || !selectObservation())
        return;
    if (!revalidateObservation() || !queueDma.ringAddress) {
        queueStats.ringObservationsRejected++;
        finishObservation();
        return;
    }

    queueDma.ring = {};
    descRead(pciToDma(queueDma.ringAddress), sizeof(queueDma.ring),
            sys->isAtomicMode() ? nullptr : &queueDmaEvent,
            reinterpret_cast<uint8_t *>(&queueDma.ring));
    if (sys->isAtomicMode())
        queueDmaDone();
}

void
Pvrdma::queueDmaDone()
{
    uint32_t delta = 0;
    bool accepted = revalidateObservation();
    if (accepted && queueDma.kind == pvrdma::QueueKind::Cq) {
        auto &cq = completionQueues.entries[queueDma.handle];
        uint32_t consumer = cq.consumerHead;
        accepted = pvrdma::observeConsumer(
            queueDma.ring, cq.cqe, cq.producerTail, consumer, delta);
        if (!accepted &&
            cqEngines[queueDma.handle].stage == CqEngine::Stage::Publish) {
            cqEngines[queueDma.handle].observeAfterPublish = true;
            finishObservation();
            return;
        }
        if (accepted && delta) {
            sampleQueueOccupancy();
            cq.consumerHead = consumer;
            queueStats.cqReclaimed += delta;
        }
    } else if (accepted) {
        auto &qp = queuePairs.entries[queueDma.handle];
        uint32_t &stored_producer = queueDma.kind == pvrdma::QueueKind::Sq ?
            qp.sqProducerTail : qp.rqProducerTail;
        const uint32_t consumer = queueDma.kind == pvrdma::QueueKind::Sq ?
            qp.sqConsumerHead : qp.rqConsumerHead;
        uint32_t producer = stored_producer;
        accepted = pvrdma::observeProducer(
            queueDma.ring, queueDma.depth, producer, consumer, delta);
        if (accepted && delta) {
            sampleQueueOccupancy();
            stored_producer = producer;
            if (queueDma.kind == pvrdma::QueueKind::Sq) {
                queueStats.sqPosted += delta;
            } else {
                queueStats.rqPosted += delta;
                const auto &rs = responders[queueDma.handle];
                ringTraceRow('T', queueDma.handle, producer,
                             rs.synced ? rs.assignHead : consumer,
                             qp.capabilities.maxRecvWr, 0, 0);
            }
        }
    }

    if (!accepted) {
        queueStats.ringObservationsRejected++;
    } else if (delta) {
        refreshQueueGauges();
        sampleCurrentQueueOccupancy();
        checkQueueConservation();
        if (queueDma.kind == pvrdma::QueueKind::Cq) {
            auto &engine = cqEngines[queueDma.handle];
            if (engine.stage == CqEngine::Stage::Full)
                engine.stage = CqEngine::Stage::Idle;
            markCq(queueDma.handle);
        } else {
            markQp(queueDma.handle);
        }
    } else {
        checkQueueConservation();
    }
    finishObservation();
}

void
Pvrdma::finishObservation()
{
    queueDma.reset();
    scheduleObservation();
    kickDatapath();
    maybeDrained();
}

void
Pvrdma::clearObservations()
{
    if (observationEvent.scheduled())
        deschedule(observationEvent);
    sqDirty = rqDirty = cqDirty = 0;
    observationCursor = 0;
    queueDma.reset();
}

void
Pvrdma::sampleQueueOccupancy()
{
    const Tick now = curTick();
    Tick remaining = now - lastQueueSample;
    lastQueueSample = now;
    while (remaining) {
        const int weight = std::min<Tick>(
            remaining, std::numeric_limits<int>::max());
        queueStats.sqOccupancy.sample(queueStats.sqOutstanding.value(),
                                      weight);
        queueStats.rqOccupancy.sample(queueStats.rqAvailable.value(),
                                      weight);
        queueStats.cqOccupancy.sample(queueStats.cqOutstanding.value(),
                                      weight);
        remaining -= weight;
    }
}

void
Pvrdma::sampleCurrentQueueOccupancy()
{
    queueStats.sqOccupancy.sample(queueStats.sqOutstanding.value(), 0);
    queueStats.rqOccupancy.sample(queueStats.rqAvailable.value(), 0);
    queueStats.cqOccupancy.sample(queueStats.cqOutstanding.value(), 0);
}

void
Pvrdma::refreshQueueGauges()
{
    uint64_t sq_depth = 0;
    uint64_t rq_depth = 0;
    uint64_t cq_depth = 0;
    uint64_t sq_occupancy = 0;
    uint64_t rq_occupancy = 0;
    uint64_t cq_occupancy = 0;
    for (uint32_t handle = 1; handle < pvrdma::ObjectTableEntries;
         ++handle) {
        const auto &qp = queuePairs.entries[handle];
        if (qp.valid) {
            sq_depth += qp.capabilities.maxSendWr;
            rq_depth += qp.capabilities.maxRecvWr;
            sq_occupancy += pvrdma::ringForwardDistance(
                qp.sqProducerTail, qp.sqConsumerHead,
                qp.capabilities.maxSendWr);
            rq_occupancy += pvrdma::ringForwardDistance(
                qp.rqProducerTail, qp.rqConsumerHead,
                qp.capabilities.maxRecvWr);
        }
        const auto &cq = completionQueues.entries[handle];
        if (cq.valid) {
            cq_depth += cq.cqe;
            cq_occupancy += pvrdma::ringForwardDistance(
                cq.producerTail, cq.consumerHead, cq.cqe);
        }
    }
    queueStats.sqDepth = sq_depth;
    queueStats.rqDepth = rq_depth;
    queueStats.cqDepth = cq_depth;
    queueStats.sqOutstanding = sq_occupancy;
    queueStats.rqAvailable = rq_occupancy;
    queueStats.cqOutstanding = cq_occupancy;
}

void
Pvrdma::queueStatsReset()
{
    refreshQueueGauges();
    queueStats.sqOutstandingAtReset = queueStats.sqOutstanding.value();
    queueStats.rqAvailableAtReset = queueStats.rqAvailable.value();
    queueStats.cqOutstandingAtReset = queueStats.cqOutstanding.value();
    lastQueueSample = curTick();
    sampleCurrentQueueOccupancy();
}

void
Pvrdma::checkQueueConservation()
{
    if (queueStats.sqOutstandingAtReset.value() +
            queueStats.sqPosted.value() !=
        queueStats.sqConsumed.value() +
            queueStats.sqResetDiscarded.value() +
            queueStats.sqOutstanding.value())
        queueStats.conservationViolations++;
    if (queueStats.rqAvailableAtReset.value() +
            queueStats.rqPosted.value() !=
        queueStats.rqConsumed.value() +
            queueStats.rqResetDiscarded.value() +
            queueStats.rqAvailable.value())
        queueStats.conservationViolations++;
    if (queueStats.cqOutstandingAtReset.value() +
            queueStats.cqPublished.value() !=
        queueStats.cqReclaimed.value() +
            queueStats.cqResetDiscarded.value() +
            queueStats.cqOutstanding.value())
        queueStats.conservationViolations++;
    if (queueStats.cqErrorPublished.value() >
        queueStats.cqPublished.value())
        queueStats.conservationViolations++;
}

namespace
{

pvrdma::rocev2::MacAddress
storedMac(const pvrdma::QueuePair &qp)
{
    pvrdma::rocev2::MacAddress mac;
    std::copy_n(qp.attributes.addressHandle.destinationMac, mac.size(),
                mac.begin());
    return mac;
}

bool
zeroGid(const pvrdma::rocev2::Gid &gid)
{
    return std::all_of(gid.begin(), gid.end(),
                       [](uint8_t byte) { return byte == 0; });
}

pvrdma::rocev2::Gid
linkLocalGid(const pvrdma::rocev2::MacAddress &mac)
{
    const uint32_t low = uint32_t{mac[0]} | (uint32_t{mac[1]} << 8) |
        (uint32_t{mac[2]} << 16) | (uint32_t{mac[3]} << 24);
    const uint32_t high = uint32_t{mac[4]} | (uint32_t{mac[5]} << 8);
    const uint64_t guid = pvrdma::detail::macGuid(low, high);
    pvrdma::rocev2::Gid gid{};
    gid[0] = 0xfe;
    gid[1] = 0x80;
    for (size_t i = 0; i < 8; ++i)
        gid[8 + i] = guid >> (56 - 8 * i);
    return gid;
}

bool
routeGids(const pvrdma::QueuePair &qp, const pvrdma::GidTable &gids,
          const pvrdma::GidValidTable &valid,
          const pvrdma::rocev2::MacAddress &local_mac,
          pvrdma::rocev2::Gid &local_gid,
          pvrdma::rocev2::Gid &remote_gid)
{
    const auto &route = qp.attributes.addressHandle.globalRoute;
    const bool local_configured = route.sourceGidIndex < valid.size() &&
        valid[route.sourceGidIndex];
    std::copy_n(route.destinationGid.raw, remote_gid.size(),
                remote_gid.begin());
    const bool remote_configured = !zeroGid(remote_gid);
    if (local_configured != remote_configured)
        return false;
    if (local_configured) {
        std::copy_n(gids[route.sourceGidIndex].raw, local_gid.size(),
                    local_gid.begin());
    } else {
        local_gid = linkLocalGid(local_mac);
        remote_gid = linkLocalGid(storedMac(qp));
    }
    return !zeroGid(local_gid) &&
        !pvrdma::detail::ipv4MappedGid(local_gid.data()) &&
        !pvrdma::detail::ipv4MappedGid(remote_gid.data());
}

bool
routeMatches(const pvrdma::QueuePair &qp,
             const pvrdma::rocev2::Packet &packet,
             const pvrdma::rocev2::MacAddress &local_mac,
             const pvrdma::rocev2::Gid &local_gid,
             const pvrdma::rocev2::Gid &remote_gid)
{
    return packet.destinationMac == local_mac &&
        packet.destinationGid == local_gid && packet.sourceGid == remote_gid &&
        packet.destinationQpn == qp.qpn &&
        packet.pKey == pvrdma::FullMembershipPkey &&
        (qp.state == pvrdma::QpState::ReadyToReceive ||
         qp.state == pvrdma::QpState::ReadyToSend) &&
        pvrdma::validQpn(qp.attributes.destinationQpNumber);
}

bool
nakableShapeError(pvrdma::rocev2::CodecError error)
{
    using pvrdma::rocev2::CodecError;
    switch (error) {
      case CodecError::BadOpcode:
      case CodecError::BadBthVersion:
      case CodecError::BadReserved:
      case CodecError::BadAckRequest:
      case CodecError::BadIpv6Length:
      case CodecError::BadUdpLength:
      case CodecError::ExtraBytes:
      case CodecError::BadPad:
      case CodecError::BadPayloadLength:
        return true;
      default:
        return false;
    }
}

bool
routeFromMalformed(const uint8_t *bytes, size_t length,
                   pvrdma::rocev2::Packet &packet)
{
    using namespace pvrdma::rocev2;
    if (!bytes || length < SendHeaderSize + IcrcSize ||
        detail::get32Le(bytes, length - IcrcSize) !=
            detail::icrc(bytes + EthernetHeaderSize,
                         length - EthernetHeaderSize - IcrcSize) ||
        detail::get16(bytes, EtherTypeOffset) != EtherType ||
        (bytes[Ipv6Offset] >> 4) != 6 ||
        bytes[Ipv6NextHeaderOffset] != Ipv6NextHeader ||
        detail::get16(bytes, UdpDestinationPortOffset) !=
            RoceUdpDestinationPort ||
        detail::get16(bytes, UdpSourcePortOffset) < MinUdpSourcePort)
        return false;
    std::copy_n(bytes + EthernetDestinationOffset, 6,
                packet.destinationMac.begin());
    std::copy_n(bytes + EthernetSourceOffset, 6, packet.sourceMac.begin());
    std::copy_n(bytes + Ipv6SourceOffset, 16, packet.sourceGid.begin());
    std::copy_n(bytes + Ipv6DestinationOffset, 16,
                packet.destinationGid.begin());
    packet.trafficClass = ((bytes[Ipv6Offset] & 0x0f) << 4) |
                          (bytes[Ipv6Offset + 1] >> 4);
    packet.flowLabel = (uint32_t{bytes[Ipv6Offset + 1]} & 0x0f) << 16 |
                       (uint32_t{bytes[Ipv6Offset + 2]} << 8) |
                       bytes[Ipv6Offset + 3];
    packet.hopLimit = bytes[Ipv6HopLimitOffset];
    packet.sourcePort = detail::get16(bytes, UdpSourcePortOffset);
    packet.pKey = detail::get16(bytes, BthPKeyOffset);
    packet.opcode = static_cast<Opcode>(bytes[BthOffset]);
    packet.destinationQpn = detail::get24(bytes, BthQpnOffset + 1);
    packet.psn = detail::get24(bytes, BthPsnOffset);
    return pvrdma::validQpn(packet.destinationQpn);
}

Tick
saturatingTicks(uint64_t value, Tick scale)
{
    return pvrdma::saturatingMultiply(value, scale, MaxTick);
}

Tick
ackDelay(uint8_t timeout)
{
    return saturatingTicks(pvrdma::ackTimeoutNanoseconds(timeout),
                           sim_clock::as_int::ns);
}


// A responder abandons an open message after this local ceiling without a
// continuation (the requester retries well inside it, or has failed).
constexpr uint8_t ReceiveIdleTimeoutEncoding = 10;

Tick
rnrDelay(uint8_t timer)
{
    return std::max<Tick>(saturatingTicks(pvrdma::RnrTimerMicros[timer],
                                          sim_clock::as_int::us), 1);
}

Tick
saturatingDeadline(Tick now, Tick delay)
{
    return pvrdma::saturatingAdd(now, delay, MaxTick);
}

} // anonymous namespace

bool
Pvrdma::Interface::recvPacket(EthPacketPtr packet)
{
    return device.recvTransportPacket(std::move(packet));
}

void
Pvrdma::Interface::sendDone()
{
    device.transportSendDone();
}


namespace
{

uint32_t
lowestBit(uint64_t mask)
{
    return __builtin_ctzll(mask);
}

pvrdma::CompletionStatus
nakStatus(pvrdma::rocev2::Syndrome syndrome)
{
    using pvrdma::rocev2::Syndrome;
    return syndrome == Syndrome::InvalidRequestNak ?
        pvrdma::CompletionStatus::RemoteInvalidRequestError :
        syndrome == Syndrome::RemoteAccessNak ?
            pvrdma::CompletionStatus::RemoteAccessError :
            pvrdma::CompletionStatus::RemoteOperationError;
}

} // anonymous namespace

// ------------------------------------------------------------ activity

bool
Pvrdma::requesterBusy(uint32_t handle) const
{
    const auto &rq = requesters[handle];
    return rq.open || rq.consumer.busy || rq.consumer.pending ||
        (rq.timer && rq.timer->scheduled());
}

bool
Pvrdma::responderBusy(uint32_t handle) const
{
    const auto &rs = responders[handle];
    if (!rs.segments.empty() || rs.fetchesInFlight || rs.failed ||
        rs.inMessage || rs.consumer.busy || rs.consumer.pending ||
        rs.control.pending)
        return true;
    return std::any_of(rs.entries.begin(), rs.entries.end(),
                       [](const auto &entry) { return entry.assigned; });
}

bool
Pvrdma::transportActive() const
{
    if (dmaOutstanding || !dmaQueue.empty() || datapathEvent.scheduled() ||
        txBusyClass != TxFrameClass::None || !controlQueue.empty() ||
        pendingErrorPacket || rxBufferedSegments || completionBusy())
        return true;
    for (uint32_t handle = 1; handle < pvrdma::ObjectTableEntries;
         ++handle) {
        if (requesterBusy(handle) || responderBusy(handle))
            return true;
    }
    return false;
}

bool
Pvrdma::backpressureOnly() const
{
    if (dmaOutstanding || !dmaQueue.empty() ||
        txBusyClass != TxFrameClass::None)
        return false;
    // Only terminal error CQEs may be cancelled; a held success refuses.
    bool full = false;
    for (const auto &engine : cqEngines) {
        if (engine.stage == CqEngine::Stage::Full) {
            full = true;
            for (const auto &work : engine.pending) {
                if (work.record.status == pvrdma::CompletionStatus::Success)
                    return false;
            }
        } else if (engine.stage != CqEngine::Stage::Idle) {
            return false;
        }
    }
    return full;
}

void
Pvrdma::maybeDrained()
{
    if (drainState() == DrainState::Draining &&
        pvrdma::checkpointStable(controlState, dmaPending(),
                                 observationQueued(), queueDma.active(),
                                 completionBusy(), transportActive(),
                                 runnableSq(), activeMr()))
        signalDrainDone();
}

bool
Pvrdma::activeMr() const
{
    return std::any_of(memoryRegions.entries.begin(),
                       memoryRegions.entries.end(),
                       [](const auto &mr) { return mr.activeReferences; });
}

bool
Pvrdma::runnableSq() const
{
    for (uint32_t handle = 1; handle < pvrdma::ObjectTableEntries;
         ++handle) {
        const auto &qp = queuePairs.entries[handle];
        if (qp.valid && qp.state == pvrdma::QpState::ReadyToSend &&
            qp.sqProducerTail != qp.sqConsumerHead)
            return true;
    }
    return false;
}

bool
Pvrdma::currentRoute(const pvrdma::QueuePair &qp, Route &route) const
{
    route.localMac = pvrdma::transportMac(regs, companionMacWordSwap);
    route.remoteMac = storedMac(qp);
    route.localQpn = qp.qpn;
    route.remoteQpn = qp.attributes.destinationQpNumber;
    const auto &grh = qp.attributes.addressHandle.globalRoute;
    route.trafficClass = grh.trafficClass;
    route.flowLabel = grh.flowLabel;
    route.hopLimit = grh.hopLimit ? grh.hopLimit : 0xff;
    return routeGids(qp, gids, gidValid, route.localMac, route.localGid,
                     route.remoteGid) &&
        pvrdma::validQpn(route.localQpn) && pvrdma::validQpn(route.remoteQpn);
}

// ------------------------------------------------------------ statistics

void
Pvrdma::sampleTransportSerialization()
{
    if (txBusyClass == TxFrameClass::None)
        return;
    const Tick now = curTick();
    const Tick elapsed = now - txBusyStart;
    if (txBusyClass == TxFrameClass::Data)
        transportStats.txDataSerializationTicks += elapsed;
    else
        transportStats.txControlSerializationTicks += elapsed;
    txBusyStart = now;
}

void
Pvrdma::sampleInFlight()
{
    const Tick now = curTick();
    transportStats.txSegmentsInFlightTicks +=
        double(inFlightSegments) * double(now - inFlightSince);
    inFlightSince = now;
}

void
Pvrdma::setInFlight(int64_t delta)
{
    sampleInFlight();
    panic_if(delta < 0 && uint64_t(-delta) > inFlightSegments,
             "PVRDMA in-flight segment count underflow");
    inFlightSegments += delta;
    transportStats.txSegmentsInFlight = inFlightSegments;
    if (inFlightSegments > transportStats.txMaxSegmentsInFlight.value())
        transportStats.txMaxSegmentsInFlight = inFlightSegments;
}

void
Pvrdma::transportStatsReset()
{
    inFlightSince = curTick();
    transportStats.txSegmentsInFlight = inFlightSegments;
    transportStats.txSegmentsInFlightAtReset = inFlightSegments;
    transportStats.txMaxSegmentsInFlight = inFlightSegments;
    transportStats.rxQueuedSegments = rxBufferedSegments;
    transportStats.rxQueuedSegmentsAtReset = rxBufferedSegments;
    transportStats.rxMaxQueuedSegments = rxBufferedSegments;
    if (txBusyClass != TxFrameClass::None)
        txBusyStart = curTick();
}

// ------------------------------------------------------------ DMA engine

void
Pvrdma::issueDma(bool write, uint64_t address, size_t size, uint8_t *data,
                 bool payload, std::function<void()> done)
{
    panic_if(!size || !data || !done, "PVRDMA malformed datapath DMA");
    if (payload) {
        if (write) {
            dmaStats.payloadDmaWrites++;
            dmaStats.payloadDmaWrBytes += size;
        } else {
            dmaStats.payloadDmaReads++;
            dmaStats.payloadDmaRdBytes += size;
        }
    } else if (write) {
        dmaStats.descDmaWrites++;
        dmaStats.descDmaWrBytes += size;
    } else {
        dmaStats.descDmaReads++;
        dmaStats.descDmaRdBytes += size;
    }
    dmaQueue.push_back({write, payload, address, size, data,
                        std::move(done)});
    if (dmaQueue.size() > dmaStats.datapathMaxQueued.value())
        dmaStats.datapathMaxQueued = dmaQueue.size();
    pumpDma();
}

void
Pvrdma::pumpDma()
{
    while (!dmaQueue.empty() && dmaOutstanding < maxOutstandingDma) {
        auto request = std::move(dmaQueue.front());
        dmaQueue.pop_front();
        ++dmaOutstanding;
        if (dmaOutstanding > dmaStats.datapathMaxOutstanding.value())
            dmaStats.datapathMaxOutstanding = dmaOutstanding;
        auto *event = new EventFunctionWrapper(
            [this, done = std::move(request.done)] {
                panic_if(!dmaOutstanding,
                         "PVRDMA datapath DMA completion underflow");
                --dmaOutstanding;
                done();
                pumpDma();
                kickDatapath();
            }, name() + ".datapathDma", true);
        // Atomic DMA moves the data inside dmaAction; complete it at this
        // tick (as the single-flight model did), never re-entrantly.
        const bool atomic = sys->isAtomicMode();
        dmaPort.dmaAction(request.write ? MemCmd::WriteReq : MemCmd::ReadReq,
                          pciToDma(request.address), request.size,
                          atomic ? nullptr : event, request.data, 0);
        if (atomic)
            schedule(event, curTick());
    }
}

void
Pvrdma::kickDatapath()
{
    // Only queued work schedules the datapath: an idle scheduled event
    // would count as transport activity and refuse the next command.
    if (controlState == pvrdma::ControlState::Active && !datapathPaused &&
        !datapathEvent.scheduled() &&
        (workQps || workCqs || !controlQueue.empty() || pendingErrorPacket))
        schedule(datapathEvent, nextCycle());
}

void
Pvrdma::markQp(uint32_t handle)
{
    panic_if(!handle || handle >= pvrdma::ObjectTableEntries,
             "PVRDMA datapath work for invalid QP handle %u", handle);
    workQps |= uint64_t{1} << handle;
    kickDatapath();
}

void
Pvrdma::markCq(uint32_t handle)
{
    panic_if(!handle || handle >= pvrdma::ObjectTableEntries,
             "PVRDMA datapath work for invalid CQ handle %u", handle);
    workCqs |= uint64_t{1} << handle;
    kickDatapath();
}

void
Pvrdma::runDatapath()
{
    if (controlState != pvrdma::ControlState::Active || datapathPaused) {
        maybeDrained();
        return;
    }
    uint64_t qps = workQps;
    workQps = 0;
    while (qps) {
        const uint32_t handle = lowestBit(qps);
        qps &= qps - 1;
        runResponder(handle);
        runRequester(handle);
    }
    uint64_t cqs = workCqs;
    workCqs = 0;
    while (cqs) {
        const uint32_t handle = lowestBit(cqs);
        cqs &= cqs - 1;
        runCq(handle);
    }
    pumpTx();
    scheduleObservation();
    maybeDrained();
}

// ------------------------------------------------------------ transmit

bool
Pvrdma::sendAccepted(EthPacketPtr packet, TxFrameClass frame_class,
                     size_t payload_bytes, bool retry)
{
    panic_if(!packet || txBusyClass != TxFrameClass::None,
             "PVRDMA transmit while the port is busy");
    txBusyClass = frame_class;
    txBusyStart = curTick();
    if (!interface.sendPacket(packet)) {
        txBusyClass = TxFrameClass::None;
        return false;
    }
    if (frame_class == TxFrameClass::Data) {
        transportStats.txDataFramesAccepted++;
        transportStats.txDataEncodedBytesAccepted += packet->simLength;
        transportStats.txDataPayloadBytesAccepted += payload_bytes;
        if (retry) {
            transportStats.txRetransmittedSegmentsAccepted++;
            transportStats.txRetransmittedPayloadBytesAccepted +=
                payload_bytes;
        } else {
            transportStats.txNewDataSegmentsAccepted++;
            transportStats.txNewDataPayloadBytesAccepted += payload_bytes;
        }
    } else {
        transportStats.txControlFramesAccepted++;
        transportStats.txControlEncodedBytesAccepted += packet->simLength;
    }
    return true;
}

void
Pvrdma::transportSendDone()
{
    if (txBusyClass != TxFrameClass::None) {
        sampleTransportSerialization();
        txBusyClass = TxFrameClass::None;
    }
    pumpTx();
    maybeDrained();
}

EthPacketPtr
Pvrdma::encodeControl(uint32_t handle)
{
    using namespace pvrdma::rocev2;
    const auto &qp = queuePairs.entries[handle];
    const auto &control = responders[handle].control;
    Route route;
    panic_if(!qp.valid || !currentRoute(qp, route),
             "PVRDMA control frame for unroutable QP %u", handle);
    pvrdma::rocev2::Packet frame;
    frame.destinationMac = route.remoteMac;
    frame.sourceMac = route.localMac;
    frame.destinationGid = route.remoteGid;
    frame.sourceGid = route.localGid;
    frame.destinationQpn = route.remoteQpn;
    frame.psn = control.psn;
    frame.trafficClass = route.trafficClass;
    frame.flowLabel = route.flowLabel;
    frame.hopLimit = route.hopLimit;
    frame.sourcePort = udpSourcePort(frame.flowLabel, route.localQpn,
                                     route.remoteQpn);
    frame.opcode = Opcode::Acknowledge;
    frame.ackRequest = false;
    frame.syndrome = control.syndrome;
    frame.ackCredit = 31;
    frame.rnrTimer = control.syndrome == Syndrome::Rnr ?
        qp.attributes.minRnrTimer : 0;
    frame.msn = qp.responderMsn;
    auto packet = std::make_shared<EthPacketData>(encodedSize(frame));
    const auto encoded = encode(frame, {packet->data, packet->bufLength});
    panic_if(!encoded, "PVRDMA failed to encode a control frame");
    packet->length = packet->simLength = encoded.size;
    return packet;
}

const Pvrdma::SendEntry *
Pvrdma::findSendEntry(const Requester &rq, uint32_t psn,
                      uint16_t &segment) const
{
    for (const auto &entry : rq.entries) {
        if (!entry.loaded)
            return nullptr;
        const uint32_t distance = pvrdma::psnDistance(entry.initialPsn, psn);
        if (distance < entry.segmentCount) {
            segment = distance;
            return &entry;
        }
    }
    return nullptr;
}

Pvrdma::SendEntry *
Pvrdma::findSendEntry(Requester &rq, uint32_t psn, uint16_t &segment)
{
    return const_cast<SendEntry *>(
        static_cast<const Pvrdma *>(this)->findSendEntry(rq, psn, segment));
}

Pvrdma::SendEntry *
Pvrdma::sendEntryAt(Requester &rq, uint32_t consumer)
{
    for (auto &entry : rq.entries)
        if (entry.consumer == consumer)
            return &entry;
    panic("PVRDMA SQ entry %u vanished with work outstanding", consumer);
}

bool
Pvrdma::sendable(uint32_t handle) const
{
    const auto &rq = requesters[handle];
    if (!rq.open || rq.rnrWait)
        return false;
    if (rq.retrying)
        return rq.retryPsn != rq.retryEndPsn;
    const auto &qp = queuePairs.entries[handle];
    if (pvrdma::psnDistance(qp.attributes.sendPsn, rq.txPsn) >=
        transportWindowSegments)
        return false;
    uint16_t segment = 0;
    const auto *entry = findSendEntry(rq, rq.txPsn, segment);
    if (!entry || entry->failed || entry->discard)
        return false;
    const size_t end = std::min<size_t>(
        entry->wqe.length, size_t{segment + 1u} * pvrdma::FixedMtu);
    return entry->readyBytes >= end;
}

EthPacketPtr
Pvrdma::encodeData(uint32_t handle, size_t &payload_bytes, bool &retry)
{
    using namespace pvrdma::rocev2;
    auto &rq = requesters[handle];
    const auto &qp = queuePairs.entries[handle];
    retry = rq.retrying;
    const uint32_t psn = retry ? rq.retryPsn : rq.txPsn;
    uint16_t segment = 0;
    const auto *entry = findSendEntry(rq, psn, segment);
    panic_if(!entry, "PVRDMA transmit PSN %#x has no loaded WQE", psn);
    Route route;
    panic_if(!qp.valid || qp.state != pvrdma::QpState::ReadyToSend ||
                 !currentRoute(qp, route),
             "PVRDMA DATA for QP %u that left RTS while busy", handle);
    const size_t offset = size_t{segment} * pvrdma::FixedMtu;
    const size_t length = entry->wqe.length == 0 ? 0 :
        std::min<size_t>(pvrdma::FixedMtu, entry->wqe.length - offset);
    pvrdma::rocev2::Packet frame;
    frame.destinationMac = route.remoteMac;
    frame.sourceMac = route.localMac;
    frame.destinationGid = route.remoteGid;
    frame.sourceGid = route.localGid;
    frame.opcode = pvrdma::sendOpcode(segment, entry->segmentCount);
    // Ask for an immediate ACK at each WQE end and whenever this segment
    // fills the window; the responder coalesces the rest.
    frame.ackRequest = segment + 1 == entry->segmentCount ||
        (retry ? pvrdma::advancePsn(psn) == rq.retryEndPsn :
                 pvrdma::psnDistance(qp.attributes.sendPsn, psn) + 1 >=
                     transportWindowSegments);
    frame.destinationQpn = route.remoteQpn;
    frame.psn = psn;
    frame.trafficClass = route.trafficClass;
    frame.flowLabel = route.flowLabel;
    frame.hopLimit = route.hopLimit;
    frame.sourcePort = udpSourcePort(frame.flowLabel, route.localQpn,
                                     route.remoteQpn);
    frame.payload = {length ? entry->payload->data() + offset : nullptr,
                     length};
    auto packet = std::make_shared<EthPacketData>(encodedSize(frame));
    const auto encoded = encode(frame, {packet->data, packet->bufLength});
    panic_if(!encoded, "PVRDMA failed to encode a DATA frame");
    packet->length = packet->simLength = encoded.size;
    payload_bytes = length;
    return packet;
}

void
Pvrdma::commitData(uint32_t handle, bool retry, size_t payload_bytes)
{
    auto &rq = requesters[handle];
    transportStats.txQpPayloadBytes[handle] += payload_bytes;
    if (retry) {
        rq.retryPsn = pvrdma::advancePsn(rq.retryPsn);
        if (rq.retryPsn == rq.retryEndPsn) {
            rq.retrying = false;
            armRequesterTimer(handle);
        }
        return;
    }
    uint16_t segment = 0;
    auto *entry = findSendEntry(rq, rq.txPsn, segment);
    panic_if(!entry || entry->sentSegments != segment,
             "PVRDMA sent a DATA segment out of WQE order");
    ++entry->sentSegments;
    rq.txPsn = pvrdma::advancePsn(rq.txPsn);
    setInFlight(1);
    if (!rq.timer->scheduled())
        armRequesterTimer(handle);
}

void
Pvrdma::pumpTx()
{
    if (txBusyClass != TxFrameClass::None ||
        controlState != pvrdma::ControlState::Active)
        return;
    const bool work = pendingErrorPacket || !controlQueue.empty() ||
        std::any_of(requesters.begin(), requesters.end(),
                    [](const auto &rq) { return rq.open; });
    if (!work)
        return;
    if (!interface.getPeer()) {
        // An unconnected port completes every SEND it would transmit with
        // a terminal GeneralError; responses have nowhere to go.
        pendingErrorPacket.reset();
        for (const uint32_t handle : controlQueue)
            responders[handle].control.pending = false;
        controlQueue.clear();
        for (uint32_t handle = 1; handle < pvrdma::ObjectTableEntries;
             ++handle) {
            if (!sendable(handle))
                continue;
            auto &rq = requesters[handle];
            uint16_t segment = 0;
            auto *entry = findSendEntry(
                rq, rq.retrying ? rq.retryPsn : rq.txPsn, segment);
            failRequester(handle, *entry,
                          pvrdma::CompletionStatus::GeneralError);
        }
        return;
    }
    if (pendingErrorPacket) {
        if (sendAccepted(pendingErrorPacket, TxFrameClass::Control))
            pendingErrorPacket.reset();
        return;
    }
    while (!controlQueue.empty()) {
        const uint32_t handle = controlQueue.front();
        auto &control = responders[handle].control;
        if (!control.pending) {
            controlQueue.pop_front();
            continue;
        }
        if (!sendAccepted(encodeControl(handle), TxFrameClass::Control))
            return;
        control.pending = false;
        controlQueue.pop_front();
        return;
    }
    for (uint32_t i = 0; i < pvrdma::ObjectTableEntries; ++i) {
        const uint32_t handle = (dataCursor + i) %
            pvrdma::ObjectTableEntries;
        if (!handle || !sendable(handle))
            continue;
        size_t payload_bytes = 0;
        bool retry = false;
        auto packet = encodeData(handle, payload_bytes, retry);
        if (!sendAccepted(packet, TxFrameClass::Data, payload_bytes, retry))
            return;
        commitData(handle, retry, payload_bytes);
        dataCursor = (handle + 1) % pvrdma::ObjectTableEntries;
        return;
    }
}

// ------------------------------------------------------------ receive

bool
Pvrdma::recvTransportPacket(EthPacketPtr packet)
{
    using namespace pvrdma::rocev2;
    if (!packet)
        return false;
    // EtherLink drops a frame whose recvPacket fails, so always consume.
    if (packet->length > packet->bufLength)
        return true;
    if (controlState != pvrdma::ControlState::Active) {
        transportStats.rxSegmentsDiscarded++;
        return true;
    }
    const auto decoded = decode({packet->data, packet->bufLength},
                                packet->length);
    if (!decoded) {
        pvrdma::rocev2::Packet malformed;
        if (nakableShapeError(decoded.error) &&
            routeFromMalformed(packet->data, packet->length, malformed)) {
            queueReverseError(malformed, Syndrome::InvalidRequestNak,
                              malformed.psn);
            kickDatapath();
        }
        return true;
    }
    const auto &frame = decoded.packet;
    const auto local_mac = pvrdma::transportMac(regs, companionMacWordSwap);
    if (frame.destinationMac != local_mac)
        return true;
    auto *qp = pvrdma::findQueuePair(queuePairs, frame.destinationQpn);
    if (!qp)
        return true;
    Gid local_gid{}, remote_gid{};
    if (!routeGids(*qp, gids, gidValid, local_mac, local_gid, remote_gid) ||
        !routeMatches(*qp, frame, local_mac, local_gid, remote_gid)) {
        queueReverseError(frame, Syndrome::InvalidRequestNak, frame.psn);
        kickDatapath();
        return true;
    }
    if (frame.opcode == Opcode::Acknowledge)
        handleResponse(frame, *qp);
    else
        receiveData(frame, std::move(packet), *qp);
    return true;
}

void
Pvrdma::queueReverseError(const pvrdma::rocev2::Packet &received,
                          pvrdma::rocev2::Syndrome syndrome,
                          uint32_t response_psn)
{
    using namespace pvrdma::rocev2;
    if (pendingErrorPacket || received.opcode == Opcode::Acknowledge)
        return;
    auto *qp = pvrdma::findQueuePair(queuePairs, received.destinationQpn);
    if (!qp)
        return;
    Gid local_gid{}, remote_gid{};
    const auto local_mac = pvrdma::transportMac(regs, companionMacWordSwap);
    if (!routeGids(*qp, gids, gidValid, local_mac, local_gid, remote_gid) ||
        !routeMatches(*qp, received, local_mac, local_gid, remote_gid))
        return;
    pvrdma::rocev2::Packet error;
    error.destinationMac = storedMac(*qp);
    error.sourceMac = local_mac;
    error.destinationGid = received.sourceGid;
    error.sourceGid = local_gid;
    error.opcode = Opcode::Acknowledge;
    error.ackRequest = false;
    error.destinationQpn = qp->attributes.destinationQpNumber;
    error.psn = response_psn;
    const auto &route = qp->attributes.addressHandle.globalRoute;
    error.trafficClass = route.trafficClass;
    error.flowLabel = route.flowLabel;
    error.hopLimit = route.hopLimit ? route.hopLimit : 0xff;
    error.sourcePort = udpSourcePort(error.flowLabel, qp->qpn,
                                     error.destinationQpn);
    error.syndrome = syndrome;
    error.ackCredit = 31;
    error.rnrTimer = syndrome == Syndrome::Rnr ?
        qp->attributes.minRnrTimer : 0;
    error.msn = qp->responderMsn;
    pendingErrorPacket = std::make_shared<EthPacketData>(ControlFrameSize);
    const auto encoded = encode(error, {pendingErrorPacket->data,
                                        pendingErrorPacket->bufLength});
    if (!encoded) {
        pendingErrorPacket.reset();
        return;
    }
    pendingErrorPacket->length = pendingErrorPacket->simLength = encoded.size;
}

// ------------------------------------------------------------ requester

void
Pvrdma::resetRequester(uint32_t handle)
{
    auto &rq = requesters[handle];
    if (rq.timer && rq.timer->scheduled())
        deschedule(*rq.timer);
    for (auto &entry : rq.entries) {
        if (entry.leaseHeld) {
            panic_if(!pvrdma::releaseMr(memoryRegions, entry.lease),
                     "PVRDMA requester cleanup lost an MR lease");
        }
    }
    auto timer = std::move(rq.timer);
    rq = Requester{};
    rq.timer = std::move(timer);
}

void
Pvrdma::openRequester(uint32_t handle)
{
    auto &rq = requesters[handle];
    const auto &qp = queuePairs.entries[handle];
    panic_if(rq.open || rq.consumer.busy || rq.consumer.pending ||
                 !rq.entries.empty(),
             "PVRDMA requester %u reopened while busy", handle);
    rq.open = true;
    rq.failed = false;
    rq.cqHandle = qp.sendCqHandle;
    rq.cqGeneration = completionQueues.entries[qp.sendCqHandle].generation;
    rq.fetchHead = qp.sqConsumerHead;
    rq.nextPsn = rq.txPsn = qp.attributes.sendPsn;
    rq.retrying = rq.rnrWait = false;
}

void
Pvrdma::runRequester(uint32_t handle)
{
    auto &rq = requesters[handle];
    const auto &qp = queuePairs.entries[handle];
    if (!rq.open) {
        if (!qp.valid || qp.state != pvrdma::QpState::ReadyToSend ||
            qp.sqProducerTail == qp.sqConsumerHead || rq.consumer.busy ||
            rq.consumer.pending) {
            publishConsumer(handle, pvrdma::QueueKind::Sq);
            return;
        }
        openRequester(handle);
    }
    retireSends(handle);
    if (rq.open)
        fetchSendWqe(handle);
    publishConsumer(handle, pvrdma::QueueKind::Sq);
}

void
Pvrdma::fetchSendWqe(uint32_t handle)
{
    auto &rq = requesters[handle];
    const auto &qp = queuePairs.entries[handle];
    if (rq.fetchActive || rq.failed ||
        qp.state != pvrdma::QpState::ReadyToSend ||
        rq.fetchHead == qp.sqProducerTail)
        return;
    uint64_t queued = 0;
    for (const auto &entry : rq.entries)
        queued += entry.segmentCount - entry.ackedSegments;
    if (queued >= transportWindowSegments ||
        rq.entries.size() >= qp.capabilities.maxSendWr)
        return;
    SendEntry entry;
    entry.consumer = rq.fetchHead;
    entry.nextConsumer = pvrdma::ringAdvance(rq.fetchHead,
                                             qp.capabilities.maxSendWr);
    uint64_t address = 0;
    panic_if(!pvrdma::wqeAddress(qp, pvrdma::QueueKind::Sq, entry.consumer,
                                 address),
             "PVRDMA validated QP %u has no SQ WQE address", handle);
    rq.fetchHead = entry.nextConsumer;
    entry.dmaInFlight = 1;
    rq.entries.push_back(std::move(entry));
    rq.fetchActive = true;
    auto &fetching = rq.entries.back();
    const uint32_t consumer = fetching.consumer;
    issueDma(false, address, fetching.slot.size(), fetching.slot.data(),
             false, [this, handle, consumer] {
                 sendWqeFetched(handle, consumer);
             });
}

void
Pvrdma::sendWqeFetched(uint32_t handle, uint32_t consumer)
{
    auto &rq = requesters[handle];
    auto &entry = *sendEntryAt(rq, consumer);
    --entry.dmaInFlight;
    rq.fetchActive = false;
    markQp(handle);
    if (entry.discard)
        return;
    auto &qp = queuePairs.entries[handle];
    Route route;
    pvrdma::SendWqeHeader header{};
    std::memcpy(&header, entry.slot.data(), sizeof(header));
    entry.wqe.workRequestId = letoh(header.workRequestId);
    if (!currentRoute(qp, route) ||
        !pvrdma::decodeSqWqe(qp, entry.slot, entry.wqe) ||
        !pvrdma::segmentGeometry(entry.wqe.length, entry.segmentCount) ||
        !pvrdma::acquireLocalMr(memoryRegions, qp, pvrdma::QueueKind::Sq,
                                entry.wqe.lkey, entry.wqe.address,
                                entry.wqe.length, entry.lease)) {
        failRequester(handle, entry, pvrdma::CompletionStatus::GeneralError);
        return;
    }
    entry.leaseHeld = true;
    entry.loaded = true;
    entry.initialPsn = rq.nextPsn;
    rq.nextPsn = (rq.nextPsn + entry.segmentCount) &
        pvrdma::rocev2::Field24Mask;
    entry.retryRemaining = qp.attributes.retryCount;
    entry.rnrRetryRemaining = qp.attributes.rnrRetry;
    entry.payload = std::make_shared<std::vector<uint8_t>>(entry.wqe.length);
    size_t offset = 0;
    for (const auto &chunk : entry.lease.chunks) {
        entry.pieces.push_back({offset, chunk.address, chunk.length, false});
        offset += chunk.length;
    }
    panic_if(offset != entry.wqe.length,
             "PVRDMA SQ lease covers %zu of %u bytes", offset,
             entry.wqe.length);
    readSendPayload(handle, entry);
}

void
Pvrdma::readSendPayload(uint32_t handle, SendEntry &entry)
{
    const uint32_t consumer = entry.consumer;
    auto payload = entry.payload;
    for (size_t i = 0; i < entry.pieces.size(); ++i) {
        const auto &piece = entry.pieces[i];
        ++entry.dmaInFlight;
        issueDma(false, piece.address, piece.length,
                 payload->data() + piece.offset, true,
                 [this, handle, consumer, i, payload] {
                     sendPayloadRead(handle, consumer, i);
                 });
    }
}

void
Pvrdma::sendPayloadRead(uint32_t handle, uint32_t consumer, size_t piece)
{
    auto &rq = requesters[handle];
    auto &entry = *sendEntryAt(rq, consumer);
    --entry.dmaInFlight;
    entry.pieces[piece].done = true;
    while (entry.nextPiece < entry.pieces.size() &&
           entry.pieces[entry.nextPiece].done) {
        entry.readyBytes += entry.pieces[entry.nextPiece].length;
        ++entry.nextPiece;
    }
    markQp(handle);
}

void
Pvrdma::acknowledge(uint32_t handle, uint64_t count)
{
    auto &rq = requesters[handle];
    auto &qp = queuePairs.entries[handle];
    panic_if(count > pvrdma::psnDistance(qp.attributes.sendPsn, rq.txPsn),
             "PVRDMA acknowledged unsent segments");
    uint64_t remaining = count;
    for (auto &entry : rq.entries) {
        if (!remaining)
            break;
        const uint64_t available = entry.sentSegments - entry.ackedSegments;
        const uint64_t accepted = std::min(remaining, available);
        entry.ackedSegments += accepted;
        remaining -= accepted;
    }
    panic_if(remaining, "PVRDMA acknowledgement outran sent WQEs");
    qp.attributes.sendPsn = (qp.attributes.sendPsn + count) &
        pvrdma::rocev2::Field24Mask;
    transportStats.txSegmentsAcknowledged += count;
    setInFlight(-int64_t(count));
    if (rq.retrying) {
        if (pvrdma::psnDistance(qp.attributes.sendPsn, rq.retryPsn) >=
            pvrdma::PsnHalfRange)
            rq.retryPsn = qp.attributes.sendPsn;
        if (qp.attributes.sendPsn == rq.txPsn ||
            rq.retryPsn == rq.retryEndPsn)
            rq.retrying = false;
    }
}

void
Pvrdma::handleResponse(const pvrdma::rocev2::Packet &frame,
                       pvrdma::QueuePair &qp)
{
    using pvrdma::rocev2::Syndrome;
    const uint32_t handle = qp.qpHandle;
    auto &rq = requesters[handle];
    if (!rq.open)
        return;
    const uint64_t in_flight = pvrdma::psnDistance(qp.attributes.sendPsn,
                                                   rq.txPsn);
    if (!in_flight)
        return;
    const uint32_t distance = pvrdma::psnDistance(qp.attributes.sendPsn,
                                                  frame.psn);
    if (distance >= pvrdma::PsnHalfRange)
        return;
    markQp(handle);

    // Continuations already on the wire can NAK after their first segment
    // selected RNR backoff; ignore those for the same WQE.
    if (rq.rnrWait && (frame.syndrome == Syndrome::Rnr ||
                       frame.syndrome == Syndrome::SequenceNak ||
                       frame.syndrome == Syndrome::InvalidRequestNak)) {
        uint16_t segment = 0;
        const auto *retry = findSendEntry(rq, rq.retryPsn, segment);
        if (retry && retry == findSendEntry(rq, frame.psn, segment))
            return;
    }

    if (frame.syndrome == Syndrome::Ack) {
        if (distance >= in_flight)
            return;
        rq.rnrWait = false;
        acknowledge(handle, distance + 1);
        armRequesterTimer(handle);
        return;
    }
    if (frame.syndrome == Syndrome::SequenceNak) {
        transportStats.txSequenceNaksReceived++;
        rq.rnrWait = false;
        if (distance > in_flight) {
            uint16_t segment = 0;
            auto *entry = findSendEntry(rq, qp.attributes.sendPsn, segment);
            panic_if(!entry, "PVRDMA live SEND PSN has no WQE");
            failRequester(handle, *entry,
                          pvrdma::CompletionStatus::GeneralError);
            return;
        }
        if (distance)
            acknowledge(handle, distance);
        if (distance < in_flight)
            beginRetry(handle, false, 0);
        else
            armRequesterTimer(handle);
        return;
    }
    if (distance >= in_flight)
        return;
    if (distance)
        acknowledge(handle, distance);
    if (frame.syndrome == Syndrome::Rnr) {
        transportStats.txRnrNaksReceived++;
        beginRetry(handle, true, frame.rnrTimer);
        return;
    }
    rq.rnrWait = false;
    uint16_t segment = 0;
    auto *entry = findSendEntry(rq, qp.attributes.sendPsn, segment);
    panic_if(!entry, "PVRDMA NAKed SEND PSN has no WQE");
    failRequester(handle, *entry, nakStatus(frame.syndrome));
}

void
Pvrdma::beginRetry(uint32_t handle, bool rnr, uint8_t timer)
{
    auto &rq = requesters[handle];
    const auto &qp = queuePairs.entries[handle];
    uint16_t segment = 0;
    auto *entry = findSendEntry(rq, qp.attributes.sendPsn, segment);
    panic_if(!entry, "PVRDMA retry PSN has no WQE");
    uint8_t &remaining = rnr ? entry->rnrRetryRemaining :
                               entry->retryRemaining;
    if (!pvrdma::useRetry(remaining)) {
        failRequester(handle, *entry, rnr ?
            pvrdma::CompletionStatus::RnrRetryExceededError :
            pvrdma::CompletionStatus::RetryExceededError);
        return;
    }
    if (rq.timer->scheduled())
        deschedule(*rq.timer);
    rq.retryPsn = qp.attributes.sendPsn;
    rq.retryEndPsn = rq.txPsn;
    rq.retrying = !rnr;
    rq.rnrWait = rnr;
    if (rnr) {
        rq.timerRnr = true;
        schedule(*rq.timer, saturatingDeadline(curTick(), rnrDelay(timer)));
    }
}

void
Pvrdma::armRequesterTimer(uint32_t handle)
{
    auto &rq = requesters[handle];
    const auto &qp = queuePairs.entries[handle];
    if (rq.timer->scheduled())
        deschedule(*rq.timer);
    if (rq.rnrWait || rq.retrying || qp.attributes.sendPsn == rq.txPsn)
        return;
    const Tick delay = ackDelay(qp.attributes.timeout);
    if (!delay)
        return;
    rq.timerRnr = false;
    schedule(*rq.timer, saturatingDeadline(curTick(), delay));
}

void
Pvrdma::requesterTimer(uint32_t handle)
{
    auto &rq = requesters[handle];
    const auto &qp = queuePairs.entries[handle];
    markQp(handle);
    if (rq.timerRnr) {
        if (rq.rnrWait) {
            rq.rnrWait = false;
            rq.retrying = rq.retryPsn != rq.retryEndPsn;
        }
        return;
    }
    if (qp.attributes.sendPsn == rq.txPsn)
        return;
    transportStats.txAckTimeouts++;
    uint16_t segment = 0;
    auto *entry = findSendEntry(rq, qp.attributes.sendPsn, segment);
    panic_if(!entry, "PVRDMA timed-out SEND PSN has no WQE");
    if (!pvrdma::useRetry(entry->retryRemaining)) {
        failRequester(handle, *entry,
                      pvrdma::CompletionStatus::RetryExceededError);
        return;
    }
    rq.retryPsn = qp.attributes.sendPsn;
    rq.retryEndPsn = rq.txPsn;
    rq.retrying = true;
}

void
Pvrdma::failRequester(uint32_t handle, SendEntry &failed,
                      pvrdma::CompletionStatus status)
{
    auto &rq = requesters[handle];
    const auto &qp = queuePairs.entries[handle];
    rq.failed = true;
    bool after = false;
    for (auto &entry : rq.entries) {
        if (&entry == &failed) {
            after = true;
            entry.failed = true;
            entry.discard = false;
            entry.status = status;
            continue;
        }
        if (after) {
            entry.failed = false;
            entry.discard = true;
        }
    }
    panic_if(!after, "PVRDMA failed WQE is not in its requester");
    // Stop transmission at the failed WQE; the accepted prefix keeps its
    // own acknowledgements and retries.
    if (failed.loaded) {
        const uint32_t stop = (failed.initialPsn + failed.ackedSegments) &
            pvrdma::rocev2::Field24Mask;
        const uint64_t before = pvrdma::psnDistance(qp.attributes.sendPsn,
                                                    rq.txPsn);
        if (pvrdma::psnDistance(qp.attributes.sendPsn, stop) < before) {
            rq.txPsn = stop;
            const uint64_t abandoned = before -
                pvrdma::psnDistance(qp.attributes.sendPsn, rq.txPsn);
            transportStats.txSegmentsAbandoned += abandoned;
            setInFlight(-int64_t(abandoned));
        }
    }
    for (auto &entry : rq.entries)
        if (entry.failed || entry.discard)
            entry.sentSegments = entry.ackedSegments;
    if (rq.retrying &&
        pvrdma::psnDistance(qp.attributes.sendPsn, rq.retryEndPsn) >
            pvrdma::psnDistance(qp.attributes.sendPsn, rq.txPsn))
        rq.retryEndPsn = rq.txPsn;
    if (rq.retrying && rq.retryPsn == rq.retryEndPsn)
        rq.retrying = false;
    if (qp.attributes.sendPsn == rq.txPsn) {
        rq.rnrWait = false;
        if (rq.timer->scheduled())
            deschedule(*rq.timer);
    }
    markQp(handle);
}

void
Pvrdma::retireSends(uint32_t handle)
{
    auto &rq = requesters[handle];
    auto &qp = queuePairs.entries[handle];
    // Discarded suffix entries leave once their DMAs drain.
    while (!rq.entries.empty() && rq.entries.back().discard &&
           !rq.entries.back().dmaInFlight) {
        auto &entry = rq.entries.back();
        if (entry.leaseHeld) {
            panic_if(!pvrdma::releaseMr(memoryRegions, entry.lease),
                     "PVRDMA discarded WQE lost its MR lease");
        }
        rq.entries.pop_back();
    }
    while (!rq.entries.empty()) {
        auto &entry = rq.entries.front();
        if (entry.discard)
            break;
        if (entry.failed) {
            if (entry.dmaInFlight)
                break;
        } else if (!entry.loaded || entry.dmaInFlight ||
                   entry.ackedSegments < entry.segmentCount) {
            break;
        }
        if (entry.leaseHeld) {
            panic_if(!pvrdma::releaseMr(memoryRegions, entry.lease),
                     "PVRDMA retired WQE lost its MR lease");
        }
        if (entry.failed || entry.wqe.signaled) {
            pvrdma::CompletionRecord record;
            record.cqHandle = rq.cqHandle;
            record.qpHandle = handle;
            record.cqGeneration = rq.cqGeneration;
            record.qpGeneration = qp.generation;
            record.workRequestId = entry.wqe.workRequestId;
            record.opcode = pvrdma::CompletionOpcode::Send;
            record.status = entry.status;
            rq.consumer.records.push_back(
                {record, [this, handle] { markQp(handle); }});
        }
        rq.consumer.target = entry.nextConsumer;
        rq.consumer.pending = true;
        const bool terminal = entry.failed;
        rq.entries.pop_front();
        if (terminal) {
            qp.state = pvrdma::QpState::Error;
            qp.attributes.qpState = qp.attributes.currentQpState = qp.state;
            break;
        }
    }
    if (rq.entries.empty() && !rq.fetchActive &&
        (rq.failed || rq.fetchHead == qp.sqProducerTail ||
         qp.state != pvrdma::QpState::ReadyToSend)) {
        panic_if(qp.attributes.sendPsn != rq.txPsn,
                 "PVRDMA requester %u closed with segments in flight",
                 handle);
        if (rq.timer->scheduled())
            deschedule(*rq.timer);
        rq.open = false;
        rq.failed = false;
        rq.retrying = rq.rnrWait = false;
    }
}

void
Pvrdma::publishConsumer(uint32_t handle, pvrdma::QueueKind kind)
{
    auto &cp = kind == pvrdma::QueueKind::Sq ? requesters[handle].consumer :
                                               responders[handle].consumer;
    if (cp.busy || !cp.pending)
        return;
    const auto &qp = queuePairs.entries[handle];
    uint64_t address = 0;
    panic_if(!pvrdma::queueConsumerAddress(qp, kind, address),
             "PVRDMA QP %u lost its ring state with a consumer pending",
             handle);
    cp.busy = true;
    cp.pending = false;
    cp.inFlight = cp.target;
    cp.inFlightRecords = std::move(cp.records);
    cp.records.clear();
    cp.valueLe = htole(cp.inFlight);
    issueDma(true, address, sizeof(cp.valueLe),
             reinterpret_cast<uint8_t *>(&cp.valueLe), false,
             [this, handle, kind] {
                 auto &cp = kind == pvrdma::QueueKind::Sq ?
                     requesters[handle].consumer :
                     responders[handle].consumer;
                 auto &qp = queuePairs.entries[handle];
                 cp.busy = false;
                 sampleQueueOccupancy();
                 const bool sq = kind == pvrdma::QueueKind::Sq;
                 uint32_t &head = sq ? qp.sqConsumerHead :
                                       qp.rqConsumerHead;
                 const int32_t delta = pvrdma::ringForwardDistance(
                     cp.inFlight, head, sq ? qp.capabilities.maxSendWr :
                                             qp.capabilities.maxRecvWr);
                 panic_if(delta <= 0,
                          "PVRDMA consumer publication did not advance");
                 head = cp.inFlight;
                 if (sq)
                     queueStats.sqConsumed += delta;
                 else
                     queueStats.rqConsumed += delta;
                 refreshQueueGauges();
                 sampleCurrentQueueOccupancy();
                 checkQueueConservation();
                 auto records = std::move(cp.inFlightRecords);
                 cp.inFlightRecords.clear();
                 for (auto &work : records)
                     submitCompletion(work.record, std::move(work.done));
                 markQp(handle);
             });
}

// ------------------------------------------------------------ responder

void
Pvrdma::invalidateRecvCaches()
{
    for (uint32_t handle = 1; handle < pvrdma::ObjectTableEntries;
         ++handle) {
        auto &rs = responders[handle];
        panic_if(responderBusy(handle),
                 "PVRDMA RQ cache invalidated while QP %u is busy", handle);
        rs.entries.clear();
        rs.synced = false;
    }
}

bool
Pvrdma::recvRetired(const Responder &rs, uint64_t seq) const
{
    return seq < rs.completedSeq;
}

Pvrdma::RecvEntry *
Pvrdma::recvEntry(Responder &rs, uint64_t seq)
{
    panic_if(rs.entries.empty() || seq < rs.entries.front().seq ||
                 seq - rs.entries.front().seq >= rs.entries.size(),
             "PVRDMA RQ entry %llu is not cached", (unsigned long long)seq);
    return &rs.entries[seq - rs.entries.front().seq];
}

void
Pvrdma::openResponder(uint32_t handle, const pvrdma::QueuePair &qp)
{
    auto &rs = responders[handle];
    if (rs.synced)
        return;
    panic_if(responderBusy(handle) || !rs.entries.empty(),
             "PVRDMA responder %u resynced while busy", handle);
    rs.synced = true;
    rs.fetchHead = rs.assignHead = qp.rqConsumerHead;
    rs.inMessage = rs.nakSent = rs.failed = false;
}

void
Pvrdma::fetchRecvWqes(uint32_t handle)
{
    auto &rs = responders[handle];
    const auto &qp = queuePairs.entries[handle];
    if (!rs.synced || rs.failed)
        return;
    const uint32_t depth = qp.capabilities.maxRecvWr;
    uint32_t ahead = pvrdma::ringForwardDistance(rs.fetchHead, rs.assignHead,
                                                 depth);
    while (rs.fetchHead != qp.rqProducerTail && ahead < rqPrefetch) {
        RecvEntry entry;
        entry.seq = rs.nextSeq++;
        entry.consumer = rs.fetchHead;
        entry.nextConsumer = pvrdma::ringAdvance(rs.fetchHead, depth);
        uint64_t address = 0;
        panic_if(!pvrdma::wqeAddress(qp, pvrdma::QueueKind::Rq,
                                     entry.consumer, address),
                 "PVRDMA validated QP %u has no RQ WQE address", handle);
        rs.fetchHead = entry.nextConsumer;
        rs.entries.push_back(std::move(entry));
        ++rs.fetchesInFlight;
        ++ahead;
        auto &fetching = rs.entries.back();
        const uint64_t seq = fetching.seq;
        issueDma(false, address, fetching.slot.size(), fetching.slot.data(),
                 false, [this, handle, seq] { recvWqeFetched(handle, seq); });
    }
}

void
Pvrdma::recvWqeFetched(uint32_t handle, uint64_t seq)
{
    auto &rs = responders[handle];
    auto *entry = recvEntry(rs, seq);
    --rs.fetchesInFlight;
    entry->fetched = true;
    entry->decoded = pvrdma::decodeRqWqe(queuePairs.entries[handle],
                                         entry->slot, entry->wqe);
    markQp(handle);
}

void
Pvrdma::receiveData(const pvrdma::rocev2::Packet &frame, EthPacketPtr packet,
                    pvrdma::QueuePair &qp)
{
    using namespace pvrdma::rocev2;
    const uint32_t handle = qp.qpHandle;
    auto &rs = responders[handle];
    transportStats.rxDataFramesReceived++;
    transportStats.rxDataEncodedBytesReceived += packet->simLength;
    transportStats.rxDataPayloadBytesReceived += frame.payload.size;
    if (rs.failed)
        return;
    const uint32_t expected = qp.attributes.receivePsn;
    if (frame.psn != expected) {
        const uint32_t distance = pvrdma::psnDistance(expected, frame.psn);
        if (distance < pvrdma::PsnHalfRange) {
            transportStats.rxOutOfOrderDataFrames++;
            if (!rs.nakSent) {
                rs.nakSent = true;
                transportStats.rxSequenceNaksSent++;
                queueControl(handle, Syndrome::SequenceNak, expected);
            }
        } else {
            transportStats.rxDuplicateDataFrames++;
            // Re-ACK what is committed. With nothing buffered (e.g. after a
            // restore) every accepted PSN is committed.
            if (rs.hasAckable)
                queueControl(handle, Syndrome::Ack, rs.ackablePsn);
            else if (rs.segments.empty())
                queueControl(handle, Syndrome::Ack,
                             (expected - 1) & pvrdma::rocev2::Field24Mask);
        }
        return;
    }
    const bool starting = pvrdma::startingOpcode(frame.opcode);
    const bool full = frame.opcode == Opcode::SendFirst ||
        frame.opcode == Opcode::SendMiddle;
    if (starting == rs.inMessage ||
        (full && frame.payload.size != pvrdma::FixedMtu)) {
        RecvEntry *current = nullptr;
        if (rs.inMessage) {
            for (auto &entry : rs.entries)
                if (entry.assigned && !entry.lastArrived)
                    current = &entry;
        }
        failResponder(handle, current,
                      pvrdma::CompletionStatus::LocalQpOperationError,
                      Syndrome::InvalidRequestNak, true, expected);
        return;
    }
    if (rxBufferedSegments >= rxBufferSegments) {
        // No PFC: an exhausted receive buffer drops; go-back-N recovers.
        transportStats.rxSegmentsOverflowed++;
        return;
    }
    openResponder(handle, qp);
    RecvEntry *entry = nullptr;
    if (starting) {
        if (rs.assignHead == qp.rqProducerTail) {
            transportStats.rxRnrNaksSent++;
            queueControl(handle, Syndrome::Rnr, expected);
            return;
        }
        fetchRecvWqes(handle);
        for (auto &candidate : rs.entries) {
            if (candidate.consumer == rs.assignHead && !candidate.assigned) {
                entry = &candidate;
                break;
            }
        }
        panic_if(!entry, "PVRDMA posted RQ WQE %u was not fetched",
                 rs.assignHead);
        entry->assigned = true;
        rs.assignHead = entry->nextConsumer;
        rs.inMessage = true;
    } else {
        for (auto &candidate : rs.entries)
            if (candidate.assigned && !candidate.lastArrived)
                entry = &candidate;
        panic_if(!entry, "PVRDMA continuation without a message");
    }
    RecvSegment segment;
    segment.packet = std::move(packet);
    segment.data = frame.payload.data;
    segment.length = frame.payload.size;
    segment.offset = entry->length;
    segment.psn = frame.psn;
    segment.seq = entry->seq;
    segment.last = pvrdma::finalOpcode(frame.opcode);
    segment.ackRequest = frame.ackRequest;
    entry->length += segment.length;
    ++entry->pendingSegments;
    if (segment.last) {
        entry->lastArrived = true;
        entry->finalPsn = frame.psn;
        entry->finalOpcode = frame.opcode;
        entry->finalLength = frame.payload.size;
        rs.inMessage = false;
    }
    armResponderIdle(handle);
    qp.attributes.receivePsn = pvrdma::advancePsn(expected);
    rs.nakSent = false;
    rs.segments.push_back(std::move(segment));
    ++rxBufferedSegments;
    transportStats.rxSegmentsEnqueued++;
    transportStats.rxQueuedSegments = rxBufferedSegments;
    if (rxBufferedSegments > transportStats.rxMaxQueuedSegments.value())
        transportStats.rxMaxQueuedSegments = rxBufferedSegments;
    placeSegments(handle);
}

void
Pvrdma::placeSegments(uint32_t handle)
{
    using pvrdma::rocev2::Syndrome;
    auto &rs = responders[handle];
    auto &qp = queuePairs.entries[handle];
    for (auto &segment : rs.segments) {
        if (rs.failed)
            return;
        if (segment.issued)
            continue;
        auto *entry = recvEntry(rs, segment.seq);
        if (!entry->fetched)
            return;
        if (!entry->leaseHeld) {
            if (!entry->decoded) {
                failResponder(handle, entry,
                              pvrdma::CompletionStatus::LocalQpOperationError,
                              Syndrome::InvalidRequestNak, true, segment.psn);
                return;
            }
            if (!pvrdma::acquireLocalMr(memoryRegions, qp,
                                        pvrdma::QueueKind::Rq,
                                        entry->wqe.lkey, entry->wqe.address,
                                        entry->wqe.length, entry->lease)) {
                failResponder(handle, entry,
                              pvrdma::CompletionStatus::LocalProtectionError,
                              Syndrome::RemoteAccessNak, true, segment.psn);
                return;
            }
            entry->leaseHeld = true;
        }
        if (segment.offset + segment.length > entry->wqe.length) {
            failResponder(handle, entry,
                          pvrdma::CompletionStatus::LocalLengthError,
                          Syndrome::InvalidRequestNak, true, segment.psn);
            return;
        }
        segment.issued = true;
        if (!segment.length) {
            segment.placed = true;
            --entry->pendingSegments;
            transportStats.rxNewDataSegmentsCommitted++;
            markQp(handle);
            continue;
        }
        size_t chunk = 0, chunk_offset = 0;
        if (segment.last && ringTrace) {
            panic_if(!pvrdma::leaseRange(entry->lease, 0, 1, chunk,
                                         chunk_offset),
                     "PVRDMA RQ lease does not cover its start");
            ringTraceRow('R', handle, entry->consumer, rs.assignHead,
                         qp.capabilities.maxRecvWr,
                         entry->lease.chunks[chunk].address + chunk_offset,
                         segment.offset + segment.length);
        }
        panic_if(!pvrdma::leaseRange(entry->lease, segment.offset,
                                     segment.length, chunk, chunk_offset),
                 "PVRDMA RQ lease does not cover segment");
        size_t done = 0;
        const uint32_t psn = segment.psn;
        while (done < segment.length) {
            const auto &target = entry->lease.chunks[chunk];
            const size_t size = std::min<size_t>(
                segment.length - done, target.length - chunk_offset);
            ++segment.dmaPending;
            issueDma(true, target.address + chunk_offset, size,
                     const_cast<uint8_t *>(segment.data) + done, true,
                     [this, handle, psn] { segmentPlaced(handle, psn); });
            done += size;
            ++chunk;
            chunk_offset = 0;
        }
    }
}

void
Pvrdma::ringTraceRow(char event, uint32_t qp, uint32_t index, uint32_t head,
                     uint32_t len, uint64_t buffer, uint64_t bytes)
{
    if (!ringTrace)
        return;
    *ringTrace->stream() << curTick() << ',' << event << ',' << qp << ','
                         << index << ',' << head << ',' << len << ','
                         << buffer << ',' << bytes << '\n';
}

void
Pvrdma::segmentPlaced(uint32_t handle, uint32_t psn)
{
    auto &rs = responders[handle];
    panic_if(rs.segments.empty(), "PVRDMA placed an unknown segment");
    const uint32_t index = pvrdma::psnDistance(rs.segments.front().psn, psn);
    panic_if(index >= rs.segments.size() || rs.segments[index].psn != psn,
             "PVRDMA placed segment %#x is not buffered", psn);
    auto &segment = rs.segments[index];
    panic_if(!segment.dmaPending, "PVRDMA segment DMA underflow");
    if (--segment.dmaPending)
        return;
    segment.placed = true;
    segment.packet.reset();
    segment.data = nullptr;
    --recvEntry(rs, segment.seq)->pendingSegments;
    transportStats.rxNewDataSegmentsCommitted++;
    transportStats.rxNewDataPayloadBytesCommitted += segment.length;
    transportStats.rxQpPayloadBytes[handle] += segment.length;
    markQp(handle);
}

void
Pvrdma::retireReceives(uint32_t handle)
{
    auto &rs = responders[handle];
    auto &qp = queuePairs.entries[handle];
    while (!rs.entries.empty()) {
        auto &entry = rs.entries.front();
        if (!entry.assigned)
            break;
        if (entry.failed) {
            const bool draining = std::any_of(
                rs.segments.begin(), rs.segments.end(),
                [](const auto &segment) { return segment.dmaPending; });
            if (draining || rs.fetchesInFlight)
                break;
        } else if (!entry.lastArrived || entry.pendingSegments) {
            break;
        }
        pvrdma::CompletionRecord record;
        record.cqHandle = qp.recvCqHandle;
        record.qpHandle = handle;
        record.cqGeneration =
            completionQueues.entries[qp.recvCqHandle].generation;
        record.qpGeneration = qp.generation;
        record.workRequestId = entry.wqe.workRequestId;
        record.opcode = pvrdma::CompletionOpcode::Receive;
        record.status = entry.status;
        record.byteLength = entry.length;
        record.sourceQp = qp.attributes.destinationQpNumber;
        const uint64_t seq = entry.seq;
        rs.consumer.records.push_back({record, [this, handle, seq] {
            auto &done = responders[handle];
            done.completedSeq = std::max(done.completedSeq, seq + 1);
            markQp(handle);
        }});
        if (entry.leaseHeld) {
            panic_if(!pvrdma::releaseMr(memoryRegions, entry.lease),
                     "PVRDMA retired RQ WQE lost its MR lease");
        }
        rs.consumer.target = entry.nextConsumer;
        rs.consumer.pending = true;
        const bool terminal = entry.failed;
        const auto final_psn = entry.finalPsn;
        const auto final_opcode = entry.finalOpcode;
        const auto final_length = entry.finalLength;
        rs.entries.pop_front();
        if (terminal) {
            qp.state = pvrdma::QpState::Error;
            qp.attributes.qpState = qp.attributes.currentQpState = qp.state;
            qp.finalReplay = {};
            closeResponder(handle);
            return;
        }
        qp.responderMsn = pvrdma::advancePsn(qp.responderMsn);
        // The last committed SEND, kept in QP (and checkpoint) state.
        Route route;
        panic_if(!currentRoute(qp, route),
                 "PVRDMA QP %u lost its route with a receive retiring",
                 handle);
        qp.finalReplay = {true, qp.generation, route.localMac,
                          route.remoteMac, route.localGid, route.remoteGid,
                          route.localQpn, route.remoteQpn, final_psn,
                          final_opcode, final_length, qp.responderMsn};
    }
}

void
Pvrdma::advanceAcks(uint32_t handle)
{
    auto &rs = responders[handle];
    bool popped = false;
    bool force = false;
    while (!rs.segments.empty()) {
        const auto &segment = rs.segments.front();
        if (!segment.placed || (segment.last &&
                                !recvRetired(rs, segment.seq)))
            break;
        rs.ackablePsn = segment.psn;
        rs.hasAckable = true;
        force |= segment.last || segment.ackRequest;
        popped = true;
        ++rs.sinceAck;
        rs.segments.pop_front();
        --rxBufferedSegments;
        transportStats.rxSegmentsDequeued++;
    }
    transportStats.rxQueuedSegments = rxBufferedSegments;
    if (popped && (force || rs.sinceAck >= ackCoalesceSegments)) {
        rs.sinceAck = 0;
        transportStats.rxAcksSent++;
        queueControl(handle, pvrdma::rocev2::Syndrome::Ack, rs.ackablePsn);
    }
}

void
Pvrdma::queueControl(uint32_t handle, pvrdma::rocev2::Syndrome syndrome,
                     uint32_t psn)
{
    auto &control = responders[handle].control;
    // A cumulative ACK never hides a pending NAK/RNR.
    if (control.pending && control.syndrome != pvrdma::rocev2::Syndrome::Ack &&
        syndrome == pvrdma::rocev2::Syndrome::Ack)
        return;
    control.syndrome = syndrome;
    control.psn = psn;
    if (!control.pending) {
        control.pending = true;
        controlQueue.push_back(handle);
    }
    kickDatapath();
}

void
Pvrdma::failResponder(uint32_t handle, RecvEntry *entry,
                      pvrdma::CompletionStatus status,
                      pvrdma::rocev2::Syndrome syndrome, bool nak,
                      uint32_t psn)
{
    auto &rs = responders[handle];
    // The NAK names the failing segment; it and everything after it were
    // never accepted.
    if (nak)
        queueControl(handle, syndrome, psn);
    if (!entry)
        return;
    queuePairs.entries[handle].attributes.receivePsn = psn;
    queuePairs.entries[handle].finalReplay = {};
    // The error CQE counts bytes through the failing segment; later
    // segments of the message were never accepted.
    for (const auto &segment : rs.segments) {
        if (segment.psn == psn && segment.seq == entry->seq)
            entry->length = segment.offset + segment.length;
    }
    rs.failed = true;
    rs.inMessage = false;
    armResponderIdle(handle);
    entry->failed = true;
    entry->status = status;
    entry->lastArrived = true;
    // Unissued segments never reach memory.
    while (!rs.segments.empty() && !rs.segments.back().issued) {
        rs.segments.pop_back();
        --rxBufferedSegments;
        transportStats.rxSegmentsDiscarded++;
    }
    // Later messages were accepted but will never be completed.
    bool after = false;
    for (auto &other : rs.entries) {
        if (&other == entry) {
            after = true;
            continue;
        }
        if (after && other.assigned) {
            other.assigned = false;
            other.lastArrived = false;
        }
    }
    markQp(handle);
}

void
Pvrdma::armResponderIdle(uint32_t handle)
{
    auto &rs = responders[handle];
    if (rs.idleTimer->scheduled())
        deschedule(*rs.idleTimer);
    if (rs.inMessage)
        schedule(*rs.idleTimer, saturatingDeadline(
            curTick(), ackDelay(ReceiveIdleTimeoutEncoding)));
}

void
Pvrdma::responderIdle(uint32_t handle)
{
    auto &rs = responders[handle];
    panic_if(!rs.inMessage, "PVRDMA receive-idle timer without a message");
    RecvEntry *open = nullptr;
    for (auto &entry : rs.entries)
        if (entry.assigned && !entry.lastArrived)
            open = &entry;
    panic_if(!open, "PVRDMA open message has no RQ WQE");
    // No NAK: the requester is gone or will retry into the error.
    failResponder(handle, open,
                  pvrdma::CompletionStatus::LocalQpOperationError,
                  pvrdma::rocev2::Syndrome::RemoteOperationNak, false,
                  queuePairs.entries[handle].attributes.receivePsn);
}

void
Pvrdma::closeResponder(uint32_t handle)
{
    auto &rs = responders[handle];
    panic_if(std::any_of(rs.segments.begin(), rs.segments.end(),
                         [](const auto &segment) {
                             return segment.dmaPending;
                         }) || rs.fetchesInFlight,
             "PVRDMA responder %u closed with DMA in flight", handle);
    for (auto &entry : rs.entries) {
        if (entry.leaseHeld) {
            panic_if(!pvrdma::releaseMr(memoryRegions, entry.lease),
                     "PVRDMA closed RQ WQE lost its MR lease");
        }
    }
    transportStats.rxSegmentsDiscarded += rs.segments.size();
    rxBufferedSegments -= rs.segments.size();
    rs.segments.clear();
    rs.entries.clear();
    rs.synced = false;
    rs.inMessage = rs.nakSent = rs.failed = false;
}

void
Pvrdma::runResponder(uint32_t handle)
{
    auto &rs = responders[handle];
    if (rs.synced) {
        placeSegments(handle);
        retireReceives(handle);
        advanceAcks(handle);
        fetchRecvWqes(handle);
    }
    publishConsumer(handle, pvrdma::QueueKind::Rq);
}

// ------------------------------------------------------------ cleanup

void
Pvrdma::clearTransport()
{
    if (datapathEvent.scheduled())
        deschedule(datapathEvent);
    panic_if(dmaOutstanding, "PVRDMA cleared the datapath with DMA in flight");
    dmaQueue.clear();
    for (uint32_t handle = 1; handle < pvrdma::ObjectTableEntries;
         ++handle) {
        resetRequester(handle);
        auto &rs = responders[handle];
        for (auto &entry : rs.entries) {
            if (entry.leaseHeld) {
                panic_if(!pvrdma::releaseMr(memoryRegions, entry.lease),
                         "PVRDMA cleanup lost an RQ MR lease");
            }
        }
        if (rs.idleTimer->scheduled())
            deschedule(*rs.idleTimer);
        auto idle = std::move(rs.idleTimer);
        rs = Responder{};
        rs.idleTimer = std::move(idle);
        cqEngines[handle] = CqEngine{};
    }
    transportStats.rxSegmentsDiscarded += rxBufferedSegments;
    rxBufferedSegments = 0;
    transportStats.rxQueuedSegments = 0;
    transportStats.txSegmentsAbandoned += inFlightSegments;
    setInFlight(-int64_t(inFlightSegments));
    controlQueue.clear();
    pendingErrorPacket.reset();
    workQps = workCqs = 0;
}

// ------------------------------------------------------------ CQ writer

bool
Pvrdma::completionBusy() const
{
    return std::any_of(cqEngines.begin(), cqEngines.end(),
                       [](const auto &engine) {
                           return engine.stage != CqEngine::Stage::Idle ||
                               !engine.pending.empty();
                       });
}

bool
Pvrdma::validCompletion(const pvrdma::CompletionRecord &record) const
{
    if (controlState != pvrdma::ControlState::Active ||
        !pvrdma::validCompletionRecord(record))
        return false;
    const auto &cq = completionQueues.entries[record.cqHandle];
    const auto &qp = queuePairs.entries[record.qpHandle];
    if (!cq.valid || cq.cqHandle != record.cqHandle ||
        cq.generation != record.cqGeneration || !qp.valid ||
        qp.qpHandle != record.qpHandle ||
        qp.generation != record.qpGeneration || cq.pages.empty())
        return false;
    if (record.opcode == pvrdma::CompletionOpcode::Send)
        return qp.sendCqHandle == record.cqHandle;
    return qp.recvCqHandle == record.cqHandle;
}

void
Pvrdma::submitCompletion(const pvrdma::CompletionRecord &record,
                         std::function<void()> done)
{
    panic_if(!validCompletion(record),
             "PVRDMA completion for a CQ/QP that changed while busy");
    cqEngines[record.cqHandle].pending.push_back({record, std::move(done)});
    markCq(record.cqHandle);
}

void
Pvrdma::runCq(uint32_t handle)
{
    auto &engine = cqEngines[handle];
    if (engine.stage != CqEngine::Stage::Idle || engine.pending.empty())
        return;
    const auto &cq = completionQueues.entries[handle];
    engine.stage = CqEngine::Stage::ReadRing;
    engine.ring = {};
    issueDma(false, cq.pages[0] + offsetof(pvrdma::RingState, rx),
             sizeof(engine.ring), reinterpret_cast<uint8_t *>(&engine.ring),
             false, [this, handle] { cqRingRead(handle); });
}

void
Pvrdma::cqRingRead(uint32_t handle)
{
    auto &engine = cqEngines[handle];
    auto &cq = completionQueues.entries[handle];
    uint32_t consumer = cq.consumerHead;
    uint32_t reclaimed = 0;
    if (!pvrdma::observeConsumer(engine.ring, cq.cqe, cq.producerTail,
                                 consumer, reclaimed)) {
        queueStats.ringObservationsRejected++;
        engine.stage = CqEngine::Stage::Full;
        return;
    }
    if (reclaimed) {
        sampleQueueOccupancy();
        cq.consumerHead = consumer;
        queueStats.cqReclaimed += reclaimed;
        refreshQueueGauges();
        sampleCurrentQueueOccupancy();
        checkQueueConservation();
    }
    const uint32_t used = pvrdma::ringForwardDistance(
        cq.producerTail, cq.consumerHead, cq.cqe);
    const uint32_t space = cq.cqe - used;
    if (!space) {
        queueStats.cqPublicationBackpressured++;
        engine.stage = CqEngine::Stage::Full;
        return;
    }
    const size_t count = std::min<size_t>(space, engine.pending.size());
    engine.batch.clear();
    engine.cqes.clear();
    for (size_t i = 0; i < count; ++i) {
        engine.cqes.push_back(
            pvrdma::encodeCompletion(engine.pending.front().record));
        engine.batch.push_back(std::move(engine.pending.front()));
        engine.pending.pop_front();
    }
    engine.stage = CqEngine::Stage::WriteCqes;
    engine.writes = 0;
    uint32_t producer = cq.producerTail;
    size_t first = 0;
    while (first < count) {
        const uint32_t slot = pvrdma::ringSlot(producer, cq.cqe);
        const uint32_t offset = slot * pvrdma::CqeSize;
        size_t run = 1;
        while (first + run < count && slot + run < cq.cqe &&
               (offset + run * pvrdma::CqeSize) % pvrdma::PageSize)
            ++run;
        ++engine.writes;
        issueDma(true, cq.pages[1 + offset / pvrdma::PageSize] +
                     offset % pvrdma::PageSize,
                 run * pvrdma::CqeSize,
                 reinterpret_cast<uint8_t *>(engine.cqes.data() + first),
                 false, [this, handle] { cqeWritten(handle); });
        for (size_t i = 0; i < run; ++i)
            producer = pvrdma::ringAdvance(producer, cq.cqe);
        first += run;
    }
    engine.nextProducer = producer;
}

void
Pvrdma::cqeWritten(uint32_t handle)
{
    auto &engine = cqEngines[handle];
    panic_if(engine.stage != CqEngine::Stage::WriteCqes || !engine.writes,
             "PVRDMA unexpected CQE write completion");
    if (--engine.writes)
        return;
    const auto &cq = completionQueues.entries[handle];
    engine.stage = CqEngine::Stage::Publish;
    engine.producerLe = htole(engine.nextProducer);
    issueDma(true, cq.pages[0] + offsetof(pvrdma::RingState, rx) +
                 offsetof(pvrdma::Ring, producerTail),
             sizeof(engine.producerLe),
             reinterpret_cast<uint8_t *>(&engine.producerLe), false,
             [this, handle] { cqPublished(handle); });
}

void
Pvrdma::cqPublished(uint32_t handle)
{
    auto &engine = cqEngines[handle];
    auto &cq = completionQueues.entries[handle];
    sampleQueueOccupancy();
    cq.producerTail = engine.nextProducer;
    queueStats.cqBatches++;
    for (const auto &work : engine.batch) {
        queueStats.cqPublished++;
        if (work.record.status != pvrdma::CompletionStatus::Success)
            queueStats.cqErrorPublished++;
    }
    refreshQueueGauges();
    sampleCurrentQueueOccupancy();
    checkQueueConservation();
    auto batch = std::move(engine.batch);
    engine.batch.clear();
    engine.stage = CqEngine::Stage::Idle;
    if (engine.observeAfterPublish) {
        engine.observeAfterPublish = false;
        markDirty(pvrdma::QueueKind::Cq, handle);
    }
    for (auto &work : batch)
        work.done();
    markCq(handle);
}

void
Pvrdma::startDsr()
{
    if (!pvrdma::beginDsr(controlState) || !regs.dsrAddress ||
        (regs.dsrAddress % pvrdma::UarPageSize) != 0) {
        controlState = pvrdma::ControlState::Unconfigured;
        operationError.set(regs.error, pvrdma::CommandError);
        return;
    }

    operationError.begin(regs.error);
    capabilities = pvrdma::makeCapabilities(regs.macLow, regs.macHigh);
    dsrDmaAddress = pciToDma(regs.dsrAddress);
    descRead(dsrDmaAddress, sizeof(dsr),
            sys->isAtomicMode() ? nullptr : &dsrReadEvent,
            reinterpret_cast<uint8_t *>(&dsr));
    if (sys->isAtomicMode())
        dsrReadDone();
}

void
Pvrdma::dsrReadDone()
{
    if (!pvrdma::validSharedRegion(dsr, regs.dsrAddress)) {
        pvrdma::finishDsrRead(controlState, false);
        commandSlotAddress = responseSlotAddress = 0;
        commandSlotDmaAddress = responseSlotDmaAddress = 0;
        operationError.complete(regs.error, pvrdma::CommandError);
        operationDone();
        return;
    }

    commandSlotAddress = letoh(dsr.commandSlotDma);
    responseSlotAddress = letoh(dsr.responseSlotDma);
    commandSlotDmaAddress = pciToDma(commandSlotAddress);
    responseSlotDmaAddress = pciToDma(responseSlotAddress);
    panic_if(!pvrdma::finishDsrRead(controlState, true),
             "PVRDMA completed DSR read in invalid state");
    descWrite(dsrDmaAddress + offsetof(pvrdma::DeviceSharedRegion, caps),
             sizeof(capabilities),
             sys->isAtomicMode() ? nullptr : &capsWriteEvent,
             reinterpret_cast<uint8_t *>(&capabilities));
    if (sys->isAtomicMode())
        capsWriteDone();
}

void
Pvrdma::capsWriteDone()
{
    panic_if(!pvrdma::finishCapsWrite(controlState),
             "PVRDMA completed capability write in invalid state");
    operationError.complete(regs.error, 0);
    operationDone();
}

void
Pvrdma::writeControl(uint32_t value)
{
    regs.control = value;
    if (value > static_cast<uint32_t>(pvrdma::DeviceControl::Reset)) {
        operationError.set(regs.error, pvrdma::CommandError);
        return;
    }

    const auto control = static_cast<pvrdma::DeviceControl>(value);
    if (control == pvrdma::DeviceControl::Reset) {
        // A reset may cancel completions stuck behind full CQs, which the
        // guest will never drain; anything else in flight refuses it.
        if (!pvrdma::stable(controlState) || queueDma.active() ||
            dmaPending() || (transportActive() && !backpressureOnly())) {
            operationError.set(regs.error, pvrdma::CommandError);
            return;
        }
        resetDevice();
        return;
    }

    if (!pvrdma::applyControl(controlState, control)) {
        operationError.set(regs.error, pvrdma::CommandError);
        return;
    }
    operationError.set(regs.error, 0);
}

void
Pvrdma::startCommand(uint32_t value)
{
    regs.request = value;
    if (value != 0 || completionBusy() || transportActive() ||
        !pvrdma::beginCommand(controlState)) {
        operationError.set(regs.error, pvrdma::CommandError);
        return;
    }
    // Commands may change any QP; prefetched RQ WQEs are refetched after.
    invalidateRecvCaches();

    operationError.begin(regs.error);
    descRead(commandSlotDmaAddress, sizeof(command),
            sys->isAtomicMode() ? nullptr : &commandReadEvent,
            reinterpret_cast<uint8_t *>(&command));
    if (sys->isAtomicMode())
        commandReadDone();
}

void
Pvrdma::commandReadDone()
{
    const uint32_t command_id = letoh(command.header.command);
    uint64_t qp_busy = sqDirty | rqDirty;
    uint64_t cq_busy = cqDirty;
    if (queueDma.active()) {
        const uint64_t bit = uint64_t{1} << queueDma.handle;
        if (queueDma.kind == pvrdma::QueueKind::Cq)
            cq_busy |= bit;
        else
            qp_busy |= bit;
    }
    // The datapath is idle while a command runs (startCommand requires it
    // and frames are dropped outside Active), so only observations race.
    const bool target_busy = pvrdma::queueCommandTargetBusy(
        command, qp_busy, cq_busy);
    if (target_busy) {
        response = {};
        const bool has_response = command_id ==
            static_cast<uint32_t>(pvrdma::Command::ModifyQp);
        if (has_response) {
            pvrdma::detail::setResponseHeader(
                response.header, command.header, command_id,
                pvrdma::CommandError);
        }
        operationError.complete(regs.error, pvrdma::CommandError);
        panic_if(!pvrdma::finishCommandRead(controlState, has_response),
                 "PVRDMA rejected queue command in invalid state");
        if (!has_response) {
            operationDone();
            return;
        }
        descWrite(responseSlotDmaAddress, sizeof(response),
                 sys->isAtomicMode() ? nullptr : &responseWriteEvent,
                 reinterpret_cast<uint8_t *>(&response));
        if (sys->isAtomicMode())
            responseWriteDone();
        return;
    }
    if (command_id == static_cast<uint32_t>(pvrdma::Command::CreateMr) ||
        command_id == static_cast<uint32_t>(pvrdma::Command::CreateCq) ||
        command_id == static_cast<uint32_t>(pvrdma::Command::CreateQp)) {
        startObjectCreate(command_id ==
            static_cast<uint32_t>(pvrdma::Command::CreateMr) ?
                pvrdma::PendingCreateKind::Mr :
            command_id == static_cast<uint32_t>(pvrdma::Command::CreateCq) ?
                pvrdma::PendingCreateKind::Cq :
                pvrdma::PendingCreateKind::Qp);
        return;
    }

    bool lifecycle = false;
    uint32_t lifecycle_handle = 0;
    uint64_t sq_discarded = 0;
    uint64_t rq_discarded = 0;
    uint64_t cq_discarded = 0;
    if (command_id == static_cast<uint32_t>(pvrdma::Command::DestroyQp)) {
        lifecycle = true;
        lifecycle_handle = letoh(command.destroyQp.qpHandle);
    } else if (command_id ==
                   static_cast<uint32_t>(pvrdma::Command::DestroyCq)) {
        lifecycle = true;
        lifecycle_handle = letoh(command.destroyCq.cqHandle);
    } else if (command_id ==
                   static_cast<uint32_t>(pvrdma::Command::ModifyQp) &&
               letoh(static_cast<uint32_t>(
                   command.modifyQp.attributes.qpState)) ==
                   static_cast<uint32_t>(pvrdma::QpState::Reset)) {
        lifecycle = true;
        lifecycle_handle = letoh(command.modifyQp.qpHandle);
    }
    if (lifecycle) {
        sampleQueueOccupancy();
        if (lifecycle_handle < pvrdma::ObjectTableEntries) {
            if (command_id ==
                    static_cast<uint32_t>(pvrdma::Command::DestroyCq)) {
                const auto &cq = completionQueues.entries[lifecycle_handle];
                if (cq.valid)
                    cq_discarded = pvrdma::ringForwardDistance(
                        cq.producerTail, cq.consumerHead, cq.cqe);
            } else {
                const auto &qp = queuePairs.entries[lifecycle_handle];
                if (qp.valid) {
                    sq_discarded = pvrdma::ringForwardDistance(
                        qp.sqProducerTail, qp.sqConsumerHead,
                        qp.capabilities.maxSendWr);
                    rq_discarded = pvrdma::ringForwardDistance(
                        qp.rqProducerTail, qp.rqConsumerHead,
                        qp.capabilities.maxRecvWr);
                }
            }
        }
    }

    const auto result = pvrdma::processCommand(
        command, response, gids, gidValid, objects, memoryRegions,
        completionQueues, queuePairs,
        {BARs[pvrdma::UarBar]->addr(), BARs[pvrdma::UarBar]->size()});
    operationError.complete(regs.error, result.error);
    if (!result.error) {
        if (lifecycle) {
            queueStats.sqResetDiscarded += sq_discarded;
            queueStats.rqResetDiscarded += rq_discarded;
            queueStats.cqResetDiscarded += cq_discarded;
            const uint64_t bit = uint64_t{1} << lifecycle_handle;
            if (command_id ==
                    static_cast<uint32_t>(pvrdma::Command::DestroyCq)) {
                cqDirty &= ~bit;
            } else {
                sqDirty &= ~bit;
                rqDirty &= ~bit;
            }
        }
        refreshQueueGauges();
        if (lifecycle) {
            sampleCurrentQueueOccupancy();
            checkQueueConservation();
        }
    }
    panic_if(!pvrdma::finishCommandRead(controlState, result.hasResponse),
             "PVRDMA completed command read in invalid state");
    if (!result.hasResponse) {
        operationDone();
        return;
    }

    descWrite(responseSlotDmaAddress, sizeof(response),
             sys->isAtomicMode() ? nullptr : &responseWriteEvent,
             reinterpret_cast<uint8_t *>(&response));
    if (sys->isAtomicMode())
        responseWriteDone();
}

void
Pvrdma::startObjectCreate(pvrdma::PendingCreateKind kind)
{
    response = {};
    pendingCreate = kind;
    mrBuild = {};
    cqBuild = {};
    qpBuild = {};
    bool valid = false;
    switch (kind) {
      case pvrdma::PendingCreateKind::Mr:
        valid = pvrdma::detail::prepareCreateMr(
            command, objects, memoryRegions, mrBuild);
        break;
      case pvrdma::PendingCreateKind::Cq:
        valid = pvrdma::detail::prepareCreateCq(
            command, objects, completionQueues, cqBuild);
        break;
      case pvrdma::PendingCreateKind::Qp:
        valid = pvrdma::detail::prepareCreateQp(
            command, objects, completionQueues, queuePairs, qpBuild);
        break;
      case pvrdma::PendingCreateKind::None:
        break;
    }
    if (!valid) {
        pvrdma::detail::setCreateResponseHeader(
            response.header, command.header, letoh(command.header.command),
            false);
        operationError.complete(regs.error, pvrdma::CommandError);
        panic_if(!pvrdma::finishCommandRead(controlState, true),
                 "PVRDMA rejected object create in invalid state");
        pendingCreate = pvrdma::PendingCreateKind::None;
        mrBuild = {};
        cqBuild = {};
        qpBuild = {};
        objectDirectory = {};
        objectTable = {};
        objectTables.clear();
        objectTableIndex = 0;
        descWrite(responseSlotDmaAddress, sizeof(response),
                 sys->isAtomicMode() ? nullptr : &responseWriteEvent,
                 reinterpret_cast<uint8_t *>(&response));
        if (sys->isAtomicMode())
            responseWriteDone();
        return;
    }

    panic_if(!pvrdma::beginObjectDirectory(controlState),
             "PVRDMA began object directory read in invalid state");
    objectDirectory = {};
    auto &build = pendingPageBuild();
    descRead(pciToDma(build.pageDirectoryDma), sizeof(objectDirectory),
            sys->isAtomicMode() ? nullptr : &objectDirectoryReadEvent,
            reinterpret_cast<uint8_t *>(objectDirectory.data()));
    if (sys->isAtomicMode())
        objectDirectoryReadDone();
}

pvrdma::PageDirectoryBuild &
Pvrdma::pendingPageBuild()
{
    switch (pendingCreate) {
      case pvrdma::PendingCreateKind::Mr: return mrBuild;
      case pvrdma::PendingCreateKind::Cq: return cqBuild;
      case pvrdma::PendingCreateKind::Qp: return qpBuild;
      case pvrdma::PendingCreateKind::None:
        panic("PVRDMA has no pending page-backed create");
    }
    panic("Invalid PVRDMA pending create kind");
}

void
Pvrdma::objectDirectoryReadDone()
{
    if (!pvrdma::detail::consumePageDirectory(
            pendingPageBuild(), objectDirectory, objectTables)) {
        finishObjectCreate(false);
        return;
    }
    panic_if(!pvrdma::beginObjectTables(controlState),
             "PVRDMA completed object directory read in invalid state");
    objectTableIndex = 0;
    startObjectTableRead();
}

void
Pvrdma::startObjectTableRead()
{
    panic_if(controlState != pvrdma::ControlState::ReadingObjectTable ||
                 objectTableIndex >= objectTables.size(),
             "PVRDMA started invalid object table read");
    objectTable = {};
    descRead(pciToDma(objectTables[objectTableIndex]), sizeof(objectTable),
            sys->isAtomicMode() ? nullptr : &objectTableReadEvent,
            reinterpret_cast<uint8_t *>(objectTable.data()));
    if (sys->isAtomicMode())
        objectTableReadDone();
}

void
Pvrdma::objectTableReadDone()
{
    if (!pvrdma::detail::consumePageTable(
            pendingPageBuild(), objectTableIndex, objectTable)) {
        finishObjectCreate(false);
        return;
    }
    if (++objectTableIndex < objectTables.size()) {
        startObjectTableRead();
        return;
    }
    finishObjectCreate(true);
}

void
Pvrdma::finishObjectCreate(bool success)
{
    const auto kind = pendingCreate;
    if (success) {
        switch (kind) {
          case pvrdma::PendingCreateKind::Mr:
            success = memoryRegions.commit(std::move(mrBuild), objects);
            break;
          case pvrdma::PendingCreateKind::Cq:
            success = completionQueues.commit(std::move(cqBuild), objects);
            break;
          case pvrdma::PendingCreateKind::Qp:
            success = queuePairs.commit(std::move(qpBuild), objects,
                                        completionQueues);
            break;
          case pvrdma::PendingCreateKind::None:
            success = false;
            break;
        }
    }

    pvrdma::detail::setCreateResponseHeader(
        response.header, command.header, letoh(command.header.command),
        success);
    if (success && kind == pvrdma::PendingCreateKind::Mr) {
        const auto &mr = memoryRegions.entries[
            mrBuild.mrHandle & pvrdma::MrSlotMask];
        response.createMr.mrHandle = htole(mr.mrHandle);
        response.createMr.lkey = htole(mr.lkey);
        response.createMr.rkey = htole(mr.rkey);
    } else if (success && kind == pvrdma::PendingCreateKind::Cq) {
        const auto &cq = completionQueues.entries[cqBuild.slot];
        response.createCq.cqHandle = htole(cq.cqHandle);
        response.createCq.cqe = htole(cq.cqe);
    } else if (success && kind == pvrdma::PendingCreateKind::Qp) {
        const auto &qp = queuePairs.entries[qpBuild.slot];
        response.createQpV2.qpn = htole(qp.qpn);
        response.createQpV2.qpHandle = htole(qp.qpHandle);
        response.createQpV2.maxSendWr = htole(qp.capabilities.maxSendWr);
        response.createQpV2.maxRecvWr = htole(qp.capabilities.maxRecvWr);
        response.createQpV2.maxSendSge = htole(qp.capabilities.maxSendSge);
        response.createQpV2.maxRecvSge = htole(qp.capabilities.maxRecvSge);
        response.createQpV2.maxInlineData = 0;
    }
    operationError.complete(regs.error,
                            success ? 0 : pvrdma::CommandError);
    if (success)
        refreshQueueGauges();
    panic_if(!pvrdma::finishObjectWalk(controlState),
             "PVRDMA finished object walk in invalid state");
    pendingCreate = pvrdma::PendingCreateKind::None;
    mrBuild = {};
    cqBuild = {};
    qpBuild = {};
    objectDirectory = {};
    objectTable = {};
    objectTables.clear();
    objectTableIndex = 0;
    descWrite(responseSlotDmaAddress, sizeof(response),
             sys->isAtomicMode() ? nullptr : &responseWriteEvent,
             reinterpret_cast<uint8_t *>(&response));
    if (sys->isAtomicMode())
        responseWriteDone();
}

void
Pvrdma::responseWriteDone()
{
    panic_if(!pvrdma::finishResponseWrite(controlState,
                                           regs.pendingCauses),
             "PVRDMA completed response write in invalid state");
    updateInterrupt();
    operationDone();
}

void
Pvrdma::resetDevice()
{
    sampleQueueOccupancy();
    queueStats.sqResetDiscarded += queueStats.sqOutstanding.value();
    queueStats.rqResetDiscarded += queueStats.rqAvailable.value();
    queueStats.cqResetDiscarded += queueStats.cqOutstanding.value();
    clearObservations();
    clearTransport();
    regs.reset();
    regs.control = static_cast<uint32_t>(pvrdma::DeviceControl::Reset);
    regs.error = 0;
    controlState = pvrdma::ControlState::Unconfigured;
    commandSlotAddress = responseSlotAddress = 0;
    dsrDmaAddress = commandSlotDmaAddress = responseSlotDmaAddress = 0;
    dsr = {};
    command = {};
    response = {};
    gids = {};
    gidValid = {};
    objects.reset();
    memoryRegions.reset();
    completionQueues.reset();
    queuePairs.reset();
    pendingCreate = pvrdma::PendingCreateKind::None;
    mrBuild = {};
    cqBuild = {};
    qpBuild = {};
    objectDirectory = {};
    objectTable = {};
    objectTables.clear();
    objectTableIndex = 0;
    operationError.reset();
    refreshQueueGauges();
    sampleCurrentQueueOccupancy();
    checkQueueConservation();
    if (intxAsserted) {
        intrClear();
        intxAsserted = false;
    }
}

void
Pvrdma::updateInterrupt()
{
    const bool asserted = pvrdma::interruptPending(
        regs.pendingCauses, regs.interruptMask);
    if (asserted == intxAsserted)
        return;

    if (asserted)
        intrPost();
    else
        intrClear();
    intxAsserted = asserted;
}

void
Pvrdma::operationDone()
{
    scheduleObservation();
    // A command may have moved a QP with posted SENDs to RTS.
    for (uint32_t handle = 1; handle < pvrdma::ObjectTableEntries;
         ++handle) {
        const auto &qp = queuePairs.entries[handle];
        if (qp.valid && qp.state == pvrdma::QpState::ReadyToSend &&
            qp.sqProducerTail != qp.sqConsumerHead)
            markQp(handle);
    }
    maybeDrained();
}

DrainState
Pvrdma::drain()
{
    // A full CQ the guest no longer polls would hold a terminal error CQE
    // forever; drain drops those (their WQEs still retire), while success
    // CQEs keep waiting for space.
    for (auto &engine : cqEngines) {
        if (engine.stage != CqEngine::Stage::Full ||
            std::all_of(engine.pending.begin(), engine.pending.end(),
                        [](const auto &work) {
                            return work.record.status ==
                                pvrdma::CompletionStatus::Success;
                        }))
            continue;
        std::deque<CqWork> kept;
        std::vector<std::function<void()>> dropped;
        for (auto &work : engine.pending) {
            if (work.record.status == pvrdma::CompletionStatus::Success)
                kept.push_back(std::move(work));
            else
                dropped.push_back(std::move(work.done));
        }
        engine.pending = std::move(kept);
        if (engine.pending.empty())
            engine.stage = CqEngine::Stage::Idle;
        for (auto &done : dropped)
            done();
    }
    scheduleObservation();
    kickDatapath();
    return pvrdma::checkpointStable(controlState, dmaPending(),
                                    observationQueued(), queueDma.active(),
                                    completionBusy(), transportActive(),
                                    runnableSq(), activeMr()) ?
        DrainState::Drained : DrainState::Draining;
}

void
Pvrdma::serialize(CheckpointOut &cp) const
{
    panic_if(!pvrdma::checkpointStable(controlState, dmaPending(),
                                        observationQueued(),
                                        queueDma.active(), completionBusy(),
                                        transportActive(), runnableSq(),
                                        activeMr()),
             "Cannot checkpoint PVRDMA with active transport or SEND");
    PciDevice::serialize(cp);
    SERIALIZE_SCALAR(regs.dsrAddress);
    SERIALIZE_SCALAR(regs.control);
    SERIALIZE_SCALAR(regs.request);
    SERIALIZE_SCALAR(regs.error);
    SERIALIZE_SCALAR(regs.pendingCauses);
    SERIALIZE_SCALAR(regs.interruptMask);
    SERIALIZE_SCALAR(regs.macLow);
    SERIALIZE_SCALAR(regs.macHigh);
    SERIALIZE_SCALAR(regs.dsrLowPending);
    SERIALIZE_ENUM(controlState);
    SERIALIZE_SCALAR(commandSlotAddress);
    SERIALIZE_SCALAR(responseSlotAddress);
    arrayParamOut(cp, "capabilities",
                  reinterpret_cast<const uint8_t *>(&capabilities),
                  sizeof(capabilities));
    arrayParamOut(cp, "gids", reinterpret_cast<const uint8_t *>(gids.data()),
                  sizeof(gids));
    arrayParamOut(cp, "gidValid", gidValid.data(), gidValid.size());
    arrayParamOut(cp, "contextUar", objects.contextUar.data(),
                  objects.contextUar.size());
    arrayParamOut(cp, "contextPdChildren",
                  objects.contextPdChildren.data(),
                  objects.contextPdChildren.size());
    arrayParamOut(cp, "contextCqChildren",
                  objects.contextCqChildren.data(),
                  objects.contextCqChildren.size());
    arrayParamOut(cp, "pdAllocated", objects.pdAllocated.data(),
                  objects.pdAllocated.size());
    arrayParamOut(cp, "pdParent", objects.pdParent.data(),
                  objects.pdParent.size());
    arrayParamOut(cp, "pdChildren", objects.pdChildren.data(),
                  objects.pdChildren.size());
    SERIALIZE_SCALAR(intxAsserted);
    for (uint32_t slot = 1; slot < pvrdma::ObjectTableEntries; ++slot) {
        const auto &mr = memoryRegions.entries[slot];
        ScopedCheckpointSection sec(cp, csprintf("mr%u", slot));
        paramOut(cp, "valid", mr.valid);
        paramOut(cp, "generation", mr.generation);
        if (!mr.valid)
            continue;
        paramOut(cp, "mrHandle", mr.mrHandle);
        paramOut(cp, "lkey", mr.lkey);
        paramOut(cp, "rkey", mr.rkey);
        paramOut(cp, "pdHandle", mr.pdHandle);
        paramOut(cp, "accessFlags", mr.accessFlags);
        paramOut(cp, "start", mr.start);
        paramOut(cp, "length", mr.length);
        paramOut(cp, "end", mr.end);
        arrayParamOut(cp, "pages", mr.pages);
    }
    for (uint32_t slot = 1; slot < pvrdma::ObjectTableEntries; ++slot) {
        const auto &cq = completionQueues.entries[slot];
        ScopedCheckpointSection sec(cp, csprintf("cq%u", slot));
        paramOut(cp, "valid", cq.valid);
        paramOut(cp, "generation", cq.generation);
        if (!cq.valid)
            continue;
        paramOut(cp, "cqHandle", cq.cqHandle);
        paramOut(cp, "contextHandle", cq.contextHandle);
        paramOut(cp, "uar", cq.uar);
        paramOut(cp, "cqe", cq.cqe);
        paramOut(cp, "qpReferences", cq.qpReferences);
        paramOut(cp, "armFlags", cq.armFlags);
        paramOut(cp, "producerTail", cq.producerTail);
        paramOut(cp, "consumerHead", cq.consumerHead);
        arrayParamOut(cp, "pages", cq.pages);
    }
    for (uint32_t slot = 1; slot < pvrdma::ObjectTableEntries; ++slot) {
        const auto &qp = queuePairs.entries[slot];
        ScopedCheckpointSection sec(cp, csprintf("qp%u", slot));
        paramOut(cp, "valid", qp.valid);
        paramOut(cp, "generation", qp.generation);
        if (!qp.valid)
            continue;
        paramOut(cp, "qpHandle", qp.qpHandle);
        paramOut(cp, "qpn", qp.qpn);
        paramOut(cp, "pdHandle", qp.pdHandle);
        paramOut(cp, "sendCqHandle", qp.sendCqHandle);
        paramOut(cp, "recvCqHandle", qp.recvCqHandle);
        paramOut(cp, "contextHandle", qp.contextHandle);
        paramOut(cp, "uar", qp.uar);
        paramOut(cp, "sendChunks", qp.sendChunks);
        paramOut(cp, "recvChunks", qp.recvChunks);
        paramOut(cp, "totalChunks", qp.totalChunks);
        paramOut(cp, "signalAllSendWr", qp.signalAllSendWr);
        paramOut(cp, "state", static_cast<uint32_t>(qp.state));
        arrayParamOut(cp, "capabilities",
                      reinterpret_cast<const uint8_t *>(&qp.capabilities),
                      sizeof(qp.capabilities));
        arrayParamOut(cp, "attributes",
                      reinterpret_cast<const uint8_t *>(&qp.attributes),
                      sizeof(qp.attributes));
        paramOut(cp, "sqProducerTail", qp.sqProducerTail);
        paramOut(cp, "sqConsumerHead", qp.sqConsumerHead);
        paramOut(cp, "rqProducerTail", qp.rqProducerTail);
        paramOut(cp, "rqConsumerHead", qp.rqConsumerHead);
        paramOut(cp, "responderMsn", qp.responderMsn);
        paramOut(cp, "replayValid", qp.finalReplay.valid);
        paramOut(cp, "replayQpGeneration", qp.finalReplay.qpGeneration);
        arrayParamOut(cp, "replayLocalMac", qp.finalReplay.localMac.data(),
                      qp.finalReplay.localMac.size());
        arrayParamOut(cp, "replayRemoteMac", qp.finalReplay.remoteMac.data(),
                      qp.finalReplay.remoteMac.size());
        arrayParamOut(cp, "replayLocalGid", qp.finalReplay.localGid.data(),
                      qp.finalReplay.localGid.size());
        arrayParamOut(cp, "replayRemoteGid", qp.finalReplay.remoteGid.data(),
                      qp.finalReplay.remoteGid.size());
        paramOut(cp, "replayLocalQpn", qp.finalReplay.localQpn);
        paramOut(cp, "replayRemoteQpn", qp.finalReplay.remoteQpn);
        paramOut(cp, "replayFinalPsn", qp.finalReplay.finalPsn);
        paramOut(cp, "replayFinalOpcode",
                 static_cast<uint32_t>(qp.finalReplay.finalOpcode));
        paramOut(cp, "replayFinalSegmentLength",
                 qp.finalReplay.finalSegmentLength);
        paramOut(cp, "replayCompletedMsn", qp.finalReplay.completedMsn);
        arrayParamOut(cp, "pages", qp.pages);
    }
}

void
Pvrdma::unserialize(CheckpointIn &cp)
{
    PciDevice::unserialize(cp);
    UNSERIALIZE_SCALAR(regs.dsrAddress);
    UNSERIALIZE_SCALAR(regs.control);
    UNSERIALIZE_SCALAR(regs.request);
    UNSERIALIZE_SCALAR(regs.error);
    UNSERIALIZE_SCALAR(regs.pendingCauses);
    UNSERIALIZE_SCALAR(regs.interruptMask);
    UNSERIALIZE_SCALAR(regs.macLow);
    UNSERIALIZE_SCALAR(regs.macHigh);
    UNSERIALIZE_SCALAR(regs.dsrLowPending);
    UNSERIALIZE_ENUM(controlState);
    UNSERIALIZE_SCALAR(commandSlotAddress);
    UNSERIALIZE_SCALAR(responseSlotAddress);
    arrayParamIn(cp, "capabilities",
                 reinterpret_cast<uint8_t *>(&capabilities),
                 sizeof(capabilities));
    panic_if(capabilities.gidTypes != pvrdma::GidTypeRoceV2,
             "PVRDMA checkpoint transport is not RoCEv2");
    arrayParamIn(cp, "gids", reinterpret_cast<uint8_t *>(gids.data()),
                 sizeof(gids));
    arrayParamIn(cp, "gidValid", gidValid.data(), gidValid.size());
    arrayParamIn(cp, "contextUar", objects.contextUar.data(),
                 objects.contextUar.size());
    arrayParamIn(cp, "contextPdChildren",
                 objects.contextPdChildren.data(),
                 objects.contextPdChildren.size());
    arrayParamIn(cp, "contextCqChildren",
                 objects.contextCqChildren.data(),
                 objects.contextCqChildren.size());
    arrayParamIn(cp, "pdAllocated", objects.pdAllocated.data(),
                 objects.pdAllocated.size());
    arrayParamIn(cp, "pdParent", objects.pdParent.data(),
                 objects.pdParent.size());
    arrayParamIn(cp, "pdChildren", objects.pdChildren.data(),
                 objects.pdChildren.size());
    UNSERIALIZE_SCALAR(intxAsserted);
    memoryRegions.reset();
    for (uint32_t slot = 1; slot < pvrdma::ObjectTableEntries; ++slot) {
        auto &mr = memoryRegions.entries[slot];
        ScopedCheckpointSection sec(cp, csprintf("mr%u", slot));
        paramIn(cp, "valid", mr.valid);
        paramIn(cp, "generation", mr.generation);
        if (!mr.valid)
            continue;
        paramIn(cp, "mrHandle", mr.mrHandle);
        paramIn(cp, "lkey", mr.lkey);
        paramIn(cp, "rkey", mr.rkey);
        paramIn(cp, "pdHandle", mr.pdHandle);
        paramIn(cp, "accessFlags", mr.accessFlags);
        mr.activeReferences = 0;
        paramIn(cp, "start", mr.start);
        paramIn(cp, "length", mr.length);
        paramIn(cp, "end", mr.end);
        arrayParamIn(cp, "pages", mr.pages);
    }
    completionQueues.reset();
    for (uint32_t slot = 1; slot < pvrdma::ObjectTableEntries; ++slot) {
        auto &cq = completionQueues.entries[slot];
        ScopedCheckpointSection sec(cp, csprintf("cq%u", slot));
        paramIn(cp, "valid", cq.valid);
        paramIn(cp, "generation", cq.generation);
        if (!cq.valid)
            continue;
        paramIn(cp, "cqHandle", cq.cqHandle);
        paramIn(cp, "contextHandle", cq.contextHandle);
        paramIn(cp, "uar", cq.uar);
        paramIn(cp, "cqe", cq.cqe);
        paramIn(cp, "qpReferences", cq.qpReferences);
        paramIn(cp, "armFlags", cq.armFlags);
        paramIn(cp, "producerTail", cq.producerTail);
        paramIn(cp, "consumerHead", cq.consumerHead);
        arrayParamIn(cp, "pages", cq.pages);
    }
    queuePairs.reset();
    for (uint32_t slot = 1; slot < pvrdma::ObjectTableEntries; ++slot) {
        auto &qp = queuePairs.entries[slot];
        ScopedCheckpointSection sec(cp, csprintf("qp%u", slot));
        paramIn(cp, "valid", qp.valid);
        paramIn(cp, "generation", qp.generation);
        if (!qp.valid)
            continue;
        paramIn(cp, "qpHandle", qp.qpHandle);
        paramIn(cp, "qpn", qp.qpn);
        paramIn(cp, "pdHandle", qp.pdHandle);
        paramIn(cp, "sendCqHandle", qp.sendCqHandle);
        paramIn(cp, "recvCqHandle", qp.recvCqHandle);
        paramIn(cp, "contextHandle", qp.contextHandle);
        paramIn(cp, "uar", qp.uar);
        paramIn(cp, "sendChunks", qp.sendChunks);
        paramIn(cp, "recvChunks", qp.recvChunks);
        paramIn(cp, "totalChunks", qp.totalChunks);
        paramIn(cp, "signalAllSendWr", qp.signalAllSendWr);
        uint32_t state = 0;
        paramIn(cp, "state", state);
        qp.state = static_cast<pvrdma::QpState>(state);
        arrayParamIn(cp, "capabilities",
                     reinterpret_cast<uint8_t *>(&qp.capabilities),
                     sizeof(qp.capabilities));
        arrayParamIn(cp, "attributes",
                     reinterpret_cast<uint8_t *>(&qp.attributes),
                     sizeof(qp.attributes));
        paramIn(cp, "sqProducerTail", qp.sqProducerTail);
        paramIn(cp, "sqConsumerHead", qp.sqConsumerHead);
        paramIn(cp, "rqProducerTail", qp.rqProducerTail);
        paramIn(cp, "rqConsumerHead", qp.rqConsumerHead);
        paramIn(cp, "responderMsn", qp.responderMsn);
        paramIn(cp, "replayValid", qp.finalReplay.valid);
        paramIn(cp, "replayQpGeneration", qp.finalReplay.qpGeneration);
        arrayParamIn(cp, "replayLocalMac", qp.finalReplay.localMac.data(),
                     qp.finalReplay.localMac.size());
        arrayParamIn(cp, "replayRemoteMac", qp.finalReplay.remoteMac.data(),
                     qp.finalReplay.remoteMac.size());
        arrayParamIn(cp, "replayLocalGid", qp.finalReplay.localGid.data(),
                     qp.finalReplay.localGid.size());
        arrayParamIn(cp, "replayRemoteGid", qp.finalReplay.remoteGid.data(),
                     qp.finalReplay.remoteGid.size());
        paramIn(cp, "replayLocalQpn", qp.finalReplay.localQpn);
        paramIn(cp, "replayRemoteQpn", qp.finalReplay.remoteQpn);
        paramIn(cp, "replayFinalPsn", qp.finalReplay.finalPsn);
        uint32_t replay_opcode = 0;
        paramIn(cp, "replayFinalOpcode", replay_opcode);
        qp.finalReplay.finalOpcode =
            static_cast<pvrdma::rocev2::Opcode>(replay_opcode);
        paramIn(cp, "replayFinalSegmentLength",
                qp.finalReplay.finalSegmentLength);
        paramIn(cp, "replayCompletedMsn", qp.finalReplay.completedMsn);
        arrayParamIn(cp, "pages", qp.pages);
    }
    operationError.reset();

    panic_if(!pvrdma::stable(controlState),
             "PVRDMA checkpoint contains transient control state");
    panic_if(pvrdma::interruptPending(
                 regs.pendingCauses, regs.interruptMask) != intxAsserted,
             "PVRDMA checkpoint has inconsistent interrupt state");
    panic_if(!pvrdma::validObjectTables(
                 objects, {BARs[pvrdma::UarBar]->addr(),
                           BARs[pvrdma::UarBar]->size()}) ||
                 !pvrdma::validQueueObjects(completionQueues, queuePairs,
                                            memoryRegions, objects),
             "PVRDMA checkpoint has inconsistent object tables");
    clearObservations();
    clearTransport();
    pendingCreate = pvrdma::PendingCreateKind::None;
    mrBuild = {};
    cqBuild = {};
    qpBuild = {};
    objectDirectory = {};
    objectTable = {};
    objectTables.clear();
    objectTableIndex = 0;
    if (controlState == pvrdma::ControlState::Unconfigured) {
        dsrDmaAddress = commandSlotDmaAddress = responseSlotDmaAddress = 0;
    } else {
        panic_if(!regs.dsrAddress || !commandSlotAddress ||
                     !responseSlotAddress,
                 "Configured PVRDMA checkpoint has missing DMA address");
        dsrDmaAddress = pciToDma(regs.dsrAddress);
        commandSlotDmaAddress = pciToDma(commandSlotAddress);
        responseSlotDmaAddress = pciToDma(responseSlotAddress);
    }
    queueStatsReset();
    // The interrupt controller restores its own state. Reposting or clearing
    // the legacy line here can disturb another device sharing that line.
}

} // namespace gem5
