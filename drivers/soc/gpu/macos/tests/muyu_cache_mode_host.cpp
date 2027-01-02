// SPDX-License-Identifier: MIT
// Host unit tests for NativeAdrenoCpu.cpp cache-attribute helpers (XNU 27.3 VM_WIMG_* semantics).
#include "NativeAdrenoMemory.h"
#include <kern/clock.h>
#include <kern/cpu_data.h>
#include <kern/thread_call.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <vm/memory_types.h>
#include <vm/vm_map.h>

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <unordered_map>
#include <vector>

extern "C" {
vm_size_t page_size = 16384;
vm_map_t kernel_map = 0;
size_t vm_map_page_size(vm_map_t) { return page_size; }
void disable_preemption(void) {}
void enable_preemption(void) {}
int get_preemption_level(void) { return 0; }
boolean_t ml_get_interrupts_enabled(void) { return TRUE; }
boolean_t ml_at_interrupt_context(void) { return FALSE; }
static uint64_t gFakeTicks = 100;
uint64_t mach_absolute_time(void) { return gFakeTicks += 5; }
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *result) { if (result) *result = ns; }
vm_offset_t phystokv(uint64_t) { return 0; }
thread_call_t thread_call_allocate_with_priority(thread_call_func_t, thread_call_param_t, int) { return nullptr; }
void thread_call_free(thread_call_t) {}
boolean_t thread_call_enter1(thread_call_t, thread_call_param_t) { return FALSE; }
boolean_t thread_call_cancel_wait(thread_call_t) { return FALSE; }

extern volatile uint64_t native_adreno_cache_stats[5];
extern volatile uint64_t native_adreno_reassert_ticks;

struct SetCall {
    ppnum_t pn;
    unsigned int attr;
};

static std::unordered_map<uint64_t, bool> gValidPhys;
static std::unordered_map<ppnum_t, unsigned int> gPageAttr;
static std::vector<SetCall> gSetCalls;
static unsigned gBatchCalls = 0;
static bool gDefaultValid = true;

boolean_t pmap_valid_address(uint64_t physical) {
    auto it = gValidPhys.find(physical);
    return (it == gValidPhys.end() ? gDefaultValid : it->second) ? TRUE : FALSE;
}

unsigned int pmap_cache_attributes(ppnum_t pn) {
    auto it = gPageAttr.find(pn);
    return it == gPageAttr.end() ? VM_WIMG_DEFAULT : it->second;
}

void pmap_set_cache_attributes(ppnum_t pn, unsigned int cacheattr) {
    gSetCalls.push_back({pn, cacheattr});
    if (cacheattr & VM_WIMG_USE_DEFAULT) {
        gPageAttr[pn] = VM_WIMG_DEFAULT;
    } else {
        gPageAttr[pn] = cacheattr & VM_WIMG_MASK;
    }
}

struct HostUplPageInfo {
    ppnum_t phys_addr;
    uint32_t flags;
};
struct HostUnifiedPageList {
    struct {
        HostUplPageInfo *upl_info;
        unsigned int upl_size;
    } upl;
    unsigned int type;
};
void pmap_batch_set_cache_attributes(const HostUnifiedPageList *list, unsigned int cacheattr) {
    ++gBatchCalls;
    for (unsigned int i = 0; i < list->upl.upl_size; ++i) {
        pmap_set_cache_attributes(list->upl.upl_info[i].phys_addr, cacheattr);
    }
}
}

static void resetState(vm_size_t pgSize) {
    page_size = pgSize;
    gValidPhys.clear();
    gPageAttr.clear();
    gSetCalls.clear();
    gBatchCalls = 0;
    gDefaultValid = true;
    for (int i = 0; i < 5; ++i) native_adreno_cache_stats[i] = 0;
    native_adreno_reassert_ticks = 0;
}

