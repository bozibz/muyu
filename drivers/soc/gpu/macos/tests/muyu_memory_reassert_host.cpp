// SPDX-License-Identifier: MIT
// Host unit tests for NativeAdrenoMemory.cpp allocateSystem() WC reassert failure handling.
#include "NativeAdrenoMemory.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/task.h>

#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
task_t kernel_task = nullptr;
uint64_t gPhysBase = UINT64_C(0x80000000);
uint64_t gPhysSize = UINT64_C(0x10000000);
uint64_t vm_outside_first_phys = 0;
uint64_t vm_outside_last_phys = 0;
unsigned int native_pmap_user_mappings(ppnum_t, void **, uint64_t *, char *) { return 0; }

extern volatile uint32_t native_adreno_bo_memory[8];
extern volatile uint32_t native_uke_wc_zero_fill[2];
extern volatile uint32_t native_adreno_wc_reassert_fail[2];

static uint64_t gNow = 1000;
uint64_t mach_absolute_time(void) { return gNow += 10; }
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *result) { if (result) *result = ns; }
static bool gParseContigBootArg = false;
boolean_t PE_parse_boot_argn(const char *name, void *out, int size) {
    if (gParseContigBootArg && name && std::strcmp(name, "sheng-gpu-bo-contig") == 0 && out && size >= (int)sizeof(uint32_t)) {
        *static_cast<uint32_t *>(out) = 64u;
        return TRUE;
    }
    return FALSE;
}

static std::vector<std::string> gLogs;
void IOLog(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    gLogs.emplace_back(buf);
}
}

namespace {
struct FakeDescState {
    int live = 0;
    int created = 0;
    int prepared = 0;
    int completed = 0;
    int released = 0;
    IOReturn completeStatus = kIOReturnSuccess;
    uint64_t nextPa = UINT64_C(0x80000000);
};
static FakeDescState gDesc;

class FakeBufferDescriptor final : public IOBufferMemoryDescriptor {
    size_t length_;
    uint64_t basePa_;
    bool isPrepared_ = false;
public:
    FakeBufferDescriptor(size_t length, uint64_t basePa) : length_(length), basePa_(basePa) {
        ++gDesc.live;
        ++gDesc.created;
    }
    ~FakeBufferDescriptor() override { --gDesc.live; }
    IOReturn prepare() override {
        isPrepared_ = true;
        ++gDesc.prepared;
        return kIOReturnSuccess;
    }
    IOReturn complete() override {
        ++gDesc.completed;
        if (gDesc.completeStatus == kIOReturnSuccess) isPrepared_ = false;
        return gDesc.completeStatus;
    }
    void release() override {
        ++gDesc.released;
        delete this;
    }
    size_t getLength() const override { return length_; }
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits) override {
        if (offset >= length_) return 0;
        if (length) *length = length_ - offset;
        return basePa_ + offset;
    }
};

struct FakeCacheHooks {
    bool pagesUncached = false;
    int reassertCalls = 0;
    uint32_t reassertReset = 0;
    IOReturn reassertStatus = kIOReturnSuccess;
    int restoreCalls = 0;
    IOReturn restoreStatus = kIOReturnSuccess;
    size_t maintPhysBytes = 0;
    int maintPhysCalls = 0;
    NativeAdrenoCacheOperation maintPhysLastOp = NativeAdrenoClean;
    bool allowContig = false;
    int contigCalls = 0;
};
static FakeCacheHooks gHooks;
}

IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(uint64_t, size_t, IOOptionBits, task_t) { return nullptr; }
IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithPhysicalMask(task_t, IOOptionBits, size_t capacity, uint64_t) {
    if (!gHooks.allowContig) return nullptr;
    ++gHooks.contigCalls;
    const uint64_t pa = gDesc.nextPa;
    gDesc.nextPa += capacity;
    return new FakeBufferDescriptor(capacity, pa);
}
IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithOptions(task_t, IOOptionBits, size_t capacity, size_t) {
    const uint64_t pa = gDesc.nextPa;
    gDesc.nextPa += capacity;
    return new FakeBufferDescriptor(capacity, pa);
}

