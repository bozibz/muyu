// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reads the DarwinBoot bundle and this tablet's identity from a FAT volume, and provides the pure-C v2 identity
// parser, V3 NVRAM variable writer and ADT root property upsert helper.
#ifndef DARWIN_IDENTITY_HOST_TEST
#include "DarwinBundle.h"
#include "Handoff.h"
#include <Library/ArmSmcLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/SimpleFileSystem.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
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
static inline VOID CopyMem(VOID *dst, const VOID *src, UINTN len) { if (len) memmove(dst, src, len); }
static inline VOID ZeroMem(VOID *dst, UINTN len) { if (len) memset(dst, 0, len); }
static inline VOID SetMem(VOID *dst, UINTN len, UINT8 val) { if (len) memset(dst, val, len); }
static inline int CompareMem(const VOID *a, const VOID *b, UINTN len) { return memcmp(a, b, len); }
#include "DarwinBundle.h"
#endif

static UINT16 darwin_le16(const UINT8 *p)
{
    return (UINT16)p[0] | ((UINT16)p[1] << 8);
}

static VOID darwin_put_le16(UINT8 *p, UINT16 v)
{
    p[0] = (UINT8)v;
    p[1] = (UINT8)(v >> 8);
}

static UINT32 darwin_le32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static VOID darwin_put_le32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)v;
    p[1] = (UINT8)(v >> 8);
    p[2] = (UINT8)(v >> 16);
    p[3] = (UINT8)(v >> 24);
}

static BOOLEAN darwin_is_zero(const UINT8 *p, UINTN n)
{
    UINT8 a = 0;
    for (UINTN i = 0; i < n; ++i) a |= p[i];
    return !a;
}

static UINT32 darwin_crc32(const UINT8 *d, UINTN n)
{
    UINT32 c = 0xFFFFFFFFU;
    for (UINTN i = 0; i < n; ++i) {
        c ^= d[i];
        for (UINTN b = 0; b < 8U; ++b) c = (c >> 1) ^ (0xEDB88320U & (0U - (c & 1U)));
    }
    return ~c;
}

static BOOLEAN darwin_is_upper_alnum(UINT8 b)
{
    return (b >= '0' && b <= '9') || (b >= 'A' && b <= 'Z');
}

// EFI/DARWIN/IDENTITY.BIN, written by the host installer (tools/installer/identity.py); 64 bytes (v2 only):
//    0  magic "DRID"
//    4  version, u16 little-endian: 2
//    6  zero (2 bytes)
//    8  ECID: /chosen/unique-chip-id (little-endian u64), not all zero
//   16  Wi-Fi MAC (and NVRAM ROM), first byte first: unicast, not all zero
//   22  zero (6 bytes)
//   28  serial number: 10 uppercase ASCII alphanumeric characters
//   38  MLB: 17 uppercase ASCII alphanumeric characters
//   55  zero (5 bytes)
//   60  CRC-32 (IEEE 802.3) of bytes 0-59, u32 little-endian
// The values identify this tablet: the checkpoints say whether the file was used, never what it holds.
const CHAR8 *darwin_identity_parse(const UINT8 *data, UINTN bytes, DEVICE_IDENTITY *out)
{
    ZeroMem(out, sizeof(*out));
    if (!data || bytes != DARWIN_IDENTITY_V2_BYTES) return "size";
    UINT16 ver = (UINT16)(data[4] | ((UINT16)data[5] << 8));
    if (CompareMem(data, "DRID", 4) || ver != 2U || data[6] || data[7]) return "format";
    if (darwin_crc32(data, DARWIN_IDENTITY_V2_BYTES - 4U) != darwin_le32(data + DARWIN_IDENTITY_V2_BYTES - 4U))
        return "checksum";
    if (!darwin_is_zero(data + 22, 6) || !darwin_is_zero(data + 55, 5)) return "format";
    if (darwin_is_zero(data + 8, 8)) return "ECID";
    if ((data[16] & 1U) || darwin_is_zero(data + 16, 6)) return "MAC";
    for (UINTN i = 0; i < DARWIN_SERIAL_LEN; ++i)
        if (!darwin_is_upper_alnum(data[28U + i])) return "serial";
    for (UINTN i = 0; i < DARWIN_MLB_LEN; ++i)
        if (!darwin_is_upper_alnum(data[38U + i])) return "MLB";
    CopyMem(out->Ecid, data + 8, 8);
    CopyMem(out->WifiMac, data + 16, DARWIN_ROM_LEN);
    CopyMem(out->Serial, data + 28, DARWIN_SERIAL_LEN);
    CopyMem(out->Mlb, data + 38, DARWIN_MLB_LEN);
    out->Serial[DARWIN_SERIAL_LEN] = '\0';
    out->Mlb[DARWIN_MLB_LEN] = '\0';
    out->Present = TRUE;
    return NULL;
}

