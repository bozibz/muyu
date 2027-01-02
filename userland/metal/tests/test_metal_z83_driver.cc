// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave Z83 ASan/UBSan host unit tests for TurnipMetal 120 FPS driver optimizations & upstream fixes:
//   1. WindowServer-only MTLGPUFamilyApple4 (default OFF matching erhai, opt-in TURNIP_METAL_WS_APPLE4=1) +
//      supportsMemorylessRenderTargets=NO for WS (opt-in TURNIP_METAL_WS_MEMORYLESS=1) +
//      supportsTileShaders=NO / supportsImageBlocks=NO
//   2. Draws::barrier keeps bit(UnitVertex) whenever attachments == true so [encoder textureBarrier]
//      and MTLBarrierScopeRenderTargets reliably force SYSMEM (preventing Draw 2 TP/UCHE sampling
//      stale DRAM while Draw 1 stays in GMEM SRAM; fb-fetch passes don't call textureBarrier)
//   3. TextureFormats.h / Texture.mm preserve UBWC 4.0 on WindowServer non-explicit-PixelFormatView
//      float / R8 RTs, never override explicit MTLTextureUsagePixelFormatView, keep non-WS Unknown
//      mutable for conformance, and refuse mismatched VkImageViews over immutable UBWC images
//   4. End-of-CB double WFI elimination (Recording.mm + record.cc), empty ResidencySet skip,
//      and Plugin.mm ca-triple-buffer=1 (kern.bootargs / kern.piano_bootargs + dlsym CASetDebugOption)
//   5. Upstream 69cf409 (MTLHeap texture buffers), 3d8da0e + 20f5184 (vertex attribute offsets > 4095
//      window packing onto <=32 Vulkan bindings + ICB refusal + separate metalUsed dirty tracking)
//   6. Wave z83b Liquid Glass UMD fixes:
//      - VK_EXT_image_compression_control (VK_IMAGE_COMPRESSION_DISABLED_EXT) replaces HOST_TRANSFER_BIT
//        for shouldSkipUbwcOnA735 so Private Heap RTs & <=512x512 Private compute textures never hit -5
//      - QuartzCore usage 0x10005 (0x10000 | RenderTarget) single-sample color textures receive
//        VK_IMAGE_USAGE_STORAGE_BIT + _shadersWrite=true when format supports STORAGE_IMAGE_BIT
//   7. Wave z83c/z83d Mesa 0067 A735 GMEM autotune fixes (rp_key draw_tier + rp_has_load isolation,
//      cold-start !has_load + /drawcall_count normalization, !has_load && tiles <= 24 FB-fetch gating,
//      real A735 192 KiB Color CCU SYSMEM bypass) & 0057 sparse ir3_liveness/ir3_spill coverage
//   8. Wave z83c/z83d A735 gems: Mesa 0068 per-tile WFI omission (CONCURRENT_RESOLVE_MODE_2 +
//      TURNIP_METAL_TILE_END_WFI escape hatch), (1,1,1) compute no-SALU compiler in machine_code.cpp,
//      Full 3.2 MiB LLCC SCID 9 WB-IS coherency pack (default ON, TURNIP_METAL_COHERENT_INTERNAL=0 killswitch)
//      across tu_knl_darwin.cc / Upkeep.mm / heap.cc / memory.cc, and Mesa 0069 FP16 wave occupancy cap
#define TURNIP_METAL_CAPABILITIES_HOST_TEST 1
#define TURNIP_METAL_HOST_TRANSFER_HOST_TEST 1
#define TURNIP_METAL_PLUGIN_HOST_TEST 1
#define TURNIP_METAL_PIPELINE_HOST_TEST 1
#define TURNIP_METAL_ARGUMENTS_HOST_TEST 1

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../backend/coherent_policy.h"
#include "../driver/Arguments.h"
#include "../driver/Capabilities.mm"
#include "../driver/Hazards.h"
#include "../driver/Pipeline.h"
#include "../driver/Plugin.mm"
#include "../driver/Texture.mm"
#include "../driver/TextureFormats.h"

