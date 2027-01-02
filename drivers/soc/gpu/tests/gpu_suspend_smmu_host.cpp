// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave Z46 host unit tests (ASan/UBSan) for Turnip post-CX-collapse SMMU CB0 reattach
// (Z43b err=15 / fs=10 root cause) and Turnip IFPC power_gate resume reset.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ArmSmmu4KContext.h"
#include "ArmSmmu4KProgram.h"
#include "ArmSmmu4KStreams.h"
#include "MuyuGpuTurnipBridge.h"

namespace {

struct FakeSmmu {
    static constexpr size_t kSize = 0x40000u;
    uint32_t regs[kSize / 4u]{};

    void init(bool exids) {
        memset(regs, 0, sizeof regs);
        // ID0: SMS (bit 27), NUMSIDB=15 (bits 12:9), EXIDS (bit 8), NUMSMRG=16 (bits 7:0), S1TS (bit 30).
        uint32_t id0 = (1u << 30) | (1u << 27) | (15u << 9) | 16u;
        if (exids) id0 |= (1u << 8);
        regs[0x20u / 4u] = id0;
        // ID1: 4 KiB pages (bit 31=0), NUMPAGENDXB=3 (16 pages -> GR1=0x1000, CB0=0x10000), NUMCB=8.
        regs[0x24u / 4u] = (3u << 28) | 8u;
        // ID2: PTFSV8_4KB (bit 12), UBS=2 (40-bit VA, bits 11:8), OAS=2 (40-bit PA, bits 7:4), IAS=2 (bits 3:0).
        regs[0x28u / 4u] = (1u << 12) | (2u << 8) | (2u << 4) | 2u;
        // Global sCR0 policy: 0x002f0406 (+ bit 3 if EXIDS).
        regs[0x00u / 4u] = 0x002f0406u | (exids ? 8u : 0u);
        // Pre-fault SMR/S2CR slots (boot state: S2CR = FAULT).
        for (unsigned i = 0; i < 16u; ++i) {
            regs[(0xc00u + 4u * i) / 4u] = (2u << 16);
        }
    }

    void simulateCxCollapse() {
        // CX collapse wipes global sCR0, latches sGFSR, wipes CB0 and SMR/S2CR to reset values (0).
        regs[0x00u / 4u] = 0x00000001u;  // CLIENTPD=1 (reset default)
        regs[0x48u / 4u] = 0x00000002u;  // latched global fault
        regs[0x800u / 4u] = 0u;
        regs[0xc00u / 4u] = 0u;
        const size_t cb0 = 0x10000u;
        regs[cb0 / 4u] = 0u;
        regs[(cb0 + 0x10u) / 4u] = 0u;
        regs[(cb0 + 0x20u) / 4u] = 0u;
        regs[(cb0 + 0x24u) / 4u] = 0u;
        regs[(cb0 + 0x30u) / 4u] = 0u;
        regs[(cb0 + 0x38u) / 4u] = 0u;
        regs[(cb0 + 0x3cu) / 4u] = 0u;
        regs[(0x1000u + 0u) / 4u] = 0u;
        regs[(0x1800u + 0u) / 4u] = 0u;
    }

    static int rd32(void *c, size_t at, uint32_t *out) {
        auto *s = static_cast<FakeSmmu *>(c);
        if (at + 4u > kSize || (at & 3u)) return 1;
        *out = s->regs[at / 4u];
        return 0;
    }
    static int wr32(void *c, size_t at, uint32_t val) {
        auto *s = static_cast<FakeSmmu *>(c);
        if (at + 4u > kSize || (at & 3u)) return 1;
        if (at == 0x48u || (at >= 0x10000u && ((at & 0xfffu) == 0x58u))) {
            s->regs[at / 4u] &= ~val;  // W1C sGFSR / CB_FSR
            return 0;
        }
        s->regs[at / 4u] = val;
        return 0;
    }
    static int rd64(void *c, size_t at, uint64_t *out) {
        auto *s = static_cast<FakeSmmu *>(c);
        if (at + 8u > kSize || (at & 7u)) return 1;
        *out = uint64_t(s->regs[at / 4u]) | (uint64_t(s->regs[at / 4u + 1u]) << 32);
        return 0;
    }
    static int wr64(void *c, size_t at, uint64_t val) {
        auto *s = static_cast<FakeSmmu *>(c);
        if (at + 8u > kSize || (at & 7u)) return 1;
        s->regs[at / 4u] = uint32_t(val);
        s->regs[at / 4u + 1u] = uint32_t(val >> 32);
        return 0;
    }
    static int barrier(void *) { return 0; }

