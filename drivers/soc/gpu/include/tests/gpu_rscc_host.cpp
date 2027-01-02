// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "MuyuGpuRscc.h"
#include <cassert>
#include <cstdio>
#include <vector>

using namespace muyu_gpu_suspend;

namespace {
struct Model {
    uint64_t time = 0;
    uint32_t req = 0, reset = 0, status = 0, ack = 0, busy = 0, idle = 0;
    bool sleepTimeout = false, wakeTimeout = false, broken = false;
    unsigned barriers = 0;
    std::vector<unsigned> writes;

    static int read(void *ctx, RegWin win, uint32_t off, uint32_t *value) {
        auto &m = *static_cast<Model *>(ctx);
        if (m.broken) { *value = ~0u; return 0; }
        if (win == WinGmu && off == 0x26c1c) *value = m.req;
        else if (win == WinGmu && off == 0x26c20) *value = m.ack;
        else if (win == WinGmu && off == 0x26c30) *value = m.idle;
        else if (win == WinGmu && off == 0x16738) { assert(m.reset); *value = 0xabc; }
        else if (win == WinRscc && off == 0x10) *value = m.status;
        else if (win == WinRscc && off == 0x404) *value = m.busy;
        else { assert(false); return -1; }
        return 0;
    }
    static int write(void *ctx, RegWin win, uint32_t off, uint32_t value) {
        auto &m = *static_cast<Model *>(ctx);
        assert(win == WinGmu && m.barriers == m.writes.size());
        if (off == 0x16000) {
            assert(value == 1 && !m.req);
            m.reset = value;
            m.writes.push_back(10);
        } else {
            assert(off == 0x26c1c && value <= 2 && m.reset);
            m.req = value;
            if (!value) m.ack = 0;
            m.writes.push_back(value);
        }
        return 0;
    }
    static void delay(void *ctx, uint32_t us) {
        auto &m = *static_cast<Model *>(ctx);
        assert(m.barriers == m.writes.size());
        m.time += us;
        if (m.req == 1 && !m.sleepTimeout) m.status = 1u << 16;
        if (m.req == 2 && !m.wakeTimeout) { m.ack = 2; m.status = 0; }
    }
    Ops ops() {
        Ops o{};
        o.readReg = read;
        o.writeReg = write;
        o.barrier = [](void *ctx) { ++static_cast<Model *>(ctx)->barriers; };
        o.nowUs = [](void *ctx) { return static_cast<Model *>(ctx)->time; };
        return o;
    }
};
}

int main() {
    {
        Model m;
        RsccTransition r;
        for (unsigned i = 0; i < 256; ++i) {
            m.writes.clear();
            m.barriers = 0;
            assert(r.wake(m.ops(), &m, Model::delay) && m.writes.empty());
            assert(r.sleep(m.ops(), &m, Model::delay) && r.pending && r.general9 == 0xabc);
            assert(r.wake(m.ops(), &m, Model::delay) && !r.pending);
            assert((m.writes == std::vector<unsigned>{10, 1, 0, 2, 0}));
            assert(m.barriers == m.writes.size());
        }
        assert(r.sleeps == 256 && r.wakes == 256 && !r.failures);
    }
    for (unsigned fault = 0; fault < 6; ++fault) {
        Model m;
        RsccTransition r;
        Ops ops = m.ops();
        if (fault == 0) m.idle = 1u << 30;
        if (fault == 1) m.status = 1u << 16;
        if (fault == 2) m.busy = 1;
        if (fault == 3) m.req = 2;
        if (fault == 4) m.broken = true;
        if (fault == 5) ops.readReg = nullptr;
        assert(!r.sleep(ops, &m, Model::delay));
        assert(!r.pending && r.failures == 1 && m.writes.empty() && m.time <= 100000);
    }
    {
        Model m;
        RsccTransition r;
        m.sleepTimeout = true;
        assert(!r.sleep(m.ops(), &m, Model::delay));
        assert(m.time == 100000 && !m.req && r.pending);
        assert(r.wake(m.ops(), &m, Model::delay));
        assert(!r.pending && !m.req && !r.sleeps && r.wakes == 1);
    }
    for (unsigned fault = 0; fault < 4; ++fault) {
        Model m;
        RsccTransition r;
        assert(r.sleep(m.ops(), &m, Model::delay));
        assert(!r.sleep(m.ops(), &m, Model::delay));
        if (fault == 0) m.ack = 2;
        if (fault == 1) m.wakeTimeout = true;
        if (fault == 2) m.busy = 1;
        if (fault == 3) m.broken = true;
        assert(!r.wake(m.ops(), &m, Model::delay));
        assert(!m.req && r.pending && !r.wakes && m.time <= 100100);
    }
    puts("GPU RSCC: 256 paired handshakes, stale status, timeouts and abort recovery passed");
}
