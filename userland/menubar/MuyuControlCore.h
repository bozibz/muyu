/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure C11 telemetry parsing, formatting, and Stage 0 mailbox / action plan
 * logic for MuyuControl (Xiaomi Pad 7 Pro / muyu, SM8635).
 * Zero Apple/AppKit/Foundation dependencies so host unit tests compile cleanly.
 */
#ifndef MUYU_CONTROL_CORE_H
#define MUYU_CONTROL_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUYU_CONTROL_MAX_CPUS      8u
#define MUYU_CONTROL_NUM_CLUSTERS  3u  /* SM8635: 0=E (3xA520), 1=P (4xA720), 2=S (1xX4) */
#define MUYU_CONTROL_MAX_ARGV      8u
#define MUYU_CONTROL_DEFAULT_CFG   "/usr/local/bin/muyu-config"
#define MUYU_CONTROL_BOOT_SWITCH   "/usr/local/bin/boot-switch"
#define MUYU_CONTROL_PMSET         "/usr/bin/pmset"
#define MUYU_CONTROL_SYSCTL        "/usr/sbin/sysctl"
#define MUYU_CONTROL_ROTATE_BIN    "/usr/local/libexec/muyu-rotate"
#define MUYU_CONTROL_MAILBOX_SVC   "ErhaiBootMailbox"
#define MUYU_GPU_MAX_MHZ_SYSCTL    "machdep.muyu_gpu_max_mhz"
#define MUYU_GPU_GX_MHZ_SYSCTL     "machdep.muyu_gpu_gx_mhz"
#define MUYU_GPU_TOP_OPP_MHZ       1100u
#define MUYU_BACKLIGHT_CODE_MIN    17
#define MUYU_BACKLIGHT_CODE_MAX    2047
#define MUYU_BATTERY_LIMIT_BIN     "/usr/local/bin/muyu-battery-limit"
#define MUYU_BATTERY_LIMIT_CONFIG  "/Library/Application Support/Muyu/battery-limit.conf"
#define MUYU_BATTERY_LIMIT_PLIST   "/Library/LaunchDaemons/org.muyu.battery-limit.plist"
#define MUYU_BATTERY_LIMIT_DEFAULT_PCT 80u
#define MUYU_TOUCH_KEYBOARD_TOGGLE_NOTIFY "org.muyu.touchkeyboard.toggle"
#define MUYU_ROTATE_PREFS_DOMAIN   "org.muyu.rotate"
#define MUYU_ROTATE_PREFS_LOCK_KEY "Locked"
#define MUYU_ROTATE_PREFS_NOTIFY   "org.muyu.rotate.prefs"

#define MUYU_GPU_CAP_PRESET_COUNT  7u
#define MUYU_REFRESH_PRESET_COUNT  2u  /* 60 Hz, 120 Hz */

typedef enum {
    MUYU_LANG_EN = 0,
    MUYU_LANG_ZH = 1,
} MuyuLang;

typedef enum {
    MUYU_STR_APP_TITLE = 0,
    MUYU_STR_SOC_LABEL,
    MUYU_STR_CPU_LABEL,
    MUYU_STR_TEMPS_LABEL,
    MUYU_STR_GPU_LABEL,
    MUYU_STR_DISPLAY_LABEL,
    MUYU_STR_STORAGE_LABEL,
    MUYU_STR_POWER_LABEL,
    MUYU_STR_BATTERY_LABEL,
    MUYU_STR_BATTERY_LIMIT_80,
    MUYU_STR_L3_OFF_LABEL,
    MUYU_STR_WIFI_LABEL,
    MUYU_STR_PERSIST_LABEL,
    MUYU_STR_PROFILE_LABEL,
    MUYU_STR_REFRESH_RATE,
    MUYU_STR_GPU_FREQ_CAP,
    MUYU_STR_GPU_UNCAPPED,
    MUYU_STR_NIGHT_SHIFT,
    MUYU_STR_TRUE_TONE,
    MUYU_STR_LOCK_ROTATION,
    MUYU_STR_ROTATE_MANUAL,
    MUYU_STR_TOGGLE_OSK,
    MUYU_STR_PROFILE_PERFORMANCE,
    MUYU_STR_PROFILE_BALANCED,
    MUYU_STR_PROFILE_BATTERY,
    MUYU_STR_DEFAULT_BOOT_OS,
    MUYU_STR_DEFAULT_OS_MACOS,
    MUYU_STR_DEFAULT_OS_LINUX,
    MUYU_STR_DEFAULT_OS_ANDROID,
    MUYU_STR_SLEEP_NOW,
    MUYU_STR_REBOOT_MENU,
    MUYU_STR_REBOOT_ANDROID,
    MUYU_STR_REBOOT_FASTBOOT,
    MUYU_STR_QUIT,
    MUYU_STR_UNAVAILABLE,
    MUYU_STR_AC_POWER,
    MUYU_STR_BATTERY_POWER,
    MUYU_STR_UNKNOWN,
    MUYU_STR_COUNT,
} MuyuStringId;

