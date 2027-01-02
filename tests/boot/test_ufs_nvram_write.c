// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for UfsBuildWrite10 (firmware/ufs-loader/UfsDmaLayout.c),
// EspVolume.c macos_nvram LBA 0..3 write bounds (fail-closed), and
// DarwinBundle.c FIPS 180-4 SHA-256 / trial-boot verification helper.
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../boot/guard/boot_guard.h"
#include "../../boot/guard/nvram_layout.h"
#include "../../boot/guard/trial_boot.h"

/* Minimal EDK II shim types to compile UfsDmaLayout.c on host. */
typedef uint8_t  UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef size_t   UINTN;
typedef char     CHAR8;
typedef uint16_t CHAR16;
typedef bool     BOOLEAN;
typedef void     VOID;
typedef uint64_t EFI_STATUS;
typedef uint64_t EFI_LBA;
#define CONST    const
#define STATIC   static
#define TRUE     true
#define FALSE    false
#define EFI_SUCCESS             0ULL
#define EFI_INVALID_PARAMETER   (0x8000000000000002ULL)
#define EFI_UNSUPPORTED         (0x8000000000000003ULL)
#define EFI_BAD_BUFFER_SIZE     (0x8000000000000004ULL)
#define EFI_DEVICE_ERROR        (0x8000000000000007ULL)
#define EFI_WRITE_PROTECTED     (0x8000000000000008ULL)
#define EFI_NO_MEDIA            (0x800000000000000CULL)
#define EFI_MEDIA_CHANGED       (0x800000000000000DULL)
#define EFI_NOT_FOUND           (0x800000000000000EULL)
#define EFI_COMPROMISED_DATA    (0x8000000000000021ULL)
#define EFI_ERROR(s)            (((int64_t)(s)) < 0)
#define MAX_UINT32              0xFFFFFFFFU
#define MAX_UINT64              0xFFFFFFFFFFFFFFFFULL
#define MIN(a, b)               ((a) < (b) ? (a) : (b))
#define ARRAY_SIZE(a)           (sizeof(a) / sizeof((a)[0]))
static inline VOID *ZeroMem(VOID *b, UINTN n) { return memset(b, 0, n); }

#define UFS_DMA_LAYOUT_HOST_TEST
#include "../../firmware/ufs-loader/UfsDmaLayout.h"
#include "../../firmware/ufs-loader/UfsDmaLayout.c"

#define DARWIN_IDENTITY_HOST_TEST
#include "../../boot/darwin/DarwinBundle.h"

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void test_ufs_build_write10(void)
{
    uint8_t trd[32];
    uint8_t ucd[UFS_UCD_BYTES];
    const uint64_t ucd_iova = 0x40001000ULL;
    const uint64_t data_iova = 0x40002000ULL;

    /* Valid single 4 KiB block WRITE(10) with FUA=1. */
    assert(UfsBuildWrite10(trd, sizeof(trd), ucd, sizeof(ucd),
                           ucd_iova, data_iova, 4096U, 0, 0, 0x1234U, 1) == EFI_SUCCESS);
    assert(get_le32(trd) == 0x13000000U);       /* CT=1, DD=01b (to device), INT=1 */
    assert(ucd[0] == 0x01U);                    /* Command UPIU */
    assert(ucd[1] == 0x20U);                    /* W=1 (host-to-device) */
    assert(ucd[2] == 0x00U && ucd[3] == 0x00U); /* LUN 0, tag 0 */
    assert(get_be32(ucd + 12) == 4096U);        /* Expected data transfer length */
    assert(ucd[16] == 0x2AU);                   /* WRITE(10) opcode */
    assert(ucd[17] == 0x08U);                   /* FUA=1 */
    assert(get_be32(ucd + 18) == 0x1234U);      /* LBA */
    assert(get_be16(ucd + 23) == 1U);           /* Blocks */
    assert(UfsDataLayoutMatches(trd, ucd, data_iova, 4096U));

    /* Valid multi-PRDT 1 MiB transfer (4 x 256 KiB PRDT entries). */
    assert(UfsBuildWrite10(trd, sizeof(trd), ucd, sizeof(ucd),
                           ucd_iova, data_iova, UFS_MAX_TRANSFER_BYTES, 3, 1, 100U, 256) == EFI_SUCCESS);
    assert((get_le32(trd + 28) & 0xFFFFU) == 4U);
    assert(UfsDataLayoutMatches(trd, ucd, data_iova, UFS_MAX_TRANSFER_BYTES));

    /* Reject invalid parameters (misaligned IOVA, zero/oversized bytes, bad LUN, bad block size, LBA wrap). */
    assert(EFI_ERROR(UfsBuildWrite10(trd, sizeof(trd), ucd, sizeof(ucd), ucd_iova, data_iova + 1, 4096U, 0, 0, 0, 1)));
    assert(EFI_ERROR(UfsBuildWrite10(trd, sizeof(trd), ucd, sizeof(ucd), ucd_iova, data_iova, 0, 0, 0, 0, 1)));
    assert(EFI_ERROR(UfsBuildWrite10(trd, sizeof(trd), ucd, sizeof(ucd), ucd_iova, data_iova, UFS_MAX_TRANSFER_BYTES + 4096U, 0, 0, 0, 257)));
    assert(EFI_ERROR(UfsBuildWrite10(trd, sizeof(trd), ucd, sizeof(ucd), ucd_iova, data_iova, 4096U, 0, 8, 0, 1)));
    assert(EFI_ERROR(UfsBuildWrite10(trd, sizeof(trd), ucd, sizeof(ucd), ucd_iova, data_iova, 4096U, 0, 0, 0, 0)));
    assert(EFI_ERROR(UfsBuildWrite10(trd, sizeof(trd), ucd, sizeof(ucd), ucd_iova, data_iova, 1024U, 0, 0, 0, 1)));
    assert(EFI_ERROR(UfsBuildWrite10(trd, sizeof(trd), ucd, sizeof(ucd), ucd_iova, data_iova, 8192U, 0, 0, MAX_UINT32, 2)));
}

