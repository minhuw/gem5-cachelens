// SPDX-License-Identifier: BSD-3-Clause

#include "test_objects/pvrdma_tester.hh"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cmath>

#include "base/logging.hh"
#include "base/statistics.hh"
#include "dev/pci/pcireg.h"
#include "dev/rdma/pvrdma.hh"
#include "mem/packet.hh"
#include "sim/byteswap.hh"
#include "sim/core.hh"
#include "sim/sim_exit.hh"
#include "sim/serialize.hh"
#include "sim/system.hh"

namespace gem5
{

namespace
{

constexpr Addr PciConfigBase = 0x20000000;
constexpr Addr PciConfigAddress = PciConfigBase + ((2 << 3 | 1) << 8);
constexpr Addr MsixBarAddress = 0x10000000;
constexpr Addr RegisterBarAddress = 0x10004000;
constexpr Addr UarBarAddress = 0x10200000;
constexpr Addr DsrAddress = 0x1000;
constexpr Addr CommandAddress = 0x2000;
constexpr Addr ResponseAddress = 0x3000;
constexpr Addr MrDirectoryAddress = 0x8000;
constexpr Addr MrTableAddress = 0x9000;
constexpr Addr CqDirectoryAddress = 0xb000;
constexpr Addr CqTableAddress = 0xc000;
constexpr Addr QpDirectoryAddress = 0xd000;
constexpr Addr QpTableAddress = 0xe000;
constexpr Addr BadQpDirectoryAddress = 0xf000;
constexpr Addr BadQpTableAddress = 0x10000;
constexpr Addr MrLeafAddress = 0x100000;
constexpr Addr CqLeafAddress = 0x400000;
constexpr Addr QpLeafAddress = 0x500000;
constexpr Addr BadQpLeafAddress = 0x600000;
constexpr Addr PayloadAddress = 0x700000;
constexpr Addr PeerPciConfigAddress =
    PciConfigBase + ((3 << 3 | 1) << 8);
constexpr Addr PeerMsixBarAddress = 0x11000000;
constexpr Addr PeerRegisterBarAddress = 0x11004000;
constexpr Addr PeerUarBarAddress = 0x11200000;
constexpr Addr PairSenderQp = 0x1000000;
constexpr Addr PairSenderSq = 0x1010000;
constexpr Addr PairSenderRq = 0x1020000;
constexpr Addr PairSenderCq = 0x1030000;
constexpr Addr PairSenderCqe = 0x1040000;
constexpr Addr PairSenderPayload = 0x1050000;
constexpr Addr PairReceiverQp = 0x2000000;
constexpr Addr PairReceiverSq = 0x2010000;
constexpr Addr PairReceiverRq = 0x2020000;
constexpr Addr PairReceiverCq = 0x2030000;
constexpr Addr PairReceiverCqe = 0x2040000;
constexpr Addr PairReceiverPayload = 0x2050000;
// Multi-segment test lengths, in path-MTU units: 1 byte past N segments.
constexpr uint32_t Mtu = pvrdma::FixedMtu;
constexpr uint32_t MaxCaseLength = 4 * Mtu + 1;

statistics::Counter
statValue(const std::string &name)
{
    auto *info = statistics::resolve(name);
    panic_if(!info, "Missing PVRDMA statistic %s", name);
    auto *scalar = dynamic_cast<const statistics::ScalarInfo *>(info);
    panic_if(!scalar, "PVRDMA statistic %s is not scalar", name);
    return scalar->value();
}

Tick
microseconds(uint64_t value)
{
    return value * sim_clock::as_int::us;
}

constexpr uint8_t TestTrafficClass = 0x2a;
constexpr uint32_t TestFlowLabel = 0x34567;
constexpr uint8_t TestHopLimit = 0xff;

pvrdma::rocev2::Gid
testGid(const pvrdma::rocev2::MacAddress &mac)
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

EthPacketPtr
rocePacket(pvrdma::rocev2::Packet frame,
           const pvrdma::rocev2::MacAddress &source,
           const pvrdma::rocev2::MacAddress &destination,
           uint32_t source_qpn = 1)
{
    if (frame.sourceMac == pvrdma::rocev2::MacAddress{})
        frame.sourceMac = source;
    if (frame.destinationMac == pvrdma::rocev2::MacAddress{})
        frame.destinationMac = destination;
    if (frame.sourceGid == pvrdma::rocev2::Gid{})
        frame.sourceGid = testGid(source);
    if (frame.destinationGid == pvrdma::rocev2::Gid{})
        frame.destinationGid = testGid(destination);
    frame.trafficClass = TestTrafficClass;
    frame.flowLabel = TestFlowLabel;
    frame.hopLimit = TestHopLimit;
    frame.sourcePort = pvrdma::rocev2::udpSourcePort(
        frame.flowLabel, source_qpn, frame.destinationQpn);
    const size_t size = pvrdma::rocev2::encodedSize(frame);
    auto packet = std::make_shared<EthPacketData>(size);
    const auto encoded = pvrdma::rocev2::encode(
        frame, {packet->data, packet->bufLength});
    panic_if(!encoded, "PVRDMA test RoCEv2 frame failed encode");
    packet->length = packet->simLength = encoded.size;
    panic_if(packet->data[pvrdma::rocev2::EtherTypeOffset] != 0x86 ||
                 packet->data[pvrdma::rocev2::EtherTypeOffset + 1] != 0xdd,
             "PVRDMA test emitted a non-RoCEv2 EtherType");
    return packet;
}

const Request::Flags MmioFlags = Request::UNCACHEABLE;

} // anonymous namespace

bool
PvrdmaTester::FaultPort::recvPacket(EthPacketPtr packet)
{
    const auto decoded = pvrdma::rocev2::decode(
        {packet->data, packet->bufLength}, packet->length);
    panic_if(!decoded, "PVRDMA fault-link endpoint received a bad frame");
    if (tester.faultRejectOnce[side] && decoded.packet.psn == 7) {
        tester.faultRejectOnce[side] = false;
        tester.faultDrainWhileRejected =
            tester.testLink->drain() == DrainState::Draining;
        return false;
    }
    tester.faultReceived[side].push_back(decoded.packet.psn);
    return true;
}

void
PvrdmaTester::FaultPort::sendDone()
{
    ++tester.faultSendDone[side];
}

bool
PvrdmaTester::TestPort::recvTimingResp(PacketPtr)
{
    panic("PVRDMA tester received an unexpected timing response");
}

void
PvrdmaTester::TestPort::recvReqRetry()
{
    panic("PVRDMA tester received an unexpected request retry");
}

PvrdmaTester::PvrdmaTester(const Params &p)
    : Platform(p), port(name() + ".port", *this),
      faultPort0(name() + ".fault0", *this, 0),
      faultPort1(name() + ".fault1", *this, 1),
      requestorId(system->getRequestorId(this)),
      testEvent([this] { run(); }, name() + ".test"),
      commandTest(p.command_test), testMode(p.test_mode),
      linkDelay(p.link_delay), linkTicksPerByte(p.link_speed)
{}

Tick
PvrdmaTester::linkWait(Tick baseline, unsigned exchanges) const
{
    // Keep the historical 10Gbps/10ns schedule exactly. Budget additional
    // wire time for each bounded DATA/control exchange, retaining the old
    // DMA/processing margin. A max-MTU DATA frame bounds smaller messages.
    using namespace pvrdma::rocev2;
    const auto round_trip = [](Tick delay, double rate) {
        return 2 * delay +
            static_cast<Tick>(std::ceil(
                (SendHeaderSize + MaxPayloadSize + IcrcSize) * rate + 1)) +
            static_cast<Tick>(std::ceil(ControlFrameSize * rate + 1));
    };
    const Tick original = round_trip(10 * sim_clock::as_int::ns,
                                     sim_clock::as_float::s * 8 / 1e10);
    const Tick selected = round_trip(linkDelay, linkTicksPerByte);
    return baseline + exchanges * (selected > original ?
                                    selected - original : 0);
}

Port &
PvrdmaTester::getPort(const std::string &if_name, PortID idx)
{
    if (if_name == "port")
        return port;
    if (if_name == "fault0")
        return faultPort0;
    if (if_name == "fault1")
        return faultPort1;
    return Platform::getPort(if_name, idx);
}

void
PvrdmaTester::regProbeListeners()
{
    if (testMode != "request-observation-pair" &&
        testMode != "public-pair" && testMode != "timing-public-pair")
        return;

    auto *sender = SimObject::find("system.rdma_dma_monitor");
    auto *receiver = SimObject::find("system.peer_rdma_dma_monitor");
    panic_if(!sender || !receiver,
             "PVRDMA request observation requires both DMA monitors");
    senderDmaListener = std::make_unique<
        ProbeListenerArgFunc<probing::PacketInfo>>(
            sender->getProbeManager(), "PktRequest",
            [this](const auto &packet) { observeDmaRequest(packet, false); });
    receiverDmaListener = std::make_unique<
        ProbeListenerArgFunc<probing::PacketInfo>>(
            receiver->getProbeManager(), "PktRequest",
            [this](const auto &packet) { observeDmaRequest(packet, true); });
}

void
PvrdmaTester::startup()
{
    if (testMode == "fault-link" || testMode == "timing-fault-link") {
        testLink = dynamic_cast<PvrdmaTestLink *>(
            SimObject::find("system.rdma_link"));
        panic_if(!testLink, "PVRDMA tester could not find test link");
        schedule(testEvent, curTick());
        return;
    }

    rdma = dynamic_cast<Pvrdma *>(SimObject::find("system.rdma"));
    panic_if(!rdma, "PVRDMA tester could not find system.rdma");
    const bool terminal_pair = testMode.find("terminal-") !=
            std::string::npos &&
        testMode.find("sq-terminal") == std::string::npos;
    const bool reliability_pair =
        testMode == "reliability-pair" ||
        testMode == "timing-reliability-pair" ||
        testMode == "reliability-rnr-pair" ||
        testMode == "timing-reliability-rnr-pair" ||
        testMode == "reliability-timeout-zero-pair" ||
        testMode == "timing-reliability-timeout-zero-pair" ||
        testMode == "reliability-invalid-pair" ||
        testMode == "timing-reliability-invalid-pair" ||
        testMode == "reliability-sequence-pair" ||
        testMode == "timing-reliability-sequence-pair" ||
        testMode == "reliability-unrelated-pair" ||
        testMode == "timing-reliability-unrelated-pair" ||
        testMode == "reliability-cq-pair" ||
        testMode == "timing-reliability-cq-pair" ||
        testMode == "reliability-cq-abort-pair" ||
        testMode == "timing-reliability-cq-abort-pair" ||
        testMode == "timing-reliability-precommit-abort-pair" ||
        testMode == "timing-reliability-commit-pair" ||
        testMode == "timing-reliability-commit-boundary-pair" ||
        testMode.find("transport-review-") != std::string::npos;
    if (testMode == "public-pair" || testMode == "timing-public-pair" ||
        testMode == "transport-pair" ||
        testMode == "timing-transport-pair" ||
        testMode == "semantic-pair" ||
        testMode == "timing-semantic-pair" ||
        testMode == "request-observation-pair" ||
        testMode == "pipeline-throughput-pair" ||
        testMode == "pipeline-throughput-report-pair" ||
        testMode == "transport-stats-boundary-pair" || reliability_pair ||
        terminal_pair) {
        peerRdma = dynamic_cast<Pvrdma *>(
            SimObject::find("system.peer_rdma"));
        panic_if(!peerRdma, "PVRDMA pair tester could not find peer");
        if (reliability_pair) {
            testLink = dynamic_cast<PvrdmaTestLink *>(
                SimObject::find("system.rdma_link"));
            panic_if(!testLink, "PVRDMA reliability tester has no fault link");
        }
    }
    auto &interface = rdma->getPort("interface");
    panic_if(&interface != &rdma->interface ||
                 &rdma->getPort("dma") == &interface,
             "PVRDMA Ethernet and PCI DMA ports are not independent");
    if (testMode == "timing-observation" || testMode == "stats-reset" ||
        testMode == "checkpoint-observation-save" ||
        testMode == "checkpoint-observation-restore")
        rdma->datapathPaused = true;
    if (!peerRdma) {
        panic_if(rdma->interface.recvPacket(nullptr),
                 "PVRDMA foundation accepted an inbound packet");
        rdma->interface.sendDone();
    }
    schedule(testEvent, curTick());
}

template <typename T>
void
PvrdmaTester::write(Addr addr, const T &value, Request::Flags flags)
{
    checkPublicPayloadAccess(addr, sizeof(T));
    auto request = std::make_shared<Request>(addr, sizeof(T), flags,
                                             requestorId);
    Packet packet(request, MemCmd::WriteReq);
    T data = value;
    packet.dataStatic(reinterpret_cast<uint8_t *>(&data));
    port.sendAtomic(&packet);
    panic_if(!packet.isResponse() || packet.isError(),
             "PVRDMA tester write failed at %#x", addr);
}

template <typename T>
T
PvrdmaTester::read(Addr addr, Request::Flags flags)
{
    checkPublicPayloadAccess(addr, sizeof(T));
    auto request = std::make_shared<Request>(addr, sizeof(T), flags,
                                             requestorId);
    Packet packet(request, MemCmd::ReadReq);
    T data{};
    packet.dataStatic(reinterpret_cast<uint8_t *>(&data));
    port.sendAtomic(&packet);
    panic_if(!packet.isResponse() || packet.isError(),
             "PVRDMA tester read failed at %#x", addr);
    return data;
}

void
PvrdmaTester::configurePci()
{
    write(PciConfigAddress + PCI0_BASE_ADDR0,
          htole(static_cast<uint32_t>(MsixBarAddress)), MmioFlags);
    write(PciConfigAddress + PCI0_BASE_ADDR1,
          htole(static_cast<uint32_t>(RegisterBarAddress)), MmioFlags);
    write(PciConfigAddress + PCI0_BASE_ADDR2,
          htole(static_cast<uint32_t>(UarBarAddress)), MmioFlags);
    write(PciConfigAddress + PCI_COMMAND,
          htole(static_cast<uint16_t>(PCI_CMD_MSE | PCI_CMD_BME)), MmioFlags);
}

void
PvrdmaTester::configureDsr()
{
    pvrdma::DeviceSharedRegion dsr{};
    dsr.driverVersion = htole(pvrdma::Version);
    dsr.commandSlotDma = htole(static_cast<uint64_t>(CommandAddress));
    dsr.responseSlotDma = htole(static_cast<uint64_t>(ResponseAddress));
    dsr.asyncRingPages.numPages = htole(pvrdma::NumRingPages);
    dsr.asyncRingPages.pageDirectoryDma = htole(uint64_t{0x4000});
    dsr.completionRingPages.numPages = htole(pvrdma::NumRingPages);
    dsr.completionRingPages.pageDirectoryDma = htole(uint64_t{0x5000});
    write(DsrAddress, dsr);

    write(RegisterBarAddress + pvrdma::RegDsrLow,
          htole(static_cast<uint32_t>(DsrAddress)), MmioFlags);
    write(RegisterBarAddress + pvrdma::RegDsrHigh, uint32_t{0}, MmioFlags);
    dsrConfigured = true;
}

void
PvrdmaTester::testCapabilities()
{
    const auto caps = read<pvrdma::DeviceCaps>(
        DsrAddress + offsetof(pvrdma::DeviceSharedRegion, caps));
    panic_if(caps.mode != static_cast<uint8_t>(pvrdma::DeviceMode::Roce) ||
                 caps.gidTypes != pvrdma::GidTypeRoceV2,
             "PVRDMA capabilities were not visible after DSR completion");
}

void
PvrdmaTester::activateAndCreatePd()
{
    write(RegisterBarAddress + pvrdma::RegControl,
          htole(static_cast<uint32_t>(pvrdma::DeviceControl::Activate)),
          MmioFlags);

    pvrdma::CommandRequest request{};
    request.header.response = htole(uint64_t{0x1111222233334444});
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::CreatePd));
    write(CommandAddress, request);
    write(RegisterBarAddress + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
}

void
PvrdmaTester::verifyPd()
{
    const auto response = read<pvrdma::CommandResponse>(ResponseAddress);
    const uint32_t cause = read<uint32_t>(
        RegisterBarAddress + pvrdma::RegInterruptCause, MmioFlags);
    panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                            MmioFlags) != 0 ||
                 letoh(response.header.acknowledgement) !=
                     pvrdma::responseCommand(pvrdma::Command::CreatePd) ||
                 letoh(response.createPd.pdHandle) != 1 ||
                 !(cause & pvrdma::InterruptCauseResponse),
             "PVRDMA CREATE_PD failed");
}

void
PvrdmaTester::prepareMrPages(uint32_t pages, bool malformed)
{
    std::array<uint64_t, pvrdma::MrEntriesPerPage> directory{};
    std::array<uint64_t, pvrdma::MrEntriesPerPage> table{};
    directory[0] = htole(static_cast<uint64_t>(MrTableAddress));
    if (pages > pvrdma::MrEntriesPerPage) {
        directory[1] = htole(
            static_cast<uint64_t>(MrTableAddress + pvrdma::MrPageSize));
    }
    write(MrDirectoryAddress, directory);

    const uint32_t first = std::min(pages, pvrdma::MrEntriesPerPage);
    for (uint32_t i = 0; i < first; ++i) {
        table[i] = htole(static_cast<uint64_t>(
            MrLeafAddress + uint64_t{i} * pvrdma::MrPageSize));
    }
    write(MrTableAddress, table);

    if (pages > pvrdma::MrEntriesPerPage) {
        table = {};
        for (uint32_t i = pvrdma::MrEntriesPerPage; i < pages; ++i) {
            uint64_t leaf = MrLeafAddress +
                uint64_t{i} * pvrdma::MrPageSize;
            if (malformed && i + 1 == pages)
                ++leaf;
            table[i - pvrdma::MrEntriesPerPage] = htole(leaf);
        }
        write(MrTableAddress + pvrdma::MrPageSize, table);
    }
}

void
PvrdmaTester::startMr(uint32_t pages, uint64_t response)
{
    pvrdma::CommandRequest request{};
    request.header.response = htole(response);
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::CreateMr));
    request.createMr.start = 0;
    request.createMr.length = htole(
        uint64_t{pages} * pvrdma::MrPageSize);
    request.createMr.pageDirectoryDma = htole(
        static_cast<uint64_t>(MrDirectoryAddress));
    request.createMr.pdHandle = htole(uint32_t{1});
    request.createMr.accessFlags = htole(pvrdma::AccessLocalWrite);
    request.createMr.numChunks = htole(pages);
    write(CommandAddress, request);
    write(RegisterBarAddress + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
}

uint32_t
PvrdmaTester::verifyMr(uint64_t response_token, uint32_t key)
{
    const auto response = read<pvrdma::CommandResponse>(ResponseAddress);
    const uint32_t cause = read<uint32_t>(
        RegisterBarAddress + pvrdma::RegInterruptCause, MmioFlags);
    panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                            MmioFlags) != 0 ||
                 !(cause & pvrdma::InterruptCauseResponse) ||
                 letoh(response.header.response) != response_token ||
                 letoh(response.header.acknowledgement) !=
                     pvrdma::responseCommand(pvrdma::Command::CreateMr) ||
                 response.header.error != 0 ||
                 letoh(response.createMr.mrHandle) != key ||
                 letoh(response.createMr.lkey) != key ||
                 letoh(response.createMr.rkey) != key,
             "PVRDMA CREATE_MR failed for key %u", key);
    return key;
}

void
PvrdmaTester::destroyMr(uint32_t handle)
{
    pvrdma::CommandRequest request{};
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::DestroyMr));
    request.destroyMr.mrHandle = htole(handle);
    write(CommandAddress, request);
    write(RegisterBarAddress + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
}

void
PvrdmaTester::prepareQueuePages(Addr directory_addr, Addr table_addr,
                                Addr first_page, uint32_t pages,
                                bool malformed)
{
    std::array<uint64_t, pvrdma::PageEntries> directory{};
    std::array<uint64_t, pvrdma::PageEntries> table{};
    directory[0] = htole(static_cast<uint64_t>(table_addr));
    for (uint32_t i = 0; i < pages; ++i) {
        uint64_t page = first_page + uint64_t{i} * pvrdma::PageSize;
        if (malformed && i + 1 == pages)
            ++page;
        table[i] = htole(page);
    }
    write(directory_addr, directory);
    write(table_addr, table);
}

void
PvrdmaTester::startUserContext(uint64_t response)
{
    pvrdma::CommandRequest request{};
    request.header.response = htole(response);
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::CreateUc));
    request.createUc.pfn64 = htole(
        static_cast<uint64_t>(UarBarAddress / pvrdma::UarPageSize + 1));
    write(CommandAddress, request);
    write(RegisterBarAddress + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
}

void
PvrdmaTester::startUserPd(uint64_t response)
{
    pvrdma::CommandRequest request{};
    request.header.response = htole(response);
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::CreatePd));
    request.createPd.contextHandle = htole(uint32_t{1});
    write(CommandAddress, request);
    write(RegisterBarAddress + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
}

void
PvrdmaTester::startCq(uint64_t response, uint32_t cqe)
{
    const uint32_t pages = 1 + pvrdma::detail::chunksFor(
        cqe, pvrdma::CqeSize);
    prepareQueuePages(CqDirectoryAddress, CqTableAddress, CqLeafAddress,
                      pages);
    pvrdma::CommandRequest request{};
    request.header.response = htole(response);
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::CreateCq));
    request.createCq.pageDirectoryDma = htole(
        static_cast<uint64_t>(CqDirectoryAddress));
    request.createCq.contextHandle = htole(uint32_t{1});
    request.createCq.cqe = htole(cqe);
    request.createCq.numChunks = htole(pages);
    write(CommandAddress, request);
    write(RegisterBarAddress + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
}

void
PvrdmaTester::startQp(uint64_t response, bool malformed)
{
    constexpr uint32_t SendWr = 32;
    constexpr uint32_t RecvWr = 128;
    const uint32_t send_chunks = pvrdma::detail::chunksFor(
        SendWr, pvrdma::SqStride);
    const uint32_t pages = 1 + send_chunks + pvrdma::detail::chunksFor(
        RecvWr, pvrdma::RqStride);
    const Addr directory = malformed ? BadQpDirectoryAddress :
        QpDirectoryAddress;
    prepareQueuePages(directory,
                      malformed ? BadQpTableAddress : QpTableAddress,
                      malformed ? BadQpLeafAddress : QpLeafAddress,
                      pages, malformed);
    pvrdma::CommandRequest request{};
    request.header.response = htole(response);
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::CreateQp));
    request.createQp.pageDirectoryDma = htole(
        static_cast<uint64_t>(directory));
    request.createQp.pdHandle = htole(uint32_t{1});
    request.createQp.sendCqHandle = htole(uint32_t{1});
    request.createQp.recvCqHandle = htole(uint32_t{1});
    request.createQp.maxSendWr = htole(SendWr);
    request.createQp.maxRecvWr = htole(RecvWr);
    request.createQp.maxSendSge = htole(uint32_t{1});
    request.createQp.maxRecvSge = htole(uint32_t{1});
    request.createQp.accessFlags = htole(pvrdma::AccessLocalWrite);
    request.createQp.totalChunks = htole(static_cast<uint16_t>(pages));
    request.createQp.sendChunks = htole(
        static_cast<uint16_t>(send_chunks));
    request.createQp.qpType = static_cast<uint8_t>(pvrdma::QpType::Rc);
    write(CommandAddress, request);
    write(RegisterBarAddress + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
}

void
PvrdmaTester::startModifyQp(uint64_t response, pvrdma::QpState state,
                            uint32_t mask,
                            const pvrdma::QpAttr &attributes)
{
    pvrdma::CommandRequest request{};
    request.header.response = htole(response);
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::ModifyQp));
    request.modifyQp.qpHandle = htole(uint32_t{1});
    request.modifyQp.attributeMask = htole(mask);
    request.modifyQp.attributes = attributes;
    request.modifyQp.attributes.qpState = static_cast<pvrdma::QpState>(
        htole(static_cast<uint32_t>(state)));
    write(CommandAddress, request);
    write(RegisterBarAddress + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
}

void
PvrdmaTester::startQueryQp(uint64_t response)
{
    pvrdma::CommandRequest request{};
    request.header.response = htole(response);
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::QueryQp));
    request.queryQp.qpHandle = htole(uint32_t{1});
    request.queryQp.attributeMask = htole((uint32_t{1} << 21) - 1);
    write(CommandAddress, request);
    write(RegisterBarAddress + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
}

pvrdma::CommandResponse
PvrdmaTester::verifyResponse(pvrdma::Command command, uint64_t token)
{
    const auto response = read<pvrdma::CommandResponse>(ResponseAddress);
    const uint32_t cause = read<uint32_t>(
        RegisterBarAddress + pvrdma::RegInterruptCause, MmioFlags);
    panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                            MmioFlags) != 0 ||
                 !(cause & pvrdma::InterruptCauseResponse) ||
                 letoh(response.header.response) != token ||
                 letoh(response.header.acknowledgement) !=
                     pvrdma::responseCommand(command) ||
                 response.header.error,
             "PVRDMA command %u failed", static_cast<uint32_t>(command));
    return response;
}

void
PvrdmaTester::destroyQp()
{
    pvrdma::CommandRequest request{};
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::DestroyQp));
    request.destroyQp.qpHandle = htole(uint32_t{1});
    write(CommandAddress, request);
    write(RegisterBarAddress + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
}

void
PvrdmaTester::destroyCq()
{
    pvrdma::CommandRequest request{};
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::DestroyCq));
    request.destroyCq.cqHandle = htole(uint32_t{1});
    write(CommandAddress, request);
    write(RegisterBarAddress + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
}

void
PvrdmaTester::createUserParentAtomic()
{
    startUserContext(0x1001001001001001);
    auto response = verifyResponse(pvrdma::Command::CreateUc,
                                   0x1001001001001001);
    panic_if(letoh(response.createUc.contextHandle) != 1,
             "PVRDMA CREATE_UC returned wrong handle");
    startUserPd(0x2002002002002002);
    response = verifyResponse(pvrdma::Command::CreatePd,
                              0x2002002002002002);
    panic_if(letoh(response.createPd.pdHandle) != 1,
             "PVRDMA user CREATE_PD returned wrong handle");
}

void
PvrdmaTester::createQueuePairAtomic(uint32_t expected_qpn)
{
    startCq(0x3003003003003003);
    auto response = verifyResponse(pvrdma::Command::CreateCq,
                                   0x3003003003003003);
    panic_if(letoh(response.createCq.cqHandle) != 1 ||
                 letoh(response.createCq.cqe) != 64,
             "PVRDMA CREATE_CQ returned wrong geometry");
    startQp(0x4004004004004004);
    response = verifyResponse(pvrdma::Command::CreateQp,
                              0x4004004004004004);
    panic_if(letoh(response.createQpV2.qpHandle) != 1 ||
                 letoh(response.createQpV2.qpn) != expected_qpn ||
                 letoh(response.createQpV2.maxSendWr) != 32 ||
                 letoh(response.createQpV2.maxRecvWr) != 128,
             "PVRDMA CREATE_QP V2 returned wrong handle/QPN/capabilities");
}

void
PvrdmaTester::moveQueuePairToRtsAtomic()
{
    pvrdma::QpAttr attrs{};
    attrs.qpAccessFlags = htole(pvrdma::AccessLocalWrite);
    attrs.portNumber = 1;
    startModifyQp(0x5005005005005005, pvrdma::QpState::Init,
                  pvrdma::QpAttrState | pvrdma::QpAttrAccessFlags |
                  pvrdma::QpAttrPkeyIndex | pvrdma::QpAttrPort, attrs);
    verifyResponse(pvrdma::Command::ModifyQp, 0x5005005005005005);

    attrs = {};
    attrs.pathMtu = static_cast<pvrdma::Mtu>(
        htole(static_cast<uint32_t>(pvrdma::Mtu::Mtu4096)));
    attrs.destinationQpNumber = htole(uint32_t{1});
    attrs.receivePsn = htole(uint32_t{0x12345});
    attrs.maxDestinationReadAtomic = 1;
    attrs.minRnrTimer = 12;
    attrs.addressHandle.portNumber = 1;
    startModifyQp(0x6006006006006006,
                  pvrdma::QpState::ReadyToReceive,
                  pvrdma::QpAttrState | pvrdma::QpAttrAddressVector |
                  pvrdma::QpAttrPathMtu | pvrdma::QpAttrReceivePsn |
                  pvrdma::QpAttrMaxDestReadAtomic |
                  pvrdma::QpAttrMinRnrTimer |
                  pvrdma::QpAttrDestinationQpn,
                  attrs);
    verifyResponse(pvrdma::Command::ModifyQp, 0x6006006006006006);

    attrs = {};
    attrs.timeout = 14;
    attrs.retryCount = 6;
    attrs.rnrRetry = 7;
    attrs.sendPsn = htole(uint32_t{0x54321});
    attrs.maxReadAtomic = 1;
    startModifyQp(0x7007007007007007,
                  pvrdma::QpState::ReadyToSend,
                  pvrdma::QpAttrState | pvrdma::QpAttrTimeout |
                  pvrdma::QpAttrRetryCount | pvrdma::QpAttrRnrRetry |
                  pvrdma::QpAttrSendPsn |
                  pvrdma::QpAttrMaxQpReadAtomic,
                  attrs);
    verifyResponse(pvrdma::Command::ModifyQp, 0x7007007007007007);
}

void
PvrdmaTester::postObservedRings(uint32_t sq, uint32_t rq)
{
    pvrdma::RingState rings{};
    rings.tx.producerTail = htole(sq);
    rings.rx.producerTail = htole(rq);
    write(QpLeafAddress, rings);
}

void
PvrdmaTester::ringDoorbell(uint32_t action, uint32_t handle, bool cq)
{
    const Addr offset = cq ? pvrdma::CqDoorbellOffset :
                             pvrdma::QpDoorbellOffset;
    write(UarBarAddress + pvrdma::UarPageSize + offset,
          htole(action | handle), MmioFlags);
}

pvrdma::CompletionSubmitResult
PvrdmaTester::submitCompletion(pvrdma::CompletionOpcode opcode,
                               pvrdma::CompletionStatus status,
                               uint64_t wr_id, uint32_t byte_length,
                               uint32_t source_qp)
{
    panic_if(!rdma, "PVRDMA synthetic completion test has no device");
    pvrdma::CompletionRecord record;
    record.cqHandle = 1;
    record.qpHandle = 1;
    record.cqGeneration = rdma->completionQueues.entries[1].generation;
    record.qpGeneration = rdma->queuePairs.entries[1].generation;
    record.workRequestId = wr_id;
    record.opcode = opcode;
    record.status = status;
    record.byteLength = byte_length;
    record.sourceQp = source_qp;
    // The CQ writer queues any valid record; an invalid one is a device bug.
    if (!rdma->validCompletion(record))
        return pvrdma::CompletionSubmitResult::Rejected;
    rdma->submitCompletion(record, [] {});
    return pvrdma::CompletionSubmitResult::Queued;
}

void
PvrdmaTester::testCommand()
{
    panic_if(!dsrConfigured, "PVRDMA command test has no configured DSR");
    write(RegisterBarAddress + pvrdma::RegControl,
          htole(static_cast<uint32_t>(pvrdma::DeviceControl::Activate)),
          MmioFlags);

    pvrdma::CommandRequest request{};
    request.header.response = htole(uint64_t{0x123456789abcdef0});
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::QueryPort));
    request.queryPort.portNumber = 1;
    write(CommandAddress, request);

    write(RegisterBarAddress + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
    const auto response = read<pvrdma::CommandResponse>(ResponseAddress);
    panic_if(response.header.response != request.header.response ||
                 letoh(response.header.acknowledgement) !=
                     pvrdma::responseCommand(pvrdma::Command::QueryPort) ||
                 response.header.error != 0 ||
                 letoh(static_cast<uint32_t>(
                     response.queryPort.attributes.state)) !=
                     static_cast<uint32_t>(pvrdma::PortState::Active),
             "PVRDMA response was not visible when REQUEST returned");

    request = {};
    request.header.response = htole(uint64_t{0x1111222233334444});
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::CreatePd));
    write(CommandAddress, request);
    write(RegisterBarAddress + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
    verifyPd();

    prepareMrPages(1, false);
    startMr(1, 0x5555666677778888);
    verifyMr(0x5555666677778888, 1);
    destroyMr(1);
    panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                            MmioFlags) != 0,
             "PVRDMA DESTROY_MR failed in atomic visibility test");

    request = {};
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::DestroyPd));
    request.destroyPd.pdHandle = htole(uint32_t{1});
    write(CommandAddress, request);
    write(RegisterBarAddress + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
    panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                            MmioFlags) != 0,
             "PVRDMA DESTROY_PD remained busy after DESTROY_MR");
}

void
PvrdmaTester::runTimingMr()
{
    panic_if(system->isAtomicMode(),
             "PVRDMA timing MR test requires timing mode");

    switch (timingStage) {
      case TimingStage::Configure:
        configurePci();
        configureDsr();
        timingStage = TimingStage::Pd;
        schedule(testEvent, curTick() + microseconds(40));
        return;
      case TimingStage::Pd:
        testCapabilities();
        activateAndCreatePd();
        timingStage = TimingStage::Mr512Pio;
        schedule(testEvent, curTick() + microseconds(40));
        return;
      case TimingStage::Mr512Pio:
        verifyPd();
        prepareMrPages(512, false);
        startMr(512, 0x5120512051205120);
        timingStage = TimingStage::Mr512Done;
        schedule(testEvent, curTick() + microseconds(40));
        return;
      case TimingStage::Mr512Done:
        verifyMr(0x5120512051205120, 1);
        destroyMr(1);
        timingStage = TimingStage::Mr513Pio;
        schedule(testEvent, curTick() + microseconds(40));
        return;
      case TimingStage::Mr513Pio:
        panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                                MmioFlags) != 0,
                 "PVRDMA timing DESTROY_MR(1) failed");
        prepareMrPages(513, false);
        startMr(513, 0x5130513051305130);
        timingStage = TimingStage::Mr513Done;
        schedule(testEvent, curTick() + microseconds(40));
        return;
      case TimingStage::Mr513Done:
        verifyMr(0x5130513051305130, 65);
        destroyMr(65);
        timingStage = TimingStage::BadMrPio;
        schedule(testEvent, curTick() + microseconds(40));
        return;
      case TimingStage::BadMrPio:
        panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                                MmioFlags) != 0,
                 "PVRDMA timing DESTROY_MR(65) failed");
        prepareMrPages(513, true);
        startMr(513, 0xbad0bad0bad0bad0);
        timingStage = TimingStage::BadMrDone;
        schedule(testEvent, curTick() + microseconds(10));
        return;
      case TimingStage::BadMrDone: {
        pioError = read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                                  MmioFlags);
        const auto early = read<pvrdma::CommandResponse>(ResponseAddress);
        const uint32_t cause = read<uint32_t>(
            RegisterBarAddress + pvrdma::RegInterruptCause, MmioFlags);
        panic_if(pioError != 0 || cause ||
                     (letoh(early.header.response) == 0xbad0bad0bad0bad0 &&
                      letoh(early.header.acknowledgement) ==
                          pvrdma::responseCommand(
                              pvrdma::Command::CreateMr)),
                 "Linux could accept malformed MR at REQUEST completion");
        timingStage = TimingStage::LateMrDone;
        schedule(testEvent, curTick() + microseconds(40));
        return;
      }
      case TimingStage::LateMrDone:
        break;
      default:
        panic("Invalid PVRDMA timing MR stage");
    }

    const auto response = read<pvrdma::CommandResponse>(ResponseAddress);
    const uint32_t cause = read<uint32_t>(
        RegisterBarAddress + pvrdma::RegInterruptCause, MmioFlags);
    const uint32_t final_error = read<uint32_t>(
        RegisterBarAddress + pvrdma::RegError, MmioFlags);
    panic_if(pioError != 0 ||
                 !(cause & pvrdma::InterruptCauseResponse) ||
                 final_error != pvrdma::CommandError ||
                 letoh(response.header.response) != 0xbad0bad0bad0bad0 ||
                 letoh(response.header.acknowledgement) ==
                     pvrdma::responseCommand(pvrdma::Command::CreateMr) ||
                 response.header.error != pvrdma::CommandError ||
                 response.createMr.mrHandle || response.createMr.lkey ||
                 response.createMr.rkey,
             "Late malformed MR did not deterministically map to EFAULT");
    inform("PVRDMA timing 512/513-page MR and late-EFAULT test passed");
    exitSimLoop("PVRDMA timing MR test passed");
}

