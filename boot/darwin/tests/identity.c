// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef size_t UINTN;
typedef char CHAR8;
typedef bool BOOLEAN;
typedef void VOID;
#define TRUE true
#define FALSE false

#ifndef DARWIN_IDENTITY_HOST_TEST
#define DARWIN_IDENTITY_HOST_TEST
#endif
#include "DarwinBundle.h"

static UINT16 get_le16(const UINT8 *p)
{
    return (UINT16)p[0] | ((UINT16)p[1] << 8);
}

static UINT32 get_le32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static void put_le32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)v;
    p[1] = (UINT8)(v >> 8);
    p[2] = (UINT8)(v >> 16);
    p[3] = (UINT8)(v >> 24);
}

static UINT32 crc32_ieee(const UINT8 *d, UINTN n)
{
    UINT32 c = 0xFFFFFFFFU;
    for (UINTN i = 0; i < n; ++i) {
        c ^= d[i];
        for (UINTN b = 0; b < 8U; ++b) c = (c >> 1) ^ (0xEDB88320U & (0U - (c & 1U)));
    }
    return ~c;
}

static const UINT8 kSystemGuid[16] = {
    0x40, 0xA0, 0xDD, 0xD2, 0x77, 0xF8, 0x43, 0x92, 0xB4, 0xA3, 0x1E, 0x73, 0x04, 0x20, 0x65, 0x16
};
static const UINT8 kAppleGuid[16] = {
    0x7C, 0x43, 0x61, 0x10, 0xAB, 0x2A, 0x4B, 0xBB, 0xA8, 0x80, 0xFE, 0x41, 0x99, 0x5C, 0x9F, 0x82
};
static const UINT8 kEfiGlobalGuid[16] = {
    0x4D, 0x1E, 0xDE, 0x05, 0x38, 0xC7, 0x4A, 0x6A, 0x9C, 0xC6, 0x4B, 0xCC, 0xA8, 0xB3, 0x8C, 0x14
};
static const UINT8 kWifiGuid[16] = {
    0x36, 0xC2, 0x8A, 0xB5, 0x65, 0x66, 0x4C, 0x50, 0x9E, 0xBD, 0xCB, 0xB9, 0x20, 0xF8, 0x38, 0x43
};

static void build_v3_nvram(UINT8 *nv, UINT32 sz, UINT32 sys_sz, UINT32 com_sz)
{
    assert(sz >= 24U && com_sz >= 24U && sys_sz + com_sz == sz);
    memset(nv, 0xFF, sz);
    memset(nv, 0, 24);
    put_le32(nv + 0U, 0x4E565633U); // 'NVV3'
    put_le32(nv + 4U, sz);
    put_le32(nv + 8U, 1U); // generation
    nv[14] = 1U; // version
    put_le32(nv + 16U, sys_sz);
    put_le32(nv + 20U, com_sz);
}

