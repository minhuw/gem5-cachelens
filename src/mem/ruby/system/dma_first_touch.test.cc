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

#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <string>
#include <tuple>
#include <vector>

#include "base/gtest/logging.hh"
#include "mem/ruby/system/DmaFirstTouch.hh"
#include "mem/ruby/system/LlcStreams.hh"

using namespace gem5;
using namespace gem5::ruby;

namespace
{

struct Recorder
{
    std::vector<DmaFirstTouch::Event> events;
    DmaFirstTouch::Emit emit()
    {
        return [this](const DmaFirstTouch::Event &e) { events.push_back(e); };
    }
};

} // anonymous namespace

TEST(DmaFirstTouch, FirstAccessEndsTheClockOnce)
{
    DmaFirstTouch table(64, 1024);
    Recorder r;
    // A 100 B write at 0x1030 covers lines 0x1000, 0x1040, 0x1080.
    EXPECT_EQ(table.dmaWrite(0x1030, 100, 10, r.emit()), 3);
    EXPECT_EQ(table.lines(), 3);
    table.access(0x1048, 8, 25, false, 2, r.emit());
    table.access(0x1050, 8, 40, true, 3, r.emit());  // same line: no sample
    ASSERT_EQ(r.events.size(), 1);
    EXPECT_EQ(r.events[0].dma, 10);
    EXPECT_EQ(r.events[0].end, 25);
    EXPECT_EQ(r.events[0].line, 0x1040);
    EXPECT_FALSE(r.events[0].store);
    EXPECT_FALSE(r.events[0].rewritten);
    EXPECT_EQ(r.events[0].port, 2);
    EXPECT_EQ(table.lines(), 2);
    // An access spanning two lines samples both.
    table.access(0x103c, 0x48, 50, true, 1, r.emit());
    ASSERT_EQ(r.events.size(), 3);
    EXPECT_EQ(r.events[1].line, 0x1000);
    EXPECT_EQ(r.events[2].line, 0x1080);
    EXPECT_TRUE(r.events[2].store);
    EXPECT_EQ(table.lines(), 0);
}

TEST(DmaFirstTouch, RewriteCensorsAndRestarts)
{
    DmaFirstTouch table(64, 1024);
    Recorder r;
    table.dmaWrite(0x2000, 64, 5, r.emit());
    table.dmaWrite(0x2010, 16, 30, r.emit());
    ASSERT_EQ(r.events.size(), 1);
    EXPECT_TRUE(r.events[0].rewritten);
    EXPECT_EQ(r.events[0].dma, 5);
    EXPECT_EQ(r.events[0].end, 30);
    table.access(0x2000, 4, 70, false, 0, r.emit());
    ASSERT_EQ(r.events.size(), 2);
    EXPECT_EQ(r.events[1].dma, 30);
    EXPECT_EQ(r.events[1].end, 70);
}

TEST(DmaFirstTouch, BoundedTable)
{
    DmaFirstTouch table(64, 2);
    Recorder r;
    EXPECT_EQ(table.dmaWrite(0x0, 256, 1, r.emit()), 2);
    EXPECT_EQ(table.lines(), 2);
    EXPECT_EQ(table.overflow(), 2);
    table.access(0x0, 64, 2, false, 0, r.emit());
    EXPECT_EQ(table.dmaWrite(0x100, 64, 3, r.emit()), 1);
    EXPECT_EQ(table.lines(), 2);
}

TEST(DmaFirstTouch, UntouchedAccessIsIgnored)
{
    DmaFirstTouch table(64, 16);
    Recorder r;
    table.access(0x4000, 64, 1, true, 0, r.emit());
    EXPECT_TRUE(r.events.empty());
    EXPECT_EQ(table.lines(), 0);
}