static void testRestoreSkipsDefaultAndUpdatesWcomb() {
    resetState(16384);
    const uint64_t baseDefault = UINT64_C(0x100000000);
    const uint64_t baseWcomb   = UINT64_C(0x100004000);
    const uint64_t baseMasked  = UINT64_C(0x100008000);
    const ppnum_t pnDefault = static_cast<ppnum_t>(baseDefault / page_size);
    const ppnum_t pnWcomb   = static_cast<ppnum_t>(baseWcomb / page_size);
    const ppnum_t pnMasked  = static_cast<ppnum_t>(baseMasked / page_size);

    // 1. Page already at VM_WIMG_DEFAULT (0x2): pmap_set_cache_attributes must NOT be called.
    gPageAttr[pnDefault] = VM_WIMG_DEFAULT;
    const NativeAdrenoPhysicalSpan defaultSpan{0, baseDefault, 16384};
    assert(NativeAdrenoRestoreDefaultCacheMode(&defaultSpan, 1) == kIOReturnSuccess);
    assert(gSetCalls.empty());

    // 2. Page at VM_WIMG_WCOMB (0x6): must call pmap_set_cache_attributes(pn, VM_WIMG_USE_DEFAULT).
    gPageAttr[pnWcomb] = VM_WIMG_WCOMB;
    const NativeAdrenoPhysicalSpan wcombSpan{0, baseWcomb, 16384};
    assert(NativeAdrenoRestoreDefaultCacheMode(&wcombSpan, 1) == kIOReturnSuccess);
    assert(gSetCalls.size() == 1);
    assert(gSetCalls[0].pn == pnWcomb);
    assert(gSetCalls[0].attr == VM_WIMG_USE_DEFAULT);
    assert(gPageAttr[pnWcomb] == VM_WIMG_DEFAULT);

    // Second restore on the now-default page must be a no-op.
    gSetCalls.clear();
    assert(NativeAdrenoRestoreDefaultCacheMode(&wcombSpan, 1) == kIOReturnSuccess);
    assert(gSetCalls.empty());

    // 3. Mixed spans across 16 KiB pages (including sub-page 4 KiB segments and high bits outside VM_WIMG_MASK).
    gPageAttr[pnDefault] = VM_WIMG_DEFAULT;
    gPageAttr[pnWcomb] = VM_WIMG_WCOMB;
    gPageAttr[pnMasked] = 0x100u | VM_WIMG_DEFAULT;
    const NativeAdrenoPhysicalSpan mixed[] = {
        {0,     baseDefault,        4096},
        {4096,  baseDefault + 4096, 4096},
        {8192,  baseWcomb,          4096},
        {12288, baseWcomb + 4096,   4096},
        {16384, baseMasked,         4096},
    };
    gSetCalls.clear();
    assert(NativeAdrenoRestoreDefaultCacheMode(mixed, 5) == kIOReturnSuccess);
    assert(gSetCalls.size() == 1);
    assert(gSetCalls[0].pn == pnWcomb);
    assert(gSetCalls[0].attr == VM_WIMG_USE_DEFAULT);
    assert(gPageAttr[pnWcomb] == VM_WIMG_DEFAULT);
    assert(gPageAttr[pnMasked] == (0x100u | VM_WIMG_DEFAULT));
}

static void testRestore4KGranuleAndRejectsUnmanaged() {
    resetState(4096);
    const uint64_t p0 = UINT64_C(0x200000000);
    const uint64_t p1 = UINT64_C(0x200001000);
    const ppnum_t pn0 = static_cast<ppnum_t>(p0 / page_size);
    const ppnum_t pn1 = static_cast<ppnum_t>(p1 / page_size);
    gPageAttr[pn0] = VM_WIMG_DEFAULT;
    gPageAttr[pn1] = VM_WIMG_WCOMB;

    const NativeAdrenoPhysicalSpan spans[] = {{0, p0, 4096}, {4096, p1, 4096}};
    assert(NativeAdrenoRestoreDefaultCacheMode(spans, 2) == kIOReturnSuccess);
    assert(gSetCalls.size() == 1);
    assert(gSetCalls[0].pn == pn1);
    assert(gSetCalls[0].attr == VM_WIMG_USE_DEFAULT);

    // Unmanaged page in the second span must reject upfront without modifying the first.
    gSetCalls.clear();
    gPageAttr[pn0] = VM_WIMG_WCOMB;
    gValidPhys[p1] = false;
    assert(NativeAdrenoRestoreDefaultCacheMode(spans, 2) == kIOReturnBadArgument);
    assert(gSetCalls.empty());
    assert(gPageAttr[pn0] == VM_WIMG_WCOMB);
}

static void testReassertAndSetCacheModeAndUncached() {
    resetState(16384);
    const uint64_t p0 = UINT64_C(0x300000000);
    const uint64_t p1 = UINT64_C(0x300004000);
    const ppnum_t pn0 = static_cast<ppnum_t>(p0 / page_size);
    const ppnum_t pn1 = static_cast<ppnum_t>(p1 / page_size);
    const NativeAdrenoPhysicalSpan spans[] = {{0, p0, 16384}, {16384, p1, 16384}};

    gPageAttr[pn0] = VM_WIMG_WCOMB;
    gPageAttr[pn1] = VM_WIMG_DEFAULT;
    assert(!NativeAdrenoPagesUncached(spans, 2));

    uint32_t reset = 0;
    assert(NativeAdrenoReassertWriteCombined(spans, 2, &reset) == kIOReturnSuccess);
    assert(reset == 1);
    assert(gSetCalls.size() == 1);
    assert(gSetCalls[0].pn == pn1);
    assert(gSetCalls[0].attr == VM_WIMG_WCOMB);
    assert(NativeAdrenoPagesUncached(spans, 2));
    assert(native_adreno_reassert_ticks > 0);

    // NativeAdrenoSetPagesCacheMode toggles WC <-> VM_WIMG_USE_DEFAULT and tracks 4 KiB page count.
    gSetCalls.clear();
    assert(NativeAdrenoSetPagesCacheMode(spans, 2, true) == kIOReturnSuccess);
    assert(native_adreno_cache_stats[4] == 8);
    assert(gBatchCalls == 1);
    assert(gSetCalls.size() == 2);
    assert(gSetCalls[0].attr == VM_WIMG_WCOMB && gSetCalls[1].attr == VM_WIMG_WCOMB);

    gSetCalls.clear();
    gBatchCalls = 0;
    assert(NativeAdrenoSetPagesCacheMode(spans, 2, false) == kIOReturnSuccess);
    assert(native_adreno_cache_stats[4] == 0);
    assert(gBatchCalls == 1);
    assert(gSetCalls.size() == 2);
    assert(gSetCalls[0].attr == VM_WIMG_USE_DEFAULT && gSetCalls[1].attr == VM_WIMG_USE_DEFAULT);
    assert(gPageAttr[pn0] == VM_WIMG_DEFAULT && gPageAttr[pn1] == VM_WIMG_DEFAULT);

    // VM_WIMG_WTHRU is still cacheable (no VM_MEM_NOT_CACHEABLE); IO and RT are non-cacheable.
    gPageAttr[pn0] = VM_WIMG_WTHRU;
    assert(!NativeAdrenoPagesUncached(&spans[0], 1));
    gPageAttr[pn0] = VM_WIMG_IO;
    assert(NativeAdrenoPagesUncached(&spans[0], 1));
    gPageAttr[pn0] = VM_WIMG_RT;
    assert(NativeAdrenoPagesUncached(&spans[0], 1));

    // Null reset pointer and unmanaged span rejected safely.
    assert(NativeAdrenoReassertWriteCombined(spans, 2, nullptr) == kIOReturnBadArgument);
    gValidPhys[p1] = false;
    reset = 99;
    assert(NativeAdrenoReassertWriteCombined(spans, 2, &reset) == kIOReturnBadArgument);
    assert(reset == 99);
}

