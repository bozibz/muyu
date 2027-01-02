// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave Z53 ASan/UBSan host unit tests for Metal UMD correctness & self-regression fixes:
//   - C2:  useHeap: marks heap memory written in HazardTracker (restores intra-CB RAW/WAW barriers)
//   - C14: Retirement::run() waits for _pushed >= next before _timeline.wait(next) (zero 25 us spin on idle)
//   - C16: ComputeEncoder memoryBarrierWithScope:/Resources: includes UnitCommand (indirect dispatch read)
//   - B1:  SP_FS_PREFETCH CPU-cached Heap / shadow mirror + single-lock copyDescriptors + _directTexSampDirty
//   - B2:  RenderPassMerge rejects disjoint-corner onlyLoads (>1.25x area), Memoryless DontCare, RT barrier
//   - B3:  Private BOs stay GpuBoNoCpu (no Shared WC downgrade / 2 MiB memset), boCache drains on pressure
//   - B9:  2D-Array glyph atlas & mipmapped BGRA8/RG8 keep _hostTransfer + R8Unorm <-> R8Unorm_sRGB twin
//   - C22: build-macos.py Release flags + Pipeline.mm BGRA8 coded-texture async prewarm
#define TURNIP_METAL_HOST_TRANSFER_HOST_TEST 1
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "../driver/Hazards.h"
#include "../driver/RenderPassMerge.h"
#include "../driver/Retirement.h"
#include "../driver/Texture.mm"