typedef enum {
    MUYU_PROFILE_UNKNOWN = 0,
    MUYU_PROFILE_PERFORMANCE,
    MUYU_PROFILE_BALANCED,
    MUYU_PROFILE_BATTERY,
} MuyuProfile;

typedef enum {
    MUYU_ACTION_REBOOT_ANDROID = 0,
    MUYU_ACTION_REBOOT_FASTBOOT,
    MUYU_ACTION_REBOOT_MENU,
    MUYU_ACTION_SLEEP_NOW,
    MUYU_ACTION_PROFILE_PERFORMANCE,
    MUYU_ACTION_PROFILE_BALANCED,
    MUYU_ACTION_PROFILE_BATTERY,
    MUYU_ACTION_TOGGLE_OSK,
    MUYU_ACTION_DEFAULT_OS_MACOS,
    MUYU_ACTION_DEFAULT_OS_LINUX,
    MUYU_ACTION_DEFAULT_OS_ANDROID,
    MUYU_ACTION_TOGGLE_NIGHT_SHIFT,
    MUYU_ACTION_TOGGLE_TRUE_TONE,
} MuyuAction;

typedef struct {
    bool valid;
    uint32_t valid_count;
    int32_t soc_deci_c;      /* SoC max temperature in deci-degrees C */
    int32_t cpu_deci_c;      /* CPU max temperature in deci-degrees C (INT32_MIN if unavailable) */
    int32_t gpu_deci_c;      /* GPU max temperature in deci-degrees C (INT32_MIN if unavailable) */
    int32_t ddr_deci_c;      /* DDR temperature in deci-degrees C (INT32_MIN if unavailable) */
    int32_t pmic_deci_c;     /* PMIC temperature in deci-degrees C (INT32_MIN if unavailable) */
    int32_t load_mw;         /* SystemLoad in mW (-1 if unavailable) */
    int32_t battery_pct;     /* 0..100 (-1 if unavailable) */
    int32_t ac;              /* 0 = battery, 1 = AC, -1 = unknown */
    bool has_cpu_mhz;        /* true when live_MHz=e/p/s was parsed */
    uint32_t cpu_live_mhz[MUYU_CONTROL_NUM_CLUSTERS];
    bool has_cpu_req_mhz;    /* true when request_MHz=e/p/s was parsed */
    uint32_t cpu_req_mhz[MUYU_CONTROL_NUM_CLUSTERS];
    bool has_cpu_busy;       /* true when busy_valid=1 (or absent) and busy_pct=e/p/s parsed */
    uint32_t cpu_busy_pct[MUYU_CONTROL_NUM_CLUSTERS];
    bool has_gpu_cap;
    uint32_t gpu_cap_level;  /* thermal gpuCap slot level */
    bool has_stage;
    uint32_t thermal_stage;  /* thermal stage */
    MuyuProfile profile;
} MuyuThermalInfo;

typedef struct {
    bool valid;
    uint32_t cpu_count;
    uint64_t l3_off_ns[MUYU_CONTROL_MAX_CPUS];
    uint64_t total_ns[MUYU_CONTROL_MAX_CPUS];
    double l3_off_pct;       /* aggregate l3-off residency % (0..100) */
    bool has_pct;            /* true when l3_off_pct was computed or parsed directly */
} MuyuCpuidleSample;

typedef struct {
    bool valid;
    uint32_t enabled;
    uint32_t attached;
    uint32_t msi_mode;
    uint32_t storm_fallback;
    uint64_t irqs;
    uint64_t empty;
} MuyuWifiIrqInfo;

