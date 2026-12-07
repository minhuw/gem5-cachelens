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
#include <unordered_map>

#include "base/types.hh"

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
    };
    using Emit = std::function<void(const Event &)>;

    DmaFirstTouch(unsigned line_bytes, uint64_t max_lines);

    /** Returns the number of lines that started a clock. */
    unsigned dmaWrite(Addr addr, unsigned size, Tick now, const Emit &emit);
    void access(Addr addr, unsigned size, Tick now, bool store, int port,
                const Emit &emit);
    void deviceRead(Addr addr, unsigned size, Tick now, const Emit &emit);

    uint64_t lines() const { return count.load(); }
    uint64_t overflow() const { return dropped.load(); }

  private:
    static constexpr unsigned Stripes = 64;
    struct Stripe
    {
        std::mutex lock;
        std::unordered_map<Addr, Tick> lines;
    };

    Stripe &stripe(Addr line);

    const Addr lineMask;
    const uint64_t maxLines;
    std::atomic<uint64_t> count{0};
    std::atomic<uint64_t> dropped{0};
    std::array<Stripe, Stripes> stripes;
};

} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_SYSTEM_DMAFIRSTTOUCH_HH__