size_t NativeAdrenoCpuPageBytes() { return 16384; }
void NativeAdrenoNotePhase(unsigned, size_t) {}
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) {
    if (!out) return kIOReturnBadArgument;
    *out = {};
    out->kernel_page_bytes = 16384;
    out->kernel_map_page_bytes = 16384;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMaintainOwnedPages(void *, size_t, NativeAdrenoCacheOperation) { return kIOReturnSuccess; }
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t, size_t bytes, NativeAdrenoCacheOperation op) {
    ++gHooks.maintPhysCalls;
    gHooks.maintPhysBytes += bytes;
    gHooks.maintPhysLastOp = op;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMaintainPhysicalSpans(const NativeAdrenoPhysicalSpan *, size_t, size_t, size_t, NativeAdrenoCacheOperation) {
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *, size_t, bool) { return kIOReturnSuccess; }
bool NativeAdrenoPagesUncached(const NativeAdrenoPhysicalSpan *, size_t) { return gHooks.pagesUncached; }
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *, size_t, uint32_t *reset) {
    ++gHooks.reassertCalls;
    if (reset) *reset = gHooks.reassertReset;
    return gHooks.reassertStatus;
}
IOReturn NativeAdrenoRestoreDefaultCacheMode(const NativeAdrenoPhysicalSpan *, size_t) {
    ++gHooks.restoreCalls;
    return gHooks.restoreStatus;
}

static void resetHooks() {
    gHooks = {};
    gDesc.completeStatus = kIOReturnSuccess;
    gLogs.clear();
}

static void assertNoLiveDescOrSystemBytes(const FakeDescState &before) {
    assert(gDesc.live == before.live);
    assert(gDesc.completed - before.completed == gDesc.created - before.created);
    assert(gDesc.released - before.released == gDesc.created - before.created);
    assert(native_adreno_bo_memory[4] == 0);
}

