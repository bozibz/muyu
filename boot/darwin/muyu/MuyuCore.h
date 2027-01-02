// SPDX-License-Identifier: BSD-2-Clause-Patent
// Freestanding OpenCore-style config.plist parser and boot-time policy engine
// for Xiaomi Pad 7 Pro (muyu) DarwinLoader.
//
// Pure C11 with no heap allocation, no libc headers, and no EDK II headers so
// the exact same translation unit compiles into DarwinLoaderLib and host
// ASan/UBSan test binaries.
#ifndef MUYU_CORE_H
#define MUYU_CORE_H

#ifdef __UINT8_TYPE__
typedef __UINT8_TYPE__  mc_u8;
typedef __UINT16_TYPE__ mc_u16;
typedef __UINT32_TYPE__ mc_u32;
typedef __UINT64_TYPE__ mc_u64;
typedef __SIZE_TYPE__   mc_size;
#else
typedef unsigned char      mc_u8;
typedef unsigned short     mc_u16;
typedef unsigned int       mc_u32;
typedef unsigned long long mc_u64;
typedef unsigned long      mc_size;
#endif

// Standard Apple NVRAM variable GUID used by OpenCore and XNU IONVRAM.
#define MUYU_CORE_APPLE_COMMON_GUID "7C436110-AB2A-4BBB-A880-FE41995C9F82"
#define MUYU_CORE_APPLE_SYSTEM_GUID "40A0DDD2-77F8-4392-B4A3-1E7304206516"
#define MUYU_CORE_EFI_GLOBAL_GUID   "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14"

// Capacity bounds (static storage, zero dynamic allocation).
#define MUYU_CORE_MAX_PLIST_BYTES   (256U * 1024U)
#define MUYU_CORE_MAX_XML_DEPTH     16U
#define MUYU_CORE_MAX_BOOT_ARGS     4096U
#define MUYU_CORE_HEAD_CAP          896U
#define MUYU_CORE_ADT_EXTRA_BYTES   8192U

#define MUYU_CORE_MAX_NVRAM_ADD     48U
#define MUYU_CORE_MAX_NVRAM_DELETE  32U
#define MUYU_CORE_MAX_KEY_LEN       128U
#define MUYU_CORE_MAX_VAL_LEN       512U

#define MUYU_CORE_MAX_DEVPROPS      64U
#define MUYU_CORE_MAX_DEVPATH_LEN   96U
#define MUYU_CORE_MAX_DEVPROP_KEY   32U
#define MUYU_CORE_MAX_DEVPROP_VAL   128U
#define MUYU_CORE_ADT_MAX_DEPTH     32U

#define MUYU_CORE_MAX_BLOCKS        32U
#define MUYU_CORE_MAX_PATCHES       32U
#define MUYU_CORE_MAX_ID_LEN        128U
#define MUYU_CORE_MAX_BASE_LEN      64U
#define MUYU_CORE_MAX_COMMENT_LEN   96U
#define MUYU_CORE_MAX_ARCH_LEN      16U
#define MUYU_CORE_MAX_VER_LEN       16U
#define MUYU_CORE_MAX_PATTERN_LEN   64U
#define MUYU_CORE_MAX_STRATEGY_LEN  16U

#define MUYU_CORE_MAX_PROFILES      8U
#define MUYU_CORE_MAX_PROFILE_NAME  32U
#define MUYU_CORE_MAX_PROFILE_ARGS  512U
#define MUYU_CORE_MAX_PROFILE_DESC  96U

#define MUYU_CORE_SERIAL_LEN        10U
#define MUYU_CORE_MLB_LEN           17U
#define MUYU_CORE_ROM_LEN           6U
#define MUYU_CORE_ECID_LEN          8U

#define MUYU_CORE_MAX_KC_SEGMENTS   64U
#define MUYU_CORE_MAX_APPLIED_LEN   384U
#define MUYU_CORE_MAX_DIAG_ENTRIES  32U
#define MUYU_CORE_MAX_DIAG_TEXT     96U

enum muyu_core_parse_status {
    MC_OK = 0,
    MC_ERR_EMPTY,
    MC_ERR_TOO_LARGE,
    MC_ERR_XML_SYNTAX,
    MC_ERR_ROOT_NOT_DICT,
    MC_ERR_DEPTH_LIMIT,
    MC_ERR_BAD_BASE64,
    MC_ERR_BAD_INT,
    MC_ERR_BAD_TYPE,
    MC_ERR_OVERFLOW,
};

enum muyu_core_patch_status {
    MC_PATCH_APPLIED = 0,
    MC_PATCH_DISABLED,
    MC_PATCH_ARCH_SKIP,
    MC_PATCH_KERNEL_SKIP,
    MC_PATCH_INVALID_SPEC,
    MC_PATCH_ID_NOT_FOUND,
    MC_PATCH_BASE_NOT_FOUND,
    MC_PATCH_NOT_FOUND,
};

