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

#ifndef __MEM_RUBY_SYSTEM_DMAFIRSTTOUCH_HH__
#define __MEM_RUBY_SYSTEM_DMAFIRSTTOUCH_HH__

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "base/types.hh"
#include "mem/ruby/system/DmaLlcHistory.hh"

namespace gem5
{

namespace ruby
{

/**
 * Lines written by device DMA and not yet touched by a CPU. A DMA write
 * (re)starts a line's clock; the first CPU access afterwards ends it and
 * drops the line. A DMA rewrite of an untouched line ends the old clock
 * as censored. Striped locks: device and CPU RubyPorts may run on
 * different event-queue threads.
 */
class DmaFirstTouch
{
  public:
    struct Event
    {
        Tick dma;
        Tick end;  // CPU access, or the censoring device access
        Addr line;
        bool store;
        bool rewritten;
        int port;
        bool deviceRead = false;
        // The LLC outcome of the DMA write that started the clock
        // (outcome None unless the probe tracks the LLC).
        DmaLlcWrite llc = {};
    };
    using Emit = std::function<void(const Event &)>;

    DmaFirstTouch(unsigned line_bytes, uint64_t max_lines);

    /** Returns the number of lines that started a clock. llc, if not
     * empty, holds one LLC outcome per line of [addr, addr + size), in
     * address order; each tracked line keeps its own. */
    unsigned dmaWrite(Addr addr, unsigned size, Tick now, const Emit &emit,
                      const std::vector<DmaLlcWrite> &llc = {});
    void access(Addr addr, unsigned size, Tick now, bool store, int port,
                const Emit &emit);
    void deviceRead(Addr addr, unsigned size, Tick now, const Emit &emit);

    /** Whether any line of [addr, addr + size) is tracked. Unlocked: only
     * while no thread can modify the table. */
    bool tracksUnlocked(Addr addr, unsigned size);

    Addr lineAddressMask() const { return lineMask; }
    uint64_t lines() const { return count.load(); }
    uint64_t overflow() const { return dropped.load(); }

  private:
    static constexpr unsigned Stripes = 64;
    struct Line
    {
        Tick dma;
        DmaLlcWrite llc;
    };
    struct Stripe
    {
        std::mutex lock;
        std::unordered_map<Addr, Line> lines;
    };

    Stripe &stripe(Addr line);

    const Addr lineMask;
    const uint64_t maxLines;
    std::atomic<uint64_t> count{0};
    std::atomic<uint64_t> dropped{0};
    std::array<Stripe, Stripes> stripes;
};

/**
 * The table's operations in a partitioned run, independent of host thread
 * order. Each source (a RubyPort) appends its own operations from its own
 * event-queue thread; apply(before), called while every queue is stopped,
 * applies the staged operations below that tick in (tick, source rank,
 * source sequence) order, the rank being the source name's sort position.
 * Thread and fenced runs therefore apply one sequence whatever the host
 * order and wherever their apply points fall. The table changes only in
 * apply, so a CPU access is tagged at append time, without locks, with
 * whether it touches a tracked line; an untagged access is skipped unless
 * the table changed since (stale tag) or the same batch DMA-writes one of
 * its lines, in which cases it is applied in order like any other.
 */
class DmaFirstTouchStage
{
  public:
    enum Kind : uint8_t { Write, Access, DeviceRead };

    explicit DmaFirstTouchStage(DmaFirstTouch &table) : table(table) {}

    /** Construction time only. */
    unsigned addSource(const std::string &name);
    /** Ranks the sources and starts staging (all queues stopped). */
    void begin();
    bool staging() const { return active; }
    /** The first thread to append to source after begin owns it; false
     * if another one already does. */
    bool claim(unsigned source, const void *thread);
    /** Appends one operation of source at tick. eager: a single host
     * thread runs every source and no later append can lie below tick
     * (fenced), so everything staged below it is applied first. Returns
     * the lines that applied DMA writes started. */
    uint64_t append(unsigned source, Kind kind, Addr addr, unsigned size,
                    Tick tick, bool store, int port, bool eager,
                    const DmaFirstTouch::Emit &emit,
                    std::vector<DmaLlcWrite> llc = {});
    /** Applies every staged operation below before (all queues stopped).
     * Returns the lines DMA writes started. */
    uint64_t apply(Tick before, const DmaFirstTouch::Emit &emit);
    /** Applies everything and stops staging (all queues stopped). */
    uint64_t end(const DmaFirstTouch::Emit &emit);

  private:
    struct Op
    {
        Tick tick;
        uint64_t seq;
        Addr addr;
        uint32_t size;
        int32_t port;
        uint64_t epoch;
        Kind kind;
        bool store;
        bool tracked;
        std::vector<DmaLlcWrite> llc;  // Write only, see dmaWrite
    };
    struct alignas(64) Source
    {
        std::string name;
        unsigned rank = 0;
        uint64_t seq = 0;
        const void *owner = nullptr;
        std::vector<Op> ops;
    };
    struct Ranked
    {
        Tick tick;
        unsigned rank;
        uint64_t seq;
        Op op;
    };

    bool writes(const Op &op) const;

    DmaFirstTouch &table;
    std::vector<Source> sources;
    bool active = false;
    // Number of applies that changed the table; tags of an older epoch
    // are stale. Written only while all queues are stopped.
    uint64_t epoch = 0;
    // Eager appends only (one host thread): the latest staged tick.
    Tick latest = 0;
    std::vector<Addr> written;
    std::vector<Ranked> batch;
};

} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_SYSTEM_DMAFIRSTTOUCH_HH__