void
PvrdmaTester::runTimingQueues()
{
    panic_if(system->isAtomicMode(),
             "PVRDMA timing queue test requires timing mode");
    const Tick LongDelay = microseconds(40);
    const Tick ShortDelay = microseconds(10);

    switch (timingStage) {
      case TimingStage::Configure:
        configurePci();
        configureDsr();
        timingStage = TimingStage::UserContext;
        schedule(testEvent, curTick() + LongDelay);
        return;
      case TimingStage::UserContext:
        testCapabilities();
        write(RegisterBarAddress + pvrdma::RegControl,
              htole(static_cast<uint32_t>(
                  pvrdma::DeviceControl::Activate)), MmioFlags);
        startUserContext(0x1010101010101010);
        timingStage = TimingStage::UserPd;
        schedule(testEvent, curTick() + LongDelay);
        return;
      case TimingStage::UserPd: {
        const auto response = verifyResponse(pvrdma::Command::CreateUc,
                                             0x1010101010101010);
        panic_if(letoh(response.createUc.contextHandle) != 1,
                 "PVRDMA timing CREATE_UC returned wrong handle");
        startUserPd(0x2020202020202020);
        timingStage = TimingStage::Cq;
        schedule(testEvent, curTick() + LongDelay);
        return;
      }
      case TimingStage::Cq: {
        const auto response = verifyResponse(pvrdma::Command::CreatePd,
                                             0x2020202020202020);
        panic_if(letoh(response.createPd.pdHandle) != 1,
                 "PVRDMA timing CREATE_PD returned wrong handle");
        startCq(0x3030303030303030);
        timingStage = TimingStage::Qp;
        schedule(testEvent, curTick() + LongDelay);
        return;
      }
      case TimingStage::Qp: {
        const auto response = verifyResponse(pvrdma::Command::CreateCq,
                                             0x3030303030303030);
        panic_if(letoh(response.createCq.cqHandle) != 1 ||
                     letoh(response.createCq.cqe) != 64,
                 "PVRDMA timing CREATE_CQ returned wrong response");
        startQp(0x4040404040404040);
        timingStage = TimingStage::Init;
        schedule(testEvent, curTick() + LongDelay);
        return;
      }
      case TimingStage::Init: {
        const auto response = verifyResponse(pvrdma::Command::CreateQp,
                                             0x4040404040404040);
        panic_if(letoh(response.createQpV2.qpn) != 1 ||
                     letoh(response.createQpV2.qpHandle) != 1 ||
                     letoh(response.createQpV2.maxSendWr) != 32 ||
                     letoh(response.createQpV2.maxRecvWr) != 128,
                 "PVRDMA timing CREATE_QP V2 returned wrong response");
        pvrdma::QpAttr attrs{};
        attrs.qpAccessFlags = htole(pvrdma::AccessLocalWrite);
        attrs.portNumber = 1;
        startModifyQp(0x5050505050505050, pvrdma::QpState::Init,
                      pvrdma::QpAttrState | pvrdma::QpAttrAccessFlags |
                      pvrdma::QpAttrPkeyIndex | pvrdma::QpAttrPort,
                      attrs);
        timingStage = TimingStage::Rtr;
        schedule(testEvent, curTick() + LongDelay);
        return;
      }
      case TimingStage::Rtr: {
        verifyResponse(pvrdma::Command::ModifyQp, 0x5050505050505050);
        pvrdma::QpAttr attrs{};
        attrs.pathMtu = static_cast<pvrdma::Mtu>(
            htole(static_cast<uint32_t>(pvrdma::Mtu::Mtu4096)));
        attrs.destinationQpNumber = htole(uint32_t{1});
        attrs.receivePsn = htole(uint32_t{0x12345});
        attrs.maxDestinationReadAtomic = 1;
        attrs.minRnrTimer = 12;
        attrs.addressHandle.portNumber = 1;
        startModifyQp(0x6060606060606060,
                      pvrdma::QpState::ReadyToReceive,
                      pvrdma::QpAttrState | pvrdma::QpAttrAddressVector |
                      pvrdma::QpAttrPathMtu | pvrdma::QpAttrReceivePsn |
                      pvrdma::QpAttrMaxDestReadAtomic |
                      pvrdma::QpAttrMinRnrTimer |
                      pvrdma::QpAttrDestinationQpn,
                      attrs);
        timingStage = TimingStage::Rts;
        schedule(testEvent, curTick() + LongDelay);
        return;
      }
      case TimingStage::Rts: {
        verifyResponse(pvrdma::Command::ModifyQp, 0x6060606060606060);
        pvrdma::QpAttr attrs{};
        attrs.timeout = 14;
        attrs.retryCount = 6;
        attrs.rnrRetry = 7;
        attrs.sendPsn = htole(uint32_t{0x54321});
        attrs.maxReadAtomic = 1;
        startModifyQp(0x7070707070707070,
                      pvrdma::QpState::ReadyToSend,
                      pvrdma::QpAttrState | pvrdma::QpAttrTimeout |
                      pvrdma::QpAttrRetryCount | pvrdma::QpAttrRnrRetry |
                      pvrdma::QpAttrSendPsn |
                      pvrdma::QpAttrMaxQpReadAtomic,
                      attrs);
        timingStage = TimingStage::Query;
        schedule(testEvent, curTick() + LongDelay);
        return;
      }
      case TimingStage::Query:
        verifyResponse(pvrdma::Command::ModifyQp, 0x7070707070707070);
        if (testMode == "timing-observation") {
            panic_if(read<uint32_t>(
                         UarBarAddress + pvrdma::UarPageSize,
                         MmioFlags) != 0,
                     "PVRDMA BAR2 read was not deterministic");
            postObservedRings(3, 5);
            write(QpLeafAddress + pvrdma::PageSize,
                  uint64_t{0x1122334455667788});
            write(CqLeafAddress + pvrdma::PageSize,
                  uint64_t{0x8877665544332211});
            write(PayloadAddress, uint64_t{0xfeedfacecafebeef});
            ringDoorbell(pvrdma::SqDoorbellAction);
            ringDoorbell(pvrdma::SqDoorbellAction);
            ringDoorbell(pvrdma::RqDoorbellAction);
            ringDoorbell(pvrdma::CqPollAction, 1, true);
            ringDoorbell(pvrdma::CqArmSolicitedAction, 1, true);
            ringDoorbell(pvrdma::CqArmAnyAction, 1, true);
            write(UarBarAddress + 2 * pvrdma::UarPageSize,
                  htole(pvrdma::SqDoorbellAction | 1), MmioFlags);
            write(UarBarAddress + pvrdma::UarPageSize,
                  htole(pvrdma::SqDoorbellAction | 0x01000000 | 1),
                  MmioFlags);
            write(UarBarAddress + pvrdma::UarPageSize,
                  htole(static_cast<uint16_t>(
                      pvrdma::SqDoorbellAction | 1)), MmioFlags);
            ringDoorbell(pvrdma::SqDoorbellAction, 2);
            timingStage = TimingStage::ObservationActive;
        } else {
            startQueryQp(0x8080808080808080);
            timingStage = TimingStage::DestroyQp;
        }
        schedule(testEvent, curTick() +
            (timingStage == TimingStage::ObservationActive ?
                 2 * sim_clock::as_int::ns : LongDelay));
        return;
      case TimingStage::DestroyQp: {
        const auto response = verifyResponse(pvrdma::Command::QueryQp,
                                             0x8080808080808080);
        const auto &attrs = response.queryQp.attributes;
        panic_if(letoh(static_cast<uint32_t>(attrs.qpState)) !=
                         static_cast<uint32_t>(
                             pvrdma::QpState::ReadyToSend) ||
                     letoh(attrs.receivePsn) != 0x12345 ||
                     letoh(attrs.sendPsn) != 0x54321 ||
                     letoh(attrs.capabilities.maxSendWr) != 32 ||
                     letoh(attrs.capabilities.maxRecvWr) != 128,
                 "PVRDMA timing QUERY_QP lost stored attributes");
        destroyQp();
        timingStage = TimingStage::BadQp;
        schedule(testEvent, curTick() + LongDelay);
        return;
      }
      case TimingStage::BadQp:
        panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                                MmioFlags) != 0,
                 "PVRDMA timing DESTROY_QP failed");
        startQp(0xbad1bad1bad1bad1, true);
        timingStage = TimingStage::BadQpEarly;
        schedule(testEvent, curTick() + ShortDelay);
        return;
      case TimingStage::BadQpEarly: {
        pioError = read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                                  MmioFlags);
        const auto early = read<pvrdma::CommandResponse>(ResponseAddress);
        const uint32_t cause = read<uint32_t>(
            RegisterBarAddress + pvrdma::RegInterruptCause, MmioFlags);
        panic_if(pioError != 0 || cause ||
                     (letoh(early.header.response) ==
                          0xbad1bad1bad1bad1 &&
                      letoh(early.header.acknowledgement) ==
                          pvrdma::responseCommand(
                              pvrdma::Command::CreateQp)),
                 "Linux could accept malformed QP at REQUEST completion");
        timingStage = TimingStage::BadQpLate;
        schedule(testEvent, curTick() + LongDelay);
        return;
      }
      case TimingStage::BadQpLate: {
        const auto response = read<pvrdma::CommandResponse>(ResponseAddress);
        const uint32_t cause = read<uint32_t>(
            RegisterBarAddress + pvrdma::RegInterruptCause, MmioFlags);
        const uint32_t final_error = read<uint32_t>(
            RegisterBarAddress + pvrdma::RegError, MmioFlags);
        panic_if(pioError != 0 ||
                     !(cause & pvrdma::InterruptCauseResponse) ||
                     final_error != pvrdma::CommandError ||
                     letoh(response.header.response) !=
                         0xbad1bad1bad1bad1 ||
                     letoh(response.header.acknowledgement) ==
                         pvrdma::responseCommand(
                             pvrdma::Command::CreateQp) ||
                     response.header.error != pvrdma::CommandError ||
                     response.createQpV2.qpn ||
                     response.createQpV2.qpHandle,
                 "Late malformed QP did not clear acknowledgement");
        destroyCq();
        timingStage = TimingStage::DestroyCq;
        schedule(testEvent, curTick() + LongDelay);
        return;
      }
      case TimingStage::DestroyCq:
        panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                                MmioFlags) != 0,
                 "PVRDMA timing DESTROY_CQ failed");
        inform("PVRDMA timing CQ/QP walk and RTS/query test passed");
        exitSimLoop("PVRDMA timing queue test passed");
        return;
      case TimingStage::ObservationActive:
        panic_if(!rdma->queueDma.active(),
                 "PVRDMA queue observation did not start");
        startQueryQp(0x8080808080808080);
        panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                                MmioFlags) != 0,
                 "PVRDMA active observation rejected command DMA");
        timingStage = TimingStage::ObservationCommandActive;
        schedule(testEvent, curTick() + microseconds(1));
        return;
      case TimingStage::ObservationCommandActive:
        panic_if(!rdma->queueDma.active() ||
                     rdma->controlState !=
                         pvrdma::ControlState::ReadingCommand,
                 "PVRDMA observation did not overlap command DMA");
        timingStage = TimingStage::ObservationCommandDone;
        schedule(testEvent, curTick() + LongDelay);
        return;
      case TimingStage::ObservationCommandDone:
        verifyResponse(pvrdma::Command::QueryQp,
                       0x8080808080808080);
        postObservedRings(4, 6);
        ringDoorbell(pvrdma::SqDoorbellAction);
        ringDoorbell(pvrdma::RqDoorbellAction);
        destroyQp();
        panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                                MmioFlags) != 0,
                 "PVRDMA queued observation rejected command DMA");
        timingStage = TimingStage::ObservationDone;
        schedule(testEvent, curTick() + LongDelay);
        return;
      case TimingStage::ObservationDone: {
        const auto rings = read<pvrdma::RingState>(QpLeafAddress);
        const auto cq_ring = read<pvrdma::Ring>(
            CqLeafAddress + offsetof(pvrdma::RingState, rx));
        const uint32_t cause = read<uint32_t>(
            RegisterBarAddress + pvrdma::RegInterruptCause, MmioFlags);
        panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                                MmioFlags) != pvrdma::CommandError || cause ||
                     letoh(rings.tx.producerTail) != 4 ||
                     letoh(rings.tx.consumerHead) != 0 ||
                     letoh(rings.rx.producerTail) != 6 ||
                     letoh(rings.rx.consumerHead) != 0 ||
                     cq_ring.producerTail || cq_ring.consumerHead ||
                     read<uint64_t>(QpLeafAddress + pvrdma::PageSize) !=
                         0x1122334455667788 ||
                     read<uint64_t>(CqLeafAddress + pvrdma::PageSize) !=
                         0x8877665544332211 ||
                     read<uint64_t>(PayloadAddress) !=
                         0xfeedfacecafebeef,
                 "PVRDMA observation mutated guest-owned queue data");
        const std::string prefix = "system.rdma.queues.";
        panic_if(statValue(prefix + "sqDepth") != 32 ||
                     statValue(prefix + "rqDepth") != 128 ||
                     statValue(prefix + "cqDepth") != 64 ||
                     statValue(prefix + "sqOutstanding") != 4 ||
                     statValue(prefix + "rqAvailable") != 6 ||
                     statValue(prefix + "cqOutstanding") != 0 ||
                     statValue(prefix + "sqPosted") != 4 ||
                     statValue(prefix + "rqPosted") != 6 ||
                     statValue(prefix + "sqDoorbells") != 3 ||
                     statValue(prefix + "rqDoorbells") != 2 ||
                     statValue(prefix + "cqPollDoorbells") != 1 ||
                     statValue(prefix + "cqArmDoorbells") != 2 ||
                     statValue(prefix + "cqArmSolicitedDoorbells") != 1 ||
                     statValue(prefix + "doorbellWritesRejected") != 5 ||
                     statValue(prefix + "ringObservationsRejected") != 0 ||
                     statValue(prefix + "conservationViolations") != 0,
                 "PVRDMA observation statistics mismatch");
        auto malformed = rings;
        malformed.tx.consumerHead = htole(uint32_t{1});
        write(QpLeafAddress, malformed);
        ringDoorbell(pvrdma::SqDoorbellAction);
        timingStage = TimingStage::ObservationMalformed;
        schedule(testEvent, curTick() + LongDelay);
        return;
      }
      case TimingStage::ObservationMalformed: {
        const std::string prefix = "system.rdma.queues.";
        panic_if(statValue(prefix + "sqOutstanding") != 4 ||
                     statValue(prefix + "sqPosted") != 4 ||
                     statValue(prefix + "ringObservationsRejected") != 1 ||
                     statValue(prefix + "conservationViolations") != 0,
                 "PVRDMA malformed observation changed queue shadow");
        startModifyQp(0x9090909090909090, pvrdma::QpState::Reset,
                      pvrdma::QpAttrState, {});
        timingStage = TimingStage::ObservationReset;
        schedule(testEvent, curTick() + LongDelay);
        return;
      }
      case TimingStage::ObservationReset: {
        verifyResponse(pvrdma::Command::ModifyQp, 0x9090909090909090);
        const std::string prefix = "system.rdma.queues.";
        panic_if(statValue(prefix + "sqOutstanding") != 0 ||
                     statValue(prefix + "rqAvailable") != 0 ||
                     statValue(prefix + "sqResetDiscarded") != 4 ||
                     statValue(prefix + "rqResetDiscarded") != 6 ||
                     statValue(prefix + "conservationViolations") != 0,
                 "PVRDMA timing nonempty QP reset accounting mismatch");
        inform("PVRDMA timing coherent queue observation test passed");
        exitSimLoop("PVRDMA timing observation test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA timing queue stage");
    }
}

void
PvrdmaTester::runTimingCompletion()
{
    panic_if(system->isAtomicMode(),
             "PVRDMA timing completion test requires timing mode");
    const Tick LongDelay = microseconds(40);
    switch (timingStage) {
      case TimingStage::Configure:
        configurePci();
        configureDsr();
        timingStage = TimingStage::UserContext;
        schedule(testEvent, curTick() + LongDelay);
        return;
      case TimingStage::UserContext:
        testCapabilities();
        write(RegisterBarAddress + pvrdma::RegControl,
              htole(static_cast<uint32_t>(
                  pvrdma::DeviceControl::Activate)), MmioFlags);
        startUserContext(0x1010101010101010);
        timingStage = TimingStage::UserPd;
        schedule(testEvent, curTick() + LongDelay);
        return;
      case TimingStage::UserPd:
        verifyResponse(pvrdma::Command::CreateUc, 0x1010101010101010);
        startUserPd(0x2020202020202020);
        timingStage = TimingStage::Cq;
        schedule(testEvent, curTick() + LongDelay);
        return;
      case TimingStage::Cq:
        verifyResponse(pvrdma::Command::CreatePd, 0x2020202020202020);
        startCq(0x3030303030303030);
        timingStage = TimingStage::Qp;
        schedule(testEvent, curTick() + LongDelay);
        return;
      case TimingStage::Qp:
        verifyResponse(pvrdma::Command::CreateCq, 0x3030303030303030);
        startQp(0x4040404040404040);
        timingStage = TimingStage::Init;
        schedule(testEvent, curTick() + LongDelay);
        return;
      case TimingStage::Init: {
        verifyResponse(pvrdma::Command::CreateQp, 0x4040404040404040);
        pvrdma::QpAttr attrs{};
        attrs.qpAccessFlags = htole(pvrdma::AccessLocalWrite);
        attrs.portNumber = 1;
        startModifyQp(0x5050505050505050, pvrdma::QpState::Init,
                      pvrdma::QpAttrState | pvrdma::QpAttrAccessFlags |
                      pvrdma::QpAttrPkeyIndex | pvrdma::QpAttrPort,
                      attrs);
        timingStage = TimingStage::Rtr;
        schedule(testEvent, curTick() + LongDelay);
        return;
      }
      case TimingStage::Rtr: {
        verifyResponse(pvrdma::Command::ModifyQp, 0x5050505050505050);
        pvrdma::QpAttr attrs{};
        attrs.pathMtu = static_cast<pvrdma::Mtu>(
            htole(static_cast<uint32_t>(pvrdma::Mtu::Mtu4096)));
        attrs.destinationQpNumber = htole(uint32_t{1});
        attrs.addressHandle.portNumber = 1;
        startModifyQp(0x6060606060606060,
                      pvrdma::QpState::ReadyToReceive,
                      pvrdma::QpAttrState | pvrdma::QpAttrAddressVector |
                      pvrdma::QpAttrPathMtu | pvrdma::QpAttrReceivePsn |
                      pvrdma::QpAttrMaxDestReadAtomic |
                      pvrdma::QpAttrMinRnrTimer |
                      pvrdma::QpAttrDestinationQpn,
                      attrs);
        timingStage = TimingStage::Rts;
        schedule(testEvent, curTick() + LongDelay);
        return;
      }
      case TimingStage::Rts: {
        verifyResponse(pvrdma::Command::ModifyQp, 0x6060606060606060);
        pvrdma::QpAttr attrs{};
        startModifyQp(0x7070707070707070,
                      pvrdma::QpState::ReadyToSend,
                      pvrdma::QpAttrState | pvrdma::QpAttrTimeout |
                      pvrdma::QpAttrRetryCount | pvrdma::QpAttrRnrRetry |
                      pvrdma::QpAttrSendPsn |
                      pvrdma::QpAttrMaxQpReadAtomic,
                      attrs);
        timingStage = TimingStage::Query;
        schedule(testEvent, curTick() + LongDelay);
        return;
      }
      case TimingStage::Query:
        verifyResponse(pvrdma::Command::ModifyQp, 0x7070707070707070);
        panic_if(submitCompletion(pvrdma::CompletionOpcode::Receive,
                                  pvrdma::CompletionStatus::Success,
                                  0xabcdef0123456789, 512,
                                  0x123456) !=
                     pvrdma::CompletionSubmitResult::Queued,
                 "PVRDMA timing completion was not queued");
        timingStage = TimingStage::CompletionTimingCqe;
        schedule(testEvent, curTick() + microseconds(7));
        return;
      case TimingStage::CompletionTimingCqe: {
        const auto cqe = read<pvrdma::CompletionQueueElement>(
            CqLeafAddress + pvrdma::PageSize);
        const auto cq = read<pvrdma::Ring>(
            CqLeafAddress + offsetof(pvrdma::RingState, rx));
        panic_if(letoh(cqe.workRequestId) != 0xabcdef0123456789 ||
                     letoh(cqe.qp) != 1 || letoh(cqe.opcode) != 128 ||
                     letoh(cqe.status) != 0 ||
                     letoh(cqe.byteLength) != 512 ||
                     letoh(cqe.sourceQp) != 0x123456 || cq.producerTail,
                 "PVRDMA CQ producer became visible before the full CQE");
        ringDoorbell(pvrdma::CqArmSolicitedAction, 1, true);
        timingStage = TimingStage::CompletionTimingCqProducer;
        schedule(testEvent, curTick() + microseconds(9));
        return;
      }
      case TimingStage::CompletionTimingCqProducer: {
        const auto cqe = read<pvrdma::CompletionQueueElement>(
            CqLeafAddress + pvrdma::PageSize);
        const auto cq = read<pvrdma::Ring>(
            CqLeafAddress + offsetof(pvrdma::RingState, rx));
        panic_if(letoh(cqe.workRequestId) != 0xabcdef0123456789 ||
                     letoh(cqe.opcode) != 128 || letoh(cqe.status) != 0 ||
                     letoh(cqe.byteLength) != 512 ||
                     letoh(cqe.sourceQp) != 0x123456 ||
                     letoh(cq.producerTail) != 1 ||
                     rdma->completionQueues.entries[1].armFlags !=
                         static_cast<uint32_t>(
                             pvrdma::CqArmMode::Solicited) ||
                     (rdma->regs.pendingCauses &
                      pvrdma::InterruptCauseCompletion),
                 "PVRDMA CQ producer ordering/polling-only state mismatch");
        inform("PVRDMA timing completion DMA ordering test passed");
        exitSimLoop("PVRDMA timing completion test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA timing completion stage");
    }
}

void
PvrdmaTester::runCompletionErrors()
{
    panic_if(!system->isAtomicMode(),
             "PVRDMA completion error test requires atomic mode");
    const std::string prefix = "system.rdma.queues.";
    switch (timingStage) {
      case TimingStage::Configure: {
        configurePci();
        configureDsr();
        testCapabilities();
        write(RegisterBarAddress + pvrdma::RegControl,
              htole(static_cast<uint32_t>(
                  pvrdma::DeviceControl::Activate)), MmioFlags);
        createUserParentAtomic();
        createQueuePairAtomic(1);
        moveQueuePairToRtsAtomic();
        statistics::reset();

        // The datapath only submits records for live QP/CQ pairs; a stale
        // generation or wrong CQ fails validation (and panics on submit).
        pvrdma::CompletionRecord stale;
        stale.cqHandle = stale.qpHandle = 1;
        stale.cqGeneration = rdma->completionQueues.entries[1].generation;
        stale.qpGeneration = rdma->queuePairs.entries[1].generation + 1;
        stale.opcode = pvrdma::CompletionOpcode::Send;
        panic_if(rdma->validCompletion(stale),
                 "PVRDMA stale completion validated");
        auto &qp = rdma->queuePairs.entries[1];
        const uint32_t saved_cq = qp.sendCqHandle;
        qp.sendCqHandle = 2;
        panic_if(submitCompletion(pvrdma::CompletionOpcode::Send,
                                  pvrdma::CompletionStatus::Success, 2) !=
                     pvrdma::CompletionSubmitResult::Rejected,
                 "PVRDMA completion validated a wrong CQ association");
        qp.sendCqHandle = saved_cq;
        rdma->completionQueues.entries[1].armFlags =
            static_cast<uint32_t>(pvrdma::CqArmMode::Any);
        panic_if(read<pvrdma::Ring>(CqLeafAddress +
                     offsetof(pvrdma::RingState, rx)).producerTail ||
                     read<uint64_t>(CqLeafAddress + pvrdma::PageSize),
                 "PVRDMA rejected completion performed a partial write");

        auto &cq = rdma->completionQueues.entries[1];
        cq.producerTail = 64;
        cq.consumerHead = 0;
        pvrdma::Ring full{};
        full.producerTail = htole(uint32_t{64});
        write(CqLeafAddress + offsetof(pvrdma::RingState, rx), full);
        panic_if(submitCompletion(pvrdma::CompletionOpcode::Send,
                                  pvrdma::CompletionStatus::Success,
                                  0x1111) !=
                     pvrdma::CompletionSubmitResult::Queued,
                 "PVRDMA full CQ preflight was not queued");
        timingStage = TimingStage::CompletionCqFull;
        schedule(testEvent, curTick() + microseconds(10));
        return;
      }
      case TimingStage::CompletionCqFull: {
        const auto cq_ring = read<pvrdma::Ring>(
            CqLeafAddress + offsetof(pvrdma::RingState, rx));
        panic_if(letoh(cq_ring.producerTail) != 64 ||
                     read<uint64_t>(CqLeafAddress + pvrdma::PageSize) ||
                     rdma->completionQueues.entries[1].armFlags !=
                         static_cast<uint32_t>(pvrdma::CqArmMode::Any) ||
                     statValue(prefix + "cqPublicationBackpressured") != 1 ||
                     statValue(prefix + "cqPublished") != 0 ||
                     statValue(prefix + "conservationViolations") != 0,
                 "PVRDMA full CQ partially published a completion");
        auto &cq = rdma->completionQueues.entries[1];
        cq.producerTail = cq.consumerHead = 0;
        pvrdma::Ring malformed{};
        malformed.producerTail = htole(uint32_t{1});
        write(CqLeafAddress + offsetof(pvrdma::RingState, rx), malformed);
        panic_if(submitCompletion(pvrdma::CompletionOpcode::Receive,
                                  pvrdma::CompletionStatus::Success,
                                  0x2222, 32, 1) !=
                     pvrdma::CompletionSubmitResult::Queued,
                 "PVRDMA malformed CQ preflight was not queued");
        // A poll doorbell retries the full CQ writer against the new ring.
        ringDoorbell(pvrdma::CqPollAction, 1, true);
        timingStage = TimingStage::CompletionMalformed;
        schedule(testEvent, curTick() + microseconds(10));
        return;
      }
      case TimingStage::CompletionMalformed:
        panic_if(letoh(read<pvrdma::Ring>(CqLeafAddress +
                     offsetof(pvrdma::RingState, rx)).producerTail) != 1 ||
                     read<uint64_t>(CqLeafAddress + pvrdma::PageSize) ||
                     rdma->completionQueues.entries[1].armFlags !=
                         static_cast<uint32_t>(pvrdma::CqArmMode::Any) ||
                     (rdma->regs.pendingCauses &
                      pvrdma::InterruptCauseCompletion) ||
                     statValue(prefix + "ringObservationsRejected") != 1 ||
                     statValue(prefix + "cqPublicationBackpressured") != 1 ||
                     statValue(prefix + "cqPublished") != 0 ||
                     statValue(prefix + "conservationViolations") != 0,
                 "PVRDMA malformed CQ partially published a completion");
        // Held completions keep the device busy: no drain, no checkpoint.
        panic_if(rdma->drain() != DrainState::Draining,
                 "PVRDMA drained with completions held by a blocked CQ");
        inform("PVRDMA completion rejection/backpressure test passed");
        exitSimLoop("PVRDMA completion error test passed");
        return;
      default:
        panic("Invalid PVRDMA completion error stage");
    }
}

void
PvrdmaTester::runCompletion()
{
    panic_if(!system->isAtomicMode(),
             "PVRDMA completion test requires atomic mode");
    const std::string prefix = "system.rdma.queues.";
    switch (timingStage) {
      case TimingStage::Configure: {
        configurePci();
        configureDsr();
        testCapabilities();
        write(RegisterBarAddress + pvrdma::RegControl,
              htole(static_cast<uint32_t>(
                  pvrdma::DeviceControl::Activate)), MmioFlags);
        createUserParentAtomic();
        createQueuePairAtomic(1);
        moveQueuePairToRtsAtomic();
        auto &cq = rdma->completionQueues.entries[1];
        cq.producerTail = cq.consumerHead = 126;
        pvrdma::Ring ring{};
        ring.producerTail = ring.consumerHead = htole(uint32_t{126});
        write(CqLeafAddress + offsetof(pvrdma::RingState, rx), ring);
        ringDoorbell(pvrdma::CqArmAnyAction, 1, true);
        // The CQ writer queues behind a pending ARM observation.
        panic_if(submitCompletion(pvrdma::CompletionOpcode::Send,
                                  pvrdma::CompletionStatus::Success,
                                  0x1111222233334444) !=
                     pvrdma::CompletionSubmitResult::Queued,
                 "PVRDMA completion was not queued");
        timingStage = TimingStage::CompletionReceiveDone;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      }
      case TimingStage::CompletionReceiveDone: {
        const auto cqe = read<pvrdma::CompletionQueueElement>(
            CqLeafAddress + pvrdma::PageSize + 62 * pvrdma::CqeSize);
        const auto cq = read<pvrdma::Ring>(
            CqLeafAddress + offsetof(pvrdma::RingState, rx));
        panic_if(letoh(cq.producerTail) != 127 ||
                     letoh(cqe.workRequestId) != 0x1111222233334444 ||
                     letoh(cqe.qp) != 1 || letoh(cqe.opcode) != 0 ||
                     letoh(cqe.status) != 0 ||
                     rdma->completionQueues.entries[1].armFlags !=
                         static_cast<uint32_t>(pvrdma::CqArmMode::Any) ||
                     (rdma->regs.pendingCauses &
                      pvrdma::InterruptCauseCompletion),
                 "PVRDMA SEND polling publication mismatch");
        panic_if(submitCompletion(pvrdma::CompletionOpcode::Receive,
                                  pvrdma::CompletionStatus::Success,
                                  0x5555666677778888, 128,
                                  0x123456) !=
                     pvrdma::CompletionSubmitResult::Queued,
                 "PVRDMA RECV success was not queued");
        timingStage = TimingStage::CompletionErrorDone;
        schedule(testEvent, curTick() + microseconds(10));
        return;
      }
      case TimingStage::CompletionErrorDone: {
        const auto cqe = read<pvrdma::CompletionQueueElement>(
            CqLeafAddress + pvrdma::PageSize + 63 * pvrdma::CqeSize);
        const auto cq = read<pvrdma::Ring>(
            CqLeafAddress + offsetof(pvrdma::RingState, rx));
        panic_if(letoh(cq.producerTail) != 0 ||
                     letoh(cqe.workRequestId) != 0x5555666677778888 ||
                     letoh(cqe.opcode) != 128 || letoh(cqe.status) != 0 ||
                     letoh(cqe.byteLength) != 128 ||
                     letoh(cqe.sourceQp) != 0x123456,
                 "PVRDMA RECV success/wrap publication mismatch");
        panic_if(submitCompletion(pvrdma::CompletionOpcode::Receive,
                                  pvrdma::CompletionStatus::GeneralError,
                                  0x9999aaaabbbbcccc, 256,
                                  0x654321) !=
                     pvrdma::CompletionSubmitResult::Queued,
                 "PVRDMA RECV error was not queued");
        timingStage = TimingStage::CompletionReclaimed;
        schedule(testEvent, curTick() + microseconds(10));
        return;
      }
      case TimingStage::CompletionReclaimed: {
        const auto cqe = read<pvrdma::CompletionQueueElement>(
            CqLeafAddress + pvrdma::PageSize);
        const auto cq = read<pvrdma::Ring>(
            CqLeafAddress + offsetof(pvrdma::RingState, rx));
        panic_if(letoh(cq.producerTail) != 1 ||
                     letoh(cqe.workRequestId) != 0x9999aaaabbbbcccc ||
                     letoh(cqe.opcode) != 128 || letoh(cqe.status) != 21 ||
                     letoh(cqe.byteLength) != 256 ||
                     letoh(cqe.sourceQp) != 0x654321 ||
                     statValue(prefix + "cqPublished") != 3 ||
                     statValue(prefix + "cqErrorPublished") != 1 ||
                     statValue(prefix + "cqOutstanding") != 3 ||
                     statValue(prefix + "cqPublicationRejected") != 0 ||
                     statValue(prefix + "cqPublicationBackpressured") != 0 ||
                     statValue(prefix + "conservationViolations") != 0,
                 "PVRDMA RECV error/statistics mismatch");
        pvrdma::Ring consumed{};
        consumed.producerTail = consumed.consumerHead = htole(uint32_t{1});
        write(CqLeafAddress + offsetof(pvrdma::RingState, rx), consumed);
        ringDoorbell(pvrdma::CqPollAction, 1, true);
        timingStage = TimingStage::CompletionWrapDone;
        schedule(testEvent, curTick() + microseconds(10));
        return;
      }
      case TimingStage::CompletionWrapDone:
        panic_if(rdma->completionQueues.entries[1].consumerHead != 1 ||
                     rdma->completionQueues.entries[1].armFlags !=
                         static_cast<uint32_t>(pvrdma::CqArmMode::Any) ||
                     statValue(prefix + "cqReclaimed") != 3 ||
                     statValue(prefix + "cqOutstanding") != 0 ||
                     (rdma->regs.pendingCauses &
                      pvrdma::InterruptCauseCompletion),
                 "PVRDMA polling reclamation/ARM preservation mismatch");
        panic_if(submitCompletion(pvrdma::CompletionOpcode::Send,
                                  pvrdma::CompletionStatus::GeneralError,
                                  0xddddeeeeffff0000) !=
                     pvrdma::CompletionSubmitResult::Queued,
                 "PVRDMA post-wrap SEND was not queued");
        timingStage = TimingStage::CompletionDestroyDone;
        schedule(testEvent, curTick() + microseconds(10));
        return;
      case TimingStage::CompletionDestroyDone: {
        const auto cqe = read<pvrdma::CompletionQueueElement>(
            CqLeafAddress + pvrdma::PageSize + pvrdma::CqeSize);
        const auto cq = read<pvrdma::Ring>(
            CqLeafAddress + offsetof(pvrdma::RingState, rx));
        panic_if(letoh(cq.producerTail) != 2 ||
                     letoh(cqe.workRequestId) != 0xddddeeeeffff0000 ||
                     letoh(cqe.opcode) != 0 || letoh(cqe.status) != 21 ||
                     statValue(prefix + "cqPublished") != 4 ||
                     statValue(prefix + "cqErrorPublished") != 2 ||
                     statValue(prefix + "cqOutstanding") != 1 ||
                     statValue(prefix + "conservationViolations") != 0,
                 "PVRDMA post-wrap publication mismatch");
        destroyQp();
        destroyCq();
        panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                                MmioFlags) != 0 ||
                     statValue(prefix + "cqOutstanding") != 0 ||
                     statValue(prefix + "cqResetDiscarded") != 1 ||
                     statValue(prefix + "conservationViolations") != 0,
                 "PVRDMA CQ destroy conservation mismatch");
        write(RegisterBarAddress + pvrdma::RegControl,
              htole(static_cast<uint32_t>(
                  pvrdma::DeviceControl::Reset)), MmioFlags);
        panic_if(statValue(prefix + "cqResetDiscarded") != 1 ||
                     statValue(prefix + "conservationViolations") != 0,
                 "PVRDMA completion reset conservation mismatch");
        inform("PVRDMA synthetic polling completion test passed");
        exitSimLoop("PVRDMA completion publication test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA completion test stage");
    }
}

void
PvrdmaTester::runStatsReset()
{
    panic_if(!system->isAtomicMode(),
             "PVRDMA statistics test requires atomic mode");
    const std::string prefix = "system.rdma.queues.";
    switch (timingStage) {
      case TimingStage::Configure:
        configurePci();
        configureDsr();
        testCapabilities();
        write(RegisterBarAddress + pvrdma::RegControl,
              htole(static_cast<uint32_t>(
                  pvrdma::DeviceControl::Activate)), MmioFlags);
        createUserParentAtomic();
        createQueuePairAtomic(1);
        moveQueuePairToRtsAtomic();
        postObservedRings(3, 5);
        ringDoorbell(pvrdma::SqDoorbellAction);
        ringDoorbell(pvrdma::RqDoorbellAction);
        timingStage = TimingStage::StatsPosted;
        schedule(testEvent, curTick() + microseconds(10));
        return;
      case TimingStage::StatsPosted:
        panic_if(statValue(prefix + "sqOutstanding") != 3 ||
                     statValue(prefix + "rqAvailable") != 5,
                 "PVRDMA pre-reset queue statistics mismatch");
        statistics::reset();
        panic_if(statValue(prefix + "sqOutstanding") != 3 ||
                     statValue(prefix + "rqAvailable") != 5 ||
                     statValue(prefix + "sqOutstandingAtReset") != 3 ||
                     statValue(prefix + "rqAvailableAtReset") != 5 ||
                     statValue(prefix + "sqPosted") != 0 ||
                     statValue(prefix + "rqPosted") != 0,
                 "PVRDMA statistics reset lost live occupancy");
        timingStage = TimingStage::StatsAdvance;
        schedule(testEvent, curTick() + microseconds(10));
        return;
      case TimingStage::StatsAdvance:
        postObservedRings(5, 8);
        ringDoorbell(pvrdma::SqDoorbellAction);
        ringDoorbell(pvrdma::RqDoorbellAction);
        timingStage = TimingStage::StatsDone;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      case TimingStage::StatsDone: {
        panic_if(statValue(prefix + "sqOutstanding") != 5 ||
                     statValue(prefix + "rqAvailable") != 8 ||
                     statValue(prefix + "sqPosted") != 2 ||
                     statValue(prefix + "rqPosted") != 3 ||
                     statValue(prefix + "conservationViolations") != 0,
                 "PVRDMA post-reset queue statistics mismatch");
        startModifyQp(0x9009009009009009, pvrdma::QpState::Reset,
                      pvrdma::QpAttrState, {});
        verifyResponse(pvrdma::Command::ModifyQp, 0x9009009009009009);
        panic_if(statValue(prefix + "sqOutstanding") != 0 ||
                     statValue(prefix + "rqAvailable") != 0 ||
                     statValue(prefix + "sqResetDiscarded") != 5 ||
                     statValue(prefix + "rqResetDiscarded") != 8 ||
                     statValue(prefix + "conservationViolations") != 0,
                 "PVRDMA nonempty QP reset accounting mismatch");
        moveQueuePairToRtsAtomic();
        postObservedRings(2, 4);
        ringDoorbell(pvrdma::SqDoorbellAction);
        ringDoorbell(pvrdma::RqDoorbellAction);
        timingStage = TimingStage::StatsReposted;
        schedule(testEvent, curTick() + microseconds(10));
        return;
      }
      case TimingStage::StatsReposted: {
        destroyQp();
        panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                                MmioFlags) != 0 ||
                     statValue(prefix + "sqOutstanding") != 0 ||
                     statValue(prefix + "rqAvailable") != 0 ||
                     statValue(prefix + "sqResetDiscarded") != 7 ||
                     statValue(prefix + "rqResetDiscarded") != 12 ||
                     statValue(prefix + "conservationViolations") != 0,
                 "PVRDMA nonempty QP destroy accounting mismatch");
        write(RegisterBarAddress + pvrdma::RegControl,
              htole(static_cast<uint32_t>(
                  pvrdma::DeviceControl::Reset)), MmioFlags);
        panic_if(statValue(prefix + "sqOutstanding") != 0 ||
                     statValue(prefix + "rqAvailable") != 0 ||
                     statValue(prefix + "sqResetDiscarded") != 7 ||
                     statValue(prefix + "rqResetDiscarded") != 12 ||
                     statValue(prefix + "conservationViolations") != 0,
                 "PVRDMA device reset queue accounting mismatch");
        inform("PVRDMA queue statistics/reset test passed");
        exitSimLoop("PVRDMA queue statistics test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA statistics stage");
    }
}

void
PvrdmaTester::testCheckpointSave()
{
    panic_if(!system->isAtomicMode(),
             "PVRDMA checkpoint setup requires atomic mode");
    if (timingStage == TimingStage::CheckpointObservationReady) {
        const auto &qp = rdma->queuePairs.entries[1];
        panic_if(qp.sqProducerTail != qp.sqConsumerHead ||
                     qp.rqProducerTail != 7 || qp.rqConsumerHead ||
                     rdma->transportActive() || rdma->activeMr(),
                 "PVRDMA ready checkpoint was not initialized and idle");
        inform("PVRDMA checkpoint live MR/CQ/RTS-QP/posted-RQ ready");
        exitSimLoop("PVRDMA checkpoint save ready");
        return;
    }
    panic_if(timingStage != TimingStage::Configure,
             "Invalid PVRDMA checkpoint setup stage");
    configurePci();
    configureDsr();
    testCapabilities();
    write(RegisterBarAddress + pvrdma::RegControl,
          htole(static_cast<uint32_t>(pvrdma::DeviceControl::Activate)),
          MmioFlags);
    createUserParentAtomic();
    prepareMrPages(1, false);
    startMr(1, 0xc001c001c001c001);
    verifyMr(0xc001c001c001c001, 1);
    destroyMr(1);
    panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                            MmioFlags) != 0,
             "PVRDMA checkpoint generation setup destroy failed");
    startMr(1, 0xc065c065c065c065);
    verifyMr(0xc065c065c065c065, 65);
    createQueuePairAtomic(1);
    moveQueuePairToRtsAtomic();
    auto &qp = rdma->queuePairs.entries[1];
    qp.finalReplay.valid = true;
    qp.finalReplay.qpGeneration = qp.generation;
    qp.finalReplay.localMac = {0x02, 0, 0, 0, 0, 1};
    qp.finalReplay.remoteMac = {0x02, 0, 0, 0, 0, 2};
    std::copy(qp.finalReplay.remoteMac.begin(),
              qp.finalReplay.remoteMac.end(),
              qp.attributes.addressHandle.destinationMac);
    qp.finalReplay.localQpn = qp.qpn;
    qp.finalReplay.remoteQpn = qp.attributes.destinationQpNumber;
    qp.finalReplay.localGid = testGid(qp.finalReplay.localMac);
    qp.finalReplay.remoteGid = testGid(qp.finalReplay.remoteMac);
    qp.finalReplay.finalPsn = 0x12344;
    qp.finalReplay.finalOpcode = pvrdma::rocev2::Opcode::SendOnly;
    qp.finalReplay.finalSegmentLength = 1;
    qp.responderMsn = qp.finalReplay.completedMsn = 0xfeed;
    postObservedRings(0, 7);
    ringDoorbell(pvrdma::RqDoorbellAction);
    timingStage = TimingStage::CheckpointObservationReady;
    schedule(testEvent, curTick() + microseconds(10));
}