/* Mirror of EspVolume.c NvramWriteAllowed() invariants across every boundary. */
static void test_nvram_lba0_to_3_bounds_policy(void)
{
    /* Only single-LBA writes at relative LBAs 0, 1 (boot_guard) and 2, 3 (trial_boot) are permitted. */
    for (uint64_t lba = 0; lba < 2048ULL; ++lba) {
        int allow_1 = nvram_layout_is_guard_write(lba, 1u) || nvram_layout_is_trial_write(lba, 1u);
        assert(allow_1 == (lba <= 3ULL));
        /* Multi-block writes MUST ALWAYS fail closed, even starting at LBA 0..3! */
        assert(!(nvram_layout_is_guard_write(lba, 2u) || nvram_layout_is_trial_write(lba, 2u)));
        assert(!(nvram_layout_is_guard_write(lba, 4u) || nvram_layout_is_trial_write(lba, 4u)));
        assert(!(nvram_layout_is_guard_write(lba, 0u) || nvram_layout_is_trial_write(lba, 0u)));
    }
    /* Overflow / extreme LBA values fail closed. */
    assert(!(nvram_layout_is_guard_write(MAX_UINT64, 1u) || nvram_layout_is_trial_write(MAX_UINT64, 1u)));
    assert(!(nvram_layout_is_guard_write(2u, MAX_UINT32) || nvram_layout_is_trial_write(2u, MAX_UINT32)));
}

static void test_sha256_and_trial_verify(void)
{
    /* NIST FIPS 180-4 test vectors. */
    static const uint8_t kEmptyHash[32] = {
        0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14, 0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9, 0x24,
        0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c, 0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55
    };
    static const uint8_t kAbcHash[32] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad
    };
    static const uint8_t kTwoBlockHash[32] = {
        0x24, 0x8d, 0x6a, 0x61, 0xd2, 0x06, 0x38, 0xb8, 0xe5, 0xc0, 0x26, 0x93, 0x0c, 0x3e, 0x60, 0x39,
        0xa3, 0x3c, 0xe4, 0x59, 0x64, 0xff, 0x21, 0x67, 0xf6, 0xec, 0xed, 0xd4, 0x19, 0xdb, 0x06, 0xc1
    };
    uint8_t out[32];
    darwin_sha256((const UINT8 *)"", 0, out);
    assert(memcmp(out, kEmptyHash, 32) == 0);

    darwin_sha256((const UINT8 *)"abc", 3, out);
    assert(memcmp(out, kAbcHash, 32) == 0);

    const char *two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    darwin_sha256((const UINT8 *)two, strlen(two), out);
    assert(memcmp(out, kTwoBlockHash, 32) == 0);

    /* Streaming chunked SHA-256 matches one-shot digest across block boundary. */
    DARWIN_SHA256_CTX ctx;
    size_t two_len = strlen(two);
    darwin_sha256_init(&ctx);
    for (size_t i = 0; i < two_len; i += 7) {
        size_t chunk = (two_len - i < 7) ? (two_len - i) : 7;
        darwin_sha256_update(&ctx, (const UINT8 *)two + i, chunk);
    }
    darwin_sha256_final(&ctx, out);
    assert(memcmp(out, kTwoBlockHash, 32) == 0);

    /* Trial verify checks both exact length AND 8-byte SHA-256 prefix. */
    assert(darwin_trial_hash_matches((const UINT8 *)"abc", 3, kAbcHash, 3U));
    assert(!darwin_trial_hash_matches((const UINT8 *)"abc", 3, kAbcHash, 4U));
    assert(!darwin_trial_hash_matches((const UINT8 *)"abd", 3, kAbcHash, 3U));
    assert(!darwin_trial_hash_matches((const UINT8 *)"", 0, kEmptyHash, 0U));
}

int main(void)
{
    test_ufs_build_write10();
    test_nvram_lba0_to_3_bounds_policy();
    test_sha256_and_trial_verify();
    puts("ufs nvram write + sha256: ok");
    return 0;
}