typedef struct {
    bool valid;
    int32_t percent;         /* 0..100 (-1 if unavailable) */
    int32_t voltage_mv;      /* battery voltage in mV (-1 if unavailable) */
    int32_t ac;              /* 0 = battery, 1 = AC, -1 = unknown */
    int32_t charging;        /* 0/1 (-1 if unknown) */
    int32_t system_load_mw;  /* PowerTelemetryData.SystemLoad in mW (-1 if unavailable) */
} MuyuBatteryInfo;

/* Source/sink describe the tablet's USB role. A source can power a peer
 * even when the battery reports AC disconnected. Signed mW into the cell. */
typedef enum {
    MUYU_POWER_ABSENT, MUYU_POWER_FRESH, MUYU_POWER_INVALID,
    MUYU_POWER_STALE, MUYU_POWER_INCONSISTENT
} MuyuPowerQuality;
typedef struct {
    MuyuPowerQuality quality;
    uint32_t port;
    int32_t input_mw, battery_mw;
    int32_t age_sec;
} MuyuPowerFlow;

typedef struct {
    bool valid;
    uint32_t refresh_hz;     /* PianoDpu piano-dpu-refresh-hz (0 if unavailable) */
    uint64_t refresh_mhz;    /* PianoDpu piano-dpu-refresh-mhz (0 if unavailable) */
    bool has_brightness;
    int32_t brightness_code; /* ErhaiBacklight IODisplayParameters.brightness.value */
    int32_t brightness_min;  /* min code (default 17) */
    int32_t brightness_max;  /* max code (default 2047) */
    int32_t brightness_pct;  /* normalized 0..100% */
} MuyuDisplayInfo;

typedef struct {
    bool valid;
    bool has_direct;
    bool direct;                 /* NativeRamBlock DataStoreDirect */
    bool has_state;
    uint32_t state;              /* NativeRamBlock DataStoreState (1..7) */
    uint64_t required_blocks;    /* NativeRamBlock DataStoreRequiredBlocks (0 if absent) */
    char unavailable[128];       /* NativeRamBlock DataStoreUnavailable reason ("" if absent) */
} MuyuPersistInfo;

/* System Settings-accurate APFS storage usage (decimal GB, 1 GB = 1e9 bytes,
 * sourcing available bytes from NSURLVolumeAvailableCapacityForImportantUsageKey). */
typedef struct {
    bool valid;
    bool important_usage;        /* true when available_bytes came from ImportantUsageKey */
    uint64_t total_bytes;
    uint64_t available_bytes;
    uint64_t used_bytes;
    double used_pct;             /* 0.0..100.0 */
} MuyuStorageInfo;

/* Portable CoreGraphics CGDisplayMode description for refresh-rate mode matching. */
typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t pixel_width;
    uint32_t pixel_height;
    double refresh_hz;
    uint32_t io_flags;
    char pixel_encoding[40];
} MuyuDisplayModeDesc;

typedef struct {
    bool valid;
    bool has_gx_mhz;
    uint32_t gx_mhz;         /* live post-ACD GX clock MHz */
    bool has_vote_level;
    uint32_t vote_level;
    bool has_vote_mhz;
    uint32_t vote_mhz;
    bool has_acd_mode;
    uint32_t acd_mode;
    bool has_busy_pct;
    uint32_t busy_pct;
    bool has_gx_on;
    uint32_t gx_on;          /* 1 = GX awake, 0 = parked/IFPC */
} MuyuGpuGxInfo;

typedef struct {
    bool valid;
    bool enabled;            /* true when charge limit is active (50..99) */
    uint32_t limit_pct;      /* 0 (disabled/100%) or 50..99 */
} MuyuBatteryLimitConfig;

typedef struct {
    bool night_shift_available;
    bool night_shift_enabled;
    bool true_tone_available;
    bool true_tone_enabled;
} MuyuDisplayColorState;