void
PvrdmaTester::testCheckpointRestore()
{
    panic_if(!system->isAtomicMode(),
             "PVRDMA checkpoint restore test requires atomic mode");
    startQueryQp(0xc0dec0dec0dec0de);
    auto response = verifyResponse(pvrdma::Command::QueryQp,
                                   0xc0dec0dec0dec0de);
    panic_if(letoh(static_cast<uint32_t>(
                 response.queryQp.attributes.qpState)) !=
                 static_cast<uint32_t>(pvrdma::QpState::ReadyToSend) ||
                 letoh(response.queryQp.attributes.sendPsn) != 0x54321 ||
                 !rdma->queuePairs.entries[1].finalReplay.valid ||
                 rdma->queuePairs.entries[1].finalReplay.localMac[0] != 2 ||
                 rdma->queuePairs.entries[1].finalReplay.localMac[5] != 1 ||
                 rdma->queuePairs.entries[1].finalReplay.completedMsn !=
                     0xfeed ||
                 rdma->queuePairs.entries[1].finalReplay.finalPsn !=
                     0x12344 ||
                 rdma->queuePairs.entries[1].sqProducerTail !=
                     rdma->queuePairs.entries[1].sqConsumerHead ||
                 rdma->queuePairs.entries[1].rqProducerTail != 7 ||
                 rdma->queuePairs.entries[1].rqConsumerHead ||
                 rdma->transportActive() || rdma->activeMr() ||
                 statValue("system.rdma.queues.rqAvailable") != 7 ||
                 statValue("system.rdma.queues.rqAvailableAtReset") != 7,
             "Restored PVRDMA QP lost ready idle state");
    destroyQp();
    panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                            MmioFlags) != 0,
             "Restored PVRDMA live QP was missing");
    startQp(0xc041c041c041c041);
    response = verifyResponse(pvrdma::Command::CreateQp,
                              0xc041c041c041c041);
    panic_if(letoh(response.createQpV2.qpHandle) != 1 ||
                 letoh(response.createQpV2.qpn) != 65,
             "Restored PVRDMA QPN generation did not advance");
    destroyQp();
    destroyCq();
    destroyMr(65);
    panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                            MmioFlags) != 0,
             "Restored PVRDMA live objects were missing");
    startMr(1, 0xc129c129c129c129);
    verifyMr(0xc129c129c129c129, 129);
    inform("PVRDMA checkpoint restored live MR/CQ/QP generations");
    exitSimLoop("PVRDMA checkpoint restore test passed");
}

void
PvrdmaTester::testCheckpointCompletionSave()
{
    panic_if(!system->isAtomicMode(),
             "PVRDMA completion checkpoint setup requires atomic mode");
    if (timingStage == TimingStage::Configure) {
        configurePci();
        configureDsr();
        testCapabilities();
        write(RegisterBarAddress + pvrdma::RegControl,
              htole(static_cast<uint32_t>(
                  pvrdma::DeviceControl::Activate)), MmioFlags);
        createUserParentAtomic();
        createQueuePairAtomic(1);
        moveQueuePairToRtsAtomic();
        timingStage = TimingStage::CompletionSendDone;
        schedule(testEvent, curTick() + microseconds(10));
        return;
    }
    if (timingStage == TimingStage::CompletionSendDone) {
        panic_if(submitCompletion(pvrdma::CompletionOpcode::Receive,
                                  pvrdma::CompletionStatus::Success,
                                  0xc0dec0dec0dec0de, 64,
                                  0x123456) !=
                     pvrdma::CompletionSubmitResult::Queued,
                 "PVRDMA checkpoint completion was not queued");
        timingStage = TimingStage::CompletionDone;
        schedule(testEvent, curTick() + microseconds(10));
        return;
    }
    panic_if(timingStage != TimingStage::CompletionDone ||
                 rdma->completionBusy(),
             "Invalid PVRDMA completion checkpoint stage");
    const auto cq = read<pvrdma::Ring>(
        CqLeafAddress + offsetof(pvrdma::RingState, rx));
    panic_if(letoh(cq.producerTail) != 1,
             "PVRDMA completion checkpoint missed publication");
    inform("PVRDMA nonempty completion checkpoint ready");
    exitSimLoop("PVRDMA completion checkpoint save ready");
}

void
PvrdmaTester::testCheckpointCompletionRestore()
{
    panic_if(!system->isAtomicMode(),
             "PVRDMA completion checkpoint restore requires atomic mode");
    const std::string prefix = "system.rdma.queues.";
    const auto cqe = read<pvrdma::CompletionQueueElement>(
        CqLeafAddress + pvrdma::PageSize);
    const auto cq = read<pvrdma::Ring>(
        CqLeafAddress + offsetof(pvrdma::RingState, rx));
    panic_if(letoh(cqe.workRequestId) != 0xc0dec0dec0dec0de ||
                 letoh(cqe.opcode) != 128 || letoh(cqe.status) != 0 ||
                 letoh(cqe.byteLength) != 64 ||
                 letoh(cqe.sourceQp) != 0x123456 ||
                 letoh(cq.producerTail) != 1 ||
                 statValue(prefix + "cqOutstanding") != 1 ||
                 statValue(prefix + "cqOutstandingAtReset") != 1,
             "PVRDMA completion checkpoint restore duplicated/lost data");
    write(RegisterBarAddress + pvrdma::RegControl,
          htole(static_cast<uint32_t>(pvrdma::DeviceControl::Reset)),
          MmioFlags);
    panic_if(statValue(prefix + "cqResetDiscarded") != 1 ||
                 statValue(prefix + "conservationViolations") != 0,
             "PVRDMA restored completion reset conservation failed");
    inform("PVRDMA nonempty completion checkpoint restored");
    exitSimLoop("PVRDMA completion checkpoint restored");
}

void
PvrdmaTester::testCheckpointObservationSave()
{
    panic_if(!system->isAtomicMode(),
             "PVRDMA observation checkpoint setup requires atomic mode");
    if (timingStage == TimingStage::Configure) {
        configurePci();
        configureDsr();
        testCapabilities();
        write(RegisterBarAddress + pvrdma::RegControl,
              htole(static_cast<uint32_t>(
                  pvrdma::DeviceControl::Activate)), MmioFlags);
        createUserParentAtomic();
        createQueuePairAtomic(1);
        moveQueuePairToRtsAtomic();
        postObservedRings(0, 7);
        ringDoorbell(pvrdma::RqDoorbellAction);
        ringDoorbell(pvrdma::CqArmAnyAction, 1, true);
        timingStage = TimingStage::CheckpointObservationReady;
        schedule(testEvent, curTick() + microseconds(10));
        return;
    }
    panic_if(timingStage != TimingStage::CheckpointObservationReady,
             "Invalid PVRDMA observation checkpoint stage");
    const std::string prefix = "system.rdma.queues.";
    panic_if(statValue(prefix + "sqOutstanding") != 0 ||
                 statValue(prefix + "rqAvailable") != 7,
             "PVRDMA checkpoint missed queue observations");
    pvrdma::Ring cq_ring{};
    cq_ring.producerTail = htole(uint32_t{3});
    write(CqLeafAddress + offsetof(pvrdma::RingState, rx), cq_ring);
    rdma->completionQueues.entries[1].producerTail = 3;
    rdma->refreshQueueGauges();
    rdma->queueStatsReset();
    inform("PVRDMA nonempty queue observation checkpoint ready");
    exitSimLoop("PVRDMA observation checkpoint save ready");
}

void
PvrdmaTester::testCheckpointObservationRestore()
{
    panic_if(!system->isAtomicMode(),
             "PVRDMA observation checkpoint restore requires atomic mode");
    const std::string prefix = "system.rdma.queues.";
    panic_if(statValue(prefix + "sqOutstanding") != 0 ||
                 statValue(prefix + "rqAvailable") != 7 ||
                 statValue(prefix + "cqOutstanding") != 3 ||
                 statValue(prefix + "sqOutstandingAtReset") != 0 ||
                 statValue(prefix + "rqAvailableAtReset") != 7 ||
                 statValue(prefix + "cqOutstandingAtReset") != 3,
             "PVRDMA restored queue baselines were incorrect");
    destroyQp();
    panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                            MmioFlags) != 0 ||
                 statValue(prefix + "sqOutstanding") != 0 ||
                 statValue(prefix + "rqAvailable") != 0 ||
                 statValue(prefix + "sqResetDiscarded") != 0 ||
                 statValue(prefix + "rqResetDiscarded") != 7 ||
                 statValue(prefix + "cqOutstanding") != 3 ||
                 statValue(prefix + "conservationViolations") != 0,
             "Restored nonempty PVRDMA QP destroy accounting failed");
    destroyCq();
    panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                            MmioFlags) != 0 ||
                 statValue(prefix + "cqOutstanding") != 0 ||
                 statValue(prefix + "cqResetDiscarded") != 3 ||
                 statValue(prefix + "conservationViolations") != 0,
             "Restored nonempty PVRDMA CQ destroy accounting failed");
    inform("PVRDMA nonempty queue observation checkpoint restored");
    exitSimLoop("PVRDMA observation checkpoint restored");
}

void
PvrdmaTester::postPciInt(int line)
{
    panic_if(testMode.find("pci-shared-intx") != 0,
             "Unexpected PCI interrupt in PVRDMA tester");
    ++pciPosts;
    pciAsserted.insert(line);
}

void
PvrdmaTester::clearPciInt(int line)
{
    panic_if(testMode.find("pci-shared-intx") != 0,
             "Unexpected PCI interrupt clear in PVRDMA tester");
    ++pciClears;
    pciAsserted.erase(line);
}

void
PvrdmaTester::serialize(CheckpointOut &cp) const
{
    Platform::serialize(cp);
    if (testMode.find("pci-shared-intx") != 0)
        return;
    SERIALIZE_SCALAR(pciPosts);
    SERIALIZE_SCALAR(pciClears);
    const bool asserted = pciAsserted.count(102);
    SERIALIZE_SCALAR(asserted);
}

void
PvrdmaTester::unserialize(CheckpointIn &cp)
{
    Platform::unserialize(cp);
    if (testMode.find("pci-shared-intx") != 0)
        return;
    UNSERIALIZE_SCALAR(pciPosts);
    UNSERIALIZE_SCALAR(pciClears);
    bool asserted;
    UNSERIALIZE_SCALAR(asserted);
    if (asserted)
        pciAsserted.insert(102);
}

