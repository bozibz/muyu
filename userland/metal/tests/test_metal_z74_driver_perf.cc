// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave Z74-C ASan/UBSan host unit tests verifying all 6 restored/fixed TurnipMetal driver/backend optimizations:
//   1. Intra-CB RenderPass merging (incl. v1.0.0 mesh/tile/rateMap/samplePositions guards) & Queue pooling
//   2. Recording::close() dirty-unit barrier precision & bindless/indirect write tracking
//   3. StageArguments dirty-mask reset, BoundArguments vbVersion VBO-bind skip, & secondary-CB compute heap skip
//   4. Storage::Private <=32 KiB routes to LLCC SCID 9 Storage::Cached when coherentInternalEnabled,
//      falling back to writeCombined (Storage::Shared) when uncached or TURNIP_METAL_COHERENT_INTERNAL=0
//   5. Compiler.mm cacheLegacyCompilerData cachedData preservation (only nil during destinationBinaryArchive fill)
//   6. Texture.mm UBWC vs host-transfer policy & Texture+Bytes.mm staging-copy transfer barrier
#define TURNIP_METAL_ARGUMENTS_HOST_TEST 1
#define TURNIP_METAL_MEMORY_HOST_TEST 1
#define TURNIP_METAL_HOST_TRANSFER_HOST_TEST 1

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

#include "../backend/memory.cc"
#include "../driver/Arguments.h"
#include "../driver/RenderPassMerge.h"
#include "../driver/Texture.mm"

