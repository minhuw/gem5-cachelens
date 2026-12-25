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

#ifndef __MEM_RUBY_SYSTEM_DMALLCHISTORY_HH__
#define __MEM_RUBY_SYSTEM_DMALLCHISTORY_HH__

#include <cstdint>
#include <unordered_map>

#include "base/types.hh"

namespace gem5
{

namespace ruby
{

/**
 * The LLC outcome of one device DMA write of a line, as the DDIO LLC
 * accepted it (observation only).
 *
 * Hit: way is the line's way; a/clsA are the tick and requester class of
 * the fill that brought the line in; b/clsB the line's eviction before
 * that fill (0/Never: none). Miss: a/clsA are the tick and evictor class
 * of the line's last eviction (0/Never: never in the LLC), way the way it
 * left, b/clsB the tick and class of that residency's fill.
 */
struct DmaLlcWrite
{
    enum Outcome : uint8_t { None = 0, Miss = 1, Hit = 2 };
    Tick lookup = 0;
    Tick a = 0;
    Tick b = 0;
    uint16_t clsA = 0;
    uint16_t clsB = 0;
    int8_t way = -1;
    uint8_t outcome = None;
};

/**
 * Every LLC line's current residency (fill tick, way, requester class)
 * and last eviction (tick, way, evictor class, the evicted residency's
 * fill), and the last DMA write lookup of each line until the device port
 * takes it. Requester classes: kind | requester version << 4. A note
 * names the requester of the protocol event the cache is about to trigger
 * on a line (its fill, or its eviction as a victim); a fill or eviction of
 * that line in the same tick takes it, anything else is Unnoted. Not
 * thread-safe.
 */
class DmaLlcHistory
{
  public:
    enum Kind : uint16_t
    {
        Never = 0,         // no such event
        Dma = 1,           // a device DMA request
        CoreRead = 2,      // GETS / GET_INSTR
        CoreStore = 3,     // GETX / UPGRADE
        CoreWriteback = 4, // PUTX
        OtherRequest = 5,  // any other request type
        Unnoted = 6,       // no note (e.g. a directory invalidation)
    };
    static uint16_t
    requesterClass(int kind, int version)
    {
        return uint16_t(kind & 0xf) | uint16_t((version & 0xfff) << 4);
    }

    void note(Addr line, int kind, int version, Tick now);
    void fill(Addr line, int way, Tick now);
    void evict(Addr line, int way, Tick now);
    void dmaWriteLookup(Addr line, bool hit, int way, Tick now);
    /** Victim tracking: the requester of a request for line at the LLC
     * (its last request); a device DMA write of line (dmaEver). */
    void access(Addr line, int kind, int version, Tick now);
    void markDma(Addr line);
    /** A line's victim-relevant history (zeros if unknown). */
    struct Summary
    {
        Tick fill = 0;
        Tick lastRequest = 0;
        uint16_t fillClass = Never;
        uint16_t lastRequestClass = Never;
        bool dmaEver = false;
    };
    Summary summary(Addr line) const;
    /** The pending lookup of line (outcome None if there is none). */
    DmaLlcWrite take(Addr line);

    size_t lines() const { return history.size(); }
    size_t pendingLookups() const { return pending.size(); }

  private:
    struct Line
    {
        Tick fill = 0;
        Tick evict = 0;
        Tick evictedFill = 0;
        uint16_t fillClass = Never;
        uint16_t evictClass = Never;
        uint16_t evictedFillClass = Never;
        int8_t fillWay = -1;
        int8_t evictWay = -1;
        bool resident = false;
        bool dmaEver = false;
        Tick lastRequest = 0;
        uint16_t lastRequestClass = Never;
    };
    struct Note
    {
        Tick tick;
        uint16_t requester;
    };
    uint16_t consume(Addr line, Tick now);

    std::unordered_map<Addr, Line> history;
    std::unordered_map<Addr, Note> notes;
    std::unordered_map<Addr, DmaLlcWrite> pending;
};

} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_SYSTEM_DMALLCHISTORY_HH__