// Independent reader mirroring XNU IONVRAMV3Handler.cpp (store header, variable header, CRC-32, 0xFF tail).
static const UINT8 *v3_find_var(const UINT8 *nv, UINTN sz, const UINT8 guid[16], const char *name,
                                UINTN *out_len, UINTN *out_count, bool *out_in_system,
                                UINTN *out_sys_used, UINTN *out_com_used)
{
    assert(sz >= 24U);
    assert(get_le32(nv + 0U) == 0x4E565633U);
    assert(get_le32(nv + 4U) == (UINT32)sz);
    assert(nv[14] == 1U);
    UINT32 sys_cap = get_le32(nv + 16U);
    UINT32 com_raw = get_le32(nv + 20U);
    assert(com_raw >= 24U && (UINT64)sys_cap + (UINT64)com_raw == (UINT64)sz);
    UINT32 com_cap = com_raw - 24U;

    UINTN off = 24U, sys_used = 0, com_used = 0, count = 0;
    const UINT8 *found_data = NULL;
    UINTN found_len = 0;
    bool found_sys = false;
    UINTN target_nlen = strlen(name) + 1U;

    while (off + 36U < sz) {
        bool all_clear = true;
        for (UINTN i = 0; i < 36U; ++i) {
            if (nv[off + i] != 0x00U && nv[off + i] != 0xFFU) {
                all_clear = false;
                break;
            }
        }
        if (all_clear) break;

        assert(get_le16(nv + off + 0U) == 0x55AAU);
        assert(nv[off + 2U] == 0x7FU); // VAR_ADDED
        UINT32 nsz = get_le32(nv + off + 8U);
        UINT32 dsz = get_le32(nv + off + 12U);
        assert(nsz >= 2U && nsz <= sz - off - 36U && dsz <= sz - off - 36U - nsz);
        const UINT8 *vname = nv + off + 36U;
        assert(vname[nsz - 1U] == '\0');
        assert(strlen((const char *)vname) + 1U == nsz);
        const UINT8 *vdata = vname + nsz;
        assert(get_le32(nv + off + 32U) == crc32_ieee(vdata, dsz));

        bool in_sys = (sys_cap != 0U) && memcmp(nv + off + 16U, kSystemGuid, 16U) == 0;
        UINTN vlen = 36U + nsz + dsz;
        if (in_sys) {
            sys_used += vlen;
            assert(sys_used <= sys_cap);
        } else {
            com_used += vlen;
            assert(com_used <= com_cap);
        }

        if (memcmp(nv + off + 16U, guid, 16U) == 0 && nsz == target_nlen && memcmp(vname, name, nsz) == 0) {
            ++count;
            found_data = vdata;
            found_len = dsz;
            found_sys = in_sys;
        }
        off += vlen;
    }
    for (UINTN i = off; i < sz; ++i) {
        assert(nv[i] == 0xFFU);
    }

    if (out_len) *out_len = found_len;
    if (out_count) *out_count = count;
    if (out_in_system) *out_in_system = found_sys;
    if (out_sys_used) *out_sys_used = sys_used;
    if (out_com_used) *out_com_used = com_used;
    return found_data;
}

static void pack_v2(UINT8 out[64], const UINT8 ecid[8], const UINT8 mac[6], const char *serial, const char *mlb)
{
    memset(out, 0, 64);
    memcpy(out, "DRID", 4);
    out[4] = 2U;
    memcpy(out + 8, ecid, 8);
    memcpy(out + 16, mac, 6);
    memcpy(out + 28, serial, 10);
    memcpy(out + 38, mlb, 17);
    put_le32(out + 60, crc32_ieee(out, 60));
}