static void testNonAdjacent16KDedupAndQueryAttr() {
    resetState(16384);
    const uint64_t p0 = UINT64_C(0x400000000);  // 16K page A
    const uint64_t p1 = UINT64_C(0x400008000);  // 16K page B
    const uint64_t p2 = UINT64_C(0x400010000);  // 16K page C
    const ppnum_t pn0 = static_cast<ppnum_t>(p0 / page_size);
    const ppnum_t pn1 = static_cast<ppnum_t>(p1 / page_size);
    const ppnum_t pn2 = static_cast<ppnum_t>(p2 / page_size);

    // Non-adjacent sub-pages of 16K page A separated by page B, plus another sub-page of A after C.
    const NativeAdrenoPhysicalSpan nonAdj[] = {
        {0,     p0,          4096},  // A + 0
        {4096,  p1,          4096},  // B + 0
        {8192,  p0 + 4096,   4096},  // A + 4K (non-adjacent dup of A!)
        {12288, p2,          4096},  // C + 0
        {16384, p0 + 12288,  4096},  // A + 12K (non-adjacent dup of A!)
        {20480, p1 + 8192,   4096},  // B + 8K (non-adjacent dup of B!)
    };
    assert(NativeAdrenoSetPagesCacheMode(nonAdj, 6, true) == kIOReturnSuccess);
    assert(gBatchCalls == 1);
    assert(gSetCalls.size() == 3);
    assert(gSetCalls[0].pn == pn0 && gSetCalls[0].attr == VM_WIMG_WCOMB);
    assert(gSetCalls[1].pn == pn1 && gSetCalls[1].attr == VM_WIMG_WCOMB);
    assert(gSetCalls[2].pn == pn2 && gSetCalls[2].attr == VM_WIMG_WCOMB);

    // Verify dedup holds across >256 distinct 16K pages (64-page batch flush boundary -> ceil(260/64) = 5 batches).
    gSetCalls.clear();
    gBatchCalls = 0;
    std::vector<NativeAdrenoPhysicalSpan> many;
    const uint64_t bigBase = UINT64_C(0x500000000);
    for (uint32_t i = 0; i < 260; ++i) {
        many.push_back({uint64_t(i) * 4096u, bigBase + uint64_t(i) * 16384u, 4096});
    }
    // Non-adjacent duplicate of page 0 after the flush boundaries.
    many.push_back({uint64_t(260) * 4096u, bigBase + 8192u, 4096});
    assert(NativeAdrenoSetPagesCacheMode(many.data(), many.size(), true) == kIOReturnSuccess);
    assert(gBatchCalls == 5);
    assert(gSetCalls.size() == 260);

    // NativeAdrenoQueryPageCacheAttr returns exact attribute for managed page, false for unmanaged.
    unsigned int attr = 0;
    assert(NativeAdrenoQueryPageCacheAttr(p0, &attr) && attr == VM_WIMG_WCOMB);
    assert(!NativeAdrenoQueryPageCacheAttr(p0, nullptr));
    gValidPhys[p0] = false;
    assert(!NativeAdrenoQueryPageCacheAttr(p0, &attr));
}

int main() {
    testRestoreSkipsDefaultAndUpdatesWcomb();
    testRestore4KGranuleAndRejectsUnmanaged();
    testReassertAndSetCacheModeAndUncached();
    testNonAdjacent16KDedupAndQueryAttr();
    std::printf("muyu_cache_mode_host: OK\n");
    return 0;
}