TEST(DmaFirstTouch, DeviceReadCensorsAndDrops)
{
    DmaFirstTouch table(64, 16);
    Recorder r;
    table.dmaWrite(0x8000, 128, 3, r.emit());
    table.deviceRead(0x8000, 128, 9, r.emit());
    ASSERT_EQ(r.events.size(), 2);
    EXPECT_TRUE(r.events[0].deviceRead);
    EXPECT_EQ(r.events[0].dma, 3);
    EXPECT_EQ(r.events[0].end, 9);
    EXPECT_EQ(table.lines(), 0);
    table.access(0x8000, 64, 12, false, 0, r.emit());
    EXPECT_EQ(r.events.size(), 2);
}

TEST(DmaFirstTouch, EventCarriesTheLlcOutcomeOfItsWrite)
{
    DmaFirstTouch table(64, 16);
    Recorder r;
    DmaLlcWrite first, second, other;
    first.lookup = 4;
    first.outcome = DmaLlcWrite::Miss;
    other.lookup = 5;
    other.outcome = DmaLlcWrite::Hit;
    second.lookup = 20;
    second.outcome = DmaLlcWrite::Hit;
    table.dmaWrite(0x2000, 128, 10, r.emit(), {first, other});
    table.dmaWrite(0x2000, 64, 30, r.emit(), {second});
    table.access(0x2000, 128, 40, false, 1, r.emit());
    ASSERT_EQ(r.events.size(), 3);
    EXPECT_TRUE(r.events[0].rewritten);       // the first write's clock
    EXPECT_EQ(r.events[0].llc.lookup, 4);
    EXPECT_EQ(r.events[1].line, 0x2000);      // the rewrite's clock
    EXPECT_EQ(r.events[1].llc.lookup, 20);
    EXPECT_EQ(r.events[2].line, 0x2040);
    EXPECT_EQ(r.events[2].llc.lookup, 5);
    // Without outcomes, nothing is attached.
    table.dmaWrite(0x3000, 64, 50, r.emit());
    table.deviceRead(0x3000, 64, 60, r.emit());
    ASSERT_EQ(r.events.size(), 4);
    EXPECT_EQ(r.events[3].llc.outcome, DmaLlcWrite::None);
    EXPECT_EQ(r.events[3].llc.lookup, 0);
}

TEST(DmaLlcHistory, HitCarriesTheFillMissTheEviction)
{
    using H = DmaLlcHistory;
    H h;
    // Never in the LLC: a miss without history.
    h.dmaWriteLookup(0x40, false, -1, 5);
    DmaLlcWrite w = h.take(0x40);
    EXPECT_EQ(w.outcome, DmaLlcWrite::Miss);
    EXPECT_EQ(w.lookup, 5);
    EXPECT_EQ(w.a, 0);
    EXPECT_EQ(w.clsA, H::Never);
    EXPECT_EQ(w.way, -1);
    EXPECT_EQ(h.take(0x40).outcome, DmaLlcWrite::None);  // taken once
    // DMA fill in an IO way (noted in the same tick), then a hit.
    h.note(0x40, H::Dma, 1, 6);
    h.fill(0x40, 1, 6);
    h.dmaWriteLookup(0x40, true, 1, 9);
    w = h.take(0x40);
    EXPECT_EQ(w.outcome, DmaLlcWrite::Hit);
    EXPECT_EQ(w.way, 1);
    EXPECT_EQ(w.a, 6);
    EXPECT_EQ(w.clsA, H::requesterClass(H::Dma, 1));
    EXPECT_EQ(w.b, 0);
    // Core 5's read fill evicts it as a victim; the next write misses.
    h.note(0x40, H::CoreRead, 5, 12);
    h.evict(0x40, 1, 12);
    h.dmaWriteLookup(0x40, false, -1, 20);
    w = h.take(0x40);
    EXPECT_EQ(w.outcome, DmaLlcWrite::Miss);
    EXPECT_EQ(w.a, 12);
    EXPECT_EQ(w.clsA, H::requesterClass(H::CoreRead, 5));
    EXPECT_EQ(w.way, 1);
    EXPECT_EQ(w.b, 6);
    EXPECT_EQ(w.clsB, H::requesterClass(H::Dma, 1));
    // A stale note (its trigger stalled at tick 21) is not taken at 30.
    h.note(0x40, H::CoreStore, 2, 21);
    h.fill(0x40, 7, 30);
    h.dmaWriteLookup(0x40, true, 7, 31);
    w = h.take(0x40);
    EXPECT_EQ(w.clsA, H::Unnoted);
    EXPECT_EQ(w.b, 12);
    EXPECT_EQ(w.clsB, H::requesterClass(H::CoreRead, 5));
    EXPECT_EQ(h.lines(), 1);
}

