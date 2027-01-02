// SPDX-License-Identifier: MIT
// Host unit tests (ASan + UBSan) for A735 IFPC pwrup list, GMU AO timer, and IFPC-safe ring.
#include "AdrenoPM4.h"
#include "MuyuGpuIfpc.h"
#include "NativeAdrenoPreempt.h"
#include "NativeAdrenoProfile.h"
#include "NativeAdrenoPwrup.h"
#include "NativeAdrenoPwrupRegs.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoTimer.h"

#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

extern "C" volatile uint32_t native_adreno_diag;

static int gFails = 0;
#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        ++gFails; \
    } \
} while (0)

namespace {

struct FakeGpuRegs {
    uint32_t aperture = 0;
    uint32_t br_gras = 0x11223344u;
    uint32_t bv_gras = 0x55667788u;
    uint32_t fail_read_reg = 0xffffffffu;
    uint32_t fail_when_aperture = 0xffffffffu;
    std::vector<uint32_t> aperture_writes;
    std::vector<uint32_t> reads;

    static int read(void *ctx, uint32_t reg, uint32_t *out) {
        auto *self = static_cast<FakeGpuRegs *>(ctx);
        self->reads.push_back(reg);
        if (reg == self->fail_read_reg &&
            (self->fail_when_aperture == 0xffffffffu || self->aperture == self->fail_when_aperture))
            return -1;
        if (reg == NativeAdrenoA7xxGrasNcModeCntl && self->aperture != 0u) {
            *out = self->aperture == NativeAdrenoA7xxPipeBr ? self->br_gras :
                   self->aperture == NativeAdrenoA7xxPipeBv ? self->bv_gras : 0xdead0000u;
            return 0;
        }
        *out = 0xa7000000u ^ (reg * 0x101u);
        return 0;
    }

    static int write(void *ctx, uint32_t reg, uint32_t val) {
        auto *self = static_cast<FakeGpuRegs *>(ctx);
        if (reg == NativeAdrenoA7xxApertureCntlHost) {
            self->aperture = val;
            self->aperture_writes.push_back(val);
        }
        return 0;
    }
};

struct FakeTimerIo {
    unsigned seq = 0;
    bool inject_rollover = false;
    uint32_t last_addr0 = 0;
    uint32_t last_addr1 = 0;

    static int read(void *ctx, uint32_t addr, uint32_t *out) {
        auto *self = static_cast<FakeTimerIo *>(ctx);
        if (self->seq == 0) self->last_addr0 = addr;
        else if (self->seq == 1) self->last_addr1 = addr;
        const unsigned call = self->seq++;
        if (self->inject_rollover) {
            // Attempt 0: hi=1, lo=0xffffffff, hi2=2 (mismatch); Attempt 1: hi=2, lo=0x10, hi2=2
            static const uint32_t vals[6] = {1u, 0xffffffffu, 2u, 2u, 0x10u, 2u};
            if (call < 6) {
                *out = vals[call];
                return 0;
            }
        } else {
            static const uint32_t vals[3] = {0x12u, 0x3456789au, 0x12u};
            if (call < 3) {
                *out = vals[call];
                return 0;
            }
        }
        return -1;
    }
};

struct RingStubIo {
    bool fail_read = false;
    unsigned mmio_reads = 0;
    static int wr(void *, uint32_t, uint32_t) { return 0; }
    static int rd(void *ctx, uint32_t, uint32_t *v) {
        auto *self = static_cast<RingStubIo *>(ctx);
        ++self->mmio_reads;
        if (self->fail_read) return -1;
        *v = 0;
        return 0;
    }
    static int bar(void *) { return 0; }
    static int pub(void *, const volatile uint32_t *, size_t) { return 0; }
    static int acq(void *, volatile uint32_t *, size_t) { return 0; }
};

uint32_t rd32(const uint8_t *p, size_t off) {
    uint32_t v = 0;
    std::memcpy(&v, p + off, sizeof v);
    return v;
}

}  // namespace