static void test_identity_v2(void)
{
    const UINT8 ecid[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    const UINT8 mac[6] = {0x02, 0x00, 0xFF, 0x10, 0x00, 0x42};
    const char *serial = "C02ABCDEF1";
    const char *mlb = "C021234567890ABCD";

    UINT8 v2[64];
    pack_v2(v2, ecid, mac, serial, mlb);
    DEVICE_IDENTITY id;
    assert(darwin_identity_parse(v2, sizeof(v2), &id) == NULL);
    assert(id.Present);
    assert(memcmp(id.Ecid, ecid, 8) == 0);
    assert(memcmp(id.WifiMac, mac, 6) == 0);
    assert(strcmp(id.Serial, serial) == 0);
    assert(strcmp(id.Mlb, mlb) == 0);

    // Every single byte flip must be rejected.
    for (UINTN i = 0; i < sizeof(v2); ++i) {
        UINT8 bad[64];
        memcpy(bad, v2, sizeof(v2));
        bad[i] ^= 0x01U;
        assert(darwin_identity_parse(bad, sizeof(bad), &id) != NULL);
        assert(!id.Present);
    }

    // Loader rejects 32-byte v1 records (host installer upgrades v1 -> v2 beforehand).
    UINT8 v1[32] = {0};
    memcpy(v1, "DRID", 4);
    v1[4] = 1U;
    memcpy(v1 + 8, ecid, 8);
    memcpy(v1 + 16, mac, 6);
    put_le32(v1 + 28, crc32_ieee(v1, 28));
    assert(strcmp(darwin_identity_parse(v1, sizeof(v1), &id), "size") == 0);
    assert(!id.Present);

    // Reject wrong version, non-zero padding, zero ECID, multicast/zero MAC, non-upper-alnum serial/MLB.
    UINT8 bad[64];
    memcpy(bad, v2, 64); bad[4] = 1U; put_le32(bad + 60, crc32_ieee(bad, 60));
    assert(strcmp(darwin_identity_parse(bad, 64, &id), "format") == 0);

    memcpy(bad, v2, 64); bad[22] = 1U; put_le32(bad + 60, crc32_ieee(bad, 60));
    assert(strcmp(darwin_identity_parse(bad, 64, &id), "format") == 0);

    memcpy(bad, v2, 64); bad[55] = 1U; put_le32(bad + 60, crc32_ieee(bad, 60));
    assert(strcmp(darwin_identity_parse(bad, 64, &id), "format") == 0);

    memcpy(bad, v2, 64); memset(bad + 8, 0, 8); put_le32(bad + 60, crc32_ieee(bad, 60));
    assert(strcmp(darwin_identity_parse(bad, 64, &id), "ECID") == 0);

    memcpy(bad, v2, 64); bad[16] |= 1U; put_le32(bad + 60, crc32_ieee(bad, 60));
    assert(strcmp(darwin_identity_parse(bad, 64, &id), "MAC") == 0);

    memcpy(bad, v2, 64); memset(bad + 16, 0, 6); put_le32(bad + 60, crc32_ieee(bad, 60));
    assert(strcmp(darwin_identity_parse(bad, 64, &id), "MAC") == 0);

    memcpy(bad, v2, 64); bad[28] = 'a'; put_le32(bad + 60, crc32_ieee(bad, 60));
    assert(strcmp(darwin_identity_parse(bad, 64, &id), "serial") == 0);

    memcpy(bad, v2, 64); bad[38] = '-'; put_le32(bad + 60, crc32_ieee(bad, 60));
    assert(strcmp(darwin_identity_parse(bad, 64, &id), "MLB") == 0);
}

static void run_v3_roundtrip(UINT8 *nv, UINTN sz)
{
    static const char kMlbKey[] = "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:MLB";
    static const char kMlbLowerKey[] = "4d1ede05-38c7-4a6a-9cc6-4bcca8b38c14:MLB";
    static const char kRomKey[] = "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:ROM";
    static const char kCustomSysKey[] = "40A0DDD2-77F8-4392-B4A3-1E7304206516:custom-sys";
    static const char kBootArgs[] = "-v keepsyms=1 debug=0x144";
    const char *mlb1 = "C021234567890ABCD";
    const char *mlb2 = "C029999999999ZZZZ";
    const UINT8 rom[6] = {0x02, 0x00, 0xFF, 0x10, 0x00, 0x42};
    const UINT8 apple_bin[5] = {0x00, 0xFF, 0x41, 0x00, 0xFF};
    const UINT8 prev_lang[4] = {'z', 'h', 0x00, 0xFF};
    const UINT8 custom_sys[3] = {0xFF, 0x00, 0x7A};

    // System region: allowlist keys (boot-args, prev-lang:kbd) and explicit system GUID key.
    assert(darwin_nvram_set_var(nv, sz, "boot-args", (const UINT8 *)kBootArgs, strlen(kBootArgs)));
    assert(darwin_nvram_set_var(nv, sz, "prev-lang:kbd", prev_lang, sizeof(prev_lang)));
    assert(darwin_nvram_set_var(nv, sz, kCustomSysKey, custom_sys, sizeof(custom_sys)));

    // Common region: third-party GUID (MLB/ROM) and Apple GUID (backlight-level).
    assert(darwin_nvram_set_var(nv, sz, kMlbKey, (const UINT8 *)mlb1, 17U));
    assert(darwin_nvram_set_var(nv, sz, kRomKey, rom, sizeof(rom)));
    assert(darwin_nvram_set_var(nv, sz, "backlight-level", apple_bin, sizeof(apple_bin)));

    UINTN len = 0, count = 0, sys_used = 0, com_used = 0;
    bool in_sys = false;
    const UINT8 *got = NULL;

    got = v3_find_var(nv, sz, kEfiGlobalGuid, "MLB", &len, &count, &in_sys, &sys_used, &com_used);
    assert(got && count == 1U && !in_sys && len == 17U && memcmp(got, mlb1, 17U) == 0);

    got = v3_find_var(nv, sz, kEfiGlobalGuid, "ROM", &len, &count, &in_sys, NULL, NULL);
    assert(got && count == 1U && !in_sys && len == sizeof(rom) && memcmp(got, rom, sizeof(rom)) == 0);

    got = v3_find_var(nv, sz, kAppleGuid, "backlight-level", &len, &count, &in_sys, NULL, NULL);
    assert(got && count == 1U && !in_sys && len == sizeof(apple_bin) && memcmp(got, apple_bin, sizeof(apple_bin)) == 0);

    got = v3_find_var(nv, sz, kSystemGuid, "boot-args", &len, &count, &in_sys, NULL, NULL);
    assert(got && count == 1U && in_sys && len == strlen(kBootArgs) && memcmp(got, kBootArgs, len) == 0);

    got = v3_find_var(nv, sz, kSystemGuid, "prev-lang:kbd", &len, &count, &in_sys, NULL, NULL);
    assert(got && count == 1U && in_sys && len == sizeof(prev_lang) && memcmp(got, prev_lang, sizeof(prev_lang)) == 0);

    got = v3_find_var(nv, sz, kSystemGuid, "custom-sys", &len, &count, &in_sys, NULL, NULL);
    assert(got && count == 1U && in_sys && len == sizeof(custom_sys) && memcmp(got, custom_sys, sizeof(custom_sys)) == 0);

    UINTN expected_sys = (36U + 10U + strlen(kBootArgs)) + (36U + 14U + sizeof(prev_lang)) +
                         (36U + 11U + sizeof(custom_sys));
    UINTN expected_com = (36U + 4U + 17U) + (36U + 4U + sizeof(rom)) + (36U + 16U + sizeof(apple_bin));
    assert(sys_used == expected_sys && com_used == expected_com);

    // Overwrite same-name variables (same length, grow, shrink, lowercase GUID alias, idempotent rewrite).
    assert(darwin_nvram_set_var(nv, sz, kMlbKey, (const UINT8 *)mlb2, 17U));
    got = v3_find_var(nv, sz, kEfiGlobalGuid, "MLB", &len, &count, &in_sys, NULL, NULL);
    assert(got && count == 1U && !in_sys && len == 17U && memcmp(got, mlb2, 17U) == 0);

    const char *long_mlb = "LONGERMLBVALUE0123456789EXTRA";
    assert(darwin_nvram_set_var(nv, sz, kMlbLowerKey, (const UINT8 *)long_mlb, strlen(long_mlb)));
    got = v3_find_var(nv, sz, kEfiGlobalGuid, "MLB", &len, &count, &in_sys, NULL, NULL);
    assert(got && count == 1U && !in_sys && len == strlen(long_mlb) && memcmp(got, long_mlb, len) == 0);

    assert(darwin_nvram_set_var(nv, sz, kMlbKey, (const UINT8 *)mlb1, 17U));
    got = v3_find_var(nv, sz, kEfiGlobalGuid, "MLB", &len, &count, &in_sys, &sys_used, &com_used);
    assert(got && count == 1U && !in_sys && len == 17U && memcmp(got, mlb1, 17U) == 0);
    assert(sys_used == expected_sys && com_used == expected_com);

    // All sibling variables remain exact after shifts.
    got = v3_find_var(nv, sz, kEfiGlobalGuid, "ROM", &len, &count, &in_sys, NULL, NULL);
    assert(got && count == 1U && len == sizeof(rom) && memcmp(got, rom, sizeof(rom)) == 0);
    got = v3_find_var(nv, sz, kAppleGuid, "backlight-level", &len, &count, &in_sys, NULL, NULL);
    assert(got && count == 1U && len == sizeof(apple_bin) && memcmp(got, apple_bin, sizeof(apple_bin)) == 0);
    got = v3_find_var(nv, sz, kSystemGuid, "boot-args", &len, &count, &in_sys, NULL, NULL);
    assert(got && count == 1U && len == strlen(kBootArgs) && memcmp(got, kBootArgs, len) == 0);

    UINT8 *snap = malloc(sz);
    assert(snap != NULL);
    memcpy(snap, nv, sz);
    assert(darwin_nvram_set_var(nv, sz, kMlbKey, (const UINT8 *)mlb1, 17U));
    assert(memcmp(snap, nv, sz) == 0);

    // Overwrite system variable with larger value, then restore.
    const char *new_ba = "-v keepsyms=1";
    assert(darwin_nvram_set_var(nv, sz, "boot-args", (const UINT8 *)new_ba, strlen(new_ba)));
    got = v3_find_var(nv, sz, kSystemGuid, "boot-args", &len, &count, &in_sys, NULL, NULL);
    assert(got && count == 1U && in_sys && len == strlen(new_ba) && memcmp(got, new_ba, len) == 0);

    // Large binary common variable (20 KiB, simulating preferred-networks) with 0x00 and 0xFF.
    UINT8 *big = malloc(20480U);
    assert(big != NULL);
    for (UINTN i = 0; i < 20480U; ++i) big[i] = (UINT8)((i & 1U) ? 0xFFU : (i & 0xFEU));
    big[0] = 0x00U;
    assert(darwin_nvram_set_var(nv, sz, "36C28AB5-6566-4C50-9EBD-CBB920F83843:preferred-networks", big, 20480U));
    got = v3_find_var(nv, sz, kWifiGuid, "preferred-networks", &len, &count, &in_sys, NULL, NULL);
    assert(got && count == 1U && !in_sys && len == 20480U && memcmp(got, big, 20480U) == 0);
    free(big);
    free(snap);
}

static void test_v3_nvram(const char *proxy_path)
{
    // Pass 1: 64 KiB V3 store built in C; Pass 2 (when provided): empty_nvram_proxy() output from Python.
    UINT8 nv[65536];
    build_v3_nvram(nv, sizeof(nv), 0x4000U, 0xC000U);
    run_v3_roundtrip(nv, sizeof(nv));

    if (proxy_path) {
        FILE *fp = fopen(proxy_path, "rb");
        assert(fp != NULL);
        UINT8 *proxy = malloc(sizeof(nv));
        assert(proxy != NULL);
        assert(fread(proxy, 1, sizeof(nv), fp) == sizeof(nv));
        assert(fgetc(fp) == EOF);
        fclose(fp);
        run_v3_roundtrip(proxy, sizeof(nv));
        free(proxy);
    }

    // Stores larger than 64 KiB work without an artificial 64 KiB limit.
    UINT8 *large = malloc(81920U);
    assert(large != NULL);
    build_v3_nvram(large, 81920U, 0x4000U, 81920U - 0x4000U);
    assert(darwin_nvram_set_var(large, 81920U, "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:MLB",
                                (const UINT8 *)"C021234567890ABCD", 17U));
    UINTN len = 0, count = 0;
    bool in_sys = false;
    const UINT8 *got = v3_find_var(large, 81920U, kEfiGlobalGuid, "MLB", &len, &count, &in_sys, NULL, NULL);
    assert(got && count == 1U && !in_sys && len == 17U);
    free(large);

    // Region-full boundaries on compact bank (size=512, system=128, common=384 -> common_cap=360).
    UINT8 small[512], snap[512];
    build_v3_nvram(small, sizeof(small), 128U, 384U);
    UINT8 com_fill[322]; // 36 + 2 ("k") + 322 = 360 == common_cap
    memset(com_fill, 0xAA, sizeof(com_fill));
    com_fill[0] = 0x00U;
    com_fill[1] = 0xFFU;
    assert(darwin_nvram_set_var(small, sizeof(small), "k", com_fill, sizeof(com_fill)));
    memcpy(snap, small, sizeof(small));
    // Common is full: new common insert and 1-byte grow must fail and leave image untouched.
    assert(!darwin_nvram_set_var(small, sizeof(small), "m", (const UINT8 *)"1", 1U));
    assert(memcmp(snap, small, sizeof(small)) == 0);
    UINT8 com_over[323];
    memset(com_over, 0xBB, sizeof(com_over));
    assert(!darwin_nvram_set_var(small, sizeof(small), "k", com_over, sizeof(com_over)));
    assert(memcmp(snap, small, sizeof(small)) == 0);

    // System region still has its full 128-byte budget while common is full.
    UINT8 sys_fill[82]; // 36 + 10 ("boot-args") + 82 = 128 == system_cap
    memset(sys_fill, 'z', sizeof(sys_fill));
    assert(darwin_nvram_set_var(small, sizeof(small), "boot-args", sys_fill, sizeof(sys_fill)));
    memcpy(snap, small, sizeof(small));
    assert(!darwin_nvram_set_var(small, sizeof(small), "darkboot", (const UINT8 *)"true", 4U));
    assert(memcmp(snap, small, sizeof(small)) == 0);
    UINTN sys_used = 0, com_used = 0;
    got = v3_find_var(small, sizeof(small), kAppleGuid, "k", &len, &count, &in_sys, &sys_used, &com_used);
    assert(got && count == 1U && !in_sys && len == sizeof(com_fill) && memcmp(got, com_fill, len) == 0);
    assert(sys_used == 128U && com_used == 360U);

    // Reject corrupt store/variable headers, CRC mismatches, trailing garbage and invalid arguments.
    UINT8 bad[512];
    build_v3_nvram(bad, sizeof(bad), 128U, 384U);
    assert(darwin_nvram_set_var(bad, sizeof(bad), "k", (const UINT8 *)"v", 1U));

    UINT8 mut[512];
    memcpy(mut, bad, sizeof(bad)); mut[0] ^= 1U; memcpy(snap, mut, sizeof(mut));
    assert(!darwin_nvram_set_var(mut, sizeof(mut), "x", (const UINT8 *)"1", 1U));
    assert(memcmp(snap, mut, sizeof(mut)) == 0);

    memcpy(mut, bad, sizeof(bad)); mut[14] = 2U; memcpy(snap, mut, sizeof(mut));
    assert(!darwin_nvram_set_var(mut, sizeof(mut), "x", (const UINT8 *)"1", 1U));
    assert(memcmp(snap, mut, sizeof(mut)) == 0);

    memcpy(mut, bad, sizeof(bad)); put_le32(mut + 4U, 256U); memcpy(snap, mut, sizeof(mut));
    assert(!darwin_nvram_set_var(mut, sizeof(mut), "x", (const UINT8 *)"1", 1U));
    assert(memcmp(snap, mut, sizeof(mut)) == 0);

    memcpy(mut, bad, sizeof(bad)); put_le32(mut + 20U, 20U); memcpy(snap, mut, sizeof(mut));
    assert(!darwin_nvram_set_var(mut, sizeof(mut), "x", (const UINT8 *)"1", 1U));
    assert(memcmp(snap, mut, sizeof(mut)) == 0);

    memcpy(mut, bad, sizeof(bad)); put_le32(mut + 16U, 256U); memcpy(snap, mut, sizeof(mut));
    assert(!darwin_nvram_set_var(mut, sizeof(mut), "x", (const UINT8 *)"1", 1U));
    assert(memcmp(snap, mut, sizeof(mut)) == 0);

    // Corrupt startId, state, CRC32, and trailing 0xFF area.
    memcpy(mut, bad, sizeof(bad)); mut[24] = 0x00U; memcpy(snap, mut, sizeof(mut));
    assert(!darwin_nvram_set_var(mut, sizeof(mut), "x", (const UINT8 *)"1", 1U));
    assert(memcmp(snap, mut, sizeof(mut)) == 0);

    memcpy(mut, bad, sizeof(bad)); mut[26] = 0xFDU; memcpy(snap, mut, sizeof(mut));
    assert(!darwin_nvram_set_var(mut, sizeof(mut), "x", (const UINT8 *)"1", 1U));
    assert(memcmp(snap, mut, sizeof(mut)) == 0);

    memcpy(mut, bad, sizeof(bad)); mut[56] ^= 1U; memcpy(snap, mut, sizeof(mut));
    assert(!darwin_nvram_set_var(mut, sizeof(mut), "x", (const UINT8 *)"1", 1U));
    assert(memcmp(snap, mut, sizeof(mut)) == 0);

    memcpy(mut, bad, sizeof(bad)); mut[300] = 0x00U; memcpy(snap, mut, sizeof(mut));
    assert(!darwin_nvram_set_var(mut, sizeof(mut), "x", (const UINT8 *)"1", 1U));
    assert(memcmp(snap, mut, sizeof(mut)) == 0);

    // Short buffer and invalid keys.
    memcpy(snap, bad, sizeof(bad));
    assert(!darwin_nvram_set_var(bad, 16U, "x", (const UINT8 *)"1", 1U));
    assert(!darwin_nvram_set_var(bad, sizeof(bad), "", (const UINT8 *)"1", 1U));
    assert(!darwin_nvram_set_var(bad, sizeof(bad), "bad=key", (const UINT8 *)"1", 1U));
    assert(memcmp(snap, bad, sizeof(bad)) == 0);
}

static UINTN append_prop(UINT8 *buf, UINTN off, const char *key, const void *val, UINTN vlen)
{
    UINTN pad = (vlen + 3U) & ~(UINTN)3U;
    memset(buf + off, 0, 36U + pad);
    memcpy(buf + off, key, strlen(key));
    put_le32(buf + off + 32U, (UINT32)vlen);
    if (vlen) memcpy(buf + off + 36U, val, vlen);
    return off + 36U + pad;
}

static const UINT8 *find_adt_root_prop(const UINT8 *t, UINTN n, const char *key, UINTN *vlen)
{
    UINTN props = get_le32(t), pos = 8U;
    for (UINTN i = 0; i < props; ++i) {
        UINTN l = get_le32(t + pos + 32U), pad = (l + 3U) & ~(UINTN)3U;
        assert(pos + 36U + pad <= n);
        if (strcmp((const char *)(t + pos), key) == 0) {
            *vlen = l;
            return t + pos + 36U;
        }
        pos += 36U + pad;
    }
    return NULL;
}

static BOOLEAN walk_adt(const UINT8 *t, UINTN n, UINTN *pos, UINTN depth)
{
    if (depth > 8U || *pos + 8U > n) return FALSE;
    UINTN props = get_le32(t + *pos), kids = get_le32(t + *pos + 4U);
    *pos += 8U;
    for (UINTN i = 0; i < props; ++i) {
        if (*pos + 36U > n) return FALSE;
        UINTN l = get_le32(t + *pos + 32U), pad = (l + 3U) & ~(UINTN)3U;
        if (pad > n - *pos - 36U) return FALSE;
        *pos += 36U + pad;
    }
    for (UINTN i = 0; i < kids; ++i)
        if (!walk_adt(t, n, pos, depth + 1U)) return FALSE;
    return TRUE;
}

static void test_adt_upsert(void)
{
    UINT8 tree[8192];
    memset(tree, 0, sizeof(tree));
    UINTN off = 0;
    put_le32(tree + off, 2); put_le32(tree + off + 4, 2); off += 8;
    off = append_prop(tree, off, "name", "device-tree", 12);
    off = append_prop(tree, off, "model", "Mac17,11", 9);
    // Child 0: chosen (2 props, 1 child)
    put_le32(tree + off, 2); put_le32(tree + off + 4, 1); off += 8;
    off = append_prop(tree, off, "name", "chosen", 7);
    const UINT8 ecid[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    off = append_prop(tree, off, "unique-chip-id", ecid, 8);
    put_le32(tree + off, 1); put_le32(tree + off + 4, 0); off += 8;
    off = append_prop(tree, off, "name", "memory-map", 11);
    // Child 1: tail
    put_le32(tree + off, 1); put_le32(tree + off + 4, 0); off += 8;
    off = append_prop(tree, off, "name", "tail", 5);

    UINTN tlen = off, cap = off + DARWIN_ADT_EXTRA_BYTES;
    assert(DARWIN_ADT_EXTRA_BYTES == 4096);
    assert(cap <= sizeof(tree));

    assert(darwin_adt_set_root_property(tree, &tlen, cap, "serial-number", (const UINT8 *)"ABCDEFGH12", 11U));
    assert(darwin_adt_set_root_property(tree, &tlen, cap, "mlb-serial-number", (const UINT8 *)"1234567890ABCDEFG", 18U));
    assert(tlen == off + 48U + 56U);
    assert(get_le32(tree) == 4U);

    UINTN len = 0;
    const UINT8 *v = find_adt_root_prop(tree, tlen, "serial-number", &len);
    assert(v && len == 11U && strcmp((const char *)v, "ABCDEFGH12") == 0);
    v = find_adt_root_prop(tree, tlen, "mlb-serial-number", &len);
    assert(v && len == 18U && strcmp((const char *)v, "1234567890ABCDEFG") == 0);
    UINTN walk = 0;
    assert(walk_adt(tree, tlen, &walk, 0) && walk == tlen);

    // Replace existing properties (same size, growing, shrinking).
    assert(darwin_adt_set_root_property(tree, &tlen, cap, "serial-number", (const UINT8 *)"ZZZZZZZZ99", 11U));
    v = find_adt_root_prop(tree, tlen, "serial-number", &len);
    assert(v && len == 11U && strcmp((const char *)v, "ZZZZZZZZ99") == 0);
    UINTN before_grow = tlen;
    assert(darwin_adt_set_root_property(tree, &tlen, cap, "mlb-serial-number",
                                        (const UINT8 *)"LONGERMLBVALUE0123456789", 25U));
    assert(tlen == before_grow + 8U);
    assert(darwin_adt_set_root_property(tree, &tlen, cap, "mlb-serial-number",
                                        (const UINT8 *)"1234567890ABCDEFG", 18U));
    assert(tlen == before_grow);
    walk = 0;
    assert(walk_adt(tree, tlen, &walk, 0) && walk == tlen);

    // Reject capacity overflow (tree untouched), invalid keys, and truncated ADT.
    UINT8 snap[sizeof(tree)];
    memcpy(snap, tree, sizeof(tree));
    UINTN saved_len = tlen;
    assert(!darwin_adt_set_root_property(tree, &tlen, tlen + 16U, "extra-key", (const UINT8 *)"x", 2U));
    assert(tlen == saved_len && memcmp(snap, tree, sizeof(tree)) == 0);
    assert(!darwin_adt_set_root_property(tree, &tlen, cap, "", (const UINT8 *)"x", 2U));
    assert(!darwin_adt_set_root_property(tree, &tlen, cap, "01234567890123456789012345678901", (const UINT8 *)"x", 2U));
    UINTN trunc = 4U;
    assert(!darwin_adt_set_root_property(tree, &trunc, cap, "k", (const UINT8 *)"v", 2U));
}

int main(int argc, char **argv)
{
    test_identity_v2();
    test_v3_nvram(argc > 1 ? argv[1] : NULL);
    test_adt_upsert();
    return 0;
}
