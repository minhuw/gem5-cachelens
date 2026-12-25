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

#include "mem/ruby/system/DmaLlcHistory.hh"

#include "base/logging.hh"

namespace gem5
{

namespace ruby
{

void
DmaLlcHistory::note(Addr line, int kind, int version, Tick now)
{
    // A note whose trigger stalled is overwritten by the retry; drop the
    // stale rest now and then so the map stays small.
    if (notes.size() > 4096) {
        for (auto it = notes.begin(); it != notes.end();) {
            if (it->second.tick < now)
                it = notes.erase(it);
            else
                ++it;
        }
    }
    notes[line] = {now, requesterClass(kind, version)};
}

uint16_t
DmaLlcHistory::consume(Addr line, Tick now)
{
    auto it = notes.find(line);
    if (it == notes.end())
        return Unnoted;
    const Note n = it->second;
    notes.erase(it);
    return n.tick == now ? n.requester : uint16_t(Unnoted);
}

void
DmaLlcHistory::fill(Addr line, int way, Tick now)
{
    Line &l = history[line];
    panic_if(l.resident, "LLC history: %#x filled while resident", line);
    l.resident = true;
    l.fill = now;
    l.fillWay = way;
    l.fillClass = consume(line, now);
}

void
DmaLlcHistory::evict(Addr line, int way, Tick now)
{
    auto it = history.find(line);
    panic_if(it == history.end() || !it->second.resident,
             "LLC history: %#x evicted while not resident", line);
    Line &l = it->second;
    panic_if(l.fillWay != way, "LLC history: %#x filled in way %d, "
             "evicted from way %d", line, l.fillWay, way);
    l.resident = false;
    l.evict = now;
    l.evictWay = way;
    l.evictClass = consume(line, now);
    l.evictedFill = l.fill;
    l.evictedFillClass = l.fillClass;
}

void
DmaLlcHistory::dmaWriteLookup(Addr line, bool hit, int way, Tick now)
{
    DmaLlcWrite w;
    w.lookup = now;
    markDma(line);
    auto it = history.find(line);
    const bool known = it != history.end();
    panic_if(hit != (known && it->second.resident),
             "LLC history: DMA write %s of %#x, which is %sresident",
             hit ? "hit" : "miss", line, hit ? "not " : "");
    if (hit) {
        const Line &l = it->second;
        panic_if(l.fillWay != way, "LLC history: %#x filled in way %d, "
                 "DMA write hit in way %d", line, l.fillWay, way);
        w.outcome = DmaLlcWrite::Hit;
        w.way = way;
        w.a = l.fill;
        w.clsA = l.fillClass;
        w.b = l.evict;
        w.clsB = l.evictClass;
    } else {
        w.outcome = DmaLlcWrite::Miss;
        if (known) {
            const Line &l = it->second;
            w.way = l.evictWay;
            w.a = l.evict;
            w.clsA = l.evictClass;
            w.b = l.evictedFill;
            w.clsB = l.evictedFillClass;
        }
    }
    pending[line] = w;
}

void
DmaLlcHistory::access(Addr line, int kind, int version, Tick now)
{
    Line &l = history[line];
    l.lastRequest = now;
    l.lastRequestClass = requesterClass(kind, version);
}

void
DmaLlcHistory::markDma(Addr line)
{
    history[line].dmaEver = true;
}

DmaLlcHistory::Summary
DmaLlcHistory::summary(Addr line) const
{
    Summary s;
    auto it = history.find(line);
    if (it == history.end())
        return s;
    const Line &l = it->second;
    if (l.resident) {
        s.fill = l.fill;
        s.fillClass = l.fillClass;
    }
    s.lastRequest = l.lastRequest;
    s.lastRequestClass = l.lastRequestClass;
    s.dmaEver = l.dmaEver;
    return s;
}

DmaLlcWrite
DmaLlcHistory::take(Addr line)
{
    auto it = pending.find(line);
    if (it == pending.end())
        return {};
    const DmaLlcWrite w = it->second;
    pending.erase(it);
    return w;
}

} // namespace ruby
} // namespace gem5
