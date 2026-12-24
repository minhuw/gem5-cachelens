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

#include "mem/ruby/system/DmaFirstTouch.hh"

#include <algorithm>
#include <cassert>
#include <tuple>

#include "base/intmath.hh"
#include "base/logging.hh"

namespace gem5
{

namespace ruby
{

DmaFirstTouch::DmaFirstTouch(unsigned line_bytes, uint64_t max_lines)
    : lineMask(~Addr(line_bytes - 1)), maxLines(max_lines)
{
    assert(isPowerOf2(line_bytes));
}

DmaFirstTouch::Stripe &
DmaFirstTouch::stripe(Addr line)
{
    return stripes[(line >> 6) % Stripes];
}

unsigned
DmaFirstTouch::dmaWrite(Addr addr, unsigned size, Tick now, const Emit &emit,
                        const std::vector<DmaLlcWrite> &llc)
{
    unsigned started = 0;
    size_t n = 0;
    for (Addr line = addr & lineMask; line < addr + size;
         line += ~lineMask + 1, ++n) {
        assert(llc.empty() || n < llc.size());
        const DmaLlcWrite outcome = llc.empty() ? DmaLlcWrite{} : llc[n];
        Stripe &s = stripe(line);
        std::lock_guard<std::mutex> guard(s.lock);
        auto it = s.lines.find(line);
        if (it != s.lines.end()) {
            emit({it->second.dma, now, line, false, true, -1, false,
                  it->second.llc});
            it->second = {now, outcome};
        } else if (count.load() < maxLines) {
            s.lines.emplace(line, Line{now, outcome});
            ++count;
        } else {
            ++dropped;
            continue;
        }
        ++started;
    }
    return started;
}

void
DmaFirstTouch::access(Addr addr, unsigned size, Tick now, bool store,
                      int port, const Emit &emit)
{
    for (Addr line = addr & lineMask; line < addr + size;
         line += ~lineMask + 1) {
        Stripe &s = stripe(line);
        std::lock_guard<std::mutex> guard(s.lock);
        auto it = s.lines.find(line);
        if (it == s.lines.end())
            continue;
        emit({it->second.dma, now, line, store, false, port, false,
              it->second.llc});
        s.lines.erase(it);
        --count;
    }
}

void
DmaFirstTouch::deviceRead(Addr addr, unsigned size, Tick now,
                          const Emit &emit)
{
    for (Addr line = addr & lineMask; line < addr + size;
         line += ~lineMask + 1) {
        Stripe &s = stripe(line);
        std::lock_guard<std::mutex> guard(s.lock);
        auto it = s.lines.find(line);
        if (it == s.lines.end())
            continue;
        emit({it->second.dma, now, line, false, false, -1, true,
              it->second.llc});
        s.lines.erase(it);
        --count;
    }
}

bool
DmaFirstTouch::tracksUnlocked(Addr addr, unsigned size)
{
    for (Addr line = addr & lineMask; line < addr + size;
         line += ~lineMask + 1) {
        const Stripe &s = stripe(line);
        if (s.lines.count(line))
            return true;
    }
    return false;
}

unsigned
DmaFirstTouchStage::addSource(const std::string &name)
{
    panic_if(active, "DMA first-touch source %s added while staging", name);
    sources.emplace_back();
    sources.back().name = name;
    return sources.size() - 1;
}

void
DmaFirstTouchStage::begin()
{
    panic_if(active, "DMA first-touch staging already active");
    std::vector<unsigned> order(sources.size());
    for (unsigned i = 0; i < order.size(); ++i)
        order[i] = i;
    std::sort(order.begin(), order.end(), [this](unsigned a, unsigned b) {
        return sources[a].name < sources[b].name;
    });
    for (unsigned r = 0; r < order.size(); ++r) {
        panic_if(r && sources[order[r]].name == sources[order[r - 1]].name,
                 "DMA first-touch sources share the name %s",
                 sources[order[r]].name);
        Source &s = sources[order[r]];
        s.rank = r;
        s.owner = nullptr;
        panic_if(!s.ops.empty(), "DMA first-touch ops staged before begin");
    }
    latest = 0;
    active = true;
}

bool
DmaFirstTouchStage::claim(unsigned source, const void *thread)
{
    Source &s = sources[source];
    if (!s.owner)
        s.owner = thread;
    return s.owner == thread;
}

uint64_t
DmaFirstTouchStage::append(unsigned source, Kind kind, Addr addr,
                           unsigned size, Tick tick, bool store, int port,
                           bool eager, const DmaFirstTouch::Emit &emit,
                           std::vector<DmaLlcWrite> llc)
{
    panic_if(!active, "DMA first-touch append while not staging");
    uint64_t started = 0;
    if (eager) {
        if (tick > latest)
            started = apply(tick, emit);
        latest = std::max(latest, tick);
    }
    Source &s = sources[source];
    panic_if(!s.ops.empty() && tick < s.ops.back().tick,
             "DMA first-touch source %s went back in time", s.name);
    s.ops.push_back({tick, s.seq++, addr, size, port, epoch, kind, store,
                     kind == Access && table.tracksUnlocked(addr, size),
                     std::move(llc)});
    return started;
}

bool
DmaFirstTouchStage::writes(const Op &op) const
{
    const Addr mask = table.lineAddressMask();
    for (Addr line = op.addr & mask; line < op.addr + op.size;
         line += ~mask + 1) {
        if (std::binary_search(written.begin(), written.end(), line))
            return true;
    }
    return false;
}

uint64_t
DmaFirstTouchStage::apply(Tick before, const DmaFirstTouch::Emit &emit)
{
    const Addr mask = table.lineAddressMask();
    written.clear();
    for (const Source &s : sources) {
        for (const Op &op : s.ops) {
            if (op.tick >= before)
                break;
            if (op.kind != Write)
                continue;
            for (Addr line = op.addr & mask; line < op.addr + op.size;
                 line += ~mask + 1)
                written.push_back(line);
        }
    }
    std::sort(written.begin(), written.end());
    batch.clear();
    for (Source &s : sources) {
        size_t n = 0;
        for (; n < s.ops.size() && s.ops[n].tick < before; ++n) {
            const Op &op = s.ops[n];
            // A fresh tag that saw no tracked line: no-op unless this batch
            // DMA-writes one of its lines.
            if (op.kind == Access && op.epoch == epoch && !op.tracked &&
                !writes(op))
                continue;
            batch.push_back({op.tick, s.rank, op.seq, std::move(s.ops[n])});
        }
        s.ops.erase(s.ops.begin(), s.ops.begin() + n);
    }
    if (batch.empty())
        return 0;
    std::sort(batch.begin(), batch.end(), [](const Ranked &a,
                                             const Ranked &b) {
        return std::tie(a.tick, a.rank, a.seq) <
               std::tie(b.tick, b.rank, b.seq);
    });
    uint64_t started = 0;
    for (const Ranked &r : batch) {
        const Op &op = r.op;
        if (op.kind == Write)
            started += table.dmaWrite(op.addr, op.size, op.tick, emit,
                                      op.llc);
        else if (op.kind == Access)
            table.access(op.addr, op.size, op.tick, op.store, op.port, emit);
        else
            table.deviceRead(op.addr, op.size, op.tick, emit);
    }
    ++epoch;
    return started;
}

uint64_t
DmaFirstTouchStage::end(const DmaFirstTouch::Emit &emit)
{
    panic_if(!active, "DMA first-touch staging not active");
    uint64_t started = apply(MaxTick, emit);
    active = false;
    return started;
}

} // namespace ruby
} // namespace gem5