int main() {
    // 1. Profile check: A735 (SM8635 cliffs, 0x43030b00) has IFPC + gen71100 firmware enabled.
    {
        const auto *p = NativeAdrenoProfileTable::find(0x43030b00u);
        CHECK(p != nullptr);
        CHECK(NativeAdrenoProfileTable::a735() == p);
        CHECK(std::strcmp(p->name, "Adreno735") == 0);
        CHECK(std::strcmp(p->sqe_firmware, "gen71100_sqe.fw") == 0);
        CHECK(std::strcmp(p->gmu_firmware, "gen71100_gmu.bin") == 0);
        CHECK(std::strcmp(p->zap_firmware, "gen71100_zap.mbn") == 0);
        CHECK(p->ifpc == true);
        CHECK(p->preemption == true);
        CHECK(p->acd == true);
        CHECK(p->gmu_gpu_delta == 0x68000u);
    }

    // 2. buildA7xxIfpc full packing layout + aperture writes/restoration.
    {
        FakeGpuRegs regs;
        uint8_t buf[1024] = {};
        size_t written = 0;
        const IOReturn rc = NativeAdrenoPwrupList::buildA7xxIfpc(
            FakeGpuRegs::read, FakeGpuRegs::write, &regs, buf, sizeof buf, &written);
        CHECK(rc == kIOReturnSuccess);
        CHECK(NATIVE_ADRENO_A735_IFPC_PWRUP_COUNT == 55u);
        CHECK(NATIVE_ADRENO_A740_PWRUP_COUNT == 17u);
        CHECK(written == 16u + (55u + 17u) * 8u + 2u * 12u);
        CHECK(written == 616u);

        // Lock words 0, then counts: ifpc=55, preemption=17, dynamic=2 (le16).
        CHECK(rd32(buf, 0) == 0u && rd32(buf, 4) == 0u && rd32(buf, 8) == 0u);
        CHECK(buf[12] == 55u);
        CHECK(buf[13] == 17u);
        CHECK(buf[14] == 2u && buf[15] == 0u);

        // Verify UCHE_CMDQ_CONFIG (0x0e3c) and RBBM_NC_MODE_CNTL (0x0534) are present,
        // and uninitialized 0xb602 / pipe-specific 0x8602 are absent from static list (B4).
        bool sawCmdq = false, sawRbbmNc = false, sawB602 = false, saw8602 = false;
        for (size_t i = 0; i < NATIVE_ADRENO_A740_PWRUP_COUNT; ++i) {
            if (NativeAdrenoA740PwrupRegs[i] == 0x00000e3cu) sawCmdq = true;
            if (NativeAdrenoA740PwrupRegs[i] == 0x00000534u) sawRbbmNc = true;
            if (NativeAdrenoA740PwrupRegs[i] == 0x0000b602u) sawB602 = true;
            if (NativeAdrenoA740PwrupRegs[i] == 0x00008602u) saw8602 = true;
        }
        CHECK(sawCmdq && sawRbbmNc && !sawB602 && !saw8602);

        // Verify all 55 IFPC pairs, then 19 preemption pairs, then 2 dynamic triplets.
        size_t off = 16u;
        for (size_t i = 0; i < NATIVE_ADRENO_A735_IFPC_PWRUP_COUNT; ++i) {
            const uint32_t r = NativeAdrenoA735IfpcPwrupRegs[i];
            CHECK(rd32(buf, off) == r);
            CHECK(rd32(buf, off + 4) == (0xa7000000u ^ (r * 0x101u)));
            off += 8;
        }
        for (size_t i = 0; i < NATIVE_ADRENO_A740_PWRUP_COUNT; ++i) {
            const uint32_t r = NativeAdrenoA740PwrupRegs[i];
            CHECK(rd32(buf, off) == r);
            CHECK(rd32(buf, off + 4) == (0xa7000000u ^ (r * 0x101u)));
            off += 8;
        }
        CHECK(rd32(buf, off + 0) == NativeAdrenoA7xxPipeBr);
        CHECK(rd32(buf, off + 4) == NativeAdrenoA7xxGrasNcModeCntl);
        CHECK(rd32(buf, off + 8) == regs.br_gras);
        CHECK(rd32(buf, off + 12) == NativeAdrenoA7xxPipeBv);
        CHECK(rd32(buf, off + 16) == NativeAdrenoA7xxGrasNcModeCntl);
        CHECK(rd32(buf, off + 20) == regs.bv_gras);
        off += 24;
        CHECK(off == written);

        // Exact aperture sequence: BR -> BV -> PIPE_NONE, with posting read of 0x0a00 after each write.
        CHECK(regs.aperture == 0u);
        CHECK(regs.aperture_writes.size() == 3u);
        CHECK(regs.aperture_writes[0] == NativeAdrenoA7xxPipeBr);
        CHECK(regs.aperture_writes[1] == NativeAdrenoA7xxPipeBv);
        CHECK(regs.aperture_writes[2] == 0u);
        unsigned aperturePostingReads = 0;
        for (uint32_t r : regs.reads) {
            if (r == NativeAdrenoA7xxApertureCntlHost) ++aperturePostingReads;
        }
        CHECK(aperturePostingReads == 3u);
    }

    // 2b. buildA7xxPreempt (preempt=1, ifpc=0) packs 0 IFPC, 17 static preempt, and 2 BR/BV dynamic triplets.
    {
        FakeGpuRegs regs;
        regs.br_gras = 3u << 5;
        regs.bv_gras = 3u << 5;
        uint8_t buf[512] = {};
        size_t written = 0;
        const IOReturn rc = NativeAdrenoPwrupList::buildA7xxPreempt(
            FakeGpuRegs::read, FakeGpuRegs::write, &regs, buf, sizeof buf, &written);
        CHECK(rc == kIOReturnSuccess);
        CHECK(written == 16u + 17u * 8u + 2u * 12u);
        CHECK(written == 176u);
        CHECK(buf[12] == 0u && buf[13] == 17u && buf[14] == 2u && buf[15] == 0u);
        const size_t dynOff = 16u + 17u * 8u;
        CHECK(rd32(buf, dynOff + 0) == NativeAdrenoA7xxPipeBr);
        CHECK(rd32(buf, dynOff + 4) == NativeAdrenoA7xxGrasNcModeCntl);
        CHECK(rd32(buf, dynOff + 8) == (3u << 5));
        CHECK(rd32(buf, dynOff + 12) == NativeAdrenoA7xxPipeBv);
        CHECK(rd32(buf, dynOff + 16) == NativeAdrenoA7xxGrasNcModeCntl);
        CHECK(rd32(buf, dynOff + 20) == (3u << 5));
        CHECK(regs.aperture == 0u);
        CHECK(regs.aperture_writes.size() == 3u);
    }

    // 3. Capacity check + error aperture restoration.
    {
        FakeGpuRegs regs;
        uint8_t small[615] = {};
        size_t written = 123u;
        IOReturn rc = NativeAdrenoPwrupList::buildA7xxIfpc(
            FakeGpuRegs::read, FakeGpuRegs::write, &regs, small, sizeof small, &written);
        CHECK(rc == kIOReturnNoResources);
        CHECK(written == 0u);
        CHECK(regs.aperture == 0u);

        regs = FakeGpuRegs{};
        regs.aperture = 0u;
        regs.fail_read_reg = NativeAdrenoA7xxGrasNcModeCntl;
        regs.fail_when_aperture = NativeAdrenoA7xxPipeBr;
        uint8_t buf[616] = {};
        rc = NativeAdrenoPwrupList::buildA7xxIfpc(
            FakeGpuRegs::read, FakeGpuRegs::write, &regs, buf, sizeof buf, &written);
        CHECK(rc == kIOReturnIOError);
        CHECK(written == 0u);
        // Must restore CP_APERTURE_CNTL_HOST to 0 even when dynamic read fails!
        CHECK(regs.aperture == 0u);
        CHECK(regs.aperture_writes.size() == 2u);
        if (regs.aperture_writes.size() == 2u) {
            CHECK(regs.aperture_writes[0] == NativeAdrenoA7xxPipeBr);
            CHECK(regs.aperture_writes[1] == 0u);
        }
    }

    // 4. NativeAdrenoTimer GMU AO domain byte offset + rollover retry.
    {
        NativeAdrenoTimer::setGmuBaseDelta(0x68000u);
        CHECK(NativeAdrenoTimer::gmuLowOffset() == 0x16220u);
        CHECK(NativeAdrenoTimer::gmuHighOffset() == 0x16224u);

        FakeTimerIo io{};
        io.inject_rollover = true;
        NativeAdrenoTimer t;
        const NativeAdrenoTimeIo tio{&io, FakeTimerIo::read};
        CHECK(t.attach(&tio, NativeAdrenoTimeGmu) == kIOReturnSuccess);
        uint64_t ticks = 0;
        CHECK(t.read(&ticks) == kIOReturnSuccess);
        CHECK(io.last_addr0 == 0x16224u);
        CHECK(io.last_addr1 == 0x16220u);
        CHECK(ticks == ((uint64_t(2u) << 32) | 0x10u));
        CHECK(t.detach() == kIOReturnSuccess);
    }

    // 5. NativeAdrenoRing setRptrShadowOnly avoids GX MMIO RPTR reads and stallState doesn't poison.
    {
        RingStubIo sio{};
        static uint32_t ring_buf[2048];
        static uint32_t fence_buf[256];
        const NativeAdrenoRingIo rio{&sio, RingStubIo::wr, RingStubIo::rd, RingStubIo::bar, nullptr, nullptr};
        const NativeAdrenoRingCache rcache{&sio, RingStubIo::pub, RingStubIo::acq};
        NativeAdrenoRing ring;
        CHECK(ring.attach(&rio, &rcache, ring_buf, sizeof ring_buf, 0x100000u, fence_buf, sizeof fence_buf, 0x200000u) == kIOReturnSuccess);
        ring.setRptrShadowOnly(true);
        sio.mmio_reads = 0;

        uint32_t nop = 0;
        CHECK(AdrenoPM4Type7(0x10, 0, &nop) == AdrenoPM4Success);
        uint32_t fence = 0;
        CHECK(ring.submit(&nop, 1, &fence) == kIOReturnSuccess);
        CHECK(sio.mmio_reads == 0u);  // Zero GX MMIO reads on submit when rptr_shadow_only_!

        sio.fail_read = true;
        uint32_t stall[NativeAdrenoRingStallWords] = {};
        CHECK(ring.stallState(stall) == kIOReturnIOError);
        CHECK(!ring.poisoned());
    }

    // 6. MuyuGpuIfpc: irqEnterIfpc / irqExitIfpc / resetAhbFenceOnIfpcResume / ahbFenceClean / FaultIrqLatch.
    {
        struct FakeGmuOps {
            uint32_t keepalive = 0;
            uint32_t fenceCtrl = 0;
            uint32_t fenceStatus = 0;
            uint32_t fenceClr = 0;
            uint32_t pollsUntilClear = 0;
            uint32_t readCount = 0;
            uint32_t barriers = 0;
            uint32_t delayUs = 0;
            int failRead = 0;
            int failWrite = 0;
            std::vector<std::pair<uint32_t, uint32_t>> writes;

            static int rd(void *ctx, uint32_t dword, uint32_t *out) {
                auto *s = static_cast<FakeGmuOps *>(ctx);
                ++s->readCount;
                if (s->failRead) return -1;
                if (dword == muyu_gpu_ifpc::kGmuRegAoAhbFenceCtrl) {
                    if (s->pollsUntilClear > 0) {
                        --s->pollsUntilClear;
                        *out = 1u;
                    } else {
                        *out = s->fenceCtrl;
                    }
                    return 0;
                }
                if (dword == muyu_gpu_ifpc::kGmuRegAhbFenceStatus) {
                    *out = s->fenceStatus;
                    return 0;
                }
                *out = 0;
                return 0;
            }
            static int wr(void *ctx, uint32_t dword, uint32_t val) {
                auto *s = static_cast<FakeGmuOps *>(ctx);
                if (s->failWrite) return -1;
                s->writes.push_back({dword, val});
                if (dword == muyu_gpu_ifpc::kGmuRegKeepalive) s->keepalive = val;
                else if (dword == muyu_gpu_ifpc::kGmuRegAoAhbFenceCtrl) s->fenceCtrl = val;
                else if (dword == muyu_gpu_ifpc::kGmuRegAhbFenceStatusClr) s->fenceClr = val;
                return 0;
            }
            static void bar(void *ctx) { ++static_cast<FakeGmuOps *>(ctx)->barriers; }
            static void dly(void *ctx, uint32_t us) { static_cast<FakeGmuOps *>(ctx)->delayUs += us; }
        };

        const muyu_gpu_ifpc::Ops ops{FakeGmuOps::rd, FakeGmuOps::wr, FakeGmuOps::bar, FakeGmuOps::dly};

        // 6a. Immediate clear: keepalive=1 held, zero delays.
        FakeGmuOps g{};
        CHECK(muyu_gpu_ifpc::irqEnterIfpc(&ops, &g) == 0);
        CHECK(g.keepalive == 1u && g.readCount == 1u && g.delayUs == 0u && g.barriers == 1u);
        CHECK(muyu_gpu_ifpc::irqExitIfpc(&ops, &g) == 0);
        CHECK(g.keepalive == 0u && g.barriers == 2u);

        // 6b. Delayed clear after 5 polls.
        FakeGmuOps g2{};
        g2.pollsUntilClear = 5u;
        CHECK(muyu_gpu_ifpc::irqEnterIfpc(&ops, &g2) == 0);
        CHECK(g2.keepalive == 1u && g2.readCount == 6u && g2.delayUs == 5u);

        // 6c. Timeout must release keepalive=0!
        FakeGmuOps g3{};
        g3.fenceCtrl = 1u;
        CHECK(muyu_gpu_ifpc::irqEnterIfpc(&ops, &g3, 4u) == -3);
        CHECK(g3.keepalive == 0u && g3.readCount == 4u && g3.delayUs == 4u);

        // 6d. Read failure must release keepalive=0!
        FakeGmuOps g4{};
        g4.failRead = 1;
        CHECK(muyu_gpu_ifpc::irqEnterIfpc(&ops, &g4) == -2);
        CHECK(g4.keepalive == 0u);

        // 6e. Restart IFPC resume AHB fence clear sequence.
        FakeGmuOps g5{};
        g5.keepalive = 1u;
        g5.fenceCtrl = 3u;
        CHECK(muyu_gpu_ifpc::resetAhbFenceOnIfpcResume(&ops, &g5) == 0);
        CHECK(g5.keepalive == 0u && g5.fenceClr == 0x7u && g5.fenceCtrl == 0u);
        CHECK(g5.barriers == 1u && g5.delayUs == muyu_gpu_ifpc::kIfpcResumeDelayUs);

        // 6f. ahbFenceClean checks bits 0..1 and read failure.
        FakeGmuOps g6{};
        g6.fenceStatus = 0u;
        CHECK(muyu_gpu_ifpc::ahbFenceClean(&ops, &g6) == true);
        g6.fenceStatus = 1u;
        CHECK(muyu_gpu_ifpc::ahbFenceClean(&ops, &g6) == false);
        g6.fenceStatus = 2u;
        CHECK(muyu_gpu_ifpc::ahbFenceClean(&ops, &g6) == false);
        g6.failRead = 1;
        CHECK(muyu_gpu_ifpc::ahbFenceClean(&ops, &g6) == false);

        // 6g. FaultIrqLatch ignores CP_SW / CP_CACHE_FLUSH_TS and throttles on 4th fault.
        muyu_gpu_ifpc::FaultIrqLatch latch{};
        uint32_t newMask = 0u;
        CHECK(latch.record((1u << 8) | (1u << 20), &newMask) == false);
        CHECK(latch.count == 0u && newMask == 0u && !latch.masked);
        for (unsigned i = 1; i <= 3u; ++i) {
            CHECK(latch.record(1u << 9, &newMask) == true);
            CHECK(latch.count == i && newMask == 0u && !latch.masked);
        }
        CHECK(latch.record(1u << 23, &newMask) == true);
        CHECK(latch.count == 4u && latch.masked);
        CHECK(newMask == (muyu_gpu_ifpc::kRbbmInt0MaskDefault & ~muyu_gpu_ifpc::kFaultIrqMask));
        CHECK((newMask & (1u << 8)) != 0u);   // CP_SW preserved
        CHECK((newMask & (1u << 20)) != 0u);  // CP_CACHE_FLUSH_TS preserved
        CHECK((newMask & muyu_gpu_ifpc::kFaultIrqMask) == 0u);
    }

    // 7. GxReaderGuard + waitGxReadersIdle race-free protocol (including multi-threaded stress).
    {
        struct FakeOpsCtx {
            uint32_t keepalive = 0u;
            uint32_t fenceCtrl = 0u;
            uint32_t ahbFenceStatus = 0u;
            static int rd(void *c, uint32_t dword, uint32_t *out) {
                auto *s = static_cast<FakeOpsCtx *>(c);
                if (dword == muyu_gpu_ifpc::kGmuRegAoAhbFenceCtrl) { *out = s->fenceCtrl; return 0; }
                if (dword == muyu_gpu_ifpc::kGmuRegAhbFenceStatus) { *out = s->ahbFenceStatus; return 0; }
                return -1;
            }
            static int wr(void *c, uint32_t dword, uint32_t val) {
                auto *s = static_cast<FakeOpsCtx *>(c);
                if (dword == muyu_gpu_ifpc::kGmuRegKeepalive) { s->keepalive = val; return 0; }
                return -1;
            }
            static void bar(void *) {}
            static void dly(void *, uint32_t) {}
        } ctx;
        const muyu_gpu_ifpc::Ops ops{FakeOpsCtx::rd, FakeOpsCtx::wr, FakeOpsCtx::bar, FakeOpsCtx::dly};
        volatile uint32_t readers = 0u;
        volatile uint32_t ifpcActive = 0u;
        muyu_gpu_ifpc::KeepaliveRef kref{};

        // 7a. When ifpcActive=0, GxReaderGuard holds readers without touching GMU keepalive.
        {
            muyu_gpu_ifpc::GxReaderGuard g;
            CHECK(g.enter(&readers, &ifpcActive, &kref, &ops, &ctx));
            CHECK(!g.keepaliveHeld && ctx.keepalive == 0u && __atomic_load_n(&readers, __ATOMIC_ACQUIRE) == 1u);
            // waitGxReadersIdle must fail-closed (restore ifpcActive=0) if reader does not drain.
            CHECK(!muyu_gpu_ifpc::waitGxReadersIdle(&readers, &ifpcActive, FakeOpsCtx::dly, nullptr, 4u));
            CHECK(__atomic_load_n(&ifpcActive, __ATOMIC_ACQUIRE) == 0u);
        }
        CHECK(__atomic_load_n(&readers, __ATOMIC_ACQUIRE) == 0u);
        // Once drained, waitGxReadersIdle sets ifpcActive=1 and succeeds.
        CHECK(muyu_gpu_ifpc::waitGxReadersIdle(&readers, &ifpcActive, FakeOpsCtx::dly, nullptr, 4u));
        CHECK(__atomic_load_n(&ifpcActive, __ATOMIC_ACQUIRE) == 1u);

        // 7b. When ifpcActive=1, GxReaderGuard acquires & releases KeepaliveRef.
        {
            muyu_gpu_ifpc::GxReaderGuard g;
            CHECK(g.enter(&readers, &ifpcActive, &kref, &ops, &ctx));
            CHECK(g.keepaliveHeld && ctx.keepalive == 1u && kref.count() == 1u);
        }
        CHECK(ctx.keepalive == 0u && kref.count() == 0u && __atomic_load_n(&readers, __ATOMIC_ACQUIRE) == 0u);

        // 7c. Multi-threaded race test: writer never observes (gxCollapsed && readerWithoutKeepalive).
        volatile uint32_t gxCollapsed = 0u;
        volatile uint32_t races = 0u;
        ifpcActive = 0u;
        std::thread reader([&]() {
            for (int i = 0; i < 20000; ++i) {
                muyu_gpu_ifpc::GxReaderGuard g;
                if (g.enter(&readers, &ifpcActive, &kref, &ops, &ctx)) {
                    if (!g.keepaliveHeld && __atomic_load_n(&gxCollapsed, __ATOMIC_SEQ_CST)) {
                        __atomic_fetch_add(&races, 1u, __ATOMIC_RELAXED);
                    }
                    g.exit();
                }
            }
        });
        std::thread writer([&]() {
            for (int i = 0; i < 5000; ++i) {
                if (muyu_gpu_ifpc::waitGxReadersIdle(&readers, &ifpcActive, nullptr, nullptr, 100000u)) {
                    __atomic_store_n(&gxCollapsed, 1u, __ATOMIC_SEQ_CST);
                    __atomic_store_n(&gxCollapsed, 0u, __ATOMIC_SEQ_CST);
                    __atomic_store_n(&ifpcActive, 0u, __ATOMIC_RELEASE);
                }
            }
        });
        reader.join();
        writer.join();
        CHECK(__atomic_load_n(&races, __ATOMIC_ACQUIRE) == 0u);

        // 7d. Short lock-held collapse drain bound and irqFallbackCanTouchGx safety gate.
        CHECK(muyu_gpu_ifpc::kIfpcCollapseDrainUs == 200u);
        ctx.ahbFenceStatus = 0u;
        CHECK(muyu_gpu_ifpc::irqFallbackCanTouchGx(true, &ops, &ctx));
        CHECK(!muyu_gpu_ifpc::irqFallbackCanTouchGx(false, &ops, &ctx));
        ctx.ahbFenceStatus = 2u;
        CHECK(!muyu_gpu_ifpc::irqFallbackCanTouchGx(true, &ops, &ctx));
        ctx.ahbFenceStatus = 0u;
    }

    // 8. NativeAdrenoPreempt::trigger() + rearm() AHB fence poll and 32-word nudgePreemptYield().
    {
        struct PreemptHw {
            uint32_t gmu_fence_polls = 0;
            uint32_t gmu_fence_clear_at = 2;
            uint32_t gmu_keepalive = 0;
            uint32_t cntl = 0;
            std::vector<uint32_t> cntl_writes;
            uint32_t wptr = 0;
            uint32_t rptr = 0;
            uint32_t rbbm_status = 1;
            static int wr(void *c, uint32_t reg, uint32_t val) {
                auto *s = static_cast<PreemptHw *>(c);
                if (reg == 0x08a0u) { s->cntl = val; s->cntl_writes.push_back(val); }
                else if (reg == 0x0807u) { s->wptr = val; }
                return 0;
            }
            static int rd(void *c, uint32_t reg, uint32_t *out) {
                auto *s = static_cast<PreemptHw *>(c);
                if (reg == 0x08a0u) *out = s->cntl;
                else if (reg == 0x0210u) *out = s->rbbm_status;
                else if (reg == 0x0806u) *out = s->rptr;
                else if (reg == 0x0807u) *out = s->wptr;
                else *out = 0;
                return 0;
            }
            static int bar(void *) { return 0; }
            static int gmuWr(void *c, uint32_t dword, uint32_t val) {
                auto *s = static_cast<PreemptHw *>(c);
                if (dword == 0x1f8c4u) s->gmu_keepalive = val;
                return 0;
            }
            static int gmuRd(void *c, uint32_t dword, uint32_t *out) {
                auto *s = static_cast<PreemptHw *>(c);
                if (dword == 0x23b10u) {
                    *out = (++s->gmu_fence_polls >= s->gmu_fence_clear_at) ? 0u : 1u;
                    return 0;
                }
                return -1;
            }
            static int pub(void *, const volatile uint32_t *, size_t) { return 0; }
            static int acq(void *, volatile uint32_t *, size_t) { return 0; }
        } phw;
        uint8_t rec0[64] = {}, rec1[64] = {}, smmu0[64] = {}, smmu1[64] = {};
        NativeAdrenoPreemptRings pr{};
        pr.record[0] = 0x10000000ull; pr.record[1] = 0x10418000ull;
        pr.smmu_info[0] = 0x20000000ull; pr.smmu_info[1] = 0x20001000ull;
        pr.record_cpu[0] = rec0; pr.record_cpu[1] = rec1;
        pr.smmu_cpu[0] = smmu0; pr.smmu_cpu[1] = smmu1;
        NativeAdrenoPreemptIo pio{&phw, PreemptHw::wr, PreemptHw::rd, PreemptHw::bar, &phw, PreemptHw::gmuWr, PreemptHw::gmuRd};
        NativeAdrenoPreempt preempt;
        CHECK(preempt.attach(&pio, pr, 0, nullptr, nullptr) == kIOReturnSuccess);
        // Trigger polls GMU_AO_AHB_FENCE_CTRL until 0 on attempt 2.
        CHECK(preempt.trigger(1, true));
        CHECK(phw.gmu_fence_polls == 2u && phw.gmu_keepalive == 1u && preempt.next() == 1u);
        // Rearm clears STOP (0) before writing rising-edge cntl (0x101).
        phw.cntl_writes.clear();
        phw.gmu_fence_polls = 0u;
        CHECK(preempt.rearm(0x101u));
        CHECK(phw.gmu_fence_polls == 2u);
        CHECK(phw.cntl_writes.size() == 2u && phw.cntl_writes[0] == 0u && phw.cntl_writes[1] == 0x101u);

        // Stuck AHB fence rejects trigger cleanly and releases keepalive.
        phw.cntl = 0u;
        CHECK(preempt.complete());
        phw.gmu_fence_clear_at = 9999u;
        phw.gmu_fence_polls = 0u;
        CHECK(!preempt.trigger(0, true));
        CHECK(phw.gmu_keepalive == 0u && !preempt.inFlight());
        CHECK(preempt.detach() == kIOReturnSuccess);

        // 32-word bracketed nudgePreemptYield() advances WPTR by exactly 32 dwords.
        alignas(4096) uint32_t ringBuf[2048] = {};
        alignas(4096) uint32_t fenceBuf[1024] = {};
        NativeAdrenoRingIo rio{&phw, PreemptHw::wr, PreemptHw::rd, PreemptHw::bar, nullptr, nullptr};
        NativeAdrenoRingCache rcache{&phw, PreemptHw::pub, PreemptHw::acq};
        NativeAdrenoRing ring;
        CHECK(ring.attach(&rio, &rcache, ringBuf, sizeof ringBuf, 0x200000ull, fenceBuf, sizeof fenceBuf, 0x300000ull) == kIOReturnSuccess);
        CHECK(ring.setPreempt(0x10000000ull, 0x20000000ull, 0x300008ull) == kIOReturnSuccess);
        phw.wptr = 0u; phw.rptr = 0u;
        CHECK(ring.nudgePreemptYield(0u) == kIOReturnSuccess);
        CHECK(phw.wptr == 32u && ring.writePointer() == 32u);
        CHECK(ring.detach() == kIOReturnSuccess);
    }

    // 7b. UniXNU/Adreno740 PR #43 (7bc4d61): emitPrologue() disables IFPC (CP_SET_MARKER 0x101)
    //     at the VERY BEGINNING of the prologue (after selecting BOTH threads) BEFORE context
    //     reset, SMMU table switch, cache flush, and WFI — never at the end of the prologue.
    {
        auto opOf = [](uint32_t hdr) -> uint32_t {
            return (hdr >> 28) == 7u ? ((hdr >> 16) & 0x7fu) : 0xffu;
        };
        RingStubIo stub{};
        alignas(4096) uint32_t ringBuf[2048] = {};
        alignas(4096) uint32_t fenceBuf[1024] = {};
        NativeAdrenoRingIo rio{&stub, RingStubIo::wr, RingStubIo::rd, RingStubIo::bar, nullptr, nullptr};
        NativeAdrenoRingCache rcache{&stub, RingStubIo::pub, RingStubIo::acq};
        NativeAdrenoRing ring;
        CHECK(ring.attach(&rio, &rcache, ringBuf, sizeof ringBuf, 0x200000ull, fenceBuf, sizeof fenceBuf, 0x300000ull) == kIOReturnSuccess);
        const uint32_t userWords[2] = {0x70100000u, 0x12345678u};
        uint32_t fence1 = 0u;
        CHECK(ring.submitFramed(userWords, 2u, &fence1) == kIOReturnSuccess && fence1 == 1u);
        // Opening prologue packets: CP_THREAD_CONTROL(BOTH=3), CP_SET_MARKER(0x101), CP_THREAD_CONTROL(SYNC|BR).
        CHECK(opOf(ringBuf[0]) == 0x17u && ringBuf[1] == 3u);
        CHECK(opOf(ringBuf[2]) == 0x65u && ringBuf[3] == 0x101u);
        CHECK(opOf(ringBuf[4]) == 0x17u && ringBuf[5] == 0x80000001u);
        // Cache flush/invalidate + WFI + CP_THREAD_CONTROL(BOTH=3) immediately precede user words at index 13.
        CHECK(opOf(ringBuf[11]) == 0x17u && ringBuf[12] == 3u);
        CHECK(ringBuf[13] == userWords[0] && ringBuf[14] == userWords[1]);

        // With context reset + SMMU table switch, CP_SET_MARKER(0x101) STILL precedes reset/table packets!
        const uint32_t start2 = ring.writePointer();
        ring.useContext(2u);
        ring.useTable(0x12340000ull | (2ull << 48));
        uint32_t fence2 = 0u;
        CHECK(ring.submitFramed(userWords, 2u, &fence2) == kIOReturnSuccess && fence2 == 2u);
        CHECK(opOf(ringBuf[start2 + 0]) == 0x17u && ringBuf[start2 + 1] == 3u);
        CHECK(opOf(ringBuf[start2 + 2]) == 0x65u && ringBuf[start2 + 3] == 0x101u);
        CHECK(opOf(ringBuf[start2 + 4]) == 0x17u && ringBuf[start2 + 5] == 0x80000001u);
        CHECK(opOf(ringBuf[start2 + 6]) == 0x14u); // CP_WAIT_TIMESTAMP (start of reset sequence)
        // Verify CP_SET_MARKER(0x101) occurs exactly once in the prologue (not duplicated before userWords).
        unsigned marker101Count = 0u;
        for (uint32_t i = start2; i < start2 + 46u; ++i) {
            if (opOf(ringBuf[i]) == 0x65u && ringBuf[i + 1] == 0x101u) ++marker101Count;
        }
        CHECK(marker101Count == 1u);
        fenceBuf[1] = fence2;  // retire outstanding fences before detach
        NativeAdrenoRingClock clk{nullptr, [](void *) -> uint64_t { return 0ull; }, [](void *) -> int { return 0; }};
        uint32_t retiredFence = 0u;
        CHECK(ring.wait(fence2, &clk, 1000u, &retiredFence) == NativeAdrenoRingFenceComplete && retiredFence == fence2);
        CHECK(ring.detach() == kIOReturnSuccess);
    }

    // 8. Opt-in inter-frame IFPC (`muyu-gpu-ifpc-interframe`, default 0) and FaultIrqLatch reset.
    {
        CHECK(muyu_gpu_ifpc::shouldHoldOobPerf(false, false) == false);
        CHECK(muyu_gpu_ifpc::shouldHoldOobPerf(true, false) == true);   // default: hold OOB_PERF
        CHECK(muyu_gpu_ifpc::shouldHoldOobPerf(true, true) == false);   // opt-in interframe: decouple OOB_PERF

        muyu_gpu_ifpc::FaultIrqLatch latch{};
        uint32_t newMask = 0u;
        for (unsigned i = 0; i < 4u; ++i)
            CHECK(latch.record(1u << 9, &newMask) == true);
        CHECK(latch.masked && latch.count == 4u);
        latch = {};  // gpuRestart() reset
        CHECK(!latch.masked && latch.count == 0u && latch.seenMask == 0u && latch.lastStatus == 0u);
        CHECK(latch.record(1u << 9, &newMask) == true);
        CHECK(latch.count == 1u && !latch.masked && newMask == 0u);
    }

    // 9. B16: NativeAdrenoPreempt openEvent()/closeEvent() gated behind native_adreno_diag.
    {
        struct DiagIo {
            uint32_t cntl = 1u;
            unsigned diag_reads = 0;
            static int wr(void *c, uint32_t reg, uint32_t v) {
                if (reg == 0x08a0u) static_cast<DiagIo *>(c)->cntl = v;
                return 0;
            }
            static int rd(void *c, uint32_t reg, uint32_t *v) {
                auto *s = static_cast<DiagIo *>(c);
                if (reg == 0x0210u || reg == 0x0201u || reg == 0x0821u || reg == 0x0806u || reg == 0x0807u)
                    ++s->diag_reads;
                *v = (reg == 0x08a0u) ? s->cntl : 0u;
                return 0;
            }
            static int bar(void *) { return 0; }
        } dio{};
        uint8_t rec0[64] = {}, rec1[64] = {}, smmu0[64] = {}, smmu1[64] = {};
        NativeAdrenoPreemptIo pio{&dio, DiagIo::wr, DiagIo::rd, DiagIo::bar, nullptr, nullptr, nullptr};
        NativeAdrenoPreemptRings prings{{0x10000000ull, 0x10600000ull}, {0x20000000ull, 0x20001000ull},
                                        {rec0, rec1}, {smmu0, smmu1}};
        NativeAdrenoPreempt preempt;
        CHECK(preempt.attach(&pio, prings, 0u, nullptr, nullptr) == kIOReturnSuccess);

        // native_adreno_diag == 0: trigger + complete skips switch log & all diag GX MMIO reads!
        __atomic_store_n(&native_adreno_diag, 0u, __ATOMIC_RELEASE);
        const uint32_t swBefore = native_adreno_switch_count;
        CHECK(preempt.trigger(1u, true));
        dio.cntl = 0u;
        CHECK(preempt.complete());
        CHECK(native_adreno_switch_count == swBefore);
        CHECK(dio.diag_reads == 0u);

        // noteTimeout() still increments stats_.faulted when native_adreno_diag == 0!
        CHECK(preempt.trigger(0u, true));
        const uint32_t fBefore = preempt.stats().faulted;
        preempt.noteTimeout(nullptr);
        CHECK(preempt.stats().faulted == fBefore + 1u);
        dio.cntl = 0u;
        CHECK(preempt.complete());

        // native_adreno_diag == 1: records switch log row & reads diag registers.
        __atomic_store_n(&native_adreno_diag, 1u, __ATOMIC_RELEASE);
        CHECK(preempt.trigger(1u, true));
        dio.cntl = 0u;
        CHECK(preempt.complete());
        CHECK(native_adreno_switch_count == swBefore + 1u);
        CHECK(dio.diag_reads > 0u);
        CHECK(preempt.detach() == kIOReturnSuccess);
    }

    if (gFails) {
        std::fprintf(stderr, "TOTAL FAILURES: %d\n", gFails);
        return 1;
    }
    std::printf("muyu_ifpc_pwrup_host: ALL PASSED\n");
    return 0;
}