TEST(DmaLlcHistory, BrokenResidencyFailsLoudly)
{
    DmaLlcHistory h;
    EXPECT_THROW(h.evict(0x80, 0, 1), GTestException);
    h.fill(0x80, 3, 2);
    EXPECT_THROW(h.fill(0x80, 3, 3), GTestException);
    EXPECT_THROW(h.dmaWriteLookup(0x80, false, -1, 4), GTestException);
    EXPECT_THROW(h.dmaWriteLookup(0x80, true, 2, 4), GTestException);
    EXPECT_THROW(h.dmaWriteLookup(0xc0, true, 2, 4), GTestException);
}

TEST(DmaLlcHistory, VictimSummary)
{
    using H = DmaLlcHistory;
    H h;
    EXPECT_FALSE(h.summary(0x40).dmaEver);
    h.access(0x40, H::CoreRead, 6, 10);
    h.note(0x40, H::CoreRead, 6, 10);
    h.fill(0x40, 9, 10);
    h.access(0x40, H::Dma, 1, 20);
    h.markDma(0x40);
    H::Summary s = h.summary(0x40);
    EXPECT_EQ(s.fill, 10);
    EXPECT_EQ(s.fillClass, H::requesterClass(H::CoreRead, 6));
    EXPECT_EQ(s.lastRequest, 20);
    EXPECT_EQ(s.lastRequestClass, H::requesterClass(H::Dma, 1));
    EXPECT_TRUE(s.dmaEver);
    // Evicted: no fill of a current residency; the last request stays.
    h.evict(0x40, 9, 30);
    s = h.summary(0x40);
    EXPECT_EQ(s.fill, 0);
    EXPECT_EQ(s.lastRequest, 20);
    // A v1 miss of a line only ever requested reads as never in the LLC.
    h.access(0x80, H::CoreStore, 2, 40);
    h.dmaWriteLookup(0x80, false, -1, 41);
    DmaLlcWrite w = h.take(0x80);
    EXPECT_EQ(w.outcome, DmaLlcWrite::Miss);
    EXPECT_EQ(w.a, 0);
    EXPECT_EQ(w.clsA, H::Never);
    EXPECT_EQ(w.way, -1);
}