enum muyu_core_block_status {
    MC_BLOCK_APPLIED = 0,
    MC_BLOCK_DISABLED,
    MC_BLOCK_ARCH_SKIP,
    MC_BLOCK_KERNEL_SKIP,
    MC_BLOCK_INVALID_SPEC,
    MC_BLOCK_ID_NOT_FOUND,
    MC_BLOCK_NO_PERSONALITIES,
};

enum muyu_core_block_strategy {
    MC_BLOCK_STRATEGY_DISABLE = 0,
    MC_BLOCK_STRATEGY_EXCLUDE = 1,
};

enum muyu_core_identity_source {
    MC_IDENTITY_NONE = 0,
    MC_IDENTITY_IDENTITY_BIN = 1,
    MC_IDENTITY_CONFIG_PLIST = 2,
};

enum muyu_core_devprop_type {
    MC_DEVPROP_DATA = 0,
    MC_DEVPROP_STRING = 1,
    MC_DEVPROP_INTEGER = 2,
    MC_DEVPROP_BOOL = 3,
};

enum muyu_core_devprop_status {
    MC_DEVPROP_APPLIED = 0,
    MC_DEVPROP_CREATED_NODE,
    MC_DEVPROP_INVALID_PATH,
    MC_DEVPROP_INVALID_KEY,
    MC_DEVPROP_ADT_INVALID,
    MC_DEVPROP_NO_SPACE,
    MC_DEVPROP_DEPTH_LIMIT,
};

struct muyu_core_devprop {
    char path[MUYU_CORE_MAX_DEVPATH_LEN];
    char key[MUYU_CORE_MAX_DEVPROP_KEY];
    mc_u8 data[MUYU_CORE_MAX_DEVPROP_VAL];
    mc_u32 len;
    mc_u8 type; // enum muyu_core_devprop_type
};

struct muyu_core_nvram_var {
    char name[MUYU_CORE_MAX_KEY_LEN]; // "GUID:Name" or "Name"
    mc_u8 data[MUYU_CORE_MAX_VAL_LEN];
    mc_u32 len;
};

struct muyu_core_nvram_del {
    char name[MUYU_CORE_MAX_KEY_LEN]; // "GUID:Name" or "Name"
};

struct muyu_core_kernel_block {
    char identifier[MUYU_CORE_MAX_ID_LEN];
    char arch[MUYU_CORE_MAX_ARCH_LEN];
    char comment[MUYU_CORE_MAX_COMMENT_LEN];
    char min_kernel[MUYU_CORE_MAX_VER_LEN];
    char max_kernel[MUYU_CORE_MAX_VER_LEN];
    mc_u8 strategy; // enum muyu_core_block_strategy
    mc_u8 enabled;
};

struct muyu_core_kernel_patch {
    char identifier[MUYU_CORE_MAX_ID_LEN];
    char base[MUYU_CORE_MAX_BASE_LEN];
    char arch[MUYU_CORE_MAX_ARCH_LEN];
    char comment[MUYU_CORE_MAX_COMMENT_LEN];
    char min_kernel[MUYU_CORE_MAX_VER_LEN];
    char max_kernel[MUYU_CORE_MAX_VER_LEN];
    mc_u8 find[MUYU_CORE_MAX_PATTERN_LEN];
    mc_u32 find_len;
    mc_u8 mask[MUYU_CORE_MAX_PATTERN_LEN];
    mc_u32 mask_len;
    mc_u8 replace[MUYU_CORE_MAX_PATTERN_LEN];
    mc_u32 replace_len;
    mc_u8 replace_mask[MUYU_CORE_MAX_PATTERN_LEN];
    mc_u32 replace_mask_len;
    mc_u32 count; // 0 = replace all matches
    mc_u32 limit; // 0 = full target region
    mc_u32 skip;  // skip first N matches
    mc_u8 enabled;
};

struct muyu_core_profile {
    char name[MUYU_CORE_MAX_PROFILE_NAME];
    char boot_args[MUYU_CORE_MAX_PROFILE_ARGS];
    char description[MUYU_CORE_MAX_PROFILE_DESC];
};

struct muyu_core_platform_info {
    mc_u8 present;
    mc_u8 has_ecid;
    mc_u8 has_rom;
    mc_u8 has_serial;
    mc_u8 has_mlb;
    mc_u8 ecid[MUYU_CORE_ECID_LEN];
    mc_u8 rom[MUYU_CORE_ROM_LEN];
    char serial[MUYU_CORE_SERIAL_LEN + 1U];
    char mlb[MUYU_CORE_MLB_LEN + 1U];
};

struct muyu_core_config {
    mc_u8 loaded_from_plist;
    mc_u8 fallback_used;
    enum muyu_core_parse_status parse_status;

