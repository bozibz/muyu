// SPDX-License-Identifier: MIT
// Host unit tests (ASan + UBSan) for NativeAdrenoSmmuContext::reprogramAfterCollapse()
// and NativeAdrenoGmuContext::reprogramAfterCollapse().
#include "NativeAdrenoGmuContext.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoSmmuContext.h"
#include "ArmSmmu4KMmio.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>

#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" {
task_t kernel_task = nullptr;
uint64_t gPhysBase = UINT64_C(0x80000000);
uint64_t gPhysSize = UINT64_C(0x400000000);
uint64_t vm_outside_first_phys = 0;
uint64_t vm_outside_last_phys = 0;
extern volatile uint32_t native_adreno_walk_coherent[3];
void IOLog(const char *, ...) {}
int PE_parse_boot_argn(const char *, void *, int) { return 0; }
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abstime) { if (abstime) *abstime = ns; }
void proc_selfname(char *buf, int size) { if (buf && size > 0) buf[0] = 0; }
int native_pmap_user_mappings(uint64_t, uint64_t) { return 0; }
NativeAdrenoGpuContext *NativeAdrenoGpuContextObject() { return nullptr; }
ArmSmmu4KStatus ArmSmmu4KBindMmio(ArmSmmu4KMmio *, ArmSmmu4KIo *out) {
    if (out) *out = {};
    return ArmSmmu4KUnsupported;
}
}
IOReturn NativeAdrenoGpuContext::endFault(uint32_t out[4]) {
    if (out) out[0] = out[1] = out[2] = out[3] = 0u;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *s) {
    if (s) {
        *s = {};
        s->kernel_page_bytes = 4096u;
        s->kernel_map_page_bytes = 4096u;
    }
    return kIOReturnSuccess;
}
bool NativeAdrenoPagesUncached(const NativeAdrenoPhysicalSpan *, size_t) { return true; }
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *, size_t, bool) { return kIOReturnSuccess; }
bool NativeAdrenoQueryPageCacheAttr(uint64_t, unsigned int *out) { if (out) *out = 0u; return true; }
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t, size_t, NativeAdrenoCacheOperation) { return kIOReturnSuccess; }
IOReturn NativeAdrenoMaintainPhysicalSpans(const NativeAdrenoPhysicalSpan *, size_t, size_t, size_t, NativeAdrenoCacheOperation) {
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *, size_t, uint32_t *out) {
    if (out) *out = 0u;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoRestoreDefaultCacheMode(const NativeAdrenoPhysicalSpan *, size_t) { return kIOReturnSuccess; }

namespace {

static uint64_t gNextPa = UINT64_C(0x100000000);
static std::vector<void *> gAllocPtrs;

class FakeBufDesc final : public IOBufferMemoryDescriptor {
    size_t len_;
    uint64_t pa_;
    void *buf_;
public:
    FakeBufDesc(size_t len, uint64_t pa) : len_(len), pa_(pa), buf_(nullptr) {
        const size_t align = 4096u;
        const int rc = ::posix_memalign(&buf_, align, len);
        assert(rc == 0 && buf_ != nullptr);
        std::memset(buf_, 0, len);
        gAllocPtrs.push_back(buf_);
    }
    ~FakeBufDesc() override { ::free(buf_); }
    IOReturn prepare() override { return kIOReturnSuccess; }
    IOReturn complete() override { return kIOReturnSuccess; }
    void release() override { delete this; }
    size_t getLength() const override { return len_; }
    void *getBytesNoCopy() const override { return buf_; }
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits) override {
        if (offset >= len_) return 0;
        if (length) *length = len_ - offset;
        return pa_ + offset;
    }
};

}  // namespace

IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(uint64_t, size_t, IOOptionBits, task_t) { return nullptr; }
IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithOptions(task_t, IOOptionBits, size_t, size_t) { return nullptr; }
IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithPhysicalMask(task_t, IOOptionBits, size_t capacity, uint64_t mask) {
    const uint64_t align = (~mask & (mask - 1u)) + 1u;
    const uint64_t step = (align > 4096u) ? align : 4096u;
    const uint64_t aligned = (gNextPa + step - 1u) & ~(step - 1u);
    const uint64_t cap = (capacity + 4095u) & ~size_t(4095u);
    gNextPa = aligned + ((cap + step - 1u) & ~(step - 1u));
    return new FakeBufDesc(capacity, aligned);
}

size_t NativeAdrenoCpuPageBytes() { return 4096; }
void NativeAdrenoNotePhase(unsigned, size_t) {}
IOReturn NativeAdrenoMaintainOwnedPages(void *, size_t, NativeAdrenoCacheOperation) { return kIOReturnSuccess; }

namespace {

// Minimal 4 KiB-page SMMUv2 register model matching SM8635 layout:
// 16 global pages (64 KiB) + 16 context banks (64 KiB) = 128 KiB window.
// ID0: SMS (bit 27), S1TS (bit 30), NUMSMRG=16, SID size 15 bits (0xf << 9).
// ID1: NUMPAGENDXB=3 (16 global pages), NUMCB=16.
// ID2: PTFS_4K (bit 12), OAS=2 (40-bit), UBS=2 (40-bit).
struct FakeSmmu {
    static constexpr size_t kWindowBytes = 0x40000;
    static constexpr size_t kPage = 0x1000;
    static constexpr size_t kGlobalPages = 16;
    static constexpr uint32_t kId0Base = (1u << 30) | (1u << 27) | (0xfu << 9) | 16u;
    static constexpr uint32_t kId1 = (3u << 28) | 16u;
    static constexpr uint32_t kId2 = (1u << 12) | (2u << 4) | 2u;
    static constexpr uint32_t kScr0Good = 0x002f0406u;
    static constexpr uint32_t kS2crFault = UINT32_C(2) << 16;

    std::vector<uint8_t> regs;
    uint32_t writes = 0;
    bool scr0ReadOnly = false;
    bool exids = false;
    size_t failReadOff = SIZE_MAX;

    explicit FakeSmmu(bool useExids = false) : regs(kWindowBytes, 0), exids(useExids) {
        const uint32_t id0 = exids ? (kId0Base | (1u << 8)) : kId0Base;
        const uint32_t scr0 = exids ? (kScr0Good | 8u) : kScr0Good;
        put32(0x00, scr0);
        put32(0x20, id0);
        put32(0x24, kId1);
        put32(0x28, kId2);
        put32(0x48, 0u);
        for (unsigned slot = 0; slot < 16u; ++slot) {
            put32(0xc00u + 4u * slot, kS2crFault);
        }
    }

    uint32_t get32(size_t off) const {
        uint32_t v = 0;
        std::memcpy(&v, regs.data() + off, 4);
        return v;
    }
    uint64_t get64(size_t off) const {
        uint64_t v = 0;
        std::memcpy(&v, regs.data() + off, 8);
        return v;
    }
    void put32(size_t off, uint32_t v) { std::memcpy(regs.data() + off, &v, 4); }
    void put64(size_t off, uint64_t v) { std::memcpy(regs.data() + off, &v, 8); }
    size_t cbOff(unsigned bank) const { return (kGlobalPages + bank) * kPage; }

    void simulateFullCxCollapse(unsigned bank, unsigned slot, uint32_t scr0Reset = 0x002f0407u, uint32_t gfsr = 0x101u) {
        put32(0x00, scr0Reset);
        put32(0x48, gfsr);
        // Zero stream slot (SMR=0 invalid, S2CR=0 reset value — NOT FAULT!).
        put32(0x800u + 4u * slot, 0u);
        put32(0xc00u + 4u * slot, 0u);
        // Wipe entire context bank and GR1 CBAR/CBA2R.
        put32(kPage + 4u * bank, 0u);
        put32(kPage + 0x800u + 4u * bank, 0u);
        std::memset(regs.data() + cbOff(bank), 0, kPage);
    }

