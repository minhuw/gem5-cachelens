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

#include <cassert>

#include "base/intmath.hh"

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
DmaFirstTouch::dmaWrite(Addr addr, unsigned size, Tick now, const Emit &emit)
{
    unsigned started = 0;
    for (Addr line = addr & lineMask; line < addr + size;
         line += ~lineMask + 1) {
        Stripe &s = stripe(line);
        std::lock_guard<std::mutex> guard(s.lock);
        auto it = s.lines.find(line);
        if (it != s.lines.end()) {
            emit({it->second, now, line, false, true, -1});
            it->second = now;
        } else if (count.load() < maxLines) {
            s.lines.emplace(line, now);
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
        emit({it->second, now, line, store, false, port});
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
        emit({it->second, now, line, false, false, -1, true});
        s.lines.erase(it);
        --count;
    }
}

} // namespace ruby
} // namespace gem5
