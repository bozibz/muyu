// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for freestanding MuyuCore engine and V3 NVRAM delete helper.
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
#include "MuyuCore.h"

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put_le64(uint8_t *p, uint64_t v)
{
    put_le32(p, (uint32_t)v);
    put_le32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void test_plist_parse_full(void)
{
    static const char kXml[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<!-- comment with <tags> & stuff -->\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "  <key>NVRAM</key>\n"
        "  <dict>\n"
        "    <key>Add</key>\n"
        "    <dict>\n"
        "      <key>7C436110-AB2A-4BBB-A880-FE41995C9F82</key>\n"
        "      <dict>\n"
        "        <key>boot-args</key>\n"
        "        <string>-v muyu-cpufreq=70 test=&quot;ok&quot; &amp; a=1</string>\n"
        "        <key>custom-str</key>\n"
        "        <string>hello</string>\n"
        "        <key>custom-data</key>\n"
        "        <data>AQID\n BA==</data>\n"
        "        <key>custom-int</key>\n"
        "        <integer>0x1234</integer>\n"
        "        <key>custom-bool</key>\n"
        "        <true/>\n"
        "      </dict>\n"
        "    </dict>\n"
        "    <key>Delete</key>\n"
        "    <dict>\n"
        "      <key>7C436110-AB2A-4BBB-A880-FE41995C9F82</key>\n"
        "      <array><string>old-var</string></array>\n"
        "    </dict>\n"
        "  </dict>\n"
        "  <key>Kernel</key>\n"
        "  <dict>\n"
        "    <key>Block</key>\n"
        "    <array>\n"
        "      <dict>\n"
        "        <key>Identifier</key><string>com.example.Bad</string>\n"
        "        <key>Enabled</key><true/>\n"
        "        <key>Strategy</key><string>Exclude</string>\n"
        "        <key>MinKernel</key><string>23.0.0</string>\n"
        "      </dict>\n"
        "    </array>\n"
        "    <key>Patch</key>\n"
        "    <array>\n"
        "      <dict>\n"
        "        <key>Identifier</key><string>kernel</string>\n"
        "        <key>Base</key><string>__TEXT_EXEC,__text</string>\n"
        "        <key>Find</key><data>AQIDBA==</data>\n"
        "        <key>Mask</key><data>//8A/w==</data>\n"
        "        <key>Replace</key><data>CgsMDQ==</data>\n"
        "        <key>ReplaceMask</key><data>//8P/w==</data>\n"
        "        <key>Count</key><integer>2</integer>\n"
        "        <key>Limit</key><integer>1024</integer>\n"
        "        <key>Skip</key><integer>1</integer>\n"
        "        <key>MinKernel</key><string>23.0.0</string>\n"
        "        <key>MaxKernel</key><string>25.9.9</string>\n"
        "        <key>Enabled</key><true/>\n"
        "        <key>Comment</key><string>demo patch</string>\n"
        "      </dict>\n"
        "    </array>\n"
        "  </dict>\n"
        "  <key>Misc</key>\n"
        "  <dict>\n"
        "    <key>Boot</key>\n"
        "    <dict>\n"
        "      <key>Profile</key><string>Balanced</string>\n"
        "      <key>Timeout</key><integer>3</integer>\n"
        "      <key>ShowPicker</key><false/>\n"
        "      <key>PickerMode</key><string>External</string>\n"
        "    </dict>\n"
        "    <key>Debug</key>\n"
        "    <dict>\n"
        "      <key>DevProxy</key><true/>\n"
        "      <key>DebugLevel</key><integer>2</integer>\n"
        "      <key>Target</key><integer>3</integer>\n"
        "    </dict>\n"
        "    <key>Profiles</key>\n"
        "    <dict>\n"
        "      <key>Balanced</key>\n"
        "      <dict>\n"
        "        <key>BootArgs</key><string>muyu-cpufreq=50</string>\n"
        "        <key>Description</key><string>Custom balanced</string>\n"
        "      </dict>\n"
        "    </dict>\n"
        "  </dict>\n"
        "  <key>PlatformInfo</key>\n"
        "  <dict>\n"
        "    <key>Generic</key>\n"
        "    <dict>\n"
        "      <key>SystemSerialNumber</key><string>ABCD123456</string>\n"
        "      <key>MLB</key><string>MLB00000000000001</string>\n"
        "      <key>ROM</key><data>AgAAAAAB</data>\n"
        "      <key>ECID</key><data>AQIDBAUGBwg=</data>\n"
        "    </dict>\n"
        "  </dict>\n"
        "</dict>\n"
        "</plist>\n";

    static struct muyu_core_config cfg;
    assert(muyu_core_parse_plist((const mc_u8 *)kXml, strlen(kXml), &cfg) == 1);
    assert(cfg.loaded_from_plist == 1 && cfg.fallback_used == 0);
    assert(cfg.has_boot_args == 1);
    assert(strstr(cfg.boot_args, "test=\"ok\" & a=1") != NULL);
    assert(cfg.nvram_add_count == 4);
    assert(cfg.nvram_add[1].len == 4 && cfg.nvram_add[1].data[0] == 1 && cfg.nvram_add[1].data[3] == 4);
    assert(cfg.nvram_add[2].len == 4 && get_le32(cfg.nvram_add[2].data) == 0x1234U);
    assert(cfg.nvram_add[3].len == 1 && cfg.nvram_add[3].data[0] == 1);
    assert(cfg.nvram_del_count == 1);
    assert(strcmp(cfg.nvram_del[0].name, MUYU_CORE_APPLE_COMMON_GUID ":old-var") == 0);

    assert(cfg.block_count == 1);
    assert(strcmp(cfg.blocks[0].identifier, "com.example.Bad") == 0);
    assert(cfg.blocks[0].enabled == 1 && cfg.blocks[0].strategy == MC_BLOCK_STRATEGY_EXCLUDE);

    assert(cfg.patch_count == 1);
    const struct muyu_core_kernel_patch *p = &cfg.patches[0];
    assert(strcmp(p->identifier, "kernel") == 0);
    assert(strcmp(p->base, "__TEXT_EXEC,__text") == 0);
    assert(p->find_len == 4 && p->mask_len == 4 && p->replace_len == 4 && p->replace_mask_len == 4);
    assert(p->count == 2 && p->limit == 1024 && p->skip == 1 && p->enabled == 1);
    assert(strcmp(p->min_kernel, "23.0.0") == 0 && strcmp(p->max_kernel, "25.9.9") == 0);

    assert(strcmp(cfg.profile_name, "Balanced") == 0);
    assert(cfg.boot_timeout == 3 && cfg.show_picker == 0);
    assert(cfg.dev_proxy == 1 && cfg.debug_level == 2 && cfg.debug_target == 3);
    const struct muyu_core_profile *prof = muyu_core_find_profile(&cfg, "Balanced");
    assert(prof && strcmp(prof->boot_args, "muyu-cpufreq=50") == 0);

    assert(cfg.platform.present == 1);
    assert(cfg.platform.has_serial && strcmp(cfg.platform.serial, "ABCD123456") == 0);
    assert(cfg.platform.has_mlb && strcmp(cfg.platform.mlb, "MLB00000000000001") == 0);
    assert(cfg.platform.has_rom && cfg.platform.rom[0] == 2 && cfg.platform.rom[5] == 1);
    assert(cfg.platform.has_ecid && cfg.platform.ecid[0] == 1 && cfg.platform.ecid[7] == 8);
}

static void test_plist_corrupt_fallback(void)
{
    static struct muyu_core_config cfg;
    const char *cases[] = {
        "",
        "<plist><dict><unclosed",
        "<plist><array/></plist>",
        "<plist><dict><key>NVRAM</key><dict><key>Add</key><dict>"
            "<key>7C436110-AB2A-4BBB-A880-FE41995C9F82</key><dict>"
            "<key>x</key><data>!!!bad!!!</data></dict></dict></dict></dict></dict></plist>",
        "<plist><dict><key>Misc</key><dict><key>Boot</key><dict>"
            "<key>Timeout</key><integer>12x</integer></dict></dict></dict></dict></plist>",
        "<plist><dict/></plist>trailing",
        "<!-- unterminated",
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        assert(muyu_core_parse_plist((const mc_u8 *)cases[i], strlen(cases[i]), &cfg) == 0);
        assert(cfg.loaded_from_plist == 0);
        assert(cfg.fallback_used == 1);
        assert(cfg.parse_status != MC_OK);
        assert(strcmp(cfg.profile_name, "Performance") == 0);
        assert(cfg.profile_count == 3);
        assert(cfg.dev_proxy == 0);
        assert(cfg.platform.present == 0);
    }
    // NULL input and oversized input.
    assert(muyu_core_parse_plist(NULL, 0, &cfg) == 0 && cfg.parse_status == MC_ERR_EMPTY);
    static mc_u8 dummy[16];
    assert(muyu_core_parse_plist(dummy, MUYU_CORE_MAX_PLIST_BYTES + 1U, &cfg) == 0 &&
           cfg.parse_status == MC_ERR_TOO_LARGE);
}

static void test_boot_args_merge_and_split(void)
{
    char out[256];
    mc_u32 ov = 0, add = 0;
    assert(muyu_core_merge_boot_args(
        "-v muyu-cpufreq=65 a=1 a=2 piano-dpu=2",
        "muyu-cpufreq=80 b=3 piano-boot-args=illegal a=9",
        out, sizeof(out), &ov, &add) == 1);
    assert(strcmp(out, "-v muyu-cpufreq=80 a=9 piano-dpu=2 b=3") == 0);
    assert(ov == 2 && add == 1);

    // Overflow safety: buffer stays NUL-terminated.
    char tiny[12];
    assert(muyu_core_merge_boot_args("alpha=1 beta=2", "gamma=3", tiny, sizeof(tiny), &ov, &add) == 0);
    assert(strlen(tiny) < sizeof(tiny));

    // Split moves tail-only prefixes to tail and respects head_cap.
    char head[64], tail[256];
    assert(muyu_core_split_boot_args(
        "-v piano-wifi-cal=1 piano-wifi-phy=3 native-ufs-root=1 extra-1=1234567890 extra-2=1234567890",
        head, sizeof(head), tail, sizeof(tail)) == 1);
    assert(strstr(head, "-v") != NULL);
    assert(strstr(head, "native-ufs-root=1") != NULL);
    assert(strstr(head, "piano-wifi-cal=1") == NULL);
    assert(strstr(tail, "piano-wifi-cal=1") != NULL);
    assert(strstr(tail, "piano-wifi-phy=3") != NULL);
}

static void test_patch_semantics(void)
{
    // 1. Mask + ReplaceMask + Skip + Count + Limit.
    uint8_t buf[32];
    for (size_t i = 0; i < sizeof(buf); ++i) buf[i] = 0xAA;
    // Matches for (find=0x10 0x00, mask=0xFF 0x00) at offsets 2, 6, 10, 14, 20.
    buf[2] = 0x10; buf[3] = 0x51;
    buf[6] = 0x10; buf[7] = 0x52;
    buf[10] = 0x10; buf[11] = 0x53;
    buf[14] = 0x10; buf[15] = 0x54;
    buf[20] = 0x10; buf[21] = 0x55;

    struct muyu_core_kernel_patch p;
    memset(&p, 0, sizeof(p));
    p.enabled = 1;
    p.find[0] = 0x10; p.find[1] = 0x99; p.find_len = 2;
    p.mask[0] = 0xFF; p.mask[1] = 0x00; p.mask_len = 2;
    p.replace[0] = 0x20; p.replace[1] = 0x0F; p.replace_len = 2;
    p.replace_mask[0] = 0xFF; p.replace_mask[1] = 0x0F; p.replace_mask_len = 2;
    p.skip = 1;  // skip offset 2
    p.count = 2; // patch offsets 6 and 10 only
    p.limit = 16; // offset 20 is beyond Limit

    mc_u32 reps = 0;
    assert(muyu_core_apply_patch_buffer(buf, sizeof(buf), &p, &reps) == MC_PATCH_APPLIED);
    assert(reps == 2);
    // Offset 2 skipped
    assert(buf[2] == 0x10 && buf[3] == 0x51);
    // Offset 6 patched: high nibble of buf[7] preserved (0x50 | 0x0F = 0x5F)
    assert(buf[6] == 0x20 && buf[7] == 0x5F);
    // Offset 10 patched
    assert(buf[10] == 0x20 && buf[11] == 0x5F);
    // Offset 14 untouched (Count=2 reached)
    assert(buf[14] == 0x10 && buf[15] == 0x54);
    // Offset 20 untouched (beyond Limit)
    assert(buf[20] == 0x10 && buf[21] == 0x55);

    // 2. Limit prevents match beyond window.
    p.skip = 0; p.count = 0; p.limit = 10;
    buf[2] = 0xAA; buf[6] = 0xAA; buf[10] = 0xAA; buf[14] = 0x10;
    assert(muyu_core_apply_patch_buffer(buf, sizeof(buf), &p, &reps) == MC_PATCH_NOT_FOUND);
    assert(reps == 0);

    // 3. Direct replace (empty Find).
    struct muyu_core_kernel_patch direct;
    memset(&direct, 0, sizeof(direct));
    direct.enabled = 1;
    direct.replace[0] = 0xDE; direct.replace[1] = 0xAD; direct.replace_len = 2;
    assert(muyu_core_apply_patch_buffer(buf, sizeof(buf), &direct, &reps) == MC_PATCH_APPLIED);
    assert(reps == 1 && buf[0] == 0xDE && buf[1] == 0xAD);

    // 4. Kernel version matching.
    mc_u32 ver = 0;
    assert(muyu_core_parse_kernel_version("24.6.1", &ver) == 1);
    assert(ver == ((24U << 16) | (6U << 8) | 1U));
    assert(muyu_core_kernel_version_matches(ver, "24.0.0", "24.9.0") == 1);
    assert(muyu_core_kernel_version_matches(ver, "25.0.0", "") == 0);
    assert(muyu_core_kernel_version_matches(0, "24.0.0", "") == 0);
    assert(muyu_core_kernel_version_matches(0, "", "") == 1);
}

// Synthetic MH_FILESET image with com.apple.kernel (__TEXT,__const + __TEXT_EXEC,__text + LC_SYMTAB)
// and __PRELINK_INFO,__info for testing Kernel.Block and Kernel.Patch Base/Identifier/Min/MaxKernel.
static void test_fileset_block_and_patch(void)
{
    static uint8_t img[8192];
    memset(img, 0, sizeof(img));
    const uint64_t base_va = 0xFFFFFE0007000000ULL;

    const char *prelink =
        "<plist><dict><key>_PrelinkInfoDictionary</key><array>"
        "<dict><key>IOKitPersonalities</key><dict><key>A</key><dict/></dict>"
        "<key>CFBundleIdentifier</key><string>com.test.BlockMe</string></dict>"
        "<dict><key>CFBundleIdentifier</key><string>com.test.KeepMe</string>"
        "<key>IOKitPersonalities</key><dict><key>B</key><dict/></dict></dict>"
        "</array></dict></plist>";
    const size_t prelink_off = 0x1000;
    const size_t prelink_len = strlen(prelink) + 1;
    memcpy(img + prelink_off, prelink, prelink_len);

    const char *ver_str = "Darwin Kernel Version 24.6.0: xnu";
    const size_t const_off = 0x1400;
    memcpy(img + const_off, ver_str, strlen(ver_str) + 1);

    const size_t text_off = 0x1800;
    put_le32(img + text_off + 0, 0x11223344U);
    put_le32(img + text_off + 4, 0x55667788U);
    put_le32(img + text_off + 8, 0xAABBCCDDU);

    // Symbol table at 0x1900, string table at 0x1920.
    const size_t sym_off = 0x1900;
    const size_t str_off = 0x1920;
    const char *sym_name = "_target_fn";
    memcpy(img + str_off + 1, sym_name, strlen(sym_name) + 1);
    put_le32(img + sym_off + 0, 1); // strx
    img[sym_off + 4] = 0x0FU;       // N_SECT | N_EXT (valid defined symbol)
    put_le64(img + sym_off + 8, base_va + text_off + 8); // n_value

    // Root MH_FILESET header at offset 0.
    put_le32(img + 0, 0xFEEDFACFU);
    put_le32(img + 12, 12); // MH_FILESET
    put_le32(img + 16, 2);  // LC_SEGMENT_64 (__PRELINK_INFO) + LC_FILESET_ENTRY (com.apple.kernel)
    size_t lc = 32;
    // LC_SEGMENT_64 (__PRELINK_INFO) with 1 section (__info).
    put_le32(img + lc + 0, 0x19);
    put_le32(img + lc + 4, 72 + 80);
    strcpy((char *)(img + lc + 8), "__PRELINK_INFO");
    put_le64(img + lc + 24, base_va);
    put_le64(img + lc + 32, sizeof(img));
    put_le64(img + lc + 40, 0);
    put_le64(img + lc + 48, sizeof(img));
    put_le32(img + lc + 64, 1);
    strcpy((char *)(img + lc + 72 + 0), "__info");
    strcpy((char *)(img + lc + 72 + 16), "__PRELINK_INFO");
    put_le64(img + lc + 72 + 32, base_va + prelink_off);
    put_le64(img + lc + 72 + 40, prelink_len);
    lc += 72 + 80;
    // LC_FILESET_ENTRY for com.apple.kernel at offset 0x400.
    const size_t khdr_off = 0x400;
    const char *kid = "com.apple.kernel";
    size_t fse_sz = (32 + strlen(kid) + 1 + 7) & ~(size_t)7;
    put_le32(img + lc + 0, 0x80000035U);
    put_le32(img + lc + 4, (uint32_t)fse_sz);
    put_le64(img + lc + 8, base_va + khdr_off);
    put_le64(img + lc + 16, khdr_off);
    put_le32(img + lc + 24, 32);
    strcpy((char *)(img + lc + 32), kid);
    lc += fse_sz;
    put_le32(img + 20, (uint32_t)(lc - 32));

    // Inner com.apple.kernel MH_EXECUTE header at 0x400.
    put_le32(img + khdr_off + 0, 0xFEEDFACFU);
    put_le32(img + khdr_off + 12, 2);
    put_le32(img + khdr_off + 16, 2); // LC_SEGMENT_64 + LC_SYMTAB
    size_t klc = khdr_off + 32;
    put_le32(img + klc + 0, 0x19);
    put_le32(img + klc + 4, 72 + 160);
    strcpy((char *)(img + klc + 8), "__TEXT");
    put_le64(img + klc + 24, base_va + const_off);
    put_le64(img + klc + 32, 0x800);
    put_le32(img + klc + 64, 2);
    strcpy((char *)(img + klc + 72 + 0), "__const");
    strcpy((char *)(img + klc + 72 + 16), "__TEXT");
    put_le64(img + klc + 72 + 32, base_va + const_off);
    put_le64(img + klc + 72 + 40, 0x100);
    strcpy((char *)(img + klc + 152 + 0), "__text");
    strcpy((char *)(img + klc + 152 + 16), "__TEXT_EXEC");
    put_le64(img + klc + 152 + 32, base_va + text_off);
    put_le64(img + klc + 152 + 40, 0x40);
    klc += 72 + 160;
    // LC_SYMTAB
    put_le32(img + klc + 0, 0x2);
    put_le32(img + klc + 4, 24);
    put_le32(img + klc + 8, (uint32_t)sym_off);
    put_le32(img + klc + 12, 1);
    put_le32(img + klc + 16, (uint32_t)str_off);
    put_le32(img + klc + 20, 32);
    klc += 24;
    put_le32(img + khdr_off + 20, (uint32_t)(klc - (khdr_off + 32)));

    struct muyu_core_kc_view kc;
    memset(&kc, 0, sizeof(kc));
    kc.mem = img;
    kc.mem_size = sizeof(img);
    kc.base_va = base_va;
    kc.segment_count = 1;
    kc.segments[0].address = base_va;
    kc.segments[0].size = sizeof(img);
    kc.segments[0].file_offset = 0;
    kc.segments[0].file_size = sizeof(img);

    static struct muyu_core_config cfg;
    muyu_core_init_defaults(&cfg);
    // Block com.test.BlockMe (IOKitPersonalities precedes CFBundleIdentifier!)
    cfg.block_count = 2;
    strcpy(cfg.blocks[0].identifier, "com.test.BlockMe");
    cfg.blocks[0].enabled = 1;
    strcpy(cfg.blocks[1].identifier, "com.test.Missing");
    cfg.blocks[1].enabled = 1;

    // Patch 0: symbol Base "_target_fn" with empty Find -> direct overwrite.
    cfg.patch_count = 3;
    strcpy(cfg.patches[0].identifier, "kernel");
    strcpy(cfg.patches[0].base, "_target_fn");
    cfg.patches[0].enabled = 1;
    put_le32(cfg.patches[0].replace, 0xD65F03C0U);
    cfg.patches[0].replace_len = 4;
    // Patch 1: section Base "__TEXT_EXEC,__text" skipped by MinKernel="25.0.0"
    strcpy(cfg.patches[1].identifier, "kernel");
    strcpy(cfg.patches[1].min_kernel, "25.0.0");
    cfg.patches[1].enabled = 1;
    put_le32(cfg.patches[1].find, 0x11223344U);
    cfg.patches[1].find_len = 4;
    put_le32(cfg.patches[1].replace, 0x99999999U);
    cfg.patches[1].replace_len = 4;
    // Patch 2: missing Identifier fails safely without crashing.
    strcpy(cfg.patches[2].identifier, "com.test.NoSuchKext");
    cfg.patches[2].enabled = 1;
    put_le32(cfg.patches[2].replace, 0x11111111U);
    cfg.patches[2].replace_len = 4;

    struct muyu_core_result res;
    memset(&res, 0, sizeof(res));
    muyu_core_apply_kernel_ops(&kc, &cfg, &res);

    assert(res.darwin_version == ((24U << 16) | (6U << 8) | 0U));
    assert(res.blocks_applied == 1 && res.blocks_failed == 1);
    assert(res.patches_applied == 1 && res.patches_skipped == 1 && res.patches_failed == 1);
    assert(get_le32(img + text_off + 8) == 0xD65F03C0U);
    assert(get_le32(img + text_off + 0) == 0x11223344U); // MinKernel skipped!
    // BlockMe neutralized; KeepMe untouched; length unchanged!
    assert(strlen((const char *)(img + prelink_off)) + 1 == prelink_len);
    assert(strstr((const char *)(img + prelink_off), "<key>MuyuBlocked_IOKitP</key>") != NULL);
    // Exactly one IOKitPersonalities remains (for KeepMe).
    const char *rem = strstr((const char *)(img + prelink_off), "<key>IOKitPersonalities</key>");
    assert(rem != NULL && strstr(rem + 1, "<key>IOKitPersonalities</key>") == NULL);

    // Format applied summary and verify it contains no secrets.
    char summary[MUYU_CORE_MAX_APPLIED_LEN];
    res.loaded_from_plist = 1;
    res.identity_source = MC_IDENTITY_IDENTITY_BIN;
    strcpy(res.active_profile, "Performance");
    mc_size slen = muyu_core_format_applied(&cfg, &res, summary, sizeof(summary));
    assert(slen > 0 && strstr(summary, "cfg=plist") != NULL && strstr(summary, "kv=24.6.0") != NULL);
    assert(strstr(summary, "pi=idbin") != NULL);
}

static void test_nvram_delete(void)
{
    uint8_t nv[512];
    memset(nv, 0xFF, sizeof(nv));
    memset(nv, 0, 24);
    put_le32(nv + 0, 0x4E565633U); // 'NVV3'
    put_le32(nv + 4, sizeof(nv));
    put_le32(nv + 8, 1);
    nv[14] = 1;
    put_le32(nv + 16, 0);
    put_le32(nv + 20, sizeof(nv));

    assert(darwin_nvram_set_var(nv, sizeof(nv), "foo", (const UINT8 *)"bar", 3));
    assert(darwin_nvram_set_var(nv, sizeof(nv), "keep", (const UINT8 *)"yes", 3));
    assert(darwin_nvram_delete_var(nv, sizeof(nv), "missing") == FALSE);
    assert(darwin_nvram_delete_var(nv, sizeof(nv), "foo") == TRUE);
    assert(darwin_nvram_delete_var(nv, sizeof(nv), "foo") == FALSE);
    // Remaining store still accepts writes cleanly (0xFF tail intact).
    assert(darwin_nvram_set_var(nv, sizeof(nv), "after", (const UINT8 *)"ok", 2));
}

static void test_review_edge_cases(void)
{
    static struct muyu_core_config cfg;

    // 1. Negative / > UINT32_MAX integers rejected.
    const char *bad_ints[] = {
        "<plist><dict><key>Kernel</key><dict><key>Patch</key><array><dict>"
            "<key>Identifier</key><string>kernel</string><key>Count</key><integer>-1</integer>"
            "</dict></array></dict></dict></plist>",
        "<plist><dict><key>Kernel</key><dict><key>Patch</key><array><dict>"
            "<key>Identifier</key><string>kernel</string><key>Limit</key><integer>4294967296</integer>"
            "</dict></array></dict></dict></plist>",
        "<plist><dict><key>Kernel</key><dict><key>Patch</key><array><dict>"
            "<key>Identifier</key><string>kernel</string><key>Skip</key><integer>9999999999</integer>"
            "</dict></array></dict></dict></plist>",
        "<plist><dict><key>Misc</key><dict><key>Boot</key><dict>"
            "<key>Timeout</key><integer>301</integer></dict></dict></dict></plist>",
        "<plist><dict><key>Misc</key><dict><key>Debug</key><dict>"
            "<key>DebugLevel</key><integer>3</integer></dict></dict></dict></plist>",
        "<plist><dict><key>Misc</key><dict><key>Debug</key><dict>"
            "<key>Target</key><integer>4294967296</integer></dict></dict></dict></plist>",
        "<plist><dict><key>NVRAM</key><dict><key>Add</key><dict>"
            "<key>7C436110-AB2A-4BBB-A880-FE41995C9F82</key><dict>"
            "<key>neg</key><integer>-5</integer></dict></dict></dict></dict></plist>",
    };
    for (size_t i = 0; i < sizeof(bad_ints) / sizeof(bad_ints[0]); ++i) {
        assert(muyu_core_parse_plist((const mc_u8 *)bad_ints[i], strlen(bad_ints[i]), &cfg) == 0);
        assert(cfg.fallback_used == 1 && cfg.parse_status == MC_ERR_BAD_INT);
    }

    // 2. 64-bit unsigned integer in NVRAM.Add encodes cleanly as 8 bytes LE.
    static const char kInt64Xml[] =
        "<plist><dict><key>NVRAM</key><dict><key>Add</key><dict>"
        "<key>7C436110-AB2A-4BBB-A880-FE41995C9F82</key><dict>"
        "<key>big</key><integer>0x0102030405060708</integer>"
        "</dict></dict></dict></dict></plist>";
    assert(muyu_core_parse_plist((const mc_u8 *)kInt64Xml, strlen(kInt64Xml), &cfg) == 1);
    assert(cfg.nvram_add_count == 1 && cfg.nvram_add[0].len == 8);
    assert(cfg.nvram_add[0].data[0] == 0x08 && cfg.nvram_add[0].data[7] == 0x01);

    // 3. Entity wraparound / out-of-range rejected.
    const char *bad_entities[] = {
        "<plist><dict><key>Misc</key><dict><key>Boot</key><dict>"
            "<key>Profile</key><string>&#x110000;</string></dict></dict></dict></plist>",
        "<plist><dict><key>Misc</key><dict><key>Boot</key><dict>"
            "<key>Profile</key><string>&#4294967361;</string></dict></dict></dict></plist>",
        "<plist><dict><key>Misc</key><dict><key>Boot</key><dict>"
            "<key>Profile</key><string>&#0;</string></dict></dict></dict></plist>",
    };
    for (size_t i = 0; i < sizeof(bad_entities) / sizeof(bad_entities[0]); ++i) {
        assert(muyu_core_parse_plist((const mc_u8 *)bad_entities[i], strlen(bad_entities[i]), &cfg) == 0);
        assert(cfg.fallback_used == 1 && cfg.parse_status == MC_ERR_XML_SYNTAX);
    }

    // 4. GUID:Name >= 128 rejected with MC_ERR_OVERFLOW (never truncated).
    char long_name[96];
    memset(long_name, 'a', 92);
    long_name[92] = '\0'; // 36 + 1 + 92 = 129 >= 128
    char long_xml[512];
    snprintf(long_xml, sizeof(long_xml),
             "<plist><dict><key>NVRAM</key><dict><key>Add</key><dict>"
             "<key>%s</key><dict><key>%s</key><string>v</string></dict>"
             "</dict></dict></dict></plist>",
             MUYU_CORE_APPLE_COMMON_GUID, long_name);
    assert(muyu_core_parse_plist((const mc_u8 *)long_xml, strlen(long_xml), &cfg) == 0);
    assert(cfg.fallback_used == 1 && cfg.parse_status == MC_ERR_OVERFLOW);

    // 5. Partial PlatformInfo sets only the supplied field flag.
    static const char kPartialPi[] =
        "<plist><dict><key>PlatformInfo</key><dict><key>Generic</key><dict>"
        "<key>SystemSerialNumber</key><string>ONLYSER123</string>"
        "</dict></dict></dict></plist>";
    assert(muyu_core_parse_plist((const mc_u8 *)kPartialPi, strlen(kPartialPi), &cfg) == 1);
    assert(cfg.platform.present == 1);
    assert(cfg.platform.has_serial == 1);
    assert(cfg.platform.has_mlb == 0 && cfg.platform.has_rom == 0 && cfg.platform.has_ecid == 0);

    // 6. Patch buffer defense-in-depth rejects lengths > MUYU_CORE_MAX_PATTERN_LEN.
    uint8_t pbuf[16] = {0};
    struct muyu_core_kernel_patch badp;
    memset(&badp, 0, sizeof(badp));
    badp.enabled = 1;
    badp.replace_len = MUYU_CORE_MAX_PATTERN_LEN + 1U;
    mc_u32 reps = 0;
    assert(muyu_core_apply_patch_buffer(pbuf, sizeof(pbuf), &badp, &reps) == MC_PATCH_INVALID_SPEC);

    // 7. Streaming merge handles > 200 tokens cleanly without dropping any.
    static char many_base[2048];
    size_t pos = 0;
    for (int i = 0; i < 210; ++i) {
        pos += (size_t)snprintf(many_base + pos, sizeof(many_base) - pos, "%sk%d=1", i ? " " : "", i);
    }
    static char many_out[2048];
    mc_u32 ov = 0, add = 0;
    assert(muyu_core_merge_boot_args(many_base, "k0=9 k210=2", many_out, sizeof(many_out), &ov, &add) == 1);
    assert(ov == 1 && add == 1);
    assert(strstr(many_out, "k0=9") != NULL && strstr(many_out, "k209=1") != NULL && strstr(many_out, "k210=2") != NULL);

    // 8. Nested <dict/> and depth>1 decoy in Kernel.Block + __LINKEDIT excluded from mc_macho_span.
    static uint8_t img[8192];
    memset(img, 0, sizeof(img));
    const uint64_t base_va = 0xFFFFFE0007000000ULL;
    const char *prelink =
        "<plist><dict><key>_PrelinkInfoDictionary</key><array>"
        "<dict><key>Empty</key><dict/>"
        "<key>Nested</key><dict><key>IOKitPersonalities</key><dict/></dict>"
        "<key>CFBundleIdentifier</key><string>com.test.Nested</string>"
        "<key>IOKitPersonalities</key><dict><key>Real</key><dict/></dict></dict>"
        "</array></dict></plist>";
    const size_t prelink_off = 0x1000;
    const size_t prelink_len = strlen(prelink) + 1;
    memcpy(img + prelink_off, prelink, prelink_len);
    // __LINKEDIT decoy bytes outside __TEXT.
    const size_t link_off = 0x1800;
    put_le32(img + link_off, 0xCAFEBABEU);
    put_le32(img + 0, 0xFEEDFACFU);
    put_le32(img + 12, 2); // MH_EXECUTE
    put_le32(img + 16, 2); // __PRELINK_INFO + __LINKEDIT
    size_t lc = 32;
    put_le32(img + lc + 0, 0x19);
    put_le32(img + lc + 4, 72 + 80);
    strcpy((char *)(img + lc + 8), "__PRELINK_INFO");
    put_le64(img + lc + 24, base_va);
    put_le64(img + lc + 32, 0x1600);
    put_le64(img + lc + 40, 0);
    put_le64(img + lc + 48, 0x1600);
    put_le32(img + lc + 64, 1);
    strcpy((char *)(img + lc + 72 + 0), "__info");
    strcpy((char *)(img + lc + 72 + 16), "__PRELINK_INFO");
    put_le64(img + lc + 72 + 32, base_va + prelink_off);
    put_le64(img + lc + 72 + 40, prelink_len);
    lc += 72 + 80;
    put_le32(img + lc + 0, 0x19);
    put_le32(img + lc + 4, 72);
    strcpy((char *)(img + lc + 8), "__LINKEDIT");
    put_le64(img + lc + 24, base_va + link_off);
    put_le64(img + lc + 32, 0x200);
    put_le64(img + lc + 40, link_off);
    put_le64(img + lc + 48, 0x200);
    lc += 72;
    put_le32(img + 20, (uint32_t)(lc - 32));

    struct muyu_core_kc_view kc;
    memset(&kc, 0, sizeof(kc));
    kc.mem = img;
    kc.mem_size = sizeof(img);
    kc.base_va = base_va;
    kc.segment_count = 1;
    kc.segments[0].address = base_va;
    kc.segments[0].size = sizeof(img);
    kc.segments[0].file_offset = 0;
    kc.segments[0].file_size = sizeof(img);

    muyu_core_init_defaults(&cfg);
    cfg.block_count = 1;
    strcpy(cfg.blocks[0].identifier, "com.test.Nested");
    cfg.blocks[0].enabled = 1;
    cfg.patch_count = 1;
    strcpy(cfg.patches[0].identifier, "kernel");
    cfg.patches[0].enabled = 1;
    put_le32(cfg.patches[0].find, 0xCAFEBABEU);
    cfg.patches[0].find_len = 4;
    put_le32(cfg.patches[0].replace, 0x12345678U);
    cfg.patches[0].replace_len = 4;

    struct muyu_core_result res;
    memset(&res, 0, sizeof(res));
    muyu_core_apply_kernel_ops(&kc, &cfg, &res);
    assert(res.blocks_applied == 1);
    // __LINKEDIT decoy must NOT be patched!
    assert(res.patches_failed == 1 && get_le32(img + link_off) == 0xCAFEBABEU);
    // Nested decoy IOKitPersonalities stays intact; only top-level one neutralized!
    const char *nested_pos = strstr((const char *)(img + prelink_off), "<key>Nested</key><dict><key>IOKitPersonalities</key>");
    assert(nested_pos != NULL);
    assert(strstr((const char *)(img + prelink_off), "<key>MuyuBlocked_IOKitP</key>") != NULL);
    assert(strlen((const char *)(img + prelink_off)) + 1 == prelink_len);

    // 9. darwin_nvram_delete_var rejects corrupt CRC-32.
    uint8_t nv[256];
    memset(nv, 0xFF, sizeof(nv));
    memset(nv, 0, 24);
    put_le32(nv + 0, 0x4E565633U);
    put_le32(nv + 4, sizeof(nv));
    put_le32(nv + 8, 1);
    nv[14] = 1;
    put_le32(nv + 16, 0);
    put_le32(nv + 20, sizeof(nv));
    assert(darwin_nvram_set_var(nv, sizeof(nv), "foo", (const UINT8 *)"bar", 3));
    // Corrupt CRC-32 field (offset 24 + 32 = 56).
    nv[56] ^= 0xFF;
    assert(darwin_nvram_delete_var(nv, sizeof(nv), "foo") == FALSE);
}

static void test_parse_real_sample_plist(void)
{
    FILE *fp = fopen("boards/muyu/Sample.plist", "rb");
    assert(fp != NULL);
    static uint8_t raw[65536];
    size_t n = fread(raw, 1, sizeof(raw), fp);
    fclose(fp);
    assert(n > 0 && n < sizeof(raw));

    static struct muyu_core_config cfg;
    assert(muyu_core_parse_plist(raw, n, &cfg) == 1);
    assert(cfg.loaded_from_plist == 1 && cfg.fallback_used == 0);
    assert(cfg.has_boot_args == 1);
    assert(strstr(cfg.boot_args, "muyu-thermal-performance=1") != NULL);
    assert(cfg.block_count == 1 && cfg.blocks[0].enabled == 0);
    assert(cfg.patch_count == 1 && cfg.patches[0].enabled == 0);
    assert(strcmp(cfg.profile_name, "Performance") == 0);
    assert(cfg.profile_count == 3);
    assert(cfg.dev_proxy == 0);
    assert(cfg.platform.present == 0); // Empty placeholders fall back to IDENTITY.BIN
}

static size_t align4_sz(size_t n) { return (n + 3U) & ~3U; }

static size_t adt_append_prop_raw(uint8_t *buf, size_t off, const char *name, const void *val, uint32_t vlen)
{
    memset(buf + off, 0, 36U);
    strncpy((char *)(buf + off), name, 31U);
    put_le32(buf + off + 32U, vlen);
    off += 36U;
    if (vlen > 0 && val) memcpy(buf + off, val, vlen);
    size_t pad = align4_sz(vlen);
    if (pad > vlen) memset(buf + off + vlen, 0, pad - vlen);
    return off + pad;
}

static size_t build_test_adt(uint8_t *buf)
{
    // Root "/" with prop "name"="device-tree\0", 2 children: "chosen", "arm-io".
    size_t off = 0;
    put_le32(buf + off, 1U);      // root props
    put_le32(buf + off + 4U, 2U); // root children
    off += 8U;
    off = adt_append_prop_raw(buf, off, "name", "device-tree", 12U);

    // Child 1: /chosen (2 props: name, existing-u32)
    put_le32(buf + off, 2U);
    put_le32(buf + off + 4U, 0U);
    off += 8U;
    off = adt_append_prop_raw(buf, off, "name", "chosen", 7U);
    uint8_t old_val[4] = { 0x11, 0x22, 0x33, 0x44 };
    off = adt_append_prop_raw(buf, off, "existing-u32", old_val, 4U);

    // Child 2: /arm-io (1 prop: name, 0 children)
    put_le32(buf + off, 1U);
    put_le32(buf + off + 4U, 0U);
    off += 8U;
    off = adt_append_prop_raw(buf, off, "name", "arm-io", 7U);
    return off;
}

static int find_adt_prop(const uint8_t *tree, size_t tlen, size_t *pos, const char *target_path,
                         const char *cur_path, const char *prop_key, const uint8_t **out_val, uint32_t *out_len)
{
    if (*pos + 8U > tlen) return -1;
    uint32_t nprops = get_le32(tree + *pos);
    uint32_t nchild = get_le32(tree + *pos + 4U);
    *pos += 8U;
    char node_name[32] = {0};
    const uint8_t *hit_val = NULL;
    uint32_t hit_len = 0;
    for (uint32_t i = 0; i < nprops; ++i) {
        if (*pos + 36U > tlen) return -1;
        const char *pn = (const char *)(tree + *pos);
        uint32_t vl = get_le32(tree + *pos + 32U);
        *pos += 36U;
        size_t pad = align4_sz(vl);
        if (*pos + pad > tlen) return -1;
        if (strcmp(pn, "name") == 0 && vl > 0) {
            size_t cl = vl < 31U ? vl : 31U;
            memcpy(node_name, tree + *pos, cl);
            node_name[cl] = '\0';
        }
        if (strcmp(pn, prop_key) == 0) {
            hit_val = tree + *pos;
            hit_len = vl;
        }
        *pos += pad;
    }
    char my_path[128];
    if (cur_path[0] == '\0') {
        strcpy(my_path, "/");
    } else if (strcmp(cur_path, "/") == 0) {
        snprintf(my_path, sizeof(my_path), "/%s", node_name);
    } else {
        snprintf(my_path, sizeof(my_path), "%s/%s", cur_path, node_name);
    }
    if (strcmp(my_path, target_path) == 0 && hit_val != NULL) {
        *out_val = hit_val;
        *out_len = hit_len;
        return 1;
    }
    for (uint32_t i = 0; i < nchild; ++i) {
        int r = find_adt_prop(tree, tlen, pos, target_path, my_path, prop_key, out_val, out_len);
        if (r != 0) return r;
    }
    return 0;
}

static void test_device_properties_adt_injection(void)
{
    static const char kXml[] =
        "<plist version=\"1.0\"><dict>"
        "  <key>DeviceProperties</key><dict>"
        "    <key>Add</key><dict>"
        "      <key>/</key><dict>"
        "        <key>root-tag</key><string>muyu</string>"
        "      </dict>"
        "      <key>/chosen</key><dict>"
        "        <key>existing-u32</key><integer>42</integer>"
        "        <key>flag-true</key><true/>"
        "        <key>flag-false</key><false/>"
        "        <key>big-u64</key><integer>0x0102030405060708</integer>"
        "      </dict>"
        "      <key>/arm-io/dpu</key><dict>"
        "        <key>piano-dpu-flip</key><integer>4</integer>"
        "        <key>raw-blob</key><data>qrvM3Q==</data>"
        "      </dict>"
        "      <key>/arm-io/sub/leaf</key><dict>"
        "        <key>hello</key><string>world</string>"
        "      </dict>"
        "    </dict>"
        "  </dict>"
        "</dict></plist>";

    static struct muyu_core_config cfg;
    assert(muyu_core_parse_plist((const mc_u8 *)kXml, sizeof(kXml) - 1U, &cfg) == 1);
    assert(cfg.devprop_count == 8U);

    uint8_t adt[2048];
    memset(adt, 0, sizeof(adt));
    mc_size tlen = build_test_adt(adt);
    struct muyu_core_result res;
    memset(&res, 0, sizeof(res));

    assert(muyu_core_apply_device_properties(adt, &tlen, sizeof(adt), &cfg, &res) == 1);
    assert(res.devprops_applied == 8U);
    assert(res.devprops_failed == 0U);
    assert(res.devprops_nodes_created == 3U); // dpu, sub, leaf

    // Verify every injected value.
    size_t pos = 0;
    const uint8_t *val = NULL;
    uint32_t vlen = 0;
    assert(find_adt_prop(adt, tlen, &pos, "/", "", "root-tag", &val, &vlen) == 1);
    assert(vlen == 5U && memcmp(val, "muyu\0", 5U) == 0);

    pos = 0;
    assert(find_adt_prop(adt, tlen, &pos, "/chosen", "", "existing-u32", &val, &vlen) == 1);
    assert(vlen == 4U && get_le32(val) == 42U);

    pos = 0;
    assert(find_adt_prop(adt, tlen, &pos, "/chosen", "", "flag-true", &val, &vlen) == 1);
    assert(vlen == 4U && get_le32(val) == 1U);

    pos = 0;
    assert(find_adt_prop(adt, tlen, &pos, "/chosen", "", "flag-false", &val, &vlen) == 1);
    assert(vlen == 4U && get_le32(val) == 0U);

    pos = 0;
    assert(find_adt_prop(adt, tlen, &pos, "/chosen", "", "big-u64", &val, &vlen) == 1);
    assert(vlen == 8U && val[0] == 0x08 && val[7] == 0x01);

    pos = 0;
    assert(find_adt_prop(adt, tlen, &pos, "/arm-io/dpu", "", "piano-dpu-flip", &val, &vlen) == 1);
    assert(vlen == 4U && get_le32(val) == 4U);

    pos = 0;
    assert(find_adt_prop(adt, tlen, &pos, "/arm-io/dpu", "", "raw-blob", &val, &vlen) == 1);
    assert(vlen == 4U && val[0] == 0xAA && val[1] == 0xBB && val[2] == 0xCC && val[3] == 0xDD);

    pos = 0;
    assert(find_adt_prop(adt, tlen, &pos, "/arm-io/sub/leaf", "", "hello", &val, &vlen) == 1);
    assert(vlen == 6U && memcmp(val, "world\0", 6U) == 0);

    // Format applied summary contains dpr=8/8.
    char summary[MUYU_CORE_MAX_APPLIED_LEN];
    mc_size slen = muyu_core_format_applied(&cfg, &res, summary, sizeof(summary));
    assert(slen > 0 && strstr(summary, "dpr=8/8") != NULL);

    // Atomic failure checks: invalid path, reserved "name"/chosen keys, out-of-range len, out-of-space cap.
    uint8_t snap[2048];
    memcpy(snap, adt, tlen);
    mc_size saved_len = tlen;
    static struct muyu_core_config bad_cfg;
    muyu_core_init_defaults(&bad_cfg);
    bad_cfg.devprop_count = 7U;
    strcpy(bad_cfg.devprops[0].path, "no-leading-slash");
    strcpy(bad_cfg.devprops[0].key, "k");
    strcpy(bad_cfg.devprops[1].path, "/chosen");
    strcpy(bad_cfg.devprops[1].key, "name");
    strcpy(bad_cfg.devprops[2].path, "/chosen/new-node");
    strcpy(bad_cfg.devprops[2].key, "k");
    bad_cfg.devprops[2].len = 4U;
    strcpy(bad_cfg.devprops[3].path, "/chosen");
    strcpy(bad_cfg.devprops[3].key, "Misc.Debug.DevProxy");
    bad_cfg.devprops[3].len = 4U;
    strcpy(bad_cfg.devprops[4].path, "/chosen");
    strcpy(bad_cfg.devprops[4].key, "devproxy");
    bad_cfg.devprops[4].len = 4U;
    strcpy(bad_cfg.devprops[5].path, "/chosen");
    strcpy(bad_cfg.devprops[5].key, "muyucore-applied");
    bad_cfg.devprops[5].len = 4U;
    strcpy(bad_cfg.devprops[6].path, "/chosen");
    strcpy(bad_cfg.devprops[6].key, "oversized");
    bad_cfg.devprops[6].len = MUYU_CORE_MAX_DEVPROP_VAL + 1U;
    memset(&res, 0, sizeof(res));
    assert(muyu_core_apply_device_properties(adt, &tlen, tlen + 16U, &bad_cfg, &res) == 0);
    assert(res.devprops_applied == 0U && res.devprops_failed == 7U);
    assert(tlen == saved_len && memcmp(adt, snap, saved_len) == 0);
    assert(res.diags[0].is_patch == 2U && res.diags[0].status == MC_DEVPROP_INVALID_PATH);
    assert(res.diags[1].is_patch == 2U && res.diags[1].status == MC_DEVPROP_INVALID_KEY);
    assert(res.diags[2].is_patch == 2U && res.diags[2].status == MC_DEVPROP_NO_SPACE);
    assert(res.diags[3].is_patch == 2U && res.diags[3].status == MC_DEVPROP_INVALID_KEY);
    assert(res.diags[4].is_patch == 2U && res.diags[4].status == MC_DEVPROP_INVALID_KEY);
    assert(res.diags[5].is_patch == 2U && res.diags[5].status == MC_DEVPROP_INVALID_KEY);
    assert(res.diags[6].is_patch == 2U && res.diags[6].status == MC_DEVPROP_ADT_INVALID);

    // Denylist check: /chosen/darwinboot-memory-{outside,size}, nvram-proxy-data, piano-boot-args.
    static struct muyu_core_config deny_cfg;
    muyu_core_init_defaults(&deny_cfg);
    deny_cfg.devprop_count = 4U;
    strcpy(deny_cfg.devprops[0].path, "/chosen");
    strcpy(deny_cfg.devprops[0].key, "darwinboot-memory-outside");
    deny_cfg.devprops[0].len = 4U;
    strcpy(deny_cfg.devprops[1].path, "/chosen");
    strcpy(deny_cfg.devprops[1].key, "darwinboot-memory-size");
    deny_cfg.devprops[1].len = 8U;
    strcpy(deny_cfg.devprops[2].path, "/chosen");
    strcpy(deny_cfg.devprops[2].key, "nvram-proxy-data");
    deny_cfg.devprops[2].len = 4U;
    strcpy(deny_cfg.devprops[3].path, "/chosen");
    strcpy(deny_cfg.devprops[3].key, "piano-boot-args");
    deny_cfg.devprops[3].len = 4U;
    memset(&res, 0, sizeof(res));
    assert(muyu_core_apply_device_properties(adt, &tlen, sizeof(adt), &deny_cfg, &res) == 0);
    assert(res.devprops_applied == 0U && res.devprops_failed == 4U);
    assert(tlen == saved_len && memcmp(adt, snap, saved_len) == 0);
    for (UINT32 i = 0; i < 4U; ++i) {
        assert(res.diags[i].is_patch == 2U && res.diags[i].status == MC_DEVPROP_INVALID_KEY);
    }
}

static void test_w2_security_fixes(void)
{
    // 1. XML comment must NOT swallow whitespace inside <string>.
    static const char kCommentWsXml[] =
        "<plist><dict><key>Misc</key><dict><key>Boot</key><dict>"
        "<key>Profile</key><string>a<!--c--> b</string>"
        "</dict></dict></dict></plist>";
    static struct muyu_core_config cfg;
    assert(muyu_core_parse_plist((const mc_u8 *)kCommentWsXml, sizeof(kCommentWsXml) - 1U, &cfg) == 1);
    assert(strcmp(cfg.profile_name, "a b") == 0);

    // 2. Non-contiguous MH_FILESET segments: patch must NOT cross unrelated kext between them.
    //    Also test N_STAB / N_UNDF skip in mc_macho_find_symbol.
    //    Also test Kernel.Block Strategy=Exclude and IOKitPersonalities_arm64.
    static uint8_t img[8192];
    memset(img, 0, sizeof(img));
    const uint64_t base_va = 0xFFFFFE0007000000ULL;
    const size_t prelink_off = 0x1000;
    const char *prelink =
        "<plist><dict><key>_PrelinkInfoDictionary</key><array>"
        "<dict><key>CFBundleIdentifier</key><string>com.test.Arm64Dis</string>"
        "<key>IOKitPersonalities_arm64</key><dict><key>A</key><dict/></dict></dict>"
        "<dict><key>CFBundleIdentifier</key><string>com.test.Excl</string>"
        "<key>IOKitPersonalities</key><dict><key>B</key><dict/></dict></dict>"
        "</array></dict></plist>";
    const size_t prelink_len = strlen(prelink) + 1;
    memcpy(img + prelink_off, prelink, prelink_len);

    // Kext A seg0 at 0x1400..0x1500, UNRELATED kext B at 0x1600..0x1700, Kext A seg1 at 0x1800..0x1900.
    const size_t seg0_off = 0x1400;
    const size_t unrel_off = 0x1600;
    const size_t seg1_off = 0x1800;
    put_le32(img + seg0_off + 0, 0x11112222U);
    put_le32(img + unrel_off + 0, 0xDEADC0DEU); // Must NEVER be touched!
    put_le32(img + seg1_off + 0, 0xDEADC0DEU);  // Inside kext A's second segment -> patched!

    // Symtab at 0x1A00, strtab at 0x1A60:
    //   sym 0: N_STAB (0x20) "_my_sym" -> must be skipped
    //   sym 1: N_UNDF (0x01) "_my_sym" -> must be skipped
    //   sym 2: N_SECT (0x0F) "_my_sym" -> valid, points to seg0_off + 0x10
    const size_t sym_off = 0x1A00;
    const size_t str_off = 0x1A60;
    memcpy(img + str_off + 1, "_my_sym", 8);
    // sym 0: N_STAB pointing to unrel_off
    put_le32(img + sym_off + 0, 1);
    img[sym_off + 4] = 0x20U;
    put_le64(img + sym_off + 8, base_va + unrel_off);
    // sym 1: N_UNDF pointing to unrel_off
    put_le32(img + sym_off + 16, 1);
    img[sym_off + 16 + 4] = 0x01U;
    put_le64(img + sym_off + 16 + 8, base_va + unrel_off);
    // sym 2: N_SECT|N_EXT pointing to seg0_off + 0x10
    put_le32(img + sym_off + 32, 1);
    img[sym_off + 32 + 4] = 0x0FU;
    put_le64(img + sym_off + 32 + 8, base_va + seg0_off + 0x10);
    put_le32(img + seg0_off + 0x10, 0x55AA55AAU);

    // Root MH_FILESET header at 0.
    put_le32(img + 0, 0xFEEDFACFU);
    put_le32(img + 12, 12);
    put_le32(img + 16, 2); // __PRELINK_INFO + LC_FILESET_ENTRY (com.test.KextA)
    size_t lc = 32;
    put_le32(img + lc + 0, 0x19);
    put_le32(img + lc + 4, 72 + 80);
    strcpy((char *)(img + lc + 8), "__PRELINK_INFO");
    put_le64(img + lc + 24, base_va);
    put_le64(img + lc + 32, sizeof(img));
    put_le64(img + lc + 40, 0);
    put_le64(img + lc + 48, sizeof(img));
    put_le32(img + lc + 64, 1);
    strcpy((char *)(img + lc + 72), "__info");
    strcpy((char *)(img + lc + 72 + 16), "__PRELINK_INFO");
    put_le64(img + lc + 72 + 32, base_va + prelink_off);
    put_le64(img + lc + 72 + 40, prelink_len);
    lc += 72 + 80;
    const size_t khdr_off = 0x400;
    const char *kid = "com.test.KextA";
    size_t fse_sz = (32 + strlen(kid) + 1 + 7) & ~(size_t)7;
    put_le32(img + lc + 0, 0x80000035U);
    put_le32(img + lc + 4, (uint32_t)fse_sz);
    put_le64(img + lc + 8, base_va + khdr_off);
    put_le64(img + lc + 16, khdr_off);
    put_le32(img + lc + 24, 32);
    strcpy((char *)(img + lc + 32), kid);
    lc += fse_sz;
    put_le32(img + 20, (uint32_t)(lc - 32));

    // Inner KextA header at 0x400 with 2 non-contiguous LC_SEGMENT_64 + LC_SYMTAB.
    put_le32(img + khdr_off + 0, 0xFEEDFACFU);
    put_le32(img + khdr_off + 12, 2);
    put_le32(img + khdr_off + 16, 3);
    size_t klc = khdr_off + 32;
    put_le32(img + klc + 0, 0x19);
    put_le32(img + klc + 4, 72);
    strcpy((char *)(img + klc + 8), "__TEXT");
    put_le64(img + klc + 24, base_va + seg0_off);
    put_le64(img + klc + 32, 0x100);
    klc += 72;
    put_le32(img + klc + 0, 0x19);
    put_le32(img + klc + 4, 72);
    strcpy((char *)(img + klc + 8), "__DATA");
    put_le64(img + klc + 24, base_va + seg1_off);
    put_le64(img + klc + 32, 0x100);
    klc += 72;
    put_le32(img + klc + 0, 0x2);
    put_le32(img + klc + 4, 24);
    put_le32(img + klc + 8, (uint32_t)sym_off);
    put_le32(img + klc + 12, 3);
    put_le32(img + klc + 16, (uint32_t)str_off);
    put_le32(img + klc + 20, 32);
    klc += 24;
    put_le32(img + khdr_off + 20, (uint32_t)(klc - (khdr_off + 32)));

    struct muyu_core_kc_view kc;
    memset(&kc, 0, sizeof(kc));
    kc.mem = img;
    kc.mem_size = sizeof(img);
    kc.base_va = base_va;
    kc.segment_count = 1;
    kc.segments[0].address = base_va;
    kc.segments[0].size = sizeof(img);
    kc.segments[0].file_offset = 0;
    kc.segments[0].file_size = sizeof(img);

    muyu_core_init_defaults(&cfg);
    // Block 0: Disable with IOKitPersonalities_arm64 (keeps CFBundleIdentifier intact).
    // Block 1: Exclude with IOKitPersonalities (also neutralizes CFBundleIdentifier).
    cfg.block_count = 2;
    strcpy(cfg.blocks[0].identifier, "com.test.Arm64Dis");
    cfg.blocks[0].strategy = MC_BLOCK_STRATEGY_DISABLE;
    cfg.blocks[0].enabled = 1;
    strcpy(cfg.blocks[1].identifier, "com.test.Excl");
    cfg.blocks[1].strategy = MC_BLOCK_STRATEGY_EXCLUDE;
    cfg.blocks[1].enabled = 1;

    // Patch 0: whole-kext scan for 0xDEADC0DE -> must patch seg1_off ONLY, NOT unrel_off!
    // Patch 1: symbol Base "_my_sym" -> must skip N_STAB/N_UNDF and patch seg0_off + 0x10!
    // Patch 2: symbol Base "_my_sym" searching for 0xDEADC0DE -> must NOT cross into seg1_off or unrel_off!
    cfg.patch_count = 3;
    strcpy(cfg.patches[0].identifier, "com.test.KextA");
    cfg.patches[0].enabled = 1;
    put_le32(cfg.patches[0].find, 0xDEADC0DEU);
    cfg.patches[0].find_len = 4;
    put_le32(cfg.patches[0].replace, 0x12345678U);
    cfg.patches[0].replace_len = 4;

    strcpy(cfg.patches[1].identifier, "com.test.KextA");
    strcpy(cfg.patches[1].base, "_my_sym");
    cfg.patches[1].enabled = 1;
    put_le32(cfg.patches[1].replace, 0xD65F03C0U);
    cfg.patches[1].replace_len = 4;

    strcpy(cfg.patches[2].identifier, "com.test.KextA");
    strcpy(cfg.patches[2].base, "_my_sym");
    cfg.patches[2].enabled = 1;
    put_le32(cfg.patches[2].find, 0xDEADC0DEU);
    cfg.patches[2].find_len = 4;
    put_le32(cfg.patches[2].replace, 0x99999999U);
    cfg.patches[2].replace_len = 4;

    struct muyu_core_result res;
    memset(&res, 0, sizeof(res));
    muyu_core_apply_kernel_ops(&kc, &cfg, &res);

    assert(res.blocks_applied == 2 && res.blocks_failed == 0);
    assert(strlen((const char *)(img + prelink_off)) + 1 == prelink_len);
    assert(strstr((const char *)(img + prelink_off), "<key>MuyuBlocked_IOKitP_arm64</key>") != NULL);
    assert(strstr((const char *)(img + prelink_off), "com.test.Arm64Dis") != NULL);
    assert(strstr((const char *)(img + prelink_off), "<key>MuyuExcludedBundle</key>") != NULL);

    assert(res.patches_applied == 2 && res.patches_failed == 1);
    assert(get_le32(img + unrel_off) == 0xDEADC0DEU);       // Unrelated kext UNTOUCHED!
    assert(get_le32(img + seg1_off) == 0x12345678U);        // Kext A seg1 patched!
    assert(get_le32(img + seg0_off + 0x10) == 0xD65F03C0U); // Valid sym patched, N_STAB/N_UNDF skipped!
}

static void test_boot_args_key_deletion(void)
{
    char out[512];
    mc_u32 ov = 0, add = 0, del = 0;

    // 1. Inline "!key" strips -v, vm_compression_limit, ca-metal-stats, piano-dpu-cadence
    //    cleanly without extra whitespace or corrupting neighbors.
    const char *base =
        "-v sheng-smp=1 vm_compression_limit=1572864 ca-metal-stats=1 "
        "piano-dpu=2 piano-dpu-cadence=5 native-ufs-root=1";
    assert(muyu_core_merge_boot_args_ex(
        base,
        "!-v !vm_compression_limit !ca-metal-stats !piano-dpu-cadence",
        out, sizeof(out), &ov, &add, &del) == 1);
    assert(strcmp(out, "sheng-smp=1 piano-dpu=2 native-ufs-root=1") == 0);
    assert(ov == 0 && add == 0 && del == 4);
    assert(strstr(out, "  ") == NULL);

    // 2. Non-existent key delete is a clean no-op (no whitespace, del == 0).
    assert(muyu_core_merge_boot_args_ex(
        "-v a=1 b=2", "!does-not-exist", out, sizeof(out), &ov, &add, &del) == 1);
    assert(strcmp(out, "-v a=1 b=2") == 0);
    assert(ov == 0 && add == 0 && del == 0);

    // 3. "-v" is a normal flag, NOT a delete token.
    assert(muyu_core_merge_boot_args_ex(
        "a=1 b=2", "-v", out, sizeof(out), &ov, &add, &del) == 1);
    assert(strcmp(out, "a=1 b=2 -v") == 0);
    assert(ov == 0 && add == 1 && del == 0);

    // 4. Delete then replace (last wins -> replaced in place, del == 0).
    assert(muyu_core_merge_boot_args_ex(
        "-v vm_compression_limit=1572864 ca-metal-stats=1",
        "!vm_compression_limit vm_compression_limit=655360",
        out, sizeof(out), &ov, &add, &del) == 1);
    assert(strcmp(out, "-v vm_compression_limit=655360 ca-metal-stats=1") == 0);
    assert(ov == 1 && add == 0 && del == 0);

    // 5. Replace then delete (last wins -> deleted, del == 1).
    assert(muyu_core_merge_boot_args_ex(
        "-v vm_compression_limit=1572864 ca-metal-stats=1",
        "vm_compression_limit=655360 !vm_compression_limit",
        out, sizeof(out), &ov, &add, &del) == 1);
    assert(strcmp(out, "-v ca-metal-stats=1") == 0);
    assert(ov == 0 && add == 0 && del == 1);

    // 6. Add then delete (absent from base -> never emitted, add == 0, del == 0).
    assert(muyu_core_merge_boot_args_ex(
        "-v a=1", "new-key=1 !new-key", out, sizeof(out), &ov, &add, &del) == 1);
    assert(strcmp(out, "-v a=1") == 0);
    assert(ov == 0 && add == 0 && del == 0);

    // 7. Double delete, duplicate base tokens, and deleting the sole token.
    assert(muyu_core_merge_boot_args_ex(
        "a=1 a=2 b=3", "!a !a", out, sizeof(out), &ov, &add, &del) == 1);
    assert(strcmp(out, "b=3") == 0);
    assert(del == 1);
    assert(muyu_core_merge_boot_args_ex(
        "solo=1", "!solo", out, sizeof(out), &ov, &add, &del) == 1);
    assert(strcmp(out, "") == 0);
    assert(del == 1);

    // 8. Negative tests: prefix collisions must NOT delete longer keys;
    //    bare "!", "!key=val", and "!piano-boot-args" are ignored and never emitted;
    //    values containing '!' are preserved verbatim.
    assert(muyu_core_merge_boot_args_ex(
        "ca-metal-stats=1 vm_compression_limit=1572864 note=a!b",
        "!ca-metal !vm_compression ! !ca-metal-stats=0 !piano-boot-args",
        out, sizeof(out), &ov, &add, &del) == 1);
    assert(strcmp(out, "ca-metal-stats=1 vm_compression_limit=1572864 note=a!b") == 0);
    assert(ov == 0 && add == 0 && del == 0);

    // 9. NVRAM.Delete.<APPLE_COMMON_GUID|APPLE_SYSTEM_GUID> "boot-args:<key>" parsing and apply.
    static const char kDelXml[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "  <key>NVRAM</key>\n"
        "  <dict>\n"
        "    <key>Delete</key>\n"
        "    <dict>\n"
        "      <key>" MUYU_CORE_APPLE_COMMON_GUID "</key>\n"
        "      <array>\n"
        "        <string>old-nvram-var</string>\n"
        "        <string>boot-args:-v</string>\n"
        "        <string>boot-args:vm_compression_limit</string>\n"
        "        <string>boot-args:ca-metal-stats</string>\n"
        "        <string>boot-args:missing-key</string>\n"
        "        <string>boot-args:</string>\n"
        "        <string>boot-args:bad=val</string>\n"
        "        <string>boot-args:piano-boot-args</string>\n"
        "      </array>\n"
        "      <key>" MUYU_CORE_APPLE_SYSTEM_GUID "</key>\n"
        "      <array>\n"
        "        <string>boot-args:piano-dpu-cadence</string>\n"
        "      </array>\n"
        "      <key>" MUYU_CORE_EFI_GLOBAL_GUID "</key>\n"
        "      <array>\n"
        "        <string>boot-args:sheng-smp</string>\n"
        "      </array>\n"
        "    </dict>\n"
        "    <key>Add</key>\n"
        "    <dict>\n"
        "      <key>" MUYU_CORE_APPLE_COMMON_GUID "</key>\n"
        "      <dict>\n"
        "        <key>boot-args</key>\n"
        "        <string>vm_compression_limit=655360</string>\n"
        "      </dict>\n"
        "    </dict>\n"
        "  </dict>\n"
        "</dict>\n"
        "</plist>\n";
    static struct muyu_core_config cfg;
    assert(muyu_core_parse_plist((const mc_u8 *)kDelXml, strlen(kDelXml), &cfg) == 1);
    assert(muyu_core_is_boot_args_del_entry(MUYU_CORE_APPLE_COMMON_GUID ":old-nvram-var") == 0);
    assert(muyu_core_is_boot_args_del_entry(MUYU_CORE_APPLE_COMMON_GUID ":boot-args:-v") == 1);
    assert(muyu_core_is_boot_args_del_entry(MUYU_CORE_APPLE_SYSTEM_GUID ":boot-args:piano-dpu-cadence") == 1);
    assert(muyu_core_is_boot_args_del_entry(MUYU_CORE_APPLE_COMMON_GUID ":boot-args:") == 0);
    assert(muyu_core_is_boot_args_del_entry(MUYU_CORE_APPLE_COMMON_GUID ":boot-args:bad=val") == 0);
    assert(muyu_core_is_boot_args_del_entry(MUYU_CORE_APPLE_COMMON_GUID ":boot-args:piano-boot-args") == 0);
    assert(muyu_core_is_boot_args_del_entry(MUYU_CORE_EFI_GLOBAL_GUID ":boot-args:sheng-smp") == 0);

    // Step 1: NVRAM.Delete strips target keys; wrong-GUID entry ("sheng-smp") is NOT applied.
    assert(muyu_core_apply_boot_args_deletes(base, &cfg, out, sizeof(out), &del) == 1);
    assert(strcmp(out, "sheng-smp=1 piano-dpu=2 native-ufs-root=1") == 0);
    assert(del == 4);
    assert(strstr(out, "  ") == NULL);

    // Step 2: NVRAM.Add re-adds vm_compression_limit=655360 cleanly after deletion.
    char merged[512];
    mc_u32 del2 = 0;
    assert(muyu_core_merge_boot_args_ex(
        out, cfg.boot_args, merged, sizeof(merged), &ov, &add, &del2) == 1);
    assert(strcmp(merged, "sheng-smp=1 piano-dpu=2 native-ufs-root=1 vm_compression_limit=655360") == 0);
    assert(ov == 0 && add == 1 && del2 == 0);

    // Overflow safety for muyu_core_apply_boot_args_deletes.
    char tiny[8];
    assert(muyu_core_apply_boot_args_deletes(base, &cfg, tiny, sizeof(tiny), &del) == 0);
    assert(strlen(tiny) < sizeof(tiny));

    // format_applied surfaces "/-D" when ba_deleted > 0.
    struct muyu_core_result res;
    memset(&res, 0, sizeof(res));
    res.loaded_from_plist = 1;
    res.ba_added = add;
    res.ba_overridden = ov;
    res.ba_deleted = del2 + 4U;
    char summary[MUYU_CORE_MAX_APPLIED_LEN];
    mc_size slen = muyu_core_format_applied(&cfg, &res, summary, sizeof(summary));
    assert(slen > 0 && strstr(summary, "ba=+1/~0/-4") != NULL);
}

static void test_boot_args_early_head_priority_512(void)
{
    static const char *const kWaveC =
        "ca-triple-buffer=1 ca-free-wakeup=1 "
        "k27-deny-exec=/usr/libexec/mobileactivationd,/usr/libexec/watchdogd,/usr/libexec/PerfPowerServices "
        "native-gop-display-builtin=1 native-gop-display-120=1 native-gop-display-vrr-min-hz=24 "
        "native-gop-display-hdr=1 native-gop-display-flip-lossless=1 native-gop-display-copy-threads=6 "
        "native-gop-display-status=1 piano-dpu=2 piano-dpu-flip=4 piano-dpu-cursor=0 piano-dpu-pcc=2 "
        "piano-wifi=8 piano-wifi-country=CN piano-wifi-cal=1 piano-wifi-qmi-stock=1 piano-wifi-phy=3 "
        "piano-wifi-irq=1 piano-wifi-dp-msi=1 piano-wifi-msi-mode=2 "
        "piano-sleep=1 piano-sleep-pd=1 piano-sleep-pdc=1 piano-sleep-rpmh-flush=1 piano-sleep-bcm-all=1 "
        "piano-llcc-island-live=1 kc-segment-release=1 piano-extra-ram=1 "
        "vm_compressor=4 vm_compressor_validation=0 "
        "sheng-smp=1 native-ufs-root=1 native-ufs-esp=1 "
        "pstore-console=0xa7000000 pstore-console-size=0x100000 droidvm-timebase-hz=24000000 -v";
    char head[MUYU_CORE_HEAD_CAP];
    char tail[MUYU_CORE_MAX_BOOT_ARGS];
    assert(muyu_core_split_boot_args(kWaveC, head, sizeof(head), tail, sizeof(tail)) == 1);

    static const char *const kMustFit512[] = {
        "-v",
        "piano-llcc-island-live=1",
        "kc-segment-release=1",
        "piano-sleep=1",
        "vm_compressor=4",
        "piano-wifi-irq=1",
        "piano-wifi-dp-msi=1",
        "piano-wifi-msi-mode=2",
        "piano-extra-ram=1",
        "sheng-smp=1",
        "native-ufs-root=1",
        "native-ufs-esp=1",
        "pstore-console=0xa7000000",
        "droidvm-timebase-hz=24000000",
    };
    for (size_t i = 0; i < sizeof(kMustFit512) / sizeof(kMustFit512[0]); ++i) {
        const char *hit = strstr(head, kMustFit512[i]);
        assert(hit != NULL);
        size_t end_off = (size_t)(hit - head) + strlen(kMustFit512[i]);
        assert(end_off <= 512U);
    }
    // Exact boundary matching: "piano-sleep" must NOT pull sub-parameters into the first 512 B.
    static const char *const kNotEarlyPromoted[] = {
        "piano-sleep-pd=1",
        "piano-sleep-pdc=1",
        "piano-sleep-rpmh-flush=1",
        "piano-sleep-bcm-all=1",
    };
    for (size_t i = 0; i < sizeof(kNotEarlyPromoted) / sizeof(kNotEarlyPromoted[0]); ++i) {
        const char *hit = strstr(head, kNotEarlyPromoted[i]);
        if (hit != NULL) {
            assert((size_t)(hit - head) >= 512U);
        }
    }
    // Bulk Wi-Fi args remain in tail.
    assert(strstr(head, "piano-wifi-cal=1") == NULL);
    assert(strstr(tail, "piano-wifi-cal=1") != NULL);
    assert(strstr(tail, "piano-wifi-phy=3") != NULL);
}

static void test_overflow_returns_err_overflow(void)
{
    static char xml[32768];
    struct muyu_core_config cfg;

    // Kernel.Block > MUYU_CORE_MAX_BLOCKS must fail with MC_ERR_OVERFLOW.
    size_t pos = (size_t)snprintf(xml, sizeof(xml),
        "<plist version=\"1.0\"><dict><key>Kernel</key><dict><key>Block</key><array>");
    for (unsigned i = 0; i <= MUYU_CORE_MAX_BLOCKS; ++i) {
        pos += (size_t)snprintf(xml + pos, sizeof(xml) - pos,
            "<dict><key>Identifier</key><string>com.test.b%u</string></dict>", i);
    }
    pos += (size_t)snprintf(xml + pos, sizeof(xml) - pos, "</array></dict></dict></plist>");
    assert(muyu_core_parse_plist((const mc_u8 *)xml, pos, &cfg) == 0);
    assert(cfg.fallback_used == 1 && cfg.parse_status == MC_ERR_OVERFLOW);

    // Kernel.Patch > MUYU_CORE_MAX_PATCHES must fail with MC_ERR_OVERFLOW.
    pos = (size_t)snprintf(xml, sizeof(xml),
        "<plist version=\"1.0\"><dict><key>Kernel</key><dict><key>Patch</key><array>");
    for (unsigned i = 0; i <= MUYU_CORE_MAX_PATCHES; ++i) {
        pos += (size_t)snprintf(xml + pos, sizeof(xml) - pos,
            "<dict><key>Identifier</key><string>com.test.p%u</string></dict>", i);
    }
    pos += (size_t)snprintf(xml + pos, sizeof(xml) - pos, "</array></dict></dict></plist>");
    assert(muyu_core_parse_plist((const mc_u8 *)xml, pos, &cfg) == 0);
    assert(cfg.fallback_used == 1 && cfg.parse_status == MC_ERR_OVERFLOW);

    // Misc.Profiles > MUYU_CORE_MAX_PROFILES must fail with MC_ERR_OVERFLOW.
    pos = (size_t)snprintf(xml, sizeof(xml),
        "<plist version=\"1.0\"><dict><key>Misc</key><dict><key>Profiles</key><dict>");
    for (unsigned i = 0; i <= MUYU_CORE_MAX_PROFILES; ++i) {
        pos += (size_t)snprintf(xml + pos, sizeof(xml) - pos,
            "<key>Prof%u</key><dict><key>BootArgs</key><string>a=%u</string></dict>", i, i);
    }
    pos += (size_t)snprintf(xml + pos, sizeof(xml) - pos, "</dict></dict></dict></plist>");
    assert(muyu_core_parse_plist((const mc_u8 *)xml, pos, &cfg) == 0);
    assert(cfg.fallback_used == 1 && cfg.parse_status == MC_ERR_OVERFLOW);
}

int main(void)
{
    test_plist_parse_full();
    test_plist_corrupt_fallback();
    test_boot_args_merge_and_split();
    test_boot_args_early_head_priority_512();
    test_overflow_returns_err_overflow();
    test_boot_args_key_deletion();
    test_patch_semantics();
    test_fileset_block_and_patch();
    test_nvram_delete();
    test_review_edge_cases();
    test_device_properties_adt_injection();
    test_w2_security_fixes();
    test_parse_real_sample_plist();
    printf("muyucore_test passed\n");
    return 0;
}