static BOOLEAN darwin_cstr_eq(const CHAR8 *a, const CHAR8 *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static BOOLEAN darwin_hex_nibble(CHAR8 c, UINT8 *out)
{
    if (c >= '0' && c <= '9') { *out = (UINT8)(c - '0'); return TRUE; }
    if (c >= 'a' && c <= 'f') { *out = (UINT8)(c - 'a' + 10); return TRUE; }
    if (c >= 'A' && c <= 'F') { *out = (UINT8)(c - 'A' + 10); return TRUE; }
    return FALSE;
}

// Mirrors XNU iokit/Kernel/IONVRAM.cpp parseVariableName() + libkern/uuid/uuid.c uuid_parse().
static BOOLEAN darwin_parse_nvram_key(const CHAR8 *key, UINTN key_len,
                                      const UINT8 default_guid[16],
                                      UINT8 out_guid[16], const CHAR8 **out_name, UINTN *out_nlen)
{
    if (key_len > 37U && key[36] == ':' &&
        key[8] == '-' && key[13] == '-' && key[18] == '-' && key[23] == '-') {
        UINT8 parsed[16];
        UINTN pos = 0, byte_idx = 0;
        BOOLEAN ok = TRUE;
        while (pos < 36U) {
            if (pos == 8U || pos == 13U || pos == 18U || pos == 23U) {
                ++pos;
                continue;
            }
            UINT8 hi = 0, lo = 0;
            if (!darwin_hex_nibble(key[pos], &hi) || !darwin_hex_nibble(key[pos + 1U], &lo)) {
                ok = FALSE;
                break;
            }
            parsed[byte_idx++] = (UINT8)((hi << 4) | lo);
            pos += 2U;
        }
        if (ok && byte_idx == 16U) {
            CopyMem(out_guid, parsed, 16U);
            *out_name = key + 37U;
            *out_nlen = key_len - 37U;
            return TRUE;
        }
    }
    CopyMem(out_guid, default_guid, 16U);
    *out_name = key;
    *out_nlen = key_len;
    return FALSE;
}

// IONVRAMSystemVariableList from XNU iokit/IOKit/IOKitKeysPrivate.h:170-190.
static BOOLEAN darwin_is_system_var(const CHAR8 *name)
{
    static const CHAR8 *const kSystemVars[] = {
        "allow-root-hash-mismatch",
        "auto-boot",
        "auto-boot-halt-stage",
        "base-system-path",
        "boot-args",
        "boot-command",
        "boot-image",
        "bootdelay",
        "com.apple.System.boot-nonce",
        "darkboot",
        "emu",
        "one-time-boot-command",
        "policy-nonce-digests",
        "prevent-restores",
        "prev-lang:kbd",
        "root-live-fs",
        "sep-debug-args",
        "StartupMute",
        "SystemAudioVolume",
        "SystemAudioVolumeExtension",
        "SystemAudioVolumeSaved",
    };
    for (UINTN i = 0; i < sizeof(kSystemVars) / sizeof(kSystemVars[0]); ++i) {
        if (darwin_cstr_eq(name, kSystemVars[i])) return TRUE;
    }
    return FALSE;
}

// Parses an Apple Silicon V3 NVRAM image (/chosen/nvram-proxy-data), routes the key by GUID and
// IONVRAMSystemVariableList (XNU IONVRAM.cpp:547-574 / IONVRAMV3Handler.cpp:901-916), replaces an existing entry or
// appends a new one with IEEE CRC-32, and fills the free tail with 0xFF. Leaves nv untouched on failure.
BOOLEAN darwin_nvram_set_var(UINT8 *nv, UINTN sz, const CHAR8 *name, const UINT8 *val, UINTN vlen)
{
    enum {
        V3_STORE_HDR_BYTES = 24,
        V3_VAR_HDR_BYTES = 36,
        V3_STORE_SIG = 0x4E565633U,  // 'NVV3' (IONVRAMV3Handler.cpp:31)
        V3_STORE_VER = 1U,           // VARIABLE_STORE_VERSION (IONVRAMV3Handler.cpp:34)
        V3_VAR_DATA = 0x55AAU,       // VARIABLE_DATA (IONVRAMV3Handler.cpp:36)
        V3_VAR_ADDED = 0x7FU,        // VAR_ADDED (IONVRAMV3Handler.cpp:43)
    };
    // 40A0DDD2-77F8-4392-B4A3-1E7304206516 (IONVRAM.cpp:189)
    static const UINT8 kAppleSystemGuid[16] = {
        0x40, 0xA0, 0xDD, 0xD2, 0x77, 0xF8, 0x43, 0x92, 0xB4, 0xA3, 0x1E, 0x73, 0x04, 0x20, 0x65, 0x16
    };
    // 7C436110-AB2A-4BBB-A880-FE41995C9F82 (IONVRAM.cpp:193)
    static const UINT8 kAppleCommonGuid[16] = {
        0x7C, 0x43, 0x61, 0x10, 0xAB, 0x2A, 0x4B, 0xBB, 0xA8, 0x80, 0xFE, 0x41, 0x99, 0x5C, 0x9F, 0x82
    };

    if (!nv || !name || !name[0] || (!val && vlen) || sz < V3_STORE_HDR_BYTES || sz > 0xFFFFFFFFU || vlen > sz)
        return FALSE;

    UINTN full_len = 0;
    while (name[full_len]) {
        if (name[full_len] == '=' || full_len >= sz) return FALSE;
        ++full_len;
    }

    // Validate v3_store_header (IONVRAMV3Handler.cpp:53-63,97-99,611-616).
    if (darwin_le32(nv) != V3_STORE_SIG || darwin_le32(nv + 4U) != (UINT32)sz || nv[14] != V3_STORE_VER)
        return FALSE;
    UINTN system_cap = darwin_le32(nv + 16U);
    UINTN common_raw = darwin_le32(nv + 20U);
    if (common_raw < V3_STORE_HDR_BYTES || system_cap > sz || common_raw > sz - system_cap ||
        system_cap + common_raw != sz)
        return FALSE;
    UINTN common_cap = common_raw - V3_STORE_HDR_BYTES;

    // Resolve GUID and target region (IONVRAMV3Handler.cpp:901-916).
    UINT8 raw_guid[16], dest_guid[16];
    const CHAR8 *var_name = NULL;
    UINTN var_nlen = 0;
    darwin_parse_nvram_key(name, full_len, kAppleCommonGuid, raw_guid, &var_name, &var_nlen);
    if (!var_nlen || var_nlen >= sz) return FALSE;
    BOOLEAN is_sys_var = !CompareMem(raw_guid, kAppleSystemGuid, 16U) || darwin_is_system_var(var_name);
    if (system_cap != 0U) {
        CopyMem(dest_guid, is_sys_var ? kAppleSystemGuid : raw_guid, 16U);
    } else {
        CopyMem(dest_guid, is_sys_var ? kAppleCommonGuid : raw_guid, 16U);
    }
    BOOLEAN dest_is_sys = (system_cap != 0U) && is_sys_var;

    // Scan existing entries and verify the trailing 0xFF free area before mutating nv.
    UINTN off = V3_STORE_HDR_BYTES, match_off = 0, match_len = 0;
    UINTN sys_used = 0, com_used = 0;
    BOOLEAN found = FALSE;
    while (off < sz) {
        if (nv[off] == 0xFFU) {
            for (UINTN i = off; i < sz; ++i) {
                if (nv[i] != 0xFFU) return FALSE;
            }
            break;
        }
        if (sz - off <= V3_VAR_HDR_BYTES) return FALSE;
        const UINT8 *vh = nv + off;
        if (darwin_le16(vh) != V3_VAR_DATA || vh[2] != V3_VAR_ADDED) return FALSE;
        UINTN entry_nlen = darwin_le32(vh + 8U);
        UINTN entry_dlen = darwin_le32(vh + 12U);
        if (entry_nlen < 2U || entry_nlen > sz - off - V3_VAR_HDR_BYTES ||
            entry_dlen > sz - off - V3_VAR_HDR_BYTES - entry_nlen)
            return FALSE;
        const UINT8 *entry_name = vh + V3_VAR_HDR_BYTES;
        if (entry_name[entry_nlen - 1U] != '\0') return FALSE;
        for (UINTN i = 0; i < entry_nlen - 1U; ++i) {
            if (!entry_name[i] || entry_name[i] == '=') return FALSE;
        }
        const UINT8 *entry_data = entry_name + entry_nlen;
        if (darwin_crc32(entry_data, entry_dlen) != darwin_le32(vh + 32U)) return FALSE;

        UINTN entry_len = V3_VAR_HDR_BYTES + entry_nlen + entry_dlen;
        BOOLEAN entry_is_sys = (system_cap != 0U) && !CompareMem(vh + 16U, kAppleSystemGuid, 16U);
        if (entry_is_sys) {
            if (entry_len > system_cap - sys_used) return FALSE;
            sys_used += entry_len;
        } else {
            if (entry_len > common_cap - com_used) return FALSE;
            com_used += entry_len;
        }

        if (!CompareMem(vh + 16U, dest_guid, 16U) && entry_nlen == var_nlen + 1U &&
            !CompareMem(entry_name, var_name, var_nlen)) {
            if (found) return FALSE;
            found = TRUE;
            match_off = off;
            match_len = entry_len;
        }
        off += entry_len;
    }
    UINTN used_end = off;

    if (var_nlen + 1U > sz - V3_VAR_HDR_BYTES || vlen > sz - V3_VAR_HDR_BYTES - (var_nlen + 1U))
        return FALSE;
    UINTN new_len = V3_VAR_HDR_BYTES + var_nlen + 1U + vlen;
    UINTN region_cap = dest_is_sys ? system_cap : common_cap;
    UINTN region_used = dest_is_sys ? sys_used : com_used;
    if (new_len > region_cap - (region_used - match_len)) return FALSE;

    // Commit in-place: shift tail if replacing with a different size, write v3_var_header + name + data, 0xFF-fill tail.
    UINTN write_at = found ? match_off : used_end;
    if (found && new_len != match_len)
        CopyMem(nv + match_off + new_len, nv + match_off + match_len, used_end - (match_off + match_len));

    UINT8 *vh = nv + write_at;
    ZeroMem(vh, V3_VAR_HDR_BYTES);
    darwin_put_le16(vh, V3_VAR_DATA);
    vh[2] = V3_VAR_ADDED;
    darwin_put_le32(vh + 8U, (UINT32)(var_nlen + 1U));
    darwin_put_le32(vh + 12U, (UINT32)vlen);
    CopyMem(vh + 16U, dest_guid, 16U);
    darwin_put_le32(vh + 32U, darwin_crc32(val, vlen));
    CopyMem(vh + V3_VAR_HDR_BYTES, var_name, var_nlen + 1U);
    if (vlen) CopyMem(vh + V3_VAR_HDR_BYTES + var_nlen + 1U, val, vlen);

    UINTN new_used_end = used_end - match_len + new_len;
    SetMem(nv + new_used_end, sz - new_used_end, 0xFFU);
    return TRUE;
}

BOOLEAN darwin_nvram_delete_var(UINT8 *nv, UINTN sz, const CHAR8 *name)
{
    enum {
        V3_STORE_HDR_BYTES = 24,
        V3_VAR_HDR_BYTES = 36,
        V3_STORE_SIG = 0x4E565633U,
        V3_STORE_VER = 1U,
        V3_VAR_DATA = 0x55AAU,
        V3_VAR_ADDED = 0x7FU,
    };
    static const UINT8 kAppleSystemGuid[16] = {
        0x40, 0xA0, 0xDD, 0xD2, 0x77, 0xF8, 0x43, 0x92, 0xB4, 0xA3, 0x1E, 0x73, 0x04, 0x20, 0x65, 0x16
    };
    static const UINT8 kAppleCommonGuid[16] = {
        0x7C, 0x43, 0x61, 0x10, 0xAB, 0x2A, 0x4B, 0xBB, 0xA8, 0x80, 0xFE, 0x41, 0x99, 0x5C, 0x9F, 0x82
    };

    if (!nv || !name || !name[0] || sz < V3_STORE_HDR_BYTES || sz > 0xFFFFFFFFU) return FALSE;
    UINTN full_len = 0;
    while (name[full_len]) {
        if (name[full_len] == '=' || full_len >= sz) return FALSE;
        ++full_len;
    }
    if (darwin_le32(nv) != V3_STORE_SIG || darwin_le32(nv + 4U) != (UINT32)sz || nv[14] != V3_STORE_VER)
        return FALSE;
    UINTN system_cap = darwin_le32(nv + 16U);
    UINTN common_raw = darwin_le32(nv + 20U);
    if (common_raw < V3_STORE_HDR_BYTES || system_cap > sz || common_raw > sz - system_cap ||
        system_cap + common_raw != sz)
        return FALSE;

    UINT8 raw_guid[16], dest_guid[16];
    const CHAR8 *var_name = NULL;
    UINTN var_nlen = 0;
    darwin_parse_nvram_key(name, full_len, kAppleCommonGuid, raw_guid, &var_name, &var_nlen);
    if (!var_nlen || var_nlen >= sz) return FALSE;
    BOOLEAN is_sys_var = !CompareMem(raw_guid, kAppleSystemGuid, 16U) || darwin_is_system_var(var_name);
    if (system_cap != 0U) {
        CopyMem(dest_guid, is_sys_var ? kAppleSystemGuid : raw_guid, 16U);
    } else {
        CopyMem(dest_guid, is_sys_var ? kAppleCommonGuid : raw_guid, 16U);
    }

    UINTN off = V3_STORE_HDR_BYTES, match_off = 0, match_len = 0;
    BOOLEAN found = FALSE;
    while (off < sz) {
        if (nv[off] == 0xFFU) {
            for (UINTN i = off; i < sz; ++i) {
                if (nv[i] != 0xFFU) return FALSE;
            }
            break;
        }
        if (sz - off <= V3_VAR_HDR_BYTES) return FALSE;
        const UINT8 *vh = nv + off;
        if (darwin_le16(vh) != V3_VAR_DATA || vh[2] != V3_VAR_ADDED) return FALSE;
        UINTN entry_nlen = darwin_le32(vh + 8U);
        UINTN entry_dlen = darwin_le32(vh + 12U);
        if (entry_nlen < 2U || entry_nlen > sz - off - V3_VAR_HDR_BYTES ||
            entry_dlen > sz - off - V3_VAR_HDR_BYTES - entry_nlen)
            return FALSE;
        const UINT8 *entry_name = vh + V3_VAR_HDR_BYTES;
        if (entry_name[entry_nlen - 1U] != '\0') return FALSE;
        for (UINTN i = 0; i < entry_nlen - 1U; ++i) {
            if (!entry_name[i] || entry_name[i] == '=') return FALSE;
        }
        const UINT8 *entry_data = entry_name + entry_nlen;
        if (darwin_crc32(entry_data, entry_dlen) != darwin_le32(vh + 32U)) return FALSE;

        UINTN entry_len = V3_VAR_HDR_BYTES + entry_nlen + entry_dlen;
        if (!CompareMem(vh + 16U, dest_guid, 16U) && entry_nlen == var_nlen + 1U &&
            !CompareMem(entry_name, var_name, var_nlen)) {
            if (found) return FALSE;
            found = TRUE;
            match_off = off;
            match_len = entry_len;
        }
        off += entry_len;
    }
    if (!found) return FALSE;
    UINTN used_end = off;
    CopyMem(nv + match_off, nv + match_off + match_len, used_end - (match_off + match_len));
    SetMem(nv + (used_end - match_len), match_len, 0xFFU);
    return TRUE;
}

static BOOLEAN darwin_adt_prop(const UINT8 *t, UINTN n, UINTN pos, UINTN *vl, UINTN *pad)
{
    if (pos + 36U > n) return FALSE;
    UINTN l = darwin_le32(t + pos + 32U), p = (l + 3U) & ~(UINTN)3U;
    if (l > n - pos - 36U || p > n - pos - 36U) return FALSE;
    *vl = l;
    *pad = p;
    return TRUE;
}

// Inserts or replaces a property on ADT root (/). Apple Silicon publishes both serial-number and mlb-serial-number
// at root.
BOOLEAN darwin_adt_set_root_property(UINT8 *t, UINTN *tlen, UINTN cap,
                                     const CHAR8 *key, const UINT8 *val, UINTN vlen)
{
    UINTN klen = 0, pl, pad, pos = 8U;
    if (!t || !tlen || !key || (!val && vlen)) return FALSE;
    while (key[klen] && klen < 32U) ++klen;
    if (!klen || klen >= 32U || *tlen < 8U || *tlen > cap || vlen > cap) return FALSE;
    UINTN props = darwin_le32(t), np = (vlen + 3U) & ~(UINTN)3U, old_span = 0, new_span = 36U + np;
    for (UINTN i = 0; i < props; ++i) {
        if (!darwin_adt_prop(t, *tlen, pos, &pl, &pad)) return FALSE;
        if (!CompareMem(t + pos, key, klen + 1U)) {
            old_span = 36U + pad;
            break;
        }
        pos += 36U + pad;
    }
    if (new_span > old_span && new_span - old_span > cap - *tlen) return FALSE;
    if (new_span != old_span) CopyMem(t + pos + new_span, t + pos + old_span, *tlen - (pos + old_span));
    ZeroMem(t + pos, new_span);
    CopyMem(t + pos, key, klen);
    darwin_put_le32(t + pos + 32U, (UINT32)vlen);
    if (vlen) CopyMem(t + pos + 36U, val, vlen);
    if (!old_span) darwin_put_le32(t, (UINT32)(props + 1U));
    *tlen = *tlen - old_span + new_span;
    return TRUE;
}

static UINT32 darwin_rotr32(UINT32 x, UINT32 n)
{
    return (x >> n) | (x << (32U - n));
}

static UINT32 darwin_be32(const UINT8 *p)
{
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) | ((UINT32)p[2] << 8) | (UINT32)p[3];
}

