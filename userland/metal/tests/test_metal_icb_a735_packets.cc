// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave Z69 host unit test for SM8635 Adreno 735 (gen7_11_0 / A7XX, chipID=0x43030b00) TurnipMetal v1.0.0 ICB packets & invariants.
// Verifies:
//   1. All 4 A8XX -> A7XX register adaptations (PC_CNTL=0x9b00, VPC_PC_CNTL=0x9109, PC_RESTART_INDEX=0x9803,
//      SP_SHARED_CONSTANT_GFX=0xab40) plus A7XX-matching VFD/SP_CS registers (0xa00e, 0xa010, 0xa9b1, 0xa9d4, 0xa9df).
//   2. Odd-parity PM4 Type4/Type7 packet headers across DrawCommand, DispatchCommand, PatchCommand, and Jump.
//   3. Commands / DrawCommand / DispatchCommand / PatchCommand layout & primitive constants (incl. line-loop & tri-fan).
//   4. Source-level invariants: A7XX register static_asserts & CP_ALWAYS_ON_COUNTER(A7XX) in record.cc (no A8XX CP_BARRIER).
#include <bit>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "../shader_abi.h"

namespace {

std::string readFile(const char *path) {
    std::ifstream in(path);
    if (!in) {
        std::fprintf(stderr, "FAIL: cannot open %s\n", path);
        std::abort();
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Independent odd-parity bit validator matching drivers/soc/gpu/kits/AdrenoPM4/AdrenoPM4.c.
constexpr bool validType4(uint32_t hdr, uint32_t expectedReg, uint32_t expectedCount) {
    const uint32_t type = hdr >> 28;
    const uint32_t regParity = (hdr >> 27) & 1u;
    const uint32_t reg = (hdr >> 8) & 0x7ffffu;
    const uint32_t cntParity = (hdr >> 7) & 1u;
    const uint32_t cnt = hdr & 0x7fu;
    const bool regOk = (std::popcount(reg) & 1) != int(regParity);
    const bool cntOk = (std::popcount(cnt) & 1) != int(cntParity);
    return type == 4u && reg == expectedReg && cnt == expectedCount && regOk && cntOk;
}

constexpr bool validType7(uint32_t hdr, uint32_t expectedOpcode, uint32_t expectedWords) {
    const uint32_t type = hdr >> 28;
    const uint32_t opParity = (hdr >> 23) & 1u;
    const uint32_t op = (hdr >> 16) & 0x7fu;
    const uint32_t lenParity = (hdr >> 15) & 1u;
    const uint32_t len = hdr & 0x7fffu;
    const bool opOk = (std::popcount(op) & 1) != int(opParity);
    const bool lenOk = (std::popcount(len) & 1) != int(lenParity);
    return type == 7u && op == expectedOpcode && len == expectedWords && opOk && lenOk;
}

void testA7xxRegistersAndHeaders() {
    using namespace shader;

    // 1. A7XX register offsets (verified against Mesa 410402205e a6xx.xml).
    static_assert(chipID == 0x43030b00u);
    static_assert(PC_CNTL == 0x9b00u);                // A8XX was 0x9b01
    static_assert(VPC_PC_CNTL == 0x9109u);            // A8XX was 0x930f
    static_assert(PC_RESTART_INDEX == 0x9803u);       // A8XX was 0x9b15
    static_assert(SP_SHARED_CONSTANT_GFX == 0xab40u); // A8XX was 0xab30
    static_assert(VFD_INDEX_OFFSET == 0xa00eu);
    static_assert(VFD_VERTEX_BUFFER == 0xa010u);
    static_assert(SP_CS_CNTL_1 == 0xa9b1u);
    static_assert(SP_CS_NDRANGE == 0xa9d4u);
    static_assert(SP_CS_NDRANGE_7 == 0xa9dfu);

    // Push constant layout fits comfortably inside A7XX SP_SHARED_CONSTANT_GFX (64 dwords = 256 B).
    static_assert(pushConstantBytes(false) == 16u);
    static_assert(pushConstantBytes(true) == 64u);
    static_assert(mostPushConstantBytes / 4u == 16u && mostPushConstantBytes / 4u <= 64u);
    static_assert(recordAddressOffset(Stage::Vertex) == 0u);
    static_assert(recordAddressOffset(Stage::Fragment) == 8u);
    static_assert(bufferTableOffset(Stage::Fragment) == 16u);
    static_assert(bufferTableOffset(Stage::Vertex) == 24u);
    static_assert(baseVertexOffset == 32u);
    static_assert(baseInstanceOffset == 36u);

    // 2. Verify odd-parity PM4 packet headers for draw, patch, dispatch, and jump commands.
    constexpr uint32_t hPcCntl = registerPacket(PC_CNTL, 1);
    constexpr uint32_t hVpcPcCntl = registerPacket(VPC_PC_CNTL, 1);
    constexpr uint32_t hRestart = registerPacket(PC_RESTART_INDEX, 1);
    constexpr uint32_t hVfdOffset = registerPacket(VFD_INDEX_OFFSET, 2);
    constexpr uint32_t hTables = DrawCommand::tablesPacket;
    constexpr uint32_t hBase = registerPacket(SP_SHARED_CONSTANT_GFX + baseVertexOffset / 4, 2);
    constexpr uint32_t hPatchConst = PatchCommand::constantsPacket;

    static_assert(hPcCntl == 0x409b0001u && validType4(hPcCntl, 0x9b00u, 1));
    static_assert(hVpcPcCntl == 0x40910901u && validType4(hVpcPcCntl, 0x9109u, 1));
    static_assert(hRestart == 0x40980301u && validType4(hRestart, 0x9803u, 1));
    static_assert(hVfdOffset == 0x40a00e02u && validType4(hVfdOffset, 0xa00eu, 2));
    static_assert(hTables == 0x40ab4404u && validType4(hTables, 0xab44u, 4));
    static_assert(hBase == 0x40ab4802u && validType4(hBase, 0xab48u, 2));
    static_assert(validType4(hPatchConst, SP_SHARED_CONSTANT_GFX + patchOffset / 4, sizeof(PatchConstants) / 4));
    static_assert(validType7(nothing, CP_NOP, 0));
    static_assert(validType7(DrawCommand::plainRest, CP_NOP, 3));
    static_assert(validType7(DrawCommand::plainDraw, CP_DRAW_INDX_OFFSET, 3));
    static_assert(validType7(DrawCommand::packets[DrawCommand::drawAt], CP_DRAW_INDX_OFFSET, 7));
    static_assert(validType7(DispatchCommand::waits[0], CP_WAIT_FOR_IDLE, 0));
    static_assert(validType7(DispatchCommand::waits[1], CP_CCHE_INVALIDATE, 0));
    static_assert(validType7(DispatchCommand::waits[2], CP_WAIT_FOR_ME, 0));
    static_assert(validType7(Jump::to(0x1000, 4).words[1], CP_INDIRECT_BUFFER_CHAIN, 3));

    // Verify DrawCommand::packets[] embeds the exact A7XX headers at expected slots.
    static_assert(DrawCommand::packets[0] == hPcCntl);
    static_assert(DrawCommand::packets[2] == hVpcPcCntl);
    static_assert(DrawCommand::packets[4] == hRestart);
    static_assert(DrawCommand::packets[6] == hVfdOffset);
    static_assert(DrawCommand::packets[9] == hBase);

    // Verify all 31 vertex buffer descriptor packets (0..30) fit in A7XX's 32-slot VFD_VERTEX_BUFFER array.
    for (uint32_t n = 0; n < 31; ++n) {
        assert(validType4(DrawCommand::vertexPacket(n), 0xa010u + 4u * n, 3u));
    }

    // Verify initiator & strip constants (including 54f266d8 line-loop + tri-fan).
    static_assert(DrawCommand::plain == ((1u << 8) | (2u << 6)));
    static_assert(DrawCommand::indices8 == (1u << 8));
    static_assert(DrawCommand::indices16 == ((1u << 8) | (1u << 10)));
    static_assert(DrawCommand::indices32 == ((1u << 8) | (2u << 10)));
    static_assert((DrawCommand::primitives & 0xfffffu) == 0x64329u);
    static_assert((DrawCommand::strips & 0b10100u) == 0b10100u);
    static_assert(sizeof(Commands) == 64);
}

void testCompileKeyAndArguments() {
    using namespace shader;

    Arguments a{};
    a.buffers = 0b111u;
    a.textures[0] = 0b11u;
    a.samplers = 0b11u;
    assert(a.bufferOffset(2) == 16u);
    assert(a.textureOffset(0) == 24u);
    assert(a.samplerOffset(0) == 32u);

    a.buffersApart = 1;
    assert(a.bufferOffset(2) == 2u * bufferTableStride);
    assert(a.textureOffset(0) == 0u);
    assert(a.textureOffset(1) == 4u);
    assert(a.samplerOffset(0) == 8u);
    assert(a.samplerOffset(1) == 12u);

    static_assert(std::has_unique_object_representations_v<CompileKey>);
    CompileKey k{};
    k.flipsPointCoord = 1;
    k.takesCommands = 1;
    k.deeperCalls = endlessCalls;
    assert(k.flipsPointCoord == 1 && k.takesCommands == 1 && k.deeperCalls == endlessCalls);
}

void testSourceInvariants() {
    // record.cc A7XX assertions + A7XX timestamp preserved (no A8XX CP_BARRIER).
    const std::string recCc = readFile("userland/metal/backend/record.cc");
    assert(recCc.find("REG_A6XX_PC_CNTL") != std::string::npos);
    assert(recCc.find("REG_A7XX_VPC_PC_CNTL") != std::string::npos);
    assert(recCc.find("REG_A6XX_PC_RESTART_INDEX") != std::string::npos);
    assert(recCc.find("REG_A7XX_SP_SHARED_CONSTANT_GFX(0)") != std::string::npos);
    assert(recCc.find("CP_ALWAYS_ON_COUNTER(A7XX)") != std::string::npos);
    assert(recCc.find("CP_ALWAYS_ON_COUNTER(A8XX)") == std::string::npos);
    assert(recCc.find("tu_cs_emit_pkt7(cs, CP_BARRIER") == std::string::npos);

    // IndirectCommands.h inherits AdrenoResource (zero-ARC _retainer).
    const std::string icbH = readFile("userland/metal/driver/IndirectCommands.h");
    assert(icbH.find("@interface AdrenoIndirectCommands : AdrenoResource") != std::string::npos);
}

}  // namespace

int main() {
    testA7xxRegistersAndHeaders();
    testCompileKeyAndArguments();
    testSourceInvariants();
    std::printf("PASS: test_metal_icb_a735_packets (A7XX regs, odd-parity Draw/Patch/Dispatch/Jump PM4 headers, TurnipMetal v1.0.0 ABI)\n");
    return 0;
}
