// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../MuyuRpmhCmdDb.h"
#include "../MuyuThermalGuard.h"

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

int main()
{
    using namespace muyu_rpmh;

    uint8_t db[2048];
    memset(db, 0, sizeof(db));

    // 1. Bad magic & truncated buffer rejection.
    ArcAux arc{};
    BcmAux bcms[8]{};
    assert(!parseArcResource(nullptr, 512, "mx.lvl", arc));
    assert(!parseArcResource(db, 64, "mx.lvl", arc));
    assert(!parseArcResource(db, sizeof(db), "mx.lvl", arc));
    assert(parseBcmRange(db, 64, 0x50000u, 0x50070u, bcms, 8) == 0u);
    assert(parseBcmRange(db, sizeof(db), 0x50000u, 0x50070u, bcms, 8) == 0u);

    // Populate header magic and two slave resource headers: ARC (slv 3) and BCM (slv 5).
    wr32(db + 0u, 1u);
    wr32(db + 4u, kCmdDbMagic);

    // Slot 0: ARC (slv 3), hdrOff=0 (at 144), dataOff=256 (at 400), cnt=4
    wr16(db + 8u + 0u, kCmdDbSlvArc);
    wr16(db + 8u + 2u, 0u);
    wr16(db + 8u + 4u, 256u);
    wr16(db + 8u + 6u, 4u);

    // Slot 1: BCM (slv 5), hdrOff=128 (at 272), dataOff=512 (at 656), cnt=5
    wr16(db + 24u + 0u, kCmdDbSlvBcm);
    wr16(db + 24u + 2u, 128u);
    wr16(db + 24u + 4u, 512u);
    wr16(db + 24u + 6u, 5u);

    const uint16_t kArcLevels[16] = {
        0, 16, 48, 64, 128, 192, 256, 320, 384, 416, 0, 0, 0, 0, 0, 0
    };
    const char *kArcNames[4] = {"cx.lvl", "mx.lvl", "mxc.lvl", "mmcx.lvl"};
    const uint32_t kArcAddrs[4] = {0x30000u, 0x30010u, 0x300a0u, 0x30080u};
    for (unsigned i = 0; i < 4u; ++i) {
        uint8_t *e = db + kCmdDbHeaderBytes + i * 24u;
        const size_t nlen = strlen(kArcNames[i]);
        memcpy(e, kArcNames[i], nlen <= 8u ? nlen : 8u);
        wr32(e + 16u, kArcAddrs[i]);
        wr16(e + 20u, 32u);
        wr16(e + 22u, static_cast<uint16_t>(i * 32u));

        uint8_t *aux = db + kCmdDbHeaderBytes + 256u + i * 32u;
        for (unsigned j = 0; j < 16u; ++j)
            wr16(aux + j * 2u, kArcLevels[j]);
    }

    // Also put a 9th byte right after mmcx.lvl? Entry+8 is priority[0]; test copyEntryName directly.
    char exact8[9] = {};
    const uint8_t full8[8] = {'m', 'm', 'c', 'x', '.', 'l', 'v', 'l'};
    copyEntryName(full8, exact8);
    assert(strcmp(exact8, "mmcx.lvl") == 0);

    // 2. Test ARC parsing + hlvl lookup.
    assert(parseArcResource(db, sizeof(db), "mmcx.lvl", arc));
    assert(arc.found && arc.addr == 0x30080u && arc.count == 10u);
    assert(arc.levels[0] == 0u && arc.levels[6] == 256u && arc.levels[9] == 416u);

    assert(parseArcResource(db, sizeof(db), "mx.lvl", arc));
    assert(arc.found && arc.addr == 0x30010u && arc.count == 10u);
    assert(findArcHlvl(arc, 256u, 320u) == 6);
    assert(findArcHlvl(arc, 0u, 0u) == 0);
    assert(findArcHlvl(arc, 260u, 300u) == -1);
    assert(findArcHlvl(arc, 500u, 600u) == -1);
    assert(parseArcResource(db, sizeof(db), "mxc.lvl", arc) && arc.addr == 0x300a0u);
    assert(parseArcResource(db, sizeof(db), "cx.lvl", arc) && arc.addr == 0x30000u);
    assert(!parseArcResource(db, sizeof(db), "missing.lvl", arc));
    assert(!parseArcResource(db, sizeof(db), "toolongname", arc));

    // 3. Test BCM range parsing (`0x50000..0x50070`) including live SM8635 MM0(0x50028).
    struct Spec { const char *name; uint32_t addr; uint32_t unit; uint16_t width; uint8_t vcd; };
    const Spec specs[5] = {
        {"MC0", 0x50000u, 4200000u, 16u, 0u},
        {"SH0", 0x50004u, 1050u, 16u, 1u},
        {"MM0", 0x50028u, 2350000u, 64u, 4u},
        {"CN0", 0x50030u, 1000u, 8u, 2u},
        {"ACV", 0x50068u, 1u, 1u, 7u},
    };
    for (unsigned i = 0; i < 5u; ++i) {
        uint8_t *e = db + kCmdDbHeaderBytes + 128u + i * 24u;
        memcpy(e, specs[i].name, strlen(specs[i].name));
        wr32(e + 16u, specs[i].addr);
        wr16(e + 20u, 8u);
        wr16(e + 22u, static_cast<uint16_t>(i * 16u));

        uint8_t *aux = db + kCmdDbHeaderBytes + 512u + i * 16u;
        wr32(aux + 0u, specs[i].unit);
        wr16(aux + 4u, specs[i].width);
        aux[6] = specs[i].vcd;
    }

    const unsigned bcnt = parseBcmRange(db, sizeof(db), 0x50000u, 0x50070u, bcms, 8);
    assert(bcnt == 5u);
    assert(strcmp(bcms[0].name, "MC0") == 0 && bcms[0].unit == 4200000u && bcms[0].width == 16u && bcms[0].vcd == 0u);
    assert(strcmp(bcms[1].name, "SH0") == 0 && bcms[1].unit == 1050u && bcms[1].width == 16u && bcms[1].vcd == 1u);
    assert(strcmp(bcms[2].name, "MM0") == 0 && bcms[2].addr == 0x50028u &&
           bcms[2].unit == 2350000u && bcms[2].width == 64u && bcms[2].vcd == 4u);
    assert(strcmp(bcms[3].name, "CN0") == 0 && bcms[3].unit == 1000u && bcms[3].width == 8u && bcms[3].vcd == 2u);
    assert(strcmp(bcms[4].name, "ACV") == 0 && bcms[4].unit == 1u && bcms[4].width == 1u && bcms[4].vcd == 7u);

    // 4. Test dynamic MM0 / MC0 BCM encoding (never hardcoded).
    BcmAux mm0{};
    BcmAux mc0{};
    assert(findBcmByName(bcms, bcnt, "MM0", mm0));
    assert(findBcmByName(bcms, bcnt, "MC0", mc0));
    assert(!findBcmByName(bcms, bcnt, "MM9", mm0));
    assert(findBcmByName(bcms, bcnt, "MM0", mm0));

    // Cross-check MC0 Idle (547 MHz * 16 = 8,752 MB/s -> 0x0824) and High (3187 MHz * 16 -> 0x2f6d).
    assert(bcmDivCeilClamped(8752000000ull, mc0.unit) == 0x0824u);
    assert(bcmDivCeilClamped(50992000000ull, mc0.unit) == 0x2f6du);

    // Live-verified SM8635 muyu 3200x2136 @ 144 Hz 4 Bpp:
    //   avg = 3,937,075,200 B/s -> x = 1676 (0x68c), peak = 1.5x -> y = 2514 (0x9d2) -> 0x61a309d2.
    const uint64_t avg144 = 3200ull * 2136ull * 4ull * 144ull;
    const uint64_t peak144 = (avg144 * 3ull + 1ull) / 2ull;
    assert(encodeBcmVoteBps(mm0, avg144, peak144, true) == 0x61a309d2u);
    assert(encodeBcmVoteKbps(mm0, 3937076ull, 5905614ull, true) == 0x61a309d2u);

    // Release on panel dark -> COMMIT-only 0x40000000.
    assert(encodeBcmVoteBps(mm0, 0ull, 0ull, true) == 0x40000000u);
    assert(encodeBcmVoteBps(mm0, 0ull, 0ull, false) == 0u);
    // Saturation to 0x3fff for both x and y; zero-unit returns 0.
    assert(encodeBcmVoteBps(mm0, UINT64_MAX, UINT64_MAX, true) == (kBcmCommitBit | kBcmValidBit | (0x3fffu << 14) | 0x3fffu));
    BcmAux badBcm{};
    assert(encodeBcmVoteBps(badBcm, avg144, peak144, true) == 0u);

    // Display MM0 target scaling + panel dark release policy (MuyuThermalGuard.h).
    uint64_t tAvg = 1u, tPeak = 1u;
    {
        muyu_thermal::ScanoutFloor floor{};
        uint64_t a = 0, b = 0;
        floor.constrain(0, a, b);
        assert(!a && !b);
        floor.arm(100, avg144, peak144);
        floor.constrain(2099, a, b);
        assert(a == avg144 && b == peak144);
        a *= 2;
        floor.constrain(2099, a, b);
        assert(a == 2 * avg144);
        a = b = 0;
        floor.constrain(2100, a, b);
        assert(!a && !b);
        floor.arm(2100, avg144, peak144, true);
        floor.constrain(3602100, a, b);
        assert(a == avg144 && b == peak144);
        floor.arm(3602100, avg144, peak144);
        a = b = 0;
        floor.constrain(3604100, a, b);
        assert(!a && !b);
        floor.arm(3604100, avg144, peak144, true);
        floor = {};
        floor.constrain(2101, a, b);
        assert(!a && !b);
    }
    muyu_thermal::computeDisplayMm0TargetBps(true, 3937076ull, 5905614ull, avg144, peak144, tAvg, tPeak);
    assert(tAvg == 0ull && tPeak == 0ull);
    assert(encodeBcmVoteBps(mm0, tAvg, tPeak, true) == 0x40000000u);

    muyu_thermal::computeDisplayMm0TargetBps(false, 1640448ull, 1640448ull, 0ull, 0ull, tAvg, tPeak);
    assert(tAvg == 1640448000ull && tPeak == 2460672000ull);
    assert(encodeBcmVoteBps(mm0, tAvg, tPeak, true) == (kBcmCommitBit | kBcmValidBit | (699u << 14) | 1048u));

    muyu_thermal::computeDisplayMm0TargetBps(false, 1640448ull, 2460672ull, avg144, peak144, tAvg, tPeak);
    assert(tAvg == avg144 && tPeak == peak144);
    assert(encodeBcmVoteBps(mm0, tAvg, tPeak, true) == 0x61a309d2u);

    // Corrupted BCM aux offset / length should still return the entry safely without OOB reads.
    wr16(db + kCmdDbHeaderBytes + 128u + 22u, 60000u);
    BcmAux safeBcms[4]{};
    const unsigned bcnt2 = parseBcmRange(db, sizeof(db), 0x50000u, 0x50000u, safeBcms, 4);
    assert(bcnt2 == 1u && safeBcms[0].unit == 0u && safeBcms[0].width == 0u);

    printf("muyu_rpmh_cmddb_host: ALL TESTS PASSED\n");
    return 0;
}
