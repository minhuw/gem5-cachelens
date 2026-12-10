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

#include "mem/ruby/system/RubyDmaProbe.hh"

#include "base/logging.hh"
#include "sim/core.hh"
#include "sim/cur_tick.hh"
#include "sim/eventq.hh"

namespace gem5
{

namespace ruby
{

RubyDmaProbe::RubyDmaProbe(const Params &p)
    : SimObject(p), table(p.line_bytes, p.max_lines), staged(table),
      emit([this](const DmaFirstTouch::Event &e) { record(e); }),
      stats(this)
{
    if (!p.sample_file.empty()) {
        out = simout.create(p.sample_file, true, true);
        fatal_if(!out, "%s: cannot create %s", name(), p.sample_file);
        buffer.reserve(3 << 16);
        registerExitCallback([this]() {
            // An exit inside a partitioned stretch leaves staged calls.
            if (staged.staging())
                applyStaged(MaxTick);
            std::lock_guard<std::mutex> guard(recordLock);
            flush();
            out->stream()->flush();
        });
    }
}

unsigned
RubyDmaProbe::addSource(const std::string &name)
{
    return staged.addSource(name);
}

void
RubyDmaProbe::dmaWrite(unsigned source, Addr addr, unsigned size)
{
    if (staged.staging())
        stage(source, DmaFirstTouchStage::Write, addr, size, false, -1);
    else
        started(table.dmaWrite(addr, size, curTick(), emit));
}

void
RubyDmaProbe::cpuAccess(unsigned source, Addr addr, unsigned size,
                        bool store, int port)
{
    if (staged.staging())
        stage(source, DmaFirstTouchStage::Access, addr, size, store, port);
    else
        table.access(addr, size, curTick(), store, port, emit);
}

void
RubyDmaProbe::dmaRead(unsigned source, Addr addr, unsigned size)
{
    if (staged.staging())
        stage(source, DmaFirstTouchStage::DeviceRead, addr, size, false, -1);
    else
        table.deviceRead(addr, size, curTick(), emit);
}

void
RubyDmaProbe::stage(unsigned source, DmaFirstTouchStage::Kind kind,
                    Addr addr, unsigned size, bool store, int port)
{
    // Each port runs on one queue thread: its staged calls need no lock.
    fatal_if(!staged.claim(source, curEventQueue()),
             "%s: a port's calls came from two event queues", name());
    // Fenced (one host thread): nothing later can lie below curTick. In
    // thread mode the appends apply nothing and take no shared lock.
    const bool eager = !inParallelMode;
    uint64_t lines = staged.append(source, kind, addr, size, curTick(), store,
                                   port, eager, emit);
    if (eager)
        started(lines);
}

void
RubyDmaProbe::applyStaged(Tick before)
{
    started(staged.apply(before, emit));
}

void
RubyDmaProbe::started(uint64_t lines)
{
    std::lock_guard<std::mutex> guard(recordLock);
    stats.dmaLines += lines;
    stats.overflow = table.overflow();
}

void
RubyDmaProbe::beginWhileStopped()
{
    staged.begin();
}

void
RubyDmaProbe::fenceWhileStopped()
{
    // Every queue has passed every tick below the fence.
    applyStaged(curTick());
}

void
RubyDmaProbe::endWhileStopped()
{
    started(staged.end(emit));
}

void
RubyDmaProbe::preDumpStats()
{
    SimObject::preDumpStats();
    // Dumps run with every queue stopped at curTick.
    if (staged.staging())
        applyStaged(curTick());
}

void
RubyDmaProbe::record(const DmaFirstTouch::Event &e)
{
    std::lock_guard<std::mutex> guard(recordLock);
    if (e.rewritten) {
        ++stats.rewritten;
    } else if (e.deviceRead) {
        ++stats.deviceReads;
    } else {
        ++stats.samples;
        if (e.store)
            ++stats.storeSamples;
        stats.wNs.sample((e.end - e.dma) / 1000);
    }
    if (!out)
        return;
    fatal_if(e.line >> 48, "%s: line %#x above 48 bits", name(), e.line);
    buffer.push_back(e.dma);
    buffer.push_back(e.end);
    buffer.push_back(e.line | (e.store ? 1 : 0) | (e.rewritten ? 2 : 0) |
                     (e.deviceRead ? 4 : 0) |
                     (uint64_t(e.port & 0xffff) << 48));
    if (buffer.size() >= (3 << 16))
        flush();
}

void
RubyDmaProbe::flush()
{
    if (!out || buffer.empty())
        return;
    out->stream()->write(reinterpret_cast<const char *>(buffer.data()),
                         buffer.size() * sizeof(uint64_t));
    fatal_if(!*out->stream(), "%s: sample write failed", name());
    buffer.clear();
}

RubyDmaProbe::ProbeStats::ProbeStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(dmaLines, statistics::units::Count::get(),
               "lines whose W clock a device DMA write started"),
      ADD_STAT(rewritten, statistics::units::Count::get(),
               "lines DMA-written again before any CPU access"),
      ADD_STAT(deviceReads, statistics::units::Count::get(),
               "lines read by device DMA before any CPU access"),
      ADD_STAT(samples, statistics::units::Count::get(),
               "first CPU accesses after a DMA write (W samples)"),
      ADD_STAT(storeSamples, statistics::units::Count::get(),
               "W samples whose first access is a store"),
      ADD_STAT(overflow, statistics::units::Count::get(),
               "DMA-written lines not tracked: table full"),
      ADD_STAT(wNs, statistics::units::Count::get(),
               "W: DMA write to first CPU access, ns")
{
    wNs.init(64).flags(statistics::pdf | statistics::nozero);
}

} // namespace ruby
} // namespace gem5