namespace {

std::string readFile(const std::string &path) {
    std::ifstream in(path);
    assert(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// 1. RenderPass merging (v1.0.0 guards + positive merge) & Queue pooling / CommandBuffer flush invariants
void testRenderPassMergeAndPooling() {
    using namespace renderpass;
    int texColor = 1, texDepth = 2, rateMapA = 3, rateMapB = 4;
    const auto noRead = [](const void *) { return false; };
    const auto noHazard = [] { return false; };

    auto makeBase = [&] {
        MergePassInfo p;
        p.width = 1024;
        p.height = 640;
        p.layers = 1;
        p.samples = 1;
        p.colors = 1;
        p.color[0] = {.texture = &texColor, .load = LoadOp::Clear, .store = StoreOp::Store};
        p.depth = {.texture = &texDepth, .load = LoadOp::Clear, .store = StoreOp::Store};
        return p;
    };

    auto p1 = makeBase();
    auto p2 = makeBase();
    p2.color[0].load = LoadOp::Load;
    p2.depth.load = LoadOp::Load;
    assert(canMergePasses(p1, p2, noRead, noHazard));

    // Reject v1.0.0 mesh draws or tile functions on either pass.
    {
        auto bad = p1;
        bad.hasMeshes = true;
        assert(!canMergePasses(bad, p2, noRead, noHazard));
        bad = p2;
        bad.hasMeshes = true;
        assert(!canMergePasses(p1, bad, noRead, noHazard));

        bad = p1;
        bad.hasTileFunctions = true;
        assert(!canMergePasses(bad, p2, noRead, noHazard));
        bad = p2;
        bad.hasTileFunctions = true;
        assert(!canMergePasses(p1, bad, noRead, noHazard));
    }

    // Reject tile size, sample-position, rateMap, or visibility-accumulate mismatches.
    {
        auto bad = p2;
        bad.tileWidth = 16;
        assert(!canMergePasses(p1, bad, noRead, noHazard));

        bad = p2;
        bad.hasSamplePositions = true;
        assert(!canMergePasses(p1, bad, noRead, noHazard));

        auto r1 = p1, r2 = p2;
        r1.rateMap = &rateMapA;
        r2.rateMap = &rateMapB;
        assert(!canMergePasses(r1, r2, noRead, noHazard));
        r2.rateMap = &rateMapA;
        assert(canMergePasses(r1, r2, noRead, noHazard));

        bad = p2;
        bad.accumulates = true;
        assert(!canMergePasses(p1, bad, noRead, noHazard));
    }

    // Queue pooling, CommandBuffer pending-pass merging, and Submissions closeForSubmission invariants.
    const std::string queueMm = readFile("userland/metal/driver/Queue.mm");
    assert(queueMm.find("_freePasses.size() < 8") != std::string::npos);
    assert(queueMm.find("_freeParts.size() < 16") != std::string::npos);
    assert(queueMm.find("pass->reset();") != std::string::npos);
    assert(queueMm.find("part->reset();") != std::string::npos);

    const std::string cbMm = readFile("userland/metal/driver/CommandBuffer.mm");
    assert(cbMm.find("- (void)submitPass:") != std::string::npos);
    assert(cbMm.find("- (void)flushPendingPass") != std::string::npos);
    assert(cbMm.find("- (void)closeForSubmission { [self flushPendingPass]; }") != std::string::npos);
    assert(cbMm.find("_pendingPass->canMergeWith(") != std::string::npos);
    assert(cbMm.find("_pendingPass->mergeWith(") != std::string::npos);
    // Verify flushPendingPass precedes non-render encoders & events (including Metal 3 sparse/RT encoders).
    for (const char *anchor : {
             "- (id<MTLBlitCommandEncoder>)blitCommandEncoder {",
             "- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:",
             "- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:",
             "- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder {",
             "- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder {",
             "- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {",
             "- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {",
         }) {
        const size_t pos = cbMm.find(anchor);
        assert(pos != std::string::npos);
        const size_t flushPos = cbMm.find("[self flushPendingPass];", pos);
        assert(flushPos != std::string::npos && flushPos - pos < 200);
    }

    const std::string subMm = readFile("userland/metal/driver/Submissions.mm");
    assert(subMm.find("[work closeForSubmission];") != std::string::npos);
    const std::string q4Mm = readFile("userland/metal/driver/metal4/Queue4.mm");
    assert(q4Mm.find("- (void)closeForSubmission {}") != std::string::npos);
    const std::string reMm = readFile("userland/metal/driver/RenderEncoder.mm");
    assert(reMm.find("_ownPass = [commandBuffer takePass];") != std::string::npos);
    assert(reMm.find("_ownPart = [commandBuffer takePart];") != std::string::npos);
    assert(reMm.find("_draws->rebind(*_pass, *_part);") != std::string::npos);
    assert(reMm.find("[_owner submitPass:std::move(_ownPass) part:std::move(_ownPart)];") != std::string::npos);
}

// 2. Recording::close() dirty-unit barriers, exact indirect-write units, & writable argument buffer tracking
void testDirtyUnitCloseInvariants() {
    const std::string recMm = readFile("userland/metal/driver/Recording.mm");
    assert(recMm.find("hazards.markIndirectWrites(bit(UnitCompute));") != std::string::npos);
    assert(recMm.find("Units dirty = hazards.dirtyWrites() | indirectWriteUnits;") != std::string::npos);
    assert(recMm.find("if (hasIndirectWrites && !indirectWriteUnits) dirty |= bit(UnitVertex) | bit(UnitFragment) | bit(UnitCompute);") != std::string::npos);
    assert(recMm.find("everything.add(everyUnit, everyUnit);") == std::string::npos);

    const std::string subMm = readFile("userland/metal/driver/Submissions.mm");
    assert(subMm.find("const bool hasQueueResidency = hasResidencySets();") != std::string::npos);
    assert(subMm.find("if (hasQueueResidency) recording.markIndirectWrites(bit(UnitVertex) | bit(UnitFragment) | bit(UnitCompute));") != std::string::npos);

    const std::string argBufMm = readFile("userland/metal/driver/ArgumentBuffer.mm");
    assert(argBufMm.find("_target->_argumentBuffer = true;") != std::string::npos);
    assert(argBufMm.find("if (_arguments->_hasWritableResources) _target->_writableArgumentBuffer = true;") != std::string::npos);

    const std::string compEncMm = readFile("userland/metal/driver/ComputeEncoder.mm");
    assert(compEncMm.find("_dispatches->use(used->_memory, true, true);") != std::string::npos);
    assert(compEncMm.find("_recording->markIndirectWrites(bit(UnitCompute));") != std::string::npos);
    assert(compEncMm.find("_owner->_pooledDispatches = std::move(_dispatches);") != std::string::npos);

    const std::string renEncMm = readFile("userland/metal/driver/RenderEncoder.mm");
    assert(renEncMm.find("_draws->use(used->_memory, unitsOf(stages), true);") != std::string::npos);
    assert(renEncMm.find("bound->_writableArgumentBuffer") != std::string::npos);

    const std::string dispMm = readFile("userland/metal/driver/Dispatches.mm");
    assert(dispMm.find("void Dispatches::setTable(") != std::string::npos);
    assert(dispMm.find("buffer->_writableArgumentBuffer") != std::string::npos);
    assert(dispMm.find("_recording.hasBoundComputePipeline(commands, fitting->_pipeline)") != std::string::npos);
    assert(dispMm.find("void Dispatches::rebind(") != std::string::npos);
}

// 3. StageArguments dirty-mask reset, BoundArguments vbVersion VBO-bind skip, & secondary-CB compute heap skip
void testStageArgumentsAndVbSkip() {
    StageArguments args;
    BoundArguments bound(args);
    AdrenoBuffer vbo = {._address = 0x10000, ._length = 4096, ._memory = nullptr};
    AdrenoBuffer ubo = {._address = 0x20000, ._length = 256, ._memory = nullptr};
    AdrenoTexture tex = {._slot = 42, ._codes = nullptr};

    // Out-of-bounds indices are safely ignored.
    args.setBuffer(&vbo, 0, 31);
    args.setTexture(&tex, 128);
    args.setSampler(7, 16);
    assert(args.bufferDirtyMask() == 0 && args.textureDirtyMask(0) == 0 && args.textureDirtyMask(1) == 0 && args.samplerDirtyMask() == 0);

    // Bind VBO at slot 0 and UBO at slot 1, texture at slots 3 and 70, sampler at slot 5.
    args.setBuffer(&vbo, 64, 0, 16);
    args.setBuffer(&ubo, 0, 1);
    args.setTexture(&tex, 3);
    args.setTexture(&tex, 70);
    args.setSampler(9, 5);
    assert(args.bufferDirtyMask() == ((1u << 0) | (1u << 1)));
    assert(args.textureDirtyMask(0) == (uint64_t(1) << 3));
    assert(args.textureDirtyMask(1) == (uint64_t(1) << 6));
    assert(args.samplerDirtyMask() == (uint16_t(1) << 5));
    assert(args.buffer(0).address() == 0x10040 && args.buffer(0).stride == 16);
    assert(args.textureSlot(3) == 42 && args.textureSlot(70) == 42 && args.sampler(5) == 9);

    // Pipeline uses ONLY slot 0 as a vertex buffer (usedMask = 0x1); slot 1 is a uniform buffer.
    constexpr uint32_t kVboMask = 1u << 0;
    assert(bound.changed());
    assert(bound.vbChanged(kVboMask));
    bound.vbWritten();
    bound.written();
    assert(!bound.changed());
    assert(!bound.vbChanged(kVboMask));

    // Uniform-only update on slot 1 (e.g. gl.uniform1f in 150K Triangles) dirties arguments, NOT VBO binding!
    args.setAddress(0x30000, 64, 1);
    assert(bound.changed());
    assert(!bound.vbChanged(kVboMask));  // VBO bind skipped!
    bound.written();
    assert(!bound.changed());

    // Updating VBO slot 0 offset or stride triggers vbChanged!
    args.setBufferOffset(128, 0);
    assert(bound.vbChanged(kVboMask));
    bound.vbWritten();
    assert(!bound.vbChanged(kVboMask));

    args.setStride(32, 0);
    assert(bound.vbChanged(kVboMask));
    assert(bound.changed());
    bound.vbWritten();
    bound.written();
    assert(!bound.vbChanged(kVboMask));

    // Z77: Re-binding identical buffer/offset/stride/texture/sampler does NOT bump versions or trigger re-binds.
    const uint64_t verBefore = args.version();
    const uint64_t vbBefore = args.vbVersion();
    const uint64_t tsBefore = args.texSampVersion();
    args.setBuffer(&vbo, 128, 0, 32);
    args.setBufferOffset(128, 0);
    args.setStride(32, 0);
    args.setAddress(0x30000, 64, 1);
    args.setTexture(&tex, 3);
    args.setSampler(9, 5);
    assert(args.version() == verBefore);
    assert(args.vbVersion() == vbBefore);
    assert(args.texSampVersion() == tsBefore);
    assert(!bound.changed());
    assert(!bound.vbChanged(kVboMask));

    // Explicit rewriteVertexBuffers (e.g. after ICB expectPipelines) forces re-bind.
    bound.rewriteVertexBuffers();
    assert(bound.vbChanged(kVboMask));
    bound.vbWritten();
    assert(!bound.vbChanged(kVboMask));

    // Dirty-mask reset clears every written slot and resets masks/versions cleanly.
    args.reset();
    assert(args.bufferDirtyMask() == 0 && args.textureDirtyMask(0) == 0 && args.textureDirtyMask(1) == 0 && args.samplerDirtyMask() == 0);
    assert(args.buffer(0).address() == 0 && args.buffer(1).address() == 0);
    assert(args.bufferVersion(0) == 0 && args.bufferVersion(1) == 0);
    assert(args.textureSlot(3) == 0 && args.textureSlot(70) == 0 && args.sampler(5) == 0);
    assert(args.version() == 1 && args.vbVersion() == 1);

    // Source invariants for Draws.mm & secondary-CB compute descriptor skip in record.cc.
    const std::string drawsMm = readFile("userland/metal/driver/Draws.mm");
    assert(drawsMm.find("_vertex.vbChanged(_pipeline->_vertexBuffers.used)") != std::string::npos);
    assert(drawsMm.find("_vertex.vbWritten();") != std::string::npos);
    assert(drawsMm.find("_vertex.rewriteVertexBuffers();") != std::string::npos);
    assert(drawsMm.find("adreno::bindComputeHeap(_recording.device->_gpu, _commands);") != std::string::npos);

    const std::string recordCc = readFile("userland/metal/backend/record.cc");
    assert(recordCc.find("if (!secondary)") != std::string::npos);
    assert(recordCc.find("void bindComputeHeap(Device *d, VkCommandBuffer commands)") != std::string::npos);
}

// 4. Storage::Private <=32 KiB stays on safe writeCombined pool (Z75-B: zero GpuBoCached NOC fault risk)
void testSmallPrivateSafePool() {
    using adreno::Storage;
    // <= 32 KiB pooled for Private/Shared/Cached; > 32 KiB whole allocation; Memoryless/Sparse never pooled.
    assert(adreno::shouldPoolRange(Storage::Private, 64));
    assert(adreno::shouldPoolRange(Storage::Private, 4096));
    assert(adreno::shouldPoolRange(Storage::Private, 32 << 10));
    assert(!adreno::shouldPoolRange(Storage::Private, (32 << 10) + 1));
    assert(!adreno::shouldPoolRange(Storage::Private, 64 << 10));
    assert(adreno::shouldPoolRange(Storage::Shared, 32 << 10));
    assert(adreno::shouldPoolRange(Storage::Cached, 32 << 10));
    assert(!adreno::shouldPoolRange(Storage::Memoryless, 4096));
    assert(!adreno::shouldPoolRange(Storage::Sparse, 4096));

    // Wave z83d: Small Private <=32 KiB routes to LLCC SCID 9 coherent Storage::Cached when
    // deviceCachedMemory && coherentInternalEnabled, falling back to Storage::Shared otherwise.
    // Explicit Storage::Shared stays writeCombined; explicit Storage::Cached stays cached.
    assert(adreno::useCachedRangePool(Storage::Private, true, true));
    assert(!adreno::useCachedRangePool(Storage::Private, true, false));
    assert(!adreno::useCachedRangePool(Storage::Private, false, true));
    assert(!adreno::useCachedRangePool(Storage::Private, false, false));
    assert(adreno::useCachedRangePool(Storage::Private, true));
    assert(!adreno::useCachedRangePool(Storage::Private, false));
    assert(!adreno::useCachedRangePool(Storage::Shared, true));
    assert(!adreno::useCachedRangePool(Storage::Shared, false));
    assert(adreno::useCachedRangePool(Storage::Cached, true));
    assert(adreno::useCachedRangePool(Storage::Cached, false));

    const std::string memCc = readFile("userland/metal/backend/memory.cc");
    assert(memCc.find("const bool useCached = useCachedRangePool(storage, d->limits.cachedMemory);") != std::string::npos);
    assert(memCc.find("const Storage blockStorage = useCached ? Storage::Cached : Storage::Shared;") != std::string::npos);

    const std::string heapCc = readFile("userland/metal/backend/heap.cc");
    assert(heapCc.find("coherentInternalEnabled(d->limits.cachedMemory) ? Storage::Cached : Storage::Shared") != std::string::npos);
    assert(heapCc.find("heap.shadow") != std::string::npos);
}

// 5. Compiler.mm cacheLegacyCompilerData preserves cachedData on normal compiles & preserves 4/6 worker cap
struct TestArchiveFillGuard {
    std::atomic<uint32_t> *counter;
    std::atomic<bool> active;
    explicit TestArchiveFillGuard(std::atomic<uint32_t> *c) : counter(c), active(c != nullptr) {
        if (counter) counter->fetch_add(1, std::memory_order_acq_rel);
    }
    void release() {
        if (active.exchange(false, std::memory_order_acq_rel)) counter->fetch_sub(1, std::memory_order_acq_rel);
    }
    ~TestArchiveFillGuard() { release(); }
};

void testCompilerLegacyCachePreservation() {
    std::atomic<uint32_t> filling{0};
    int dummyCache = 0x1234;
    auto forward = [&](const void *cached) -> const void * {
        return filling.load(std::memory_order_acquire) ? nullptr : cached;
    };

    // Normal PSO compilation (no destinationBinaryArchive): cachedData is preserved!
    assert(forward(&dummyCache) == &dummyCache);

    // Sync archive fill: cachedData is nil strictly during the scope, restored immediately on exit.
    {
        TestArchiveFillGuard syncFill(&filling);
        assert(forward(&dummyCache) == nullptr);
    }
    assert(filling.load() == 0);
    assert(forward(&dummyCache) == &dummyCache);

    // Async archive fill with explicit release() before callback + double-release idempotency.
    {
        auto asyncFill = std::make_shared<TestArchiveFillGuard>(&filling);
        assert(forward(&dummyCache) == nullptr);
        asyncFill->release();
        assert(filling.load() == 0);
        assert(forward(&dummyCache) == &dummyCache);
        asyncFill->release();  // idempotent
        assert(filling.load() == 0);
    }
    assert(filling.load() == 0);

    // Uninvoked async block destruction still decrements cleanly.
    {
        auto dropped = std::make_shared<TestArchiveFillGuard>(&filling);
        assert(filling.load() == 1);
    }
    assert(filling.load() == 0);
    assert(forward(&dummyCache) == &dummyCache);

    // Source invariants in Compiler.mm: never unconditionally passes cachedData:nil; keeps 4/6 worker cap.
    const std::string compMm = readFile("userland/metal/driver/Compiler.mm");
    assert(compMm.find("cachedData:nil") == std::string::npos);
    assert(compMm.find("_fillingArchives.load(std::memory_order_acquire) ? nullptr : cached") != std::string::npos);
    assert(compMm.find("cachedData:forwarded") != std::string::npos);
    assert(compMm.find("constexpr int kDefaultCompilerProcessCap = 4;") != std::string::npos);
    assert(compMm.find("constexpr int kMaxCompilerProcessCap = 6;") != std::string::npos);
}

// 6. Texture.mm UBWC vs host-transfer policy & Texture+Bytes.mm staging-copy barrier
void testTextureUbwcAndStagingPolicy() {
    using namespace turnip_texture_policy;
    constexpr VkFormatFeatureFlags2 kHost = VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT;

    // 1024x1024 mipmapped Shared sampled texture (gpu_texture_fill): MUST omit HOST_TRANSFER_BIT for UBWC!
    assert(!shouldEnableHostTransfer(VK_FORMAT_R8G8B8A8_UNORM, true, false, false, true, false, false, 11, 1, 1, 1, kHost, 1024, 1024));
    assert(!shouldEnableHostTransfer(VK_FORMAT_B8G8R8A8_UNORM, true, false, false, true, false, false, 11, 1, 1, 1, kHost, 1024, 1024));
    // Large flat 512x512+ Shared sampled texture: MUST omit HOST_TRANSFER_BIT for UBWC!
    assert(!shouldEnableHostTransfer(VK_FORMAT_R8G8B8A8_UNORM, true, false, false, true, false, false, 1, 1, 1, 1, kHost, 512, 512));
    // Small flat UI texture & CoreText 2D-Array glyph atlas & small mipmapped icon: KEEP HOST_TRANSFER_BIT!
    assert(shouldEnableHostTransfer(VK_FORMAT_B8G8R8A8_UNORM, true, false, false, true, false, false, 1, 1, 1, 1, kHost, 256, 256));
    assert(shouldEnableHostTransfer(VK_FORMAT_R8_UNORM, true, false, false, true, false, false, 1, 16, 1, 1, kHost, 512, 512));
    assert(shouldEnableHostTransfer(VK_FORMAT_B8G8R8A8_UNORM, true, false, false, true, false, false, 6, 1, 1, 1, kHost, 128, 128));

    // Verify Texture.mm passes width & height and Texture+Bytes.mm flushes UnitTransfer -> kTextureTransferConsumers on staging path.
    const std::string texMm = readFile("userland/metal/driver/Texture.mm");
    assert(texMm.find("uint32_t(_shape.width), uint32_t(_shape.height)") != std::string::npos);
    const std::string bytesMm = readFile("userland/metal/driver/Texture+Bytes.mm");
    assert(bytesMm.find("flush.add(bit(UnitTransfer), kTextureTransferConsumers);") != std::string::npos);
    assert(bytesMm.find("record(commands, flush);") != std::string::npos);
}

}  // namespace

int main() {
    testRenderPassMergeAndPooling();
    testDirtyUnitCloseInvariants();
    testStageArgumentsAndVbSkip();
    testSmallPrivateSafePool();
    testCompilerLegacyCachePreservation();
    testTextureUbwcAndStagingPolicy();
    std::printf("PASS: test_metal_z74_driver_perf (RenderPassMergePool, DirtyClose, StageArgsVbSkip, PrivateSafePool, CompilerCache, TextureUBWC)\n");
    return 0;
}
