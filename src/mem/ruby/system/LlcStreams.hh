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

#ifndef __MEM_RUBY_SYSTEM_LLCSTREAMS_HH__
#define __MEM_RUBY_SYSTEM_LLCSTREAMS_HH__

#include <cstdint>
#include <unordered_set>
#include <vector>

#include "base/types.hh"
#include "mem/ruby/system/DmaLlcHistory.hh"

namespace gem5
{

namespace ruby
{

/**
 * Probe v2 record formats (observation only), little-endian uint64 words.
 *
 * Victim file: a header of 4 words (VictimMagic, words per record,
 * associativity, IO ways), then one record per LLC deallocation:
 *  w0 tick
 *  w1 victim line | noted (bit 0) | dirty (bit 1) | state (bits 2-4: 0
 *     unknown, 1 SS, 2 M, 3 MT, 4 transient) | dmaEver (bit 5)
 *  w2 requested line (the request whose replacement evicted it; 0 if
 *     unnoted) | evictor kind (bits 0-3, DmaLlcHistory::Kind)
 *  w3 evictor version (bits 0-15) | victim's last requester class
 *     (16-31) | victim's fill class (32-47) | way (48-55)
 *  w4 victim's LRU last-touch tick (0: not an LRU policy)
 *  w5 victim's last request tick (0: none seen)
 *  w6 victim's fill tick (0: not seen)
 *  w7 sharer mask over L1 versions 0-15 (bits 0-15) | owner valid (16) |
 *     owner version (17-24) | cache set (32-55)
 *  w8.. one word per way of the set at that moment, the victim included:
 *     line >> 6 (bits 0-29) | valid (30) | dmaEver (31) | ns since its LRU
 *     last touch (32-63, saturating; 0xffffffff also when unknown).
 *
 * L2 request file (one per private L2): 16 B records, tick and
 * line | type (bits 0-3, L2Request).
 */
constexpr uint64_t VictimMagic = 0x3256544349564c4cULL;  // "LLVICT2V"
constexpr unsigned VictimHeaderWords = 8;

struct VictimNote
{
    Tick tick = 0;
    Addr requested = 0;
    uint16_t kind = DmaLlcHistory::Unnoted;
    uint16_t version = 0;
    uint8_t state = 0;
    bool dirty = false;
    uint16_t sharers = 0;
    bool ownerValid = false;
    uint8_t owner = 0;
};

struct VictimWay
{
    Addr line = 0;
    bool valid = false;
    bool dmaEver = false;
    Tick lastTouch = 0;
    bool touchKnown = false;
};

/** Appends the record of one deallocation to out (see the format). */
void encodeVictim(std::vector<uint64_t> &out, Tick now, Addr victim,
                  int way, int64_t set, const VictimNote *note,
                  const DmaLlcHistory::Summary &victim_history,
                  Tick victim_touch, bool touch_known,
                  const std::vector<VictimWay> &ways);

enum L2Request : uint8_t
{
    GetS = 1, GetInstr = 2, GetX = 3, Upgrade = 4, PutXClean = 5,
    PutXDirty = 6, InvPresent = 7, InvAbsent = 8,
};

/**
 * One private L2's request stream. An INV that the controller re-peeks
 * after a stall is recorded once: a second INV of a line counts only
 * after another request of that line.
 */
class L2RequestStream
{
  public:
    /** Returns whether the request was recorded. */
    bool add(Tick now, Addr line, int type);
    std::vector<uint64_t> buffer;

  private:
    std::unordered_set<Addr> invalidated;
};

} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_SYSTEM_LLCSTREAMS_HH__
