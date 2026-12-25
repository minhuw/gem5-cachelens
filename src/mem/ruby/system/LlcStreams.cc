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

#include "mem/ruby/system/LlcStreams.hh"

#include <algorithm>

#include "base/logging.hh"

namespace gem5
{

namespace ruby
{

void
encodeVictim(std::vector<uint64_t> &out, Tick now, Addr victim, int way,
             int64_t set, const VictimNote *note,
             const DmaLlcHistory::Summary &h, Tick victim_touch,
             bool touch_known, const std::vector<VictimWay> &ways)
{
    panic_if(victim & 63, "victim %#x is not a line address", victim);
    uint64_t w1 = victim | (h.dmaEver ? 32 : 0);
    uint64_t w2 = 0, w7 = uint64_t(set & 0xffffff) << 32;
    uint16_t version = 0;
    if (note) {
        panic_if(note->requested & 63, "request %#x is not a line address",
                 note->requested);
        w1 |= 1 | (note->dirty ? 2 : 0) | (uint64_t(note->state & 7) << 2);
        w2 = note->requested | (note->kind & 0xf);
        version = note->version;
        w7 |= note->sharers | (note->ownerValid ? (1u << 16) : 0) |
              (uint64_t(note->owner) << 17);
    }
    out.push_back(now);
    out.push_back(w1);
    out.push_back(w2);
    out.push_back(uint64_t(version) | (uint64_t(h.lastRequestClass) << 16) |
                  (uint64_t(h.fillClass) << 32) |
                  (uint64_t(uint8_t(way)) << 48));
    out.push_back(touch_known ? victim_touch : 0);
    out.push_back(h.lastRequest);
    out.push_back(h.fill);
    out.push_back(w7);
    for (const VictimWay &v : ways) {
        const uint64_t index = v.line >> 6;
        panic_if(v.valid && index >> 30, "line %#x above 64 GiB", v.line);
        uint64_t age = 0xffffffffULL;
        if (v.touchKnown && v.lastTouch <= now)
            age = std::min<uint64_t>((now - v.lastTouch) / 1000, age);
        out.push_back((v.valid ? index : 0) | (uint64_t(v.valid) << 30) |
                      (uint64_t(v.dmaEver) << 31) | (age << 32));
    }
}

bool
L2RequestStream::add(Tick now, Addr line, int type)
{
    panic_if(line & 63, "L2 request %#x is not a line address", line);
    panic_if(type < GetS || type > InvAbsent, "L2 request type %d", type);
    if (type == InvPresent || type == InvAbsent) {
        if (!invalidated.insert(line).second)
            return false;
    } else {
        invalidated.erase(line);
    }
    buffer.push_back(now);
    buffer.push_back(line | type);
    return true;
}

} // namespace ruby
} // namespace gem5
