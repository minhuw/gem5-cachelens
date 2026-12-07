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
#include <vector>

#include "base/output.hh"
#include "base/statistics.hh"
#include "base/types.hh"
#include "mem/ruby/system/DmaFirstTouch.hh"
#include "params/RubyDmaProbe.hh"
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
 */
class RubyDmaProbe : public SimObject
{
  public:
    PARAMS(RubyDmaProbe);
    RubyDmaProbe(const Params &p);

    void dmaWrite(Addr addr, unsigned size);
    void cpuAccess(Addr addr, unsigned size, bool store, int port);
    void dmaRead(Addr addr, unsigned size);

  private:
    void record(const DmaFirstTouch::Event &event);
    void flush();

    DmaFirstTouch table;
    DmaFirstTouch::Emit emit;
    std::mutex recordLock;
    OutputStream *out = nullptr;
    std::vector<uint64_t> buffer;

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