typedef struct {
    bool has_soc;
    double soc_c;
    bool has_cpu_temp;
    double cpu_c;
    bool has_gpu_temp;
    double gpu_c;
    bool has_ddr_temp;
    double ddr_c;
    bool has_pmic_temp;
    double pmic_c;
    bool has_cpu_mhz;
    uint32_t cpu_live_mhz[MUYU_CONTROL_NUM_CLUSTERS];
    bool has_cpu_req_mhz;
    uint32_t cpu_req_mhz[MUYU_CONTROL_NUM_CLUSTERS];
    bool has_cpu_busy;
    uint32_t cpu_busy_pct[MUYU_CONTROL_NUM_CLUSTERS];
    bool has_gpu_cap;
    uint32_t gpu_cap_level;
    bool has_gpu_max_mhz;
    uint32_t gpu_max_mhz;    /* machdep.muyu_gpu_max_mhz (0 = uncapped 1100 MHz) */
    MuyuGpuGxInfo gpu_gx;    /* machdep.muyu_gpu_gx_mhz live clock telemetry */
    bool has_stage;
    uint32_t thermal_stage;
    bool has_load_mw;
    int32_t load_mw;
    bool has_battery_pct;
    int32_t battery_pct;
    bool has_voltage_mv;
    int32_t voltage_mv;
    int32_t ac;              /* 0 = battery, 1 = AC, -1 = unknown */
    MuyuBatteryLimitConfig battery_limit;
    bool has_l3_off;
    double l3_off_pct;
    bool has_wifi;
    uint64_t wifi_irqs;
    uint64_t wifi_empty;
    uint32_t wifi_mode;
    MuyuDisplayInfo display;
    MuyuDisplayColorState display_color;
    MuyuPersistInfo persist;
    MuyuStorageInfo storage;
    bool has_rotate_locked;
    bool rotate_locked;
    MuyuProfile profile;
    MuyuPowerFlow flow;
} MuyuTelemetry;

typedef struct {
    MuyuAction action;
    bool uses_mailbox;
    bool uses_notification;
    bool requires_reboot;
    bool requires_confirm;
    bool requires_admin;
    unsigned stage0_target_id;     /* enum stage0_id when uses_mailbox */
    uint8_t sdam_pair[2];          /* [target, ~target] when uses_mailbox */
    const char *mailbox_service;   /* "ErhaiBootMailbox" when uses_mailbox */
    const char *mailbox_key;       /* "request-next" when uses_mailbox */
    const char *mailbox_value;     /* "android" | "fastboot" | "menu" when uses_mailbox */
    const char *notification_name; /* distributed notification when uses_notification */
    size_t argc;
    const char *argv[MUYU_CONTROL_MAX_ARGV + 1u]; /* NULL-terminated argv */
    const char *summary;
    const char *confirm_detail;    /* optional extra guidance for confirmation alert */
} MuyuActionPlan;

/* Localization helpers */
MuyuLang muyu_detect_lang(const char *locale_tag);
const char *muyu_str(MuyuLang lang, MuyuStringId id);
const char *muyu_profile_name_localized(MuyuProfile profile, MuyuLang lang);

/* Profile helpers */
MuyuProfile muyu_normalize_profile(const char *raw);
const char *muyu_profile_name(MuyuProfile profile);

/* GPU cap & live clock helpers (SM8635 Adreno 735) */
const uint32_t *muyu_gpu_cap_presets(size_t *count_out);
bool muyu_is_valid_gpu_cap_mhz(uint32_t mhz);
bool muyu_parse_gpu_gx_mhz(const char *text, MuyuGpuGxInfo *out);
int muyu_format_gpu_gx_status(const MuyuGpuGxInfo *g, char *buf, size_t cap);
void muyu_telemetry_set_power_flow(MuyuTelemetry *t, int valid, int32_t port,
                                   int64_t input_mw, int64_t battery_mw, int64_t load_mw,
                                   int64_t sample_sec, int64_t now_sec);
int muyu_format_power_flow(const MuyuPowerFlow *flow, MuyuLang lang, char *buf, size_t cap);
int muyu_format_power_watts(int32_t load_mw, char *buf, size_t cap);