TEST(LlcStreams, VictimRecord)
{
    using H = DmaLlcHistory;
    H::Summary h;
    h.fill = 100;
    h.fillClass = H::requesterClass(H::Dma, 1);
    h.lastRequest = 900;
    h.lastRequestClass = H::requesterClass(H::CoreRead, 3);
    h.dmaEver = true;
    VictimNote n;
    n.tick = 5000;
    n.requested = 0x9000;
    n.kind = H::CoreStore;
    n.version = 7;
    n.state = 3;
    n.dirty = true;
    n.sharers = 0x9;
    n.ownerValid = true;
    n.owner = 3;
    std::vector<VictimWay> ways(3);
    ways[0] = {0x4000, true, true, 1000, true};
    ways[1] = {0, false, false, 0, true};
    ways[2] = {0x8040, true, false, 4000, true};
    std::vector<uint64_t> r;
    encodeVictim(r, 5000, 0x4000, 0, 77, &n, h, 1000, true, ways);
    ASSERT_EQ(r.size(), VictimHeaderWords + 3);
    EXPECT_EQ(r[0], 5000);
    EXPECT_EQ(r[1], 0x4000 | 1 | 2 | (3 << 2) | 32);
    EXPECT_EQ(r[2], 0x9000 | H::CoreStore);
    EXPECT_EQ(r[3], 7 | (uint64_t(h.lastRequestClass) << 16) |
                    (uint64_t(h.fillClass) << 32));
    EXPECT_EQ(r[4], 1000);
    EXPECT_EQ(r[5], 900);
    EXPECT_EQ(r[6], 100);
    EXPECT_EQ(r[7], 0x9 | (1 << 16) | (3 << 17) | (uint64_t(77) << 32));
    EXPECT_EQ(r[8], (0x4000 >> 6) | (1ULL << 30) | (1ULL << 31) |
                    (uint64_t(4) << 32));
    EXPECT_EQ(r[9], uint64_t(5) << 32);  // invalid way, its data touched at 0
    EXPECT_EQ(r[10] >> 32, 1);
    EXPECT_EQ(r[10] & ((1ULL << 30) - 1), 0x8040 >> 6);
    // Unnoted (e.g. a directory invalidation): no evictor, no sharers.
    r.clear();
    ways[0].touchKnown = false;
    encodeVictim(r, 6000, 0x4000, 0, 77, nullptr, h, 0, false, ways);
    EXPECT_EQ(r[1] & 31, 0);
    EXPECT_EQ(r[2], 0);
    EXPECT_EQ(r[4], 0);
    EXPECT_EQ(r[8] >> 32, 0xffffffffULL);
    // Not a line address: loud.
    EXPECT_THROW(encodeVictim(r, 1, 0x4004, 0, 0, nullptr, h, 0, false,
                              ways), GTestException);
}

TEST(LlcStreams, L2RequestsRecordStalledInvOnce)
{
    L2RequestStream s;
    EXPECT_TRUE(s.add(10, 0x1000, GetS));
    EXPECT_TRUE(s.add(20, 0x1000, InvPresent));
    EXPECT_FALSE(s.add(25, 0x1000, InvPresent));  // the stalled re-peek
    EXPECT_TRUE(s.add(26, 0x2000, InvAbsent));
    EXPECT_TRUE(s.add(30, 0x1000, GetX));
    EXPECT_TRUE(s.add(40, 0x1000, InvPresent));   // a new INV after a request
    EXPECT_TRUE(s.add(50, 0x1000, PutXDirty));
    ASSERT_EQ(s.buffer.size(), 12);
    EXPECT_EQ(s.buffer[0], 10);
    EXPECT_EQ(s.buffer[1], 0x1000 | GetS);
    EXPECT_EQ(s.buffer[3], 0x1000 | InvPresent);
    EXPECT_EQ(s.buffer[5], 0x2000 | InvAbsent);
    EXPECT_EQ(s.buffer[11], 0x1000 | PutXDirty);
    EXPECT_THROW(s.add(60, 0x1001, GetS), GTestException);
    EXPECT_THROW(s.add(60, 0x1000, 9), GTestException);
}