int main() {
    constexpr size_t kBudget = 16 * 1024 * 1024;
    constexpr size_t kSize = 1024 * 1024;

    // 0. Run first before systemDescriptor() caches sheng-gpu-bo-contig:
    //    Contiguous non-pageable WC BO from systemDescriptor() is reassert-eligible, tracks wcReasserted(),
    //    and releaseSystemInto() clears write_combined after restoring default cache mode.
    {
        resetHooks();
        gParseContigBootArg = true;
        gHooks.allowContig = true;
        gHooks.pagesUncached = true;
        const FakeDescState before = gDesc;
        constexpr size_t kContigSize = 64 * 1024;
        NativeAdrenoSystemPages prepared{};
        assert(NativeAdrenoMemory::prepareSystem(kContigSize, true, &prepared) == kIOReturnSuccess);
        assert(gHooks.contigCalls == 1);
        assert(prepared.reassert_eligible);
        NativeAdrenoMemory mem;
        assert(mem.allocateSystem(kContigSize, 36, kBudget, true, &prepared) == kIOReturnSuccess);
        assert(mem.system());
        assert(mem.writeCombined());
        assert(mem.reassertEligible());
        assert(!mem.wcReasserted());

        // Reassert resets 1 page -> wcReasserted() becomes true.
        gHooks.reassertReset = 1;
        gHooks.reassertStatus = kIOReturnSuccess;
        uint32_t reset = 0;
        assert(mem.reassertWriteCombined(&reset) == kIOReturnSuccess);
        assert(reset == 1);
        assert(gHooks.reassertCalls == 1);
        assert(mem.wcReasserted());

        // releaseSystemInto() restores default cache mode and MUST NOT report write_combined=true.
        NativeAdrenoSystemPages recycled{};
        assert(mem.releaseSystemInto(&recycled) == kIOReturnSuccess);
        assert(gHooks.restoreCalls == 1);
        assert(recycled.descriptor != nullptr);
        assert(!recycled.write_combined);
        assert(!recycled.reassert_eligible);
        NativeAdrenoMemory::discardSystem(&recycled);
        assertNoLiveDescOrSystemBytes(before);
        gHooks.allowContig = false;
    }

    // 1. Pages already uncached: reassert is skipped.
    {
        resetHooks();
        gHooks.pagesUncached = true;
        const FakeDescState before = gDesc;
        NativeAdrenoMemory mem;
        assert(mem.allocateSystem(kSize, 36, kBudget, true) == kIOReturnSuccess);
        assert(gHooks.reassertCalls == 0);
        assert(native_adreno_wc_reassert_fail[0] == 0);
        assert(mem.release() == kIOReturnSuccess);
        assert(gHooks.restoreCalls == 0);
        assertNoLiveDescOrSystemBytes(before);
    }

    // 2. Reassert succeeds with reset > 0: release restores default cache mode once and cleans up.
    {
        resetHooks();
        gHooks.pagesUncached = false;
        gHooks.reassertReset = 2;
        gHooks.reassertStatus = kIOReturnSuccess;
        const FakeDescState before = gDesc;
        NativeAdrenoMemory mem;
        assert(mem.allocateSystem(kSize, 36, kBudget, true) == kIOReturnSuccess);
        assert(gHooks.reassertCalls == 1);
        assert(native_adreno_wc_reassert_fail[0] == 0);
        assert(gLogs.size() == 1 && gLogs[0].find("reasserted WC on 2 pages") != std::string::npos);
        assert(mem.release() == kIOReturnSuccess);
        assert(gHooks.restoreCalls == 1);
        assertNoLiveDescOrSystemBytes(before);
    }

    // 3. Reassert fails with reset == 0: fail-closed, counter & log recorded, clean release, no restore needed.
    {
        resetHooks();
        gHooks.pagesUncached = false;
        gHooks.reassertReset = 0;
        gHooks.reassertStatus = kIOReturnBadArgument;
        const FakeDescState before = gDesc;
        const uint32_t refusedBefore = native_adreno_bo_memory[2];
        const uint32_t failBefore = native_adreno_wc_reassert_fail[0];
        NativeAdrenoMemory mem;
        assert(mem.allocateSystem(kSize, 36, kBudget, true) == kIOReturnBadArgument);
        assert(gHooks.reassertCalls == 1);
        assert(gHooks.restoreCalls == 0);
        assert(!mem.backed());
        assert(!mem.quarantined());
        assert(NativeAdrenoMemory::memoryPressure());
        assert(native_adreno_wc_reassert_fail[0] == failBefore + 1);
        assert(native_adreno_wc_reassert_fail[1] == static_cast<uint32_t>(kIOReturnBadArgument));
        assert(native_adreno_bo_memory[2] == refusedBefore + 1);
        assert(native_adreno_bo_memory[3] == static_cast<uint32_t>(kIOReturnBadArgument));
        assert(gLogs.size() == 1 && gLogs[0].find("failed to reassert WC") != std::string::npos);
        assertNoLiveDescOrSystemBytes(before);
    }

    // 4. Reassert partially modifies pages (reset > 0) then fails, restore succeeds: restores then cleanly releases.
    {
        resetHooks();
        gHooks.pagesUncached = false;
        gHooks.reassertReset = 1;
        gHooks.reassertStatus = kIOReturnInternalError;
        gHooks.restoreStatus = kIOReturnSuccess;
        const FakeDescState before = gDesc;
        const uint32_t failBefore = native_adreno_wc_reassert_fail[0];
        NativeAdrenoMemory mem;
        assert(mem.allocateSystem(kSize, 36, kBudget, true) == kIOReturnInternalError);
        assert(gHooks.reassertCalls == 1);
        assert(gHooks.restoreCalls == 1);
        assert(!mem.backed());
        assert(!mem.quarantined());
        assert(native_adreno_wc_reassert_fail[0] == failBefore + 1);
        assert(native_adreno_wc_reassert_fail[1] == static_cast<uint32_t>(kIOReturnInternalError));
        assert(gLogs.size() == 1 && gLogs[0].find("failed to reassert WC") != std::string::npos);
        assertNoLiveDescOrSystemBytes(before);
    }

    // 5. Reassert fails with reset > 0 AND restore fails: object is quarantined, descriptor NOT leaked back to VM.
    {
        resetHooks();
        gHooks.pagesUncached = false;
        gHooks.reassertReset = 1;
        gHooks.reassertStatus = kIOReturnInternalError;
        gHooks.restoreStatus = kIOReturnError;
        const FakeDescState before = gDesc;
        NativeAdrenoMemory mem;
        assert(mem.allocateSystem(kSize, 36, kBudget, true) == kIOReturnInternalError);
        assert(gHooks.restoreCalls == 1);
        assert(mem.quarantined());
        assert(mem.backed());
        assert(gDesc.live == before.live + 1);
        assert(gDesc.completed == before.completed);
        assert(gDesc.released == before.released);
        assert(mem.release() == kIOReturnBusy);
        // Clean up the intentionally quarantined fake descriptor at end of scope so ASan/state remain tidy.
        gHooks.restoreStatus = kIOReturnSuccess;
        delete mem.descriptor();
    }

    // 6. Adopted prepared pages are completed and released once on reassert failure; pressure clears on next success.
    {
        resetHooks();
        NativeAdrenoSystemPages prepared{};
        assert(NativeAdrenoMemory::prepareSystem(kSize, true, &prepared) == kIOReturnSuccess);
        assert(prepared.descriptor != nullptr);
        gHooks.pagesUncached = false;
        gHooks.reassertReset = 0;
        gHooks.reassertStatus = kIOReturnUnsupported;
        const int completedBefore = gDesc.completed;
        const int releasedBefore = gDesc.released;
        NativeAdrenoMemory mem;
        assert(mem.allocateSystem(kSize, 36, kBudget, true, &prepared) == kIOReturnUnsupported);
        assert(prepared.descriptor == nullptr);
        assert(gDesc.completed == completedBefore + 1);
        assert(gDesc.released == releasedBefore + 1);
        NativeAdrenoMemory::discardSystem(&prepared);
        assert(gDesc.completed == completedBefore + 1);
        assert(gDesc.released == releasedBefore + 1);
        assert(NativeAdrenoMemory::memoryPressure());

        gHooks.pagesUncached = true;
        assert(mem.allocateSystem(kSize, 36, kBudget, true) == kIOReturnSuccess);
        assert(!NativeAdrenoMemory::memoryPressure());
        assert(mem.release() == kIOReturnSuccess);
    }

    // 7. Failure logging is rate-limited to 8 messages across repeated failures (4 already logged in cases 3-6 -> 4 more).
    {
        resetHooks();
        gHooks.pagesUncached = false;
        gHooks.reassertReset = 0;
        gHooks.reassertStatus = kIOReturnBadArgument;
        for (int i = 0; i < 10; ++i) {
            NativeAdrenoMemory mem;
            assert(mem.allocateSystem(kSize, 36, kBudget, true) == kIOReturnBadArgument);
        }
        assert(gLogs.size() == 4);
    }

    // 8. Hybrid 16 KiB CPU / 4 KiB GPU BO: prepareSystem cleans the full 16 KiB backing page,
    //    and noteOwned()/ownsAnyPage() track all four 4 KiB subpages until release().
    {
        resetHooks();
        gHooks.pagesUncached = true;
        const FakeDescState before = gDesc;
        const uint32_t liveMiBBefore = native_adreno_bo_memory[4];
        NativeAdrenoSystemPages prepared{};
        assert(NativeAdrenoMemory::prepareSystem(4096, true, &prepared) == kIOReturnSuccess);
        assert(gHooks.maintPhysCalls == 1);
        assert(gHooks.maintPhysBytes == 16384);
        assert(gHooks.maintPhysLastOp == NativeAdrenoCleanInvalidate);
        NativeAdrenoMemory mem;
        assert(mem.allocateSystem(4096, 36, kBudget, true, &prepared) == kIOReturnSuccess);
        assert(mem.spanCount() == 1 && mem.spans()[0].bytes == 4096);
        const uint64_t base16k = mem.spans()[0].physical;
        assert((base16k & 16383) == 0);
        for (uint64_t sub : {0x0000ull, 0x1000ull, 0x2000ull, 0x3000ull}) {
            const NativeAdrenoPhysicalSpan probe{0, base16k + sub, 4096};
            assert(NativeAdrenoMemory::ownsAnyPage(&probe, 1));
        }
        const NativeAdrenoPhysicalSpan nextPage{0, base16k + 0x4000ull, 4096};
        assert(!NativeAdrenoMemory::ownsAnyPage(&nextPage, 1));
        assert(mem.release() == kIOReturnSuccess);
        for (uint64_t sub : {0x0000ull, 0x1000ull, 0x2000ull, 0x3000ull}) {
            const NativeAdrenoPhysicalSpan probe{0, base16k + sub, 4096};
            assert(!NativeAdrenoMemory::ownsAnyPage(&probe, 1));
        }
        assert(gDesc.live == before.live);
        assert(gDesc.completed - before.completed == gDesc.created - before.created);
        assert(gDesc.released - before.released == gDesc.created - before.created);
        assert(native_adreno_bo_memory[4] == liveMiBBefore);
    }

    // 9. Hybrid 16 KiB CPU / 4 KiB GPU BO without prepared pages: allocateSystem fallback
    //    cleans the full rounded 16 KiB backing page (not just the 4 KiB GPU-visible span).
    {
        resetHooks();
        gHooks.pagesUncached = true;
        const FakeDescState before = gDesc;
        const uint32_t liveMiBBefore = native_adreno_bo_memory[4];
        NativeAdrenoMemory mem;
        assert(mem.allocateSystem(4096, 36, kBudget, true) == kIOReturnSuccess);
        assert(gHooks.maintPhysCalls == 1);
        assert(gHooks.maintPhysBytes == 16384);
        assert(gHooks.maintPhysLastOp == NativeAdrenoCleanInvalidate);
        assert(mem.release() == kIOReturnSuccess);
        assert(gDesc.live == before.live);
        assert(gDesc.completed - before.completed == gDesc.created - before.created);
        assert(gDesc.released - before.released == gDesc.created - before.created);
        assert(native_adreno_bo_memory[4] == liveMiBBefore);
    }

    // 11. Pageable WC BO is NOT reassert-eligible by default, but forceReassertWriteCombined()
    //     handles targeted dirty-WC recovery and releaseSystemInto() clears write_combined.
    {
        resetHooks();
        gHooks.allowContig = false;
        gHooks.pagesUncached = true;
        const FakeDescState before = gDesc;
        const uint32_t liveMiBBefore = native_adreno_bo_memory[4];
        NativeAdrenoMemory mem;
        assert(mem.allocateSystem(64 * 1024, 36, kBudget, true) == kIOReturnSuccess);
        assert(mem.system());
        assert(mem.writeCombined());
        assert(!mem.reassertEligible());
        uint32_t reset = 0;
        assert(mem.reassertWriteCombined(&reset) == kIOReturnSuccess);
        assert(reset == 0 && gHooks.reassertCalls == 0);

        gHooks.reassertReset = 1;
        assert(mem.forceReassertWriteCombined(&reset) == kIOReturnSuccess);
        assert(reset == 1 && gHooks.reassertCalls == 1);
        assert(mem.wcReasserted());

        NativeAdrenoSystemPages recycled{};
        assert(mem.releaseSystemInto(&recycled) == kIOReturnSuccess);
        assert(gHooks.restoreCalls == 1);
        assert(!recycled.write_combined);
        assert(!recycled.reassert_eligible);
        NativeAdrenoMemory::discardSystem(&recycled);
        assert(gDesc.live == before.live);
        assert(gDesc.completed - before.completed == gDesc.created - before.created);
        assert(gDesc.released - before.released == gDesc.created - before.created);
        assert(native_adreno_bo_memory[4] == liveMiBBefore);
    }

    std::printf("muyu_memory_reassert_host: OK\n");
    return 0;
}