    ArmSmmu4KIo io() {
        return ArmSmmu4KIo{this, kSize, rd32, rd64, wr32, wr64, barrier};
    }
};

// Mirrors MuyuGpuTurnipBridge.cpp::muyu_gpu_turnip_reprogram_smmu_after_collapse()
static IOReturn runTurnipSmmuReprogram(const ArmSmmu4KIo &io, unsigned bank,
                                       const ArmSmmu4KContextConfig &cb_cfg,
                                       ArmSmmu4KProgramResult &cb_prog,
                                       ArmSmmu4KStreamState &stream_state,
                                       const ArmSmmu4KStream &stream0,
                                       ArmSmmu4KStreamResult &stream_res,
                                       bool resetStreamState) {
    ArmSmmu4KProgramResult obsProg{};
    ArmSmmu4KStreamResult obsStr{};
    if (ArmSmmu4KObserveOwnedContext(&io, bank, &cb_cfg, &obsProg) == ArmSmmu4KSuccess &&
        ArmSmmu4KObserveOwnedStreams(&io, &stream_state, &cb_cfg, &obsStr) == ArmSmmu4KSuccess) {
        return kIOReturnSuccess;
    }

    const ArmSmmu4KStreamState saved_stream = stream_state;
    const uint64_t saved_cb_off = cb_prog.context_offset;

    constexpr uint32_t kScr0PolicyMask = 0x407u;
    constexpr uint32_t kScr0PolicyValue = 0x406u;
    constexpr uint32_t kScr0ExidsBit = 8u;
    constexpr uint32_t kId0ExidsBit = 1u << 8;
    uint32_t id0 = 0, scr0 = 0, gfsr = 0;
    if (io.read32(io.cookie, 0x20u, &id0) ||
        io.read32(io.cookie, 0x0u, &scr0) ||
        io.read32(io.cookie, 0x48u, &gfsr))
        return kIOReturnIOError;
    const bool exids_now = (id0 & kId0ExidsBit) != 0u;
    const bool scr0_ok = ((scr0 & kScr0PolicyMask) == kScr0PolicyValue) &&
                         (((scr0 & kScr0ExidsBit) != 0u) == exids_now);
    if (!scr0_ok && saved_stream.scr0) {
        (void)io.write32(io.cookie, 0x0u, saved_stream.scr0);
        (void)io.barrier(io.cookie);
    }
    if (gfsr) {
        (void)io.write32(io.cookie, 0x48u, gfsr);
        (void)io.barrier(io.cookie);
    }
    constexpr uint32_t kS2crFault = UINT32_C(2) << 16;
    (void)io.write32(io.cookie, 0xc00u + 4u * stream0.slot, kS2crFault);
    (void)io.barrier(io.cookie);

    if (saved_cb_off) {
        (void)io.write32(io.cookie, size_t(saved_cb_off), 0u);
        (void)io.barrier(io.cookie);
    }

    const ArmSmmu4KStatus pst = ArmSmmu4KProgramDisabledContext(&io, bank, &cb_cfg, 1000u, &cb_prog);
    if (pst != ArmSmmu4KSuccess)
        return kIOReturnIOError;
    if (resetStreamState)
        stream_state = {};
    const ArmSmmu4KStatus ast = ArmSmmu4KAttachStreams(&io, &stream_state, &stream0, 1u, bank, &cb_cfg, &stream_res);
    if (ast != ArmSmmu4KSuccess) {
        stream_state = saved_stream;
        return kIOReturnIOError;
    }
    return kIOReturnSuccess;
}

static void testTurnipSmmuCollapseReattach(bool exids) {
    FakeSmmu smmu;
    smmu.init(exids);
    const ArmSmmu4KIo io = smmu.io();

    const uint64_t root_phys = 0x88000000ull;
    ArmSmmu4KConfig lower_cfg{39u, 40u, root_phys, 1u};
    ArmSmmu4KResult lower_res{root_phys, UINT64_C(0x0000ff44), 1u, 0u, 1u, 0u};
    ArmSmmu4KContextConfig cb_cfg{};
    cb_cfg.lower = &lower_cfg;
    cb_cfg.lower_tables = &lower_res;
    cb_cfg.asid = 2u;
    cb_cfg.coherent_walk = 1u;
    cb_cfg.stall_on_fault = 0u;
    cb_cfg.continue_after_fault = 1u;

    ArmSmmu4KProgramResult cb_prog{};
    ArmSmmu4KStreamState stream_state{};
    ArmSmmu4KStreamResult stream_res{};
    ArmSmmu4KStream stream0{0u, 0u};

    // Initial boot attach succeeds.
    assert(ArmSmmu4KProgramDisabledContext(&io, 0u, &cb_cfg, 1000u, &cb_prog) == ArmSmmu4KSuccess);
    assert(ArmSmmu4KAttachStreams(&io, &stream_state, &stream0, 1u, 0u, &cb_cfg, &stream_res) == ArmSmmu4KSuccess);
    assert(stream_state.attempted == 1u && stream_state.attached == 1u);

    // 1. Reproduce Z43b bug: after CX collapse, omitting `stream_state = {}` ALWAYS fails with ArmSmmu4KBusy!
    smmu.simulateCxCollapse();
    assert(runTurnipSmmuReprogram(io, 0u, cb_cfg, cb_prog, stream_state, stream0, stream_res, /*resetStreamState=*/false) == kIOReturnIOError);
    assert(stream_state.scr0 == (0x002f0406u | (exids ? 8u : 0u)));  // saved_stream preserved on error!

    // 2. With Z46 fix (`stream_state = {}`), 3 consecutive CX collapse -> resume cycles all succeed!
    for (int cycle = 0; cycle < 3; ++cycle) {
        smmu.simulateCxCollapse();
        assert(runTurnipSmmuReprogram(io, 0u, cb_cfg, cb_prog, stream_state, stream0, stream_res, /*resetStreamState=*/true) == kIOReturnSuccess);
        assert(stream_state.attempted == 1u && stream_state.attached == 1u && stream_state.poisoned == 0u);
        ArmSmmu4KProgramResult obsP{};
        ArmSmmu4KStreamResult obsS{};
        assert(ArmSmmu4KObserveOwnedContext(&io, 0u, &cb_cfg, &obsP) == ArmSmmu4KSuccess);
        assert(ArmSmmu4KObserveOwnedStreams(&io, &stream_state, &cb_cfg, &obsS) == ArmSmmu4KSuccess);
        // No-op fast path when CX did NOT collapse.
        assert(runTurnipSmmuReprogram(io, 0u, cb_cfg, cb_prog, stream_state, stream0, stream_res, /*resetStreamState=*/true) == kIOReturnSuccess);
    }
    printf("PASS: Turnip SMMU CB0 post-CX-collapse reattach (EXIDS=%u): Z43b ArmSmmu4KBusy repro + 3x fixed cycles\n",
           exids ? 1u : 0u);
}

static void testTurnipPowerGateResumeIfpcReset() {
    uint32_t holdCalls = 0u;
    auto holdGx = [](void *c) { ++(*static_cast<uint32_t *>(c)); };

    // Case 1: IFPC enabled -> power_gate resets to GxCollapsed before setSuspended(false) so
    //         first post-resume acquire() invokes hold_gx().
    MuyuGpuTurnipPowerGate gateIfpc;
    gateIfpc.init(/*ifpc_enabled=*/true);
    assert(gateIfpc.acquire(false, true, holdGx, &holdCalls) == kIOReturnSuccess);
    gateIfpc.release();
    assert(holdCalls == 1u && gateIfpc.gxState() == MuyuGpuTurnipPowerGate::GxUp);

    // Suspend & resume (mirroring muyu_gpu_turnip_pm_set_paused):
    gateIfpc.setSuspended(true);
    gateIfpc.setGxStateForTest(MuyuGpuTurnipPowerGate::GxCollapsed);
    gateIfpc.setSuspended(false);
    assert(gateIfpc.acquire(false, true, holdGx, &holdCalls) == kIOReturnSuccess);
    gateIfpc.release();
    assert(holdCalls == 2u && gateIfpc.gxState() == MuyuGpuTurnipPowerGate::GxUp);

    // Case 2: IFPC disabled (Turnip default) -> power_gate stays GxUp; zero hold_gx() calls!
    uint32_t nonIfpcCalls = 0u;
    MuyuGpuTurnipPowerGate gateNoIfpc;
    gateNoIfpc.init(/*ifpc_enabled=*/false);
    gateNoIfpc.setSuspended(true);
    gateNoIfpc.setSuspended(false);
    assert(gateNoIfpc.gxState() == MuyuGpuTurnipPowerGate::GxUp);
    assert(gateNoIfpc.acquire(false, false, holdGx, &nonIfpcCalls) == kIOReturnSuccess);
    gateNoIfpc.release();
    assert(nonIfpcCalls == 0u);
    puts("PASS: Turnip power_gate resume IFPC reset wakes GX; !IFPC stays lock-free GxUp");
}

}  // namespace

int main() {
    testTurnipSmmuCollapseReattach(false);
    testTurnipSmmuCollapseReattach(true);
    testTurnipPowerGateResumeIfpcReset();
    puts("ALL gpu_suspend_smmu_host tests passed");
    return 0;
}