namespace
{

using Kind = DmaFirstTouchStage::Kind;

struct Op
{
    unsigned source;
    Tick tick;
    Kind kind;
    Addr addr;
    unsigned size;
    bool store;
};

bool
same(const DmaFirstTouch::Event &a, const DmaFirstTouch::Event &b)
{
    return std::tie(a.dma, a.end, a.line, a.store, a.rewritten, a.port,
                    a.deviceRead, a.llc.lookup, a.llc.a, a.llc.outcome) ==
           std::tie(b.dma, b.end, b.line, b.store, b.rewritten, b.port,
                    b.deviceRead, b.llc.lookup, b.llc.a, b.llc.outcome);
}

// A distinct LLC outcome per line of a write: it must reach the event of
// that line's clock, whatever the staging.
std::vector<DmaLlcWrite>
llcOf(const Op &op)
{
    std::vector<DmaLlcWrite> llc;
    if (op.kind != Kind::Write)
        return llc;
    for (Addr line = op.addr & ~Addr(63); line < op.addr + op.size;
         line += 64) {
        DmaLlcWrite w;
        w.lookup = op.tick * 8 + llc.size() + 1;
        w.a = line;
        w.outcome = op.tick % 2 ? DmaLlcWrite::Hit : DmaLlcWrite::Miss;
        llc.push_back(w);
    }
    return llc;
}

const std::vector<std::string> names = {"sys.cpu2.l1", "sys.dma", "sys.cpu0.l1",
                                        "sys.cpu1.l1"};

// Per source, ticks rise with many ties; few lines, so DMA writes, CPU
// accesses and device reads of one line meet within a tick and a quantum.
std::vector<std::vector<Op>>
streams(std::mt19937 &rng)
{
    std::vector<std::vector<Op>> ops(names.size());
    for (unsigned src = 0; src < names.size(); ++src) {
        Tick tick = 0;
        const bool device = names[src] == "sys.dma";
        for (int i = 0; i < 300; ++i) {
            tick += rng() % 3 == 0 ? 0 : 1 + rng() % 400;
            Addr addr = 0x1000 + (rng() % 6) * 64 + (rng() % 2) * 40;
            unsigned size = rng() % 2 ? 8 : 64;
            Kind kind = device ? (rng() % 4 ? Kind::Write : Kind::DeviceRead)
                               : Kind::Access;
            ops[src].push_back({src, tick, kind, addr, size, bool(rng() % 2)});
        }
    }
    return ops;
}

struct StagedRun
{
    DmaFirstTouch table{64, 1024};
    DmaFirstTouchStage stage{table};
    std::vector<DmaFirstTouch::Event> events;
    uint64_t started = 0;
    DmaFirstTouch::Emit emit = [this](const DmaFirstTouch::Event &e) {
        events.push_back(e);
    };
    std::vector<unsigned> ids;

    // Registration order differs from the name order and between runs.
    explicit StagedRun(std::mt19937 &rng)
    {
        std::vector<unsigned> order = {0, 1, 2, 3};
        std::shuffle(order.begin(), order.end(), rng);
        ids.resize(names.size());
        for (unsigned src : order)
            ids[src] = stage.addSource(names[src]);
        stage.begin();
    }
    void append(const Op &op, bool eager)
    {
        started += stage.append(ids[op.source], op.kind, op.addr, op.size,
                                op.tick, op.store, int(op.source), eager,
                                emit, llcOf(op));
    }
};

// Every operation applied at once in (tick, name, per-source order).
std::vector<DmaFirstTouch::Event>
reference(const std::vector<std::vector<Op>> &ops, uint64_t &started)
{
    std::vector<std::tuple<Tick, std::string, size_t, Op>> all;
    for (const auto &stream : ops)
        for (size_t i = 0; i < stream.size(); ++i)
            all.emplace_back(stream[i].tick, names[stream[i].source], i,
                             stream[i]);
    std::sort(all.begin(), all.end(), [](const auto &a, const auto &b) {
        return std::tie(std::get<0>(a), std::get<1>(a), std::get<2>(a)) <
               std::tie(std::get<0>(b), std::get<1>(b), std::get<2>(b));
    });
    DmaFirstTouch table(64, 1024);
    Recorder r;
    started = 0;
    for (const auto &entry : all) {
        const Op &op = std::get<3>(entry);
        if (op.kind == Kind::Write)
            started += table.dmaWrite(op.addr, op.size, op.tick, r.emit(),
                                      llcOf(op));
        else if (op.kind == Kind::Access)
            table.access(op.addr, op.size, op.tick, op.store, int(op.source),
                         r.emit());
        else
            table.deviceRead(op.addr, op.size, op.tick, r.emit());
    }
    return r.events;
}

void
expectSame(const std::vector<DmaFirstTouch::Event> &a,
           const std::vector<DmaFirstTouch::Event> &b)
{
    ASSERT_EQ(a.size(), b.size());
    for (size_t i = 0; i < a.size(); ++i)
        ASSERT_TRUE(same(a[i], b[i])) << "event " << i;
}

} // anonymous namespace