    // NVRAM
    char boot_args[MUYU_CORE_MAX_BOOT_ARGS];
    mc_u8 has_boot_args;
    struct muyu_core_nvram_var nvram_add[MUYU_CORE_MAX_NVRAM_ADD];
    mc_u32 nvram_add_count;
    struct muyu_core_nvram_del nvram_del[MUYU_CORE_MAX_NVRAM_DELETE];
    mc_u32 nvram_del_count;

    // Kernel
    struct muyu_core_kernel_block blocks[MUYU_CORE_MAX_BLOCKS];
    mc_u32 block_count;
    struct muyu_core_kernel_patch patches[MUYU_CORE_MAX_PATCHES];
    mc_u32 patch_count;

    // Misc.Boot
    char profile_name[MUYU_CORE_MAX_PROFILE_NAME];
    mc_u32 boot_timeout;
    mc_u8 show_picker;
    char picker_mode[16];

    // Misc.Debug
    mc_u8 dev_proxy;
    mc_u32 debug_level;
    mc_u32 debug_target;

    // Misc.Profiles
    struct muyu_core_profile profiles[MUYU_CORE_MAX_PROFILES];
    mc_u32 profile_count;

    // PlatformInfo.Generic
    struct muyu_core_platform_info platform;

    // DeviceProperties.Add
    struct muyu_core_devprop devprops[MUYU_CORE_MAX_DEVPROPS];
    mc_u32 devprop_count;
};

struct muyu_core_kc_segment {
    mc_u64 address;
    mc_u64 size;
    mc_u64 file_offset;
    mc_u64 file_size;
    mc_u32 protection;
};

struct muyu_core_kc_view {
    mc_u8 *mem;          // Writable loaded KC buffer (starting at base_va)
    mc_size mem_size;    // Kernel span (end - base_va)
    mc_u64 base_va;
    struct muyu_core_kc_segment segments[MUYU_CORE_MAX_KC_SEGMENTS];
    mc_u32 segment_count;
};

struct muyu_core_diag_entry {
    mc_u8 is_patch; // 0 = block, 1 = patch, 2 = devprop
    mc_u8 status;   // muyu_core_patch_status, block_status, or devprop_status
    mc_u32 index;
    mc_u32 replacements;
    char text[MUYU_CORE_MAX_DIAG_TEXT];
};

struct muyu_core_result {
    mc_u8 loaded_from_plist;
    mc_u8 fallback_used;
    enum muyu_core_parse_status parse_status;
    char active_profile[MUYU_CORE_MAX_PROFILE_NAME];
    mc_u8 profile_found;
    mc_u8 dev_proxy;

    mc_u32 ba_added;
    mc_u32 ba_overridden;
    mc_u32 ba_deleted;
    mc_u32 nvram_added;
    mc_u32 nvram_deleted;

    mc_u32 darwin_version; // (major << 16) | (minor << 8) | patch, 0 if unknown
    mc_u32 patches_applied;
    mc_u32 patches_skipped;
    mc_u32 patches_failed;
    mc_u32 total_replacements;

    mc_u32 blocks_applied;
    mc_u32 blocks_skipped;
    mc_u32 blocks_failed;

    mc_u32 devprops_applied;
    mc_u32 devprops_failed;
    mc_u32 devprops_nodes_created;

    enum muyu_core_identity_source identity_source;

    struct muyu_core_diag_entry diags[MUYU_CORE_MAX_DIAG_ENTRIES];
    mc_u32 diag_count;
};

// Populates cfg with built-in safe defaults (three standard profiles:
// Performance, Balanced, Battery; DevProxy=0; empty Kernel.Block/Patch).
void muyu_core_init_defaults(struct muyu_core_config *cfg);

// Parses XML config.plist bytes into cfg. On any error or NULL/empty input,
// cfg is reset to built-in defaults with fallback_used=1 and parse_status set.
// Returns 1 if config.plist parsed cleanly, 0 if built-in defaults were used.
int muyu_core_parse_plist(const mc_u8 *xml, mc_size xml_len, struct muyu_core_config *cfg);

// Helper returning a static ASCII name for parse/patch/block/devprop status codes.
const char *muyu_core_parse_status_str(enum muyu_core_parse_status st);
const char *muyu_core_patch_status_str(enum muyu_core_patch_status st);
const char *muyu_core_block_status_str(enum muyu_core_block_status st);
const char *muyu_core_devprop_status_str(enum muyu_core_devprop_status st);

// Parses "XX.YY.ZZ" kernel version string into (major << 16)|(minor << 8)|patch.
// Empty string writes 0 and returns 1. Invalid strings return 0.
int muyu_core_parse_kernel_version(const char *str, mc_u32 *out);

