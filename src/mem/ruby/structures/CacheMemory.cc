/*
 * Copyright (c) 2020-2021 ARM Limited
 * All rights reserved
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Copyright (c) 1999-2012 Mark D. Hill and David A. Wood
 * Copyright (c) 2013 Advanced Micro Devices, Inc.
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

#include "mem/ruby/structures/CacheMemory.hh"
#include "mem/dma_trace.hh"

#include <algorithm>

#include "base/compiler.hh"
#include "base/intmath.hh"
#include "base/logging.hh"
#include "debug/HtmMem.hh"
#include "debug/RubyCache.hh"
#include "debug/RubyCacheTrace.hh"
#include "debug/RubyResourceStalls.hh"
#include "debug/RubyStats.hh"
#include "mem/cache/replacement_policies/brrip_rp.hh"
#include "mem/cache/replacement_policies/lru_rp.hh"
#include "mem/cache/replacement_policies/random_rp.hh"
#include "mem/cache/replacement_policies/tree_plru_rp.hh"
#include "mem/cache/replacement_policies/weighted_lru_rp.hh"
#include "mem/ruby/protocol/AccessPermission.hh"
#include "mem/ruby/system/RubySystem.hh"

namespace gem5
{

namespace ruby
{

std::ostream&
operator<<(std::ostream& out, const CacheMemory& obj)
{
    obj.print(out);
    out << std::flush;
    return out;
}

CacheMemory::CacheMemory(const Params &p)
    : SimObject(p),
    dataArray(p.dataArrayBanks, p.dataAccessLatency, p.start_index_bit),
    tagArray(p.tagArrayBanks, p.tagAccessLatency, p.start_index_bit),
    atomicALUArray(p.atomicALUs, p.atomicLatency),
    cacheMemoryStats(this)
{
    m_cache_size = p.size;
    m_cache_assoc = p.assoc;
    m_replacementPolicy_ptr = p.replacement_policy;
    m_start_index_bit = p.start_index_bit;
    m_is_instruction_only_cache = p.is_icache;
    m_resource_stalls = p.resourceStalls;
    m_block_size = p.block_size;  // may be 0 at this point. Updated in init()
    m_use_occupancy = dynamic_cast<replacement_policy::WeightedLRU*>(
                                    m_replacementPolicy_ptr) ? true : false;
    m_ddio_way_part = p.ddio_way_part;
    fatal_if(m_ddio_way_part != -1 &&
             (m_ddio_way_part < 1 || m_ddio_way_part > m_cache_assoc),
             "DDIO way partition must be -1 or in [1, %d], got %d",
             m_cache_assoc, m_ddio_way_part);
    // DDIO victims come from getVictim() over ways [0, ddio_way_part).
    // LRU, BRRIP and Random rank each candidate by its own replacement
    // data, so any way subset is valid (BRRIP ages only the subset).
    // TreePLRU walks one per-set tree and indexes the candidates by leaf,
    // so it is valid only when the subset is the whole set.
    auto *policy = m_replacementPolicy_ptr;
    const bool subset_safe_policy =
        dynamic_cast<replacement_policy::LRU*>(policy) ||
        dynamic_cast<replacement_policy::BRRIP*>(policy) ||
        dynamic_cast<replacement_policy::Random*>(policy);
    const bool whole_set_tree =
        dynamic_cast<replacement_policy::TreePLRU*>(policy) &&
        m_ddio_way_part == m_cache_assoc;
    fatal_if(m_ddio_way_part > 0 && !subset_safe_policy && !whole_set_tree,
             "DDIO way partition [0, %d) of a %d-way cache requires LRU, "
             "BRRIP or Random replacement, or TreePLRU over every way",
             m_ddio_way_part, m_cache_assoc);
    m_addr_hash = p.addr_hash;
}

void
CacheMemory::setRubySystem(RubySystem* rs)
{
    dataArray.setClockPeriod(rs->clockPeriod());
    tagArray.setClockPeriod(rs->clockPeriod());
    atomicALUArray.setClockPeriod(rs->clockPeriod());
    atomicALUArray.setBlockSize(rs->getBlockSizeBytes());

    if (m_block_size == 0) {
        m_block_size = rs->getBlockSizeBytes();
    }

    m_ruby_system = rs;
    RubyDmaProbe *probe = rs->getDmaProbe();
    m_llc_probe = m_ddio_way_part >= 0 && probe && probe->llcTracking() ?
        probe : nullptr;
    m_l2_probe = probe && probe->l2RequestTracking() ? probe : nullptr;
}

void
CacheMemory::noteLlcAccess(Addr line, int kind, int version)
{
    if (m_llc_probe && m_llc_probe->victimTracking())
        m_llc_probe->llcAccess(line, kind, version);
}

void
CacheMemory::noteLlcVictim(Addr victim, Addr requested, int kind,
                           int version, int state, bool dirty,
                           const NetDest &sharers, MachineID owner,
                           MachineID l1)
{
    if (!m_llc_probe || !m_llc_probe->victimTracking())
        return;
    VictimNote n;
    n.tick = curTick();
    n.requested = requested;
    n.kind = kind;
    n.version = version;
    n.state = state;
    n.dirty = dirty;
    NetDest rest = sharers;
    while (!rest.isEmpty()) {
        const MachineID m = rest.smallestElement();
        if (m.type == l1.type && m.num < 16)
            n.sharers |= 1 << m.num;
        rest.remove(m);
    }
    if (state == 3 && owner.type == l1.type) {
        n.ownerValid = true;
        n.owner = uint8_t(owner.num);
    }
    m_llc_probe->llcVictimNote(victim, n);
}

void
CacheMemory::noteL2Request(Addr line, int type, int version)
{
    if (m_l2_probe)
        m_l2_probe->l2Request(version, makeLineAddress(line), type);
}

void
CacheMemory::noteLlcRequester(Addr line, int kind, int version)
{
    if (m_llc_probe)
        m_llc_probe->llcNote(line, kind, version);
}

void
CacheMemory::init()
{
    assert(m_block_size != 0);
    m_cache_num_sets = (m_cache_size / m_cache_assoc) / m_block_size;
    assert(m_cache_num_sets > 1);
    m_cache_num_set_bits = floorLog2(m_cache_num_sets);
    assert(m_cache_num_set_bits > 0);

    m_cache.resize(m_cache_num_sets,
                    std::vector<AbstractCacheEntry*>(m_cache_assoc, nullptr));
    m_next_invalid_way.resize(m_cache_num_sets, 0);
    replacement_data.resize(m_cache_num_sets,
                               std::vector<ReplData>(m_cache_assoc, nullptr));

    cacheMemoryStats.ddioAllocWays.init(m_cache_assoc).flags(statistics::total);
    cacheMemoryStats.ddioWayAccess.init(m_cache_assoc).flags(statistics::total);
    cacheMemoryStats.ddioWayFill.init(m_cache_assoc).flags(statistics::total);
    cacheMemoryStats.wayDeallocations.init(m_cache_assoc).flags(statistics::total);
    for (int way = 0; way < m_cache_assoc; ++way) {
        cacheMemoryStats.ddioWayAccess.subname(way, csprintf("way%d", way));
        cacheMemoryStats.ddioWayFill.subname(way, csprintf("way%d", way));
        cacheMemoryStats.wayDeallocations.subname(way, csprintf("way%d", way));
    }
    // instantiate all the replacement_data here
    for (int i = 0; i < m_cache_num_sets; i++) {
        for ( int j = 0; j < m_cache_assoc; j++) {
            replacement_data[i][j] =
                                m_replacementPolicy_ptr->instantiateEntry();
        }
    }
}

CacheMemory::~CacheMemory()
{
    if (m_replacementPolicy_ptr)
        delete m_replacementPolicy_ptr;
    for (int i = 0; i < m_cache_num_sets; i++) {
        for (int j = 0; j < m_cache_assoc; j++) {
            delete m_cache[i][j];
        }
    }
}

// convert a Address to its location in the cache
int64_t
CacheMemory::addressToCacheSet(Addr address) const
{
    assert(address == makeLineAddress(address));
    Addr idx = bitSelect(address, m_start_index_bit,
                         m_start_index_bit + m_cache_num_set_bits - 1);
    if (m_addr_hash) {
        // SplitMix64's finalizer avalanches every input bit into the set
        // index. This decorrelates contiguous lines as well as allocator and
        // ring strides whose low or high address bits repeat periodically.
        uint64_t line = address >> m_start_index_bit;
        line += 0x9e3779b97f4a7c15ULL;
        line = (line ^ (line >> 30)) * 0xbf58476d1ce4e5b9ULL;
        line = (line ^ (line >> 27)) * 0x94d049bb133111ebULL;
        line ^= line >> 31;
        idx = line & (m_cache_num_sets - 1);
    }
    return idx;
}

// Given a cache index: returns the index of the tag in a set.
// returns -1 if the tag is not found.
int
CacheMemory::findTagInSet(int64_t cacheSet, Addr tag) const
{
    assert(tag == makeLineAddress(tag));
    // search the set for the tags
    auto it = m_tag_index.find(tag);
    if (it != m_tag_index.end() && it->second >= 0 &&
        it->second < m_cache_assoc) {
        AbstractCacheEntry* entry = m_cache[cacheSet][it->second];
        if (entry && entry->m_Address == tag &&
            entry->m_Permission !=
            AccessPermission_NotPresent)
            return it->second;
    }
    return -1; // Not found
}

// Given a cache index: returns the index of the tag in a set.
// returns -1 if the tag is not found.
int
CacheMemory::findTagInSetIgnorePermissions(int64_t cacheSet,
                                           Addr tag) const
{
    assert(tag == makeLineAddress(tag));
    // search the set for the tags
    auto it = m_tag_index.find(tag);
    if (it != m_tag_index.end())
        return it->second;
    return -1; // Not found
}

// Given an unique cache block identifier (idx): return the valid address
// stored by the cache block.  If the block is invalid/notpresent, the
// function returns the 0 address
Addr
CacheMemory::getAddressAtIdx(int idx) const
{
    Addr tmp(0);

    int set = idx / m_cache_assoc;
    assert(set < m_cache_num_sets);

    int way = idx - set * m_cache_assoc;
    assert (way < m_cache_assoc);

    AbstractCacheEntry* entry = m_cache[set][way];
    if (entry == NULL ||
        entry->m_Permission == AccessPermission_Invalid ||
        entry->m_Permission == AccessPermission_NotPresent) {
        return tmp;
    }
    return entry->m_Address;
}

bool
CacheMemory::tryCacheAccess(Addr address, RubyRequestType type,
                            DataBlock*& data_ptr)
{
    DPRINTF(RubyCache, "trying to access address: %#x\n", address);
    AbstractCacheEntry* entry = lookup(address);
    if (entry != nullptr) {
        // Do we even have a tag match?
        m_replacementPolicy_ptr->touch(entry->replacementData);
        entry->setLastAccess(curTick());
        data_ptr = &(entry->getDataBlk());

        if (entry->m_Permission == AccessPermission_Read_Write) {
            DPRINTF(RubyCache, "Have permission to access address: %#x\n",
                        address);
            return true;
        }
        if ((entry->m_Permission == AccessPermission_Read_Only) &&
            (type == RubyRequestType_LD || type == RubyRequestType_IFETCH)) {
            DPRINTF(RubyCache, "Have permission to access address: %#x\n",
                        address);
            return true;
        }
        // The line must not be accessible
    }
    DPRINTF(RubyCache, "Do not have permission to access address: %#x\n",
                address);
    data_ptr = NULL;
    return false;
}

bool
CacheMemory::testCacheAccess(Addr address, RubyRequestType type,
                             DataBlock*& data_ptr)
{
    DPRINTF(RubyCache, "testing address: %#x\n", address);
    AbstractCacheEntry* entry = lookup(address);
    if (entry != nullptr) {
        // Do we even have a tag match?
        m_replacementPolicy_ptr->touch(entry->replacementData);
        entry->setLastAccess(curTick());
        data_ptr = &(entry->getDataBlk());

        DPRINTF(RubyCache, "have permission for address %#x?: %d\n",
                    address,
                    entry->m_Permission != AccessPermission_NotPresent);
        return entry->m_Permission != AccessPermission_NotPresent;
    }

    DPRINTF(RubyCache, "do not have permission for address %#x\n",
                address);
    data_ptr = NULL;
    return false;
}

// tests to see if an address is present in the cache
bool
CacheMemory::isTagPresent(Addr address) const
{
    const AbstractCacheEntry* const entry = lookup(address);
    if (entry == nullptr) {
        // We didn't find the tag
        DPRINTF(RubyCache, "No tag match for address: %#x\n", address);
        return false;
    }
    DPRINTF(RubyCache, "address: %#x found\n", address);
    return true;
}

// Returns true if there is:
//   a) a tag match on this address or there is
//   b) an unused line in the same cache "way"
bool
CacheMemory::cacheAvail(Addr address) const
{
    assert(address == makeLineAddress(address));

    int64_t cacheSet = addressToCacheSet(address);

    for (int i = 0; i < m_cache_assoc; i++) {
        AbstractCacheEntry* entry = m_cache[cacheSet][i];
        if (entry != NULL) {
            if (entry->m_Address == address ||
                entry->m_Permission == AccessPermission_NotPresent) {
                // Already in the cache or we found an empty entry
                return true;
            }
        } else {
            return true;
        }
    }
    return false;
}

bool
CacheMemory::cacheAvailInWays(Addr address, int ways) const
{
    assert(address == makeLineAddress(address));
    fatal_if(ways < 1 || ways > m_cache_assoc,
             "Invalid DDIO way subset [0, %d) for %d-way cache",
             ways, m_cache_assoc);

    // A present tag match in *any* way is available (NIC writes may hit in
    // any way, like real DDIO). A NotPresent placeholder outside the subset
    // is not capacity in the subset; allocateInWays will reclaim it safely.
    int64_t cacheSet = addressToCacheSet(address);
    int matching_way = -1;
    for (int i = 0; i < m_cache_assoc; i++) {
        AbstractCacheEntry* entry = m_cache[cacheSet][i];
        if (entry != NULL && entry->m_Address == address) {
            fatal_if(matching_way >= 0,
                     "Duplicate cache entries for address %#x in ways %d "
                     "and %d", address, matching_way, i);
            matching_way = i;
        }
    }
    if (matching_way >= 0) {
        AbstractCacheEntry* entry = m_cache[cacheSet][matching_way];
        if (entry->m_Permission != AccessPermission_NotPresent) {
            return true;
        }
        if (matching_way < ways)
            return true;
    }
    for (int i = 0; i < ways; i++) {
        AbstractCacheEntry* entry = m_cache[cacheSet][i];
        if (entry == NULL ||
            entry->m_Permission == AccessPermission_NotPresent) {
            return true;
        }
    }
    return false;
}

AbstractCacheEntry*
CacheMemory::allocateInWays(Addr address, AbstractCacheEntry *entry,
                            int ways)
{
    assert(address == makeLineAddress(address));
    assert(!isTagPresent(address));
    fatal_if(ways < 1 || ways > m_cache_assoc,
             "Invalid DDIO way subset [0, %d) for %d-way cache",
             ways, m_cache_assoc);
    DPRINTF(RubyCache, "allocating address (DDIO ways [0,%d)): %#x\n",
            ways, address);

    entry->initBlockSize(m_block_size);
    entry->setRubySystem(m_ruby_system);

    int64_t cacheSet = addressToCacheSet(address);
    std::vector<AbstractCacheEntry*> &set = m_cache[cacheSet];

    // NotPresent is not a protocol-visible line. Reclaim a stale
    // same-address placeholder even when it was left in an unrestricted way,
    // then allocate the line in the configured subset.
    int way = -1;
    for (int i = 0; i < m_cache_assoc; i++) {
        if (set[i] && set[i]->m_Address == address) {
            fatal_if(way >= 0,
                     "Duplicate cache entries for address %#x in ways %d "
                     "and %d", address, way, i);
            fatal_if(set[i]->m_Permission != AccessPermission_NotPresent,
                     "Cannot allocate already-present address %#x in DDIO "
                     "ways [0, %d)", address, ways);
            if (i < ways) {
                way = i;
            } else {
                auto old = m_tag_index.find(address);
                if (old != m_tag_index.end() && old->second == i)
                    m_tag_index.erase(old);
                m_replacementPolicy_ptr->invalidate(
                    replacement_data[cacheSet][i]);
                delete set[i];
                set[i] = nullptr;
            }
        }
    }

    // Choose a free slot round-robin within the DDIO subset. Replacement
    // policy selection is only needed when evicting a valid line.
    if (way < 0) {
        for (int offset = 0; offset < ways; ++offset) {
            const int candidate =
                (m_next_invalid_way[cacheSet] + offset) % ways;
            if (!set[candidate] || set[candidate]->m_Permission ==
                    AccessPermission_NotPresent) {
                way = candidate;
                break;
            }
        }
    }

    if (way >= 0) {
        int i = way;
        if (set[i] && set[i]->m_Address != address) {
            auto old = m_tag_index.find(set[i]->m_Address);
            if (old != m_tag_index.end() && old->second == i) {
                m_tag_index.erase(old);
            }
        }
        if (set[i] && set[i] != entry) {
            m_replacementPolicy_ptr->invalidate(replacement_data[cacheSet][i]);
            delete set[i];
        }
        set[i] = entry;  // Init entry
        set[i]->m_Address = address;
        set[i]->m_Permission = AccessPermission_Invalid;
        set[i]->m_locked = -1;
        m_tag_index[address] = i;
        set[i]->setPosition(cacheSet, i);
        set[i]->replacementData = replacement_data[cacheSet][i];
        set[i]->setLastAccess(curTick());

        // Call reset function here to set initial value for different
        // replacement policies.
        m_replacementPolicy_ptr->reset(entry->replacementData);
        m_next_invalid_way[cacheSet] = (i + 1) % ways;

        if (m_llc_probe)
            m_llc_probe->llcFill(address, i);
        return entry;
    }
    panic("allocateInWays didn't find an available entry in ways [0,%d)",
          ways);
}

Addr
CacheMemory::cacheProbeInWays(Addr address, int ways) const
{
    assert(address == makeLineAddress(address));
    assert(!cacheAvailInWays(address, ways));
    fatal_if(ways < 1 || ways > m_cache_assoc,
             "Invalid DDIO way subset [0, %d) for %d-way cache",
             ways, m_cache_assoc);

    // Choose a victim only among the DDIO way subset.  The replacement
    // policy must be subset-safe (e.g. LRU); tree/associativity-indexed
    // policies are not.
    int64_t cacheSet = addressToCacheSet(address);
    std::vector<ReplaceableEntry*> candidates;
    for (int i = 0; i < ways; i++) {
        candidates.push_back(static_cast<ReplaceableEntry*>(
                                                       m_cache[cacheSet][i]));
    }
    return m_cache[cacheSet][m_replacementPolicy_ptr->
                        getVictim(candidates)->getWay()]->m_Address;
}

void
CacheMemory::profileWriteStash(bool accepted)
{
    cacheMemoryStats.writeStashRequests++;
    if (accepted) {
        cacheMemoryStats.writeStashAccepted++;
    } else {
        cacheMemoryStats.writeStashDeclined++;
    }
}

void
CacheMemory::profileWriteStashAllocation()
{
    cacheMemoryStats.writeStashAllocations++;
}

AbstractCacheEntry*
CacheMemory::allocate(Addr address, AbstractCacheEntry *entry)
{
    assert(address == makeLineAddress(address));
    assert(!isTagPresent(address));
    assert(cacheAvail(address));
    DPRINTF(RubyCache, "allocating address: %#x\n", address);

    entry->initBlockSize(m_block_size);
    entry->setRubySystem(m_ruby_system);

    // Rotate free-slot selection when DDIO is enabled so ordinary fills do
    // not preferentially occupy its low-numbered ways. Otherwise use the
    // replacement policy among free slots if it supports candidate subsets,
    // or retain first-free selection for policies such as TreePLRU.
    int64_t cacheSet = addressToCacheSet(address);
    std::vector<AbstractCacheEntry*> &set = m_cache[cacheSet];
    int free_way = -1;
    const bool subset_safe =
        dynamic_cast<replacement_policy::LRU*>(m_replacementPolicy_ptr);
    if (m_ddio_way_part > 0) {
        for (int offset = 0; offset < m_cache_assoc; ++offset) {
            const int candidate =
                (m_next_invalid_way[cacheSet] + offset) % m_cache_assoc;
            if (!set[candidate] || set[candidate]->m_Permission ==
                    AccessPermission_NotPresent) {
                free_way = candidate;
                break;
            }
        }
    } else if (subset_safe) {
        std::vector<ReplaceableEntry*> free_candidates;
        // Temporary entry views for NULL (deallocated) slots; their
        // replacement data persists across deallocation.
        std::vector<std::unique_ptr<ReplaceableEntry>> tmp_entries;
        for (int i = 0; i < m_cache_assoc; i++) {
            if (!set[i]) {
                auto te = std::make_unique<ReplaceableEntry>();
                te->setPosition(cacheSet, i);
                te->replacementData = replacement_data[cacheSet][i];
                free_candidates.push_back(te.get());
                tmp_entries.push_back(std::move(te));
            } else if (set[i]->m_Permission == AccessPermission_NotPresent) {
                free_candidates.push_back(
                    static_cast<ReplaceableEntry*>(set[i]));
            }
        }
        if (!free_candidates.empty()) {
            free_way = m_replacementPolicy_ptr->
                getVictim(free_candidates)->getWay();
        }
    }
    for (int i = 0; i < m_cache_assoc; i++) {
        if (subset_safe && i != free_way) continue;
        if (!set[i] || set[i]->m_Permission == AccessPermission_NotPresent) {
            if (set[i] && set[i]->m_Address != address) {
                auto old = m_tag_index.find(set[i]->m_Address);
                if (old != m_tag_index.end() && old->second == i) {
                    m_tag_index.erase(old);
                }
            }
            if (set[i] && (set[i] != entry)) {
                warn_once("This protocol contains a cache entry handling bug: "
                    "Entries in the cache should never be NotPresent! If\n"
                    "this entry (%#x) is not tracked elsewhere, it will memory "
                    "leak here. Fix your protocol to eliminate these!",
                    address);
            }
            set[i] = entry;  // Init entry
            set[i]->m_Address = address;
            set[i]->m_Permission = AccessPermission_Invalid;
            DPRINTF(RubyCache, "Allocate clearing lock for addr: 0x%x\n",
                    address);
            set[i]->m_locked = -1;
            m_tag_index[address] = i;
            set[i]->setPosition(cacheSet, i);
            set[i]->replacementData = replacement_data[cacheSet][i];
            set[i]->setLastAccess(curTick());

            // Call reset function here to set initial value for different
            // replacement policies.
            m_replacementPolicy_ptr->reset(entry->replacementData);
            if (m_ddio_way_part > 0) {
                m_next_invalid_way[cacheSet] =
                    (i + 1) % m_cache_assoc;
            }

            if (m_llc_probe)
                m_llc_probe->llcFill(address, i);
            return entry;
        }
    }
    panic("Allocate didn't find an available entry");
}

void
CacheMemory::deallocate(Addr address)
{
    DPRINTF(RubyCache, "deallocating address: %#x\n", address);
    AbstractCacheEntry* entry = lookup(address);
    assert(entry != nullptr);
    if (m_llc_probe && m_llc_probe->victimTracking()) {
        // Before the victim's replacement data is reset.
        auto *lru = dynamic_cast<replacement_policy::LRU *>(
            m_replacementPolicy_ptr);
        const int64_t set = entry->getSet();
        std::vector<VictimWay> ways(m_cache_assoc);
        for (int w = 0; w < m_cache_assoc; ++w) {
            const AbstractCacheEntry *e = m_cache[set][w];
            VictimWay &v = ways[w];
            v.valid = e && e->m_Permission != AccessPermission_NotPresent;
            if (v.valid)
                v.line = e->m_Address;
            if (lru && replacement_data[set][w]) {
                v.touchKnown = true;
                v.lastTouch = replacement_policy::LRU::lastTouch(
                    replacement_data[set][w].get());
            }
        }
        const VictimWay &own = ways[entry->getWay()];
        m_llc_probe->llcVictim(address, entry->getWay(), set, own.lastTouch,
                               own.touchKnown, ways, m_cache_assoc,
                               m_ddio_way_part);
    }
    m_replacementPolicy_ptr->invalidate(entry->replacementData);
    uint32_t cache_set = entry->getSet();
    uint32_t way = entry->getWay();
    cacheMemoryStats.wayDeallocations[way]++;
    if (m_llc_probe)
        m_llc_probe->llcEvict(address, way);
    delete entry;
    m_cache[cache_set][way] = NULL;
    m_tag_index.erase(address);
}

// Returns with the physical address of the conflicting cache line
Addr
CacheMemory::cacheProbe(Addr address) const
{
    assert(address == makeLineAddress(address));
    assert(!cacheAvail(address));

    int64_t cacheSet = addressToCacheSet(address);
    std::vector<ReplaceableEntry*> candidates;
    for (int i = 0; i < m_cache_assoc; i++) {
        candidates.push_back(static_cast<ReplaceableEntry*>(
                                                       m_cache[cacheSet][i]));
    }
    return m_cache[cacheSet][m_replacementPolicy_ptr->
                        getVictim(candidates)->getWay()]->m_Address;
}

// looks an address up in the cache
AbstractCacheEntry*
CacheMemory::lookup(Addr address)
{
    assert(address == makeLineAddress(address));
    int64_t cacheSet = addressToCacheSet(address);
    int loc = findTagInSet(cacheSet, address);
    if (loc == -1) return NULL;
    return m_cache[cacheSet][loc];
}

// looks an address up in the cache
const AbstractCacheEntry*
CacheMemory::lookup(Addr address) const
{
    assert(address == makeLineAddress(address));
    int64_t cacheSet = addressToCacheSet(address);
    int loc = findTagInSet(cacheSet, address);
    if (loc == -1) return NULL;
    return m_cache[cacheSet][loc];
}

// Sets the most recently used bit for a cache block
void
CacheMemory::setMRU(Addr address)
{
    AbstractCacheEntry* entry = lookup(makeLineAddress(address));
    if (entry != nullptr) {
        m_replacementPolicy_ptr->touch(entry->replacementData);
        entry->setLastAccess(curTick());
    }
}

void
CacheMemory::setMRU(AbstractCacheEntry *entry)
{
    assert(entry != nullptr);
    m_replacementPolicy_ptr->touch(entry->replacementData);
    entry->setLastAccess(curTick());
}

void
CacheMemory::setMRU(Addr address, int occupancy)
{
    AbstractCacheEntry* entry = lookup(makeLineAddress(address));
    if (entry != nullptr) {
        // m_use_occupancy can decide whether we are using WeightedLRU
        // replacement policy. Depending on different replacement policies,
        // use different touch() function.
        if (m_use_occupancy) {
            static_cast<replacement_policy::WeightedLRU*>(
                m_replacementPolicy_ptr)->touch(
                entry->replacementData, occupancy);
        } else {
            m_replacementPolicy_ptr->touch(entry->replacementData);
        }
        entry->setLastAccess(curTick());
    }
}

int
CacheMemory::getReplacementWeight(int64_t set, int64_t loc)
{
    assert(set < m_cache_num_sets);
    assert(loc < m_cache_assoc);
    int ret = 0;
    if (m_cache[set][loc] != NULL) {
        ret = m_cache[set][loc]->getNumValidBlocks();
        assert(ret >= 0);
    }

    return ret;
}

void
CacheMemory::recordCacheContents(int cntrl, CacheRecorder* tr) const
{
    uint64_t warmedUpBlocks = 0;
    [[maybe_unused]] uint64_t totalBlocks = (uint64_t)m_cache_num_sets *
                                         (uint64_t)m_cache_assoc;

    for (int i = 0; i < m_cache_num_sets; i++) {
        for (int j = 0; j < m_cache_assoc; j++) {
            if (m_cache[i][j] != NULL) {
                AccessPermission perm = m_cache[i][j]->m_Permission;
                RubyRequestType request_type = RubyRequestType_NULL;
                if (perm == AccessPermission_Read_Only) {
                    if (m_is_instruction_only_cache) {
                        request_type = RubyRequestType_IFETCH;
                    } else {
                        request_type = RubyRequestType_LD;
                    }
                } else if (perm == AccessPermission_Read_Write) {
                    request_type = RubyRequestType_ST;
                }

                if (request_type != RubyRequestType_NULL) {
                    Tick lastAccessTick;
                    lastAccessTick = m_cache[i][j]->getLastAccess();
                    tr->addRecord(cntrl, m_cache[i][j]->m_Address,
                                  0, request_type, lastAccessTick,
                                  m_cache[i][j]->getDataBlk());
                    warmedUpBlocks++;
                }
            }
        }
    }

    DPRINTF(RubyCacheTrace, "%s: %lli blocks of %lli total blocks"
            "recorded %.2f%% \n", name().c_str(), warmedUpBlocks,
            totalBlocks, (float(warmedUpBlocks) / float(totalBlocks)) * 100.0);
}

void
CacheMemory::print(std::ostream& out) const
{
    out << "Cache dump: " << name() << std::endl;
    for (int i = 0; i < m_cache_num_sets; i++) {
        for (int j = 0; j < m_cache_assoc; j++) {
            if (m_cache[i][j] != NULL) {
                out << "  Index: " << i
                    << " way: " << j
                    << " entry: " << *m_cache[i][j] << std::endl;
            } else {
                out << "  Index: " << i
                    << " way: " << j
                    << " entry: NULL" << std::endl;
            }
        }
    }
}

void
CacheMemory::printData(std::ostream& out) const
{
    out << "printData() not supported" << std::endl;
}

void
CacheMemory::setLocked(Addr address, int context)
{
    DPRINTF(RubyCache, "Setting Lock for addr: %#x to %d\n", address, context);
    AbstractCacheEntry* entry = lookup(address);
    assert(entry != nullptr);
    entry->setLocked(context);
}

void
CacheMemory::clearLocked(Addr address)
{
    DPRINTF(RubyCache, "Clear Lock for addr: %#x\n", address);
    AbstractCacheEntry* entry = lookup(address);
    assert(entry != nullptr);
    entry->clearLocked();
}

void
CacheMemory::clearLockedAll(int context)
{
    // iterate through every set and way to get a cache line
    for (auto i = m_cache.begin(); i != m_cache.end(); ++i) {
        std::vector<AbstractCacheEntry*> set = *i;
        for (auto j = set.begin(); j != set.end(); ++j) {
            AbstractCacheEntry *line = *j;
            if (line && line->isLocked(context)) {
                DPRINTF(RubyCache, "Clear Lock for addr: %#x\n",
                    line->m_Address);
                line->clearLocked();
            }
        }
    }
}

bool
CacheMemory::isLocked(Addr address, int context)
{
    AbstractCacheEntry* entry = lookup(address);
    assert(entry != nullptr);
    DPRINTF(RubyCache, "Testing Lock for addr: %#llx cur %d con %d\n",
            address, entry->m_locked, context);
    return entry->isLocked(context);
}

namespace
{
// Fixed union of native protocol states. Never merge MESI and CHI semantics.
const std::vector<std::string> dmaStateLabels = {
    "MESI_NP",
    "MESI_SS",
    "MESI_M",
    "MESI_MT",
    "CHI_I",
    "CHI_SC",
    "CHI_UC",
    "CHI_SD",
    "CHI_UD",
    "CHI_UD_T",
    "CHI_RU",
    "CHI_RSC",
    "CHI_RSD",
    "CHI_RUSC",
    "CHI_RUSD",
    "CHI_SC_RSC",
    "CHI_SD_RSC",
    "CHI_SD_RSD",
    "CHI_UC_RSC",
    "CHI_UC_RU",
    "CHI_UD_RU",
    "CHI_UD_RSD",
    "CHI_UD_RSC",
    "CHI_DvmTlbi_Unconfirmed",
    "CHI_DvmSync_Unsent",
    "CHI_DvmSync_Unconfirmed",
    "CHI_DvmTlbi_Waiting",
    "CHI_DvmSync_Waiting",
    "CHI_DvmOp_Finished",
    "CHI_DvmExtTlbi_Partial",
    "CHI_DvmExtTlbi_Executing",
    "CHI_DvmExtSync_Partial",
    "CHI_DvmExtSync_Executing",
    "CHI_DvmExtOp_Finished",
    "CHI_BUSY_INTR",
    "CHI_BUSY_BLKD",
    "CHI_null",
};
} // anonymous namespace

void
CacheMemory::profileDmaLookup(bool is_read, bool hit, int state,
                              bool local_dirty, bool private_owner,
                              RequestPtr req, Addr line, bool req_valid)
{
    panic_if(state < 0 || state >= dmaStateLabels.size(),
             "Invalid accepted DMA native state index: %d", state);
    observeDmaLookup(req, req_valid, line, name(), is_read, hit,
                     dmaStateLabels[state], local_dirty, private_owner);
    if (m_llc_probe && !is_read) {
        const AbstractCacheEntry *entry = hit ? lookup(line) : nullptr;
        panic_if(hit && !entry, "DMA write hit of %#x has no entry", line);
        m_llc_probe->llcDmaWriteLookup(line, hit,
                                       entry ? int(entry->getWay()) : -1);
    }
    auto &s = cacheMemoryStats;
    if (is_read) {
        s.dmaReadRequests++;
        if (hit) s.dmaReadHits++;
        else s.dmaReadMisses++;
    } else {
        s.dmaWriteRequests++;
        if (hit) s.dmaWriteHits++;
        else s.dmaWriteMisses++;
    }
    (is_read ? s.dmaReadState : s.dmaWriteState)[state]++;
    (is_read ? s.dmaReadTagPresence : s.dmaWriteTagPresence)[hit ? 1 : 0]++;
    (is_read ? s.dmaReadLocalDirty : s.dmaWriteLocalDirty)
        [hit ? (local_dirty ? 2 : 1) : 0]++;
    (is_read ? s.dmaReadPrivateOwner : s.dmaWritePrivateOwner)
        [private_owner ? 1 : 0]++;
}

CacheMemory::
CacheMemoryStats::CacheMemoryStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(numDataArrayReads, "Number of data array reads"),
      ADD_STAT(numDataArrayWrites, "Number of data array writes"),
      ADD_STAT(numTagArrayReads, "Number of tag array reads"),
      ADD_STAT(numTagArrayWrites, "Number of tag array writes"),
      ADD_STAT(numTagArrayStalls, "Number of stalls caused by tag array"),
      ADD_STAT(numDataArrayStalls, "Number of stalls caused by data array"),
      ADD_STAT(numAtomicALUOperations, "Number of atomic ALU operations"),
      ADD_STAT(numAtomicALUArrayStalls, "Number of stalls caused by atomic ALU array"),
      ADD_STAT(htmTransCommitReadSet, "Read set size of a committed "
                                      "transaction"),
      ADD_STAT(htmTransCommitWriteSet, "Write set size of a committed "
                                       "transaction"),
      ADD_STAT(htmTransAbortReadSet, "Read set size of a aborted transaction"),
      ADD_STAT(htmTransAbortWriteSet, "Write set size of a aborted "
                                      "transaction"),
      ADD_STAT(m_demand_hits, "Number of cache demand hits"),
      ADD_STAT(m_demand_misses, "Number of cache demand misses"),
      ADD_STAT(m_demand_accesses, "Number of cache demand accesses",
               m_demand_hits + m_demand_misses),
      ADD_STAT(m_prefetch_hits, "Number of cache prefetch hits"),
      ADD_STAT(m_prefetch_misses, "Number of cache prefetch misses"),
      ADD_STAT(m_prefetch_accesses, "Number of cache prefetch accesses",
               m_prefetch_hits + m_prefetch_misses),
      ADD_STAT(m_accessModeType, ""),
      ADD_STAT(dmaRoutingProxyRequests,
               "Eligible DMA requests proxied through this cache bank"),
      ADD_STAT(dmaRoutingTransientRecycles,
               "Eligible DMA requests recycled in a transient cache state"),
      ADD_STAT(ddioReplacementStalls,
               "Eligible DMA writes stalled for DDIO subset replacement"),
      ADD_STAT(writeStashRequests, "No-target write-stash requests at HN"),
      ADD_STAT(writeStashAccepted, "Write-stash hints accepted by HN policy"),
      ADD_STAT(writeStashDeclined, "Write-stash hints declined by HN policy"),
      ADD_STAT(writeStashAllocations,
               "New cache entries allocated for accepted write-stash hints"),
      ADD_STAT(ddioOwnershipRequests,
               "Retained DDIO ownership requests sent to the directory"),
      ADD_STAT(ddioOwnershipAcks,
               "Retained DDIO ownership acknowledgements received"),
      ADD_STAT(dmaReadRequests, "Accepted eligible DMA read line lookups"),
      ADD_STAT(dmaReadHits, "Accepted eligible DMA read LLC tag hits"),
      ADD_STAT(dmaReadMisses, "Accepted eligible DMA read LLC tag misses"),
      ADD_STAT(dmaWriteRequests, "Accepted eligible DMA write line lookups"),
      ADD_STAT(dmaWriteHits, "Accepted eligible DMA write LLC tag hits"),
      ADD_STAT(dmaWriteMisses, "Accepted eligible DMA write LLC tag misses"),
      ADD_STAT(dmaReadState, "Accepted eligible DMA read native coherence state"),
      ADD_STAT(dmaWriteState, "Accepted eligible DMA write native coherence state"),
      ADD_STAT(dmaReadTagPresence, "Accepted eligible DMA read cache-entry tag presence"),
      ADD_STAT(dmaWriteTagPresence, "Accepted eligible DMA write cache-entry tag presence"),
      ADD_STAT(dmaReadLocalDirty, "Accepted eligible DMA read local dirty flag (not data authority)"),
      ADD_STAT(dmaWriteLocalDirty, "Accepted eligible DMA write local dirty flag (not data authority)"),
      ADD_STAT(dmaReadPrivateOwner, "Accepted eligible DMA read explicit private owner presence"),
      ADD_STAT(dmaWritePrivateOwner, "Accepted eligible DMA write explicit private owner presence"),
      ADD_STAT(ddioAllocWays, "Eligible DMA allocations in DDIO ways"),
      ADD_STAT(ddioWayAccess,
               "Eligible DMA accesses per way"),
      ADD_STAT(ddioWayFill,
               "Eligible DMA allocations per way"),
      ADD_STAT(wayDeallocations,
               "Cache-entry deallocations per way (all causes)")
{
    for (auto *v : {&dmaReadState, &dmaWriteState}) {
        v->init(dmaStateLabels.size()).flags(statistics::total);
        for (unsigned i = 0; i < dmaStateLabels.size(); ++i)
            v->subname(i, dmaStateLabels[i]);
    }
    for (auto *v : {&dmaReadTagPresence, &dmaWriteTagPresence,
                    &dmaReadPrivateOwner, &dmaWritePrivateOwner}) {
        v->init(2).flags(statistics::total);
        v->subname(0, "absent").subname(1, "present");
    }
    for (auto *v : {&dmaReadLocalDirty, &dmaWriteLocalDirty}) {
        v->init(3).flags(statistics::total);
        v->subname(0, "absent").subname(1, "clean").subname(2, "dirty");
    }

    numDataArrayReads
        .flags(statistics::nozero);

    numDataArrayWrites
        .flags(statistics::nozero);

    numTagArrayReads
        .flags(statistics::nozero);

    numTagArrayWrites
        .flags(statistics::nozero);

    numTagArrayStalls
        .flags(statistics::nozero);

    numDataArrayStalls
        .flags(statistics::nozero);

    numAtomicALUOperations
        .flags(statistics::nozero);

    numAtomicALUArrayStalls
        .flags(statistics::nozero);

    htmTransCommitReadSet
        .init(8)
        .flags(statistics::pdf | statistics::dist | statistics::nozero |
            statistics::nonan);

    htmTransCommitWriteSet
        .init(8)
        .flags(statistics::pdf | statistics::dist | statistics::nozero |
            statistics::nonan);

    htmTransAbortReadSet
        .init(8)
        .flags(statistics::pdf | statistics::dist | statistics::nozero |
            statistics::nonan);

    htmTransAbortWriteSet
        .init(8)
        .flags(statistics::pdf | statistics::dist | statistics::nozero |
            statistics::nonan);

    m_prefetch_hits
        .flags(statistics::nozero);

    m_prefetch_misses
        .flags(statistics::nozero);

    m_prefetch_accesses
        .flags(statistics::nozero);

    m_accessModeType
        .init(RubyRequestType_NUM)
        .flags(statistics::pdf | statistics::total);

    for (int i = 0; i < RubyAccessMode_NUM; i++) {
        m_accessModeType
            .subname(i, RubyAccessMode_to_string(RubyAccessMode(i)))
            .flags(statistics::nozero)
            ;
    }

}

// assumption: SLICC generated files will only call this function
// once **all** resources are granted
void
CacheMemory::recordRequestType(CacheRequestType requestType, Addr addr)
{
    DPRINTF(RubyStats, "Recorded statistic: %s\n",
            CacheRequestType_to_string(requestType));
    switch(requestType) {
    case CacheRequestType_DataArrayRead:
        if (m_resource_stalls)
            dataArray.reserve(addressToCacheSet(addr));
        cacheMemoryStats.numDataArrayReads++;
        return;
    case CacheRequestType_DataArrayWrite:
        if (m_resource_stalls)
            dataArray.reserve(addressToCacheSet(addr));
        cacheMemoryStats.numDataArrayWrites++;
        return;
    case CacheRequestType_TagArrayRead:
        if (m_resource_stalls)
            tagArray.reserve(addressToCacheSet(addr));
        cacheMemoryStats.numTagArrayReads++;
        return;
    case CacheRequestType_TagArrayWrite:
        if (m_resource_stalls)
            tagArray.reserve(addressToCacheSet(addr));
        cacheMemoryStats.numTagArrayWrites++;
        return;
    case CacheRequestType_AtomicALUOperation:
        if (m_resource_stalls)
            atomicALUArray.reserve(addr);
        cacheMemoryStats.numAtomicALUOperations++;
        return;
    default:
        warn("CacheMemory access_type not found: %s",
             CacheRequestType_to_string(requestType));
    }
}

bool
CacheMemory::checkResourceAvailable(CacheResourceType res, Addr addr)
{
    if (!m_resource_stalls) {
        return true;
    }

    if (res == CacheResourceType_TagArray) {
        if (tagArray.tryAccess(addressToCacheSet(addr))) return true;
        else {
            DPRINTF(RubyResourceStalls,
                    "Tag array stall on addr %#x in set %d\n",
                    addr, addressToCacheSet(addr));
            cacheMemoryStats.numTagArrayStalls++;
            return false;
        }
    } else if (res == CacheResourceType_DataArray) {
        if (dataArray.tryAccess(addressToCacheSet(addr))) return true;
        else {
            DPRINTF(RubyResourceStalls,
                    "Data array stall on addr %#x in set %d\n",
                    addr, addressToCacheSet(addr));
            cacheMemoryStats.numDataArrayStalls++;
            return false;
        }
    } else if (res == CacheResourceType_AtomicALUArray) {
        if (atomicALUArray.tryAccess(addr)) return true;
        else {
            DPRINTF(RubyResourceStalls,
                    "Atomic ALU array stall on addr %#x in line address %#x\n",
                    addr, makeLineAddress(addr));
            cacheMemoryStats.numAtomicALUArrayStalls++;
            return false;
        }
    } else {
        panic("Unrecognized cache resource type.");
    }
}

bool
CacheMemory::isBlockInvalid(int64_t cache_set, int64_t loc)
{
  return (m_cache[cache_set][loc]->m_Permission == AccessPermission_Invalid);
}

bool
CacheMemory::isBlockNotBusy(int64_t cache_set, int64_t loc)
{
  return (m_cache[cache_set][loc]->m_Permission != AccessPermission_Busy);
}

/* hardware transactional memory */