// Thread mode: each source appends in its own order, interleaved with the
// others at random; fences at random ticks apply what lies below them,
// including after appends at the fence tick itself (events that ran
// before the fence at that tick).
TEST(DmaFirstTouchStage, ThreadOrderAndFencesDoNotMatter)
{
    std::mt19937 rng(1);
    for (int trial = 0; trial < 200; ++trial) {
        auto ops = streams(rng);
        uint64_t want_started;
        auto want = reference(ops, want_started);
        ASSERT_FALSE(want.empty());
        StagedRun run(rng);
        std::vector<size_t> next(ops.size(), 0);
        Tick fence = 0;
        while (true) {
            fence += 1 + rng() % 700;
            bool left = false;
            while (true) {
                std::vector<unsigned> ready;
                for (unsigned src = 0; src < ops.size(); ++src) {
                    if (next[src] == ops[src].size())
                        continue;
                    left = true;
                    Tick t = ops[src][next[src]].tick;
                    // Below the fence, or at it with a coin flip.
                    if (t < fence || (t == fence && rng() % 2))
                        ready.push_back(src);
                }
                if (ready.empty())
                    break;
                unsigned src = ready[rng() % ready.size()];
                run.append(ops[src][next[src]++], false);
            }
            run.started += run.stage.apply(fence, run.emit);
            if (!left)
                break;
        }
        run.started += run.stage.end(run.emit);
        EXPECT_FALSE(run.stage.staging());
        expectSame(want, run.events);
        EXPECT_EQ(want_started, run.started);
    }
}

// Fenced mode: one thread runs every source in tick order (same-tick order
// at random) with eager applies, plus dispatcher applies at random.
TEST(DmaFirstTouchStage, FencedEagerMatchesThread)
{
    std::mt19937 rng(2);
    for (int trial = 0; trial < 200; ++trial) {
        auto ops = streams(rng);
        uint64_t want_started;
        auto want = reference(ops, want_started);
        StagedRun run(rng);
        std::vector<size_t> next(ops.size(), 0);
        while (true) {
            Tick now = MaxTick;
            for (unsigned src = 0; src < ops.size(); ++src)
                if (next[src] < ops[src].size())
                    now = std::min(now, ops[src][next[src]].tick);
            if (now == MaxTick)
                break;
            std::vector<unsigned> ready;
            for (unsigned src = 0; src < ops.size(); ++src)
                if (next[src] < ops[src].size() &&
                    ops[src][next[src]].tick == now)
                    ready.push_back(src);
            unsigned src = ready[rng() % ready.size()];
            if (rng() % 8 == 0)
                run.started += run.stage.apply(now, run.emit);
            run.append(ops[src][next[src]++], true);
        }
        run.started += run.stage.end(run.emit);
        expectSame(want, run.events);
        EXPECT_EQ(want_started, run.started);
    }
}

// The order inside a tick is by source name: a DMA write and a CPU access
// of one line at one tick give the same result in either host order.
TEST(DmaFirstTouchStage, SameTickOrderIsByName)
{
    for (bool write_first : {true, false}) {
        DmaFirstTouch table(64, 16);
        DmaFirstTouchStage stage(table);
        Recorder r;
        unsigned dma = stage.addSource("b.dma");
        unsigned cpu = stage.addSource("a.cpu");
        stage.begin();
        EXPECT_TRUE(stage.claim(dma, &table));
        EXPECT_FALSE(stage.claim(dma, &stage));
        if (write_first)
            stage.append(dma, Kind::Write, 0x40, 64, 7, false, -1, false,
                         r.emit());
        stage.append(cpu, Kind::Access, 0x40, 8, 7, false, 3, false, r.emit());
        if (!write_first)
            stage.append(dma, Kind::Write, 0x40, 64, 7, false, -1, false,
                         r.emit());
        EXPECT_EQ(stage.end(r.emit()), 1);
        // a.cpu ranks first: its access precedes the write, so the line
        // stays tracked and no sample is emitted.
        EXPECT_TRUE(r.events.empty());
        EXPECT_EQ(table.lines(), 1);
    }
}