/* Persistent 80% battery charge limit helpers */
bool muyu_battery_limit_is_valid_pct(uint32_t pct);
bool muyu_parse_battery_limit_config(const char *text, MuyuBatteryLimitConfig *out);
int muyu_format_battery_limit_config(bool enabled, uint32_t limit_pct, char *buf, size_t cap);
bool muyu_read_battery_limit_file(const char *path, MuyuBatteryLimitConfig *out);
bool muyu_write_battery_limit_file(const char *path, bool enabled, uint32_t limit_pct);
bool muyu_parse_battery_limit_arg(const char *arg, bool *enabled_out, uint32_t *limit_out);
bool muyu_build_battery_limit_action(bool enabled, uint32_t limit_pct,
                                     char arg_buf[], size_t arg_cap,
                                     MuyuActionPlan *out);
int muyu_format_battery_limit_plist(const char *bin_path, const char *config_path,
                                    char *buf, size_t cap);

/* Display, refresh rate, storage & persistence helpers */
int32_t muyu_brightness_pct(int32_t code, int32_t min_code, int32_t max_code);
const uint32_t *muyu_refresh_presets(size_t *count_out);
bool muyu_is_valid_refresh_hz(uint32_t hz);
int muyu_select_display_mode(const MuyuDisplayModeDesc *modes, size_t count,
                             const MuyuDisplayModeDesc *current, uint32_t target_hz);
bool muyu_parse_refresh_arg(const char *arg, uint32_t *hz_out);
bool muyu_storage_compute(uint64_t total_bytes, uint64_t available_bytes,
                          bool important_usage, MuyuStorageInfo *out);
int muyu_format_storage_status(const MuyuStorageInfo *s, char *buf, size_t cap);
const char *muyu_persist_state_name(uint32_t state);
bool muyu_persist_is_volatile(const MuyuPersistInfo *p);
int muyu_format_persist_status(const MuyuPersistInfo *p, char *buf, size_t cap);

/* Sysctl / IORegistry parsers */
bool muyu_parse_thermal(const char *text, MuyuThermalInfo *out);
bool muyu_parse_cpuidle(const char *text, const MuyuCpuidleSample *prev, MuyuCpuidleSample *out);
bool muyu_parse_wifi_irq_stats(const char *text, MuyuWifiIrqInfo *out);

/* Merge raw snapshots into unified display model */
void muyu_telemetry_build(const MuyuThermalInfo *thermal,
                          const MuyuBatteryInfo *battery,
                          const MuyuCpuidleSample *cpuidle,
                          const MuyuWifiIrqInfo *wifi,
                          MuyuTelemetry *out);
void muyu_telemetry_set_extras(MuyuTelemetry *out,
                               bool has_gpu_max_mhz, uint32_t gpu_max_mhz,
                               const MuyuDisplayInfo *display,
                               const MuyuPersistInfo *persist,
                               bool has_rotate_locked, bool rotate_locked);
void muyu_telemetry_set_storage(MuyuTelemetry *out, const MuyuStorageInfo *storage);
void muyu_telemetry_set_gpu_gx(MuyuTelemetry *out, const MuyuGpuGxInfo *gpu_gx);
void muyu_telemetry_set_battery_limit(MuyuTelemetry *out, const MuyuBatteryLimitConfig *limit);
void muyu_telemetry_set_display_color(MuyuTelemetry *out, const MuyuDisplayColorState *color);

/* Formatting */
int muyu_format_menubar_title(const MuyuTelemetry *t, char *buf, size_t cap);
int muyu_format_telemetry_report(const MuyuTelemetry *t, char *buf, size_t cap);
int muyu_format_action_plan(const MuyuActionPlan *plan, char *buf, size_t cap);

/* Stage 0 mailbox encoding & one-click action plan builder */
bool muyu_mailbox_encode_request(unsigned stage0_target_id, uint8_t pair_out[2]);
bool muyu_parse_action_arg(const char *arg, MuyuAction *out);
bool muyu_build_action(MuyuAction action,
                       const char *muyu_config_path,
                       const char *config_plist_path,
                       MuyuActionPlan *out);
bool muyu_build_gpu_cap_action(uint32_t mhz,
                               char arg_buf[], size_t arg_cap,
                               MuyuActionPlan *out);
bool muyu_parse_gpu_cap_arg(const char *arg, uint32_t *mhz_out);

/* Deterministic offline self-test (returns 0 on pass, non-zero on failure). */
int muyu_selftest(char *errbuf, size_t errcap);

#ifdef __cplusplus
}
#endif

#endif /* MUYU_CONTROL_CORE_H */