namespace {

std::string readFile(const std::string &path) {
    std::ifstream in(path);
    assert(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void testB2RenderPassMerge() {
    using namespace renderpass;
    int texColor = 1, texMemless = 2;
    const auto noRead = [](const void *) { return false; };
    const auto noHazard = [] { return false; };

    auto makePartial = [&](Rect r) {
        MergePassInfo p;
        p.width = 3200;
        p.height = 2136;
        p.layers = 1;
        p.samples = 1;
        p.colors = 1;
        p.onlyLoads = true;
        p.drawn = r;
        p.color[0] = {.texture = &texColor, .load = LoadOp::Load, .store = StoreOp::Store};
        return p;
    };

    // Disjoint corners on 3200x2136 (menu bar clock + Dock) MUST be rejected to preserve Mesa 0008 tile-skip!
    {
        auto p1 = makePartial({0, 0, 100, 100});
        auto p2 = makePartial({3100, 2036, 100, 100});
        assert(!canMergePasses(p1, p2, noRead, noHazard));
    }

    // Exact 1.25x boundary: a1 = 100x100 (10k), a2 = 100x100 (10k), a1+a2 = 20k, 1.25*(a1+a2) = 25k.
    // Union = 250x100 = 25k -> allowed (u * 4 == (a1+a2) * 5).
    {
        auto p1 = makePartial({0, 0, 100, 100});
        auto p2 = makePartial({150, 0, 100, 100});
        assert(canMergePasses(p1, p2, noRead, noHazard));
    }
    // Just over 1.25x: union = 251x100 = 25.1k > 25k -> rejected!
    {
        auto p1 = makePartial({0, 0, 100, 100});
        auto p2 = makePartial({151, 0, 100, 100});
        assert(!canMergePasses(p1, p2, noRead, noHazard));
    }

    // Adjacent/overlapping dirty rects (union <= a1+a2) -> allowed!
    {
        auto p1 = makePartial({100, 100, 200, 200});
        auto p2 = makePartial({250, 100, 200, 200});
        assert(canMergePasses(p1, p2, noRead, noHazard));
    }

    // Full-screen Clear pass (onlyLoads == false) + partial Load pass -> still allowed!
    {
        auto p1 = makePartial({0, 0, 100, 100});
        p1.onlyLoads = false;
        p1.color[0].load = LoadOp::Clear;
        auto p2 = makePartial({3100, 2036, 100, 100});
        assert(canMergePasses(p1, p2, noRead, noHazard));
    }

    // Memoryless + LoadOp::DontCare MUST be rejected (prevents skipping leaveOutUnused zero-clear).
    {
        auto p1 = makePartial({0, 0, 200, 200});
        auto p2 = makePartial({0, 0, 200, 200});
        p1.colors = p2.colors = 2;
        p1.color[1] = {.texture = &texMemless, .load = LoadOp::DontCare, .store = StoreOp::DontCare, .memoryless = true};
        p2.color[1] = {.texture = &texMemless, .load = LoadOp::DontCare, .store = StoreOp::DontCare, .memoryless = true};
        assert(!canMergePasses(p1, p2, noRead, noHazard));

        // Non-memoryless DontCare -> DontCare still allowed.
        p1.color[1].memoryless = p2.color[1].memoryless = false;
        assert(canMergePasses(p1, p2, noRead, noHazard));
    }

    // MTLBarrierScopeRenderTargets on P1 or P2 MUST reject merge (prevents dragging adjacent GMEM pass to SYSMEM).
    {
        auto p1 = makePartial({0, 0, 200, 200});
        auto p2 = makePartial({0, 0, 200, 200});
        p1.hasRenderTargetBarrier = true;
        assert(!canMergePasses(p1, p2, noRead, noHazard));

        p1.hasRenderTargetBarrier = false;
        p2.hasRenderTargetBarrier = true;
        assert(!canMergePasses(p1, p2, noRead, noHazard));
    }
}

void testC2AndC16Hazards() {
    struct FakeMem {
        bool _tracked = true;
        std::atomic<uint64_t> _place{0};
    };

    // C2: useHeap: marks heap memory written in ComputeEncoder / RenderEncoder -> intra-CB RAW & WAW barriers emitted.
    {
        HazardTracker<FakeMem> h;
        FakeMem heapMem;
        h.beginEncoder();
        h.access(&heapMem, bit(UnitCompute), bit(UnitCompute));  // useHeap: with written:true
        assert(h.take().empty());

        // Subsequent render encoder reads the same heap -> MUST emit UnitCompute -> UnitFragment barrier!
        h.beginEncoder();
        h.access(&heapMem, bit(UnitFragment), 0);
        Barrier b = h.take();
        assert((b.waits[UnitCompute] & bit(UnitFragment)) != 0);

        // Subsequent render useHeap: writes the same heap -> subsequent compute read MUST emit barrier!
        h.beginEncoder();
        h.access(&heapMem, bit(UnitFragment), bit(UnitFragment));
        (void)h.take();

        h.beginEncoder();
        h.access(&heapMem, bit(UnitCompute), 0);
        Barrier b2 = h.take();
        assert((b2.waits[UnitFragment] & bit(UnitCompute)) != 0);
    }

    // C16: ComputeEncoder memoryBarrierWithScope:(Buffers) / memoryBarrierWithResources: waits for UnitCommand too.
    {
        HazardTracker<FakeMem> h;
        h.beginEncoder();
        h.beginScope();
        h.wait(bit(UnitCompute), bit(UnitCommand) | bit(UnitCompute));
        Barrier b = h.take();
        assert((b.waits[UnitCompute] & bit(UnitCompute)) != 0);
        // a3032e1d: UnitCommand wait is deferred until readArguments().
        assert((b.waits[UnitCompute] & bit(UnitCommand)) == 0);
        h.beginScope();
        h.readArguments();
        Barrier bCmd = h.take();
        assert((bCmd.waits[UnitCompute] & bit(UnitCommand)) != 0);
    }
}

struct TrackingTimeline {
    struct Shared {
        std::mutex m;
        std::condition_variable cv;
        uint64_t completed = 0;
        bool lost = false;
        bool rung = false;
        std::vector<uint64_t> slept;
    };
    Shared *shared;

    uint64_t completed() const {
        std::lock_guard lock(shared->m);
        return shared->completed;
    }
    bool lost() const {
        std::lock_guard lock(shared->m);
        return shared->lost;
    }
    void sleep(uint64_t value) const {
        std::unique_lock lock(shared->m);
        shared->slept.push_back(value);
        shared->cv.wait(lock, [&] { return shared->completed >= value || shared->lost || shared->rung; });
    }
    void ring() const {
        std::lock_guard lock(shared->m);
        shared->rung = true;
        shared->cv.notify_all();
    }
};

struct CountingWork {
    uint64_t value = 0;
    std::atomic<int> *doneCount = nullptr;
    void finish(const TrackingTimeline &) {
        if (doneCount) doneCount->fetch_add(1);
    }
};

void testC14RetirementAlarmWakeup() {
    // 9bf2fb5f: Retirement thread sleeps in kernel until next value OR alarm ring (zero _changed spin).
    TrackingTimeline::Shared shared;
    TrackingTimeline timeline{&shared};
    Retirement<TrackingTimeline, CountingWork> retirement(timeline);
    std::atomic<int> doneCount{0};

    std::thread worker([&] { retirement.run(); });

    // Push CB 1 and complete it.
    retirement.push({CountingWork{.value = 1, .doneCount = &doneCount}});
    {
        std::lock_guard lock(shared.m);
        shared.completed = 1;
        shared.cv.notify_all();
    }
    while (doneCount.load() < 1) std::this_thread::sleep_for(std::chrono::milliseconds(1));

    // Push CB 2 and complete it.
    retirement.push({CountingWork{.value = 2, .doneCount = &doneCount}});
    {
        std::lock_guard lock(shared.m);
        shared.completed = 2;
        shared.cv.notify_all();
    }
    while (doneCount.load() < 2) std::this_thread::sleep_for(std::chrono::milliseconds(1));

    // Stop rings the alarm and wakes the sleeping thread cleanly with zero synthetic submission.
    retirement.stop();
    worker.join();
    {
        std::lock_guard lock(shared.m);
        assert(shared.rung && shared.slept.size() >= 2 && shared.slept[0] == 1 && shared.slept[1] == 2);
    }

    // Idle queue sleeps in kernel on value 1 and stops cleanly when alarm rings (zero synthetic submission).
    {
        TrackingTimeline::Shared idleShared;
        TrackingTimeline idleTimeline{&idleShared};
        Retirement<TrackingTimeline, CountingWork> idleRetirement(idleTimeline);
        std::thread idleWorker([&] { idleRetirement.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        idleRetirement.stop();
        idleWorker.join();
        std::lock_guard lock(idleShared.m);
        assert(idleShared.rung && idleShared.completed == 0);
    }
}

void testB9HostTransfer() {
    constexpr VkFormatFeatureFlags2 kHost = VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT;
    // 2D-Array glyph atlas (BGRA8, RG8, R8) and small mipmapped UI icons (<256) keep _hostTransfer ON,
    // while large mipmapped textures (e.g. 1024x1024 gpu_texture_fill) disable _hostTransfer for UBWC 4.0!
    for (VkFormat fmt : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8B8A8_UNORM}) {
        assert(turnip_texture_policy::shouldEnableHostTransfer(fmt, true, false, false, true, false, false, 1, 16, 1, 1, kHost, 512, 512));
        assert(turnip_texture_policy::shouldEnableHostTransfer(fmt, true, false, false, true, false, false, 8, 1, 1, 1, kHost, 128, 128));
        assert(!turnip_texture_policy::shouldEnableHostTransfer(fmt, true, false, false, true, false, false, 11, 1, 1, 1, kHost, 1024, 1024));
        // RenderTarget & Private stay OFF.
        assert(!turnip_texture_policy::shouldEnableHostTransfer(fmt, true, false, false, true, true, false, 1, 16, 1, 1, kHost, 512, 512));
        assert(!turnip_texture_policy::shouldEnableHostTransfer(fmt, true, false, false, false, false, false, 1, 16, 1, 1, kHost, 512, 512));
    }
}

void testSourceInvariants() {
    // B3-UMD: memory.cc never downgrades Storage::Private to Storage::Shared; Device.mm drains boCache & commandPool on pressure.
    const std::string memoryCc = readFile("userland/metal/backend/memory.cc");
    assert(memoryCc.find("storage == Storage::Private ? Storage::Shared") == std::string::npos);
    assert(memoryCc.find("case Storage::Sparse: return Cache::storageClasses;") != std::string::npos);
    const std::string deviceMm = readFile("userland/metal/driver/Device.mm");
    assert(deviceMm.find("adreno::drainBoCache(") != std::string::npos);
    assert(deviceMm.find("adreno::drainCommandPools(") != std::string::npos);

    // B9: Formats.mm twin() restores R8Unorm <-> R8Unorm_sRGB.
    const std::string formatsMm = readFile("userland/metal/driver/Formats.mm");
    assert(formatsMm.find("case MTLPixelFormatR8Unorm:") != std::string::npos);
    assert(formatsMm.find("case MTLPixelFormatR8Unorm_sRGB:") != std::string::npos);

    // C22: Release flags & nir_commands.h in build-macos.py.
    const std::string buildPy = readFile("userland/metal/build-macos.py");
    assert(buildPy.find("'CMAKE_BUILD_TYPE': 'Release'") != std::string::npos);
    assert(buildPy.find("'-DNS_BLOCK_ASSERTIONS=1'") != std::string::npos);
    assert(buildPy.find("'-fno-rtti'") != std::string::npos);
    assert(buildPy.find("Path('nir_commands.h')") != std::string::npos);

    // Capabilities: maxLineWidth=127.5 & supportsShaderBarycentricCoordinates=YES & macFeatureProfile=10003.
    const std::string capsMm = readFile("userland/metal/driver/Capabilities.mm");
    assert(capsMm.find(".maxLineWidth = 127.5") != std::string::npos);
    assert(capsMm.find("supportsShaderBarycentricCoordinates { return YES; }") != std::string::npos);
    assert(capsMm.find("macFeatureProfile = 10003") != std::string::npos);

    // Z74-E / B1: SP_FS_PREFETCH direct descriptor Set 2 (non-colliding with Set 1 TU_ATTACHMENTS_SET).
    const std::string abiH = readFile("userland/metal/shader_abi.h");
    assert(abiH.find("constexpr uint32_t attachmentSet = 1;") != std::string::npos);
    assert(abiH.find("constexpr uint32_t directPrefetchSet = 2;") != std::string::npos);
    const std::string deviceCc = readFile("userland/metal/backend/device.cc");
    const size_t limitsPos = deviceCc.find("d->limits = {");
    const size_t heapPos = deviceCc.find("!makeHeap(d)");
    assert(limitsPos != std::string::npos && heapPos != std::string::npos && limitsPos < heapPos);
    assert(deviceCc.find(".setLayoutCount = 3") != std::string::npos);
    const std::string heapCc = readFile("userland/metal/backend/heap.cc");
    assert(heapCc.find("copyDescriptors(") != std::string::npos);
    assert(heapCc.find("cachedDescriptor(") != std::string::npos);
    assert(heapCc.find("coherentInternalEnabled(d->limits.cachedMemory) ? Storage::Cached : Storage::Shared") != std::string::npos);
    const std::string recordCc = readFile("userland/metal/backend/record.cc");
    assert(recordCc.find("void bindDirectDescriptors(") != std::string::npos);
    assert(recordCc.find("shader::directPrefetchSet") != std::string::npos);
    const std::string drawsMm = readFile("userland/metal/driver/Draws.mm");
    assert(drawsMm.find("adreno::copyDescriptors(") != std::string::npos);
    assert(drawsMm.find("adreno::bindDirectDescriptors(") != std::string::npos);
    assert(drawsMm.find("_directTexSampDirty") != std::string::npos);
}

void testZ59AndZ69Fixes() {
    // 9bf2fb5f: Retirement uses kernel sleep + queue alarm, no submitNothing().
    const std::string retH = readFile("userland/metal/driver/Retirement.h");
    assert(retH.find("submitNothing") == std::string::npos);
    assert(retH.find("_timeline.sleep(next);") != std::string::npos);
    assert(retH.find("_timeline.ring();") != std::string::npos);
    const std::string subMm = readFile("userland/metal/driver/Submissions.mm");
    assert(subMm.find("submitNothing") == std::string::npos);
    assert(subMm.find("adreno::waitAny(gpu, queue, value, {alarm, 1})") != std::string::npos);
    // Preserve MUYU multi-segment doneValue UAF fix in Submissions.mm.
    assert(subMm.find("const uint64_t doneValue = value ? value : (one.first && state.submitted >= one.first ? state.submitted : 0);") != std::string::npos);

    // PR #794 & #784 + TurnipMetal v1.0.0 source checks in compiler/builtins.cpp.
    const std::string builtinsCpp = readFile("userland/metal/compiler/builtins.cpp");
    assert(builtinsCpp.find("case 0: return SCOPE_INVOCATION;") != std::string::npos);
    assert(builtinsCpp.find("default: return SCOPE_DEVICE;") != std::string::npos);
    assert(builtinsCpp.find("nir_copysign(b, like(b, x, 1), x)") != std::string::npos);

    // PR #809: NativeAdrenoRing::attached() acquire load + outer flush guardrail preserved.
    const std::string ringH = readFile("drivers/soc/gpu/drivers/Adreno740/NativeAdrenoRing.h");
    assert(ringH.find("bool attached() const {return __atomic_load_n(&attached_,__ATOMIC_ACQUIRE);}") != std::string::npos);
    const std::string ringCpp = readFile("drivers/soc/gpu/drivers/Adreno740/NativeAdrenoRing.cpp");
    assert(ringCpp.find("if(n)n=packet(words,n,RingFenceOpcode,&flush,1);") != std::string::npos);
    assert(ringCpp.find("if(n)n=packet(words,n,RingFenceOpcode,&invalidate7,1);") != std::string::npos);
    assert(ringCpp.find("if(n)n=packet(words,n,RingWaitForIdle,nullptr,0);") != std::string::npos);
}

void testP0P1CoreUpgrades() {
    // P0-4a: Draws.mm keeps both depth clamp & depth clip dynamic setters (Pipeline.mm enables both) + caches dynamic state.
    const std::string drawsMm = readFile("userland/metal/driver/Draws.mm");
    assert(drawsMm.find("vkCmdSetDepthClampEnableEXT(_commands, mode == MTLDepthClipModeClamp);") != std::string::npos);
    assert(drawsMm.find("vkCmdSetDepthClipEnableEXT(_commands, mode == MTLDepthClipModeClip);") != std::string::npos);
    assert(drawsMm.find("thread_local DynamicStateCache tlsDynState;") != std::string::npos);
    assert(drawsMm.find("tlsDynState.reset(_commands);") != std::string::npos);

    // P1-1: Texture.mm NMV3 UBWC skip rule unit tests (direct call into included header).
    assert(turnip_texture_policy::shouldSkipUbwcOnA735(true, true, false, 128, 128, 1));
    assert(!turnip_texture_policy::shouldSkipUbwcOnA735(true, true, false, 256, 128, 1));
    assert(!turnip_texture_policy::shouldSkipUbwcOnA735(false, true, false, 128, 128, 1));
    assert(turnip_texture_policy::shouldSkipUbwcOnA735(false, false, true, 512, 512, 1));
    assert(!turnip_texture_policy::shouldSkipUbwcOnA735(false, false, true, 513, 512, 1));
    assert(!turnip_texture_policy::shouldSkipUbwcOnA735(false, true, true, 256, 256, 1));
    assert(!turnip_texture_policy::shouldSkipUbwcOnA735(true, true, false, 64, 64, 4));

    // P1-2: Decoupled pass merge + rollback env + per-segment dirtyWrites narrowing.
    assert(renderpass::aggressiveMergeEnabled());
    const std::string mergeH = readFile("userland/metal/driver/RenderPassMerge.h");
    assert(mergeH.find("TURNIP_METAL_AGGRESSIVE_MERGE") != std::string::npos);
    const std::string cbMm = readFile("userland/metal/driver/CommandBuffer.mm");
    assert(cbMm.find("renderpass::aggressiveMergeEnabled()") != std::string::npos);
    const std::string recMm = readFile("userland/metal/driver/Recording.mm");
    assert(recMm.find("snapshotSegmentDirty(") != std::string::npos);
    assert(recMm.find("segState.segDirty[i]") != std::string::npos);
    assert(recMm.find("hasIndirectWrites = true;") == std::string::npos);

    // P1-4 micro-opts: nameSurfaces O(N) map (>16), Upkeep zeroed=false, RenderEncoder4 bounded pool.
    const std::string subMm = readFile("userland/metal/driver/Submissions.mm");
    assert(subMm.find("uses.size() <= 16") != std::string::npos);
    assert(subMm.find("std::unordered_map<VkDeviceMemory, size_t> index;") != std::string::npos);
    const std::string upkeepMm = readFile("userland/metal/driver/Upkeep.mm");
    assert(upkeepMm.find("adreno::coherentInternalEnabled(gpu->limits.cachedMemory) ? adreno::Storage::Cached : adreno::Storage::Shared") != std::string::npos);
    assert(upkeepMm.find("adreno::allocate(gpu, bytes, 4096, storage, &block.memory, false)") != std::string::npos);
    const std::string re4Mm = readFile("userland/metal/driver/metal4/RenderEncoder4.mm");
    assert(re4Mm.find("freePasses4().size() < 8") != std::string::npos);
    assert(re4Mm.find("freeParts4().size() < 16") != std::string::npos);
    assert(re4Mm.find("returnPass4(std::move(_pass));") != std::string::npos);
    assert(re4Mm.find("returnPart4(std::move(_part));") != std::string::npos);
}

void testWaveS1BoCacheAndSysmemFbFetch() {
    // Wave S1-1: BoCache 64 MiB single / 256 MiB WS cap / 8 s WS TTL / TURNIP_METAL_BOCACHE_MAX_MB + idle trim.
    const std::string boCacheH = readFile("userland/metal/backend/bo_cache.h");
    assert(boCacheH.find("maxBytes = 64ull << 20") != std::string::npos);
    assert(boCacheH.find("windowServerMaxBytes = 256ull << 20") != std::string::npos);
    assert(boCacheH.find("windowServerTtlNs = 8'000'000'000ull") != std::string::npos);
    const std::string deviceCc = readFile("userland/metal/backend/device.cc");
    assert(deviceCc.find("TURNIP_METAL_BOCACHE_MAX_MB") != std::string::npos);
    assert(deviceCc.find("boCache.configure(") != std::string::npos);
    const std::string deviceMm = readFile("userland/metal/driver/Device.mm");
    assert(deviceMm.find("adreno::pruneBoCache(") != std::string::npos);
    assert(deviceMm.find("adreno::boCacheNextTrimNs(") != std::string::npos);
    assert(deviceMm.find("trimOrphans(") != std::string::npos);
    const std::string memMm = readFile("userland/metal/driver/Memory.mm");
    assert(memMm.find("scheduleBoCacheTrim") != std::string::npos);

    // Wave S1-2 (+ 92b6cdc Draw-0 MTLLoadActionClear fix): mesa/0006 drops redundant WMW / WFM,
    // scopes CCU_CLEAN_DEPTH to DS reads, coalesces WFI with tu_emit_cache_flush_renderpass,
    // and restricts FD_CCU_CLEAN_BLIT_CACHE strictly to draw 0 (is_first_draw).
    const std::string patch0006 = readFile("userland/metal/mesa/0006-tu-Order-draws-whose-shader-reads-its-attachments.patch");
    assert(patch0006.find("if (clean_blit)") != std::string::npos);
    assert(patch0006.find("FD_CCU_CLEAN_BLIT_CACHE") != std::string::npos);
    assert(patch0006.find("CP_WAIT_MEM_WRITES") == std::string::npos);
    assert(patch0006.find("CP_WAIT_FOR_ME") == std::string::npos);
    assert(patch0006.find("if (reads_ds)") != std::string::npos);
    assert(patch0006.find("is_first_draw") != std::string::npos);
    assert(patch0006.find("tu_render_pass_state_merge") != std::string::npos);
}

}  // namespace

int main() {
    testB2RenderPassMerge();
    testC2AndC16Hazards();
    testC14RetirementAlarmWakeup();
    testB9HostTransfer();
    testSourceInvariants();
    testZ59AndZ69Fixes();
    testP0P1CoreUpgrades();
    testWaveS1BoCacheAndSysmemFbFetch();
    std::printf("PASS: test_metal_umd_fixes (B2, B3-UMD, B9, C2, C14-9bf2fb5f, C16, C22, Z59, Z69, P0-4a, P1-1..4, S1)\n");
    return 0;
}