void
PvrdmaTester::runPciPair()
{
    // Match the VExpress ECAM/memory translation. Nonzero DMA base also
    // proves that guest bus DMA addresses are translated exactly once.
    constexpr Addr Config = 0x30000000 + (2 << 3) * 4096;
    constexpr Addr RegBus = 0x10004000;
    constexpr Addr Reg = 0x40000000 + RegBus;
    constexpr Addr Nic = 0x40000000 + 0x12000000;
    constexpr Addr Dma = 0x80000000;
    const auto later = [this] {
        schedule(testEvent, curTick() + microseconds(100));
    };
    const auto query = [this] {
        pvrdma::CommandRequest request{};
        request.header.command = htole(static_cast<uint32_t>(
            pvrdma::Command::QueryPort));
        request.queryPort.portNumber = 1;
        write(Dma + CommandAddress, request);
        write(Reg + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
    };
    if (testMode == "pci-shared-intx-restore" && publicStage == 0)
        publicStage = 2;
    switch (publicStage++) {
      case 0: {
        panic_if(letoh(read<uint32_t>(Config, MmioFlags)) != 0x10758086 ||
                     letoh(read<uint32_t>(Config + 4096, MmioFlags)) !=
                         0x082015ad ||
                     letoh(read<uint32_t>(Config + 8192, MmioFlags)) !=
                         0xffffffff ||
                     !(read<uint8_t>(Config + PCI_HEADER_TYPE, MmioFlags) &
                       0x80),
                 "PVRDMA multifunction ECAM decode mismatch");
        // Probe all PVRDMA BAR masks, then assign non-overlapping bus BARs.
        const std::array<uint32_t, 3> masks = {
            0xffffc000, 0xffffff00, 0xffe00000};
        const std::array<uint32_t, 3> bars = {
            0x10000000, RegBus, 0x10200000};
        for (unsigned i = 0; i < masks.size(); ++i) {
            const Addr addr = Config + 4096 + PCI0_BASE_ADDR0 + i * 4;
            write(addr, htole(uint32_t{0xffffffff}), MmioFlags);
            panic_if(letoh(read<uint32_t>(addr, MmioFlags)) != masks[i],
                     "PVRDMA BAR%u probe mismatch", i);
            write(addr, htole(bars[i]), MmioFlags);
        }
        write(Config + PCI0_BASE_ADDR0, htole(uint32_t{0x12000000}),
              MmioFlags);
        const auto enable = htole(static_cast<uint16_t>(
            PCI_CMD_MSE | PCI_CMD_BME));
        write(Config + PCI_COMMAND, enable, MmioFlags);
        write(Config + 4096 + PCI_COMMAND, enable, MmioFlags);
        panic_if(letoh(read<uint32_t>(Reg + pvrdma::RegVersion,
                                      MmioFlags)) != pvrdma::Version,
                 "PVRDMA translated BAR access failed");
        pvrdma::DeviceSharedRegion dsr{};
        dsr.driverVersion = htole(pvrdma::Version);
        dsr.commandSlotDma = htole(uint64_t{CommandAddress});
        dsr.responseSlotDma = htole(uint64_t{ResponseAddress});
        dsr.asyncRingPages.numPages = htole(pvrdma::NumRingPages);
        dsr.asyncRingPages.pageDirectoryDma = htole(uint64_t{0x4000});
        dsr.completionRingPages.numPages = htole(pvrdma::NumRingPages);
        dsr.completionRingPages.pageDirectoryDma = htole(uint64_t{0x5000});
        write(Dma + DsrAddress, dsr);
        write(Reg + pvrdma::RegDsrLow,
              htole(static_cast<uint32_t>(DsrAddress)), MmioFlags);
        write(Reg + pvrdma::RegDsrHigh, uint32_t{0}, MmioFlags);
        later();
        return;
      }
      case 1: {
        const auto caps = read<pvrdma::DeviceCaps>(
            Dma + DsrAddress + offsetof(pvrdma::DeviceSharedRegion, caps));
        panic_if(caps.mode != static_cast<uint8_t>(pvrdma::DeviceMode::Roce),
                 "PVRDMA translated DSR DMA visibility failed");
        write(Reg + pvrdma::RegControl, htole(static_cast<uint32_t>(
            pvrdma::DeviceControl::Activate)), MmioFlags);
        write(Reg + pvrdma::RegInterruptMask, uint32_t{0}, MmioFlags);
        // E1000 function0 posts first; PVRDMA function1 follows via real DMA.
        write(Nic + 0xd0, htole(uint32_t{1}), MmioFlags); // IMS: TXDW
        write(Nic + 0xc8, htole(uint32_t{1}), MmioFlags); // ICS
        panic_if(!pciAsserted.count(102), "E1000 INTx did not assert");
        query();
        later();
        return;
      }
      case 2: {
        const auto response = read<pvrdma::CommandResponse>(
            Dma + ResponseAddress);
        panic_if(response.header.error ||
                     letoh(response.header.acknowledgement) !=
                         pvrdma::responseCommand(pvrdma::Command::QueryPort),
                 "PVRDMA translated response DMA failed");
        if (testMode == "pci-shared-intx-save") {
            exitSimLoop("PVRDMA PCI shared INTx checkpoint ready");
            return;
        }
        // Clear the E1000 while PVRDMA still owns the same line.
        read<uint32_t>(Nic + 0xc0, MmioFlags); // ICR read acknowledges E1000
        panic_if(!pciAsserted.count(102) || pciClears,
                 "E1000 cleared another function's shared INTx");
        const auto cause = letoh(read<uint32_t>(
            Reg + pvrdma::RegInterruptCause, MmioFlags));
        panic_if(!(cause & pvrdma::InterruptCauseResponse) ||
                     !pciAsserted.empty() || pciPosts != 1 || pciClears != 1,
                 "PVRDMA final shared INTx clear mismatch");
        query();
        later();
        return;
      }
      case 3:
        panic_if(!pciAsserted.count(102), "PVRDMA INTx did not assert");
        write(Nic + 0xc8, htole(uint32_t{1}), MmioFlags);
        // IMS rechecks and reposts the SAME source; it must not refcount it.
        write(Nic + 0xd0, htole(uint32_t{1}), MmioFlags);
        read<uint32_t>(Reg + pvrdma::RegInterruptCause, MmioFlags);
        panic_if(!pciAsserted.count(102) || pciClears != 1,
                 "PVRDMA cleared another function's shared INTx");
        read<uint32_t>(Nic + 0xc0, MmioFlags);
        panic_if(!pciAsserted.empty() || pciPosts != 2 || pciClears != 2,
                 "E1000 final shared INTx clear/repost mismatch");
        inform("PVRDMA_PCI_SHARED_INTX_OK functions=0,1 ecam=1 "
               "bar_translation=1 dma_translation=1 both_clear_orders=1 "
               "repeated_source_post=1 guest_irq_delivery_proof=0");
        exitSimLoop("PVRDMA PCI shared INTx test passed");
        return;
      default:
        panic("Invalid PVRDMA PCI pair stage");
    }
}

void
PvrdmaTester::checkPublicPayloadAccess(Addr addr, size_t size) const
{
    if ((testMode == "public-pair" || testMode == "timing-public-pair") &&
        publicStage >= 11 && publicStage <= 13) {
        const Addr payload = MrLeafAddress + 0x1000000;
        panic_if(addr < payload + pvrdma::PageSize && addr + size > payload,
                 "Public pair tester touched receiver payload during transfer");
    }
}

// Public PCI/DSR/WQE path only: no access to a Pvrdma object's state.
// This is a device functional proof; no Linux guest or CPU is simulated.
void
PvrdmaTester::runPublicPair()
{
    constexpr Addr PeerOffset = 0x1000000;
    constexpr uint32_t Length = 1537;
    constexpr unsigned Rounds = 18; // Wrap both ring slot and phase bits.
    const Addr offset = publicEndpoint ? PeerOffset : 0;
    const Addr bar = publicEndpoint ? PeerRegisterBarAddress :
                                     RegisterBarAddress;
    const Addr uar = publicEndpoint ? PeerUarBarAddress : UarBarAddress;
    const auto gid = [](unsigned endpoint) {
        pvrdma::rocev2::Gid result{};
        result[0] = 0xfd;
        result[15] = endpoint + 1;
        return result;
    };
    const auto later = [this] {
        schedule(testEvent, curTick() + microseconds(100));
    };
    if (publicStage < 11) {
        panic_if(publicStage && letoh(read<uint32_t>(
                     bar + pvrdma::RegError, MmioFlags)),
                 "Public pair endpoint %u stage %u device error",
                 publicEndpoint, publicStage);
        if (publicAwaitResponse) {
            const auto response = read<pvrdma::CommandResponse>(
                ResponseAddress + offset);
            panic_if(response.header.error ||
                         letoh(response.header.response) != publicStage ||
                         letoh(response.header.acknowledgement) !=
                             pvrdma::responseCommand(publicCommand),
                     "Public pair endpoint %u command %u failed at stage %u",
                     publicEndpoint, static_cast<unsigned>(publicCommand),
                     publicStage);
            // Each endpoint is a fresh device; public handles/keys are 1.
            if (publicCommand == pvrdma::Command::CreateQp)
                panic_if(letoh(response.createQpV2.qpn) != 1 ||
                             letoh(response.createQpV2.qpHandle) != 1,
                         "Public pair unexpected QPN/handle");
            if (publicCommand == pvrdma::Command::CreateMr)
                panic_if(letoh(response.createMr.lkey) != 1,
                         "Public pair unexpected lkey");
            publicAwaitResponse = false;
        }
        pvrdma::CommandRequest request{};
        switch (publicStage) {
          case 0: {
            const Addr config = publicEndpoint ? PeerPciConfigAddress :
                                                PciConfigAddress;
            write(config + PCI0_BASE_ADDR0, htole(static_cast<uint32_t>(
                publicEndpoint ? PeerMsixBarAddress : MsixBarAddress)),
                MmioFlags);
            write(config + PCI0_BASE_ADDR1,
                  htole(static_cast<uint32_t>(bar)), MmioFlags);
            write(config + PCI0_BASE_ADDR2,
                  htole(static_cast<uint32_t>(uar)), MmioFlags);
            write(config + PCI_COMMAND,
                  htole(static_cast<uint16_t>(PCI_CMD_MSE | PCI_CMD_BME)),
                  MmioFlags);
            pvrdma::DeviceSharedRegion dsr{};
            dsr.driverVersion = htole(pvrdma::Version);
            dsr.commandSlotDma = htole(uint64_t{CommandAddress + offset});
            dsr.responseSlotDma = htole(uint64_t{ResponseAddress + offset});
            dsr.asyncRingPages.numPages = htole(pvrdma::NumRingPages);
            dsr.asyncRingPages.pageDirectoryDma = htole(uint64_t{0x4000 + offset});
            dsr.completionRingPages.numPages = htole(pvrdma::NumRingPages);
            dsr.completionRingPages.pageDirectoryDma = htole(uint64_t{0x5000 + offset});
            write(DsrAddress + offset, dsr);
            write(bar + pvrdma::RegDsrLow,
                  htole(static_cast<uint32_t>(DsrAddress + offset)), MmioFlags);
            write(bar + pvrdma::RegDsrHigh, uint32_t{0}, MmioFlags);
            ++publicStage;
            later();
            return;
          }
          case 1:
            write(bar + pvrdma::RegControl,
                  htole(static_cast<uint32_t>(pvrdma::DeviceControl::Activate)),
                  MmioFlags);
            publicCommand = pvrdma::Command::CreateUc;
            request.createUc.pfn64 = htole(uint64_t{uar / pvrdma::UarPageSize + 1});
            break;
          case 2:
            publicCommand = pvrdma::Command::CreatePd;
            request.createPd.contextHandle = htole(uint32_t{1});
            break;
          case 3:
            prepareQueuePages(CqDirectoryAddress + offset,
                              CqTableAddress + offset, CqLeafAddress + offset, 2);
            publicCommand = pvrdma::Command::CreateCq;
            request.createCq.pageDirectoryDma = htole(uint64_t{CqDirectoryAddress + offset});
            request.createCq.contextHandle = htole(uint32_t{1});
            request.createCq.cqe = htole(uint32_t{8});
            request.createCq.numChunks = htole(uint32_t{2});
            break;
          case 4:
            prepareQueuePages(QpDirectoryAddress + offset,
                              QpTableAddress + offset, QpLeafAddress + offset, 3);
            publicCommand = pvrdma::Command::CreateQp;
            request.createQp.pageDirectoryDma = htole(uint64_t{QpDirectoryAddress + offset});
            request.createQp.pdHandle = htole(uint32_t{1});
            request.createQp.sendCqHandle = request.createQp.recvCqHandle = htole(uint32_t{1});
            request.createQp.maxSendWr = request.createQp.maxRecvWr = htole(uint32_t{8});
            request.createQp.maxSendSge = request.createQp.maxRecvSge = htole(uint32_t{1});
            request.createQp.accessFlags = htole(pvrdma::AccessLocalWrite);
            request.createQp.totalChunks = htole(uint16_t{3});
            request.createQp.sendChunks = htole(uint16_t{1});
            request.createQp.qpType = static_cast<uint8_t>(pvrdma::QpType::Rc);
            break;
          case 5:
            prepareQueuePages(MrDirectoryAddress + offset,
                              MrTableAddress + offset, MrLeafAddress + offset, 1);
            publicCommand = pvrdma::Command::CreateMr;
            request.createMr.start = htole(uint64_t{MrLeafAddress + offset});
            request.createMr.length = htole(uint64_t{pvrdma::PageSize});
            request.createMr.pageDirectoryDma = htole(uint64_t{MrDirectoryAddress + offset});
            request.createMr.pdHandle = htole(uint32_t{1});
            request.createMr.accessFlags = htole(pvrdma::AccessLocalWrite);
            request.createMr.numChunks = htole(uint32_t{1});
            break;
          case 6: {
            publicCommand = pvrdma::Command::CreateBind;
            request.createBind.mtu = htole(pvrdma::GidBindMtu);
            request.createBind.gidType = pvrdma::GidTypeRoceV2;
            const auto local = gid(publicEndpoint);
            std::copy(local.begin(), local.end(), request.createBind.newGid);
            break;
          }
          case 7:
          case 8:
          case 9: {
            publicCommand = pvrdma::Command::ModifyQp;
            request.modifyQp.qpHandle = htole(uint32_t{1});
            auto &attrs = request.modifyQp.attributes;
            uint32_t mask = pvrdma::QpAttrState;
            if (publicStage == 7) {
                attrs.qpState = pvrdma::QpState::Init;
                attrs.qpAccessFlags = htole(pvrdma::AccessLocalWrite);
                attrs.portNumber = 1;
                mask |= pvrdma::QpAttrAccessFlags | pvrdma::QpAttrPkeyIndex |
                        pvrdma::QpAttrPort;
            } else if (publicStage == 8) {
                attrs.qpState = pvrdma::QpState::ReadyToReceive;
                attrs.pathMtu = pvrdma::Mtu::Mtu4096;
                attrs.destinationQpNumber = htole(uint32_t{1});
                attrs.receivePsn = htole(uint32_t{publicEndpoint ? 0x100U : 0x200U});
                attrs.maxDestinationReadAtomic = 1;
                attrs.minRnrTimer = 12;
                attrs.addressHandle.portNumber = 1;
                attrs.addressHandle.globalRoute.hopLimit = TestHopLimit;
                const auto remote = gid(1 - publicEndpoint);
                std::copy(remote.begin(), remote.end(),
                          attrs.addressHandle.globalRoute.destinationGid.raw);
                attrs.addressHandle.destinationMac[0] = 2;
                attrs.addressHandle.destinationMac[5] = publicEndpoint ? 1 : 2;
                mask |= pvrdma::QpAttrAddressVector | pvrdma::QpAttrPathMtu |
                        pvrdma::QpAttrReceivePsn | pvrdma::QpAttrMaxDestReadAtomic |
                        pvrdma::QpAttrMinRnrTimer | pvrdma::QpAttrDestinationQpn;
            } else {
                attrs.qpState = pvrdma::QpState::ReadyToSend;
                attrs.timeout = 14;
                attrs.retryCount = 6;
                attrs.rnrRetry = 7;
                attrs.sendPsn = htole(uint32_t{publicEndpoint ? 0x200U : 0x100U});
                attrs.maxReadAtomic = 1;
                mask |= pvrdma::QpAttrTimeout | pvrdma::QpAttrRetryCount |
                        pvrdma::QpAttrRnrRetry | pvrdma::QpAttrSendPsn |
                        pvrdma::QpAttrMaxQpReadAtomic;
            }
            attrs.qpState = static_cast<pvrdma::QpState>(htole(static_cast<uint32_t>(attrs.qpState)));
            attrs.pathMtu = static_cast<pvrdma::Mtu>(htole(static_cast<uint32_t>(attrs.pathMtu)));
            request.modifyQp.attributeMask = htole(mask);
            break;
          }
          case 10:
            if (!publicEndpoint) {
                publicEndpoint = 1;
                publicStage = 0;
            } else {
                // Payload initialization ends before the no-touch interval.
                std::array<uint8_t, Length> payload{};
                for (size_t i = 0; i < payload.size(); ++i)
                    payload[i] = i ^ 0x5a;
                write(MrLeafAddress, payload);
                write(MrLeafAddress + PeerOffset, std::array<uint8_t, Length>{});
                publicStage = 11;
            }
            later();
            return;
        }
        request.header.command = htole(static_cast<uint32_t>(publicCommand));
        request.header.response = htole(uint64_t{publicStage + 1});
        write(CommandAddress + offset, request);
        write(ResponseAddress + offset, pvrdma::CommandResponse{});
        write(bar + pvrdma::RegRequest, uint32_t{0}, MmioFlags);
        publicAwaitResponse = publicCommand != pvrdma::Command::CreateBind;
        ++publicStage;
        later();
        return;
    }
    if (publicStage == 11) {
        const uint32_t slot = publicRound & 7;
        pvrdma::ReceiveWqeHeader receive{};
        // Slot zero is reused every round; cookie is a local generation.
        receive.workRequestId = htole(uint64_t{0x90000000 + publicRound});
        receive.numSge = htole(uint32_t{1});
        pvrdma::Sge receive_sge{htole(uint64_t{MrLeafAddress + PeerOffset}),
                               htole(Length), htole(uint32_t{1})};
        std::array<uint8_t, pvrdma::RqStride> rq{};
        std::memcpy(rq.data(), &receive, sizeof(receive));
        std::memcpy(rq.data() + sizeof(receive), &receive_sge, sizeof(receive_sge));
        write(QpLeafAddress + PeerOffset + 2 * pvrdma::PageSize + slot * pvrdma::RqStride, rq);
        write(QpLeafAddress + PeerOffset + offsetof(pvrdma::RingState, rx) +
                  offsetof(pvrdma::Ring, producerTail), htole((publicRound + 1) & 15));
        write(PeerUarBarAddress + pvrdma::UarPageSize,
              htole(pvrdma::RqDoorbellAction | 1), MmioFlags);
        publicStage = 12;
        later();
        return;
    }
    if (publicStage == 12) {
        pvrdma::SendWqeHeader send{};
        send.workRequestId = htole(uint64_t{0x10000000 + publicRound});
        send.numSge = htole(uint32_t{1});
        send.opcode = htole(static_cast<uint32_t>(pvrdma::WorkRequestOpcode::Send));
        send.sendFlags = htole(pvrdma::SendSignaled);
        pvrdma::Sge sge{htole(uint64_t{MrLeafAddress}), htole(Length), htole(uint32_t{1})};
        std::array<uint8_t, pvrdma::SqStride> sq{};
        std::memcpy(sq.data(), &send, sizeof(send));
        std::memcpy(sq.data() + sizeof(send), &sge, sizeof(sge));
        write(QpLeafAddress + pvrdma::PageSize + (publicRound & 7) * pvrdma::SqStride, sq);
        write(QpLeafAddress + offsetof(pvrdma::RingState, tx) +
                  offsetof(pvrdma::Ring, producerTail), htole((publicRound + 1) & 15));
        write(UarBarAddress + pvrdma::UarPageSize,
              htole(pvrdma::SqDoorbellAction | 1), MmioFlags);
        busyPolls = 0;
        publicStage = 13;
        later();
        return;
    }
    if (publicStage == 13) {
        const uint32_t expected = (publicRound + 1) & 15;
        for (unsigned endpoint = 0; endpoint < 2; ++endpoint) {
            const Addr base = endpoint ? PeerOffset : 0;
            const auto cq = read<pvrdma::Ring>(CqLeafAddress + base + offsetof(pvrdma::RingState, rx));
            if (letoh(cq.producerTail) != expected) {
                panic_if(++busyPolls > 1000, "Public pair completion timeout round %u", publicRound);
                later();
                return;
            }
            const auto cqe = read<pvrdma::CompletionQueueElement>(
                CqLeafAddress + base + pvrdma::PageSize + (publicRound & 7) * pvrdma::CqeSize);
            panic_if(letoh(cqe.workRequestId) != (endpoint ? 0x90000000U : 0x10000000U) + publicRound ||
                         letoh(cqe.status) ||
                         letoh(cqe.opcode) != (endpoint ? 128 : 0) ||
                         (endpoint && (letoh(cqe.byteLength) != Length || letoh(cqe.sourceQp) != 1)),
                     "Public pair CQE mismatch endpoint %u round %u", endpoint, publicRound);
        }
        // Reclaim metadata only. No receiver CPU payload access or validation DMA.
        for (unsigned endpoint = 0; endpoint < 2; ++endpoint) {
            const Addr base = endpoint ? PeerOffset : 0;
            write(CqLeafAddress + base + offsetof(pvrdma::RingState, rx) +
                      offsetof(pvrdma::Ring, consumerHead), htole(expected));
            write((endpoint ? PeerUarBarAddress : UarBarAddress) + pvrdma::UarPageSize + pvrdma::CqDoorbellOffset,
                  htole(pvrdma::CqPollAction | 1), MmioFlags);
        }
        publicStage = ++publicRound == Rounds ? 14 : 11;
        later();
        return;
    }
    // Both endpoints completed and CQ reclaim has quiesced before payload verification.
    const auto payload = read<std::array<uint8_t, Length>>(MrLeafAddress + PeerOffset);
    for (size_t i = 0; i < payload.size(); ++i)
        panic_if(payload[i] != static_cast<uint8_t>(i ^ 0x5a),
                 "Public pair quiescent payload mismatch at %u", i);
    panic_if(publicPayloadBytes != Rounds * Length,
             "Public pair payload DMA bytes mismatch: %llu", publicPayloadBytes);
    inform("PVRDMA_PUBLIC_PAIR rounds=%u recv_cqes=%u send_cqes=%u "
           "payload_dma_bytes=%llu receiver_payload_dma_reads=0 "
           "tester_payload_accesses_during_transfer=0 buffer_reuse=1 "
           "public_commands_only=1 device_functional_only=1", Rounds, Rounds,
           Rounds, publicPayloadBytes);
    exitSimLoop("PVRDMA public pair test passed");
}

void
PvrdmaTester::setupPairEndpoint(
    Pvrdma &device, Addr qp_page, Addr cq_page, Addr mr_page,
    const pvrdma::rocev2::MacAddress &remote_mac,
    uint32_t send_psn, uint32_t receive_psn)
{
    device.controlState = pvrdma::ControlState::Active;
    device.regs.error = 0;
    device.objects.contextUar[1] = 1;
    device.objects.contextPdChildren[1] = 1;
    device.objects.contextCqChildren[1] = 1;
    device.objects.pdAllocated[1] = 1;
    device.objects.pdParent[1] = 1;
    device.objects.pdChildren[1] = 2;

    auto &cq = device.completionQueues.entries[1];
    cq.valid = true;
    cq.cqHandle = 1;
    cq.contextHandle = 1;
    cq.uar = 1;
    cq.cqe = 8;
    cq.qpReferences = 2;
    cq.pages = {cq_page, cq_page + 0x10000};

    auto &qp = device.queuePairs.entries[1];
    qp.valid = true;
    qp.qpHandle = qp.qpn = 1;
    qp.pdHandle = qp.sendCqHandle = qp.recvCqHandle = 1;
    qp.contextHandle = qp.uar = 1;
    qp.sendChunks = qp.recvChunks = 1;
    qp.totalChunks = 3;
    qp.state = pvrdma::QpState::ReadyToSend;
    qp.capabilities.maxSendWr = qp.capabilities.maxRecvWr = 8;
    qp.capabilities.maxSendSge = qp.capabilities.maxRecvSge = 1;
    qp.attributes.qpState = qp.attributes.currentQpState = qp.state;
    qp.attributes.pathMtu = pvrdma::Mtu::Mtu4096;
    qp.attributes.pathMigrationState = pvrdma::MigrationState::Migrated;
    qp.attributes.destinationQpNumber = 1;
    qp.attributes.qpAccessFlags = pvrdma::AccessLocalWrite;
    qp.attributes.sendPsn = send_psn;
    qp.attributes.receivePsn = receive_psn;
    qp.attributes.portNumber = 1;
    qp.attributes.addressHandle.portNumber = 1;
    qp.attributes.addressHandle.globalRoute.trafficClass = TestTrafficClass;
    qp.attributes.addressHandle.globalRoute.flowLabel = TestFlowLabel;
    qp.attributes.addressHandle.globalRoute.hopLimit = 0;
    qp.attributes.capabilities = qp.capabilities;
    std::copy(remote_mac.begin(), remote_mac.end(),
              qp.attributes.addressHandle.destinationMac);
    qp.pages = {qp_page, qp_page + 0x10000, qp_page + 0x20000};

    auto &mr = device.memoryRegions.entries[1];
    mr.valid = true;
    mr.mrHandle = mr.lkey = mr.rkey = 1;
    mr.pdHandle = 1;
    mr.accessFlags = pvrdma::AccessLocalWrite;
    mr.start = mr_page;
    mr.length = 64 * pvrdma::PageSize;
    mr.end = mr.start + mr.length;
    for (uint32_t i = 0; i < 64; ++i)
        mr.pages.push_back(mr_page + uint64_t{i} * pvrdma::PageSize);
    device.queueStatsReset();
    payloadWriteBase[&device] = device.dmaStats.payloadDmaWrites.value();
}

uint64_t
PvrdmaTester::receivePayloadDmas(const Pvrdma &device) const
{
    const auto base = payloadWriteBase.find(&device);
    return device.dmaStats.payloadDmaWrites.value() -
        (base == payloadWriteBase.end() ? 0 : base->second);
}

void
PvrdmaTester::setupPair()
{
    configurePci();
    write(PeerPciConfigAddress + PCI0_BASE_ADDR0,
          htole(static_cast<uint32_t>(PeerMsixBarAddress)), MmioFlags);
    write(PeerPciConfigAddress + PCI0_BASE_ADDR1,
          htole(static_cast<uint32_t>(PeerRegisterBarAddress)), MmioFlags);
    write(PeerPciConfigAddress + PCI0_BASE_ADDR2,
          htole(static_cast<uint32_t>(PeerUarBarAddress)), MmioFlags);
    write(PeerPciConfigAddress + PCI_COMMAND,
          htole(static_cast<uint16_t>(PCI_CMD_MSE | PCI_CMD_BME)), MmioFlags);

    const pvrdma::rocev2::MacAddress sender_mac =
        {0x02, 0, 0, 0, 0, 1};
    const pvrdma::rocev2::MacAddress receiver_mac =
        {0x02, 0, 0, 0, 0, 2};
    setupPairEndpoint(*rdma, PairSenderQp, PairSenderCq,
                      PairSenderPayload, receiver_mac, 0x100, 0x200);
    setupPairEndpoint(*peerRdma, PairReceiverQp, PairReceiverCq,
                      PairReceiverPayload, sender_mac, 0x200, 0x100);

    write(RegisterBarAddress + pvrdma::RegMacLow,
          htole(uint32_t{0x44332211}), MmioFlags);
    write(RegisterBarAddress + pvrdma::RegMacHigh,
          htole(uint32_t{0x6655}), MmioFlags);
    panic_if(letoh(read<uint32_t>(RegisterBarAddress + pvrdma::RegMacLow,
                                  MmioFlags)) != 0x44332211 ||
                 letoh(read<uint32_t>(RegisterBarAddress + pvrdma::RegMacHigh,
                                      MmioFlags)) != 0x6655,
             "PVRDMA idle MAC writes did not take effect");
    write(RegisterBarAddress + pvrdma::RegMacLow,
          htole(uint32_t{0x00000002}), MmioFlags);
    write(RegisterBarAddress + pvrdma::RegMacHigh,
          htole(uint32_t{0x0100}), MmioFlags);

    std::array<uint8_t, 512> payload{};
    for (size_t i = 0; i < payload.size(); ++i)
        payload[i] = i ^ 0x5a;
    write(PairSenderPayload, payload);
    write(PairReceiverPayload, std::array<uint8_t, 512>{});

    for (uint32_t i = 0; i < 8; ++i) {
        pvrdma::SendWqeHeader send{};
        send.workRequestId = htole(uint64_t{0x1000 + i});
        send.numSge = htole(uint32_t{1});
        send.opcode = htole(static_cast<uint32_t>(
            pvrdma::WorkRequestOpcode::Send));
        send.sendFlags = htole(i == 1 ? 0U : pvrdma::SendSignaled);
        pvrdma::Sge send_sge{
            htole(static_cast<uint64_t>(PairSenderPayload + 64 * i)),
            htole(i == 2 ? 0U : i == 5 ? Mtu + 1 : 64U),
            htole(uint32_t{1})};
        std::array<uint8_t, pvrdma::SqStride> send_slot{};
        std::memcpy(send_slot.data(), &send, sizeof(send));
        std::memcpy(send_slot.data() + sizeof(send), &send_sge,
                    sizeof(send_sge));
        write(PairSenderSq + i * pvrdma::SqStride, send_slot);

        if (i >= 4)
            continue;
        pvrdma::ReceiveWqeHeader receive{};
        receive.workRequestId = htole(uint64_t{0x2000 + i});
        receive.numSge = htole(uint32_t{1});
        pvrdma::Sge receive_sge{
            htole(static_cast<uint64_t>(PairReceiverPayload + 64 * i)),
            htole(i == 3 ? 32U : 64U), htole(uint32_t{1})};
        std::array<uint8_t, pvrdma::RqStride> receive_slot{};
        std::memcpy(receive_slot.data(), &receive, sizeof(receive));
        std::memcpy(receive_slot.data() + sizeof(receive), &receive_sge,
                    sizeof(receive_sge));
        write(PairReceiverRq + i * pvrdma::RqStride, receive_slot);
    }

    peerRdma->commandSlotAddress = CommandAddress;
    peerRdma->responseSlotAddress = ResponseAddress;
    peerRdma->commandSlotDmaAddress = peerRdma->pciToDma(CommandAddress);
    peerRdma->responseSlotDmaAddress = peerRdma->pciToDma(ResponseAddress);

    auto &receiver_qp = peerRdma->queuePairs.entries[1];
    receiver_qp.state = pvrdma::QpState::Init;
    receiver_qp.attributes = {};
    receiver_qp.attributes.qpState = receiver_qp.attributes.currentQpState =
        receiver_qp.state;
    receiver_qp.attributes.qpAccessFlags = pvrdma::AccessLocalWrite;
    receiver_qp.attributes.portNumber = 1;
    receiver_qp.attributes.capabilities = receiver_qp.capabilities;
    pvrdma::RingState receiver_rings{};
    receiver_rings.rx.producerTail = htole(uint32_t{3});
    write(PairReceiverQp, receiver_rings);
    write(PeerUarBarAddress + pvrdma::UarPageSize,
          htole(pvrdma::RqDoorbellAction | 1), MmioFlags);

    pvrdma::CommandRequest request{};
    request.header.response = htole(uint64_t{0x6060606060606060});
    request.header.command = htole(
        static_cast<uint32_t>(pvrdma::Command::ModifyQp));
    request.modifyQp.qpHandle = htole(uint32_t{1});
    request.modifyQp.attributeMask = htole(
        pvrdma::QpAttrState | pvrdma::QpAttrAddressVector |
        pvrdma::QpAttrPathMtu | pvrdma::QpAttrReceivePsn |
        pvrdma::QpAttrMaxDestReadAtomic | pvrdma::QpAttrMinRnrTimer |
        pvrdma::QpAttrDestinationQpn);
    auto &attrs = request.modifyQp.attributes;
    attrs.qpState = static_cast<pvrdma::QpState>(htole(
        static_cast<uint32_t>(pvrdma::QpState::ReadyToReceive)));
    attrs.pathMtu = static_cast<pvrdma::Mtu>(htole(
        static_cast<uint32_t>(pvrdma::Mtu::Mtu4096)));
    attrs.destinationQpNumber = htole(uint32_t{1});
    attrs.receivePsn = htole(uint32_t{0x100});
    attrs.maxDestinationReadAtomic = 1;
    attrs.minRnrTimer = 12;
    attrs.addressHandle.portNumber = 1;
    std::copy(sender_mac.begin(), sender_mac.end(),
              attrs.addressHandle.destinationMac);
    write(CommandAddress, request);
    write(ResponseAddress, pvrdma::CommandResponse{});
    write(PeerRegisterBarAddress + pvrdma::RegRequest,
          uint32_t{0}, MmioFlags);
    panic_if(read<uint32_t>(PeerRegisterBarAddress + pvrdma::RegError,
                            MmioFlags) != 0,
             "PVRDMA immediate INIT-to-RTR command was rejected");
}

void
PvrdmaTester::setupReliabilityPair()
{
    configurePci();
    write(PeerPciConfigAddress + PCI0_BASE_ADDR0,
          htole(static_cast<uint32_t>(PeerMsixBarAddress)), MmioFlags);
    write(PeerPciConfigAddress + PCI0_BASE_ADDR1,
          htole(static_cast<uint32_t>(PeerRegisterBarAddress)), MmioFlags);
    write(PeerPciConfigAddress + PCI0_BASE_ADDR2,
          htole(static_cast<uint32_t>(PeerUarBarAddress)), MmioFlags);
    write(PeerPciConfigAddress + PCI_COMMAND,
          htole(static_cast<uint16_t>(PCI_CMD_MSE | PCI_CMD_BME)), MmioFlags);

    const pvrdma::rocev2::MacAddress sender_mac =
        {0x02, 0, 0, 0, 0, 1};
    const pvrdma::rocev2::MacAddress receiver_mac =
        {0x02, 0, 0, 0, 0, 2};
    setupPairEndpoint(*rdma, PairSenderQp, PairSenderCq,
                      PairSenderPayload, receiver_mac, 0x100, 0x200);
    setupPairEndpoint(*peerRdma, PairReceiverQp, PairReceiverCq,
                      PairReceiverPayload, sender_mac, 0x200, 0x100);
    rdma->queuePairs.entries[1].attributes.timeout = 8;
    rdma->queuePairs.entries[1].attributes.retryCount = 2;
    rdma->queuePairs.entries[1].attributes.rnrRetry = 2;
    peerRdma->queuePairs.entries[1].attributes.minRnrTimer = 1;
}

void
PvrdmaTester::postReliabilityReceive(uint32_t length)
{
    auto &qp = peerRdma->queuePairs.entries[1];
    const uint32_t slot = qp.rqProducerTail & 7;
    pvrdma::ReceiveWqeHeader receive{};
    receive.workRequestId = htole(uint64_t{0x9000 + reliabilityCase});
    receive.numSge = htole(uint32_t{1});
    const pvrdma::Sge sge{htole(static_cast<uint64_t>(PairReceiverPayload)),
                          htole(length), htole(uint32_t{1})};
    std::array<uint8_t, pvrdma::RqStride> bytes{};
    std::memcpy(bytes.data(), &receive, sizeof(receive));
    std::memcpy(bytes.data() + sizeof(receive), &sge, sizeof(sge));
    write(PairReceiverRq + slot * pvrdma::RqStride, bytes);
    auto rings = read<pvrdma::RingState>(PairReceiverQp);
    rings.rx.producerTail = htole(pvrdma::ringAdvance(
        qp.rqProducerTail, qp.capabilities.maxRecvWr));
    write(PairReceiverQp, rings);
    write(PeerUarBarAddress + pvrdma::UarPageSize,
          htole(pvrdma::RqDoorbellAction | 1), MmioFlags);
}

void
PvrdmaTester::postReliabilitySend(uint32_t length)
{
    auto &qp = rdma->queuePairs.entries[1];
    const uint32_t slot = qp.sqProducerTail & 7;
    std::array<uint8_t, MaxCaseLength> payload{};
    for (size_t i = 0; i < length; ++i)
        payload[i] = static_cast<uint8_t>(i ^ reliabilityCase ^ 0x5a);
    write(PairSenderPayload, payload);
    pvrdma::SendWqeHeader send{};
    send.workRequestId = htole(uint64_t{0x8000 + reliabilityCase});
    send.numSge = htole(uint32_t{1});
    send.opcode = htole(static_cast<uint32_t>(
        pvrdma::WorkRequestOpcode::Send));
    send.sendFlags = htole(reliabilityCase == 6 ? 0U :
                           pvrdma::SendSignaled);
    const pvrdma::Sge sge{htole(static_cast<uint64_t>(PairSenderPayload)),
                          htole(length), htole(uint32_t{1})};
    std::array<uint8_t, pvrdma::SqStride> bytes{};
    std::memcpy(bytes.data(), &send, sizeof(send));
    std::memcpy(bytes.data() + sizeof(send), &sge, sizeof(sge));
    write(PairSenderSq + slot * pvrdma::SqStride, bytes);
    auto rings = read<pvrdma::RingState>(PairSenderQp);
    rings.tx.producerTail = htole(pvrdma::ringAdvance(
        qp.sqProducerTail, qp.capabilities.maxSendWr));
    write(PairSenderQp, rings);
    write(UarBarAddress + pvrdma::UarPageSize,
          htole(pvrdma::SqDoorbellAction | 1), MmioFlags);
}

void
PvrdmaTester::postReviewPair(uint32_t second_length, uint32_t second_lkey)
{
    const std::array<uint32_t, 2> lengths = {64, second_length};
    std::array<uint8_t, 3 * pvrdma::PageSize> payload{};
    for (size_t i = 0; i < payload.size(); ++i)
        payload[i] = static_cast<uint8_t>(i ^ 0x5a);
    write(PairSenderPayload, payload);
    write(PairReceiverPayload, decltype(payload){});

    for (uint32_t i = 0; i < lengths.size(); ++i) {
        pvrdma::SendWqeHeader send{};
        send.workRequestId = htole(uint64_t{0xc100 + i});
        send.numSge = htole(uint32_t{1});
        send.opcode = htole(static_cast<uint32_t>(
            pvrdma::WorkRequestOpcode::Send));
        send.sendFlags = htole(pvrdma::SendSignaled);
        const pvrdma::Sge send_sge{
            htole(static_cast<uint64_t>(PairSenderPayload +
                                        i * pvrdma::PageSize)),
            htole(lengths[i]), htole(i ? second_lkey : uint32_t{1})};
        std::array<uint8_t, pvrdma::SqStride> send_slot{};
        std::memcpy(send_slot.data(), &send, sizeof(send));
        std::memcpy(send_slot.data() + sizeof(send), &send_sge,
                    sizeof(send_sge));
        write(PairSenderSq + i * pvrdma::SqStride, send_slot);

        pvrdma::ReceiveWqeHeader receive{};
        receive.workRequestId = htole(uint64_t{0xd100 + i});
        receive.numSge = htole(uint32_t{1});
        const pvrdma::Sge recv_sge{
            htole(static_cast<uint64_t>(PairReceiverPayload +
                                        i * pvrdma::PageSize)),
            htole(lengths[i]), htole(uint32_t{1})};
        std::array<uint8_t, pvrdma::RqStride> recv_slot{};
        std::memcpy(recv_slot.data(), &receive, sizeof(receive));
        std::memcpy(recv_slot.data() + sizeof(receive), &recv_sge,
                    sizeof(recv_sge));
        write(PairReceiverRq + i * pvrdma::RqStride, recv_slot);
    }

    pvrdma::RingState recv_rings{};
    recv_rings.rx.producerTail = htole(uint32_t{2});
    write(PairReceiverQp, recv_rings);
    write(PeerUarBarAddress + pvrdma::UarPageSize,
          htole(pvrdma::RqDoorbellAction | 1), MmioFlags);
    pvrdma::RingState send_rings{};
    send_rings.tx.producerTail = htole(uint32_t{2});
    write(PairSenderQp, send_rings);
    write(UarBarAddress + pvrdma::UarPageSize,
          htole(pvrdma::SqDoorbellAction | 1), MmioFlags);
}

void
PvrdmaTester::postPipelineWorkload(uint32_t messages, uint32_t length)
{
    panic_if(!messages || messages > 8 || length > 256 * 1024,
             "Invalid PVRDMA pipeline workload geometry");
    std::array<uint8_t, 256 * 1024> payload{};
    for (size_t i = 0; i < length; ++i)
        payload[i] = static_cast<uint8_t>(i ^ 0x5a);
    write(PairSenderPayload, payload);
    write(PairReceiverPayload, std::array<uint8_t, 256 * 1024>{});

    auto &send_qp = rdma->queuePairs.entries[1];
    auto &recv_qp = peerRdma->queuePairs.entries[1];
    uint32_t send_producer = send_qp.sqProducerTail;
    uint32_t recv_producer = recv_qp.rqProducerTail;
    for (uint32_t i = 0; i < messages; ++i) {
        pvrdma::SendWqeHeader send{};
        send.workRequestId = htole(uint64_t{0xa000 + i});
        send.numSge = htole(uint32_t{1});
        send.opcode = htole(static_cast<uint32_t>(
            pvrdma::WorkRequestOpcode::Send));
        send.sendFlags = htole(pvrdma::SendSignaled);
        const pvrdma::Sge send_sge{
            htole(static_cast<uint64_t>(PairSenderPayload)), htole(length),
            htole(uint32_t{1})};
        std::array<uint8_t, pvrdma::SqStride> send_slot{};
        std::memcpy(send_slot.data(), &send, sizeof(send));
        std::memcpy(send_slot.data() + sizeof(send), &send_sge,
                    sizeof(send_sge));
        write(PairSenderSq + (send_producer & 7) * pvrdma::SqStride,
              send_slot);
        send_producer = pvrdma::ringAdvance(
            send_producer, send_qp.capabilities.maxSendWr);

        pvrdma::ReceiveWqeHeader receive{};
        receive.workRequestId = htole(uint64_t{0xb000 + i});
        receive.numSge = htole(uint32_t{1});
        const pvrdma::Sge recv_sge{
            htole(static_cast<uint64_t>(PairReceiverPayload)), htole(length),
            htole(uint32_t{1})};
        std::array<uint8_t, pvrdma::RqStride> recv_slot{};
        std::memcpy(recv_slot.data(), &receive, sizeof(receive));
        std::memcpy(recv_slot.data() + sizeof(receive), &recv_sge,
                    sizeof(recv_sge));
        write(PairReceiverRq + (recv_producer & 7) * pvrdma::RqStride,
              recv_slot);
        recv_producer = pvrdma::ringAdvance(
            recv_producer, recv_qp.capabilities.maxRecvWr);
    }

    auto recv_rings = read<pvrdma::RingState>(PairReceiverQp);
    recv_rings.rx.producerTail = htole(recv_producer);
    write(PairReceiverQp, recv_rings);
    write(PeerUarBarAddress + pvrdma::UarPageSize,
          htole(pvrdma::RqDoorbellAction | 1), MmioFlags);
    auto send_rings = read<pvrdma::RingState>(PairSenderQp);
    send_rings.tx.producerTail = htole(send_producer);
    write(PairSenderQp, send_rings);
    write(UarBarAddress + pvrdma::UarPageSize,
          htole(pvrdma::SqDoorbellAction | 1), MmioFlags);
}

void
PvrdmaTester::observeDmaRequest(
    const probing::PacketInfo &packet, bool receiver)
{
    if (testMode == "public-pair" || testMode == "timing-public-pair") {
        const Addr base = MrLeafAddress + (receiver ? 0x1000000 : 0);
        if (packet.addr >= base && packet.addr < base + pvrdma::PageSize) {
            panic_if(packet.addr + packet.size > base + pvrdma::PageSize ||
                         packet.flags ||
                         packet.cmd != (receiver ? MemCmd::WriteReq :
                                                   MemCmd::ReadReq),
                     "Public pair payload DMA classification mismatch");
            if (receiver)
                publicPayloadBytes += packet.size;
        }
        return;
    }
    const auto inRange = [&packet](Addr base, Addr size) {
        return packet.addr >= base &&
            packet.addr + packet.size <= base + size;
    };
    const Addr payload = receiver ? PairReceiverPayload : PairSenderPayload;
    if (inRange(payload, 64 * pvrdma::PageSize)) {
        panic_if(packet.flags ||
                     packet.cmd != (receiver ? MemCmd::WriteReq :
                                               MemCmd::ReadReq),
                 "PVRDMA %s payload request %#x+%u has flags %#x",
                 receiver ? "RX" : "TX", packet.addr, packet.size,
                 packet.flags);
        receiver ? ++rxPayloadRequests : ++txPayloadRequests;
        return;
    }

    panic_if(packet.flags,
             "PVRDMA non-payload request %#x+%u has flags %#x",
             packet.addr, packet.size, packet.flags);
    if (packet.cmd == MemCmd::ReadReq &&
        ((!receiver && inRange(PairSenderSq, pvrdma::PageSize)) ||
         (receiver && inRange(PairReceiverRq, pvrdma::PageSize)))) {
        ++unclassifiedWqeRequests;
    } else if (packet.cmd == MemCmd::WriteReq &&
               ((!receiver && inRange(PairSenderCqe, pvrdma::PageSize)) ||
                (receiver && inRange(PairReceiverCqe, pvrdma::PageSize)))) {
        ++unclassifiedCqeRequests;
    } else if (packet.cmd == MemCmd::WriteReq &&
               packet.addr == (receiver ?
                   PairReceiverQp + offsetof(pvrdma::RingState, rx) +
                       offsetof(pvrdma::Ring, consumerHead) :
                   PairSenderQp + offsetof(pvrdma::RingState, tx) +
                       offsetof(pvrdma::Ring, consumerHead))) {
        ++unclassifiedConsumerRequests;
    } else if (receiver &&
               (inRange(CommandAddress, sizeof(pvrdma::CommandRequest)) ||
                inRange(ResponseAddress, sizeof(pvrdma::CommandResponse)))) {
        ++unclassifiedControlRequests;
    }
}

void
PvrdmaTester::runRequestObservationPair()
{
    constexpr uint32_t Length = 129;
    switch (timingStage) {
      case TimingStage::Configure: {
        setupReliabilityPair();
        peerRdma->commandSlotAddress = CommandAddress;
        peerRdma->responseSlotAddress = ResponseAddress;
        peerRdma->commandSlotDmaAddress = peerRdma->pciToDma(CommandAddress);
        peerRdma->responseSlotDmaAddress = peerRdma->pciToDma(ResponseAddress);
        pvrdma::CommandRequest request{};
        request.header.response = htole(uint64_t{0x123456789abcdef0});
        request.header.command = htole(
            static_cast<uint32_t>(pvrdma::Command::QueryPort));
        request.queryPort.portNumber = 1;
        write(CommandAddress, request);
        write(ResponseAddress, pvrdma::CommandResponse{});
        peerRdma->startCommand(0);
        const auto response = read<pvrdma::CommandResponse>(ResponseAddress);
        panic_if(response.header.response != request.header.response ||
                     letoh(response.header.acknowledgement) !=
                         pvrdma::responseCommand(pvrdma::Command::QueryPort) ||
                     response.header.error,
                 "PVRDMA request-observation control DMA failed");
        reliabilityCase = 0;
        postReliabilityReceive(Length);
        timingStage = TimingStage::RequestObservationPostSq;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      }
      case TimingStage::RequestObservationPostSq:
        postReliabilitySend(Length);
        timingStage = TimingStage::RequestObservationVerify;
        schedule(testEvent, curTick() + microseconds(1000));
        return;
      case TimingStage::RequestObservationVerify:
        break;
      default:
        panic("Invalid PVRDMA request-observation stage");
    }

    const auto received = read<std::array<uint8_t, Length>>(
        PairReceiverPayload);
    for (size_t i = 0; i < received.size(); ++i) {
        panic_if(received[i] != static_cast<uint8_t>(i ^ 0x5a),
                 "PVRDMA request-observation payload mismatch at %u", i);
    }
    panic_if(txPayloadRequests != 3 || rxPayloadRequests != 3 ||
                 !unclassifiedWqeRequests || !unclassifiedCqeRequests ||
                 !unclassifiedConsumerRequests ||
                 unclassifiedControlRequests < 2 || rdma->transportActive() ||
                 peerRdma->transportActive(),
             "PVRDMA request observation missed transport DMA paths: "
             "tx=%u rx=%u wqe=%u cqe=%u consumer=%u control=%u",
             txPayloadRequests, rxPayloadRequests,
             unclassifiedWqeRequests, unclassifiedCqeRequests,
             unclassifiedConsumerRequests, unclassifiedControlRequests);
    panic_if(rdma->dmaStats.payloadDmaReads.value() != 1 ||
                 rdma->dmaStats.payloadDmaRdBytes.value() != Length ||
                 peerRdma->dmaStats.payloadDmaWrites.value() != 1 ||
                 peerRdma->dmaStats.payloadDmaWrBytes.value() != Length ||
                 !rdma->dmaStats.descDmaReads.value() ||
                 !rdma->dmaStats.descDmaWrites.value() ||
                 !peerRdma->dmaStats.descDmaRdBytes.value() ||
                 !peerRdma->dmaStats.descDmaWrBytes.value(),
             "PVRDMA device-local DMA operation/byte accounting mismatch");
    inform("PVRDMA transport DMA request observation passed");
    exitSimLoop("PVRDMA request observation test passed");
}

void
PvrdmaTester::runSemanticPair()
{
    static constexpr std::array<uint32_t, 6> Lengths =
        {0, 1, 64, Mtu, Mtu + 1, MaxCaseLength};
    static constexpr uint32_t InitialPsn = 0x00fffffb;
    const pvrdma::rocev2::MacAddress sender_mac =
        {0x02, 0, 0, 0, 0, 1};
    const pvrdma::rocev2::MacAddress receiver_mac =
        {0x02, 0, 0, 0, 0, 2};
    const auto expected_psn = [&](size_t last) {
        uint32_t psn = InitialPsn;
        for (size_t i = 0; i <= last; ++i) {
            uint16_t segments = 0;
            panic_if(!pvrdma::segmentGeometry(Lengths[i], segments),
                     "PVRDMA semantic length was not segmentable");
            while (segments--)
                psn = pvrdma::advancePsn(psn);
        }
        return psn;
    };
    const auto clear_receive = [&] {
        std::array<uint8_t, MaxCaseLength> marker;
        marker.fill(0xa5);
        write(PairReceiverPayload, marker);
    };

    switch (timingStage) {
      case TimingStage::Configure:
        setupReliabilityPair();
        reliabilityCase = 0;
        rdma->queuePairs.entries[1].attributes.sendPsn = InitialPsn;
        peerRdma->queuePairs.entries[1].attributes.receivePsn = InitialPsn;
        clear_receive();
        postReliabilityReceive(Lengths[0]);
        timingStage = TimingStage::SemanticPostSq;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      case TimingStage::SemanticPostSq:
        postReliabilitySend(Lengths[reliabilityCase]);
        timingStage = TimingStage::SemanticVerify;
        schedule(testEvent, curTick() + linkWait(microseconds(1000),
            std::max(1U, (Lengths[reliabilityCase] + pvrdma::FixedMtu - 1) /
                         pvrdma::FixedMtu)));
        return;
      case TimingStage::SemanticVerify: {
        const uint32_t length = Lengths[reliabilityCase];
        const uint32_t completed = reliabilityCase + 1;
        const auto received = read<std::array<uint8_t, MaxCaseLength>>(
            PairReceiverPayload);
        for (size_t i = 0; i < received.size(); ++i) {
            const uint8_t expected = i < length ?
                static_cast<uint8_t>(i ^ reliabilityCase ^ 0x5a) : 0xa5;
            panic_if(received[i] != expected,
                     "PVRDMA semantic payload mismatch case %u byte %u",
                     reliabilityCase, i);
        }
        const auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
        const auto receiver_ring = read<pvrdma::RingState>(PairReceiverQp);
        const auto sender_cq = read<pvrdma::Ring>(PairSenderCq +
            offsetof(pvrdma::RingState, rx));
        const auto receiver_cq = read<pvrdma::Ring>(PairReceiverCq +
            offsetof(pvrdma::RingState, rx));
        uint64_t expected_bytes = 0;
        uint64_t completed_bytes = 0;
        for (size_t i = 0; i <= reliabilityCase; ++i) {
            const auto send = read<pvrdma::CompletionQueueElement>(
                PairSenderCqe + i * pvrdma::CqeSize);
            const auto receive = read<pvrdma::CompletionQueueElement>(
                PairReceiverCqe + i * pvrdma::CqeSize);
            expected_bytes += Lengths[i];
            completed_bytes += letoh(receive.byteLength);
            panic_if(letoh(send.workRequestId) != 0x8000 + i ||
                         letoh(send.opcode) != 0 || letoh(send.status) != 0 ||
                         letoh(send.byteLength) != 0 || letoh(send.qp) != 1 ||
                         letoh(send.sourceQp) != 0 ||
                         letoh(receive.workRequestId) != 0x9000 + i ||
                         letoh(receive.opcode) != 128 ||
                         letoh(receive.status) != 0 ||
                         letoh(receive.byteLength) != Lengths[i] ||
                         letoh(receive.qp) != 1 ||
                         letoh(receive.sourceQp) != 1,
                     "PVRDMA semantic CQE mismatch case %u", i);
        }
        panic_if(letoh(sender_ring.tx.consumerHead) != completed ||
                     letoh(receiver_ring.rx.consumerHead) != completed ||
                     letoh(sender_cq.producerTail) != completed ||
                     letoh(receiver_cq.producerTail) != completed ||
                     rdma->queuePairs.entries[1].sqConsumerHead != completed ||
                     peerRdma->queuePairs.entries[1].rqConsumerHead !=
                         completed ||
                     rdma->queuePairs.entries[1].attributes.sendPsn !=
                         expected_psn(reliabilityCase) ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         expected_psn(reliabilityCase) ||
                     completed_bytes != expected_bytes ||
                     rdma->queueStats.sqPosted.value() != completed ||
                     rdma->queueStats.sqConsumed.value() != completed ||
                     rdma->queueStats.cqPublished.value() != completed ||
                     rdma->queueStats.cqErrorPublished.value() != 0 ||
                     peerRdma->queueStats.rqPosted.value() != completed ||
                     peerRdma->queueStats.rqConsumed.value() != completed ||
                     peerRdma->queueStats.cqPublished.value() != completed ||
                     peerRdma->queueStats.cqErrorPublished.value() != 0 ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     rdma->transportActive() || peerRdma->transportActive() ||
                     rdma->queueStats.conservationViolations.value() ||
                     peerRdma->queueStats.conservationViolations.value(),
                 "PVRDMA semantic accounting mismatch case %u",
                 reliabilityCase);
        if (++reliabilityCase < Lengths.size()) {
            clear_receive();
            postReliabilityReceive(Lengths[reliabilityCase]);
            timingStage = TimingStage::SemanticPostSq;
            schedule(testEvent, curTick() + microseconds(20));
            return;
        }

        clear_receive();
        postReliabilityReceive(128);
        timingStage = TimingStage::SemanticMalformedPost;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      }
      case TimingStage::SemanticMalformedPost: {
        panic_if(peerRdma->queuePairs.entries[1].rqProducerTail != 7,
                 "PVRDMA semantic malformed RQ was not observed");
        const std::array<uint8_t, pvrdma::FixedMtu> payload = {0x5a};
        pvrdma::rocev2::Packet malformed;
        malformed.opcode = pvrdma::rocev2::Opcode::SendMiddle;
        malformed.destinationQpn = 1;
        malformed.psn = expected_psn(Lengths.size() - 1);
        malformed.payload = {payload.data(), payload.size()};
        panic_if(!rdma->interface.sendPacket(rocePacket(
                     malformed, sender_mac, receiver_mac)),
                 "PVRDMA semantic EtherLink rejected malformed DATA");
        timingStage = TimingStage::SemanticMalformedVerify;
        // Drain the malformed request AND its NAK before reusing this PSN.
        // Otherwise that NAK can legitimately fail the following valid WQE.
        schedule(testEvent, curTick() + linkWait(microseconds(100)));
        return;
      }
      case TimingStage::SemanticMalformedVerify: {
        const auto marker = read<std::array<uint8_t, MaxCaseLength>>(
            PairReceiverPayload);
        const auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
        const auto receiver_ring = read<pvrdma::RingState>(PairReceiverQp);
        const auto sender_cq = read<pvrdma::Ring>(PairSenderCq +
            offsetof(pvrdma::RingState, rx));
        const auto receiver_cq = read<pvrdma::Ring>(PairReceiverCq +
            offsetof(pvrdma::RingState, rx));
        const uint32_t psn = expected_psn(Lengths.size() - 1);
        panic_if(std::any_of(marker.begin(), marker.end(),
                            [](uint8_t byte) { return byte != 0xa5; }) ||
                     letoh(sender_ring.tx.consumerHead) != Lengths.size() ||
                     letoh(receiver_ring.rx.producerTail) != 7 ||
                     letoh(receiver_ring.rx.consumerHead) != Lengths.size() ||
                     peerRdma->queuePairs.entries[1].rqProducerTail != 7 ||
                     peerRdma->queuePairs.entries[1].rqConsumerHead !=
                         Lengths.size() ||
                     letoh(sender_cq.producerTail) != Lengths.size() ||
                     letoh(receiver_cq.producerTail) != Lengths.size() ||
                     rdma->queuePairs.entries[1].attributes.sendPsn != psn ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         psn ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     rdma->transportActive() || peerRdma->transportActive() ||
                     rdma->queueStats.conservationViolations.value() ||
                     peerRdma->queueStats.conservationViolations.value(),
                 "PVRDMA malformed DATA changed receive-visible state");

        postReliabilitySend(128);
        timingStage = TimingStage::SemanticMalformedValidVerify;
        schedule(testEvent, curTick() + linkWait(microseconds(1000)));
        return;
      }
      case TimingStage::SemanticMalformedValidVerify: {
        const auto receive = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe + Lengths.size() * pvrdma::CqeSize);
        const auto marker = read<std::array<uint8_t, MaxCaseLength>>(
            PairReceiverPayload);
        const uint32_t next_psn = pvrdma::advancePsn(
            expected_psn(Lengths.size() - 1));
        for (size_t i = 0; i < marker.size(); ++i) {
            const uint8_t expected = i < 128 ?
                static_cast<uint8_t>(i ^ reliabilityCase ^ 0x5a) : 0xa5;
            panic_if(marker[i] != expected,
                     "PVRDMA malformed follow-up payload mismatch byte %u",
                     i);
        }
        panic_if(peerRdma->queuePairs.entries[1].rqConsumerHead != 7 ||
                     peerRdma->completionQueues.entries[1].producerTail != 7 ||
                     letoh(receive.workRequestId) != 0x9006 ||
                     letoh(receive.opcode) != 128 ||
                     letoh(receive.status) != 0 ||
                     letoh(receive.byteLength) != 128 ||
                     letoh(receive.qp) != 1 || letoh(receive.sourceQp) != 1 ||
                     rdma->queuePairs.entries[1].attributes.sendPsn !=
                         next_psn ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         next_psn ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     rdma->transportActive() || peerRdma->transportActive() ||
                     rdma->queueStats.conservationViolations.value() ||
                     peerRdma->queueStats.conservationViolations.value(),
                 "PVRDMA malformed DATA consumed or damaged posted RQ");
        clear_receive();
        rdma->queuePairs.entries[1].attributes.rnrRetry = 0;
        ++reliabilityCase;
        postReliabilitySend(64);
        timingStage = TimingStage::SemanticRnrVerify;
        schedule(testEvent, curTick() + linkWait(microseconds(1000)));
        return;
      }
      case TimingStage::SemanticRnrVerify: {
        const auto error = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe + Lengths.size() * pvrdma::CqeSize);
        const auto marker = read<std::array<uint8_t, MaxCaseLength>>(
            PairReceiverPayload);
        const auto untouched = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe + (Lengths.size() + 1) * pvrdma::CqeSize);
        const auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
        const auto sender_cq = read<pvrdma::Ring>(PairSenderCq +
            offsetof(pvrdma::RingState, rx));
        const uint32_t psn = pvrdma::advancePsn(
            expected_psn(Lengths.size() - 1));
        panic_if(rdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::Error ||
                     rdma->queuePairs.entries[1].sqConsumerHead != 8 ||
                     peerRdma->queuePairs.entries[1].rqConsumerHead != 7 ||
                     rdma->completionQueues.entries[1].producerTail != 7 ||
                     peerRdma->completionQueues.entries[1].producerTail != 7 ||
                     letoh(sender_ring.tx.consumerHead) != 8 ||
                     letoh(sender_cq.producerTail) != 7 ||
                     letoh(error.workRequestId) != 0x8007 ||
                     letoh(error.opcode) != 0 || letoh(error.status) != 13 ||
                     letoh(error.byteLength) != 0 || letoh(error.qp) != 1 ||
                     rdma->queuePairs.entries[1].attributes.sendPsn != psn ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         psn ||
                     rdma->queueStats.sqPosted.value() != 8 ||
                     rdma->queueStats.sqConsumed.value() != 8 ||
                     rdma->queueStats.cqPublished.value() != 7 ||
                     rdma->queueStats.cqErrorPublished.value() != 1 ||
                     peerRdma->queueStats.rqPosted.value() != 7 ||
                     peerRdma->queueStats.rqConsumed.value() != 7 ||
                     peerRdma->queueStats.cqPublished.value() != 7 ||
                     std::any_of(marker.begin(), marker.end(),
                                 [](uint8_t byte) { return byte != 0xa5; }) ||
                     letoh(untouched.workRequestId) ||
                     letoh(untouched.status) ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     rdma->transportActive() || peerRdma->transportActive() ||
                     rdma->queueStats.conservationViolations.value() ||
                     peerRdma->queueStats.conservationViolations.value(),
                 "PVRDMA no-RQ/RNR accounting mismatch");

        pvrdma::CommandRequest request{};
        request.header.command = htole(static_cast<uint32_t>(
            pvrdma::Command::ModifyQp));
        request.modifyQp.qpHandle = htole(uint32_t{1});
        request.modifyQp.attributeMask = htole(pvrdma::QpAttrState);
        request.modifyQp.attributes.qpState = pvrdma::QpState::Reset;
        pvrdma::CommandResponse response{};
        panic_if(pvrdma::detail::modifyQp(
                     request, response, rdma->queuePairs).error,
                 "PVRDMA RNR terminal reset failed");
        write(PairSenderQp, pvrdma::RingState{});
        auto &qp = rdma->queuePairs.entries[1];
        qp.state = pvrdma::QpState::ReadyToSend;
        qp.attributes.qpState = qp.attributes.currentQpState = qp.state;
        qp.attributes.pathMtu = pvrdma::Mtu::Mtu4096;
        qp.attributes.destinationQpNumber = 1;
        qp.attributes.qpAccessFlags = pvrdma::AccessLocalWrite;
        qp.attributes.sendPsn = psn;
        qp.attributes.portNumber = 1;
        qp.attributes.addressHandle.portNumber = 1;
        qp.attributes.capabilities = qp.capabilities;
        std::copy(receiver_mac.begin(), receiver_mac.end(),
                  qp.attributes.addressHandle.destinationMac);
        reliabilityCase = 8;
        postReliabilityReceive(32);
        timingStage = TimingStage::SemanticShortPost;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      }
      case TimingStage::SemanticShortPost:
        panic_if(peerRdma->queuePairs.entries[1].rqProducerTail != 8,
                 "PVRDMA semantic short RQ was not observed");
        postReliabilitySend(64);
        timingStage = TimingStage::SemanticShortVerify;
        schedule(testEvent, curTick() + linkWait(microseconds(1000)));
        return;
      case TimingStage::SemanticShortVerify: {
        const auto error = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe + 7 * pvrdma::CqeSize);
        const auto marker = read<std::array<uint8_t, MaxCaseLength>>(
            PairReceiverPayload);
        const auto receive_error = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe + (Lengths.size() + 1) * pvrdma::CqeSize);
        const auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
        const auto sender_cq = read<pvrdma::Ring>(PairSenderCq +
            offsetof(pvrdma::RingState, rx));
        const auto receiver_cq = read<pvrdma::Ring>(PairReceiverCq +
            offsetof(pvrdma::RingState, rx));
        const uint32_t psn = pvrdma::advancePsn(
            expected_psn(Lengths.size() - 1));
        panic_if(rdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::Error ||
                     rdma->queuePairs.entries[1].sqConsumerHead != 1 ||
                     peerRdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::Error ||
                     peerRdma->queuePairs.entries[1].rqConsumerHead != 8 ||
                     rdma->completionQueues.entries[1].producerTail != 8 ||
                     letoh(sender_ring.tx.consumerHead) != 1 ||
                     letoh(sender_cq.producerTail) != 8 ||
                     letoh(receiver_cq.producerTail) != 8 ||
                     letoh(error.workRequestId) != 0x8008 ||
                     letoh(error.opcode) != 0 || letoh(error.status) != 9 ||
                     letoh(error.byteLength) != 0 || letoh(error.qp) != 1 ||
                     letoh(receive_error.workRequestId) != 0x9008 ||
                     letoh(receive_error.opcode) != 128 ||
                     letoh(receive_error.status) != 1 ||
                     letoh(receive_error.byteLength) != 64 ||
                     letoh(receive_error.sourceQp) != 1 ||
                     rdma->queuePairs.entries[1].attributes.sendPsn != psn ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         psn ||
                     rdma->queueStats.sqPosted.value() != 9 ||
                     rdma->queueStats.sqConsumed.value() != 9 ||
                     rdma->queueStats.cqPublished.value() != 8 ||
                     rdma->queueStats.cqErrorPublished.value() != 2 ||
                     peerRdma->queueStats.rqPosted.value() != 8 ||
                     peerRdma->queueStats.rqConsumed.value() != 8 ||
                     peerRdma->queueStats.cqPublished.value() != 8 ||
                     peerRdma->queueStats.cqErrorPublished.value() != 1 ||
                     std::any_of(marker.begin(), marker.end(),
                                 [](uint8_t byte) { return byte != 0xa5; }) ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     rdma->transportActive() || peerRdma->transportActive() ||
                     rdma->queueStats.conservationViolations.value() ||
                     peerRdma->queueStats.conservationViolations.value(),
                 "PVRDMA terminal ERROR accounting mismatch");
        pvrdma::CommandRequest request{};
        request.header.command = htole(static_cast<uint32_t>(
            pvrdma::Command::ModifyQp));
        request.modifyQp.qpHandle = htole(uint32_t{1});
        request.modifyQp.attributeMask = htole(pvrdma::QpAttrState);
        request.modifyQp.attributes.qpState = pvrdma::QpState::Reset;
        pvrdma::CommandResponse response{};
        panic_if(pvrdma::detail::modifyQp(
                     request, response, rdma->queuePairs).error ||
                     pvrdma::detail::modifyQp(
                         request, response, peerRdma->queuePairs).error ||
                     rdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::Reset ||
                     peerRdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::Reset ||
                     rdma->queuePairs.entries[1].sqProducerTail ||
                     rdma->queuePairs.entries[1].sqConsumerHead ||
                     rdma->queuePairs.entries[1].finalReplay.valid ||
                     peerRdma->queuePairs.entries[1].finalReplay.valid,
                 "PVRDMA terminal ERROR-to-Reset recovery failed");
        inform("PVRDMA direct EtherLink semantic pair test passed");
        exitSimLoop("PVRDMA semantic pair test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA semantic pair stage");
    }
}