namespace {

std::string readFile(const std::string &path) {
    std::ifstream in(path);
    assert(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// 1. Capabilities policy: WindowServer-only Apple4 & memoryless=NO with killswitches/overrides.
void testCapabilitiesPolicy() {
    using namespace turnip_capabilities_policy;

    assert(isWindowServerName("WindowServer"));
    assert(!isWindowServerName("WindowServerHelper"));
    assert(!isWindowServerName("metal-conformance"));
    assert(!isWindowServerName(""));
    assert(!isWindowServerName(nullptr));

    // Apple4: OFF by default (matching erhai TurnipMetal@863cf34), opt-in via TURNIP_METAL_WS_APPLE4=1; always NO for non-WS.
    assert(!wsApple4Enabled(true, nullptr));
    assert(!wsApple4Enabled(true, ""));
    assert(!wsApple4Enabled(true, "0"));
    assert(!wsApple4Enabled(true, "10"));
    assert(wsApple4Enabled(true, "1"));
    assert(!wsApple4Enabled(false, nullptr));
    assert(!wsApple4Enabled(false, "1"));

    // Memoryless: NO for WindowServer by default, override TURNIP_METAL_WS_MEMORYLESS=1; always YES for non-WS.
    assert(!memorylessRenderTargetsEnabled(true, nullptr));
    assert(!memorylessRenderTargetsEnabled(true, "0"));
    assert(!memorylessRenderTargetsEnabled(true, ""));
    assert(memorylessRenderTargetsEnabled(true, "1"));
    assert(memorylessRenderTargetsEnabled(false, nullptr));
    assert(memorylessRenderTargetsEnabled(false, "0"));

    const std::string capsMm = readFile("userland/metal/driver/Capabilities.mm");
    assert(capsMm.find("MTLGPUFamilyApple4") != std::string::npos);
    assert(capsMm.find("TURNIP_METAL_WS_APPLE4") != std::string::npos);
    assert(capsMm.find("TURNIP_METAL_WS_MEMORYLESS") != std::string::npos);
    assert(capsMm.find("- (BOOL)supportsTileShaders { return NO; }") != std::string::npos);
    assert(capsMm.find("- (BOOL)supportsImageBlocks { return NO; }") != std::string::npos);
}

// 2. RenderTargets / textureBarrier SYSMEM safety (unconditional UnitVertex when attachments == true).
void testRenderTargetBarrierForcesSysmem() {
    constexpr uint32_t kStageVertex = 1u << 0;
    constexpr uint32_t kStageFragment = 1u << 1;

    auto unitsOfStages = [](uint32_t stages) -> Units {
        return Units((stages & kStageVertex ? bit(UnitVertex) : 0) |
                     (stages & kStageFragment ? bit(UnitFragment) : 0));
    };
    auto buildBarrier = [&](uint32_t after, uint32_t before, bool attachments) -> Barrier {
        Barrier barrier;
        barrier.add(unitsOfStages(after), unitsOfStages(before));
        if (attachments)
            barrier.add(bit(UnitAttachment), Units(unitsOfStages(before) | bit(UnitVertex)));
        return barrier;
    };

    // textureBarrier / RenderTargets Fragment->Fragment MUST include UnitVertex so Mesa Turnip
    // forces SYSMEM (disable_gmem = true) and Draw 2 TP/UCHE never samples stale DRAM!
    {
        const Barrier b = buildBarrier(kStageFragment, kStageFragment, true);
        assert((b.waits[UnitAttachment] & bit(UnitVertex)) != 0);
        assert((b.waits[UnitAttachment] & bit(UnitFragment)) != 0);
        assert((b.waits[UnitFragment] & bit(UnitFragment)) != 0);
        assert((b.waits[UnitFragment] & bit(UnitVertex)) == 0);
    }
    // Non-attachment resource barrier (Fragment->Fragment, attachments == false) does NOT add UnitVertex.
    {
        const Barrier b = buildBarrier(kStageFragment, kStageFragment, false);
        assert(b.waits[UnitAttachment] == 0);
        assert((b.waits[UnitFragment] & bit(UnitVertex)) == 0);
        assert((b.waits[UnitFragment] & bit(UnitFragment)) != 0);
    }
    // Explicit beforeStages=Vertex with attachments includes UnitVertex.
    {
        const Barrier b = buildBarrier(kStageFragment, kStageVertex, true);
        assert((b.waits[UnitAttachment] & bit(UnitVertex)) != 0);
    }
    // Explicit Vertex|Fragment -> Vertex|Fragment with attachments includes UnitVertex + UnitFragment.
    {
        const Barrier b = buildBarrier(kStageVertex | kStageFragment, kStageVertex | kStageFragment, true);
        assert((b.waits[UnitAttachment] & (bit(UnitVertex) | bit(UnitFragment))) ==
               (bit(UnitVertex) | bit(UnitFragment)));
    }

    const std::string drawsMm = readFile("userland/metal/driver/Draws.mm");
    assert(drawsMm.find("barrier.add(bit(UnitAttachment), unitsOf(before) | bit(UnitVertex));") != std::string::npos);
}

// 3. UBWC 4.0 preservation on WindowServer RTs + strict PixelFormatView / immutable-view safety.
void testFloatRtUbwcPreservation() {
    // shouldPreferUbwc policy: ONLY WindowServer RTs WITHOUT explicit MTLTextureUsagePixelFormatView.
    assert(format::shouldPreferUbwc(/*isWindowServer=*/true, /*explicitPixelFormatView=*/false, /*isRenderTarget=*/true));
    assert(!format::shouldPreferUbwc(/*isWindowServer=*/true, /*explicitPixelFormatView=*/true, /*isRenderTarget=*/true));
    assert(!format::shouldPreferUbwc(/*isWindowServer=*/true, /*explicitPixelFormatView=*/false, /*isRenderTarget=*/false));
    assert(!format::shouldPreferUbwc(/*isWindowServer=*/false, /*explicitPixelFormatView=*/false, /*isRenderTarget=*/true));
    assert(!format::shouldPreferUbwc(/*isWindowServer=*/false, /*explicitPixelFormatView=*/true, /*isRenderTarget=*/true));

    // UBWC-compatible mutable families on A735 a7xx_gen2: ONLY BGRA8, RGBA8, RG8.
    assert(format::isUbwcCompatibleMutableFamily(VK_FORMAT_B8G8R8A8_UNORM));
    assert(format::isUbwcCompatibleMutableFamily(VK_FORMAT_B8G8R8A8_SRGB));
    assert(format::isUbwcCompatibleMutableFamily(VK_FORMAT_R8G8B8A8_UNORM));
    assert(format::isUbwcCompatibleMutableFamily(VK_FORMAT_R8G8B8A8_UINT));
    assert(format::isUbwcCompatibleMutableFamily(VK_FORMAT_R8G8_UNORM));
    assert(!format::isUbwcCompatibleMutableFamily(VK_FORMAT_R16G16B16A16_SFLOAT));
    assert(!format::isUbwcCompatibleMutableFamily(VK_FORMAT_R16G16_SFLOAT));
    assert(!format::isUbwcCompatibleMutableFamily(VK_FORMAT_R16_SFLOAT));
    assert(!format::isUbwcCompatibleMutableFamily(VK_FORMAT_R32_SFLOAT));
    assert(!format::isUbwcCompatibleMutableFamily(VK_FORMAT_R32G32B32A32_SFLOAT));
    assert(!format::isUbwcCompatibleMutableFamily(VK_FORMAT_R8_UNORM));

    // When preferUbwc==true (WS RT without explicit PixelFormatView), float/R8/packed families stay non-mutable!
    for (VkFormat fmt : {
             VK_FORMAT_R16G16B16A16_SFLOAT,
             VK_FORMAT_R16G16_SFLOAT,
             VK_FORMAT_R16_SFLOAT,
             VK_FORMAT_R32_SFLOAT,
             VK_FORMAT_R32G32_SFLOAT,
             VK_FORMAT_R32G32B32A32_SFLOAT,
             VK_FORMAT_A2B10G10R10_UNORM_PACK32,
             VK_FORMAT_B10G11R11_UFLOAT_PACK32,
         }) {
        const auto l = format::mutableFormatList(fmt, fmt, /*pixelFormatView=*/true, /*compressed=*/false, /*preferUbwc=*/true);
        assert(!l.isMutable && l.count == 0);
    }
    // Non-WS RT without PixelFormatView (pixelFormatView==false, preferUbwc==false) also stays non-mutable UBWC 4.0!
    {
        const auto nonWsRt = format::mutableFormatList(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, false, false, false);
        assert(!nonWsRt.isMutable && nonWsRt.count == 0);
    }
    // R8_UNORM with twin R8_SRGB and preferUbwc==true stays non-mutable to preserve 8bpp UBWC 4.0.
    {
        const auto r8Unknown = format::mutableFormatList(VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SRGB, true, false, true);
        assert(!r8Unknown.isMutable && r8Unknown.count == 0);
        const auto r8WsRt = format::mutableFormatList(VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SRGB, false, false, true);
        assert(!r8WsRt.isMutable && r8WsRt.count == 0);
    }
    // BGRA8 / RGBA8 / RG8 with preferUbwc==true KEEP their UBWC-compatible mutable family lists!
    {
        const auto bgra = format::mutableFormatList(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, true, false, true);
        assert(bgra.isMutable && bgra.count == 2);
        const auto rgba = format::mutableFormatList(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, true, false, true);
        assert(rgba.isMutable && rgba.count == 5);
        const auto rg8 = format::mutableFormatList(VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SRGB, true, false, true);
        assert(rg8.isMutable && rg8.count == 5);
    }
    // Block-compressed sRGB twins (never UBWC) stay mutable even with preferUbwc==true.
    {
        const auto bc7 = format::mutableFormatList(VK_FORMAT_BC7_UNORM_BLOCK, VK_FORMAT_BC7_SRGB_BLOCK, true, false, true);
        assert(bc7.isMutable && bc7.count == 2);
    }
    // Explicit PixelFormatView (including WS!) or non-WS Unknown (preferUbwc==false) gets full 5/3-format lists.
    {
        const auto rgba16Explicit = format::mutableFormatList(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, true, false, false);
        assert(rgba16Explicit.isMutable && rgba16Explicit.count == 5);
        const auto r32Explicit = format::mutableFormatList(VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_SFLOAT, true, false, false);
        assert(r32Explicit.isMutable && r32Explicit.count == 3);
    }

    // resolveImageViewFormat MUST refuse mismatched VkFormat views on immutable UBWC images (preventing Vulkan VUID / UBWC corruption)!
    {
        const auto immFloat = format::mutableFormatList(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, true, false, true);
        assert(!immFloat.isMutable);
        // Same-format view is allowed.
        const auto same = format::resolveImageViewFormat(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, immFloat);
        assert(same.allowed && !same.swapRB && same.format == VK_FORMAT_R16G16B16A16_SFLOAT);
        // Mismatched RGBA16F -> RGBA16Uint view over immutable UBWC image MUST be refused!
        const auto bad = format::resolveImageViewFormat(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_UINT, immFloat);
        assert(!bad.allowed);

        // Mutable RGBA16F -> RGBA16Uint view IS allowed.
        const auto mutFloat = format::mutableFormatList(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, true, false, false);
        const auto okMut = format::resolveImageViewFormat(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_UINT, mutFloat);
        assert(okMut.allowed && !okMut.swapRB && okMut.format == VK_FORMAT_R16G16B16A16_UINT);

        // Immutable BGRA8_UNORM -> RGBA8_UNORM is safely emulated via parent format + swapRB; BGRA8_UNORM -> RGBA8_SRGB refused.
        const format::MutableFormatList immBgra{};
        const auto crossOk = format::resolveImageViewFormat(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, immBgra);
        assert(crossOk.allowed && crossOk.swapRB && crossOk.format == VK_FORMAT_B8G8R8A8_UNORM);
        const auto crossBad = format::resolveImageViewFormat(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, immBgra);
        assert(!crossBad.allowed);
    }

    const std::string texH = readFile("userland/metal/driver/Texture.h");
    assert(texH.find("bool explicitPixelFormatView;") != std::string::npos);
    const std::string texMm = readFile("userland/metal/driver/Texture.mm");
    assert(texMm.find(".explicitPixelFormatView = (descriptor.usage & MTLTextureUsagePixelFormatView) != 0") != std::string::npos);
    assert(texMm.find("format::shouldPreferUbwc(") != std::string::npos);
    assert(texMm.find("format::resolveImageViewFormat(") != std::string::npos);
}

// 4. End-of-CB double WFI elimination, empty ResidencySet skip, and ca-triple-buffer=1 wiring.
void testWfiAndCaTripleBuffer() {
    using namespace turnip_plugin_policy;

    // Exact word-boundary bootarg matching.
    assert(bootArgContainsToken("ca-triple-buffer=1", "ca-triple-buffer=1"));
    assert(bootArgContainsToken("debug=0x1 ca-triple-buffer=1", "ca-triple-buffer=1"));
    assert(bootArgContainsToken("ca-triple-buffer=1 keepsyms=1", "ca-triple-buffer=1"));
    assert(bootArgContainsToken("\tca-triple-buffer=1\tfoo", "ca-triple-buffer=1"));
    assert(!bootArgContainsToken("foo-ca-triple-buffer=1", "ca-triple-buffer=1"));
    assert(!bootArgContainsToken("ca-triple-buffer=10", "ca-triple-buffer=1"));
    assert(!bootArgContainsToken("ca-triple-buffer=0", "ca-triple-buffer=1"));
    assert(!bootArgContainsToken("", "ca-triple-buffer=1"));
    assert(!bootArgContainsToken(nullptr, "ca-triple-buffer=1"));

    // WindowServer + bootargs/piano_bootargs + opt-out TURNIP_METAL_CA_TRIPLE_BUFFER=0.
    assert(shouldEnableCaTripleBuffer(true, nullptr, "ca-triple-buffer=1", ""));
    assert(shouldEnableCaTripleBuffer(true, nullptr, "", "foo ca-triple-buffer=1 bar"));
    assert(shouldEnableCaTripleBuffer(true, "1", "ca-triple-buffer=1", nullptr));
    assert(!shouldEnableCaTripleBuffer(true, "0", "ca-triple-buffer=1", "ca-triple-buffer=1"));
    assert(!shouldEnableCaTripleBuffer(true, nullptr, "ca-triple-buffer=0", "foo-ca-triple-buffer=1"));
    assert(!shouldEnableCaTripleBuffer(false, nullptr, "ca-triple-buffer=1", "ca-triple-buffer=1"));

    const std::string pluginMm = readFile("userland/metal/driver/Plugin.mm");
    assert(pluginMm.find("sysctlbyname(\"kern.bootargs\"") != std::string::npos);
    assert(pluginMm.find("sysctlbyname(\"kern.piano_bootargs\"") != std::string::npos);
    assert(pluginMm.find("dlsym(RTLD_DEFAULT, \"CASetDebugOption\")") != std::string::npos);
    assert(pluginMm.find("dlsym(RTLD_DEFAULT, \"CAGetDebugOptionEnvVariableName\")") != std::string::npos);
    assert(pluginMm.find("CA_FORCE_TRIPLE_BUFFERED_LATENCY") != std::string::npos);
    assert(pluginMm.find("TURNIP_METAL_CA_TRIPLE_BUFFER") != std::string::npos);

    // End-of-CB single-WFI ordering in Recording.mm & coalesced flush+WFI in record.cc.
    const std::string recMm = readFile("userland/metal/driver/Recording.mm");
    const size_t endBarrierPos = recMm.find("if (!ending.empty()) record(segment.commands, ending);");
    const size_t endTsPos = recMm.find("adreno::writeTimestamp(last, _times.address + offsetof(Times, end), true);");
    assert(endBarrierPos != std::string::npos && endTsPos != std::string::npos && endBarrierPos < endTsPos);
    assert(recMm.find("set.allocatedSize") != std::string::npos);

    const std::string recordCc = readFile("userland/metal/backend/record.cc");
    assert(recordCc.find("if (!cmd->state.pass && cmd->state.cache.flush_bits)") != std::string::npos);
    assert(recordCc.find("cmd->state.cache.flush_bits |= TU_CMD_FLAG_WAIT_FOR_IDLE;") != std::string::npos);
    assert(recordCc.find("TU_CALLX(cmd->device, tu_emit_cache_flush)(cmd);") != std::string::npos);
}

// 5. Upstream 69cf409 (heap texture buffers) & 3d8da0e + 20f5184 (vertex attribute offsets > 4095 + metalUsed).
void testUpstreamFixesAndVertexPacking() {
    using namespace turnip_vertex_input;

    // 5a. Normal offsets <= 4095 -> not shifted, used == metalUsed, zero offsets.
    {
        std::vector<PackedAttribute> out;
        VertexBuffers vb = {};
        const bool ok = packVertexWindows({{0, 0, 0}, {1, 0, 12}, {2, 2, 4095}}, out, vb);
        assert(ok);
        assert(!vb.shifted);
        assert(vb.used == ((1u << 0) | (1u << 2)));
        assert(vb.metalUsed == ((1u << 0) | (1u << 2)));
        assert(vb.offsets[0] == 0 && vb.offsets[2] == 0);
        assert(vb.sources[0] == 0 && vb.sources[2] == 2);
        assert(out.size() == 3);
    }

    // 5b. Far attribute > 4095 + split window on buffer 1 (matching vertex.large-attribute-offsets conformance case).
    {
        constexpr uint64_t farA = 591708, farB = 65540;
        std::vector<PackedAttribute> out;
        VertexBuffers vb = {};
        const bool ok = packVertexWindows({{0, 0, farA}, {1, 1, 0}, {2, 1, farB}, {3, 1, farB + 4}}, out, vb);
        assert(ok);
        assert(vb.shifted);
        // Metal buffers 0 and 1 are used; second window of buffer 1 splits onto spare Vulkan binding 2.
        assert(vb.metalUsed == ((1u << 0) | (1u << 1)));
        assert(vb.used == ((1u << 0) | (1u << 1) | (1u << 2)));
        assert(vb.sources[0] == 0 && vb.offsets[0] == farA);
        assert(vb.sources[1] == 1 && vb.offsets[1] == 0);
        assert(vb.sources[2] == 1 && vb.offsets[2] == farB);
        for (const auto &attr : out) {
            assert(attr.relativeOffset <= maxAttributeOffset);
            if (attr.location == 0) assert(attr.binding == 0 && attr.relativeOffset == 0);
            if (attr.location == 1) assert(attr.binding == 1 && attr.relativeOffset == 0);
            if (attr.location == 2) assert(attr.binding == 2 && attr.relativeOffset == 0);
            if (attr.location == 3) assert(attr.binding == 2 && attr.relativeOffset == 4);
        }
    }

    // 5c. CRITICAL metalUsed dirty-tracking invariant with split Vulkan bindings!
    // Metal buffer 1 has 2 far-apart windows (offsets 0 and 65540), Metal buffer 0 is a uniform buffer (NOT a vertex buffer).
    // The spare Vulkan binding allocated for Metal buffer 1's second window is binding 0!
    // Modifying UBO on Metal slot 0 MUST NOT trigger vbChanged(vb.metalUsed); modifying VBO on Metal slot 1 MUST!
    {
        std::vector<PackedAttribute> out;
        VertexBuffers vb = {};
        const bool ok = packVertexWindows({{0, 1, 0}, {1, 1, 65540}}, out, vb);
        assert(ok && vb.shifted);
        assert(vb.metalUsed == (1u << 1));
        assert(vb.used == ((1u << 0) | (1u << 1)));
        assert(vb.sources[0] == 1 && vb.offsets[0] == 65540);
        assert(vb.sources[1] == 1 && vb.offsets[1] == 0);

        StageArguments args;
        BoundArguments bound(args);
        AdrenoBuffer ubo = {._address = 0x10000, ._length = 256};
        AdrenoBuffer vbo = {._address = 0x20000, ._length = 131072};
        args.setBuffer(&ubo, 0, 0);
        args.setBuffer(&vbo, 0, 1, 16);
        assert(bound.vbChanged(vb.metalUsed));
        bound.vbWritten();
        assert(!bound.vbChanged(vb.metalUsed));

        // UBO update on Metal slot 0 does NOT dirty vb.metalUsed (even though Vulkan binding 0 is in vb.used!).
        args.setBufferOffset(64, 0);
        assert(!bound.vbChanged(vb.metalUsed));
        // VBO update on Metal slot 1 DOES dirty vb.metalUsed!
        args.setBufferOffset(16, 1);
        assert(bound.vbChanged(vb.metalUsed));
        bound.vbWritten();
        assert(!bound.vbChanged(vb.metalUsed));
    }

    // 5d. Vulkan binding 31 (top slot when all 31 Metal buffers 0..30 are used + 1 split window).
    {
        std::vector<AttributeSpec> specs;
        for (uint32_t i = 0; i < 31; i++) specs.push_back({i, i, 0});
        specs.push_back({31, 30, 8192});
        std::vector<PackedAttribute> out;
        VertexBuffers vb = {};
        const bool ok = packVertexWindows(specs, out, vb);
        assert(ok && vb.shifted);
        assert(vb.used == 0xffffffffu);
        assert(vb.metalUsed == 0x7fffffffu);  // bit 31 NEVER set in metalUsed!
        assert(vb.sources[31] == 30 && vb.offsets[31] == 8192);
    }

    // 5e. > 32 offset windows cleanly rejected without UB/OOB; out-of-range source >= 31 cleanly rejected.
    {
        std::vector<AttributeSpec> tooMany;
        for (uint32_t i = 0; i < 33; i++) tooMany.push_back({i, 0, uint64_t(i) * 8192});
        std::vector<PackedAttribute> out;
        VertexBuffers vb = {};
        assert(!packVertexWindows(tooMany, out, vb));
        assert(!packVertexWindows({{0, 31, 0}}, out, vb));
    }

    // 5f. Source contracts for 69cf409, 3d8da0e, 20f5184, and metalUsed.
    const std::string deviceMm = readFile("userland/metal/driver/Device.mm");
    assert(deviceMm.find("textureBufferBytes(descriptor)") != std::string::npos);
    assert(deviceMm.find("if (descriptor.textureType != MTLTextureTypeTextureBuffer) return [AdrenoTexture imageSizeOf:descriptor device:self];") != std::string::npos);

    const std::string heapMm = readFile("userland/metal/driver/Heap.mm");
    assert(heapMm.find("- (id<MTLTexture>)textureBufferWithDescriptor:") != std::string::npos);
    assert(heapMm.find("if (descriptor.textureType == MTLTextureTypeTextureBuffer) return [self textureBufferWithDescriptor:descriptor at:offset];") != std::string::npos);

    const std::string texMm = readFile("userland/metal/driver/Texture.mm");
    assert(texMm.find("NSUInteger textureBufferBytes(MTLTextureDescriptor *descriptor)") != std::string::npos);
    assert(texMm.find("if (_heap && !_parent) [_buffer makeAliasable];") != std::string::npos);

    const std::string transfersMm = readFile("userland/metal/driver/Transfers.mm");
    assert(transfersMm.find("Texels texelsOf(const Transfers::Place &place, MTLSize size)") != std::string::npos);

    const std::string pipeMm = readFile("userland/metal/driver/Pipeline.mm");
    assert(pipeMm.find("if (_vertexBuffers.shifted) return @\"with vertex attribute offsets over 4095 bytes\";") != std::string::npos);
    assert(pipeMm.find("vertex attributes need more than 32 buffer offset windows") != std::string::npos);

    const std::string drawsMm = readFile("userland/metal/driver/Draws.mm");
    assert(drawsMm.find("_vertex.vbChanged(_pipeline->_vertexBuffers.metalUsed)") != std::string::npos);
    assert(drawsMm.find("_vertex.vbChanged(_pipeline->_vertexBuffers.used)") != std::string::npos);
    assert(drawsMm.find("if (_pipeline && _pipeline->_vertexBuffers.shifted && commands->_layout.work)") != std::string::npos);
}

// 6. Wave z83b Liquid Glass UMD fixes:
//    (a) VK_EXT_image_compression_control replaces HOST_TRANSFER_BIT for UBWC-skip (fixes -5 on Private Heap RTs & <=512x512 compute textures).
//    (b) QuartzCore usage=0x10005 single-sample color RTs receive STORAGE_BIT + _shadersWrite when format supports STORAGE_IMAGE_BIT.
void testLiquidGlassUbwcControlAndBackdropStorage() {
    using namespace turnip_texture_policy;
    constexpr VkFormatFeatureFlags2 kHostFeat = VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT;
    constexpr VkFormatFeatureFlags2 kStorageFeat = VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT;

    // 6a. Private textures NEVER get _hostTransfer (even for small Private Heap RTs or <=512x512 compute textures).
    for (VkFormat fmt : {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_B8G8R8A8_UNORM}) {
        assert(!shouldEnableHostTransfer(fmt, true, false, false, /*sharedCpuAccessible=*/false, true, false, 1, 1, 1, 1, kHostFeat, 58, 164));
        assert(!shouldEnableHostTransfer(fmt, true, false, false, /*sharedCpuAccessible=*/false, false, true, 1, 1, 1, 1, kHostFeat, 200, 134));
    }
    // Exact Wave z83 #292/#293 textures hit shouldSkipUbwcOnA735 (handled via VK_IMAGE_COMPRESSION_DISABLED_EXT, never HOST_TRANSFER_BIT).
    assert(shouldSkipUbwcOnA735(/*isHeapOrTransient=*/true, /*mayRT=*/true, /*mayWrite=*/false, 58, 164, 1));
    assert(shouldSkipUbwcOnA735(true, true, false, 108, 224, 1));
    assert(shouldSkipUbwcOnA735(true, true, false, 108, 216, 1));
    assert(shouldSkipUbwcOnA735(true, true, false, 105, 220, 1));
    assert(shouldSkipUbwcOnA735(true, true, false, 54, 160, 1));
    assert(shouldSkipUbwcOnA735(true, true, false, 38, 38, 1));
    assert(shouldSkipUbwcOnA735(/*isHeapOrTransient=*/false, /*mayRT=*/false, /*mayWrite=*/true, 200, 134, 1));
    // Large (>=32768 px) RGBA16Float RTs keep UBWC enabled.
    assert(!shouldSkipUbwcOnA735(true, true, false, 256, 128, 1));
    assert(!shouldSkipUbwcOnA735(true, true, false, 1920, 1080, 1));

    // Source contracts: device.cc enables VK_EXT_image_compression_control & chains feature struct.
    const std::string deviceCc = readFile("userland/metal/backend/device.cc");
    assert(deviceCc.find("VK_EXT_IMAGE_COMPRESSION_CONTROL_EXTENSION_NAME") != std::string::npos);
    assert(deviceCc.find("VkPhysicalDeviceImageCompressionControlFeaturesEXT") != std::string::npos);
    assert(deviceCc.find("VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_FEATURES_EXT") != std::string::npos);
    assert(deviceCc.find("imageCompressionControl.imageCompressionControl = VK_TRUE") != std::string::npos);

    // Source contracts: Texture.mm sets VK_IMAGE_USAGE_HOST_TRANSFER_BIT ONLY via `if (_hostTransfer)`,
    // and uses VkImageCompressionControlEXT (VK_IMAGE_COMPRESSION_DISABLED_EXT) for skipUbwc.
    const std::string texMm = readFile("userland/metal/driver/Texture.mm");
    const std::string hostTransferAssign = "usage |= VK_IMAGE_USAGE_HOST_TRANSFER_BIT;";
    const size_t firstHostTransfer = texMm.find(hostTransferAssign);
    assert(firstHostTransfer != std::string::npos);
    assert(texMm.find(hostTransferAssign, firstHostTransfer + hostTransferAssign.size()) == std::string::npos);
    assert(texMm.find("if (_hostTransfer) usage |= VK_IMAGE_USAGE_HOST_TRANSFER_BIT;") != std::string::npos);
    assert(texMm.find("VkImageCompressionControlEXT") != std::string::npos);
    assert(texMm.find("VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT") != std::string::npos);
    assert(texMm.find("VK_IMAGE_COMPRESSION_DISABLED_EXT") != std::string::npos);
    const size_t noUbwcPos = texMm.find("const VkImageCompressionControlEXT noUbwc");
    const size_t createImagePos = texMm.find("vkCreateImage(_device->_gpu->handle, &info, nullptr, &_image)");
    assert(noUbwcPos != std::string::npos && createImagePos != std::string::npos && noUbwcPos < createImagePos);

    // 6b. QuartzCore usage=0x10005 (0x10000 | ShaderRead | RenderTarget) storage-write eligibility.
    assert(allowsShaderStorageWrite(0x10005ull, /*isColor=*/true, /*samples=*/1, /*isMemoryless=*/false, kStorageFeat));
    assert(allowsShaderStorageWrite(0x10004ull, true, 1, false, kStorageFeat));
    // Must refuse when MSAA, depth/stencil, memoryless, missing STORAGE_IMAGE_BIT, or missing 0x10000/RenderTarget.
    assert(!allowsShaderStorageWrite(0x10005ull, true, /*samples=*/4, false, kStorageFeat));
    assert(!allowsShaderStorageWrite(0x10005ull, /*isColor=*/false, 1, false, kStorageFeat));
    assert(!allowsShaderStorageWrite(0x10005ull, true, 1, /*isMemoryless=*/true, kStorageFeat));
    assert(!allowsShaderStorageWrite(0x10005ull, true, 1, false, 0));
    assert(!allowsShaderStorageWrite(0x5ull, true, 1, false, kStorageFeat));
    assert(!allowsShaderStorageWrite(0x10001ull, true, 1, false, kStorageFeat));
    // Explicit ShaderWrite (0x2) / ShaderAtomic (0x20) retain normal behavior.
    assert(allowsShaderStorageWrite(0x2ull, true, 1, false, kStorageFeat));
    assert(allowsShaderStorageWrite(0x20ull, true, 1, false, kStorageFeat));
    assert(!allowsShaderStorageWrite(0x2ull, true, 1, false, 0));
    assert(!allowsShaderStorageWrite(0x2ull, true, 1, true, kStorageFeat));

    // Both imageUsage and describe use turnip_texture_policy::allowsShaderStorageWrite.
    const size_t firstAllow = texMm.find("turnip_texture_policy::allowsShaderStorageWrite(");
    assert(firstAllow != std::string::npos);
    assert(texMm.find("turnip_texture_policy::allowsShaderStorageWrite(", firstAllow + 1) != std::string::npos);
}

// 7. Wave z83c Mesa 0067 A735 GMEM autotune policy & Mesa 0057 sparse ir3_spill verification.
void testMesa0067AutotuneAndIr3Spill() {
    // Model the exact 0067 rp_key draw-count tier and shape_meta packing.
    auto drawTier = [](uint32_t drawcallCount) -> uint32_t {
        return drawcallCount == 0 ? 0u : (drawcallCount == 1 ? 1u : (drawcallCount <= 4 ? 2u : 3u));
    };
    auto shapeMeta = [&](uint32_t samples, bool hasClear, bool transient, bool rpHasLoad, uint32_t drawcallCount) -> uint32_t {
        return (samples << 24) ^
               (static_cast<uint32_t>(hasClear) << 23) ^
               (static_cast<uint32_t>(transient) << 22) ^
               (static_cast<uint32_t>(rpHasLoad) << 21) ^
               (drawTier(drawcallCount) << 19);
    };

    // 7a. Draw-count tier bucketing: 0, 1, 2-4, 5+.
    assert(drawTier(0) == 0u);
    assert(drawTier(1) == 1u);
    assert(drawTier(2) == 2u);
    assert(drawTier(3) == 2u);
    assert(drawTier(4) == 2u);
    assert(drawTier(5) == 3u);
    assert(drawTier(10) == 3u);
    assert(drawTier(64) == 3u);

    // 7b. No bit collisions across (samples, hasClear, transient, rpHasLoad, drawTier).
    std::vector<uint32_t> seenMeta;
    for (uint32_t samples : {1u, 2u, 4u, 8u}) {
        for (bool hasClear : {false, true}) {
            for (bool transient : {false, true}) {
                for (bool rpHasLoad : {false, true}) {
                    for (uint32_t draws : {0u, 1u, 2u, 5u}) {
                        const uint32_t m = shapeMeta(samples, hasClear, transient, rpHasLoad, draws);
                        for (uint32_t prev : seenMeta) assert(prev != m);
                        seenMeta.push_back(m);
                    }
                }
            }
        }
    }
    // Same-shape 3200x2136 BGRA8 LOAD+STORE passes with 1 draw, 2 draws, and 10 draws
    // must hash into separate buckets so heavy multi-draw passes never poison light passes.
    assert(shapeMeta(1, false, false, true, 1) != shapeMeta(1, false, false, true, 2));
    assert(shapeMeta(1, false, false, true, 2) != shapeMeta(1, false, false, true, 10));
    assert(shapeMeta(1, false, false, true, 1) != shapeMeta(1, false, false, true, 10));
    // LOAD+STORE vs CLEAR+STORE of the same draw tier stay isolated.
    assert(shapeMeta(1, false, false, true, 2) != shapeMeta(1, true, false, false, 2));
    assert(shapeMeta(1, false, false, true, 2) != shapeMeta(1, false, false, false, 2));

    // 7c. has_fb_fetch forced-GMEM thresholds on A735 (small_gmem <= 2 MiB) vs large GMEM.
    // Wave z83d: restrict small-GMEM forced FB-fetch GMEM strictly to !has_load && tiles <= 24
    // so full-screen 20-tile LOAD+STORE passes defer to bandwidth_algo + 0007 FB-fetch accounting.
    auto fbFetchGmemOk = [](bool smallGmem, uint32_t tiles, uint32_t /*drawcallCount*/, bool hasLoad) -> bool {
        return !smallGmem || (tiles > 0 && !hasLoad && tiles <= 24);
    };
    // Full-screen 20-48-tile LOAD+STORE passes (regardless of draw count) MUST defer to autotuner on A735.
    assert(!fbFetchGmemOk(/*smallGmem=*/true, /*tiles=*/20, /*draws=*/1, /*hasLoad=*/true));
    assert(!fbFetchGmemOk(true, 20, 3, true));
    assert(!fbFetchGmemOk(true, 20, 10, true));
    assert(!fbFetchGmemOk(true, 24, 3, true));
    assert(!fbFetchGmemOk(true, 12, 5, true));
    assert(!fbFetchGmemOk(true, 44, 1, true));
    assert(!fbFetchGmemOk(true, 48, 5, true));
    // !has_load (CLEAR / DONT_CARE) FB-fetch passes force GMEM up to 24 tiles, not 25..48 tiles.
    assert(fbFetchGmemOk(true, 1, 1, false));
    assert(fbFetchGmemOk(true, 20, 3, false));
    assert(fbFetchGmemOk(true, 24, 1, false));
    assert(!fbFetchGmemOk(true, 25, 2, false));
    assert(!fbFetchGmemOk(true, 32, 2, false));
    assert(!fbFetchGmemOk(true, 48, 2, false));
    // Invalid 0-tile tiling never forces GMEM on small GMEM; large GMEM (> 2 MiB) remains enabled.
    assert(!fbFetchGmemOk(true, 0, 5, false));
    assert(fbFetchGmemOk(/*smallGmem=*/false, 48, 1, true));

    // 7d. Cold-start bandwidth estimation & !has_load guard.
    auto coldStartDecisionGmem = [](uint32_t passPixels, uint32_t sysmemBpp, uint32_t gmemBpp,
                                    uint32_t drawcallCount, uint32_t drawBwPerSampleSum,
                                    uint32_t gmemMult, bool hasLoad, bool hasClear, bool hasDepth,
                                    bool smallGmem, uint32_t tiles) -> bool {
        const bool smallGmemTileOk = !smallGmem || (tiles > 0 && tiles <= 48);
        const bool clearDepthMultiDraw = drawcallCount >= 2 && hasClear && hasDepth && smallGmemTileOk;
        const bool mayPreferGmem = drawcallCount > 0 &&
                                   (uint64_t(sysmemBpp) + drawBwPerSampleSum) * 10 >
                                       uint64_t(gmemBpp) * gmemMult + drawBwPerSampleSum;
        const bool coldStartEligible =
            !hasLoad && drawcallCount >= 2 && smallGmemTileOk && (clearDepthMultiDraw || mayPreferGmem);

        uint64_t sysmemBw = uint64_t(sysmemBpp) * passPixels;
        uint64_t gmemBw = uint64_t(gmemBpp) * passPixels;
        uint64_t totalDrawBw = 0;
        if (drawcallCount && coldStartEligible) {
            totalDrawBw = (((uint64_t(passPixels) + 1) / 2) * drawBwPerSampleSum) / drawcallCount;
        }
        sysmemBw += totalDrawBw;
        gmemBw = (gmemBw * gmemMult + totalDrawBw) / 10;
        return sysmemBw > gmemBw;
    };

    constexpr uint32_t kFullPx = 3200u * 2136u;
    // 10-draw BGRA8 LOAD+STORE UI pass (24 tiles): MUST stay SYSMEM on cold start (no 5x overdraw bug!).
    assert(!coldStartDecisionGmem(kFullPx, /*sysmemBpp=*/0, /*gmemBpp=*/8, /*draws=*/10,
                                  /*drawBwSum=*/40, /*gmemMult=*/11, /*hasLoad=*/true,
                                  /*hasClear=*/false, /*hasDepth=*/false, true, 24));
    // 2-draw RGBA16F LOAD+STORE pass (48 tiles): MUST stay SYSMEM on cold start.
    assert(!coldStartDecisionGmem(kFullPx, 0, 16, 2, 16, 11, true, false, false, true, 48));
    // 3-draw CLEAR+depth geometry pass (1024x640 RGBA8+D16, 4 tiles, 0060): stays GMEM on cold start.
    assert(coldStartDecisionGmem(1024u * 640u, 6, 4, 3, 24, 11, false, true, true, true, 4));
    // 10-draw CLEAR+STORE BGRA8 pass (24 tiles): normalized 0.5x coverage (not 5x!), still wins GMEM cleanly.
    const uint64_t coldEst2Draws = (((uint64_t(kFullPx) + 1) / 2) * (2u * 4u)) / 2u;
    const uint64_t coldEst10Draws = (((uint64_t(kFullPx) + 1) / 2) * (10u * 4u)) / 10u;
    assert(coldEst2Draws == coldEst10Draws);
    assert(coldEst10Draws <= uint64_t(kFullPx) * 4u);  // <= 1x pass_pixel_count coverage
    assert(coldStartDecisionGmem(kFullPx, 4, 4, 10, 40, 11, false, true, false, true, 24));

    // 7e. Source contracts on Mesa 0067 patch and 0057 sparse ir3_spill patch.
    const std::string p67 = readFile("userland/metal/mesa/0067-tu-a735-gmem-fb-fetch-and-compositor-autotune.patch");
    assert(p67.find("bool rp_has_load = false;") != std::string::npos);
    assert(p67.find("drawcall_count == 0 ? 0u : (drawcall_count == 1 ? 1u : (drawcall_count <= 4 ? 2u : 3u))") != std::string::npos);
    assert(p67.find("(static_cast<uint32_t>(rp_has_load) << 21)") != std::string::npos);
    assert(p67.find("(draw_tier << 19)") != std::string::npos);
    assert(p67.find("rp_state->drawcall_bandwidth_per_sample_sum) /\n                   rp_state->drawcall_count;") != std::string::npos);
    assert(p67.find("!small_gmem || (tiles > 0 && !has_load && tiles <= 24);") != std::string::npos);
    assert(p67.find("!has_load && rp_state->drawcall_count >= 2 &&") != std::string::npos);
    // Regression guard: never reintroduce forced LOAD+STORE FB-fetch GMEM on small GMEM.
    assert(p67.find("rp_state->drawcall_count >= 3 && tiles <= 24") == std::string::npos);
    assert(p67.find("if (rp_state->has_fb_fetch && cmd_state->tiling && cmd_state->tiling->possible &&\n+       (!small_gmem || (tiles > 0 && tiles <= 48)))") == std::string::npos);

    const std::string series = readFile("userland/metal/mesa/series");
    assert(series.find("0057-ir3-Keep-liveness-and-next-uses-only-for-what-is-liv.patch") != std::string::npos);
    const std::string p57 = readFile("userland/metal/mesa/0057-ir3-Keep-liveness-and-next-uses-only-for-what-is-liv.patch");
    assert(p57.find("u_sparse_bitset_count(&ctx->live->live_in[block->index])") != std::string::npos);
    assert(p57.find("-   unsigned *next_use_end;") != std::string::npos);

    // 7f. Bpp-aware small-RT SYSMEM Color CCU bypass (A735 real 3 x 64 KiB = 192 KiB Color CCU) in Mesa 0067.
    auto smallColorSysmemBypass = [](bool smallGmem, bool preferGmem, bool hasDepth, bool hasStencil,
                                     bool hasMsaa, bool hasTransient, bool hasFbFetch,
                                     uint32_t colorAttCount, uint32_t totalColorCpp,
                                     uint32_t drawcallCount, uint64_t passPixels, uint32_t tiles) -> bool {
        if (!smallGmem || preferGmem || hasDepth || hasStencil || hasMsaa || hasTransient ||
            hasFbFetch || colorAttCount == 0 || totalColorCpp == 0 || drawcallCount < 1)
            return false;
        const uint64_t passBytes = passPixels * totalColorCpp;
        const bool smallCcuFit =
            drawcallCount <= 2 && (passBytes <= 131072ull || (tiles == 1 && passBytes <= 196608ull));
        const bool singleDrawMultitile = drawcallCount == 1 && tiles > 1;
        return smallCcuFit || singleDrawMultitile;
    };
    // 180x180 BGRA8 (129.6 KiB <= 128 KiB? No, 129600 > 131072? 129600 <= 131072 -> fits multi-tile 2 draws!).
    assert(smallColorSysmemBypass(true, false, false, false, false, false, false, 1, 4, 2, 180ull * 180ull, 2));
    // 200x200 BGRA8 (160 KiB): fits single-tile (<= 192 KiB) for 2 draws, but NOT multi-tile (> 128 KiB)!
    assert(smallColorSysmemBypass(true, false, false, false, false, false, false, 1, 4, 2, 200ull * 200ull, 1));
    assert(!smallColorSysmemBypass(true, false, false, false, false, false, false, 1, 4, 2, 200ull * 200ull, 2));
    // 300x300 BGRA8 (360 KiB > 192 KiB): overflows A735's real 192 KiB Color CCU -> must NOT bypass for 2 draws!
    assert(!smallColorSysmemBypass(true, false, false, false, false, false, false, 1, 4, 2, 300ull * 300ull, 1));
    // 3+ draws even on small RT (e.g. 128x128 BGRA8 = 64 KiB) do NOT bypass (capped at draws <= 2).
    assert(!smallColorSysmemBypass(true, false, false, false, false, false, false, 1, 4, 3, 128ull * 128ull, 1));
    // 200x200 RGBA32F (640 KiB > 192 KiB), 2 draws, single-tile -> Bpp-aware, does NOT overflow CCU.
    assert(!smallColorSysmemBypass(true, false, false, false, false, false, false, 1, 16, 2, 200ull * 200ull, 1));
    // 3200x2136 BGRA8 (20 tiles): 1-draw multi-tile color-only bypasses to SYSMEM; 2-draw does not.
    assert(smallColorSysmemBypass(true, false, false, false, false, false, false, 1, 4, 1, kFullPx, 20));
    assert(!smallColorSysmemBypass(true, false, false, false, false, false, false, 1, 4, 2, kFullPx, 20));
    // Safety exclusions: depth, stencil, MSAA, transient/memoryless, FB-fetch, 3+ draws, large GMEM, PREFER_GMEM.
    assert(!smallColorSysmemBypass(true, false, /*hasDepth=*/true, false, false, false, false, 1, 4, 2, 128ull * 128ull, 1));
    assert(!smallColorSysmemBypass(true, false, false, /*hasStencil=*/true, false, false, false, 1, 4, 2, 128ull * 128ull, 1));
    assert(!smallColorSysmemBypass(true, false, false, false, /*hasMsaa=*/true, false, false, 1, 4, 2, 128ull * 128ull, 1));
    assert(!smallColorSysmemBypass(true, false, false, false, false, /*hasTransient=*/true, false, 1, 4, 2, 128ull * 128ull, 1));
    assert(!smallColorSysmemBypass(true, false, false, false, false, false, /*hasFbFetch=*/true, 1, 4, 2, 128ull * 128ull, 1));
    assert(!smallColorSysmemBypass(true, false, false, false, false, false, false, 1, 4, /*draws=*/3, 128ull * 128ull, 1));
    assert(!smallColorSysmemBypass(/*smallGmem=*/false, false, false, false, false, false, false, 1, 4, 1, 128ull * 128ull, 1));
    assert(!smallColorSysmemBypass(true, /*preferGmem=*/true, false, false, false, false, false, 1, 4, 1, 128ull * 128ull, 1));

    assert(p67.find("rp_state->drawcall_count <= 2 &&") != std::string::npos);
    assert(p67.find("pass_bytes <= 131072ull || (tiles == 1 && pass_bytes <= 196608ull)") != std::string::npos);
    assert(p67.find("262144ull") == std::string::npos);
    assert(p67.find("393216ull") == std::string::npos);
    assert(p67.find("rp_state->drawcall_count == 1 && tiles > 1") != std::string::npos);
}

// 8. Wave z83c Phase-2 A735 gems: Mesa 0068 per-tile WFI omission, (1,1,1) compute no-SALU compiler,
//    and opt-in TURNIP_METAL_COHERENT_INTERNAL=1.
void testPhase2TileEndWfiNoSaluAndCoherentInternal() {
    // 8a. Mesa 0068 tile-end WFI omission decision model.
    struct TileEndState {
        bool isA7xxPlus = true;
        bool noConcurrentResolves = false;
        bool noConcurrentUnresolves = false;
        bool debug3dLoad = false;
        bool gmemLayoutFull = true;
        bool gmemNeedsTileEndWfi = false;
        bool hasFdm = false;
        bool hasMsrtss = false;
        bool hasFdmPatchpoints = false;
        bool hasPassBlocks = false;
        bool hasOqIova = false;
        bool hasZpassWrite = false;
        bool hasPrimGenQuery = false;
        bool hasPrimGenQueryInRp = false;
        bool hasVtxStatsQueryInRp = false;
        bool hasDrawEpilogue = false;
        bool hasRpTrace = false;
        bool hasFbFetch = false;
        int wfiMode = 0;
    };
    auto needsWfi = [](const TileEndState &s) -> bool {
        return !s.isA7xxPlus || s.noConcurrentResolves || s.noConcurrentUnresolves || s.debug3dLoad ||
               !s.gmemLayoutFull || s.gmemNeedsTileEndWfi || s.hasFdm || s.hasMsrtss ||
               s.hasFdmPatchpoints || s.hasPassBlocks || s.hasOqIova || s.hasZpassWrite ||
               s.hasPrimGenQuery || s.hasPrimGenQueryInRp || s.hasVtxStatsQueryInRp ||
               s.hasDrawEpilogue || s.hasRpTrace ||
               s.wfiMode == 1 || (s.wfiMode == 2 && s.hasFbFetch);
    };

    // Standard A735 GMEM tile with fast-path BLIT_EVENT_STORE omits per-tile WFI.
    TileEndState base{};
    assert(!needsWfi(base));
    { TileEndState s = base; s.hasFbFetch = true; assert(!needsWfi(s)); }
    // Escape hatch TURNIP_METAL_TILE_END_WFI: 1=all tiles, 2=fb_fetch only.
    { TileEndState s = base; s.wfiMode = 1; assert(needsWfi(s)); }
    { TileEndState s = base; s.wfiMode = 2; assert(!needsWfi(s)); }
    { TileEndState s = base; s.wfiMode = 2; s.hasFbFetch = true; assert(needsWfi(s)); }
    // Every single hardware/Vulkan sync hazard MUST keep per-tile WFI.
    { TileEndState s = base; s.isA7xxPlus = false; assert(needsWfi(s)); }
    { TileEndState s = base; s.noConcurrentResolves = true; assert(needsWfi(s)); }
    { TileEndState s = base; s.noConcurrentUnresolves = true; assert(needsWfi(s)); }
    { TileEndState s = base; s.debug3dLoad = true; assert(needsWfi(s)); }
    { TileEndState s = base; s.gmemLayoutFull = false; assert(needsWfi(s)); }
    { TileEndState s = base; s.gmemNeedsTileEndWfi = true; assert(needsWfi(s)); }
    { TileEndState s = base; s.hasFdm = true; assert(needsWfi(s)); }
    { TileEndState s = base; s.hasMsrtss = true; assert(needsWfi(s)); }
    { TileEndState s = base; s.hasPassBlocks = true; assert(needsWfi(s)); }
    { TileEndState s = base; s.hasOqIova = true; assert(needsWfi(s)); }
    { TileEndState s = base; s.hasZpassWrite = true; assert(needsWfi(s)); }
    { TileEndState s = base; s.hasPrimGenQuery = true; assert(needsWfi(s)); }
    { TileEndState s = base; s.hasPrimGenQueryInRp = true; assert(needsWfi(s)); }
    { TileEndState s = base; s.hasVtxStatsQueryInRp = true; assert(needsWfi(s)); }
    { TileEndState s = base; s.hasDrawEpilogue = true; assert(needsWfi(s)); }
    { TileEndState s = base; s.hasRpTrace = true; assert(needsWfi(s)); }

    const std::string series = readFile("userland/metal/mesa/series");
    assert(series.find("0068-tu-a735-omit-tile-end-wfi.patch") != std::string::npos);
    const std::string lic68 = readFile("userland/metal/mesa/0068-tu-a735-omit-tile-end-wfi.patch.license");
    assert(lic68.find("SPDX-License-Identifier: MIT") != std::string::npos);
    const std::string p68 = readFile("userland/metal/mesa/0068-tu-a735-omit-tile-end-wfi.patch");
    assert(p68.find("TURNIP_METAL_TILE_END_WFI") != std::string::npos);
    assert(p68.find("tu_tile_end_wfi_needed") != std::string::npos);
    assert(p68.find("gmem_needs_tile_end_wfi") != std::string::npos);
    assert(p68.find("dst->gmem_needs_tile_end_wfi |= src->gmem_needs_tile_end_wfi;") != std::string::npos);
    assert(p68.find("cmd->state.rp.has_prim_generated_query_in_rp") != std::string::npos);
    assert(p68.find("cmd->state.rp.has_vtx_stats_query_in_rp") != std::string::npos);
    assert(p68.find("cmd->state.pass_blocks.count != 0") != std::string::npos);
    assert(p68.find("cmd->state.gmem_layout != TU_GMEM_LAYOUT_FULL") != std::string::npos);

    // 8b. Single-thread (1,1,1) compute workgroup no-SALU selection (machine_code.h / machine_code.cpp).
    auto isSingleThreadWg = [](bool isCompute, bool wgVar, uint16_t x, uint16_t y, uint16_t z, unsigned maxThreads) -> bool {
        if (!isCompute) return false;
        if (!wgVar && uint64_t(x) * y * z == 1) return true;
        return maxThreads == 1;
    };
    assert(isSingleThreadWg(true, false, 1, 1, 1, 0));
    assert(isSingleThreadWg(true, true, 0, 0, 0, 1));
    assert(!isSingleThreadWg(true, false, 8, 8, 1, 0));
    assert(!isSingleThreadWg(true, false, 64, 1, 1, 64));
    assert(!isSingleThreadWg(true, true, 1, 1, 1, 0));
    assert(!isSingleThreadWg(/*isCompute=*/false, false, 1, 1, 1, 1));

    const std::string mcH = readFile("userland/metal/compiler/machine_code.h");
    assert(mcH.find("isSingleThreadComputeWorkgroup") != std::string::npos);
    const std::string mcCpp = readFile("userland/metal/compiler/machine_code.cpp");
    assert(mcCpp.find("state->noSaluInfo.props.has_scalar_alu = false;") != std::string::npos);
    assert(mcCpp.find("tu_compiler_init(&state->noSaluCompiler") != std::string::npos);
    assert(mcCpp.find("tu_compiler_finish(&state->noSaluCompiler);") != std::string::npos);
    assert(mcCpp.find("auto &compiler = useNoSalu ? state->noSaluCompiler : state->compiler;") != std::string::npos);

    // 8c. Wave z83d Full 3.2 MiB LLCC SCID 9 WB-IS Coherency Pack (default ON when cachedMemory,
    //     explicit kill-switch TURNIP_METAL_COHERENT_INTERNAL=0) across tu_knl_darwin.cc, Upkeep.mm,
    //     heap.cc, and memory.cc.
    assert(adreno::coherentInternalEnabled(true, nullptr));
    assert(adreno::coherentInternalEnabled(true, ""));
    assert(adreno::coherentInternalEnabled(true, "1"));
    assert(adreno::coherentInternalEnabled(true, "true"));
    assert(!adreno::coherentInternalEnabled(true, "0"));
    assert(!adreno::coherentInternalEnabled(false, nullptr));
    assert(!adreno::coherentInternalEnabled(false, "1"));
    assert(!adreno::coherentInternalEnabled(false, "0"));

    const std::string policyH = readFile("userland/metal/backend/coherent_policy.h");
    assert(policyH.find("TURNIP_METAL_COHERENT_INTERNAL") != std::string::npos);
    assert(policyH.find("std::strcmp(env, \"0\") == 0") != std::string::npos);

    const std::string knlCc = readFile("userland/metal/backend/tu_knl_darwin.cc");
    assert(knlCc.find("adreno::coherentInternalEnabled(device->has_cached_coherent_memory)") != std::string::npos);
    assert(knlCc.find("instance->drirc.misc.override_uncached_as_cache_coherent = true;") != std::string::npos);

    const std::string upkeepMm = readFile("userland/metal/driver/Upkeep.mm");
    assert(upkeepMm.find("adreno::coherentInternalEnabled(gpu->limits.cachedMemory) ? adreno::Storage::Cached : adreno::Storage::Shared") != std::string::npos);
    assert(upkeepMm.find("adreno::allocate(gpu, bytes, 4096, storage, &block.memory, false)") != std::string::npos);

    const std::string heapCc = readFile("userland/metal/backend/heap.cc");
    assert(heapCc.find("coherentInternalEnabled(d->limits.cachedMemory) ? Storage::Cached : Storage::Shared") != std::string::npos);

    const std::string memCc = readFile("userland/metal/backend/memory.cc");
    assert(memCc.find("useCachedRangePool(storage, deviceCachedMemory, coherentInternalEnabled(deviceCachedMemory))") != std::string::npos);

    // 8d. Wave z83d Mesa 0069 FP16 wave occupancy cap on A735 (reg_size_vec4 = 96, wave_granularity = 2).
    enum class RealWaveSize { Auto, SingleOnly, DoubleOnly };
    auto shouldDoubleThreadsize = [](RealWaveSize realWs, bool dbgThread64, bool usesFp16,
                                     bool fp16WideEnv, unsigned regsCount, unsigned regSizeVec4) -> bool {
        if (realWs == RealWaveSize::SingleOnly) return false;
        if (realWs == RealWaveSize::DoubleOnly) return true;
        if (dbgThread64) return false;
        if (usesFp16) {
            if (fp16WideEnv) return regsCount * 2 <= regSizeVec4;
            return regsCount * 2 <= regSizeVec4 / 2;
        }
        return regsCount * 2 <= regSizeVec4 / 4;
    };
    constexpr unsigned kA735Rf = 96;
    // Default FP16 on A735: THREAD128 up to 24 vec4 regs (>= 4 waves/SP); 25..48 vec4 stays THREAD64 (4..6 waves/SP)!
    assert(shouldDoubleThreadsize(RealWaveSize::Auto, false, true, false, 0, kA735Rf));
    assert(shouldDoubleThreadsize(RealWaveSize::Auto, false, true, false, 16, kA735Rf));
    assert(shouldDoubleThreadsize(RealWaveSize::Auto, false, true, false, 24, kA735Rf));
    assert(!shouldDoubleThreadsize(RealWaveSize::Auto, false, true, false, 25, kA735Rf));
    assert(!shouldDoubleThreadsize(RealWaveSize::Auto, false, true, false, 32, kA735Rf));
    assert(!shouldDoubleThreadsize(RealWaveSize::Auto, false, true, false, 48, kA735Rf));
    // Escape hatch TURNIP_METAL_FP16_WIDE_WAVES=1 restores upstream regs_count * 2 <= 96 (up to 48 vec4).
    assert(shouldDoubleThreadsize(RealWaveSize::Auto, false, true, true, 25, kA735Rf));
    assert(shouldDoubleThreadsize(RealWaveSize::Auto, false, true, true, 48, kA735Rf));
    assert(!shouldDoubleThreadsize(RealWaveSize::Auto, false, true, true, 49, kA735Rf));
    // Non-FP16 stays <= reg_size_vec4 / 4 (<= 12 vec4 on A735).
    assert(shouldDoubleThreadsize(RealWaveSize::Auto, false, false, false, 12, kA735Rf));
    assert(!shouldDoubleThreadsize(RealWaveSize::Auto, false, false, false, 13, kA735Rf));
    // Explicit overrides & IR3_SHADER_DEBUG=thread64 always win.
    assert(!shouldDoubleThreadsize(RealWaveSize::SingleOnly, false, true, true, 8, kA735Rf));
    assert(shouldDoubleThreadsize(RealWaveSize::DoubleOnly, true, true, false, 48, kA735Rf));
    assert(!shouldDoubleThreadsize(RealWaveSize::Auto, true, true, true, 8, kA735Rf));

    assert(series.find("0069-ir3-a735-fp16-wave-occupancy.patch") != std::string::npos);
    const std::string lic69 = readFile("userland/metal/mesa/0069-ir3-a735-fp16-wave-occupancy.patch.license");
    assert(lic69.find("SPDX-License-Identifier: MIT") != std::string::npos);
    const std::string p69 = readFile("userland/metal/mesa/0069-ir3-a735-fp16-wave-occupancy.patch");
    assert(p69.find("TURNIP_METAL_FP16_WIDE_WAVES") != std::string::npos);
    assert(p69.find("return regs_count * 2 <= compiler->reg_size_vec4 / 2;") != std::string::npos);
    assert(p69.find("if (debug_get_option_fp16_wide_waves())") != std::string::npos);
}

}  // namespace

int main() {
    testCapabilitiesPolicy();
    testRenderTargetBarrierForcesSysmem();
    testFloatRtUbwcPreservation();
    testWfiAndCaTripleBuffer();
    testUpstreamFixesAndVertexPacking();
    testLiquidGlassUbwcControlAndBackdropStorage();
    testMesa0067AutotuneAndIr3Spill();
    testPhase2TileEndWfiNoSaluAndCoherentInternal();
    std::printf("PASS: test_metal_z83_driver (WS_Apple4_OptIn_NoMemless, Sysmem_TexBarrier, FloatRT_UBWC_ViewGuard, SingleWFI_TripleBuf, Upstream_69cf409_3d8da0e_20f5184, LiquidGlass_UbwcCtrl_BackdropStorage, Mesa0067_Autotune_Ir3Spill, Phase2_TileEndWFI_NoSALU_CoherentInternal)\n");
    return 0;
}