static VOID darwin_put_be32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v >> 24);
    p[1] = (UINT8)(v >> 16);
    p[2] = (UINT8)(v >> 8);
    p[3] = (UINT8)v;
}

static VOID darwin_sha256_block(UINT32 h[8], const UINT8 block[64])
{
    static const UINT32 k[64] = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
        0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
        0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
        0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
        0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
        0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
        0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
        0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
    };
    UINT32 w[64];
    for (UINTN i = 0; i < 16U; ++i) w[i] = darwin_be32(block + i * 4U);
    for (UINTN i = 16U; i < 64U; ++i) {
        UINT32 s0 = darwin_rotr32(w[i - 15U], 7U) ^ darwin_rotr32(w[i - 15U], 18U) ^ (w[i - 15U] >> 3);
        UINT32 s1 = darwin_rotr32(w[i - 2U], 17U) ^ darwin_rotr32(w[i - 2U], 19U) ^ (w[i - 2U] >> 10);
        w[i] = w[i - 16U] + s0 + w[i - 7U] + s1;
    }
    UINT32 a = h[0], b = h[1], c = h[2], d = h[3];
    UINT32 e = h[4], f = h[5], g = h[6], hh = h[7];
    for (UINTN i = 0; i < 64U; ++i) {
        UINT32 S1 = darwin_rotr32(e, 6U) ^ darwin_rotr32(e, 11U) ^ darwin_rotr32(e, 25U);
        UINT32 ch = (e & f) ^ ((~e) & g);
        UINT32 t1 = hh + S1 + ch + k[i] + w[i];
        UINT32 S0 = darwin_rotr32(a, 2U) ^ darwin_rotr32(a, 13U) ^ darwin_rotr32(a, 22U);
        UINT32 maj = (a & b) ^ (a & c) ^ (b & c);
        UINT32 t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

VOID darwin_sha256_init(DARWIN_SHA256_CTX *ctx)
{
    ctx->h[0] = 0x6a09e667U; ctx->h[1] = 0xbb67ae85U;
    ctx->h[2] = 0x3c6ef372U; ctx->h[3] = 0xa54ff53aU;
    ctx->h[4] = 0x510e527fU; ctx->h[5] = 0x9b05688cU;
    ctx->h[6] = 0x1f83d9abU; ctx->h[7] = 0x5be0cd19U;
    ctx->total = 0;
    ctx->buf_len = 0;
}

VOID darwin_sha256_update(DARWIN_SHA256_CTX *ctx, const UINT8 *data, UINTN len)
{
    if (!len) return;
    ctx->total += (UINT64)len;
    UINTN pos = 0;
    if (ctx->buf_len > 0) {
        UINTN need = 64U - ctx->buf_len;
        UINTN take = (len < need) ? len : need;
        CopyMem(ctx->buf + ctx->buf_len, data, take);
        ctx->buf_len += take;
        pos += take;
        if (ctx->buf_len == 64U) {
            darwin_sha256_block(ctx->h, ctx->buf);
            ctx->buf_len = 0;
        }
    }
    while (len - pos >= 64U) {
        darwin_sha256_block(ctx->h, data + pos);
        pos += 64U;
    }
    if (pos < len) {
        ctx->buf_len = len - pos;
        CopyMem(ctx->buf, data + pos, ctx->buf_len);
    }
}

VOID darwin_sha256_final(DARWIN_SHA256_CTX *ctx, UINT8 out[32])
{
    UINT8 tail[128];
    ZeroMem(tail, sizeof(tail));
    if (ctx->buf_len) CopyMem(tail, ctx->buf, ctx->buf_len);
    tail[ctx->buf_len] = 0x80U;
    UINTN padLen = (ctx->buf_len < 56U) ? 64U : 128U;
    UINT64 bits = ctx->total * 8ULL;
    darwin_put_be32(tail + padLen - 8U, (UINT32)(bits >> 32));
    darwin_put_be32(tail + padLen - 4U, (UINT32)bits);
    darwin_sha256_block(ctx->h, tail);
    if (padLen == 128U) darwin_sha256_block(ctx->h, tail + 64U);
    for (UINTN i = 0; i < 8U; ++i) darwin_put_be32(out + i * 4U, ctx->h[i]);
}

VOID darwin_sha256(const UINT8 *data, UINTN len, UINT8 out[32])
{
    DARWIN_SHA256_CTX ctx;
    darwin_sha256_init(&ctx);
    darwin_sha256_update(&ctx, data, len);
    darwin_sha256_final(&ctx, out);
}

BOOLEAN darwin_trial_hash_matches(const UINT8 *data, UINTN len,
                                  const UINT8 expected_prefix[8], UINT32 expected_bytes)
{
    if (!data || !expected_prefix || expected_bytes == 0U || len != (UINTN)expected_bytes) return FALSE;
    UINT8 digest[32];
    darwin_sha256(data, len, digest);
    UINT8 diff = 0;
    for (UINTN i = 0; i < 8U; ++i) diff |= (UINT8)(digest[i] ^ expected_prefix[i]);
    return diff == 0;
}

#ifndef DARWIN_IDENTITY_HOST_TEST
EFI_STATUS DarwinPingWatchdog(VOID)
{
    // Gunyah watchdog PING, the same SMC32 function used by the arm64 entry.
    ARM_SMC_ARGS args = {0};
    args.Arg0 = 0x86000007U;
    ArmCallSmc(&args);
    return (UINT32)args.Arg0 == 0 ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

static VOID FileMark(struct mailbox *box, const CHAR8 *name, UINT64 value)
{
    CHAR8 line[92];
    AsciiSPrint(line, sizeof(line), "ESP %a=%Lx ticks=%Lu\n", name, value, counter() - box->armed_at);
    checkpoint(box, line);
}

static VOID ReadIdentity(struct mailbox *box, EFI_FILE_PROTOCOL *root, DEVICE_IDENTITY *identity)
{
    EFI_FILE_PROTOCOL *file;
    UINT8 data[DARWIN_IDENTITY_V2_BYTES + 1];
    UINTN read = sizeof(data);
    CHAR8 line[64];
    EFI_STATUS status = root->Open(root, &file, L"\\EFI\\DARWIN\\IDENTITY.BIN", EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(status)) {
        AsciiSPrint(line, sizeof(line), "ESP identity absent status=%Lx\n", (UINT64)status);
        checkpoint(box, line);
        return;
    }
    status = file->Read(file, &read, data);
    file->Close(file);
    const CHAR8 *problem = EFI_ERROR(status) ? "read" : darwin_identity_parse(data, read, identity);
    if (problem) {
        AsciiSPrint(line, sizeof(line), "ESP identity ignored: %a\n", problem);
        checkpoint(box, line);
        return;
    }
    checkpoint(box, "ESP identity v2 loaded\n");
}

static VOID ReadIdentityFromHandle(struct mailbox *box, EFI_HANDLE handle, DEVICE_IDENTITY *identity)
{
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    EFI_FILE_PROTOCOL *root = NULL;
    if (!handle || EFI_ERROR(gBS->HandleProtocol(handle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&fs)) ||
        EFI_ERROR(fs->OpenVolume(fs, &root)))
        return;
    ReadIdentity(box, root, identity);
    root->Close(root);
}

VOID DarwinReadIdentity(struct mailbox *box, EFI_HANDLE volumeHandle, DEVICE_IDENTITY *identity)
{
    ZeroMem(identity, sizeof(*identity));
    if (volumeHandle) {
        ReadIdentityFromHandle(box, volumeHandle, identity);
        return;
    }
    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    if (EFI_ERROR(gBS->LocateHandleBuffer(ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &count, &handles)))
        return;
    for (UINTN i = 0; i < count && !identity->Present; ++i)
        ReadIdentityFromHandle(box, handles[i], identity);
    FreePool(handles);
}

static EFI_STATUS ReadConfigPlistFromHandle(
    struct mailbox *box,
    EFI_HANDLE handle,
    UINTN maxBytes,
    UINT8 **outData,
    UINTN *outBytes)
{
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    EFI_FILE_PROTOCOL *root = NULL;
    EFI_FILE_PROTOCOL *file = NULL;
    if (!handle) return EFI_NOT_FOUND;
    EFI_STATUS status = gBS->HandleProtocol(handle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&fs);
    if (!EFI_ERROR(status)) status = fs->OpenVolume(fs, &root);
    if (EFI_ERROR(status)) return status;

    status = root->Open(root, &file, (CHAR16 *)DARWIN_CONFIG_PLIST_PATH, EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR(status)) {
        UINT64 fileSize = 0;
        status = file->SetPosition(file, MAX_UINT64);
        if (!EFI_ERROR(status)) status = file->GetPosition(file, &fileSize);
        if (!EFI_ERROR(status)) status = file->SetPosition(file, 0);
        if (!EFI_ERROR(status) && (fileSize == 0 || fileSize > maxBytes)) {
            checkpoint(box, "ESP config.plist size invalid\n");
            status = EFI_BAD_BUFFER_SIZE;
        }
        if (!EFI_ERROR(status)) {
            UINT8 *buf = AllocatePool((UINTN)fileSize + 1U);
            if (!buf) {
                status = EFI_OUT_OF_RESOURCES;
            } else {
                UINTN want = (UINTN)fileSize;
                status = file->Read(file, &want, buf);
                if (!EFI_ERROR(status) && want != (UINTN)fileSize) status = EFI_END_OF_FILE;
                if (EFI_ERROR(status)) {
                    FreePool(buf);
                } else {
                    buf[want] = 0;
                    *outData = buf;
                    *outBytes = want;
                }
            }
        }
        file->Close(file);
    }
    root->Close(root);
    return status;
}

EFI_STATUS DarwinReadConfigPlist(
    struct mailbox *box,
    EFI_HANDLE volumeHandle,
    UINTN maxBytes,
    UINT8 **outData,
    UINTN *outBytes)
{
    if (!outData || !outBytes || !maxBytes) return EFI_INVALID_PARAMETER;
    *outData = NULL;
    *outBytes = 0;
    if (volumeHandle) {
        return ReadConfigPlistFromHandle(box, volumeHandle, maxBytes, outData, outBytes);
    }
    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    EFI_STATUS status = gBS->LocateHandleBuffer(ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &count, &handles);
    if (EFI_ERROR(status)) return status;
    status = EFI_NOT_FOUND;
    for (UINTN i = 0; i < count; ++i) {
        status = ReadConfigPlistFromHandle(box, handles[i], maxBytes, outData, outBytes);
        if (!EFI_ERROR(status)) break;
    }
    FreePool(handles);
    return status;
}

static EFI_STATUS ReadBundle(struct mailbox *box, EFI_FILE_PROTOCOL *file, BOOLEAN haveWatchdog,
                             const struct boot_bundle **out, UINTN *outPages)
{
    UINT64 fileSize;
    EFI_STATUS status = file->SetPosition(file, MAX_UINT64);
    if (!EFI_ERROR(status)) status = file->GetPosition(file, &fileSize);
    if (!EFI_ERROR(status)) status = file->SetPosition(file, 0);
    if (EFI_ERROR(status)) return status;
    FileMark(box, "size", fileSize);
    struct boot_bundle header;
    if (fileSize < sizeof(header) || fileSize > MAX_UINTN - EFI_PAGE_MASK) return EFI_BAD_BUFFER_SIZE;
    UINTN read = sizeof(header);
    status = file->Read(file, &read, &header);
    if (EFI_ERROR(status)) return status;
    if (read != sizeof(header)) return EFI_END_OF_FILE;
    FileMark(box, "header", read);
    // Each length is u32; widening before addition covers their full sum.
    UINT64 wanted = (UINT64)sizeof(header) + header.kernel_bytes + header.tree_bytes +
                    header.seed_bytes + header.trust_bytes;
    if (wanted != fileSize || !header.kernel_bytes || !header.tree_bytes ||
        !ScanMem8(header.command_line, sizeof(header.command_line), 0))
        return EFI_COMPROMISED_DATA;
    UINTN pages = EFI_SIZE_TO_PAGES((UINTN)fileSize);
    FileMark(box, "pages", pages);
    struct boot_bundle *buffer = AllocatePages(pages);
    FileMark(box, "allocation", (UINTN)buffer);
    if (!buffer) return EFI_OUT_OF_RESOURCES;
    CopyMem(buffer, &header, sizeof(header));
    UINTN pos = sizeof(header);
    UINT64 pingAt = counter(), interval = frequency() * 10;
    UINTN nextMark = 0;
    while (pos < fileSize) {
        // Complete bounded reads before feeding the 30 s bark / 32 s bite.
        // A stalled request cannot prolong the firmware watchdog.
        UINTN count = MIN((UINTN)fileSize - pos, (UINTN)(8 * SIZE_1MB));
        read = count;
        status = file->Read(file, &read, (UINT8 *)buffer + pos);
        if (!EFI_ERROR(status) && read != count) status = EFI_END_OF_FILE;
        if (EFI_ERROR(status)) break;
        pos += read;
        if (pos >= nextMark || pos == fileSize) {
            FileMark(box, "read", pos);
            nextMark = ((pos / SIZE_32MB) + 1) * SIZE_32MB;
        }
        if (haveWatchdog && counter() - pingAt >= interval) {
            EFI_STATUS ping = DarwinPingWatchdog();
            if (EFI_ERROR(ping)) haveWatchdog = FALSE;
            pingAt = counter();
        }
    }
    if (EFI_ERROR(status)) {
        FreePages(buffer, pages);
    } else {
        *out = buffer;
        if (outPages) *outPages = pages;
    }
    return status;
}

EFI_STATUS DarwinReadBundle(
    struct mailbox *box,
    EFI_HANDLE volumeHandle,
    CONST CHAR16 *bundlePath,
    const struct boot_bundle **out,
    UINTN *outPages,
    DEVICE_IDENTITY *identity)
{
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    EFI_FILE_PROTOCOL *root = NULL;
    EFI_FILE_PROTOCOL *file = NULL;
    CONST CHAR16 *path = (bundlePath && bundlePath[0]) ? bundlePath : L"\\EFI\\DARWIN\\BOOT.BIN";

    *out = NULL;
    if (outPages) *outPages = 0;
    ZeroMem(identity, sizeof(*identity));
    if (!volumeHandle) return EFI_NOT_FOUND;

    EFI_STATUS status = gBS->HandleProtocol(volumeHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&fs);
    if (!EFI_ERROR(status)) status = fs->OpenVolume(fs, &root);
    if (EFI_ERROR(status)) return status;

    ReadIdentity(box, root, identity);
    status = root->Open(root, &file, (CHAR16 *)path, EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR(status)) {
        checkpoint(box, "ESP file open\n");
        EFI_STATUS ping = DarwinPingWatchdog();
        FileMark(box, "first ping", ping);
        status = ReadBundle(box, file, !EFI_ERROR(ping), out, outPages);
        FileMark(box, "reader returned", status);
        EFI_STATUS closed = file->Close(file);
        FileMark(box, "file closed", closed);
        if (!EFI_ERROR(status)) status = closed;
    }
    root->Close(root);
    return status;
}
#endif