void
PvrdmaTester::runPipelinePair()
{
    static constexpr uint32_t Messages = 8;
    static constexpr uint32_t Length = 256 * 1024;
    static constexpr uint64_t Segments =
        uint64_t{Messages} * Length / pvrdma::FixedMtu;
    switch (timingStage) {
      case TimingStage::Configure:
        setupPair();
        statistics::reset();
        pipelineStart = curTick();
        busyPolls = 0;
        sawMultipleWqes = sawCrossWqeFlight = false;
        postPipelineWorkload(Messages, Length);
        timingStage = TimingStage::PipelineSample;
        schedule(testEvent, curTick() + microseconds(100));
        return;
      case TimingStage::PipelineSample:
        if (rdma->requesters[1].entries.size() > 1) {
            const auto &sends = rdma->requesters[1].entries;
            sawMultipleWqes = true;
            sawCrossWqeFlight |= sends[1].sentSegments &&
                sends.front().ackedSegments < sends.front().segmentCount;
        }
        if (rdma->transportActive() || peerRdma->transportActive() ||
            rdma->queuePairs.entries[1].sqConsumerHead != Messages ||
            peerRdma->queuePairs.entries[1].rqConsumerHead != Messages) {
            panic_if(++busyPolls > 20000,
                     "PVRDMA pipeline throughput test timed out");
            schedule(testEvent, curTick() + microseconds(100));
            return;
        }
        timingStage = TimingStage::PipelineVerify;
        schedule(testEvent, curTick());
        return;
      case TimingStage::PipelineVerify: {
        const Tick elapsed = curTick() - pipelineStart;
        const uint64_t busy =
            rdma->transportStats.txDataSerializationTicks.value();
        const uint64_t encoded =
            rdma->transportStats.txDataEncodedBytesAccepted.value();
        const uint64_t payload =
            rdma->transportStats.txNewDataPayloadBytesAccepted.value();
        const uint64_t max_flight =
            rdma->transportStats.txMaxSegmentsInFlight.value();
        const double utilization = static_cast<double>(busy) / elapsed;
        const double tick_hz = sim_clock::Frequency;
        const double wire_bps = encoded * 8.0 * tick_hz / elapsed;
        const double payload_bps = payload * 8.0 * tick_hz / elapsed;
        const double ceiling_bps = encoded * 8.0 * tick_hz / busy;
        const auto received = read<std::array<uint8_t, Length>>(
            PairReceiverPayload);
        for (size_t i = 0; i < received.size(); ++i)
            panic_if(received[i] != static_cast<uint8_t>(i ^ 0x5a),
                     "PVRDMA pipeline payload mismatch at %u", i);
        const auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
        const auto receiver_ring = read<pvrdma::RingState>(PairReceiverQp);
        const auto sender_cq = read<pvrdma::Ring>(PairSenderCq +
            offsetof(pvrdma::RingState, rx));
        const auto receiver_cq = read<pvrdma::Ring>(PairReceiverCq +
            offsetof(pvrdma::RingState, rx));
        const auto &tx = rdma->transportStats;
        const auto &rx = peerRdma->transportStats;
        panic_if(!busy || !encoded || payload != Messages * Length ||
                     tx.txNewDataSegmentsAccepted.value() != Segments ||
                     tx.txRetransmittedSegmentsAccepted.value() ||
                     tx.txSegmentsAcknowledged.value() != Segments ||
                     tx.txSegmentsAbandoned.value() ||
                     tx.txSegmentsInFlight.value() ||
                     max_flight > rdma->transportWindowSegments ||
                     rx.rxNewDataSegmentsCommitted.value() != Segments ||
                     rx.rxNewDataPayloadBytesCommitted.value() != payload ||
                     rx.rxDuplicateDataFrames.value() ||
                     rx.rxOutOfOrderDataFrames.value() ||
                     rx.rxQueuedSegmentsAtReset.value() +
                         rx.rxSegmentsEnqueued.value() !=
                         rx.rxSegmentsDequeued.value() +
                         rx.rxSegmentsDiscarded.value() +
                         rx.rxQueuedSegments.value() ||
                     letoh(sender_ring.tx.consumerHead) != Messages ||
                     letoh(receiver_ring.rx.consumerHead) != Messages ||
                     letoh(sender_cq.producerTail) != Messages ||
                     letoh(receiver_cq.producerTail) != Messages ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     rdma->queueStats.conservationViolations.value() ||
                     peerRdma->queueStats.conservationViolations.value(),
                 "PVRDMA pipeline throughput accounting mismatch");
        const bool report_only = testMode == "pipeline-throughput-report-pair";
        inform("PVRDMA_PIPELINE_THROUGHPUT window=%u "
               "payload_bytes=%llu encoded_bytes=%llu "
               "busy_ticks=%llu elapsed_ticks=%llu payload_bps=%.3f "
               "wire_bps=%.3f ceiling_bps=%.3f utilization=%.6f "
               "max_in_flight=%llu mode=%s saturation_gate=%u "
               "multiple_wqes=%u cross_wqe_flight=%u "
               "fail_max_flight=%u fail_multiple_wqes=%u "
               "fail_cross_wqe_flight=%u below_95pct=%u",
               rdma->transportWindowSegments, payload, encoded, busy, elapsed,
               payload_bps, wire_bps, ceiling_bps, utilization, max_flight,
               testMode, !report_only, sawMultipleWqes,
               sawCrossWqeFlight, max_flight < 2, !sawMultipleWqes,
               !sawCrossWqeFlight, utilization < 0.95);
        if (report_only) {
            // A fixed 2-MiB transfer includes the last ACK's RTT and 100-us
            // sampling tail. This is data/liveness coverage, not saturation.
            const double ten_g_rate = sim_clock::as_float::s * 8 / 1e10;
            const Tick expected_busy = Segments * static_cast<Tick>(
                std::ceil((encoded / Segments) * ten_g_rate + 1));
            panic_if(linkTicksPerByte != ten_g_rate || busy != expected_busy ||
                         ceiling_bps > 1e10 || ceiling_bps < 0.99999e10 ||
                         rdma->transportWindowSegments <= 1,
                     "PVRDMA reporting mode requires a pipelined 10Gbps "
                     "encoded serialization ceiling");
        }
        if (rdma->transportWindowSegments == 1) {
            panic_if(max_flight != 1 || utilization >= 0.5,
                     "PVRDMA window=1 did not remain stop-and-wait");
        } else {
            panic_if(max_flight < 2 || !sawMultipleWqes ||
                         !sawCrossWqeFlight ||
                         (!report_only && utilization < 0.95),
                     "PVRDMA pipeline missed its window/WQE/utilization gate");
        }
        exitSimLoop(report_only ? "PVRDMA pipeline throughput report passed" :
                                  "PVRDMA pipeline throughput test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA pipeline throughput stage");
    }
}

void
PvrdmaTester::runTransportStatsBoundaryPair()
{
    switch (timingStage) {
      case TimingStage::Configure:
        setupPair();
        busyPolls = 0;
        postPipelineWorkload(1, pvrdma::FixedMtu);
        timingStage = TimingStage::TransportStatsReset;
        schedule(testEvent, curTick() + sim_clock::as_int::ns);
        return;
      case TimingStage::TransportStatsReset:
        if (rdma->txBusyClass != Pvrdma::TxFrameClass::Data) {
            panic_if(++busyPolls > 10000,
                     "PVRDMA transport stats never observed a busy frame");
            schedule(testEvent, curTick() + sim_clock::as_int::ns);
            return;
        }
        panic_if(rdma->transportStats.txDataFramesAccepted.value() != 1 ||
                     rdma->transportStats.txSegmentsInFlight.value() != 1,
                 "PVRDMA transport stats reset setup mismatch");
        statistics::reset();
        transportStatsResetTick = curTick();
        panic_if(rdma->transportStats.txDataFramesAccepted.value() ||
                     rdma->transportStats.txDataSerializationTicks.value() ||
                     rdma->transportStats.txSegmentsInFlightAtReset.value() !=
                         1 ||
                     rdma->transportStats.txSegmentsInFlight.value() != 1 ||
                     rdma->transportStats.txMaxSegmentsInFlight.value() != 1,
                 "PVRDMA transport reset did not preserve live baselines");
        timingStage = TimingStage::TransportStatsDump;
        schedule(testEvent, curTick() + microseconds(2));
        return;
      case TimingStage::TransportStatsDump: {
        panic_if(rdma->txBusyClass != Pvrdma::TxFrameClass::Data,
                 "PVRDMA frame completed before pre-dump clipping test");
        rdma->transportStats.preDumpStats();
        const uint64_t sampled =
            rdma->transportStats.txDataSerializationTicks.value();
        panic_if(sampled != microseconds(2),
                 "PVRDMA pre-dump busy-time sample was not clipped at t1");
        rdma->transportStats.preDumpStats();
        panic_if(rdma->transportStats.txDataSerializationTicks.value() !=
                     sampled,
                 "PVRDMA repeated pre-dump double-counted busy time");
        timingStage = TimingStage::TransportStatsVerify;
        schedule(testEvent, curTick() + sim_clock::as_int::ns);
        return;
      }
      case TimingStage::TransportStatsVerify:
        if (rdma->txBusyClass == Pvrdma::TxFrameClass::Data) {
            schedule(testEvent, curTick() + sim_clock::as_int::ns);
            return;
        }
        if (rdma->transportActive() || peerRdma->transportActive()) {
            schedule(testEvent, curTick() + microseconds(10));
            return;
        }
        panic_if(rdma->transportStats.txDataFramesAccepted.value() ||
                     rdma->transportStats.txDataEncodedBytesAccepted.value() ||
                     rdma->transportStats.txDataSerializationTicks.value() !=
                         rdma->txBusyStart - transportStatsResetTick ||
                     rdma->transportStats.txSegmentsInFlightAtReset.value() +
                         rdma->transportStats.txNewDataSegmentsAccepted.value()
                         !=
                         rdma->transportStats.txSegmentsAcknowledged.value() +
                         rdma->transportStats.txSegmentsAbandoned.value() +
                         rdma->transportStats.txSegmentsInFlight.value() ||
                     peerRdma->transportStats.rxQueuedSegmentsAtReset.value() +
                         peerRdma->transportStats.rxSegmentsEnqueued.value() !=
                         peerRdma->transportStats.rxSegmentsDequeued.value() +
                         peerRdma->transportStats.rxSegmentsDiscarded.value() +
                         peerRdma->transportStats.rxQueuedSegments.value() ||
                     rdma->transportStats.txSegmentsAcknowledged.value() != 1 ||
                     peerRdma->transportStats.rxNewDataSegmentsCommitted.value()
                         != 1,
                 "PVRDMA transport reset/dump conservation mismatch");
        inform("PVRDMA transport ROI boundary statistics test passed");
        exitSimLoop("PVRDMA transport stats boundary test passed");
        return;
      default:
        panic("Invalid PVRDMA transport stats boundary stage");
    }
}

void
PvrdmaTester::runTransportReviewInterleaving()
{
    using Direction = PvrdmaTestLink::Direction;
    using Opcode = pvrdma::rocev2::Opcode;
    using Syndrome = pvrdma::rocev2::Syndrome;
    const bool loading = testMode.find("-load-") != std::string::npos;
    const bool future = testMode.find("-future-") != std::string::npos;
    const Syndrome syndrome =
        testMode.find("-terminal-") != std::string::npos ?
            Syndrome::RemoteOperationNak :
        testMode.find("-rnr-") != std::string::npos ? Syndrome::Rnr :
                                                        Syndrome::SequenceNak;
    const bool terminal = future || syndrome == Syndrome::RemoteOperationNak;
    const bool cq_retirement = !loading && syndrome != Syndrome::Rnr &&
        testMode.find("-consumer-") == std::string::npos;
    const pvrdma::rocev2::MacAddress sender = {0x02, 0, 0, 0, 0, 1};
    const pvrdma::rocev2::MacAddress receiver = {0x02, 0, 0, 0, 0, 2};

    switch (timingStage) {
      case TimingStage::Configure: {
        panic_if(!system->isTimingMode() ||
                     rdma->transportWindowSegments == 1,
                 "PVRDMA review interleaving requires timing windowing");
        setupReliabilityPair();
        reliabilityCase = 0;
        busyPolls = 0;
        testLink->delayCompletionOnce(
            {Direction::Int0ToInt1, Opcode::SendOnly, Syndrome::Ack, 0x100},
            microseconds(100));
        if (loading) {
            testLink->dropOnce({Direction::Int1ToInt0, Opcode::Acknowledge,
                                Syndrome::Ack, 0x100});
        } else {
            testLink->holdOnce({Direction::Int1ToInt0, Opcode::Acknowledge,
                                Syndrome::Ack, 0x100});
            testLink->dropOnce({Direction::Int1ToInt0, Opcode::Acknowledge,
                                Syndrome::Ack, 0x101});
        }
        postReviewPair(loading ? 2 * pvrdma::PageSize : 64);
        timingStage = TimingStage::ReviewWait;
        schedule(testEvent, curTick() + sim_clock::as_int::ns);
        return;
      }
      case TimingStage::ReviewWait: {
        const auto &requester = rdma->requesters[1];
        const auto &sends = requester.entries;
        if (!loading && reliabilityCase == 0 && sends.size() == 2 &&
            sends.back().sentSegments == 1 &&
            testLink->heldPackets() == 1) {
            panic_if(!testLink->release({Direction::Int1ToInt0,
                         Opcode::Acknowledge, Syndrome::Ack, 0x100}),
                     "PVRDMA first ACK was not releasable for retirement");
            reliabilityCase = 1;
        }
        // Per-QP equivalents of the old single-flight review points: the
        // second WQE's payload read in flight, the first WQE's CQE being
        // written (after its consumer write), or that consumer write.
        const bool reached = loading ?
            (sends.size() == 2 &&
             rdma->memoryRegions.entries[1].activeReferences == 2 &&
             sends.front().sentSegments == 1 && sends.back().loaded &&
             sends.back().dmaInFlight) :
            cq_retirement ?
            (sends.size() == 1 && !requester.consumer.busy &&
             rdma->memoryRegions.entries[1].activeReferences == 1 &&
             rdma->cqEngines[1].stage != Pvrdma::CqEngine::Stage::Idle &&
             sends.front().sentSegments == 1) :
            (sends.size() == 1 && requester.consumer.busy &&
             rdma->memoryRegions.entries[1].activeReferences == 1 &&
             sends.front().sentSegments == 1);
        if (!reached) {
            panic_if(++busyPolls > 200000,
                     "PVRDMA review interleaving was unreachable");
            schedule(testEvent, curTick() + sim_clock::as_int::ns);
            return;
        }

        pvrdma::rocev2::Packet response;
        response.opcode = Opcode::Acknowledge;
        response.ackRequest = false;
        response.destinationQpn = 1;
        response.psn = future ? 0x103 : (loading ? 0x100 : 0x101);
        response.syndrome = syndrome;
        response.rnrTimer = syndrome == Syndrome::Rnr ? 1 : 0;
        panic_if(!testLink->inject(Direction::Int1ToInt0,
                                   rocePacket(response, receiver, sender)),
                 "PVRDMA review response was not injectable on the wire");
        timingStage = TimingStage::ReviewInject;
        schedule(testEvent, curTick() + 2);
        return;
      }
      case TimingStage::ReviewInject:
      {
        const auto &requester = rdma->requesters[1];
        const auto &sends = requester.entries;
        // Past the load stage the first WQE has already retired.
        const bool retired = !loading;
        panic_if(future && sends.size() != (retired ? 1 : 2),
                 "PVRDMA future Sequence NAK discarded an unretired WQE");
        panic_if((loading ? !sends.back().dmaInFlight :
                  cq_retirement ? !rdma->completionBusy() :
                                  !requester.consumer.busy) ||
                     rdma->memoryRegions.entries[1].activeReferences !=
                         (retired ? 1 : 2),
                 "PVRDMA response replaced active DMA/retirement ownership");
        // A NAK at the loading WQE fails it and discards the WQE behind it.
        panic_if((syndrome == Syndrome::SequenceNak && !future &&
                  !requester.retrying) ||
                     (syndrome == Syndrome::Rnr &&
                      (!requester.rnrWait || !requester.timer->scheduled())) ||
                     (terminal &&
                      (!requester.failed || !sends.front().failed ||
                       (loading && !sends.back().discard))),
                 "PVRDMA review response did not retain send-side state");
        timingStage = TimingStage::ReviewVerify;
        schedule(testEvent, curTick() + microseconds(10000));
        return;
      }
      case TimingStage::ReviewVerify: {
        const uint32_t completed = terminal && loading ? 1 : 2;
        const uint32_t receive_completed = terminal && loading ? 1 : 2;
        // The loaded second WQE is two pages long.
        const uint32_t loaded_psn = 0x101 + 2 * pvrdma::PageSize / Mtu;
        const uint32_t send_psn = terminal ?
            (loading ? 0x100 : 0x101) : (loading ? loaded_psn : 0x102);
        const uint32_t receive_psn = terminal && loading ? 0x101 :
            (loading ? loaded_psn : 0x102);
        const auto send0 = read<pvrdma::CompletionQueueElement>(PairSenderCqe);
        const auto send1 = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe + pvrdma::CqeSize);
        const auto receive0 = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe);
        const auto receive1 = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe + pvrdma::CqeSize);
        const auto sender_rings = read<pvrdma::RingState>(PairSenderQp);
        const auto receiver_rings = read<pvrdma::RingState>(PairReceiverQp);
        const uint32_t success = static_cast<uint32_t>(
            pvrdma::CompletionStatus::Success);
        const uint32_t error = static_cast<uint32_t>(future ?
            pvrdma::CompletionStatus::GeneralError :
            pvrdma::CompletionStatus::RemoteOperationError);
        panic_if(rdma->queuePairs.entries[1].sqConsumerHead != completed ||
                     peerRdma->queuePairs.entries[1].rqConsumerHead !=
                         receive_completed ||
                     letoh(sender_rings.tx.consumerHead) != completed ||
                     letoh(receiver_rings.rx.consumerHead) !=
                         receive_completed ||
                     rdma->completionQueues.entries[1].producerTail !=
                         completed ||
                     peerRdma->completionQueues.entries[1].producerTail !=
                         receive_completed ||
                     letoh(send0.workRequestId) != 0xc100 ||
                     letoh(send0.status) !=
                         (terminal && loading ? error : success) ||
                     (completed == 2 &&
                      (letoh(send1.workRequestId) != 0xc101 ||
                       letoh(send1.status) !=
                           (terminal ? error : success))) ||
                     letoh(receive0.workRequestId) != 0xd100 ||
                     letoh(receive0.status) != success ||
                     (receive_completed == 2 &&
                      (letoh(receive1.workRequestId) != 0xd101 ||
                       letoh(receive1.status) != success)) ||
                     rdma->queuePairs.entries[1].attributes.sendPsn !=
                         send_psn ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         receive_psn ||
                     rdma->queuePairs.entries[1].state !=
                         (terminal ? pvrdma::QpState::Error :
                                     pvrdma::QpState::ReadyToSend) ||
                     rdma->queueStats.sqPosted.value() != 2 ||
                     rdma->queueStats.sqConsumed.value() != completed ||
                     rdma->queueStats.cqPublished.value() != completed ||
                     rdma->queueStats.cqErrorPublished.value() !=
                         (terminal ? 1 : 0) ||
                     peerRdma->queueStats.rqPosted.value() != 2 ||
                     peerRdma->queueStats.rqConsumed.value() !=
                         receive_completed ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     !rdma->requesters[1].entries.empty() || rdma->requesters[1].open ||
                     rdma->requesters[1].retrying || rdma->requesters[1].rnrWait ||
                     rdma->dmaOutstanding || rdma->completionBusy() ||
                     rdma->dmaPending() || rdma->transportActive() ||
                     peerRdma->transportActive() ||
                     rdma->drain() != DrainState::Drained ||
                     peerRdma->drain() != DrainState::Drained ||
                     testLink->heldPackets() || testLink->pendingRules() ||
                     testLink->drain() != DrainState::Drained ||
                     rdma->queueStats.conservationViolations.value() ||
                     peerRdma->queueStats.conservationViolations.value() ||
                     (!terminal &&
                      !rdma->transportStats.txRetransmittedSegmentsAccepted
                           .value()),
                 "PVRDMA review interleaving completion/accounting mismatch");
        panic_if(future &&
                     (rdma->requesters[1].failed ||
                      rdma->requesters[1].timer->scheduled() ||
                      rdma->transportStats.txSegmentsAcknowledged.value() !=
                          1 ||
                      rdma->transportStats.txSegmentsAbandoned.value() != 1 ||
                      rdma->transportStats.txSegmentsInFlight.value()),
                 "PVRDMA future Sequence NAK retirement did not quiesce");
        inform("PVRDMA transport review interleaving passed");
        exitSimLoop("PVRDMA transport review test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA transport review interleaving stage");
    }
}

void
PvrdmaTester::runTransportReviewPrefix()
{
    using Direction = PvrdmaTestLink::Direction;
    using Opcode = pvrdma::rocev2::Opcode;
    using Syndrome = pvrdma::rocev2::Syndrome;
    switch (timingStage) {
      case TimingStage::Configure:
        panic_if(!system->isTimingMode() ||
                     rdma->transportWindowSegments == 1,
                 "PVRDMA review prefix test requires timing windowing");
        setupReliabilityPair();
        testLink->delayCompletionOnce(
            {Direction::Int0ToInt1, Opcode::SendOnly, Syndrome::Ack, 0x100},
            microseconds(100));
        testLink->dropOnce({Direction::Int1ToInt0, Opcode::Acknowledge,
                            Syndrome::Ack, 0x100});
        postReviewPair(64, 2);
        timingStage = TimingStage::ReviewVerify;
        schedule(testEvent, curTick() + microseconds(10000));
        return;
      case TimingStage::ReviewVerify: {
        const auto first = read<pvrdma::CompletionQueueElement>(PairSenderCqe);
        const auto second = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe + pvrdma::CqeSize);
        const auto receive = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe);
        panic_if(rdma->queuePairs.entries[1].state != pvrdma::QpState::Error ||
                     rdma->queuePairs.entries[1].sqConsumerHead != 2 ||
                     peerRdma->queuePairs.entries[1].rqConsumerHead != 1 ||
                     rdma->completionQueues.entries[1].producerTail != 2 ||
                     peerRdma->completionQueues.entries[1].producerTail != 1 ||
                     letoh(first.workRequestId) != 0xc100 ||
                     letoh(first.status) != 0 ||
                     letoh(second.workRequestId) != 0xc101 ||
                     letoh(second.status) != static_cast<uint32_t>(
                         pvrdma::CompletionStatus::GeneralError) ||
                     letoh(receive.workRequestId) != 0xd100 ||
                     letoh(receive.status) != 0 ||
                     rdma->queuePairs.entries[1].attributes.sendPsn != 0x101 ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         0x101 ||
                     rdma->queueStats.sqPosted.value() != 2 ||
                     rdma->queueStats.sqConsumed.value() != 2 ||
                     rdma->queueStats.cqPublished.value() != 2 ||
                     rdma->queueStats.cqErrorPublished.value() != 1 ||
                     rdma->transportStats.txRetransmittedSegmentsAccepted
                             .value() != 1 ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     !rdma->requesters[1].entries.empty() || rdma->requesters[1].open ||
                     rdma->transportActive() || peerRdma->transportActive() ||
                     rdma->drain() != DrainState::Drained ||
                     peerRdma->drain() != DrainState::Drained ||
                     testLink->pendingRules() ||
                     testLink->drain() != DrainState::Drained ||
                     rdma->queueStats.conservationViolations.value() ||
                     peerRdma->queueStats.conservationViolations.value(),
                 "PVRDMA failed suffix stranded the accepted prefix");
        inform("PVRDMA accepted-prefix retry survived suffix failure");
        exitSimLoop("PVRDMA transport review test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA transport review prefix stage");
    }
}

void
PvrdmaTester::runTransportReviewRnr()
{
    using Direction = PvrdmaTestLink::Direction;
    using Opcode = pvrdma::rocev2::Opcode;
    using Syndrome = pvrdma::rocev2::Syndrome;
    static constexpr uint32_t Length = 2 * Mtu + 1;
    const bool zero = testMode.find("-zero-") != std::string::npos;

    switch (timingStage) {
      case TimingStage::Configure: {
        panic_if(!system->isTimingMode() ||
                     rdma->transportWindowSegments == 1,
                 "PVRDMA review RNR test requires timing windowing");
        setupReliabilityPair();
        reliabilityCase = 0;
        busyPolls = 0;
        rdma->queuePairs.entries[1].attributes.rnrRetry = zero ? 0 : 2;
        peerRdma->queuePairs.entries[1].attributes.minRnrTimer = 5;
        if (!zero) {
            testLink->delayOnce({Direction::Int1ToInt0,
                                 Opcode::Acknowledge, Syndrome::Rnr, 0x100},
                                microseconds(1));
            testLink->holdOnce({Direction::Int0ToInt1, Opcode::SendMiddle,
                                Syndrome::Ack, 0x101});
            testLink->holdOnce({Direction::Int0ToInt1, Opcode::SendLast,
                                Syndrome::Ack, 0x102});
            // The stale continuations are ahead of the expected PSN: the
            // responder sends one Sequence NAK until 0x100 arrives.
            testLink->holdOnce({Direction::Int1ToInt0,
                                Opcode::Acknowledge,
                                Syndrome::SequenceNak, 0x100});
        }
        postReliabilitySend(Length);
        timingStage = zero ? TimingStage::ReviewVerify :
                             TimingStage::ReviewWait;
        schedule(testEvent, curTick() +
            (zero ? microseconds(3000) : sim_clock::as_int::ns));
        return;
      }
      case TimingStage::ReviewWait:
        if (!rdma->requesters[1].rnrWait ||
            !rdma->requesters[1].timer->scheduled() ||
            testLink->heldPackets() != 2) {
            panic_if(++busyPolls > 200000,
                     "PVRDMA multisegment RNR wait was unreachable");
            schedule(testEvent, curTick() + sim_clock::as_int::ns);
            return;
        }
        panic_if(rdma->requesters[1].entries.size() != 1 ||
                     rdma->requesters[1].entries.front().sentSegments != 3 ||
                     rdma->requesters[1].entries.front().rnrRetryRemaining != 1 ||
                     rdma->memoryRegions.entries[1].activeReferences != 1,
                 "PVRDMA RNR wait did not retain its WQE lease/budget");
        postReliabilityReceive(Length);
        panic_if(!testLink->release({Direction::Int0ToInt1,
                     Opcode::SendMiddle, Syndrome::Ack, 0x101}) ||
                     !testLink->release({Direction::Int0ToInt1,
                         Opcode::SendLast, Syndrome::Ack, 0x102}),
                 "PVRDMA stale continuation frames were not releasable");
        busyPolls = 0;
        timingStage = TimingStage::ReviewRnrStale;
        schedule(testEvent, curTick() + sim_clock::as_int::ns);
        return;
      case TimingStage::ReviewRnrStale:
        if (testLink->heldPackets() != 1) {
            panic_if(++busyPolls > 200000,
                     "PVRDMA stale continuation NAKs were not emitted");
            schedule(testEvent, curTick() + sim_clock::as_int::ns);
            return;
        }
        panic_if(!rdma->requesters[1].rnrWait ||
                     !rdma->requesters[1].timer->scheduled() ||
                     rdma->requesters[1].entries.size() != 1 ||
                     rdma->requesters[1].entries.front().rnrRetryRemaining != 1 ||
                     rdma->memoryRegions.entries[1].activeReferences != 1 ||
                     !testLink->release({Direction::Int1ToInt0,
                         Opcode::Acknowledge, Syndrome::SequenceNak,
                         0x100}),
                 "PVRDMA RNR wait did not retain stale wire NAKs");
        timingStage = TimingStage::ReviewInject;
        schedule(testEvent, curTick() + sim_clock::as_int::ns);
        return;
      case TimingStage::ReviewInject:
        panic_if(!rdma->requesters[1].rnrWait ||
                     !rdma->requesters[1].timer->scheduled() ||
                     rdma->requesters[1].entries.size() != 1 ||
                     rdma->requesters[1].entries.front().rnrRetryRemaining != 1 ||
                     rdma->memoryRegions.entries[1].activeReferences != 1 ||
                     testLink->heldPackets() || testLink->pendingRules(),
                 "PVRDMA stale continuation NAK overrode RNR wait");
        timingStage = TimingStage::ReviewVerify;
        schedule(testEvent, curTick() + microseconds(5000));
        return;
      case TimingStage::ReviewVerify: {
        const auto send = read<pvrdma::CompletionQueueElement>(PairSenderCqe);
        const auto receive = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe);
        const uint32_t expected = static_cast<uint32_t>(zero ?
            pvrdma::CompletionStatus::RnrRetryExceededError :
            pvrdma::CompletionStatus::Success);
        panic_if(rdma->queuePairs.entries[1].sqConsumerHead != 1 ||
                     rdma->completionQueues.entries[1].producerTail != 1 ||
                     letoh(send.workRequestId) != 0x8000 ||
                     letoh(send.status) != expected ||
                     rdma->queuePairs.entries[1].state !=
                         (zero ? pvrdma::QpState::Error :
                                 pvrdma::QpState::ReadyToSend) ||
                     peerRdma->queuePairs.entries[1].rqConsumerHead !=
                         (zero ? 0 : 1) ||
                     peerRdma->completionQueues.entries[1].producerTail !=
                         (zero ? 0 : 1) ||
                     (!zero &&
                      (letoh(receive.workRequestId) != 0x9000 ||
                       letoh(receive.status) != 0 ||
                       letoh(receive.byteLength) != Length ||
                       rdma->queuePairs.entries[1].attributes.sendPsn !=
                           0x103 ||
                       peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                           0x103 ||
                       !rdma->transportStats.txRetransmittedSegmentsAccepted
                            .value())) ||
                     (zero &&
                      (rdma->queuePairs.entries[1].attributes.sendPsn !=
                           0x100 ||
                       peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                           0x100 ||
                       rdma->queueStats.cqErrorPublished.value() != 1)) ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     !rdma->requesters[1].entries.empty() || rdma->requesters[1].open ||
                     rdma->requesters[1].retrying || rdma->requesters[1].rnrWait ||
                     rdma->requesters[1].timer->scheduled() ||
                     rdma->transportActive() || peerRdma->transportActive() ||
                     rdma->drain() != DrainState::Drained ||
                     peerRdma->drain() != DrainState::Drained ||
                     testLink->heldPackets() || testLink->pendingRules() ||
                     testLink->drain() != DrainState::Drained ||
                     rdma->queueStats.conservationViolations.value() ||
                     peerRdma->queueStats.conservationViolations.value(),
                 "PVRDMA multisegment RNR completion/accounting mismatch");
        inform("PVRDMA multisegment RNR review test passed");
        exitSimLoop("PVRDMA transport review test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA transport review RNR stage");
    }
}

void
PvrdmaTester::runReliabilityPair()
{
    static constexpr std::array<uint32_t, 7> Lengths =
        {0, 1, Mtu - 1, Mtu, Mtu + 1, MaxCaseLength, 2 * Mtu + 1};
    using Direction = PvrdmaTestLink::Direction;
    using FrameId = PvrdmaTestLink::FrameId;
    const auto frame_id = [](Direction direction,
                             pvrdma::rocev2::Opcode opcode, uint32_t psn,
                             pvrdma::rocev2::Syndrome syndrome =
                                 pvrdma::rocev2::Syndrome::Ack) {
        return FrameId{direction, opcode, syndrome, psn};
    };

    switch (timingStage) {
      case TimingStage::Configure:
        setupReliabilityPair();
        reliabilityCase = 0;
        postReliabilityReceive(Lengths[reliabilityCase]);
        timingStage = TimingStage::ReliabilityPostSq;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      case TimingStage::ReliabilityPostSq: {
        const uint32_t length = Lengths[reliabilityCase];
        auto &send_qp = rdma->queuePairs.entries[1];
        auto &recv_qp = peerRdma->queuePairs.entries[1];
        if (reliabilityCase == 4) {
            send_qp.attributes.sendPsn = 0x00ffffff;
            recv_qp.attributes.receivePsn = 0x00ffffff;
        }
        const uint32_t psn = send_qp.attributes.sendPsn;
        if (reliabilityCase == 0) {
            testLink->dropOnce(frame_id(Direction::Int0ToInt1,
                pvrdma::rocev2::Opcode::SendOnly, psn));
        } else if (reliabilityCase == 1) {
            reliabilityRxDmasBefore = receivePayloadDmas(*peerRdma);
            testLink->duplicateOnce(frame_id(Direction::Int0ToInt1,
                pvrdma::rocev2::Opcode::SendOnly, psn));
        } else if (reliabilityCase == 2) {
            recv_qp.attributes.minRnrTimer = 5;
        } else if (reliabilityCase == 3) {
            testLink->holdOnce(frame_id(Direction::Int1ToInt0,
                pvrdma::rocev2::Opcode::Acknowledge, psn));
        } else if (reliabilityCase == 4) {
            testLink->duplicateOnce(frame_id(Direction::Int1ToInt0,
                pvrdma::rocev2::Opcode::Acknowledge, psn));
        } else if (reliabilityCase == 5) {
            testLink->dropOnce(frame_id(Direction::Int0ToInt1,
                pvrdma::rocev2::Opcode::SendMiddle,
                pvrdma::advancePsn(pvrdma::advancePsn(psn))));
            testLink->dropOnce(frame_id(Direction::Int0ToInt1,
                pvrdma::rocev2::Opcode::SendLast,
                (psn + 4) & pvrdma::rocev2::Field24Mask));
        } else if (reliabilityCase == 6) {
            for (int retry = 0; retry < 3; ++retry)
                testLink->dropOnce(frame_id(Direction::Int0ToInt1,
                    pvrdma::rocev2::Opcode::SendMiddle,
                    pvrdma::advancePsn(psn)));
        }
        postReliabilitySend(length);
        timingStage = reliabilityCase == 2 ?
            TimingStage::ReliabilityRnrPostRq :
            reliabilityCase == 3 ?
                TimingStage::ReliabilityDeadlineRelease :
                TimingStage::ReliabilityVerify;
        schedule(testEvent, curTick() +
            microseconds(reliabilityCase == 2 ? 40 :
                reliabilityCase == 3 ? 50 :
                reliabilityCase == 6 ? 7000 : 3000));
        return;
      }
      case TimingStage::ReliabilityRnrPostRq:
        panic_if(!rdma->requesters[1].timer->scheduled() ||
                     rdma->drain() != DrainState::Draining ||
                     !rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences,
                 "PVRDMA RNR timer was not drain-visible");
        postReliabilityReceive(Lengths[reliabilityCase]);
        timingStage = TimingStage::ReliabilityVerify;
        schedule(testEvent, curTick() + microseconds(3000));
        return;
      case TimingStage::ReliabilityDeadlineRelease: {
        const auto &qp = rdma->queuePairs.entries[1];
        const PvrdmaTestLink::FrameId ack{
            Direction::Int1ToInt0, pvrdma::rocev2::Opcode::Acknowledge,
            pvrdma::rocev2::Syndrome::Ack, qp.attributes.sendPsn};
        panic_if(!rdma->requesters[1].timer->scheduled() ||
                     !testLink->releaseAt(
                         ack, rdma->requesters[1].timer->when()),
                 "PVRDMA exact-deadline ACK setup failed");
        timingStage = TimingStage::ReliabilityVerify;
        schedule(testEvent, rdma->requesters[1].timer->when() +
            microseconds(100));
        return;
      }
      case TimingStage::ReliabilityVerify: {
        const uint32_t length = Lengths[reliabilityCase];
        if (reliabilityCase == 6) {
            const auto error = read<pvrdma::CompletionQueueElement>(
                PairSenderCqe + reliabilityCase * pvrdma::CqeSize);
            const auto receive_error = read<pvrdma::CompletionQueueElement>(
                PairReceiverCqe + reliabilityCase * pvrdma::CqeSize);
            panic_if(rdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::Error ||
                     peerRdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::Error ||
                     rdma->queuePairs.entries[1].sqConsumerHead !=
                         reliabilityCase + 1 ||
                     peerRdma->queuePairs.entries[1].rqConsumerHead !=
                         reliabilityCase + 1 ||
                     rdma->completionQueues.entries[1].producerTail !=
                         reliabilityCase + 1 ||
                     peerRdma->completionQueues.entries[1].producerTail !=
                         reliabilityCase + 1 ||
                     rdma->queuePairs.entries[1].attributes.sendPsn != 7 ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         7 ||
                     letoh(error.workRequestId) !=
                         0x8000 + reliabilityCase ||
                     letoh(error.status) != 12 ||
                     letoh(receive_error.workRequestId) !=
                         0x9000 + reliabilityCase ||
                     letoh(receive_error.status) != 2 ||
                     letoh(receive_error.byteLength) != pvrdma::FixedMtu ||
                     letoh(receive_error.sourceQp) != 1 ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     rdma->transportActive() || peerRdma->transportActive() ||
                     rdma->drain() != DrainState::Drained ||
                     peerRdma->drain() != DrainState::Drained ||
                     testLink->drain() != DrainState::Drained ||
                     rdma->queueStats.cqErrorPublished.value() != 1 ||
                     peerRdma->queueStats.cqErrorPublished.value() != 1 ||
                     rdma->queueStats.conservationViolations.value() ||
                     peerRdma->queueStats.conservationViolations.value() ||
                     (rdma->transportWindowSegments > 1 &&
                      (!rdma->transportStats.txRetransmittedSegmentsAccepted
                            .value() ||
                       !peerRdma->transportStats.rxDuplicateDataFrames.value() ||
                       !peerRdma->transportStats.rxOutOfOrderDataFrames.value() ||
                       rdma->transportStats.txMaxSegmentsInFlight.value() >
                           rdma->transportWindowSegments ||
                       rdma->transportStats.txSegmentsInFlightAtReset.value() +
                               rdma->transportStats.txNewDataSegmentsAccepted
                                   .value() !=
                           rdma->transportStats.txSegmentsAcknowledged.value() +
                               rdma->transportStats.txSegmentsAbandoned.value() +
                               rdma->transportStats.txSegmentsInFlight.value() ||
                       peerRdma->transportStats.rxQueuedSegmentsAtReset.value() +
                               peerRdma->transportStats.rxSegmentsEnqueued
                                   .value() !=
                           peerRdma->transportStats.rxSegmentsDequeued.value() +
                               peerRdma->transportStats.rxSegmentsDiscarded
                                   .value() +
                               peerRdma->transportStats.rxQueuedSegments
                                   .value())),
                     "PVRDMA retry exhaustion mismatch case %u",
                     reliabilityCase);
            pvrdma::CommandRequest request{};
            request.header.command = htole(static_cast<uint32_t>(
                pvrdma::Command::ModifyQp));
            request.modifyQp.qpHandle = htole(uint32_t{1});
            request.modifyQp.attributeMask = htole(pvrdma::QpAttrState);
            request.modifyQp.attributes.qpState =
                pvrdma::QpState::Reset;
            pvrdma::CommandResponse response{};
            panic_if(pvrdma::detail::modifyQp(
                         request, response, rdma->queuePairs).error ||
                     pvrdma::detail::modifyQp(
                         request, response, peerRdma->queuePairs).error ||
                     rdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::Reset ||
                     peerRdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::Reset ||
                     rdma->queuePairs.entries[1].finalReplay.valid ||
                     peerRdma->queuePairs.entries[1].finalReplay.valid,
                     "PVRDMA Error-to-Reset recovery failed");
            inform("PVRDMA segmented reliability pair test passed");
            exitSimLoop("PVRDMA reliability pair test passed");
            return;
        }
        const auto received = read<std::array<uint8_t, MaxCaseLength>>(
            PairReceiverPayload);
        for (size_t i = 0; i < length; ++i)
            panic_if(received[i] !=
                         static_cast<uint8_t>(i ^ reliabilityCase ^ 0x5a),
                     "PVRDMA reliability payload mismatch case %u byte %u",
                     reliabilityCase, i);
        uint16_t segments = 0;
        panic_if(!pvrdma::segmentGeometry(length, segments),
                 "PVRDMA reliability test length was not segmentable");
        const auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
        const auto receiver_ring = read<pvrdma::RingState>(PairReceiverQp);
        const auto sender_cq = read<pvrdma::Ring>(PairSenderCq +
            offsetof(pvrdma::RingState, rx));
        const auto receiver_cq = read<pvrdma::Ring>(PairReceiverCq +
            offsetof(pvrdma::RingState, rx));
        panic_if(letoh(sender_ring.tx.consumerHead) !=
                         rdma->queuePairs.entries[1].sqConsumerHead ||
                     letoh(receiver_ring.rx.consumerHead) !=
                         peerRdma->queuePairs.entries[1].rqConsumerHead ||
                     rdma->queuePairs.entries[1].sqConsumerHead !=
                         reliabilityCase + 1 ||
                     peerRdma->queuePairs.entries[1].rqConsumerHead !=
                         reliabilityCase + 1 ||
                     letoh(sender_cq.producerTail) != reliabilityCase + 1 ||
                     letoh(receiver_cq.producerTail) != reliabilityCase + 1 ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     rdma->transportActive() || peerRdma->transportActive() ||
                     testLink->drain() != DrainState::Drained ||
                     rdma->queueStats.conservationViolations.value() ||
                     peerRdma->queueStats.conservationViolations.value() ||
                     !peerRdma->queuePairs.entries[1].finalReplay.valid ||
                     peerRdma->queuePairs.entries[1].finalReplay.finalOpcode !=
                         pvrdma::sendOpcode(segments - 1, segments) ||
                     (reliabilityCase == 1 &&
                      receivePayloadDmas(*peerRdma) !=
                          reliabilityRxDmasBefore + 1) ||
                     (reliabilityCase == 4 &&
                      (rdma->queuePairs.entries[1].attributes.sendPsn != 1 ||
                       peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                           1)),
                 "PVRDMA reliability accounting mismatch case %u",
                 reliabilityCase);
        if (reliabilityCase == 1) {
            const auto replay = peerRdma->queuePairs.entries[1].finalReplay;
            const pvrdma::rocev2::MacAddress changed_mac =
                {0x02, 0, 0, 0, 0, 3};
            write(PeerRegisterBarAddress + pvrdma::RegMacHigh,
                  htole(uint32_t{0x0300}), MmioFlags);
            const uint8_t payload = 0x5b;
            pvrdma::rocev2::Packet frame;
            frame.sourceMac = replay.remoteMac;
            frame.destinationMac = changed_mac;
            frame.sourceGid = replay.remoteGid;
            frame.destinationGid = replay.localGid;
            frame.opcode = replay.finalOpcode;
            frame.destinationQpn = replay.localQpn;
            frame.psn = replay.finalPsn;
            frame.trafficClass = TestTrafficClass;
            frame.flowLabel = TestFlowLabel;
            frame.hopLimit = TestHopLimit;
            frame.sourcePort = pvrdma::rocev2::udpSourcePort(
                frame.flowLabel, replay.remoteQpn, replay.localQpn);
            frame.payload = {&payload, 1};
            const size_t size = pvrdma::rocev2::encodedSize(frame);
            auto packet = std::make_shared<EthPacketData>(size);
            const auto encoded = pvrdma::rocev2::encode(
                frame, {packet->data, packet->bufLength});
            panic_if(!encoded, "PVRDMA mutated-MAC replay failed encode");
            packet->length = packet->simLength = encoded.size;
            // A replay to the mutated MAC is not a duplicate of the
            // committed SEND: it must not be re-acknowledged.
            const auto duplicates =
                peerRdma->transportStats.rxDuplicateDataFrames.value();
            panic_if(!peerRdma->recvTransportPacket(packet) ||
                         peerRdma->transportStats.rxDuplicateDataFrames
                                 .value() != duplicates ||
                         peerRdma->responders[1].control.pending ||
                         replay.localMac == changed_mac,
                     "PVRDMA replay accepted a mutated local MAC");
            peerRdma->pendingErrorPacket.reset();
            write(PeerRegisterBarAddress + pvrdma::RegMacHigh,
                  htole(uint32_t{0x0200}), MmioFlags);
        }
        if (++reliabilityCase == Lengths.size()) {
            inform("PVRDMA segmented reliability pair test passed");
            exitSimLoop("PVRDMA reliability pair test passed");
            return;
        }
        if (reliabilityCase != 2 && reliabilityCase <= 6)
            postReliabilityReceive(Lengths[reliabilityCase]);
        timingStage = TimingStage::ReliabilityPostSq;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      }
      default:
        panic("Invalid PVRDMA reliability stage");
    }
}

