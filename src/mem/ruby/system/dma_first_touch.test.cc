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

#include <vector>

#include "mem/ruby/system/DmaFirstTouch.hh"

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
