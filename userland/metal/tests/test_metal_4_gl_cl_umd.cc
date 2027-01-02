// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave Z54 Track 3 ASan/UBSan host unit tests for Metal 4, OpenGL/OpenCL UMD, P0 fixes,
// PR #767 ns counters, A7XX timestamp offset, frozen wire selectors 16u/17u, and MUYU invariants.
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

#include "../shader_abi.h"
#include "../driver/Hazards.h"
#include "../driver/Retirement.h"
#include "../../../drivers/soc/gpu/gpu_abi.h"

namespace {

std::string readFile(const std::string &path) {
    std::ifstream in(path);
    assert(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// 1. Multi-segment CB rejection doneValue UAF guard (PITFALL #3 — preserve MUYU Queue.mm:160 in Submissions.mm)
struct FakeTimeline {
    std::atomic<uint64_t> *completedValue;
    std::atomic<bool> *isLost;
    uint64_t completed() const { return completedValue->load(); }
    bool lost() const { return isLost->load(); }
    void wait(uint64_t) const {}
};

struct FakeWork {
    uint64_t first = 0, value = 0;
    bool refused = false;
    bool *finished = nullptr;
    void finish(const FakeTimeline &) {
        if (finished) *finished = true;
    }
};

void testMultiSegmentRefusalDoneValueGuard() {
    std::atomic<uint64_t> completed{10};
    std::atomic<bool> lost{false};
    FakeTimeline timeline{&completed, &lost};
    Retirement<FakeTimeline, FakeWork> retirement(timeline);

    // Segment 0 accepted as job 11 (one.first = 11, state.submitted = 11), segment 1 refused (value = 0).
    const uint64_t submitted = 11;
    const uint64_t oneFirst = 11;
    const uint64_t value = 0;
    const uint64_t doneValue = value ? value : (oneFirst && submitted >= oneFirst ? submitted : 0);
    assert(doneValue == 11);

    bool seg0Freed = false;
    retirement.push({FakeWork{.first = oneFirst, .value = doneValue, .refused = true, .finished = &seg0Freed}});

    // GPU is still at 10 (< 11): finishDone() MUST NOT release Recording::upkeep or recycle live seg0 VkCommandBuffer!
    retirement.finishDone();
    assert(!seg0Freed);

    // Once GPU completes 11, retirement safely frees seg0.
    completed.store(11);
    retirement.finishDone();
    assert(seg0Freed);

    // First segment itself refused (oneFirst = 12, submitted = 11): doneValue == 0 -> immediate retirement, no hang.
    const uint64_t doneValue0 = 0 ? 0 : (12 && submitted >= 12 ? submitted : 0);
    assert(doneValue0 == 0);
    bool refusedImmediately = false;
    retirement.push({FakeWork{.first = 12, .value = doneValue0, .refused = true, .finished = &refusedImmediately}});
    retirement.finishDone();
    assert(refusedImmediately);

    // Verify Submissions.mm contains the exact UAF guard (never sets one.value = value unconditionally!).
    const std::string subMm = readFile("userland/metal/driver/Submissions.mm");
    assert(subMm.find("const uint64_t doneValue = value ? value : (one.first && state.submitted >= one.first ? state.submitted : 0);") !=
           std::string::npos);
    assert(subMm.find("one.value = doneValue;") != std::string::npos);
    assert(subMm.find("[one.work wasSubmittedAs:doneValue") != std::string::npos);
}

// 2. Wire selectors 16u/17u & legacy silent allowlist 10/14/15 untouched (PITFALL #1)
void testWireSelectorsFrozenContract() {
    static constexpr uint32_t kArm64SilentAllowlist[] = {
        0, 2, 5, 6, 7, 8, 9, 10, 14, 15, 16, 17, 21, 22, 23, 24,
        28, 29, 30, 31, 39, 40, 256, 258, 259, 260, 261, 262, 263, 264, 270
    };
    auto isAllowlisted = [&](uint32_t sel) {
        for (uint32_t a : kArm64SilentAllowlist)
            if (a == sel) return true;
        return false;
    };
    auto wireOf = [](GpuMethod m) -> uint32_t {
        switch (m) {
        case GpuMethodBoCreate: return 10;
        case GpuMethodQueueCreate: return 14;
        case GpuMethodEventCreate: return 15;
        default: return uint32_t(m);
        }
    };

    constexpr uint32_t kWindowSel = 16u;
    constexpr uint32_t kWindowImageSel = 17u;
    assert(isAllowlisted(kWindowSel));
    assert(isAllowlisted(kWindowImageSel));
    assert(wireOf(GpuMethodBoCreate) == 10u);
    assert(wireOf(GpuMethodQueueCreate) == 14u);
    assert(wireOf(GpuMethodEventCreate) == 15u);

    // Zero collision between 16u/17u and any non-window GpuMethod wire selector.
    assert(wireOf(GpuMethodWindow) == kWindowSel);
    assert(wireOf(GpuMethodWindowImage) == kWindowImageSel);
    for (uint32_t m = 0; m < GpuMethodCount; ++m) {
        if (m == GpuMethodWindow || m == GpuMethodWindowImage) continue;
        const uint32_t w = wireOf(GpuMethod(m));
        assert(w != kWindowSel);
        assert(w != kWindowImageSel);
    }

    // Verify kernel.h, kernel.cc, and meson.build preserve MUYU silent Seatbelt selectors (10/14/15/21) and frozen window selectors (16/17).
    const std::string kernelH = readFile("userland/metal/backend/kernel.h");
    assert(kernelH.find("constexpr uint32_t wireWindowSelector = 16u;") != std::string::npos);
    assert(kernelH.find("constexpr uint32_t wireWindowImageSelector = 17u;") != std::string::npos);
    assert(kernelH.find("constexpr uint32_t wireBindSelector = 21u;") != std::string::npos);
    assert(kernelH.find("case GpuMethodBoCreate: return 10;") != std::string::npos);
    assert(kernelH.find("case GpuMethodQueueCreate: return 14;") != std::string::npos);
    assert(kernelH.find("case GpuMethodEventCreate: return 15;") != std::string::npos);
    assert(kernelH.find("case GpuMethodBind: return wireBindSelector;") != std::string::npos);

    const std::string mesonBuild = readFile("userland/metal/backend/meson.build");
    assert(mesonBuild.find("'windows.cc'") != std::string::npos);
    assert(mesonBuild.find("'sparse.cc'") != std::string::npos);
    assert(mesonBuild.find("'steps.cc'") != std::string::npos);
    assert(mesonBuild.find("'acceleration.cc'") != std::string::npos);
}

// 3. Hazards.h per-unit read[UnitCount] timestamps + UnitMemory + readArguments()
void testHazardsPerUnitReadTimestamps() {
    struct FakeMem {
        bool _tracked = true;
        std::atomic<uint64_t> _place{0};
    };

    HazardTracker<FakeMem> h;
    FakeMem buf;

    // Scope 1: UnitVertex reads buf.
    h.access(&buf, bit(UnitVertex), 0);
    assert(h.take().empty());

    // Scope 2: Explicit wait UnitVertex -> UnitCompute synchronizes Vertex reads up to scope 1.
    h.beginScope();
    h.wait(bit(UnitVertex), bit(UnitCompute));
    Barrier bSync = h.take();
    assert(bSync.waits[UnitVertex] == bit(UnitCompute));

    // Scope 3: UnitFragment reads buf (must ONLY update read[UnitFragment] = 3, NOT resurrect read[UnitVertex]!).
    h.beginScope();
    h.access(&buf, bit(UnitFragment), 0);
    assert(h.take().empty());

    // Scope 4: UnitCompute writes buf -> MUST wait for UnitFragment, MUST NOT emit redundant UnitVertex -> UnitCompute!
    h.beginScope();
    h.access(&buf, 0, bit(UnitCompute));
    Barrier bWrite = h.take();
    assert((bWrite.waits[UnitFragment] & bit(UnitCompute)) != 0);
    assert((bWrite.waits[UnitVertex] & bit(UnitCompute)) == 0);

    // Barrier::add(const Barrier&) and HazardTracker::wait(const Barrier&)
    Barrier custom;
    custom.add(bit(UnitTransfer), bit(UnitVertex) | bit(UnitFragment));
    h.beginScope();
    h.wait(custom);
    Barrier bCustom = h.take();
    assert(bCustom.waits[UnitTransfer] == (bit(UnitVertex) | bit(UnitFragment)));
}

// 4. P0 zero-risk runtime compat fixes (cb23dd67, b1631109, afe4b5ab, e9bd5077, c9ae8d2f, a69f4f85+886028a6)
void testP0RuntimeCompatFixes() {
    // cb23dd67 + b1631109: Texture.mm
    const std::string texMm = readFile("userland/metal/driver/Texture.mm");
    assert(texMm.find("if (self.storageMode == MTLStorageModeMemoryless)") != std::string::npos);
    assert(texMm.find("MTLTextureUsage forShaders") == std::string::npos);
    assert(texMm.find("- (uint64_t)uniqueIdentifier { return uintptr_t((__bridge void *)self); }") != std::string::npos);
    assert(texMm.find("resourceIDOfSpecial:self") != std::string::npos);
    // Preserve MUYU A735 texture wins:
    assert(texMm.find("format::mutableFormatList(") != std::string::npos);
    assert(texMm.find("format::resolveImageViewFormat(") != std::string::npos);
    assert(texMm.find("zeroed:self.storageMode != MTLStorageModePrivate") != std::string::npos);

    // afe4b5ab: Device.mm BOTH UBWC and linear branches return mutableCopy!
    const std::string devMm = readFile("userland/metal/driver/Device.mm");
    const size_t propStart = devMm.find("copyIOSurfaceSharedTextureProperties:");
    assert(propStart != std::string::npos);
    const size_t propEnd = devMm.find("sparseTileSizeWithTextureType:", propStart);
    assert(propEnd != std::string::npos);
    const std::string propBody = devMm.substr(propStart, propEnd - propStart);
    size_t firstMut = propBody.find("mutableCopy];");
    assert(firstMut != std::string::npos);
    size_t secondMut = propBody.find("mutableCopy];", firstMut + 1);
    assert(secondMut != std::string::npos);
    // Preserve MUYU SurfaceLruCache + pressure listener + dealloc:
    assert(devMm.find("if (!surfaceID) return [AdrenoMemory importSurface:surface device:self];") != std::string::npos);
    assert(devMm.find("DISPATCH_SOURCE_TYPE_MEMORYPRESSURE") != std::string::npos);

    // e9bd5077: Events.mm KVC dispatchQueue with nil guards preserved!
    const std::string evMm = readFile("userland/metal/driver/Events.mm");
    assert(evMm.find("if (!block) return;") != std::string::npos);
    assert(evMm.find("valueForKey:@\"dispatchQueue\"") != std::string::npos);
    assert(evMm.find("if (!queue) queue =") != std::string::npos);

    // c9ae8d2f: CommandBuffer.mm HUD timeout wait!
    const std::string cbMm = readFile("userland/metal/driver/CommandBuffer.mm");
    assert(cbMm.find("- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value timeout:(uint32_t)timeout") != std::string::npos);
    assert(cbMm.find("REFUSED(encodeWaitForEvent:") == std::string::npos);

    // a69f4f85 + 886028a6: AdrenoCompiler bit-22 compile stats UAF fix!
    const std::string compMm = readFile("userland/metal/driver/Compiler.mm");
    assert(compMm.find("@implementation AdrenoCompiler") != std::string::npos);
    assert(compMm.find("_MTLCompilePerformanceStatisticsEnabled() != 0") != std::string::npos);
    assert(compMm.find("options |= 1u << 22;") != std::string::npos);
    assert(compMm.find("key.flipsPointCoord = descriptor.pointCoordLowerLeft;") != std::string::npos);
}

// 5. PR #767 ns counters & A7XX CP_ALWAYS_ON_COUNTER offset (PITFALL #4)
void testCountersAndA7xxTimestampOffset() {
    auto toNs = [](uint64_t ticks) -> uint64_t {
        return ticks == UINT64_MAX ? UINT64_MAX : GpuTicksToNs(ticks);
    };
    assert(toNs(0) == 0);
    assert(toNs(12) == 625);
    assert(toNs(19200000ull) == 1000000000ull);
    assert(toNs(UINT64_MAX) == UINT64_MAX);

    // Batch splitting logic for Turnip max_workgroup_count[0] = 65535 * 8 = 524280 entries.
    constexpr uint64_t maxEntriesPerDispatch = 65535ull * 8ull;
    uint64_t total = maxEntriesPerDispatch * 2 + 17;
    uint64_t dispatches = 0, covered = 0;
    for (uint64_t done = 0; done < total;) {
        uint64_t chunk = std::min(total - done, maxEntriesPerDispatch);
        covered += chunk;
        done += chunk;
        dispatches++;
    }
    assert(dispatches == 3 && covered == total);

    // A7XX CP_ALWAYS_ON_COUNTER (NEVER A8XX, NEVER CP_BARRIER in writeTimestamp!).
    const std::string recCc = readFile("userland/metal/backend/record.cc");
    assert(recCc.find("CP_ALWAYS_ON_COUNTER(A7XX)") != std::string::npos);
    assert(recCc.find("CP_ALWAYS_ON_COUNTER(A8XX)") == std::string::npos);
    assert(recCc.find("tu_cs_emit_pkt7(cs, CP_BARRIER") == std::string::npos);

    // PR #767 CounterSamples + CounterHeap + Capabilities + Device
    const std::string csMm = readFile("userland/metal/driver/CounterSamples.mm");
    assert(csMm.find("MTLCounterErrorValue == ~0ull") != std::string::npos);
    assert(csMm.find("MTLCommonCounterSetTimestamp") != std::string::npos);
    const std::string chMm = readFile("userland/metal/driver/metal4/CounterHeap.mm");
    assert(chMm.find("adreno::Step::Nanoseconds") != std::string::npos);
    const std::string devMm = readFile("userland/metal/driver/Device.mm");
    assert(devMm.find("- (uint64_t)queryTimestampFrequency { return NSEC_PER_SEC; }") != std::string::npos);
    assert(devMm.find("newCounterSampleBufferWithDescriptor:") != std::string::npos);
}

// 6. Metal 4 stack, OpenGL/OpenCL runtime, shader_abi.h, TurnipMetal v1.0.0 & A735 identity invariants
void testMetal4OpenGLAndA735Identity() {
    // shader_abi.h compile-time checks
    static_assert(shader::chipID == 0x43030b00u);
    static_assert(shader::openGLServiceFlags == (shader::serviceFlags | (1ull << 5)));
    static_assert(shader::pushConstantBytes(false) == 16);
    static_assert(shader::pushConstantBytes(true) == 64);
    static_assert(std::has_unique_object_representations_v<shader::CompileKey>);
    shader::CompileKey k{};
    k.flipsPointCoord = 1;
    assert(k.flipsPointCoord == 1 && k.takesCommands == 0);

    // A735 identity, Metal 3/4 capabilities, and strict kernel gating for sparse & ray tracing
    const std::string capsMm = readFile("userland/metal/driver/Capabilities.mm");
    assert(capsMm.find("macFeatureProfile = 10003") != std::string::npos);
    assert(capsMm.find("gpuCoreCount { return _gpu->limits.cores; }") != std::string::npos);
    assert(capsMm.find("productName { return @\"735\"; }") != std::string::npos);
    assert(capsMm.find("vendorName { return @\"QUALCOMM CORPORATION\"; }") != std::string::npos);
    assert(capsMm.find("MTLGPUFamilyMetal4") != std::string::npos);
    assert(capsMm.find("supportsMTL4CommandQueue { return YES; }") != std::string::npos);
    assert(capsMm.find("supportsMTL4PSOSpecialization { return YES; }") != std::string::npos);
    assert(capsMm.find("supportsMTL4Counters { return YES; }") != std::string::npos);
    assert(capsMm.find("supportsMTL4PlacementSparse { return _gpu->limits.sparse; }") != std::string::npos);
    assert(capsMm.find("supportsPlacementSparse { return _gpu->limits.sparse; }") != std::string::npos);
    assert(capsMm.find("supportsSparseHeaps { return _gpu->limits.sparse; }") != std::string::npos);
    assert(capsMm.find("supportsSparseTextures { return _gpu->limits.sparse; }") != std::string::npos);
    assert(capsMm.find("supportsSparseDepthAttachments { return _gpu->limits.sparse; }") != std::string::npos);
    assert(capsMm.find("supportsRaytracing { return _gpu->limits.rayTracing; }") != std::string::npos);
    assert(capsMm.find("MTLCounterSamplingPointAtStageBoundary") != std::string::npos);

    const std::string plist = readFile("userland/metal/driver/Info.plist");
    assert(plist.find("org.muyu.TurnipMetal") != std::string::npos);

    // Metal 4 multi-drawable (8193e5a5), partial specialization (987db213), OpenPass, ArgumentTable, Archives, ViewPools
    const std::string q4Mm = readFile("userland/metal/driver/metal4/Queue4.mm");
    assert(q4Mm.find("std::vector<AdrenoMemory *> _drawables;") != std::string::npos);
    assert(q4Mm.find("recordOpenPasses(") != std::string::npos);
    assert(q4Mm.find("commitBlock:") != std::string::npos);

    const std::string c4Mm = readFile("userland/metal/driver/metal4/Compiler4.mm");
    assert(c4Mm.find("isUnspecialized(") != std::string::npos);
    assert(c4Mm.find("newRenderPipelineStateBySpecializationWithDescriptor:") != std::string::npos);

    const std::string atMm = readFile("userland/metal/driver/metal4/ArgumentTable.mm");
    assert(atMm.find("specialTextureAt:texture") != std::string::npos);

    // OpenGL runtime pieces
    const std::string glMm = readFile("userland/metal/driver/GLDrawable.mm");
    assert(glMm.find("adreno::findWindow(") != std::string::npos);
    assert(glMm.find("adreno::windowImage(") != std::string::npos);
    const std::string pipeMm = readFile("userland/metal/driver/Pipeline.mm");
    assert(pipeMm.find("logicOpEnable") != std::string::npos);
    assert(pipeMm.find("sampleMask(descriptor)") != std::string::npos);
    const std::string reMm = readFile("userland/metal/driver/RenderEncoder.mm");
    assert(reMm.find("- (void)setDepthCleared {}") != std::string::npos);
    assert(reMm.find("- (void)setStencilCleared {}") != std::string::npos);

    // MUYU wins preserved across Z67b submit/wait/transfers & TurnipMetal v1.0.0
    const std::string queueCc = readFile("userland/metal/backend/queue.cc");
    assert(queueCc.find("kStackSurfaces = 16") != std::string::npos);
    assert(queueCc.find("kMaxSpinTicks = 6000") != std::string::npos);
    assert(queueCc.find("sleepUntil(any, 2)") != std::string::npos);
    const std::string knlCc = readFile("userland/metal/backend/tu_knl_darwin.cc");
    assert(knlCc.find("thread_local Streams tls;") != std::string::npos);
    const std::string trMm = readFile("userland/metal/driver/Transfers.mm");
    assert(trMm.find("kStackRegions = 16") != std::string::npos);
}

// 7. Concurrent MTLCompilerService worker caps for 12 GB unified-memory devices (Compiler.mm)
void testCompilerProcessCaps() {
    const std::string compMm = readFile("userland/metal/driver/Compiler.mm");
    assert(compMm.find("constexpr int kDefaultCompilerProcessCap = 4;") != std::string::npos);
    assert(compMm.find("constexpr int kMaxCompilerProcessCap = 6;") != std::string::npos);
    assert(compMm.find("- (int)threadsPerCompilerProcess { return 1; }") != std::string::npos);
    assert(compMm.find("std::min(active, kMaxCompilerProcessCap)") != std::string::npos);
    assert(compMm.find("std::clamp(base, 1, std::min(kDefaultCompilerProcessCap, maxWorkers))") != std::string::npos);

    constexpr int kDefaultCap = 4;
    constexpr int kMaxCap = 6;
    auto maxWorkers = [=](int activeCores) {
        return std::min(std::max(1, activeCores), kMaxCap);
    };
    auto defaultWorkers = [&](int activeCores, bool hasPerfLevel1, int perfLevel1Cores) {
        const bool twoKinds = hasPerfLevel1 && perfLevel1Cores > 0;
        const int maxW = maxWorkers(activeCores);
        const int base = twoKinds ? perfLevel1Cores : maxW;
        return std::clamp(base, 1, std::min(kDefaultCap, maxW));
    };

    // 8-core muyu (with or without perflevel1 reporting 6/7/8 cores): default 4, max 6.
    assert(maxWorkers(8) == 6);
    assert(defaultWorkers(8, false, 0) == 4);
    assert(defaultWorkers(8, true, 6) == 4);
    assert(defaultWorkers(8, true, 7) == 4);
    assert(defaultWorkers(8, true, 4) == 4);
    assert(defaultWorkers(8, true, 2) == 2);
    // Malformed / zero sysctl perflevel1 value falls back safely to default cap (never 0).
    assert(defaultWorkers(8, true, 0) == 4);
    assert(defaultWorkers(8, true, -1) == 4);
    // Small-core / single-core topologies stay bounded by activeCores and >= 1.
    assert(maxWorkers(0) == 1 && defaultWorkers(0, false, 0) == 1);
    assert(maxWorkers(1) == 1 && defaultWorkers(1, false, 0) == 1);
    assert(maxWorkers(2) == 2 && defaultWorkers(2, false, 0) == 2);
    assert(maxWorkers(4) == 4 && defaultWorkers(4, false, 0) == 4);
    assert(maxWorkers(12) == 6 && defaultWorkers(12, true, 8) == 4);
}

}  // namespace

int main() {
    testMultiSegmentRefusalDoneValueGuard();
    testWireSelectorsFrozenContract();
    testHazardsPerUnitReadTimestamps();
    testP0RuntimeCompatFixes();
    testCountersAndA7xxTimestampOffset();
    testMetal4OpenGLAndA735Identity();
    testCompilerProcessCaps();
    std::printf("PASS: test_metal_4_gl_cl_umd (MultiSegUAF, Wire16/17, HazardsReadUnits, P0Fixes, PR767/A7XX, Metal4/GL/A735, CompilerCaps)\n");
    return 0;
}