void
CacheMemory::htmAbortTransaction()
{
    uint64_t htmReadSetSize = 0;
    uint64_t htmWriteSetSize = 0;

    // iterate through every set and way to get a cache line
    for (auto i = m_cache.begin(); i != m_cache.end(); ++i)
    {
        std::vector<AbstractCacheEntry*> set = *i;

        for (auto j = set.begin(); j != set.end(); ++j)
        {
            AbstractCacheEntry *line = *j;

            if (line != nullptr) {
                htmReadSetSize += (line->getInHtmReadSet() ? 1 : 0);
                htmWriteSetSize += (line->getInHtmWriteSet() ? 1 : 0);
                if (line->getInHtmWriteSet()) {
                    line->invalidateEntry();
                }
                line->setInHtmWriteSet(false);
                line->setInHtmReadSet(false);
                line->clearLocked();
            }
        }
    }

    cacheMemoryStats.htmTransAbortReadSet.sample(htmReadSetSize);
    cacheMemoryStats.htmTransAbortWriteSet.sample(htmWriteSetSize);
    DPRINTF(HtmMem, "htmAbortTransaction: read set=%u write set=%u\n",
        htmReadSetSize, htmWriteSetSize);
}

void
CacheMemory::htmCommitTransaction()
{
    uint64_t htmReadSetSize = 0;
    uint64_t htmWriteSetSize = 0;

    // iterate through every set and way to get a cache line
    for (auto i = m_cache.begin(); i != m_cache.end(); ++i)
    {
        std::vector<AbstractCacheEntry*> set = *i;

        for (auto j = set.begin(); j != set.end(); ++j)
        {
            AbstractCacheEntry *line = *j;
            if (line != nullptr) {
                htmReadSetSize += (line->getInHtmReadSet() ? 1 : 0);
                htmWriteSetSize += (line->getInHtmWriteSet() ? 1 : 0);
                line->setInHtmWriteSet(false);
                line->setInHtmReadSet(false);
                line->clearLocked();
             }
        }
    }

    cacheMemoryStats.htmTransCommitReadSet.sample(htmReadSetSize);
    cacheMemoryStats.htmTransCommitWriteSet.sample(htmWriteSetSize);
    DPRINTF(HtmMem, "htmCommitTransaction: read set=%u write set=%u\n",
        htmReadSetSize, htmWriteSetSize);
}

void
CacheMemory::profileDemandHit()
{
    cacheMemoryStats.m_demand_hits++;
}

void
CacheMemory::profileDemandMiss()
{
    cacheMemoryStats.m_demand_misses++;
}

void
CacheMemory::profilePrefetchHit()
{
    cacheMemoryStats.m_prefetch_hits++;
}

void
CacheMemory::profilePrefetchMiss()
{
    cacheMemoryStats.m_prefetch_misses++;
}

} // namespace ruby
} // namespace gem5
