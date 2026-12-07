// Copyright (c) 2026
// SPDX-License-Identifier: BSD-3-Clause

/* @file
 * One end of a full-duplex Ethernet link whose two ends may run on different
 * event queues (thread partitions).
 */

#ifndef __DEV_NET_SPLIT_ETHERLINK_HH__
#define __DEV_NET_SPLIT_ETHERLINK_HH__

#include "dev/net/etherint.hh"
#include "dev/net/etherpkt.hh"
#include "params/SplitEtherLink.hh"
#include "sim/cross_domain.hh"
#include "sim/eventq.hh"
#include "sim/sim_object.hh"

namespace gem5
{

class EtherDump;

/**
 * Each end models the direction it transmits exactly as EtherLink::Link
 * does: a frame occupies the end for ceil((simLength + packet_overhead) *
 * ticks/byte + 1) ticks, the local device sees busy/sendDone on its own
 * queue, and the frame arrives at the peer end delay ticks after it has
 * left. The arrival crosses to the peer's queue as a CrossDomainEndpoint
 * call, so delay is the link's partition lookahead; same-tick arrivals keep
 * their transmit order. Put both ends on one queue and the two directions
 * behave like an EtherLink whose arrival events run at Minimum_Pri.
 */
class SplitEtherLink : public SimObject
{
  private:
    class Interface : public EtherInt
    {
      private:
        SplitEtherLink &end;

      public:
        Interface(const std::string &name, SplitEtherLink &e)
            : EtherInt(name), end(e) {}
        bool recvPacket(EthPacketPtr packet) override
        {
            return end.transmit(packet);
        }
        // The local device's completion; a link end has nothing to resume.
        void sendDone() override {}
        bool isBusy() override { return end.busy(); }
        void transmitted() { peer->sendDone(); }
    };

    Interface interface;
    SplitEtherLink *peerEnd;
    const double ticksPerByte;
    const unsigned packetOverhead;
    const Tick linkDelay;
    EtherDump *const dump;
    CrossDomainEndpoint wire;

    EthPacketPtr packet;
    EventFunctionWrapper doneEvent;

    bool busy() const { return (bool)packet; }
    bool transmit(EthPacketPtr packet);
    void txDone();
    void arrive(EthPacketPtr packet);

  public:
    using Params = SplitEtherLinkParams;
    SplitEtherLink(const Params &p);

    Port &getPort(const std::string &if_name,
                  PortID idx=InvalidPortID) override;
    void init() override;
    DrainState drain() override;
    void serialize(CheckpointOut &cp) const override;
    void unserialize(CheckpointIn &cp) override;
};

} // namespace gem5

#endif // __DEV_NET_SPLIT_ETHERLINK_HH__