void
PvrdmaTester::runReliabilityRnrPair()
{
    switch (timingStage) {
      case TimingStage::Configure:
        setupReliabilityPair();
        reliabilityCase = 0;
        rdma->queuePairs.entries[1].attributes.rnrRetry = 0;
        timingStage = TimingStage::ReliabilityPostSq;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      case TimingStage::ReliabilityPostSq:
        postReliabilitySend(64);
        timingStage = TimingStage::ReliabilityVerify;
        schedule(testEvent, curTick() + microseconds(3000));
        return;
      case TimingStage::ReliabilityVerify: {
        const auto error = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe);
        panic_if(rdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::Error ||
                     rdma->queuePairs.entries[1].sqConsumerHead != 1 ||
                     peerRdma->queuePairs.entries[1].rqConsumerHead != 0 ||
                     rdma->completionQueues.entries[1].producerTail != 1 ||
                     peerRdma->completionQueues.entries[1].producerTail != 0 ||
                     letoh(error.workRequestId) != 0x8000 ||
                     letoh(error.status) != 13 ||
                     rdma->queueStats.cqErrorPublished.value() != 1 ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     rdma->transportActive() || peerRdma->transportActive() ||
                     testLink->drain() != DrainState::Drained ||
                     rdma->queueStats.conservationViolations.value() ||
                     peerRdma->queueStats.conservationViolations.value(),
                 "PVRDMA RNR exhaustion mismatch");
        pvrdma::CommandRequest request{};
        request.header.command = htole(static_cast<uint32_t>(
            pvrdma::Command::ModifyQp));
        request.modifyQp.qpHandle = htole(uint32_t{1});
        request.modifyQp.attributeMask = htole(pvrdma::QpAttrState);
        request.modifyQp.attributes.qpState = pvrdma::QpState::Reset;
        pvrdma::CommandResponse response{};
        panic_if(pvrdma::detail::modifyQp(
                     request, response, rdma->queuePairs).error ||
                     rdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::Reset ||
                     rdma->queuePairs.entries[1].finalReplay.valid,
                 "PVRDMA RNR Error-to-Reset recovery failed");
        inform("PVRDMA RNR exhaustion reliability test passed");
        exitSimLoop("PVRDMA reliability RNR pair test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA RNR reliability stage");
    }
}

bool
PvrdmaTester::sendAwaitingAck(uint16_t acknowledged, uint16_t segments,
                             uint8_t retries) const
{
    const auto &entries = rdma->requesters[1].entries;
    if (entries.size() != 1)
        return false;
    const auto &send = entries.front();
    // The window caps how many segments past the acknowledged prefix are out.
    const uint32_t sent = std::min<uint32_t>(
        segments, acknowledged + rdma->transportWindowSegments);
    return send.leaseHeld && !send.failed &&
        send.ackedSegments == acknowledged && send.sentSegments == sent &&
        send.segmentCount == segments && send.retryRemaining == retries;
}

void
PvrdmaTester::holdContinuation(uint32_t initial_psn)
{
    using Direction = PvrdmaTestLink::Direction;
    using Opcode = pvrdma::rocev2::Opcode;
    using Syndrome = pvrdma::rocev2::Syndrome;
    // Holding an ACK stops only the reference sender. Hold the actual
    // continuation DATA to keep a pipelined three-segment receive partial.
    if (rdma->transportWindowSegments == 1) {
        testLink->holdOnce({Direction::Int1ToInt0, Opcode::Acknowledge,
                            Syndrome::Ack, initial_psn});
    } else {
        const uint32_t middle = pvrdma::advancePsn(initial_psn);
        testLink->holdOnce({Direction::Int0ToInt1, Opcode::SendMiddle,
                            Syndrome::Ack, middle});
        testLink->holdOnce({Direction::Int0ToInt1, Opcode::SendLast,
                            Syndrome::Ack, pvrdma::advancePsn(middle)});
    }
}

void
PvrdmaTester::releaseContinuation(uint32_t initial_psn)
{
    using Direction = PvrdmaTestLink::Direction;
    using Opcode = pvrdma::rocev2::Opcode;
    using Syndrome = pvrdma::rocev2::Syndrome;
    if (rdma->transportWindowSegments == 1) {
        panic_if(!testLink->release({Direction::Int1ToInt0,
                     Opcode::Acknowledge, Syndrome::Ack, initial_psn}),
                 "PVRDMA held continuation ACK was not releasable");
    } else {
        const uint32_t middle = pvrdma::advancePsn(initial_psn);
        panic_if(!testLink->release({Direction::Int0ToInt1,
                     Opcode::SendMiddle, Syndrome::Ack, middle}) ||
                     !testLink->release({Direction::Int0ToInt1,
                         Opcode::SendLast, Syndrome::Ack,
                         pvrdma::advancePsn(middle)}),
                 "PVRDMA held continuation DATA was not releasable");
    }
}

void
PvrdmaTester::runReliabilityTimeoutZeroPair()
{
    using Direction = PvrdmaTestLink::Direction;
    switch (timingStage) {
      case TimingStage::Configure: {
        setupReliabilityPair();
        reliabilityCase = 0;
        auto &qp = rdma->queuePairs.entries[1];
        qp.attributes.timeout = 0;
        testLink->dropOnce({Direction::Int0ToInt1,
            pvrdma::rocev2::Opcode::SendOnly,
            pvrdma::rocev2::Syndrome::Ack, qp.attributes.sendPsn});
        postReliabilitySend(64);
        timingStage = TimingStage::ReliabilityTimeoutZeroObserve;
        schedule(testEvent, curTick() + microseconds(100));
        return;
      }
      case TimingStage::ReliabilityTimeoutZeroObserve: {
        auto &qp = rdma->queuePairs.entries[1];
        panic_if(rdma->requesters[1].timer->scheduled() ||
                     !sendAwaitingAck(0, 1, 2) ||
                     rdma->requesters[1].retrying ||
                     qp.state != pvrdma::QpState::ReadyToSend ||
                     qp.sqConsumerHead ||
                     rdma->completionQueues.entries[1].producerTail ||
                     rdma->memoryRegions.entries[1].activeReferences != 1,
                 "PVRDMA timeout=0 armed or terminated under loss");
        reliabilityCase = 1;
        postReliabilitySend(64);
        timingStage = TimingStage::ReliabilityTimeoutZeroInject;
        schedule(testEvent, curTick() + microseconds(10));
        return;
      }
      case TimingStage::ReliabilityTimeoutZeroInject: {
        auto &qp = rdma->queuePairs.entries[1];
        // The NAK must follow the device's observation of the second SEND,
        // or the QP would already be in Error when its doorbell is read.
        panic_if(qp.sqProducerTail != 2,
                 "PVRDMA timeout=0 second SEND was not observed");
        // Inject the wire error through both implementations' response path,
        // rather than calling the reference sender's private failSend helper.
        pvrdma::rocev2::Packet error;
        error.opcode = pvrdma::rocev2::Opcode::Acknowledge;
        error.ackRequest = false;
        error.destinationQpn = qp.qpn;
        error.psn = qp.attributes.sendPsn;
        error.syndrome = pvrdma::rocev2::Syndrome::RemoteOperationNak;
        const pvrdma::rocev2::MacAddress sender = {0x02, 0, 0, 0, 0, 1};
        const pvrdma::rocev2::MacAddress receiver = {0x02, 0, 0, 0, 0, 2};
        panic_if(!rdma->recvTransportPacket(
                     rocePacket(error, receiver, sender)),
                 "PVRDMA timeout=0 remote operation NAK was rejected");
        timingStage = TimingStage::ReliabilityTimeoutZeroVerify;
        schedule(testEvent, curTick() + microseconds(100));
        return;
      }
      case TimingStage::ReliabilityTimeoutZeroVerify: {
        auto &qp = rdma->queuePairs.entries[1];
        const auto error = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe);
        const auto rings = read<pvrdma::RingState>(PairSenderQp);
        pvrdma::CommandRequest request{};
        request.header.command = htole(static_cast<uint32_t>(
            pvrdma::Command::ModifyQp));
        request.modifyQp.qpHandle = htole(uint32_t{1});
        request.modifyQp.attributeMask = htole(pvrdma::QpAttrState);
        request.modifyQp.attributes.qpState = pvrdma::QpState::Reset;
        pvrdma::CommandResponse response{};
        panic_if(qp.state != pvrdma::QpState::Error ||
                     qp.sqProducerTail != 2 || qp.sqConsumerHead != 1 ||
                     letoh(rings.tx.producerTail) != 2 ||
                     letoh(rings.tx.consumerHead) != 1 ||
                     rdma->completionQueues.entries[1].producerTail != 1 ||
                     letoh(error.workRequestId) != 0x8000 ||
                     letoh(error.status) != 11 || rdma->transportActive() ||
                     pvrdma::detail::modifyQp(
                         request, response, rdma->queuePairs).error ||
                     qp.state != pvrdma::QpState::Reset ||
                     qp.sqProducerTail || qp.sqConsumerHead,
                 "PVRDMA timeout=0 remote ERROR/reset recovery mismatch");
        inform("PVRDMA timeout=0 reliability test passed");
        exitSimLoop("PVRDMA reliability timeout-zero pair test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA timeout=0 reliability stage");
    }
}

void
PvrdmaTester::runReliabilityInvalidPair()
{
    using Opcode = pvrdma::rocev2::Opcode;
    static constexpr uint32_t Length = 2 * Mtu + 1;

    switch (timingStage) {
      case TimingStage::Configure:
        setupReliabilityPair();
        reliabilityCase = 0;
        rdma->queuePairs.entries[1].attributes.sendPsn =
            pvrdma::rocev2::Field24Mask;
        peerRdma->queuePairs.entries[1].attributes.receivePsn =
            pvrdma::rocev2::Field24Mask;
        postReliabilityReceive(Length);
        timingStage = TimingStage::ReliabilityPostSq;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      case TimingStage::ReliabilityPostSq: {
        const auto &qp = rdma->queuePairs.entries[1];
        holdContinuation(qp.attributes.sendPsn);
        postReliabilitySend(Length);
        timingStage = TimingStage::ReliabilityInvalidInject;
        schedule(testEvent, curTick() + microseconds(100));
        return;
      }
      case TimingStage::ReliabilityInvalidInject: {
        auto &receiver = *peerRdma;
        const size_t held = rdma->transportWindowSegments == 1 ? 1 : 2;
        // Partial: the first segment is accepted, the message is open.
        const uint32_t live =
            receiver.queuePairs.entries[1].attributes.receivePsn;
        panic_if(testLink->heldPackets() != held ||
                     !receiver.responders[1].inMessage ||
                     live != pvrdma::advancePsn(pvrdma::rocev2::Field24Mask),
                 "PVRDMA invalid continuation setup did not become partial");
        const uint8_t payload = 0x5a;
        pvrdma::rocev2::Packet frame;
        frame.opcode = Opcode::SendLast;
        frame.destinationQpn = 1;
        frame.psn = pvrdma::advancePsn(live);
        frame.payload = {&payload, 1};
        const pvrdma::rocev2::MacAddress sender_mac =
            {0x02, 0, 0, 0, 0, 1};
        const pvrdma::rocev2::MacAddress receiver_mac =
            {0x02, 0, 0, 0, 0, 2};
        auto packet = rocePacket(frame, sender_mac, receiver_mac);
        panic_if(!receiver.recvTransportPacket(std::move(packet)),
                 "PVRDMA out-of-order frame was not accepted");
        timingStage = TimingStage::ReliabilityInvalidVerify;
        schedule(testEvent, curTick() + microseconds(100));
        return;
      }
      case TimingStage::ReliabilityInvalidVerify: {
        if (!reliabilityCase++) {
            releaseContinuation(pvrdma::rocev2::Field24Mask);
            schedule(testEvent, curTick() + microseconds(20));
            return;
        }
        const auto send = read<pvrdma::CompletionQueueElement>(PairSenderCqe);
        const auto receive = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe);
        panic_if(rdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::ReadyToSend ||
                     rdma->queuePairs.entries[1].sqConsumerHead != 1 ||
                     peerRdma->queuePairs.entries[1].rqConsumerHead != 1 ||
                     rdma->completionQueues.entries[1].producerTail != 1 ||
                     peerRdma->completionQueues.entries[1].producerTail != 1 ||
                     letoh(send.status) || letoh(receive.status) ||
                     letoh(receive.sourceQp) != 1 ||
                     rdma->queuePairs.entries[1].attributes.sendPsn != 2 ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         2 ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     rdma->transportActive() || peerRdma->transportActive() ||
                     testLink->drain() != DrainState::Drained ||
                     rdma->queueStats.conservationViolations.value() ||
                     peerRdma->queueStats.conservationViolations.value(),
                 "PVRDMA sequence NAK retry mismatch");
        inform("PVRDMA sequence NAK reliability test passed");
        exitSimLoop("PVRDMA reliability invalid pair test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA invalid-continuation test stage");
    }
}

void
PvrdmaTester::runReliabilitySequencePair()
{
    using Direction = PvrdmaTestLink::Direction;
    using Opcode = pvrdma::rocev2::Opcode;
    using Syndrome = pvrdma::rocev2::Syndrome;
    const pvrdma::rocev2::MacAddress sender = {0x02, 0, 0, 0, 0, 1};
    const pvrdma::rocev2::MacAddress receiver = {0x02, 0, 0, 0, 0, 2};
    const auto sequence_nak = [&](uint32_t psn) {
        pvrdma::rocev2::Packet frame;
        frame.opcode = Opcode::Acknowledge;
        frame.ackRequest = false;
        frame.destinationQpn = 1;
        frame.psn = psn;
        frame.syndrome = Syndrome::SequenceNak;
        return rocePacket(frame, receiver, sender);
    };

    switch (timingStage) {
      case TimingStage::Configure:
        setupReliabilityPair();
        reliabilityCase = 0;
        busyPolls = 0;
        testLink->dropOnce({Direction::Int0ToInt1, Opcode::SendFirst,
                            Syndrome::Ack, 0x100});
        if (rdma->transportWindowSegments > 1) {
            testLink->dropOnce({Direction::Int0ToInt1, Opcode::SendMiddle,
                                Syndrome::Ack, 0x101});
            testLink->dropOnce({Direction::Int0ToInt1, Opcode::SendLast,
                                Syndrome::Ack, 0x102});
        }
        postReliabilitySend(2 * Mtu + 1);
        timingStage = TimingStage::ReliabilitySequenceFutureInject;
        schedule(testEvent, curTick() + microseconds(100));
        return;
      case TimingStage::ReliabilitySequenceFutureInject:
        panic_if(!sendAwaitingAck(0, 3, 2) ||
                     !rdma->recvTransportPacket(sequence_nak(
                         rdma->transportWindowSegments == 1 ? 0x102 : 0x104)),
                 "PVRDMA unsent-future sequence NAK setup failed");
        timingStage = TimingStage::ReliabilitySequenceFutureVerify;
        schedule(testEvent, curTick() + microseconds(100));
        return;
      case TimingStage::ReliabilitySequenceFutureVerify: {
        const auto error = read<pvrdma::CompletionQueueElement>(PairSenderCqe);
        auto &qp = rdma->queuePairs.entries[1];
        panic_if(qp.state != pvrdma::QpState::Error ||
                     qp.sqConsumerHead != 1 ||
                     rdma->completionQueues.entries[1].producerTail != 1 ||
                     letoh(error.workRequestId) != 0x8000 ||
                     letoh(error.status) != 21 ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     rdma->transportActive(),
                 "PVRDMA unsent-future sequence NAK skipped payload");

        pvrdma::CommandRequest request{};
        request.header.command = htole(static_cast<uint32_t>(
            pvrdma::Command::ModifyQp));
        request.modifyQp.qpHandle = htole(uint32_t{1});
        request.modifyQp.attributeMask = htole(pvrdma::QpAttrState);
        request.modifyQp.attributes.qpState = pvrdma::QpState::Reset;
        pvrdma::CommandResponse response{};
        panic_if(pvrdma::detail::modifyQp(
                     request, response, rdma->queuePairs).error,
                 "PVRDMA sequence retry QP reset failed");
        write(PairSenderQp, pvrdma::RingState{});
        qp.state = pvrdma::QpState::ReadyToSend;
        qp.attributes = {};
        qp.attributes.qpState = qp.attributes.currentQpState = qp.state;
        qp.attributes.pathMtu = pvrdma::Mtu::Mtu4096;
        qp.attributes.destinationQpNumber = 1;
        qp.attributes.qpAccessFlags = pvrdma::AccessLocalWrite;
        qp.attributes.sendPsn = 0x100;
        qp.attributes.receivePsn = 0x200;
        qp.attributes.portNumber = 1;
        qp.attributes.timeout = 8;
        qp.attributes.retryCount = 2;
        qp.attributes.rnrRetry = 2;
        qp.attributes.maxReadAtomic = 1;
        qp.attributes.addressHandle.portNumber = 1;
        qp.attributes.capabilities = qp.capabilities;
        std::copy(receiver.begin(), receiver.end(),
                  qp.attributes.addressHandle.destinationMac);
        reliabilityCase = 1;
        testLink->dropOnce({Direction::Int0ToInt1, Opcode::SendOnly,
                            Syndrome::Ack, 0x100});
        postReliabilitySend(64);
        timingStage = TimingStage::ReliabilitySequenceRetryInject;
        schedule(testEvent, curTick() + microseconds(100));
        return;
      }
      case TimingStage::ReliabilitySequenceRetryInject:
        panic_if(!sendAwaitingAck(0, 1, 2 - busyPolls),
                 "PVRDMA sequence restart was not awaiting response");
        if (busyPolls < 2) {
            testLink->dropOnce({Direction::Int0ToInt1, Opcode::SendOnly,
                                Syndrome::Ack, 0x100});
        }
        panic_if(!rdma->recvTransportPacket(sequence_nak(0x100)),
                 "PVRDMA sequence restart NAK was rejected");
        if (++busyPolls < 3) {
            timingStage = TimingStage::ReliabilitySequenceRetryInject;
            schedule(testEvent, curTick() + microseconds(100));
        } else {
            timingStage = TimingStage::ReliabilitySequenceRetryVerify;
            schedule(testEvent, curTick() + microseconds(100));
        }
        return;
      case TimingStage::ReliabilitySequenceRetryVerify: {
        const auto error = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe + pvrdma::CqeSize);
        const auto rings = read<pvrdma::RingState>(PairSenderQp);
        auto &qp = rdma->queuePairs.entries[1];
        panic_if(qp.state != pvrdma::QpState::Error ||
                     qp.sqConsumerHead != 1 ||
                     letoh(rings.tx.consumerHead) != 1 ||
                     rdma->completionQueues.entries[1].producerTail != 2 ||
                     letoh(error.workRequestId) != 0x8001 ||
                     letoh(error.status) != 12 ||
                     rdma->queueStats.cqErrorPublished.value() != 2 ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     rdma->transportActive() ||
                     testLink->pendingRules() ||
                     testLink->drain() != DrainState::Drained,
                 "PVRDMA restart NAK did not exhaust retry budget");
        inform("PVRDMA sequence NAK bounds/retry test passed");
        exitSimLoop("PVRDMA reliability sequence pair test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA sequence reliability stage");
    }
}

void
PvrdmaTester::runReliabilityUnrelatedPair()
{
    using Opcode = pvrdma::rocev2::Opcode;
    static constexpr uint32_t Length = 2 * Mtu + 1;
    static constexpr uint32_t UnrelatedPsn = 0x456;
    const pvrdma::rocev2::MacAddress sender_mac =
        {0x02, 0, 0, 0, 0, 1};
    const pvrdma::rocev2::MacAddress receiver_mac =
        {0x02, 0, 0, 0, 0, 2};

    switch (timingStage) {
      case TimingStage::Configure:
        setupReliabilityPair();
        reliabilityCase = 0;
        postReliabilityReceive(Length);
        timingStage = TimingStage::ReliabilityPostSq;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      case TimingStage::ReliabilityPostSq: {
        const auto &qp = rdma->queuePairs.entries[1];
        holdContinuation(qp.attributes.sendPsn);
        postReliabilitySend(Length);
        timingStage = TimingStage::ReliabilityUnrelatedInject;
        schedule(testEvent, curTick() + microseconds(100));
        return;
      }
      case TimingStage::ReliabilityUnrelatedInject: {
        auto &receiver = *peerRdma;
        const size_t held = rdma->transportWindowSegments == 1 ? 1 : 2;
        panic_if(testLink->heldPackets() != held ||
                     !receiver.responders[1].inMessage ||
                     receiver.queuePairs.entries[1].attributes.receivePsn !=
                         0x101,
                 "PVRDMA unrelated continuation setup did not become partial");
        const uint8_t payload = 0xa5;
        pvrdma::rocev2::Packet frame;
        frame.opcode = Opcode::SendOnly;
        frame.destinationQpn = 2;
        frame.psn = UnrelatedPsn;
        frame.payload = {&payload, 1};
        panic_if(!receiver.recvTransportPacket(
                     rocePacket(frame, sender_mac, receiver_mac)),
                 "PVRDMA unrelated continuation was not accepted");
        timingStage = TimingStage::ReliabilityUnrelatedVerify;
        schedule(testEvent, curTick() + microseconds(100));
        return;
      }
      case TimingStage::ReliabilityUnrelatedVerify: {
        const auto &receiver = *peerRdma;
        const size_t held = rdma->transportWindowSegments == 1 ? 1 : 2;
        // QP 1 still holds exactly its partial message: one accepted
        // full segment into one leased RQ WQE.
        const auto &responder = receiver.responders[1];
        const auto open = std::count_if(
            responder.entries.begin(), responder.entries.end(),
            [](const auto &entry) { return entry.assigned; });
        const auto *partial = open ? &*std::find_if(
            responder.entries.begin(), responder.entries.end(),
            [](const auto &entry) { return entry.assigned; }) : nullptr;
        panic_if(testLink->pendingRules() || testLink->heldPackets() != held ||
                     receiver.pendingErrorPacket ||
                     receiver.responders[2].control.pending ||
                     responder.control.pending || !responder.inMessage ||
                     open != 1 || partial->length != pvrdma::FixedMtu ||
                     partial->lastArrived || !partial->leaseHeld ||
                     receiver.queuePairs.entries[1].attributes.receivePsn !=
                         0x101 ||
                     receiver.memoryRegions.entries[1].activeReferences != 1 ||
                     receiver.queuePairs.entries[1].rqConsumerHead,
                 "PVRDMA unrelated continuation disturbed active receive");
        releaseContinuation(0x100);
        timingStage = TimingStage::ReliabilityUnrelatedComplete;
        schedule(testEvent, curTick() + microseconds(3000));
        return;
      }
      case TimingStage::ReliabilityUnrelatedComplete: {
        const auto received = read<std::array<uint8_t, Length>>(
            PairReceiverPayload);
        for (size_t i = 0; i < received.size(); ++i)
            panic_if(received[i] != static_cast<uint8_t>(i ^ 0x5a),
                     "PVRDMA unrelated continuation payload mismatch at %u",
                     i);
        const auto send = read<pvrdma::CompletionQueueElement>(PairSenderCqe);
        const auto receive = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe);
        panic_if(rdma->queuePairs.entries[1].sqConsumerHead != 1 ||
                     peerRdma->queuePairs.entries[1].rqConsumerHead != 1 ||
                     rdma->completionQueues.entries[1].producerTail != 1 ||
                     peerRdma->completionQueues.entries[1].producerTail != 1 ||
                     letoh(send.status) != 0 || letoh(receive.status) != 0 ||
                     letoh(receive.byteLength) != Length ||
                     rdma->queuePairs.entries[1].attributes.sendPsn != 0x103 ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         0x103 ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     rdma->transportActive() || peerRdma->transportActive() ||
                     testLink->drain() != DrainState::Drained,
                 "PVRDMA receive did not complete after unrelated DATA");
        inform("PVRDMA unrelated continuation reliability test passed");
        exitSimLoop("PVRDMA reliability unrelated pair test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA unrelated-continuation test stage");
    }
}

void
PvrdmaTester::runReliabilityCqPair()
{
    static constexpr uint32_t Length = Mtu + 1;

    switch (timingStage) {
      case TimingStage::Configure: {
        setupReliabilityPair();
        reliabilityCase = 0;
        postReliabilityReceive(Length);
        pvrdma::Ring blocked{};
        blocked.consumerHead = htole(uint32_t{7});
        write(PairReceiverCq + offsetof(pvrdma::RingState, rx), blocked);
        timingStage = TimingStage::ReliabilityPostSq;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      }
      case TimingStage::ReliabilityPostSq:
        postReliabilitySend(Length);
        timingStage = TimingStage::ReliabilityCqBlocked;
        schedule(testEvent, curTick() + microseconds(1500));
        return;
      case TimingStage::ReliabilityCqBlocked: {
        const auto received = read<std::array<uint8_t, Length>>(
            PairReceiverPayload);
        for (size_t i = 0; i < received.size(); ++i)
            panic_if(received[i] != static_cast<uint8_t>(i ^ 0x5a),
                     "PVRDMA CQ-backpressure payload mismatch at %u", i);
        const auto drain_state = peerRdma->drain();
        panic_if(!sendAwaitingAck(1, 2, 1) ||
                     peerRdma->cqEngines[1].stage !=
                         Pvrdma::CqEngine::Stage::Full ||
                     peerRdma->cqEngines[1].pending.size() != 1 ||
                     rdma->queuePairs.entries[1].sqConsumerHead != 0 ||
                     // The receive WQE retired before its held CQE.
                     peerRdma->queuePairs.entries[1].rqConsumerHead != 1 ||
                     rdma->completionQueues.entries[1].producerTail != 0 ||
                     peerRdma->completionQueues.entries[1].producerTail != 0 ||
                     rdma->queuePairs.entries[1].attributes.sendPsn != 0x101 ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         0x102 ||
                     rdma->memoryRegions.entries[1].activeReferences != 1 ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     drain_state != DrainState::Draining,
                 "PVRDMA duplicate final was not held behind receive CQ");
        write(PairReceiverCq + offsetof(pvrdma::RingState, rx),
              pvrdma::Ring{});
        write(PeerUarBarAddress + pvrdma::UarPageSize +
                  pvrdma::CqDoorbellOffset,
              htole(pvrdma::CqPollAction | 1), MmioFlags);
        timingStage = TimingStage::ReliabilityCqVerify;
        schedule(testEvent, curTick() + microseconds(100));
        return;
      }
      case TimingStage::ReliabilityCqVerify: {
        const auto send = read<pvrdma::CompletionQueueElement>(PairSenderCqe);
        const auto receive = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe);
        panic_if(rdma->queuePairs.entries[1].sqConsumerHead != 1 ||
                     peerRdma->queuePairs.entries[1].rqConsumerHead != 1 ||
                     rdma->completionQueues.entries[1].producerTail != 1 ||
                     peerRdma->completionQueues.entries[1].producerTail != 1 ||
                     letoh(send.workRequestId) != 0x8000 ||
                     letoh(send.status) != 0 ||
                     letoh(receive.workRequestId) != 0x9000 ||
                     letoh(receive.status) != 0 ||
                     letoh(receive.byteLength) != Length ||
                     rdma->queuePairs.entries[1].attributes.sendPsn != 0x102 ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         0x102 ||
                     !peerRdma->queuePairs.entries[1].finalReplay.valid ||
                     peerRdma->queuePairs.entries[1].finalReplay.finalOpcode !=
                         pvrdma::rocev2::Opcode::SendLast ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     rdma->transportActive() || peerRdma->transportActive() ||
                     testLink->drain() != DrainState::Drained ||
                     rdma->queueStats.conservationViolations.value() ||
                     peerRdma->queueStats.conservationViolations.value(),
                 "PVRDMA receive-CQ retry/replay recovery mismatch");
        inform("PVRDMA receive-CQ reliability test passed");
        exitSimLoop("PVRDMA reliability CQ pair test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA receive-CQ test stage");
    }
}

void
PvrdmaTester::runReliabilityCqAbortPair()
{
    using Opcode = pvrdma::rocev2::Opcode;
    static constexpr uint32_t Length = pvrdma::FixedMtu;
    const pvrdma::rocev2::MacAddress sender = {0x02, 0, 0, 0, 0, 1};
    const pvrdma::rocev2::MacAddress receiver = {0x02, 0, 0, 0, 0, 2};
    switch (timingStage) {
      case TimingStage::Configure:
        setupReliabilityPair();
        postReliabilityReceive(Length);
        timingStage = TimingStage::ReliabilityCqBlocked;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      case TimingStage::ReliabilityCqBlocked: {
        std::array<uint8_t, Length> payload{};
        pvrdma::rocev2::Packet first;
        first.opcode = Opcode::SendFirst;
        first.destinationQpn = 1;
        first.psn = 0x100;
        first.payload = {payload.data(), payload.size()};
        panic_if(!peerRdma->recvTransportPacket(
                     rocePacket(first, sender, receiver)),
                 "PVRDMA late-overflow FIRST was rejected");
        timingStage = TimingStage::ReliabilityCqAbortHeld;
        schedule(testEvent, curTick() + microseconds(1));
        return;
      }
      case TimingStage::ReliabilityCqAbortHeld: {
        const auto &responder = peerRdma->responders[1];
        if (!responder.inMessage || receivePayloadDmas(*peerRdma) != 1 ||
            peerRdma->transportStats.rxNewDataSegmentsCommitted.value() != 1) {
            schedule(testEvent, curTick() + microseconds(1));
            return;
        }
        panic_if(responder.entries.empty() ||
                     !responder.entries.front().leaseHeld ||
                     !responder.idleTimer->scheduled(),
                 "PVRDMA late-overflow FIRST did not become partial");
        const uint8_t payload = 0x5a;
        pvrdma::rocev2::Packet last;
        last.opcode = Opcode::SendLast;
        last.destinationQpn = 1;
        last.psn = 0x101;
        last.payload = {&payload, 1};
        panic_if(!peerRdma->recvTransportPacket(
                     rocePacket(last, sender, receiver)),
                 "PVRDMA late-overflow LAST was rejected");
        timingStage = TimingStage::ReliabilityCqAbortVerify;
        schedule(testEvent, curTick() + microseconds(100));
        return;
      }
      case TimingStage::ReliabilityCqAbortVerify: {
        const auto error = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe);
        const auto rings = read<pvrdma::RingState>(PairReceiverQp);
        const auto cq = read<pvrdma::Ring>(PairReceiverCq +
            offsetof(pvrdma::RingState, rx));
        auto &qp = peerRdma->queuePairs.entries[1];
        panic_if(qp.state != pvrdma::QpState::Error ||
                     qp.rqConsumerHead != 1 ||
                     letoh(rings.rx.consumerHead) != 1 ||
                     peerRdma->completionQueues.entries[1].producerTail != 1 ||
                     letoh(cq.producerTail) != 1 ||
                     letoh(error.workRequestId) != 0x9000 ||
                     letoh(error.opcode) != 128 ||
                     letoh(error.status) != 1 ||
                     // Error byte_len is undefined in verbs; the model
                     // counts bytes through the failing segment.
                     letoh(error.byteLength) != Length + 1 ||
                     letoh(error.sourceQp) != 1 || qp.finalReplay.valid ||
                     qp.responderMsn ||
                     receivePayloadDmas(*peerRdma) != 1 ||
                     peerRdma->queueStats.rqConsumed.value() != 1 ||
                     peerRdma->queueStats.cqErrorPublished.value() != 1 ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->responders[1].idleTimer->scheduled() ||
                     peerRdma->transportActive() ||
                     peerRdma->queueStats.conservationViolations.value(),
                 "PVRDMA late receive overflow did not retire the RQ");
        pvrdma::CommandRequest request{};
        request.header.command = htole(static_cast<uint32_t>(
            pvrdma::Command::ModifyQp));
        request.modifyQp.qpHandle = htole(uint32_t{1});
        request.modifyQp.attributeMask = htole(pvrdma::QpAttrState);
        request.modifyQp.attributes.qpState = pvrdma::QpState::Reset;
        pvrdma::CommandResponse response{};
        panic_if(pvrdma::detail::modifyQp(
                     request, response, peerRdma->queuePairs).error ||
                     qp.state != pvrdma::QpState::Reset ||
                     qp.rqProducerTail || qp.rqConsumerHead ||
                     qp.finalReplay.valid,
                 "PVRDMA receive-error QP reset failed");
        inform("PVRDMA late receive capacity failure test passed");
        exitSimLoop("PVRDMA reliability CQ abort pair test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA late receive capacity stage");
    }
}