    ArmSmmu4KIo io() {
        return ArmSmmu4KIo{this, kWindowBytes, sRead32, sRead64, sWrite32, sWrite64, sBarrier};
    }

    static int sRead32(void *c, size_t off, uint32_t *out) {
        auto *s = static_cast<FakeSmmu *>(c);
        if (off + 4 > s->regs.size() || off == s->failReadOff) return 1;
        *out = s->get32(off);
        return 0;
    }
    static int sRead64(void *c, size_t off, uint64_t *out) {
        auto *s = static_cast<FakeSmmu *>(c);
        if (off + 8 > s->regs.size()) return 1;
        *out = s->get64(off);
        return 0;
    }
    static int sWrite32(void *c, size_t off, uint32_t val) {
        auto *s = static_cast<FakeSmmu *>(c);
        if (off + 4 > s->regs.size() || off == s->failReadOff) return 1;
        ++s->writes;
        if (off == 0x00 && s->scr0ReadOnly) return 0;  // silently dropped (hypervisor-locked)
        if (off == 0x48) {
            // sGFSR is W1C.
            s->put32(off, s->get32(off) & ~val);
            return 0;
        }
        const size_t cbRel = off & (kPage - 1u);
        if (off >= kGlobalPages * kPage && cbRel == 0x58u) {
            // CB_FSR is W1C.
            s->put32(off, s->get32(off) & ~val);
            return 0;
        }
        if (off >= kGlobalPages * kPage && cbRel == 0x7f0u) {
            // TLBSYNC completes immediately (TLBSTATUS = 0).
            s->put32((off & ~(kPage - 1u)) + 0x7f4u, 0u);
            return 0;
        }
        s->put32(off, val);
        return 0;
    }
    static int sWrite64(void *c, size_t off, uint64_t val) {
        auto *s = static_cast<FakeSmmu *>(c);
        if (off + 8 > s->regs.size()) return 1;
        ++s->writes;
        s->put64(off, val);
        return 0;
    }
    static int sBarrier(void *) { return 0; }
};

static void testSmmuContextCollapseRestore() {
    FakeSmmu smmu(false);
    ArmSmmu4KIo io = smmu.io();
    NativeAdrenoTablePages tables;
    NativeAdrenoSmmuContext ctx;
    const unsigned bank = 1u, asid = 1u, slot = 2u;
    const uint16_t sid = 5u;
    assert(ctx.prepare(&tables, 0, 0, GmuApertureBytes, GmuApertureBytes / 4096u, bank, asid, 64u, 40u, 32u) == kIOReturnSuccess);
    assert(ctx.program(&io) == kIOReturnSuccess);
    const ArmSmmu4KStream route{slot, sid};
    assert(ctx.attach(&route, 1u) == kIOReturnSuccess);

    const uint64_t expectedTtbr0 = ctx.programResult()->readback.ttbr0;
    const uint32_t expectedSctlr = ctx.programResult()->readback.sctlr;
    assert((expectedSctlr & 1u) == 1u);

    // 1. Intact fast-path: no-op with 0 writes, diag still populated.
    NativeAdrenoSmmuCollapseDiag diag{};
    smmu.writes = 0;
    assert(ctx.reprogramAfterCollapse(&diag) == kIOReturnSuccess);
    assert(diag.reprogrammed == 0u && smmu.writes == 0u);
    assert(diag.scr0_after == FakeSmmu::kScr0Good && diag.sctlr_after == expectedSctlr);
    assert(!ctx.poisoned());

    // 2. Full CX collapse: sCR0 reset (CLIENTPD=1), sGFSR latched, CB wiped, SMR=0/S2CR=0.
    smmu.simulateFullCxCollapse(bank, slot, 0x002f0407u, 0x101u);
    smmu.writes = 0;
    assert(ctx.reprogramAfterCollapse(&diag) == kIOReturnSuccess);
    assert(diag.reprogrammed == 1u);
    assert(diag.scr0_before == 0x002f0407u && diag.scr0_after == FakeSmmu::kScr0Good);
    assert(diag.gfsr_before == 0x101u && diag.gfsr_after == 0u);
    assert(diag.sctlr_before == 0u && (diag.sctlr_after & 1u) == 1u);
    assert(diag.smr_before == 0u && diag.s2cr_before == 0u);
    assert(smmu.get32(0x00) == FakeSmmu::kScr0Good);
    assert(smmu.get32(0x48) == 0u);
    assert(smmu.get64(smmu.cbOff(bank) + 0x20u) == expectedTtbr0);
    assert(smmu.get32(smmu.cbOff(bank)) == expectedSctlr);
    assert(smmu.get32(0x800u + 4u * slot) == ((UINT32_C(1) << 31) | sid));
    assert(smmu.get32(0xc00u + 4u * slot) == bank);
    assert(!ctx.poisoned());
    assert(ctx.observe() == kIOReturnSuccess);

    // 3. Partial collapse: stale exact-owned live route with CB_FSR fault latched.
    smmu.put32(smmu.cbOff(bank) + 0x58u, 0x2u);  // TF fault
    assert(ctx.reprogramAfterCollapse(&diag) == kIOReturnSuccess);
    assert(diag.reprogrammed == 1u);
    assert((diag.sctlr_before & 1u) == 1u && (diag.sctlr_after & 1u) == 1u);
    assert(diag.smr_before == ((UINT32_C(1) << 31) | sid) && diag.s2cr_before == bank);
    assert(smmu.get32(smmu.cbOff(bank) + 0x58u) == 0u);
    assert(!ctx.poisoned());

    // 4. Refuse foreign live route on our slot: kIOReturnBusy, ZERO writes, NOT poisoned.
    smmu.put32(smmu.cbOff(bank), 0u);  // force out of fast path
    smmu.put32(0x800u + 4u * slot, (UINT32_C(1) << 31) | 0x99u);
    smmu.put32(0xc00u + 4u * slot, 3u);
    smmu.writes = 0;
    assert(ctx.reprogramAfterCollapse(&diag) == kIOReturnBusy);
    assert(smmu.writes == 0u);
    assert(!ctx.poisoned());
    // Restore exact owned route before next check.
    smmu.put32(0x800u + 4u * slot, (UINT32_C(1) << 31) | sid);
    smmu.put32(0xc00u + 4u * slot, bank);

    // 5. Refuse foreign enabled context bank (different TTBR0) even when sCR0 is reset AND sGFSR is set:
    //    must perform ZERO writes to sCR0/sGFSR/S2CR and NOT poison.
    smmu.put32(0x00, 0x002f0407u);
    smmu.put32(0x48, 0x101u);
    smmu.put64(smmu.cbOff(bank) + 0x20u, expectedTtbr0 ^ UINT64_C(0x10000));
    smmu.put32(smmu.cbOff(bank), expectedSctlr);
    smmu.writes = 0;
    assert(ctx.reprogramAfterCollapse(&diag) == kIOReturnBusy);
    assert(smmu.writes == 0u);
    assert(smmu.get32(0x00) == 0x002f0407u);
    assert(smmu.get32(0x48) == 0x101u);
    assert(!ctx.poisoned());

    // 5b. Unreadable cb_off SCTLR: kIOReturnIOError, ZERO writes, NOT poisoned.
    smmu.put32(0x00, FakeSmmu::kScr0Good);
    smmu.put32(0x48, 0u);
    smmu.put64(smmu.cbOff(bank) + 0x20u, expectedTtbr0);
    smmu.put32(smmu.cbOff(bank), 0u);
    smmu.failReadOff = smmu.cbOff(bank);
    smmu.writes = 0;
    assert(ctx.reprogramAfterCollapse(&diag) == kIOReturnIOError);
    assert(smmu.writes == 0u);
    assert(!ctx.poisoned());
    smmu.failReadOff = SIZE_MAX;

    // 5c. Non-zero non-FAULT S2CR on invalid slot must NOT be clobbered.
    smmu.simulateFullCxCollapse(bank, slot, FakeSmmu::kScr0Good, 0u);
    smmu.put32(0xc00u + 4u * slot, 0x3u);
    smmu.writes = 0;
    assert(ctx.reprogramAfterCollapse(&diag) == kIOReturnBusy);
    assert(smmu.writes == 0u);
    assert(smmu.get32(0xc00u + 4u * slot) == 0x3u);
    assert(!ctx.poisoned());

    // 6. Unwritable/hypervisor-locked bad sCR0 (CLIENTPD=1): kIOReturnIOError, CB untouched, NOT poisoned.
    smmu.simulateFullCxCollapse(bank, slot, 0x002f0407u, 0u);
    smmu.scr0ReadOnly = true;
    assert(ctx.reprogramAfterCollapse(&diag) == kIOReturnIOError);
    assert(diag.scr0_before == 0x002f0407u && diag.scr0_after == 0x002f0407u);
    assert(smmu.get32(smmu.cbOff(bank)) == 0u);
    assert(!ctx.poisoned());
    smmu.scr0ReadOnly = false;
    // Once sCR0 becomes writable again, recovery succeeds.
    assert(ctx.reprogramAfterCollapse(&diag) == kIOReturnSuccess);
    assert(diag.reprogrammed == 1u && !ctx.poisoned());

    std::puts("PASS: NativeAdrenoSmmuContext reprogramAfterCollapse (intact/collapse/partial/foreign/locked-sCR0)");
}

static void testExidsCollapseRestore() {
    FakeSmmu smmu(true);
    ArmSmmu4KIo io = smmu.io();
    NativeAdrenoTablePages tables;
    NativeAdrenoSmmuContext ctx;
    const unsigned bank = 1u, asid = 1u, slot = 2u;
    const uint16_t sid = 5u;
    assert(ctx.prepare(&tables, 0, 0, GmuApertureBytes, GmuApertureBytes / 4096u, bank, asid, 64u, 40u, 32u) == kIOReturnSuccess);
    assert(ctx.program(&io) == kIOReturnSuccess);
    const ArmSmmu4KStream route{slot, sid};
    assert(ctx.attach(&route, 1u) == kIOReturnSuccess);

    smmu.simulateFullCxCollapse(bank, slot, 0x002f040fu, 0x2u);
    NativeAdrenoSmmuCollapseDiag diag{};
    assert(ctx.reprogramAfterCollapse(&diag) == kIOReturnSuccess);
    assert(diag.reprogrammed == 1u);
    assert(smmu.get32(0x00) == (FakeSmmu::kScr0Good | 8u));
    assert(smmu.get32(0x48) == 0u);
    assert(smmu.get32(0x800u + 4u * slot) == sid);
    assert(smmu.get32(0xc00u + 4u * slot) == (bank | (1u << 10)));
    assert(!ctx.poisoned());

    // Foreign live route in EXIDS mode: EXIDVALID=1 with different SID/bank must be refused with 0 writes.
    smmu.put32(smmu.cbOff(bank), 0u);
    smmu.put32(0x800u + 4u * slot, 0x77u);
    smmu.put32(0xc00u + 4u * slot, 3u | (1u << 10));
    smmu.writes = 0;
    assert(ctx.reprogramAfterCollapse(&diag) == kIOReturnBusy);
    assert(smmu.writes == 0u);
    assert(!ctx.poisoned());
    std::puts("PASS: NativeAdrenoSmmuContext reprogramAfterCollapse (EXIDS mode + foreign refusal)");
}

static void testMultiSlotCollapseRestore() {
    FakeSmmu smmu(false);
    ArmSmmu4KIo io = smmu.io();
    NativeAdrenoTablePages tables;
    NativeAdrenoSmmuContext ctx;
    const unsigned bank = 0u, asid = 2u;
    const ArmSmmu4KStream routes[2] = {{0u, 0x0u}, {1u, 0x1u}};
    assert(ctx.prepare(&tables, 0, 0, GmuApertureBytes, GmuApertureBytes / 4096u, bank, asid, 64u, 40u, 32u) == kIOReturnSuccess);
    assert(ctx.program(&io) == kIOReturnSuccess);
    assert(ctx.attach(routes, 2u) == kIOReturnSuccess);

    smmu.simulateFullCxCollapse(bank, 0u, 0x002f0407u, 0x4u);
    smmu.put32(0x800u + 4u * 1u, 0u);
    smmu.put32(0xc00u + 4u * 1u, 0u);
    NativeAdrenoSmmuCollapseDiag diag{};
    assert(ctx.reprogramAfterCollapse(&diag) == kIOReturnSuccess);
    assert(diag.reprogrammed == 1u);
    assert(smmu.get32(0x800u + 4u * 0u) == ((UINT32_C(1) << 31) | 0x0u));
    assert(smmu.get32(0xc00u + 4u * 0u) == bank);
    assert(smmu.get32(0x800u + 4u * 1u) == ((UINT32_C(1) << 31) | 0x1u));
    assert(smmu.get32(0xc00u + 4u * 1u) == bank);
    assert(!ctx.poisoned());
    std::puts("PASS: NativeAdrenoSmmuContext reprogramAfterCollapse (2-slot multi-route)");
}

static void testGmuContextReprogramAfterCollapse() {
    NativeAdrenoGmuContext gmu;
    NativeAdrenoSmmuCollapseDiag diag{};
    // Before bringUp(), must fail cleanly with kIOReturnNotReady.
    assert(gmu.reprogramAfterCollapse(&diag) == kIOReturnNotReady);

    FakeSmmu smmu(false);
    ArmSmmu4KIo io = smmu.io();
    NativeAdrenoGmuContextReport rep{};
    assert(gmu.bringUp(&io, 1u, 1u, 2u, 5u, nullptr, &rep) == kIOReturnSuccess);
    assert(gmu.ready());

    // Intact fast path: no-op.
    smmu.writes = 0;
    assert(gmu.reprogramAfterCollapse(&diag) == kIOReturnSuccess);
    assert(diag.reprogrammed == 0u && smmu.writes == 0u);

    // Full CX collapse: restores sCR0, clears sGFSR, reprograms CB1 and slot 2 (SID 5).
    const uint64_t gmuTtbr0 = rep.ttbr0;
    smmu.simulateFullCxCollapse(1u, 2u, 0x002f0407u, 0x8u);
    assert(gmu.reprogramAfterCollapse(&diag) == kIOReturnSuccess);
    assert(diag.reprogrammed == 1u);
    assert(smmu.get32(0x00) == FakeSmmu::kScr0Good);
    assert(smmu.get32(0x48) == 0u);
    assert(smmu.get64(smmu.cbOff(1u) + 0x20u) == gmuTtbr0);
    assert((smmu.get32(smmu.cbOff(1u)) & 1u) == 1u);
    assert(smmu.get32(0x800u + 4u * 2u) == ((UINT32_C(1) << 31) | 5u));
    assert(smmu.get32(0xc00u + 4u * 2u) == 1u);
    std::puts("PASS: NativeAdrenoGmuContext reprogramAfterCollapse");
}

}  // namespace

int main() {
    native_adreno_walk_coherent[0] = 1u;
    testSmmuContextCollapseRestore();
    testExidsCollapseRestore();
    testMultiSlotCollapseRestore();
    testGmuContextReprogramAfterCollapse();
    std::puts("ALL muyu_smmu_collapse_restore_host tests passed");
    return 0;
}