// Checks whether darwin_ver satisfies optional [min_str, max_str] bounds.
int muyu_core_kernel_version_matches(mc_u32 darwin_ver, const char *min_str, const char *max_str);

// Scans a loaded KC view for "Darwin Kernel Version X.Y.Z". Returns 0 if not found.
mc_u32 muyu_core_detect_darwin_version(const struct muyu_core_kc_view *kc);

// Looks up a profile by name in cfg (case-insensitive). Returns NULL if absent.
const struct muyu_core_profile *muyu_core_find_profile(
    const struct muyu_core_config *cfg,
    const char *name);

// Returns 1 if nvram_del_name is an Apple-GUID boot-arg key deletion entry
// ("<APPLE_COMMON_GUID|APPLE_SYSTEM_GUID>:boot-args:<key>") rather than an
// NVRAM variable deletion name.
int muyu_core_is_boot_args_del_entry(const char *nvram_del_name);

// Applies NVRAM.Delete.<APPLE_COMMON_GUID|APPLE_SYSTEM_GUID> "boot-args:<key>"
// entries in cfg to base, removing matching tokens cleanly without leaving
// extra whitespace. Empty keys, keys containing '=' or whitespace, and the
// reserved "piano-boot-args" key are ignored. Non-existent keys are no-ops.
// Returns 1 on success, 0 if out_cap was insufficient (out remains NUL-terminated).
int muyu_core_apply_boot_args_deletes(
    const char *base,
    const struct muyu_core_config *cfg,
    char *out,
    mc_size out_cap,
    mc_u32 *deleted_count);

// Merges space-separated boot-args tokens: same key in override replaces base
// token in place; new keys are appended; duplicates are collapsed (last wins).
// Deletion syntax in override: "!key" deletes the exact key (flag or key=val)
// from the result (e.g. "!-v", "!vm_compression_limit", "!ca-metal-stats",
// "!piano-dpu-cadence"). Note "-v" is a normal flag, NOT a delete token.
// Bare "!" and malformed "!key=val" tokens are ignored and never emitted.
// Deleting a non-existent key is a no-op. Last token wins per key, so
// "!k k=new" replaces in place while "k=new !k" deletes.
// Rejects/skips "piano-boot-args=*" and "!piano-boot-args" (reserved for ADT tail).
// Returns 1 on success, 0 if out_cap was insufficient (out remains NUL-terminated).
int muyu_core_merge_boot_args_ex(
    const char *base,
    const char *override,
    char *out,
    mc_size out_cap,
    mc_u32 *overridden_count,
    mc_u32 *added_count,
    mc_u32 *deleted_count);

// Wrapper around muyu_core_merge_boot_args_ex with deleted_count == NULL.
int muyu_core_merge_boot_args(
    const char *base,
    const char *override,
    char *out,
    mc_size out_cap,
    mc_u32 *overridden_count,
    mc_u32 *added_count);

// Splits merged boot-args into head (<= head_cap bytes) and optional tail,
// keeping short/high-priority boot tokens in head and overflowing longer or
// driver-specific keys to tail. Returns 1 on success, 0 on overflow.
int muyu_core_split_boot_args(
    const char *merged,
    char *head,
    mc_size head_cap,
    char *tail,
    mc_size tail_cap);

// Applies a single Kernel.Patch entry to a raw byte buffer (exposed for unit tests).
enum muyu_core_patch_status muyu_core_apply_patch_buffer(
    mc_u8 *buf,
    mc_size buf_len,
    const struct muyu_core_kernel_patch *patch,
    mc_u32 *out_replacements);

// Applies all Kernel.Block and Kernel.Patch entries in cfg to the loaded KC view.
// Failing or non-matching entries are skipped safely and logged into res.
void muyu_core_apply_kernel_ops(
    struct muyu_core_kc_view *kc,
    const struct muyu_core_config *cfg,
    struct muyu_core_result *res);

// Injects DeviceProperties.Add entries into an Apple Device Tree buffer by path
// (e.g. "/", "/chosen", "/arm-io/dpu"). Missing intermediate/leaf nodes are
// created under existing ancestors with a NUL-terminated "name" property.
// Each entry is atomic: failure leaves tree and *tlen unchanged for that entry.
// Returns 1 if all entries succeeded, 0 if one or more entries failed.
int muyu_core_apply_device_properties(
    mc_u8 *tree,
    mc_size *tlen,
    mc_size cap,
    const struct muyu_core_config *cfg,
    struct muyu_core_result *res);

// Formats a concise, privacy-safe summary suitable for /chosen/muyucore-applied
// and DBGC checkpoint output. Returns byte length excluding NUL terminator.
mc_size muyu_core_format_applied(
    const struct muyu_core_config *cfg,
    const struct muyu_core_result *res,
    char *out,
    mc_size out_cap);

#endif // MUYU_CORE_H