void
PvrdmaTester::runTerminalBackpressurePair()
{
    using Opcode = pvrdma::rocev2::Opcode;
    static constexpr uint32_t Length = pvrdma::FixedMtu;
    static constexpr uint64_t Marker = 0xfeedfacecafebeef;
    const bool overflow = testMode.find("overflow") != std::string::npos;
    const bool reset = testMode.find("terminal-reset") !=
        std::string::npos;
    const bool checkpoint = testMode == "checkpoint-terminal-drain-save";
    const pvrdma::rocev2::MacAddress sender = {0x02, 0, 0, 0, 0, 1};
    const pvrdma::rocev2::MacAddress receiver = {0x02, 0, 0, 0, 0, 2};

    switch (timingStage) {
      case TimingStage::Configure: {
        setupReliabilityPair();
        auto &cq = peerRdma->completionQueues.entries[1];
        cq.producerTail = cq.cqe;
        cq.consumerHead = 0;
        pvrdma::Ring full{};
        full.producerTail = htole(cq.cqe);
        write(PairReceiverCq + offsetof(pvrdma::RingState, rx), full);
        pvrdma::CompletionQueueElement marker{};
        marker.workRequestId = htole(Marker);
        write(PairReceiverCqe, marker);
        peerRdma->queueStatsReset();
        reliabilityCase = 0;
        busyPolls = 0;
        postReliabilityReceive(overflow ? Length : Length + 1);
        timingStage = TimingStage::TerminalInject;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      }
      case TimingStage::TerminalInject: {
        if (peerRdma->queuePairs.entries[1].rqProducerTail != 1) {
            panic_if(++busyPolls > 10000,
                     "PVRDMA terminal RQ observation timed out");
            schedule(testEvent, curTick() + microseconds(1));
            return;
        }
        std::array<uint8_t, Length> payload{};
        pvrdma::rocev2::Packet first;
        first.opcode = Opcode::SendFirst;
        first.destinationQpn = 1;
        first.psn = 0x100;
        first.payload = {payload.data(), payload.size()};
        panic_if(!peerRdma->recvTransportPacket(
                     rocePacket(first, sender, receiver)),
                 "PVRDMA terminal FIRST was rejected");
        busyPolls = 0;
        timingStage = TimingStage::TerminalPartial;
        schedule(testEvent, curTick() + microseconds(1));
        return;
      }
      case TimingStage::TerminalPartial: {
        const auto &responder = peerRdma->responders[1];
        if (!responder.inMessage ||
            peerRdma->transportStats.rxNewDataSegmentsCommitted.value() != 1) {
            panic_if(++busyPolls > 10000,
                     "PVRDMA terminal partial receive timed out");
            schedule(testEvent, curTick() + microseconds(1));
            return;
        }
        panic_if(responder.entries.empty() ||
                     !responder.entries.front().leaseHeld ||
                     !responder.idleTimer->scheduled() ||
                     peerRdma->memoryRegions.entries[1].activeReferences != 1,
                 "PVRDMA terminal receive did not hold its MR");
        if (overflow) {
            const uint8_t payload = 0x5a;
            pvrdma::rocev2::Packet last;
            last.opcode = Opcode::SendLast;
            last.destinationQpn = 1;
            last.psn = 0x101;
            last.payload = {&payload, 1};
            panic_if(!peerRdma->recvTransportPacket(
                         rocePacket(last, sender, receiver)),
                     "PVRDMA terminal overflow LAST was rejected");
            schedule(testEvent, curTick() + microseconds(100));
        } else {
            schedule(testEvent, responder.idleTimer->when() +
                microseconds(100));
        }
        timingStage = TimingStage::TerminalBackpressured;
        return;
      }
      case TimingStage::TerminalBackpressured: {
        const auto rings = read<pvrdma::RingState>(PairReceiverQp);
        const auto cq_ring = read<pvrdma::Ring>(PairReceiverCq +
            offsetof(pvrdma::RingState, rx));
        const auto marker = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe);
        const auto &qp = peerRdma->queuePairs.entries[1];
        const auto &cq = peerRdma->completionQueues.entries[1];
        const uint32_t cq_depth = cq.cqe;
        const auto &engine = peerRdma->cqEngines[1];
        const auto &responder = peerRdma->responders[1];
        panic_if(engine.stage != Pvrdma::CqEngine::Stage::Full ||
                     engine.pending.size() != 1 ||
                     engine.pending.front().record.status !=
                         (overflow ?
                              pvrdma::CompletionStatus::LocalLengthError :
                              pvrdma::CompletionStatus::
                                  LocalQpOperationError) ||
                     !responder.entries.empty() ||
                     !peerRdma->backpressureOnly() ||
                     peerRdma->responders[1].idleTimer->scheduled() ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->dmaPending() || peerRdma->dmaOutstanding ||
                     qp.state != pvrdma::QpState::Error ||
                     qp.rqConsumerHead != 1 ||
                     letoh(rings.rx.consumerHead) != 1 ||
                     cq.producerTail != cq.cqe || cq.consumerHead ||
                     letoh(cq_ring.producerTail) != cq.cqe ||
                     letoh(cq_ring.consumerHead) ||
                     letoh(marker.workRequestId) != Marker ||
                     peerRdma->queueStats.rqConsumed.value() != 1 ||
                     peerRdma->queueStats.cqPublished.value() ||
                     peerRdma->queueStats.cqErrorPublished.value() ||
                     peerRdma->queueStats.cqPublicationBackpressured.value() !=
                         1 ||
                     peerRdma->queueStats.conservationViolations.value(),
                 "PVRDMA terminal receive did not backpressure cleanly");

        if (checkpoint) {
            for (auto *device : {rdma, peerRdma}) {
                device->regs.dsrAddress = DsrAddress;
                device->regs.control = static_cast<uint32_t>(
                    pvrdma::DeviceControl::Activate);
                device->commandSlotAddress = CommandAddress;
                device->responseSlotAddress = ResponseAddress;
            }
            inform("PVRDMA terminal receive checkpoint is backpressured");
            exitSimLoop("PVRDMA terminal drain checkpoint save ready");
            return;
        }
        if (reset) {
            write(PeerRegisterBarAddress + pvrdma::RegControl,
                  htole(static_cast<uint32_t>(
                      pvrdma::DeviceControl::Reset)), MmioFlags);
            const auto reset_rings = read<pvrdma::RingState>(PairReceiverQp);
            const auto reset_cq = read<pvrdma::Ring>(PairReceiverCq +
                offsetof(pvrdma::RingState, rx));
            const auto reset_marker = read<pvrdma::CompletionQueueElement>(
                PairReceiverCqe);
            panic_if(peerRdma->controlState !=
                             pvrdma::ControlState::Unconfigured ||
                         peerRdma->regs.error ||
                         peerRdma->regs.control != static_cast<uint32_t>(
                             pvrdma::DeviceControl::Reset) ||
                         peerRdma->memoryRegions.entries[1].valid ||
                         peerRdma->memoryRegions.entries[1].activeReferences ||
                         peerRdma->completionQueues.entries[1].valid ||
                         peerRdma->queuePairs.entries[1].valid ||
                         peerRdma->transportActive() ||
                         peerRdma->rxBufferedSegments ||
                         peerRdma->pendingErrorPacket ||
                         peerRdma->datapathEvent.scheduled() ||
                         letoh(reset_rings.rx.consumerHead) != 1 ||
                         letoh(reset_cq.producerTail) != cq_depth ||
                         letoh(reset_marker.workRequestId) != Marker ||
                         peerRdma->queueStats.rqAvailable.value() ||
                         peerRdma->queueStats.cqOutstanding.value() ||
                         peerRdma->queueStats.rqResetDiscarded.value() ||
                         peerRdma->queueStats.cqResetDiscarded.value() !=
                             cq_depth ||
                         peerRdma->queueStats.cqPublished.value() ||
                         peerRdma->queueStats.cqErrorPublished.value() ||
                         peerRdma->queueStats.conservationViolations.value() ||
                         peerRdma->drain() != DrainState::Drained,
                     "PVRDMA terminal receive reset escape mismatch");
            inform("PVRDMA terminal receive reset test passed");
            exitSimLoop("PVRDMA terminal reset test passed");
            return;
        }

        // Drain drops only the error CQE; the WQE retired before it.
        const auto drained = peerRdma->drain();
        panic_if((drained != DrainState::Drained &&
                  drained != DrainState::Draining) ||
                     peerRdma->cqEngines[1].stage !=
                         Pvrdma::CqEngine::Stage::Idle ||
                     !peerRdma->cqEngines[1].pending.empty() ||
                     !peerRdma->responders[1].entries.empty() ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->completionQueues.entries[1].producerTail !=
                         cq.cqe ||
                     peerRdma->queueStats.cqPublished.value() ||
                     peerRdma->queueStats.cqErrorPublished.value(),
                 "PVRDMA terminal drain did not abandon only the CQE");
        timingStage = TimingStage::TerminalVerify;
        schedule(testEvent, curTick() + microseconds(100));
        return;
      }
      case TimingStage::TerminalVerify: {
        const auto rings = read<pvrdma::RingState>(PairReceiverQp);
        const auto cq_ring = read<pvrdma::Ring>(PairReceiverCq +
            offsetof(pvrdma::RingState, rx));
        const auto marker = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe);
        const auto &qp = peerRdma->queuePairs.entries[1];
        const auto &cq = peerRdma->completionQueues.entries[1];
        panic_if(qp.state != pvrdma::QpState::Error ||
                     qp.attributes.qpState != pvrdma::QpState::Error ||
                     qp.attributes.currentQpState != pvrdma::QpState::Error ||
                     qp.rqProducerTail != 1 || qp.rqConsumerHead != 1 ||
                     letoh(rings.rx.producerTail) != 1 ||
                     letoh(rings.rx.consumerHead) != 1 ||
                     qp.finalReplay.valid || cq.producerTail != cq.cqe ||
                     cq.consumerHead ||
                     letoh(cq_ring.producerTail) != cq.cqe ||
                     letoh(cq_ring.consumerHead) ||
                     letoh(marker.workRequestId) != Marker ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->transportActive() ||
                     peerRdma->completionBusy() ||
                     peerRdma->queueStats.rqPosted.value() != 1 ||
                     peerRdma->queueStats.rqConsumed.value() != 1 ||
                     peerRdma->queueStats.rqAvailable.value() ||
                     peerRdma->queueStats.cqOutstanding.value() != cq.cqe ||
                     peerRdma->queueStats.cqPublished.value() ||
                     peerRdma->queueStats.cqErrorPublished.value() ||
                     peerRdma->queueStats.cqPublicationBackpressured.value() !=
                         1 ||
                     peerRdma->queueStats.conservationViolations.value() ||
                     peerRdma->drain() != DrainState::Drained,
                 "PVRDMA terminal receive drain escape mismatch");
        inform("PVRDMA terminal receive drain test passed");
        exitSimLoop("PVRDMA terminal drain test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA terminal backpressure stage");
    }
}

void
PvrdmaTester::testCheckpointTerminalDrainRestore()
{
    const auto rings = read<pvrdma::RingState>(PairReceiverQp);
    const auto cq_ring = read<pvrdma::Ring>(PairReceiverCq +
        offsetof(pvrdma::RingState, rx));
    const auto marker = read<pvrdma::CompletionQueueElement>(PairReceiverCqe);
    const auto &qp = peerRdma->queuePairs.entries[1];
    const auto &cq = peerRdma->completionQueues.entries[1];
    const auto &mr = peerRdma->memoryRegions.entries[1];
    panic_if(peerRdma->controlState != pvrdma::ControlState::Active ||
                 !qp.valid || qp.state != pvrdma::QpState::Error ||
                 qp.attributes.qpState != pvrdma::QpState::Error ||
                 qp.attributes.currentQpState != pvrdma::QpState::Error ||
                 qp.rqProducerTail != 1 || qp.rqConsumerHead != 1 ||
                 letoh(rings.rx.producerTail) != 1 ||
                 letoh(rings.rx.consumerHead) != 1 || qp.finalReplay.valid ||
                 !cq.valid || cq.producerTail != cq.cqe || cq.consumerHead ||
                 letoh(cq_ring.producerTail) != cq.cqe ||
                 letoh(cq_ring.consumerHead) ||
                 letoh(marker.workRequestId) != 0xfeedfacecafebeef ||
                 !mr.valid || mr.activeReferences ||
                 peerRdma->transportActive() || peerRdma->completionBusy() ||
                 peerRdma->queueStats.rqAvailable.value() ||
                 peerRdma->queueStats.cqOutstanding.value() != cq.cqe ||
                 peerRdma->queueStats.conservationViolations.value() ||
                 peerRdma->drain() != DrainState::Drained,
             "PVRDMA terminal drain checkpoint restore mismatch");
    inform("PVRDMA terminal receive drain checkpoint restored");
    exitSimLoop("PVRDMA terminal drain checkpoint restored");
}

void
PvrdmaTester::runSqTerminalBackpressure()
{
    static constexpr uint32_t Length = 64;
    static constexpr uint64_t Marker = 0xfeedfacecafebeef;
    const bool reset = testMode == "sq-terminal-reset-no-peer";
    const bool checkpoint = testMode ==
        "checkpoint-sq-terminal-drain-save";

    switch (timingStage) {
      case TimingStage::Configure: {
        configurePci();
        const pvrdma::rocev2::MacAddress remote =
            {0x02, 0, 0, 0, 0, 2};
        setupPairEndpoint(*rdma, PairSenderQp, PairSenderCq,
                          PairSenderPayload, remote, 0x100, 0x200);
        auto &cq = rdma->completionQueues.entries[1];
        cq.producerTail = cq.cqe;
        cq.consumerHead = 0;
        pvrdma::Ring full{};
        full.producerTail = htole(cq.cqe);
        write(PairSenderCq + offsetof(pvrdma::RingState, rx), full);
        pvrdma::CompletionQueueElement marker{};
        marker.workRequestId = htole(Marker);
        write(PairSenderCqe, marker);
        rdma->queueStatsReset();
        reliabilityCase = 0;
        busyPolls = 0;
        postReliabilitySend(Length);
        timingStage = TimingStage::TerminalBackpressured;
        schedule(testEvent, curTick() + microseconds(1));
        return;
      }
      case TimingStage::TerminalBackpressured: {
        auto &engine = rdma->cqEngines[1];
        if (engine.stage != Pvrdma::CqEngine::Stage::Full ||
            engine.pending.size() != 1) {
            panic_if(++busyPolls > 10000,
                     "PVRDMA terminal SQ backpressure timed out");
            schedule(testEvent, curTick() + microseconds(1));
            return;
        }
        const auto rings = read<pvrdma::RingState>(PairSenderQp);
        const auto cq_ring = read<pvrdma::Ring>(PairSenderCq +
            offsetof(pvrdma::RingState, rx));
        const auto marker = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe);
        const auto &qp = rdma->queuePairs.entries[1];
        const auto &cq = rdma->completionQueues.entries[1];
        const uint32_t cq_depth = cq.cqe;
        const auto &sends = rdma->requesters[1].entries;
        auto &record = engine.pending.front().record;
        // The failed WQE retired (consumer advanced, QP in Error) before
        // its error CQE, which the full CQ holds.
        panic_if(record.opcode != pvrdma::CompletionOpcode::Send ||
                     !sends.empty() ||
                     record.status != pvrdma::CompletionStatus::GeneralError ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     !rdma->backpressureOnly() || rdma->dmaOutstanding ||
                     rdma->dmaPending() ||
                     rdma->requesters[1].timer->scheduled() ||
                     qp.state != pvrdma::QpState::Error ||
                     qp.sqProducerTail != 1 || qp.sqConsumerHead != 1 ||
                     letoh(rings.tx.producerTail) != 1 ||
                     letoh(rings.tx.consumerHead) != 1 ||
                     cq.producerTail != cq.cqe || cq.consumerHead ||
                     letoh(cq_ring.producerTail) != cq.cqe ||
                     letoh(cq_ring.consumerHead) ||
                     letoh(marker.workRequestId) != Marker ||
                     rdma->queueStats.sqPosted.value() != 1 ||
                     rdma->queueStats.sqConsumed.value() != 1 ||
                     rdma->queueStats.cqPublished.value() ||
                     rdma->queueStats.cqErrorPublished.value() ||
                     rdma->queueStats.cqPublicationBackpressured.value() != 1 ||
                     rdma->queueStats.conservationViolations.value(),
                 "PVRDMA terminal SEND did not backpressure cleanly");

        // A held success CQE is neither dropped by drain nor reset.
        record.status = pvrdma::CompletionStatus::Success;
        panic_if(rdma->drain() != DrainState::Draining ||
                     engine.stage != Pvrdma::CqEngine::Stage::Full ||
                     engine.pending.size() != 1,
                 "PVRDMA successful SEND CQ backpressure was drained");
        write(RegisterBarAddress + pvrdma::RegControl,
              htole(static_cast<uint32_t>(pvrdma::DeviceControl::Reset)),
              MmioFlags);
        panic_if(rdma->controlState != pvrdma::ControlState::Active ||
                     rdma->regs.error != pvrdma::CommandError ||
                     engine.stage != Pvrdma::CqEngine::Stage::Full ||
                     engine.pending.size() != 1,
                 "PVRDMA successful SEND CQ backpressure was reset");
        rdma->operationError.reset();
        rdma->regs.error = 0;
        engine.pending.front().record.status =
            pvrdma::CompletionStatus::GeneralError;

        if (checkpoint) {
            rdma->regs.dsrAddress = DsrAddress;
            rdma->regs.control = static_cast<uint32_t>(
                pvrdma::DeviceControl::Activate);
            rdma->commandSlotAddress = CommandAddress;
            rdma->responseSlotAddress = ResponseAddress;
            inform("PVRDMA terminal SEND checkpoint is backpressured");
            exitSimLoop("PVRDMA SQ terminal drain checkpoint save ready");
            return;
        }
        if (!reset) {
            // Drain drops only the error CQE; the WQE retired before it.
            const auto drained = rdma->drain();
            panic_if((drained != DrainState::Drained &&
                      drained != DrainState::Draining) ||
                         engine.stage != Pvrdma::CqEngine::Stage::Idle ||
                         !engine.pending.empty() || !sends.empty() ||
                         rdma->memoryRegions.entries[1].activeReferences ||
                         rdma->queueStats.cqPublished.value() ||
                         rdma->queueStats.cqErrorPublished.value(),
                     "PVRDMA terminal SEND drain did not abandon only CQE");
            timingStage = TimingStage::TerminalVerify;
            schedule(testEvent, curTick() + microseconds(100));
            return;
        }

        write(RegisterBarAddress + pvrdma::RegControl,
              htole(static_cast<uint32_t>(pvrdma::DeviceControl::Reset)),
              MmioFlags);
        const auto reset_rings = read<pvrdma::RingState>(PairSenderQp);
        const auto reset_cq = read<pvrdma::Ring>(PairSenderCq +
            offsetof(pvrdma::RingState, rx));
        const auto reset_marker = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe);
        panic_if(rdma->controlState != pvrdma::ControlState::Unconfigured ||
                     rdma->regs.error ||
                     rdma->regs.control != static_cast<uint32_t>(
                         pvrdma::DeviceControl::Reset) ||
                     rdma->memoryRegions.entries[1].valid ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     rdma->completionQueues.entries[1].valid ||
                     rdma->queuePairs.entries[1].valid ||
                     rdma->transportActive() || rdma->rxBufferedSegments ||
                     rdma->pendingErrorPacket ||
                     rdma->datapathEvent.scheduled() ||
                     rdma->requesters[1].timer->scheduled() ||
                     letoh(reset_rings.tx.consumerHead) != 1 ||
                     letoh(reset_cq.producerTail) != cq_depth ||
                     letoh(reset_marker.workRequestId) != Marker ||
                     rdma->queueStats.sqOutstanding.value() ||
                     rdma->queueStats.cqOutstanding.value() ||
                     rdma->queueStats.sqResetDiscarded.value() ||
                     rdma->queueStats.cqResetDiscarded.value() != cq_depth ||
                     rdma->queueStats.cqPublished.value() ||
                     rdma->queueStats.cqErrorPublished.value() ||
                     rdma->queueStats.conservationViolations.value() ||
                     rdma->drain() != DrainState::Drained,
                 "PVRDMA terminal SEND reset escape mismatch");
        inform("PVRDMA terminal SEND reset test passed");
        exitSimLoop("PVRDMA SQ terminal reset test passed");
        return;
      }
      case TimingStage::TerminalVerify: {
        const auto rings = read<pvrdma::RingState>(PairSenderQp);
        const auto cq_ring = read<pvrdma::Ring>(PairSenderCq +
            offsetof(pvrdma::RingState, rx));
        const auto marker = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe);
        const auto &qp = rdma->queuePairs.entries[1];
        const auto &cq = rdma->completionQueues.entries[1];
        panic_if(qp.state != pvrdma::QpState::Error ||
                     qp.attributes.qpState != pvrdma::QpState::Error ||
                     qp.attributes.currentQpState != pvrdma::QpState::Error ||
                     qp.sqProducerTail != 1 || qp.sqConsumerHead != 1 ||
                     letoh(rings.tx.producerTail) != 1 ||
                     letoh(rings.tx.consumerHead) != 1 ||
                     cq.producerTail != cq.cqe || cq.consumerHead ||
                     letoh(cq_ring.producerTail) != cq.cqe ||
                     letoh(cq_ring.consumerHead) ||
                     letoh(marker.workRequestId) != Marker ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     rdma->transportActive() || rdma->completionBusy() ||
                     rdma->queueStats.sqPosted.value() != 1 ||
                     rdma->queueStats.sqConsumed.value() != 1 ||
                     rdma->queueStats.sqOutstanding.value() ||
                     rdma->queueStats.cqOutstanding.value() != cq.cqe ||
                     rdma->queueStats.cqPublished.value() ||
                     rdma->queueStats.cqErrorPublished.value() ||
                     rdma->queueStats.cqPublicationBackpressured.value() != 1 ||
                     rdma->queueStats.conservationViolations.value() ||
                     rdma->drain() != DrainState::Drained,
                 "PVRDMA terminal SEND drain escape mismatch");
        inform("PVRDMA terminal SEND drain test passed");
        exitSimLoop("PVRDMA SQ terminal drain test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA terminal SEND backpressure stage");
    }
}

void
PvrdmaTester::testCheckpointSqTerminalDrainRestore()
{
    const auto rings = read<pvrdma::RingState>(PairSenderQp);
    const auto cq_ring = read<pvrdma::Ring>(PairSenderCq +
        offsetof(pvrdma::RingState, rx));
    const auto marker = read<pvrdma::CompletionQueueElement>(PairSenderCqe);
    const auto &qp = rdma->queuePairs.entries[1];
    const auto &cq = rdma->completionQueues.entries[1];
    const auto &mr = rdma->memoryRegions.entries[1];
    panic_if(rdma->controlState != pvrdma::ControlState::Active ||
                 !qp.valid || qp.state != pvrdma::QpState::Error ||
                 qp.attributes.qpState != pvrdma::QpState::Error ||
                 qp.attributes.currentQpState != pvrdma::QpState::Error ||
                 qp.sqProducerTail != 1 || qp.sqConsumerHead != 1 ||
                 letoh(rings.tx.producerTail) != 1 ||
                 letoh(rings.tx.consumerHead) != 1 ||
                 !cq.valid || cq.producerTail != cq.cqe || cq.consumerHead ||
                 letoh(cq_ring.producerTail) != cq.cqe ||
                 letoh(cq_ring.consumerHead) ||
                 letoh(marker.workRequestId) != 0xfeedfacecafebeef ||
                 !mr.valid || mr.activeReferences || rdma->transportActive() ||
                 rdma->completionBusy() ||
                 rdma->queueStats.sqOutstanding.value() ||
                 rdma->queueStats.cqOutstanding.value() != cq.cqe ||
                 rdma->queueStats.conservationViolations.value() ||
                 rdma->drain() != DrainState::Drained,
             "PVRDMA terminal SEND drain checkpoint restore mismatch");
    inform("PVRDMA terminal SEND drain checkpoint restored");
    exitSimLoop("PVRDMA SQ terminal drain checkpoint restored");
}

