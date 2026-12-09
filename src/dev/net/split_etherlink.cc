// Copyright (c) 2026
// SPDX-License-Identifier: BSD-3-Clause

#include "dev/net/split_etherlink.hh"

#include <cmath>

#include "base/logging.hh"
#include "base/trace.hh"
#include "debug/Ethernet.hh"
#include "dev/net/etherdump.hh"

namespace gem5
{

SplitEtherLink::SplitEtherLink(const Params &p)
    : SimObject(p), interface(name() + ".int0", *this), peerEnd(p.peer),
      ticksPerByte(p.speed), packetOverhead(p.packet_overhead),
      linkDelay(p.delay), dump(p.dump),
      wire(TimingFenceDomain::EtherLink, name()),
      doneEvent([this]{ txDone(); }, name())
{
    fatal_if(!linkDelay, "%s: a split link needs a nonzero delay", name());
}

Port &
SplitEtherLink::getPort(const std::string &if_name, PortID idx)
{
    if (if_name == "int0")
        return interface;
    return SimObject::getPort(if_name, idx);
}

void
SplitEtherLink::init()
{
    // Only one end names the other (configuration graphs are acyclic).
    if (peerEnd) {
        fatal_if(peerEnd == this || (peerEnd->peerEnd && peerEnd->peerEnd != this),
                 "%s: inconsistent split link peer", name());
        peerEnd->peerEnd = this;
    }
    fatal_if(!interface.isConnected(), "%s: int0 not connected", name());
    SimObject::init();
}

bool
SplitEtherLink::transmit(EthPacketPtr pkt)
{
    if (busy()) {
        DPRINTF(Ethernet, "packet not sent, link busy\n");
        return false;
    }
    fatal_if(!peerEnd, "%s: split link has no peer end", name());
    DPRINTF(Ethernet, "packet sent: len=%d\n", pkt->length);
    packet = pkt;
    // Same occupancy as EtherLink::Link::transmit (delay_var is not modeled).
    const double wireLength = double(pkt->simLength) + packetOverhead;
    Tick delay = (Tick)ceil((wireLength * ticksPerByte) + 1.0);
    schedule(doneEvent, curTick() + delay);
    return true;
}

void
SplitEtherLink::txDone()
{
    if (dump)
        dump->dump(packet);
    EthPacketPtr sent = packet;
    SplitEtherLink *far = peerEnd;
    crossDomainCall(wire, *far, curTick() + linkDelay,
                    [far, sent] { far->arrive(sent); });
    packet = nullptr;
    interface.transmitted();
    if (!busy() && drainState() == DrainState::Draining)
        signalDrainDone();
}

void
SplitEtherLink::arrive(EthPacketPtr pkt)
{
    DPRINTF(Ethernet, "packet received: len=%d\n", pkt->length);
    // EtherLink drops a frame its receiver refuses; so does this end.
    interface.sendPacket(pkt);
}

DrainState
SplitEtherLink::drain()
{
    return busy() ? DrainState::Draining : DrainState::Drained;
}

void
SplitEtherLink::serialize(CheckpointOut &cp) const
{
    fatal_if(busy() || wire.pending(),
             "%s: cannot checkpoint a split link with frames in flight", name());
}

void
SplitEtherLink::unserialize(CheckpointIn &cp)
{
}

} // namespace gem5
