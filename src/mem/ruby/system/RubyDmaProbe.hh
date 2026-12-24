/*
 * Copyright (c) 2026 minhuw
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef __MEM_RUBY_SYSTEM_RUBYDMAPROBE_HH__
#define __MEM_RUBY_SYSTEM_RUBYDMAPROBE_HH__

#include <mutex>
#include <string>
#include <vector>

#include "base/output.hh"
#include "base/statistics.hh"
#include "base/types.hh"
#include "mem/ruby/system/DmaFirstTouch.hh"
#include "mem/ruby/system/DmaLlcHistory.hh"
#include "params/RubyDmaProbe.hh"
#include "sim/partition_participant.hh"
#include "sim/sim_object.hh"

namespace gem5
{

namespace ruby
{

/**
 * Time from a device DMA write of a line to the first CPU access of that
 * line (W). RubyPorts with dma_probe_device record their completed writes;
 * every other RubyPort reports each issued request. Samples go to the
 * stats (ns histogram) and, optionally, to a binary file of 3 x uint64
 * records: DMA tick, end tick, line | flags (bit 0 store, bit 1 rewritten
 * by DMA before any CPU access, bit 2 read by device DMA before any CPU
 * access) | port << 48.
 *
 * With llc_file, the DDIO LLC banks also report every fill, eviction,
 * requester note and DMA write lookup (llc*), and each record above gets
 * a record in llc_file, in the same order, of 5 x uint64: LLC lookup tick
 * (0: no lookup seen), tick a, tick b, line | outcome (0 none, 1 miss,
 * 2 hit), clsA | clsB << 16 | uint8(way) << 32 (DmaLlcWrite). Off, the
 * banks report nothing and nothing else changes.
 *
 * While the run is partitioned (fenced or thread), every port's calls are
 * staged (DmaFirstTouchStage) and applied in (tick, port, sequence) order
 * at each fence, before each stats dump and at the end, so both modes
 * produce the same samples, stats and file whatever the host order.
 */
class RubyDmaProbe : public SimObject, private PartitionParticipant
{
  public:
    PARAMS(RubyDmaProbe);
    RubyDmaProbe(const Params &p);

    /** A RubyPort's source id; construction time only. */
    unsigned addSource(const std::string &name);
    void dmaWrite(unsigned source, Addr addr, unsigned size);
    void cpuAccess(unsigned source, Addr addr, unsigned size, bool store,
                   int port);
    void dmaRead(unsigned source, Addr addr, unsigned size);

    /** Whether the LLC is tracked (llc_file set). */
    bool llcTracking() const { return llcOut != nullptr; }
    void llcNote(Addr line, int kind, int version);
    void llcFill(Addr line, int way);
    void llcEvict(Addr line, int way);
    void llcDmaWriteLookup(Addr line, bool hit, int way);

    void preDumpStats() override;

  private:
    void beginWhileStopped() override;
    void fenceWhileStopped() override;
    void endWhileStopped() override;
    void stage(unsigned source, DmaFirstTouchStage::Kind kind, Addr addr,
               unsigned size, bool store, int port,
               std::vector<DmaLlcWrite> outcomes = {});
    void applyStaged(Tick before);
    void started(uint64_t lines);
    void record(const DmaFirstTouch::Event &event);
    void flush();

    DmaFirstTouch table;
    DmaFirstTouchStage staged;
    DmaFirstTouch::Emit emit;
    std::mutex recordLock;
    OutputStream *out = nullptr;
    std::vector<uint64_t> buffer;
    OutputStream *llcOut = nullptr;
    std::vector<uint64_t> llcBuffer;
    std::mutex llcLock;
    DmaLlcHistory llc;

    struct ProbeStats : public statistics::Group
    {
        ProbeStats(statistics::Group *parent);

        statistics::Scalar dmaLines;
        statistics::Scalar rewritten;
        statistics::Scalar deviceReads;
        statistics::Scalar samples;
        statistics::Scalar storeSamples;
        statistics::Scalar overflow;
        statistics::Histogram wNs;
    } stats;
};

} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_SYSTEM_RUBYDMAPROBE_HH__