void
PvrdmaTester::runReliabilityPrecommitAbortPair()
{
    using CqStage = Pvrdma::CqEngine::Stage;
    using Syndrome = pvrdma::rocev2::Syndrome;
    using Opcode = pvrdma::rocev2::Opcode;
    static constexpr uint32_t Length = 64;
    const std::array<uint8_t, Length> zeros{};
    const pvrdma::rocev2::MacAddress sender = {0x02, 0, 0, 0, 0, 1};
    const pvrdma::rocev2::MacAddress receiver = {0x02, 0, 0, 0, 0, 2};
    switch (timingStage) {
      case TimingStage::Configure:
        setupReliabilityPair();
        reliabilityCase = 0;
        postReliabilityReceive(Length);
        timingStage = TimingStage::ReliabilityPrecommitInject;
        schedule(testEvent, curTick() + microseconds(20));
        return;
      case TimingStage::ReliabilityPrecommitInject: {
        if (!reliabilityCase) {
            std::array<uint8_t, Length> payload{};
            pvrdma::rocev2::Packet frame;
            frame.opcode = Opcode::SendOnly;
            frame.destinationQpn = 1;
            frame.psn = 0x100;
            frame.payload = {payload.data(), payload.size()};
            panic_if(!peerRdma->recvTransportPacket(
                         rocePacket(frame, sender, receiver)),
                     "PVRDMA deferral frame rejected");
            ++reliabilityCase;
            schedule(testEvent, curTick() + microseconds(1));
            return;
        }
        const auto placing = [this] {
            const auto &segments = peerRdma->responders[1].segments;
            return segments.size() == 1 && segments.front().issued &&
                segments.front().dmaPending;
        };
        if (!placing()) {
            schedule(testEvent, curTick() + microseconds(1));
            return;
        }
        // A duplicate of the segment being placed is not re-placed and not
        // acknowledged before it commits.
        const auto dmas = receivePayloadDmas(*peerRdma);
        pvrdma::rocev2::Packet duplicate;
        duplicate.opcode = Opcode::SendOnly;
        duplicate.destinationQpn = 1;
        duplicate.psn = 0x100;
        duplicate.payload = {zeros.data(), Length};
        panic_if(!peerRdma->recvTransportPacket(
                     rocePacket(duplicate, sender, receiver)) ||
                     !placing() || peerRdma->responders[1].control.pending ||
                     peerRdma->rxBufferedSegments != 1 ||
                     receivePayloadDmas(*peerRdma) != dmas,
                 "PVRDMA active-DMA duplicate was not idempotent");
        timingStage = TimingStage::ReliabilityPrecommitCqInject;
        schedule(testEvent, curTick() + microseconds(1));
        return;
      }
      case TimingStage::ReliabilityPrecommitCqInject: {
        if (peerRdma->cqEngines[1].stage != CqStage::ReadRing) {
            schedule(testEvent, curTick() + microseconds(1));
            return;
        }
        const auto dmas = receivePayloadDmas(*peerRdma);
        pvrdma::rocev2::Packet duplicate;
        duplicate.opcode = Opcode::SendOnly;
        duplicate.destinationQpn = 1;
        duplicate.psn = 0x100;
        duplicate.payload = {zeros.data(), Length};
        panic_if(!peerRdma->recvTransportPacket(
                     rocePacket(duplicate, sender, receiver)) ||
                     peerRdma->responders[1].control.pending ||
                     peerRdma->cqEngines[1].stage != CqStage::ReadRing,
                 "PVRDMA accepted-segment retransmission was not absorbed");
        const uint8_t payload = 0xa5;
        pvrdma::rocev2::Packet next;
        next.opcode = Opcode::SendOnly;
        next.destinationQpn = 1;
        next.psn = 0x101;
        next.payload = {&payload, 1};
        auto malformed = rocePacket(next, sender, receiver);
        malformed->data[pvrdma::rocev2::BthOffset] =
            static_cast<uint8_t>(Opcode::SendFirst);
        const size_t icrc = malformed->length - pvrdma::rocev2::IcrcSize;
        pvrdma::rocev2::detail::put32Le(
            malformed->data, icrc,
            pvrdma::rocev2::detail::icrc(
                malformed->data + pvrdma::rocev2::EthernetHeaderSize,
                icrc - pvrdma::rocev2::EthernetHeaderSize));
        panic_if(!peerRdma->recvTransportPacket(std::move(malformed)) ||
                     !peerRdma->pendingErrorPacket ||
                     peerRdma->cqEngines[1].stage != CqStage::ReadRing,
                 "PVRDMA malformed precommit frame changed receive stage");
        // The next SEND has no posted RQ WQE: RNR, without touching the
        // receive completion in flight.
        panic_if(!peerRdma->recvTransportPacket(
                     rocePacket(next, sender, receiver)) ||
                     !peerRdma->responders[1].control.pending ||
                     peerRdma->responders[1].control.syndrome !=
                         Syndrome::Rnr ||
                     peerRdma->cqEngines[1].stage != CqStage::ReadRing ||
                     receivePayloadDmas(*peerRdma) != dmas,
                 "PVRDMA next PSN disturbed the receive completion");
        timingStage = TimingStage::ReliabilityPrecommitVerify;
        schedule(testEvent, curTick() + microseconds(200));
        return;
      }
      case TimingStage::ReliabilityPrecommitVerify: {
        const auto cqe = read<pvrdma::CompletionQueueElement>(PairReceiverCqe);
        panic_if(peerRdma->queuePairs.entries[1].rqConsumerHead != 1 ||
                     peerRdma->completionQueues.entries[1].producerTail != 1 ||
                     letoh(cqe.workRequestId) != 0x9000 ||
                     letoh(cqe.status) || letoh(cqe.byteLength) != Length ||
                     letoh(cqe.sourceQp) != 1 ||
                     receivePayloadDmas(*peerRdma) != 1 ||
                     peerRdma->rxBufferedSegments ||
                     peerRdma->pendingErrorPacket ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->transportActive() ||
                     peerRdma->queueStats.conservationViolations.value(),
                 "PVRDMA deferred receive completion mismatch");
        inform("PVRDMA receive DMA/CQ deferral test passed");
        exitSimLoop("PVRDMA reliability precommit CQ abort test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA receive deferral stage");
    }
}

void
PvrdmaTester::runReliabilityCommitPair()
{
    static constexpr uint32_t Length = 64;
    using Direction = PvrdmaTestLink::Direction;
    switch (timingStage) {
      case TimingStage::Configure:
        setupReliabilityPair();
        postReliabilityReceive(Length);
        testLink->duplicateOnce({Direction::Int0ToInt1,
            pvrdma::rocev2::Opcode::SendOnly,
            pvrdma::rocev2::Syndrome::Ack, 0x100});
        postReliabilitySend(Length);
        timingStage = TimingStage::ReliabilityCommitVerify;
        schedule(testEvent, curTick() + microseconds(1000));
        return;
      case TimingStage::ReliabilityCommitVerify: {
        const auto cqe = read<pvrdma::CompletionQueueElement>(PairReceiverCqe);
        const auto &qp = peerRdma->queuePairs.entries[1];
        panic_if(qp.rqConsumerHead != 1 ||
                     peerRdma->completionQueues.entries[1].producerTail != 1 ||
                     letoh(cqe.byteLength) != Length ||
                     !peerRdma->responders[1].hasAckable ||
                     qp.responderMsn != 1 ||
                     receivePayloadDmas(*peerRdma) != 1 ||
                     rdma->transportActive() || peerRdma->transportActive(),
                 "PVRDMA committed duplicate was not singular");
        inform("PVRDMA committed receive reliability test passed");
        exitSimLoop("PVRDMA reliability committed receive test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA committed receive stage");
    }
}

void
PvrdmaTester::runReliabilityCommitBoundaryPair()
{
    static constexpr uint32_t Length = 64;
    switch (timingStage) {
      case TimingStage::Configure:
        setupReliabilityPair();
        reliabilityCase = 0;
        postReliabilityReceive(Length);
        postReliabilitySend(Length);
        timingStage = TimingStage::ReliabilityBoundaryVerify;
        schedule(testEvent, curTick() + microseconds(1000));
        return;
      case TimingStage::ReliabilityBoundaryVerify: {
        // The committed SEND is the cumulative ACK point that duplicates of
        // its final segment are re-acknowledged with.
        const auto &qp = peerRdma->queuePairs.entries[1];
        const auto &responder = peerRdma->responders[1];
        const auto cqe = read<pvrdma::CompletionQueueElement>(PairReceiverCqe);
        panic_if(qp.responderMsn != 1 || !responder.hasAckable ||
                     pvrdma::advancePsn(responder.ackablePsn) !=
                         qp.attributes.receivePsn ||
                     letoh(cqe.byteLength) != Length ||
                     rdma->transportActive() || peerRdma->transportActive(),
                 "PVRDMA receive commit boundary mismatch");
        inform("PVRDMA receive commit-boundary reliability test passed");
        exitSimLoop(
            "PVRDMA reliability receive commit-boundary test passed");
        return;
      }
      default:
        panic("Invalid PVRDMA receive commit-boundary stage");
    }
}

void
PvrdmaTester::testInboundFrames()
{
    using namespace pvrdma::rocev2;
    const MacAddress sender = {0x02, 0, 0, 0, 0, 1};
    const MacAddress receiver = {0x02, 0, 0, 0, 0, 2};
    std::array<uint8_t, pvrdma::FixedMtu> payload{};
    // Sequence and request NAKs are the responder's per-QP control frame
    // (one per sequence error until the expected PSN arrives); take it and
    // re-arm the next probe.
    const auto take_control = [&](Syndrome syndrome, const char *message) {
        auto &responder = peerRdma->responders[1];
        panic_if(!responder.control.pending ||
                     responder.control.syndrome != syndrome, "%s", message);
        const auto packet = peerRdma->encodeControl(1);
        responder.control.pending = false;
        responder.nakSent = false;
        const auto decoded = decode({packet->data, packet->bufLength},
                                    packet->length);
        panic_if(!decoded, "%s", message);
        return decoded;
    };

    pvrdma::rocev2::Packet unknown;
    unknown.opcode = Opcode::SendOnly;
    unknown.destinationQpn = 2;
    unknown.psn = 0x103;
    unknown.payload = {payload.data(), 1};
    panic_if(!peerRdma->recvTransportPacket(
                 rocePacket(unknown, sender, receiver)) ||
                 peerRdma->pendingErrorPacket,
             "PVRDMA unknown QPN did not drop silently");

    const auto fix_icrc = [](const EthPacketPtr &packet) {
        const size_t offset = packet->length - IcrcSize;
        detail::put32Le(packet->data, offset,
                        detail::icrc(packet->data + EthernetHeaderSize,
                                     offset - EthernetHeaderSize));
    };
    pvrdma::rocev2::Packet route_probe;
    route_probe.opcode = Opcode::SendOnly;
    route_probe.destinationQpn = 1;
    route_probe.psn = 0x103;
    route_probe.payload = {payload.data(), 1};
    auto below_range = rocePacket(route_probe, sender, receiver);
    detail::put16(below_range->data, UdpSourcePortOffset,
                  MinUdpSourcePort - 1);
    fix_icrc(below_range);
    panic_if(!peerRdma->recvTransportPacket(std::move(below_range)) ||
                 peerRdma->pendingErrorPacket,
             "PVRDMA accepted a below-range RoCEv2 source port");

    auto unrelated_udp = rocePacket(route_probe, sender, receiver);
    detail::put16(unrelated_udp->data, UdpDestinationPortOffset, 1234);
    fix_icrc(unrelated_udp);
    panic_if(!peerRdma->recvTransportPacket(std::move(unrelated_udp)) ||
                 peerRdma->pendingErrorPacket,
             "PVRDMA answered unrelated IPv6/UDP traffic");

    auto &route_qp = peerRdma->queuePairs.entries[1];
    const auto saved_route = route_qp.attributes.addressHandle.globalRoute;
    const auto saved_gid = peerRdma->gids[0];
    const auto saved_gid_valid = peerRdma->gidValid[0];
    const Gid mapped = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 192, 0, 2, 1,
    };
    const auto reject_mapped_route = [&](const Gid &local,
                                          const Gid &remote,
                                          const char *message) {
        auto &route = route_qp.attributes.addressHandle.globalRoute;
        route.sourceGidIndex = 0;
        std::copy(local.begin(), local.end(), peerRdma->gids[0].raw);
        peerRdma->gidValid[0] = 1;
        std::copy(remote.begin(), remote.end(), route.destinationGid.raw);
        auto frame = route_probe;
        frame.sourceGid = remote;
        frame.destinationGid = local;
        panic_if(!peerRdma->recvTransportPacket(
                     rocePacket(frame, sender, receiver)) ||
                     peerRdma->pendingErrorPacket,
                 message);
    };
    reject_mapped_route(mapped, testGid(sender),
                        "PVRDMA accepted an IPv4-mapped local GID route");
    reject_mapped_route(testGid(receiver), mapped,
                        "PVRDMA accepted an IPv4-mapped destination GID "
                        "route");
    route_qp.attributes.addressHandle.globalRoute = saved_route;
    peerRdma->gids[0] = saved_gid;
    peerRdma->gidValid[0] = saved_gid_valid;

    const auto check_nak = [&](pvrdma::rocev2::Packet frame,
                               Syndrome syndrome) {
        panic_if(!peerRdma->recvTransportPacket(
                     rocePacket(frame, sender, receiver)),
                 "PVRDMA malformed RoCE frame was not consumed");
        const auto decoded = take_control(syndrome,
            "PVRDMA malformed RoCE frame did not produce NAK");
        const auto &route = peerRdma->queuePairs.entries[
            1].attributes.addressHandle.globalRoute;
        panic_if(!decoded || decoded.packet.opcode != Opcode::Acknowledge ||
                     decoded.packet.syndrome != syndrome ||
                     decoded.packet.destinationQpn != 1 ||
                     decoded.packet.sourceMac != receiver ||
                     decoded.packet.destinationMac != sender ||
                     decoded.packet.trafficClass != route.trafficClass ||
                     decoded.packet.flowLabel != route.flowLabel ||
                     decoded.packet.hopLimit !=
                         (route.hopLimit ? route.hopLimit : TestHopLimit) ||
                     decoded.packet.sourcePort != udpSourcePort(
                         route.flowLabel, 1, 1),
                 "PVRDMA malformed RoCE NAK route mismatch");
    };

    pvrdma::rocev2::Packet future;
    future.opcode = Opcode::SendOnly;
    future.destinationQpn = 1;
    future.psn = 0x104;
    future.payload = {payload.data(), 1};
    auto alternate_port = rocePacket(future, sender, receiver);
    detail::put16(alternate_port->data, UdpSourcePortOffset,
                  MinUdpSourcePort);
    fix_icrc(alternate_port);
    panic_if(!peerRdma->recvTransportPacket(std::move(alternate_port)),
             "PVRDMA rejected a valid alternate RoCEv2 source port");
    take_control(Syndrome::SequenceNak,
                 "PVRDMA alternate source port bypassed PSN handling");

    const MacAddress last_hop = {0x02, 0, 0, 0, 0, 3};
    auto routed = future;
    routed.sourceGid = testGid(sender);
    routed.destinationGid = testGid(receiver);
    panic_if(!peerRdma->recvTransportPacket(
                 rocePacket(routed, last_hop, receiver)),
             "PVRDMA rejected a routed frame from a last-hop MAC");
    const auto routed_nak = take_control(Syndrome::SequenceNak,
        "PVRDMA routed frame bypassed PSN handling");
    panic_if(routed_nak.packet.destinationMac != sender ||
                 routed_nak.packet.destinationMac == last_hop,
             "PVRDMA routed response did not use the configured AV MAC");

    pvrdma::rocev2::Packet continuation;
    continuation.opcode = Opcode::SendMiddle;
    continuation.destinationQpn = 1;
    continuation.psn = 0x103;
    continuation.payload = {payload.data(), payload.size()};
    check_nak(continuation, Syndrome::InvalidRequestNak);

    auto stale_icrc = rocePacket(future, sender, receiver);
    stale_icrc->data[pvrdma::rocev2::BthOffset] =
        static_cast<uint8_t>(Opcode::SendFirst);
    panic_if(!peerRdma->recvTransportPacket(std::move(stale_icrc)) ||
                 peerRdma->pendingErrorPacket,
             "PVRDMA answered malformed frame with a stale ICRC");

    auto malformed = rocePacket(future, sender, receiver);
    malformed->data[pvrdma::rocev2::BthOffset] =
        static_cast<uint8_t>(Opcode::SendFirst);
    const size_t icrc = malformed->length - pvrdma::rocev2::IcrcSize;
    pvrdma::rocev2::detail::put32Le(
        malformed->data, icrc,
        pvrdma::rocev2::detail::icrc(
            malformed->data + pvrdma::rocev2::EthernetHeaderSize,
            icrc - pvrdma::rocev2::EthernetHeaderSize));
    panic_if(!peerRdma->recvTransportPacket(std::move(malformed)) ||
                 !peerRdma->pendingErrorPacket,
             "PVRDMA malformed wire length did not produce NAK");
    const auto malformed_nak = decode(
        {peerRdma->pendingErrorPacket->data,
         peerRdma->pendingErrorPacket->bufLength},
        peerRdma->pendingErrorPacket->length);
    panic_if(!malformed_nak ||
                 malformed_nak.packet.syndrome !=
                     Syndrome::InvalidRequestNak,
             "PVRDMA malformed wire length produced the wrong NAK");
    peerRdma->pendingErrorPacket.reset();

    const auto receiver_ring = read<pvrdma::RingState>(PairReceiverQp);
    const auto receiver_cq = read<pvrdma::Ring>(PairReceiverCq +
        offsetof(pvrdma::RingState, rx));
    const auto untouched = read<std::array<uint8_t, 384>>(
        PairReceiverPayload + 128);
    panic_if(letoh(receiver_ring.rx.consumerHead) != 3 ||
                 letoh(receiver_cq.producerTail) != 3 ||
                 peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                     0x103 ||
                 peerRdma->queueStats.rqConsumed.value() != 3 ||
                 peerRdma->memoryRegions.entries[1].activeReferences ||
                 std::any_of(untouched.begin(), untouched.end(),
                             [](uint8_t byte) { return byte != 0; }),
             "PVRDMA malformed RoCE frames exposed receive success");
}

void
PvrdmaTester::runPair()
{
    switch (timingStage) {
      case TimingStage::Configure:
        setupPair();
        timingStage = TimingStage::PairPostSq;
        schedule(testEvent, curTick() + microseconds(50));
        return;
      case TimingStage::PairPostSq: {
        const auto response = read<pvrdma::CommandResponse>(ResponseAddress);
        const uint32_t cause = read<uint32_t>(
            PeerRegisterBarAddress + pvrdma::RegInterruptCause, MmioFlags);
        const auto &receiver_qp = peerRdma->queuePairs.entries[1];
        panic_if(read<uint32_t>(
                     PeerRegisterBarAddress + pvrdma::RegError,
                     MmioFlags) != 0 ||
                     !(cause & pvrdma::InterruptCauseResponse) ||
                     letoh(response.header.response) !=
                         0x6060606060606060 ||
                     letoh(response.header.acknowledgement) !=
                         pvrdma::responseCommand(
                             pvrdma::Command::ModifyQp) ||
                     response.header.error ||
                     receiver_qp.state !=
                         pvrdma::QpState::ReadyToReceive ||
                     receiver_qp.rqProducerTail != 3 ||
                     peerRdma->queueStats.rqPosted.value() != 3 ||
                     peerRdma->queueStats.doorbellWritesRejected.value(),
                 "PVRDMA INIT RQ/ immediate RTR command did not complete");
        // A paused receiver buffers inbound DATA without placing it.
        peerRdma->datapathPaused = true;
        pvrdma::RingState sender_rings{};
        sender_rings.tx.producerTail = htole(uint32_t{3});
        write(PairSenderQp, sender_rings);
        write(UarBarAddress + pvrdma::UarPageSize,
              htole(pvrdma::SqDoorbellAction | 1), MmioFlags);
        busyPolls = 0;
        timingStage = TimingStage::PairPollSq;
        schedule(testEvent, curTick() + sim_clock::as_int::ns);
        return;
      }
      case TimingStage::PairPollSq:
        if (rdma->transportActive() && peerRdma->rxBufferedSegments) {
            panic_if(busyPolls < 2,
                     "PVRDMA SQ advanced without repeated empty CQ polls");
            timingStage = TimingStage::PairMacWrite;
            schedule(testEvent, curTick() + sim_clock::as_int::ns);
            return;
        }
        write(UarBarAddress + pvrdma::UarPageSize +
                  pvrdma::CqDoorbellOffset,
              htole(pvrdma::CqPollAction | 1), MmioFlags);
        panic_if(rdma->cqDirty & (uint64_t{1} << 1),
                 "PVRDMA empty CQ poll queued an observation");
        panic_if(++busyPolls > linkWait(microseconds(100)) /
                         sim_clock::as_int::ns,
                 "PVRDMA empty CQ polls starved runnable SQ transport");
        schedule(testEvent, curTick() + sim_clock::as_int::ns);
        return;
      case TimingStage::PairMacWrite: {
        panic_if(!rdma->transportActive() || !peerRdma->rxBufferedSegments,
                 "PVRDMA pair DATA was not active for MAC-write test");
        const auto low = read<uint32_t>(
            RegisterBarAddress + pvrdma::RegMacLow, MmioFlags);
        const auto high = read<uint32_t>(
            RegisterBarAddress + pvrdma::RegMacHigh, MmioFlags);
        write(RegisterBarAddress + pvrdma::RegMacLow,
              htole(uint32_t{0xdeadbeef}), MmioFlags);
        write(RegisterBarAddress + pvrdma::RegMacHigh,
              htole(uint32_t{0xcafe}), MmioFlags);
        panic_if(read<uint32_t>(RegisterBarAddress + pvrdma::RegMacLow,
                                MmioFlags) != low ||
                     read<uint32_t>(RegisterBarAddress + pvrdma::RegMacHigh,
                                    MmioFlags) != high ||
                     read<uint32_t>(RegisterBarAddress + pvrdma::RegError,
                                    MmioFlags) != pvrdma::CommandError,
                 "PVRDMA active MAC write was not rejected unchanged");
        peerRdma->datapathPaused = false;
        peerRdma->markQp(1);
        busyPolls = 0;
        sawCqPublishPollRace = false;
        timingStage = TimingStage::PairPollInbound;
        schedule(testEvent, curTick() + sim_clock::as_int::ns);
        return;
      }
      case TimingStage::PairPollInbound: {
        if (peerRdma->completionQueues.entries[1].producerTail !=
                peerRdma->completionQueues.entries[1].consumerHead) {
            // Atomic DMAs complete within one tick of the unpause, so only
            // timing mode can interleave empty polls with the publication.
            panic_if(!system->isAtomicMode() &&
                         (busyPolls < 2 || !sawCqPublishPollRace),
                     "PVRDMA inbound empty-poll race was not exercised");
            timingStage = TimingStage::PairVerify;
            schedule(testEvent, curTick() + linkWait(microseconds(1000), 3));
            return;
        }
        const bool publish_in_flight = peerRdma->cqEngines[1].stage ==
            Pvrdma::CqEngine::Stage::Publish;
        write(PeerUarBarAddress + pvrdma::UarPageSize +
                  pvrdma::CqDoorbellOffset,
              htole(pvrdma::CqPollAction | 1), MmioFlags);
        const bool dirty = peerRdma->cqDirty & (uint64_t{1} << 1);
        panic_if(dirty != publish_in_flight,
                 "PVRDMA empty CQ poll publication-race handling mismatch");
        sawCqPublishPollRace |= publish_in_flight;
        panic_if(++busyPolls > linkWait(microseconds(100)) /
                         sim_clock::as_int::ns,
                 "PVRDMA empty CQ polls starved inbound transport");
        schedule(testEvent, curTick() + sim_clock::as_int::ns);
        return;
      }
      case TimingStage::PairVerify: {
        const auto received = read<std::array<uint8_t, 128>>(
            PairReceiverPayload);
        for (size_t i = 0; i < received.size(); ++i)
            panic_if(received[i] != static_cast<uint8_t>(i ^ 0x5a),
                     "PVRDMA pair payload mismatch at %u", i);
        const auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
        const auto receiver_ring = read<pvrdma::RingState>(PairReceiverQp);
        const auto sender_cq = read<pvrdma::Ring>(PairSenderCq +
            offsetof(pvrdma::RingState, rx));
        const auto receiver_cq = read<pvrdma::Ring>(PairReceiverCq +
            offsetof(pvrdma::RingState, rx));
        const auto send0 = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe);
        const auto send1 = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe + pvrdma::CqeSize);
        inform("PVRDMA_PAIR_STATE sq=%u rq=%u tx_cq=%u rx_cq=%u "
               "send_psn=%u recv_psn=%u sq_posted=%llu sq_consumed=%llu "
               "open=%u fetch=%u wqes=%u qp_state=%u "
               "send0_status=%u send1_status=%u",
               letoh(sender_ring.tx.consumerHead),
               letoh(receiver_ring.rx.consumerHead),
               letoh(sender_cq.producerTail), letoh(receiver_cq.producerTail),
               rdma->queuePairs.entries[1].attributes.sendPsn,
               peerRdma->queuePairs.entries[1].attributes.receivePsn,
               rdma->queueStats.sqPosted.value(),
               rdma->queueStats.sqConsumed.value(),
               rdma->requesters[1].open, rdma->requesters[1].fetchHead,
               (unsigned)rdma->requesters[1].entries.size(),
               static_cast<unsigned>(rdma->queuePairs.entries[1].state),
               letoh(send0.status), letoh(send1.status));
        panic_if(letoh(sender_ring.tx.consumerHead) != 3 ||
                     letoh(receiver_ring.rx.consumerHead) != 3 ||
                     letoh(sender_cq.producerTail) != 2 ||
                     letoh(receiver_cq.producerTail) != 3 ||
                     letoh(send0.workRequestId) != 0x1000 ||
                     letoh(send0.opcode) != 0 || letoh(send0.status) != 0 ||
                     letoh(send1.workRequestId) != 0x1002 ||
                     letoh(send1.opcode) != 0 || letoh(send1.status) != 0 ||
                     rdma->queuePairs.entries[1].attributes.sendPsn != 0x103 ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         0x103 ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     rdma->queueStats.sqConsumed.value() != 3 ||
                     peerRdma->queueStats.rqConsumed.value() != 3 ||
                     rdma->queueStats.conservationViolations.value() != 0 ||
                     peerRdma->queueStats.conservationViolations.value() !=
                         0 ||
                     rdma->transportActive() || peerRdma->transportActive(),
                 "PVRDMA pair completion/consumer/PSN/accounting mismatch");
        for (uint32_t i = 0; i < 3; ++i) {
            const auto cqe = read<pvrdma::CompletionQueueElement>(
                PairReceiverCqe + i * pvrdma::CqeSize);
            panic_if(letoh(cqe.workRequestId) != 0x2000 + i ||
                         letoh(cqe.opcode) != 128 ||
                         letoh(cqe.status) != 0 ||
                         letoh(cqe.byteLength) != (i == 2 ? 0 : 64) ||
                         letoh(cqe.sourceQp) != 1,
                     "PVRDMA pair receive CQE %u mismatch", i);
        }
        testInboundFrames();
        auto rings = sender_ring;
        rings.tx.producerTail = htole(uint32_t{4});
        write(PairSenderQp, rings);
        write(UarBarAddress + pvrdma::UarPageSize,
              htole(pvrdma::SqDoorbellAction | 1), MmioFlags);
        timingStage = TimingStage::PairVerifyRnr;
        schedule(testEvent, curTick() + linkWait(microseconds(1000)));
        return;
      }
      case TimingStage::PairVerifyRnr: {
        const auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
        const auto receiver_ring = read<pvrdma::RingState>(PairReceiverQp);
        const auto sender_cq = read<pvrdma::Ring>(PairSenderCq +
            offsetof(pvrdma::RingState, rx));
        const auto error = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe + 2 * pvrdma::CqeSize);
        panic_if(letoh(sender_ring.tx.consumerHead) != 4 ||
                     letoh(receiver_ring.rx.consumerHead) != 3 ||
                     letoh(sender_cq.producerTail) != 3 ||
                     letoh(error.workRequestId) != 0x1003 ||
                     letoh(error.opcode) != 0 ||
                     letoh(error.status) != 13 ||
                     rdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::Error ||
                     rdma->queuePairs.entries[1].attributes.sendPsn != 0x103 ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         0x103,
                 "PVRDMA pair terminal RNR mismatch");
        rdma->queuePairs.entries[1].state = pvrdma::QpState::ReadyToSend;
        rdma->queuePairs.entries[1].attributes.qpState =
            rdma->queuePairs.entries[1].attributes.currentQpState =
                pvrdma::QpState::ReadyToSend;
        auto rings = receiver_ring;
        rings.rx.producerTail = htole(uint32_t{4});
        write(PairReceiverQp, rings);
        write(PeerUarBarAddress + pvrdma::UarPageSize,
              htole(pvrdma::RqDoorbellAction | 1), MmioFlags);
        timingStage = TimingStage::PairPostShort;
        schedule(testEvent, curTick() + microseconds(50));
        return;
      }
      case TimingStage::PairPostShort: {
        panic_if(peerRdma->queuePairs.entries[1].rqProducerTail != 4,
                 "PVRDMA pair short RQ was not observed first");
        auto rings = read<pvrdma::RingState>(PairSenderQp);
        rings.tx.producerTail = htole(uint32_t{5});
        write(PairSenderQp, rings);
        write(UarBarAddress + pvrdma::UarPageSize,
              htole(pvrdma::SqDoorbellAction | 1), MmioFlags);
        timingStage = TimingStage::PairVerifyShort;
        schedule(testEvent, curTick() + linkWait(microseconds(1000)));
        return;
      }
      case TimingStage::PairVerifyShort: {
        auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
        const auto receiver_ring = read<pvrdma::RingState>(PairReceiverQp);
        const auto sender_cq = read<pvrdma::Ring>(PairSenderCq +
            offsetof(pvrdma::RingState, rx));
        const auto receiver_cq = read<pvrdma::Ring>(PairReceiverCq +
            offsetof(pvrdma::RingState, rx));
        const auto error = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe + 3 * pvrdma::CqeSize);
        const auto receive_error = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe + 3 * pvrdma::CqeSize);
        const auto untouched = read<std::array<uint8_t, 192>>(
            PairReceiverPayload + 128);
        auto &receiver_qp = peerRdma->queuePairs.entries[1];
        panic_if(letoh(sender_ring.tx.consumerHead) != 5 ||
                     letoh(receiver_ring.rx.consumerHead) != 4 ||
                     letoh(sender_cq.producerTail) != 4 ||
                     letoh(receiver_cq.producerTail) != 4 ||
                     letoh(error.workRequestId) != 0x1004 ||
                     letoh(error.opcode) != 0 || letoh(error.status) != 9 ||
                     letoh(receive_error.workRequestId) != 0x2003 ||
                     letoh(receive_error.opcode) != 128 ||
                     letoh(receive_error.status) != 1 ||
                     letoh(receive_error.byteLength) != 64 ||
                     letoh(receive_error.sourceQp) != 1 ||
                     rdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::Error ||
                     receiver_qp.state != pvrdma::QpState::Error ||
                     std::any_of(untouched.begin(), untouched.end(),
                                 [](uint8_t byte) { return byte != 0; }) ||
                     rdma->queuePairs.entries[1].attributes.sendPsn != 0x103 ||
                     receiver_qp.attributes.receivePsn != 0x103 ||
                     rdma->memoryRegions.entries[1].activeReferences ||
                     peerRdma->memoryRegions.entries[1].activeReferences ||
                     rdma->queueStats.sqConsumed.value() != 5 ||
                     peerRdma->queueStats.rqConsumed.value() != 4 ||
                     rdma->queueStats.conservationViolations.value() != 0 ||
                     peerRdma->queueStats.conservationViolations.value() !=
                         0 ||
                     rdma->transportActive() || peerRdma->transportActive(),
                 "PVRDMA pair terminal short-RQ mismatch");
        rdma->queuePairs.entries[1].state = pvrdma::QpState::ReadyToSend;
        rdma->queuePairs.entries[1].attributes.qpState =
            rdma->queuePairs.entries[1].attributes.currentQpState =
                pvrdma::QpState::ReadyToSend;
        receiver_qp.state = pvrdma::QpState::ReadyToReceive;
        receiver_qp.attributes.qpState =
            receiver_qp.attributes.currentQpState = receiver_qp.state;

        pvrdma::ReceiveWqeHeader receive{};
        receive.workRequestId = htole(uint64_t{0x2004});
        receive.numSge = htole(uint32_t{1});
        const pvrdma::Sge receive_sge{
            htole(static_cast<uint64_t>(PairReceiverPayload + 320)),
            htole(uint32_t{32}), htole(uint32_t{1})};
        std::array<uint8_t, pvrdma::RqStride> receive_slot{};
        std::memcpy(receive_slot.data(), &receive, sizeof(receive));
        std::memcpy(receive_slot.data() + sizeof(receive), &receive_sge,
                    sizeof(receive_sge));
        write(PairReceiverRq + 4 * pvrdma::RqStride, receive_slot);
        auto posted = receiver_ring;
        posted.rx.producerTail = htole(uint32_t{5});
        write(PairReceiverQp, posted);
        write(PeerUarBarAddress + pvrdma::UarPageSize,
              htole(pvrdma::RqDoorbellAction | 1), MmioFlags);
        timingStage = TimingStage::PairPostOversized;
        schedule(testEvent, curTick() + microseconds(50));
        return;
      }
      case TimingStage::PairPostOversized: {
        panic_if(peerRdma->queuePairs.entries[1].rqProducerTail != 5,
                 "PVRDMA pair oversized RQ was not observed first");
        auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
        sender_ring.tx.producerTail = htole(uint32_t{6});
        write(PairSenderQp, sender_ring);
        write(UarBarAddress + pvrdma::UarPageSize,
              htole(pvrdma::SqDoorbellAction | 1), MmioFlags);
        timingStage = TimingStage::PairVerifyOversized;
        schedule(testEvent, curTick() + linkWait(microseconds(1000)));
        return;
      }
      case TimingStage::PairVerifyOversized: {
        auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
        const auto receiver_ring = read<pvrdma::RingState>(PairReceiverQp);
        const auto sender_cq = read<pvrdma::Ring>(PairSenderCq +
            offsetof(pvrdma::RingState, rx));
        const auto receiver_cq = read<pvrdma::Ring>(PairReceiverCq +
            offsetof(pvrdma::RingState, rx));
        const auto error = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe + 4 * pvrdma::CqeSize);
        const auto receive_error = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe + 4 * pvrdma::CqeSize);
        auto &receiver_qp = peerRdma->queuePairs.entries[1];
        panic_if(letoh(sender_ring.tx.consumerHead) != 6 ||
                     letoh(receiver_ring.rx.consumerHead) != 5 ||
                     letoh(sender_cq.producerTail) != 5 ||
                     letoh(receiver_cq.producerTail) != 5 ||
                     letoh(error.workRequestId) != 0x1005 ||
                     letoh(error.opcode) != 0 || letoh(error.status) != 9 ||
                     letoh(receive_error.workRequestId) != 0x2004 ||
                     letoh(receive_error.opcode) != 128 ||
                     letoh(receive_error.status) != 1 ||
                     letoh(receive_error.byteLength) != pvrdma::FixedMtu ||
                     letoh(receive_error.sourceQp) != 1 ||
                     rdma->queuePairs.entries[1].state !=
                         pvrdma::QpState::Error ||
                     receiver_qp.state != pvrdma::QpState::Error ||
                     rdma->queuePairs.entries[1].attributes.sendPsn != 0x103 ||
                     receiver_qp.attributes.receivePsn != 0x103 ||
                     rdma->queueStats.sqConsumed.value() != 6 ||
                     peerRdma->queueStats.rqConsumed.value() != 5 ||
                     rdma->transportActive() || peerRdma->transportActive(),
                 "PVRDMA pair terminal oversized-SEND mismatch");
        rdma->queuePairs.entries[1].state = pvrdma::QpState::ReadyToSend;
        rdma->queuePairs.entries[1].attributes.qpState =
            rdma->queuePairs.entries[1].attributes.currentQpState =
                pvrdma::QpState::ReadyToSend;
        receiver_qp.state = pvrdma::QpState::ReadyToReceive;
        receiver_qp.attributes.qpState =
            receiver_qp.attributes.currentQpState = receiver_qp.state;

        pvrdma::ReceiveWqeHeader receive{};
        receive.workRequestId = htole(uint64_t{0x2006});
        receive.numSge = htole(uint32_t{1});
        const pvrdma::Sge receive_sge{
            htole(static_cast<uint64_t>(PairReceiverPayload + 384)),
            htole(uint32_t{64}), htole(uint32_t{1})};
        std::array<uint8_t, pvrdma::RqStride> receive_slot{};
        std::memcpy(receive_slot.data(), &receive, sizeof(receive));
        std::memcpy(receive_slot.data() + sizeof(receive), &receive_sge,
                    sizeof(receive_sge));
        write(PairReceiverRq + 5 * pvrdma::RqStride, receive_slot);
        auto posted = receiver_ring;
        posted.rx.producerTail = htole(uint32_t{6});
        write(PairReceiverQp, posted);
        write(PeerUarBarAddress + pvrdma::UarPageSize,
              htole(pvrdma::RqDoorbellAction | 1), MmioFlags);
        timingStage = TimingStage::PairPostCq;
        schedule(testEvent, curTick() + microseconds(50));
        return;
      }
      case TimingStage::PairPostCq: {
        panic_if(peerRdma->queuePairs.entries[1].rqProducerTail != 6,
                 "PVRDMA CQ recovery RQ was not observed first");
        pvrdma::Ring malformed_cq{};
        malformed_cq.producerTail = htole(uint32_t{5});
        malformed_cq.consumerHead = htole(uint32_t{7});
        write(PairReceiverCq + offsetof(pvrdma::RingState, rx),
              malformed_cq);
        auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
        sender_ring.tx.producerTail = htole(uint32_t{7});
        write(PairSenderQp, sender_ring);
        write(UarBarAddress + pvrdma::UarPageSize,
              htole(pvrdma::SqDoorbellAction | 1), MmioFlags);
        timingStage = TimingStage::PairVerifyCqBlocked;
        schedule(testEvent, curTick() + linkWait(microseconds(1000)));
        return;
      }
      case TimingStage::PairVerifyCqBlocked: {
        const auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
        const auto receiver_ring = read<pvrdma::RingState>(PairReceiverQp);
        const auto receiver_cq = read<pvrdma::Ring>(PairReceiverCq +
            offsetof(pvrdma::RingState, rx));
        // The sender waits for the ACK that follows the receive CQE; the
        // receiver's CQ writer holds that CQE until the ring is valid.
        const auto &sends = rdma->requesters[1].entries;
        const bool awaiting_ack = sends.size() == 1 &&
            sends.front().leaseHeld && sends.front().segmentCount == 1 &&
            sends.front().sentSegments == 1 &&
            sends.front().ackedSegments == 0;
        panic_if(letoh(sender_ring.tx.consumerHead) != 6 ||
                     // The receive WQE retired (consumer written) before its CQE.
                     letoh(receiver_ring.rx.consumerHead) != 6 ||
                     letoh(receiver_cq.producerTail) != 5 ||
                     !rdma->transportActive() || !awaiting_ack ||
                     peerRdma->cqEngines[1].stage !=
                         Pvrdma::CqEngine::Stage::Full ||
                     peerRdma->cqEngines[1].pending.size() != 1,
                 "PVRDMA malformed CQ did not retain transport safely");
        pvrdma::Ring fixed_cq{};
        fixed_cq.producerTail = htole(uint32_t{5});
        write(PairReceiverCq + offsetof(pvrdma::RingState, rx), fixed_cq);
        write(PeerUarBarAddress + pvrdma::UarPageSize +
                  pvrdma::CqDoorbellOffset,
              htole(pvrdma::CqPollAction | 1), MmioFlags);
        panic_if(!(peerRdma->cqDirty & (uint64_t{1} << 1)),
                 "PVRDMA nonempty CQ poll skipped observation");
        timingStage = TimingStage::PairVerifyCqRecovered;
        schedule(testEvent, curTick() + linkWait(microseconds(1000)));
        return;
      }
      case TimingStage::PairVerifyCqRecovered: {
        auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
        const auto receiver_ring = read<pvrdma::RingState>(PairReceiverQp);
        const auto sender_cq = read<pvrdma::Ring>(PairSenderCq +
            offsetof(pvrdma::RingState, rx));
        const auto receiver_cq = read<pvrdma::Ring>(PairReceiverCq +
            offsetof(pvrdma::RingState, rx));
        const auto send = read<pvrdma::CompletionQueueElement>(
            PairSenderCqe + 5 * pvrdma::CqeSize);
        const auto receive = read<pvrdma::CompletionQueueElement>(
            PairReceiverCqe + 5 * pvrdma::CqeSize);
        panic_if(letoh(sender_ring.tx.consumerHead) != 7 ||
                     letoh(receiver_ring.rx.consumerHead) != 6 ||
                     letoh(sender_cq.producerTail) != 6 ||
                     letoh(receiver_cq.producerTail) != 6 ||
                     letoh(send.workRequestId) != 0x1006 ||
                     letoh(send.status) != 0 ||
                     letoh(receive.workRequestId) != 0x2006 ||
                     letoh(receive.status) != 0 ||
                     letoh(receive.byteLength) != 64 ||
                     letoh(receive.sourceQp) != 1 ||
                     rdma->queuePairs.entries[1].attributes.sendPsn != 0x104 ||
                     peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                         0x104 ||
                     rdma->transportActive() || peerRdma->transportActive(),
                 "PVRDMA CQ poll/fix did not recover transport");
        peerRdma->queuePairs.entries[1].generation++;
        peerRdma->queuePairs.entries[1].qpn +=
            pvrdma::ObjectTableEntries;
        rdma->queuePairs.entries[1].attributes.timeout = 8;
        rdma->queuePairs.entries[1].attributes.retryCount = 2;
        sender_ring.tx.producerTail = htole(uint32_t{8});
        write(PairSenderQp, sender_ring);
        write(UarBarAddress + pvrdma::UarPageSize,
              htole(pvrdma::SqDoorbellAction | 1), MmioFlags);
        timingStage = TimingStage::PairVerifyStale;
        schedule(testEvent, curTick() + microseconds(10000));
        return;
      }
      case TimingStage::PairVerifyStale:
        break;
      default:
        panic("Invalid PVRDMA pair stage");
    }

    const auto sender_ring = read<pvrdma::RingState>(PairSenderQp);
    const auto receiver_ring = read<pvrdma::RingState>(PairReceiverQp);
    const auto sender_cq = read<pvrdma::Ring>(PairSenderCq +
        offsetof(pvrdma::RingState, rx));
    const auto receiver_cq = read<pvrdma::Ring>(PairReceiverCq +
        offsetof(pvrdma::RingState, rx));
    const auto error = read<pvrdma::CompletionQueueElement>(
        PairSenderCqe + 6 * pvrdma::CqeSize);
    panic_if(letoh(sender_ring.tx.consumerHead) != 8 ||
                 letoh(receiver_ring.rx.consumerHead) != 6 ||
                 letoh(sender_cq.producerTail) != 7 ||
                 letoh(receiver_cq.producerTail) != 6 ||
                 letoh(error.workRequestId) != 0x1007 ||
                 letoh(error.opcode) != 0 || letoh(error.status) != 12 ||
                 rdma->queuePairs.entries[1].attributes.sendPsn != 0x104 ||
                 peerRdma->queuePairs.entries[1].attributes.receivePsn !=
                     0x104 ||
                 rdma->memoryRegions.entries[1].activeReferences ||
                 peerRdma->memoryRegions.entries[1].activeReferences ||
                 rdma->queueStats.sqConsumed.value() != 8 ||
                 peerRdma->queueStats.rqConsumed.value() != 6 ||
                 rdma->queueStats.conservationViolations.value() != 0 ||
                 peerRdma->queueStats.conservationViolations.value() != 0 ||
                 rdma->transportActive() || peerRdma->transportActive(),
             "PVRDMA stale-QPN retry exhaustion did not terminate sender");
    inform("PVRDMA one-segment pair SEND/RECV test passed");
    exitSimLoop("PVRDMA transport pair test passed");
}

EthPacketPtr
PvrdmaTester::faultPacket(uint32_t psn)
{
    const uint8_t payload = static_cast<uint8_t>(psn);
    pvrdma::rocev2::Packet frame;
    frame.opcode = pvrdma::rocev2::Opcode::SendOnly;
    frame.destinationQpn = 1;
    frame.psn = psn;
    frame.payload = {&payload, 1};
    const pvrdma::rocev2::MacAddress source = {2, 0, 0, 0, 0, 1};
    const pvrdma::rocev2::MacAddress destination = {2, 0, 0, 0, 0, 2};
    return rocePacket(frame, source, destination);
}

void
PvrdmaTester::runFaultLink()
{
    using Direction = PvrdmaTestLink::Direction;
    using FrameId = PvrdmaTestLink::FrameId;
    const auto id = [](Direction direction, uint32_t psn) {
        return FrameId{direction, pvrdma::rocev2::Opcode::SendOnly,
                       pvrdma::rocev2::Syndrome::Ack, psn};
    };

    switch (timingStage) {
      case TimingStage::Configure:
        faultRejectOnce[1] = true;
        panic_if(!faultPort0.sendPacket(faultPacket(7)),
                 "PVRDMA fault link rejected backpressure packet");
        timingStage = TimingStage::FaultCheckBackpressure;
        schedule(testEvent, curTick() + 3);
        return;
      case TimingStage::FaultCheckBackpressure:
        panic_if(faultReceived[1] != std::vector<uint64_t>{7} ||
                     faultSendDone[0] != 1 || !faultDrainWhileRejected ||
                     testLink->drain() != DrainState::Drained,
                 "PVRDMA fault-link retained delivery was not retried once");
        testLink->dropOnce(id(Direction::Int0ToInt1, 2));
        testLink->duplicateOnce(id(Direction::Int0ToInt1, 3));
        testLink->holdOnce(id(Direction::Int0ToInt1, 4));
        testLink->delayOnce(id(Direction::Int0ToInt1, 5), 10);
        for (uint32_t value = 1; value <= 5; ++value) {
            panic_if(!faultPort0.sendPacket(faultPacket(value)),
                     "PVRDMA fault link rejected packet %u", value);
        }
        panic_if(!faultPort1.sendPacket(faultPacket(6)),
                 "PVRDMA fault link rejected reverse packet");
        timingStage = TimingStage::FaultCheckHeld;
        schedule(testEvent, curTick() + 2);
        return;
      case TimingStage::FaultCheckHeld:
        panic_if(faultReceived[0] != std::vector<uint64_t>{6} ||
                     faultReceived[1] !=
                         std::vector<uint64_t>({7, 1, 3, 3}) ||
                     faultSendDone[0] != 6 || faultSendDone[1] != 1 ||
                     testLink->heldPackets() != 1 ||
                     testLink->pendingRules() != 0 ||
                     testLink->drain() != DrainState::Draining,
                 "PVRDMA fault-link drop/duplicate/hold result mismatch");
        panic_if(!testLink->release(
                     id(Direction::Int0ToInt1, 4)) ||
                     testLink->release(id(Direction::Int0ToInt1, 4)),
                 "PVRDMA fault-link release was not one-shot");
        timingStage = TimingStage::FaultCheckReleased;
        schedule(testEvent, curTick() + 2);
        return;
      case TimingStage::FaultCheckReleased:
        panic_if(faultReceived[1] !=
                         std::vector<uint64_t>({7, 1, 3, 3, 4}) ||
                     testLink->heldPackets() != 0 ||
                     testLink->drain() != DrainState::Draining,
                 "PVRDMA fault-link release/drain result mismatch");
        timingStage = TimingStage::FaultCheckDelayed;
        schedule(testEvent, curTick() + 8);
        return;
      case TimingStage::FaultCheckDelayed:
        panic_if(faultReceived[1] !=
                         std::vector<uint64_t>({7, 1, 3, 3, 4, 5}) ||
                     faultSendDone[0] != 6 ||
                     testLink->drain() != DrainState::Drained,
                 "PVRDMA fault-link delay/final drain result mismatch");
        inform("PVRDMA deterministic fault-link test passed");
        exitSimLoop("PVRDMA fault-link test passed");
        return;
      default:
        panic("Invalid PVRDMA fault-link test stage");
    }
}

void
PvrdmaTester::run()
{
    if (testMode.find("pci-shared-intx") == 0) {
        runPciPair();
        return;
    }
    if (testMode == "public-pair" || testMode == "timing-public-pair") {
        runPublicPair();
        return;
    }
    if (testMode == "fault-link" || testMode == "timing-fault-link") {
        runFaultLink();
        return;
    }
    if (testMode.find("transport-review-load-") != std::string::npos ||
        testMode.find("transport-review-retire-") != std::string::npos) {
        runTransportReviewInterleaving();
        return;
    }
    if (testMode == "timing-transport-review-prefix-invalid-lkey-pair") {
        runTransportReviewPrefix();
        return;
    }
    if (testMode.find("transport-review-rnr-") != std::string::npos) {
        runTransportReviewRnr();
        return;
    }
    if (testMode == "reliability-pair" ||
        testMode == "timing-reliability-pair") {
        runReliabilityPair();
        return;
    }
    if (testMode == "reliability-rnr-pair" ||
        testMode == "timing-reliability-rnr-pair") {
        runReliabilityRnrPair();
        return;
    }
    if (testMode == "reliability-timeout-zero-pair" ||
        testMode == "timing-reliability-timeout-zero-pair") {
        runReliabilityTimeoutZeroPair();
        return;
    }
    if (testMode == "reliability-invalid-pair" ||
        testMode == "timing-reliability-invalid-pair") {
        runReliabilityInvalidPair();
        return;
    }
    if (testMode == "reliability-sequence-pair" ||
        testMode == "timing-reliability-sequence-pair") {
        runReliabilitySequencePair();
        return;
    }
    if (testMode == "reliability-unrelated-pair" ||
        testMode == "timing-reliability-unrelated-pair") {
        runReliabilityUnrelatedPair();
        return;
    }
    if (testMode == "reliability-cq-pair" ||
        testMode == "timing-reliability-cq-pair") {
        runReliabilityCqPair();
        return;
    }
    if (testMode == "reliability-cq-abort-pair" ||
        testMode == "timing-reliability-cq-abort-pair") {
        runReliabilityCqAbortPair();
        return;
    }
    if (testMode == "timing-reliability-precommit-abort-pair") {
        runReliabilityPrecommitAbortPair();
        return;
    }
    if (testMode == "timing-reliability-commit-pair") {
        runReliabilityCommitPair();
        return;
    }
    if (testMode == "timing-reliability-commit-boundary-pair") {
        runReliabilityCommitBoundaryPair();
        return;
    }
    if (testMode == "checkpoint-sq-terminal-drain-restore") {
        testCheckpointSqTerminalDrainRestore();
        return;
    }
    if (testMode == "sq-terminal-reset-no-peer" ||
        testMode == "timing-sq-terminal-drain-no-peer" ||
        testMode == "checkpoint-sq-terminal-drain-save") {
        runSqTerminalBackpressure();
        return;
    }
    if (testMode == "checkpoint-terminal-drain-restore") {
        testCheckpointTerminalDrainRestore();
        return;
    }
    if (testMode.find("terminal-reset-") != std::string::npos ||
        (testMode.find("terminal-drain-") != std::string::npos &&
         testMode != "checkpoint-terminal-drain-restore")) {
        runTerminalBackpressurePair();
        return;
    }
    if (testMode == "transport-pair" ||
        testMode == "timing-transport-pair") {
        runPair();
        return;
    }
    if (testMode == "semantic-pair" ||
        testMode == "timing-semantic-pair") {
        runSemanticPair();
        return;
    }
    if (testMode == "pipeline-throughput-pair" ||
        testMode == "pipeline-throughput-report-pair") {
        runPipelinePair();
        return;
    }
    if (testMode == "transport-stats-boundary-pair") {
        runTransportStatsBoundaryPair();
        return;
    }
    if (testMode == "request-observation-pair") {
        runRequestObservationPair();
        return;
    }
    if (testMode == "timing-mr") {
        runTimingMr();
        return;
    }
    if (testMode == "timing-queues" ||
        testMode == "timing-observation") {
        runTimingQueues();
        return;
    }
    if (testMode == "timing-completion") {
        runTimingCompletion();
        return;
    }
    if (testMode == "completion-errors") {
        runCompletionErrors();
        return;
    }
    if (testMode == "completion") {
        runCompletion();
        return;
    }
    if (testMode == "stats-reset") {
        runStatsReset();
        return;
    }
    if (testMode == "checkpoint-save") {
        testCheckpointSave();
        return;
    }
    if (testMode == "checkpoint-restore") {
        testCheckpointRestore();
        return;
    }
    if (testMode == "checkpoint-completion-save") {
        testCheckpointCompletionSave();
        return;
    }
    if (testMode == "checkpoint-completion-restore") {
        testCheckpointCompletionRestore();
        return;
    }
    if (testMode == "checkpoint-observation-save") {
        testCheckpointObservationSave();
        return;
    }
    if (testMode == "checkpoint-observation-restore") {
        testCheckpointObservationRestore();
        return;
    }

    panic_if(!system->isAtomicMode(),
             "PVRDMA visibility tester requires atomic mode");
    if (!dsrConfigured) {
        configurePci();
        configureDsr();
        if (commandTest) {
            schedule(testEvent, curTick() + 20 * sim_clock::as_int::us);
            return;
        }
        testCapabilities();
    } else {
        testCommand();
    }

    inform("PVRDMA atomic %s visibility test passed",
           commandTest ? "command response" : "DSR capability");
    exitSimLoop("PVRDMA atomic visibility test passed");
}

} // namespace gem5
