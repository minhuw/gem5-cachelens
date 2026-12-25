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

#include "base/cprintf.hh"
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
    fatal_if(!p.llc_file.empty() && p.sample_file.empty(),
             "%s: llc_file needs sample_file", name());
    if (!p.victim_file.empty()) {
        victimOut = simout.create(p.victim_file, true, true);
        fatal_if(!victimOut, "%s: cannot create %s", name(), p.victim_file);
        victimBuffer.reserve(1 << 18);
    }
    l2Prefix = p.l2_request_file;
    if (victimOut || !l2Prefix.empty()) {
        registerExitCallback([this]() {
            std::lock_guard<std::mutex> guard(llcLock);
            flushV2();
        });
    }
    if (!p.sample_file.empty()) {
        out = simout.create(p.sample_file, true, true);
        fatal_if(!out, "%s: cannot create %s", name(), p.sample_file);
        buffer.reserve(3 << 16);
        if (!p.llc_file.empty()) {
            llcOut = simout.create(p.llc_file, true, true);
            fatal_if(!llcOut, "%s: cannot create %s", name(), p.llc_file);
            llcBuffer.reserve(5 << 16);
        }
        registerExitCallback([this]() {
            // An exit inside a partitioned stretch leaves staged calls.
            if (staged.staging())
                applyStaged(MaxTick);
            std::lock_guard<std::mutex> guard(recordLock);
            flush();
            out->stream()->flush();
            if (llcOut)
                llcOut->stream()->flush();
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
    // The DMA sequencer holds a request's lines until this callback, so
    // each line's last LLC write lookup is this write's: take it now,
    // before any staging.
    std::vector<DmaLlcWrite> outcomes;
    if (llcOut) {
        std::lock_guard<std::mutex> guard(llcLock);
        const Addr mask = table.lineAddressMask();
        for (Addr line = addr & mask; line < addr + size; line += ~mask + 1)
            outcomes.push_back(llc.take(line));
    }
    if (staged.staging())
        stage(source, DmaFirstTouchStage::Write, addr, size, false, -1,
              std::move(outcomes));
    else
        started(table.dmaWrite(addr, size, curTick(), emit, outcomes));
}

void
RubyDmaProbe::llcNote(Addr line, int kind, int version)
{
    std::lock_guard<std::mutex> guard(llcLock);
    llc.note(line, kind, version, curTick());
}

void
RubyDmaProbe::llcFill(Addr line, int way)
{
    std::lock_guard<std::mutex> guard(llcLock);
    llc.fill(line, way, curTick());
}

void
RubyDmaProbe::llcEvict(Addr line, int way)
{
    std::lock_guard<std::mutex> guard(llcLock);
    llc.evict(line, way, curTick());
}

void
RubyDmaProbe::llcDmaWriteLookup(Addr line, bool hit, int way)
{
    std::lock_guard<std::mutex> guard(llcLock);
    // Without llc_file nothing takes the lookup: keep only dmaEver.
    if (llcOut)
        llc.dmaWriteLookup(line, hit, way, curTick());
    else
        llc.markDma(line);
}

void
RubyDmaProbe::llcAccess(Addr line, int kind, int version)
{
    std::lock_guard<std::mutex> guard(llcLock);
    llc.access(line, kind, version, curTick());
}

void
RubyDmaProbe::llcVictimNote(Addr victim, const VictimNote &note)
{
    std::lock_guard<std::mutex> guard(llcLock);
    // A note whose trigger stalled is overwritten by the retry; drop the
    // stale rest now and then.
    if (victimNotes.size() > 4096) {
        for (auto it = victimNotes.begin(); it != victimNotes.end();) {
            if (it->second.tick < note.tick)
                it = victimNotes.erase(it);
            else
                ++it;
        }
    }
    victimNotes[victim] = note;
}

void
RubyDmaProbe::llcVictim(Addr victim, int way, int64_t set, Tick victim_touch,
                        bool touch_known, std::vector<VictimWay> &ways,
                        unsigned assoc, int io_ways)
{
    std::lock_guard<std::mutex> guard(llcLock);
    const Tick now = curTick();
    if (!victimHeader) {
        victimBuffer.insert(victimBuffer.end(),
                            {VictimMagic, VictimHeaderWords + assoc, assoc,
                             uint64_t(int64_t(io_ways))});
        victimHeader = true;
    }
    fatal_if(ways.size() != assoc, "%s: %d ways reported for a %d-way set",
             name(), ways.size(), assoc);
    for (VictimWay &v : ways)
        if (v.valid)
            v.dmaEver = llc.summary(v.line).dmaEver;
    const VictimNote *note = nullptr;
    auto it = victimNotes.find(victim);
    if (it != victimNotes.end()) {
        if (it->second.tick == now)
            note = &it->second;
    }
    encodeVictim(victimBuffer, now, victim, way, set, note,
                 llc.summary(victim), victim_touch, touch_known, ways);
    if (it != victimNotes.end())
        victimNotes.erase(it);
    if (victimBuffer.size() >= (1 << 18))
        writeWords(victimOut, victimBuffer);
}

void
RubyDmaProbe::l2Request(int version, Addr line, int type)
{
    fatal_if(version < 0 || version >= int(L2Slots),
             "%s: private L2 version %d", name(), version);
    L2Slot &slot = l2Slots[version];
    if (!slot.out) {
        std::lock_guard<std::mutex> guard(l2CreateLock);
        const std::string path = csprintf("%s-c%d.bin", l2Prefix, version);
        slot.out = simout.create(path, true, true);
        fatal_if(!slot.out, "%s: cannot create %s", name(), path);
        slot.stream.buffer.reserve(1 << 14);
    }
    slot.stream.add(curTick(), line, type);
    if (slot.stream.buffer.size() >= (1 << 14))
        writeWords(slot.out, slot.stream.buffer);
}

void
RubyDmaProbe::writeWords(OutputStream *os, std::vector<uint64_t> &words)
{
    if (words.empty())
        return;
    os->stream()->write(reinterpret_cast<const char *>(words.data()),
                        words.size() * sizeof(uint64_t));
    fatal_if(!*os->stream(), "%s: probe v2 write failed", name());
    words.clear();
}

void
RubyDmaProbe::flushV2()
{
    if (victimOut) {
        writeWords(victimOut, victimBuffer);
        victimOut->stream()->flush();
    }
    for (L2Slot &slot : l2Slots) {
        if (slot.out) {
            writeWords(slot.out, slot.stream.buffer);
            slot.out->stream()->flush();
        }
    }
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
                    Addr addr, unsigned size, bool store, int port,
                    std::vector<DmaLlcWrite> outcomes)
{
    // Each port runs on one queue thread: its staged calls need no lock.
    fatal_if(!staged.claim(source, curEventQueue()),
             "%s: a port's calls came from two event queues", name());
    // Fenced (one host thread): nothing later can lie below curTick. In
    // thread mode the appends apply nothing and take no shared lock.
    const bool eager = !inParallelMode;
    uint64_t lines = staged.append(source, kind, addr, size, curTick(), store,
                                   port, eager, emit, std::move(outcomes));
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
    // Every queue is stopped: the v2 buffers can be written out.
    if (victimOut || !l2Prefix.empty()) {
        std::lock_guard<std::mutex> guard(llcLock);
        flushV2();
    }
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
    if (llcOut) {
        const DmaLlcWrite &w = e.llc;
        llcBuffer.push_back(w.lookup);
        llcBuffer.push_back(w.a);
        llcBuffer.push_back(w.b);
        llcBuffer.push_back(e.line | w.outcome);
        llcBuffer.push_back(uint64_t(w.clsA) | (uint64_t(w.clsB) << 16) |
                            (uint64_t(uint8_t(w.way)) << 32));
    }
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
    if (llcOut) {
        llcOut->stream()->write(
            reinterpret_cast<const char *>(llcBuffer.data()),
            llcBuffer.size() * sizeof(uint64_t));
        fatal_if(!*llcOut->stream(), "%s: LLC record write failed", name());
        llcBuffer.clear();
    }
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
