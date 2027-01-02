/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure C11 core logic for MuyuControl (Xiaomi Pad 7 Pro / muyu, SM8635).
 * Parses live sysctl lines (machdep.muyu_thermal, machdep.piano_cpuidle[_raw],
 * machdep.piano_wifi_irq_stats), merges AppleSmartBattery properties, formats
 * menu-bar/report strings, and builds safe Stage 0 mailbox + CLI action plans.
 */
#include "MuyuControlCore.h"

#include "../../boot/stage0/handoff.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

static bool parse_i64_strict(const char *s, int64_t *out)
{
    char *end = NULL;
    long long v;

    if (!s || !*s || !out) {
        return false;
    }
    errno = 0;
    v = strtoll(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        return false;
    }
    *out = (int64_t)v;
    return true;
}

static bool parse_u64_strict(const char *s, uint64_t *out)
{
    char *end = NULL;
    unsigned long long v;

    if (!s || !*s || *s == '-' || !out) {
        return false;
    }
    errno = 0;
    v = strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        return false;
    }
    *out = (uint64_t)v;
    return true;
}

static bool parse_double_strict(const char *s, double *out)
{
    char *end = NULL;
    double v;

    if (!s || !*s || !out) {
        return false;
    }
    errno = 0;
    v = strtod(s, &end);
    if (errno != 0 || end == s || *end != '\0' || !isfinite(v)) {
        return false;
    }
    *out = v;
    return true;
}

/* Extract value for a whitespace-delimited key=value token without mutating input. */
static bool kv_find(const char *text, const char *key, char *val_out, size_t val_cap)
{
    const size_t klen = strlen(key);
    const char *p = text;

    if (!text || !key || !val_out || val_cap == 0u) {
        return false;
    }
    while (*p) {
        while (*p && isspace((unsigned char)*p)) {
            ++p;
        }
        if (!*p) {
            break;
        }
        const char *tok_start = p;
        while (*p && !isspace((unsigned char)*p)) {
            ++p;
        }
        const size_t tok_len = (size_t)(p - tok_start);
        if (tok_len > klen + 1u &&
            strncmp(tok_start, key, klen) == 0 &&
            tok_start[klen] == '=') {
            const size_t vlen = tok_len - (klen + 1u);
            if (vlen >= val_cap) {
                return false;
            }
            memcpy(val_out, tok_start + klen + 1u, vlen);
            val_out[vlen] = '\0';
            return true;
        }
    }
    return false;
}

static const char *const kStringsEn[MUYU_STR_COUNT] = {
    [MUYU_STR_APP_TITLE]           = "MuyuControl",
    [MUYU_STR_SOC_LABEL]           = "SoC",
    [MUYU_STR_CPU_LABEL]           = "CPU 3E/4P/1S",
    [MUYU_STR_TEMPS_LABEL]         = "Temps",
    [MUYU_STR_GPU_LABEL]           = "GPU Adreno 735",
    [MUYU_STR_DISPLAY_LABEL]       = "Display",
    [MUYU_STR_STORAGE_LABEL]       = "Storage",
    [MUYU_STR_POWER_LABEL]         = "System Power",
    [MUYU_STR_BATTERY_LABEL]       = "Battery",
    [MUYU_STR_BATTERY_LIMIT_80]    = "80% Battery Charge Limit",
    [MUYU_STR_L3_OFF_LABEL]        = "l3-off",
    [MUYU_STR_WIFI_LABEL]          = "Wi-Fi MBI",
    [MUYU_STR_PERSIST_LABEL]       = "Persistence",
    [MUYU_STR_PROFILE_LABEL]       = "Profile",
    [MUYU_STR_REFRESH_RATE]        = "Display Refresh Rate",
    [MUYU_STR_GPU_FREQ_CAP]        = "GPU Freq Cap",
    [MUYU_STR_GPU_UNCAPPED]        = "Uncapped",
    [MUYU_STR_NIGHT_SHIFT]         = "Night Shift",
    [MUYU_STR_TRUE_TONE]           = "True Tone",
    [MUYU_STR_LOCK_ROTATION]       = "Lock Auto-Rotation",
    [MUYU_STR_ROTATE_MANUAL]       = "Rotate Manually",
    [MUYU_STR_TOGGLE_OSK]          = "Toggle Touch Keyboard",
    [MUYU_STR_PROFILE_PERFORMANCE] = "Profile: Performance",
    [MUYU_STR_PROFILE_BALANCED]    = "Profile: Balanced",
    [MUYU_STR_PROFILE_BATTERY]     = "Profile: Battery",
    [MUYU_STR_DEFAULT_BOOT_OS]     = "Default Boot OS",
    [MUYU_STR_DEFAULT_OS_MACOS]    = "Set Default: macOS",
    [MUYU_STR_DEFAULT_OS_LINUX]    = "Set Default: Linux",
    [MUYU_STR_DEFAULT_OS_ANDROID]  = "Set Default: Android",
    [MUYU_STR_SLEEP_NOW]           = "Sleep Now (s2idle)",
    [MUYU_STR_REBOOT_MENU]         = "Reboot to Boot Menu",
    [MUYU_STR_REBOOT_ANDROID]      = "Reboot to Android",
    [MUYU_STR_REBOOT_FASTBOOT]     = "Reboot to Fastboot",
    [MUYU_STR_QUIT]                = "Quit MuyuControl",
    [MUYU_STR_UNAVAILABLE]         = "Unavailable",
    [MUYU_STR_AC_POWER]            = "AC",
    [MUYU_STR_BATTERY_POWER]       = "Battery",
    [MUYU_STR_UNKNOWN]             = "Unknown",
};

static const char *const kStringsZh[MUYU_STR_COUNT] = {
    [MUYU_STR_APP_TITLE]           = "Muyu \xe6\x8e\xa7\xe5\x88\xb6\xe4\xb8\xad\xe5\xbf\x83",
    [MUYU_STR_SOC_LABEL]           = "SoC \xe6\xb8\xa9\xe5\xba\xa6",
    [MUYU_STR_CPU_LABEL]           = "CPU 3E/4P/1S",
    [MUYU_STR_TEMPS_LABEL]         = "\xe5\x90\x84\xe5\x8c\xba\xe6\xb8\xa9\xe5\xba\xa6",
    [MUYU_STR_GPU_LABEL]           = "GPU Adreno 735",
    [MUYU_STR_DISPLAY_LABEL]       = "\xe6\x98\xbe\xe7\xa4\xba\xe5\xb1\x8f",
    [MUYU_STR_STORAGE_LABEL]       = "\xe5\xad\x98\xe5\x82\xa8\xe7\xa9\xba\xe9\x97\xb4",
    [MUYU_STR_POWER_LABEL]         = "\xe6\x95\xb4\xe6\x9c\xba\xe5\x8a\x9f\xe8\x80\x97",
    [MUYU_STR_BATTERY_LABEL]       = "\xe7\x94\xb5\xe6\xb1\xa0",
    [MUYU_STR_BATTERY_LIMIT_80]    = "80% \xe7\x94\xb5\xe6\xb1\xa0\xe5\x85\x85\xe7\x94\xb5\xe4\xb8\x8a\xe9\x99\x90",
    [MUYU_STR_L3_OFF_LABEL]        = "l3-off \xe6\xb7\xb1\xe7\x9d\xa1",
    [MUYU_STR_WIFI_LABEL]          = "Wi-Fi MBI",
    [MUYU_STR_PERSIST_LABEL]       = "\xe6\x8c\x81\xe4\xb9\x85\xe5\x8c\x96\xe5\xad\x98\xe5\x82\xa8",
    [MUYU_STR_PROFILE_LABEL]       = "\xe6\x80\xa7\xe8\x83\xbd\xe6\xa8\xa1\xe5\xbc\x8f",
    [MUYU_STR_REFRESH_RATE]        = "\xe5\xb1\x8f\xe5\xb9\x95\xe5\x88\xb7\xe6\x96\xb0\xe7\x8e\x87",
    [MUYU_STR_GPU_FREQ_CAP]        = "GPU \xe9\xa2\x91\xe7\x8e\x87\xe4\xb8\x8a\xe9\x99\x90",
    [MUYU_STR_GPU_UNCAPPED]        = "\xe4\xb8\x8d\xe9\x99\x90\xe9\xa2\x91",
    [MUYU_STR_NIGHT_SHIFT]         = "\xe5\xa4\x9c\xe8\xa7\x88 (Night Shift)",
    [MUYU_STR_TRUE_TONE]           = "\xe5\x8e\x9f\xe5\xbd\xa9\xe6\x98\xbe\xe7\xa4\xba (True Tone)",
    [MUYU_STR_LOCK_ROTATION]       = "\xe9\x94\x81\xe5\xae\x9a\xe8\x87\xaa\xe5\x8a\xa8\xe6\x97\x8b\xe8\xbd\xac",
    [MUYU_STR_ROTATE_MANUAL]       = "\xe6\x89\x8b\xe5\x8a\xa8\xe6\x97\x8b\xe8\xbd\xac\xe5\xb1\x8f\xe5\xb9\x95",
    [MUYU_STR_TOGGLE_OSK]          = "\xe5\x88\x87\xe6\x8d\xa2\xe8\xa7\xa6\xe6\x8e\xa7\xe9\x94\xae\xe7\x9b\x98",
    [MUYU_STR_PROFILE_PERFORMANCE] = "\xe6\xa8\xa1\xe5\xbc\x8f\xef\xbc\x9a\xe6\x80\xa7\xe8\x83\xbd",
    [MUYU_STR_PROFILE_BALANCED]    = "\xe6\xa8\xa1\xe5\xbc\x8f\xef\xbc\x9a\xe5\xb9\xb3\xe8\xa1\xa1",
    [MUYU_STR_PROFILE_BATTERY]     = "\xe6\xa8\xa1\xe5\xbc\x8f\xef\xbc\x9a\xe7\xbb\xad\xe8\x88\xaa",
    [MUYU_STR_DEFAULT_BOOT_OS]     = "\xe9\xbb\x98\xe8\xae\xa4\xe5\x90\xaf\xe5\x8a\xa8\xe7\xb3\xbb\xe7\xbb\x9f",
    [MUYU_STR_DEFAULT_OS_MACOS]    = "\xe8\xae\xbe\xe4\xb8\xba\xe9\xbb\x98\xe8\xae\xa4\xef\xbc\x9a" "macOS",
    [MUYU_STR_DEFAULT_OS_LINUX]    = "\xe8\xae\xbe\xe4\xb8\xba\xe9\xbb\x98\xe8\xae\xa4\xef\xbc\x9a" "Linux",
    [MUYU_STR_DEFAULT_OS_ANDROID]  = "\xe8\xae\xbe\xe4\xb8\xba\xe9\xbb\x98\xe8\xae\xa4\xef\xbc\x9a" "Android",
    [MUYU_STR_SLEEP_NOW]           = "\xe7\xab\x8b\xe5\x8d\xb3\xe4\xbc\x91\xe7\x9c\xa0 (s2idle)",
    [MUYU_STR_REBOOT_MENU]         = "\xe9\x87\x8d\xe5\x90\xaf\xe8\x87\xb3\xe5\x90\xaf\xe5\x8a\xa8\xe8\x8f\x9c\xe5\x8d\x95",
    [MUYU_STR_REBOOT_ANDROID]      = "\xe9\x87\x8d\xe5\x90\xaf\xe8\x87\xb3 Android",
    [MUYU_STR_REBOOT_FASTBOOT]     = "\xe9\x87\x8d\xe5\x90\xaf\xe8\x87\xb3 Fastboot",
    [MUYU_STR_QUIT]                = "\xe9\x80\x80\xe5\x87\xba MuyuControl",
    [MUYU_STR_UNAVAILABLE]         = "\xe4\xb8\x8d\xe5\x8f\xaf\xe7\x94\xa8",
    [MUYU_STR_AC_POWER]            = "\xe5\xa4\x96\xe6\x8e\xa5\xe7\x94\xb5\xe6\xba\x90",
    [MUYU_STR_BATTERY_POWER]       = "\xe7\x94\xb5\xe6\xb1\xa0\xe4\xbe\x9b\xe7\x94\xb5",
    [MUYU_STR_UNKNOWN]             = "\xe6\x9c\xaa\xe7\x9f\xa5",
};

MuyuLang muyu_detect_lang(const char *locale_tag)
{
    if (!locale_tag || !*locale_tag) {
        return MUYU_LANG_EN;
    }
    if (strncasecmp(locale_tag, "zh", 2) == 0 &&
        (locale_tag[2] == '\0' || locale_tag[2] == '-' || locale_tag[2] == '_')) {
        return MUYU_LANG_ZH;
    }
    return MUYU_LANG_EN;
}

const char *muyu_str(MuyuLang lang, MuyuStringId id)
{
    if ((unsigned)id >= (unsigned)MUYU_STR_COUNT) {
        return "";
    }
    const char *s = (lang == MUYU_LANG_ZH) ? kStringsZh[id] : kStringsEn[id];
    return s ? s : "";
}

const char *muyu_profile_name_localized(MuyuProfile profile, MuyuLang lang)
{
    if (lang != MUYU_LANG_ZH) {
        return muyu_profile_name(profile);
    }
    switch (profile) {
    case MUYU_PROFILE_PERFORMANCE:
        return "\xe6\x80\xa7\xe8\x83\xbd";
    case MUYU_PROFILE_BALANCED:
        return "\xe5\xb9\xb3\xe8\xa1\xa1";
    case MUYU_PROFILE_BATTERY:
        return "\xe7\xbb\xad\xe8\x88\xaa";
    default:
        return "\xe6\x9c\xaa\xe7\x9f\xa5";
    }
}

MuyuProfile muyu_normalize_profile(const char *raw)
{
    if (!raw || !*raw) {
        return MUYU_PROFILE_UNKNOWN;
    }
    if (strcasecmp(raw, "performance") == 0 || strcmp(raw, "\xe6\x80\xa7\xe8\x83\xbd") == 0) {
        return MUYU_PROFILE_PERFORMANCE;
    }
    if (strcasecmp(raw, "balanced") == 0 || strcmp(raw, "\xe5\xb9\xb3\xe8\xa1\xa1") == 0) {
        return MUYU_PROFILE_BALANCED;
    }
    if (strcasecmp(raw, "battery") == 0 || strcmp(raw, "\xe7\xbb\xad\xe8\x88\xaa") == 0) {
        return MUYU_PROFILE_BATTERY;
    }
    return MUYU_PROFILE_UNKNOWN;
}

const char *muyu_profile_name(MuyuProfile profile)
{
    switch (profile) {
    case MUYU_PROFILE_PERFORMANCE:
        return "Performance";
    case MUYU_PROFILE_BALANCED:
        return "Balanced";
    case MUYU_PROFILE_BATTERY:
        return "Battery";
    default:
        return "Unknown";
    }
}

static bool parse_u32_triplet(const char *s, uint32_t out[MUYU_CONTROL_NUM_CLUSTERS])
{
    const char *p = s;
    if (!s || !out) {
        return false;
    }
    for (size_t i = 0u; i < MUYU_CONTROL_NUM_CLUSTERS; ++i) {
        const char *slash = strchr(p, '/');
        char part[24];
        size_t len;
        uint64_t v = 0;

        if (i + 1u < MUYU_CONTROL_NUM_CLUSTERS) {
            if (!slash) {
                return false;
            }
            len = (size_t)(slash - p);
        } else {
            if (slash) {
                return false;
            }
            len = strlen(p);
        }
        if (len == 0u || len >= sizeof(part)) {
            return false;
        }
        memcpy(part, p, len);
        part[len] = '\0';
        if (!parse_u64_strict(part, &v) || v > UINT32_MAX) {
            return false;
        }
        out[i] = (uint32_t)v;
        if (slash) {
            p = slash + 1;
        }
    }
    return true;
}

static bool parse_temp_deci_c(const char *text, const char *key, int32_t *out)
{
    char val[64];
    int64_t n = 0;
    if (!kv_find(text, key, val, sizeof(val)) || !parse_i64_strict(val, &n)) {
        return false;
    }
    /* Reject sentinel values (e.g. -2049 deciC or uninitialized extremes). */
    if (n < -400 || n > 1500) {
        return false;
    }
    *out = (int32_t)n;
    return true;
}

/* SM8635 Adreno 735 OPP ceiling presets (boards/muyu/board.toml); live OPP clamping
 * semantics 待对照 muyu 实时 FDT/厂商模块核实. */
static const uint32_t kGpuCapPresets[MUYU_GPU_CAP_PRESET_COUNT] = {
    0u, 1000u, 900u, 835u, 684u, 500u, 353u,
};

const uint32_t *muyu_gpu_cap_presets(size_t *count_out)
{
    if (count_out) {
        *count_out = MUYU_GPU_CAP_PRESET_COUNT;
    }
    return kGpuCapPresets;
}

bool muyu_is_valid_gpu_cap_mhz(uint32_t mhz)
{
    for (size_t i = 0u; i < MUYU_GPU_CAP_PRESET_COUNT; ++i) {
        if (kGpuCapPresets[i] == mhz) {
            return true;
        }
    }
    return false;
}

bool muyu_parse_gpu_gx_mhz(const char *text, MuyuGpuGxInfo *out)
{
    char val[64];
    uint64_t u = 0u;
    bool any = false;

    if (!text || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    if (kv_find(text, "gx_mhz", val, sizeof(val)) && parse_u64_strict(val, &u) && u <= 3000u) {
        out->gx_mhz = (uint32_t)u;
        out->has_gx_mhz = true;
        any = true;
    }
    if (kv_find(text, "vote_level", val, sizeof(val)) && parse_u64_strict(val, &u) && u <= 64u) {
        out->vote_level = (uint32_t)u;
        out->has_vote_level = true;
        any = true;
    }
    if (kv_find(text, "vote_mhz", val, sizeof(val)) && parse_u64_strict(val, &u) && u <= 3000u) {
        out->vote_mhz = (uint32_t)u;
        out->has_vote_mhz = true;
        any = true;
    }
    if (kv_find(text, "acd_mode", val, sizeof(val)) && parse_u64_strict(val, &u) && u <= 16u) {
        out->acd_mode = (uint32_t)u;
        out->has_acd_mode = true;
        any = true;
    }
    if (kv_find(text, "busy_pct", val, sizeof(val)) && parse_u64_strict(val, &u) && u <= 100u) {
        out->busy_pct = (uint32_t)u;
        out->has_busy_pct = true;
        any = true;
    }
    if (kv_find(text, "gx_on", val, sizeof(val)) && parse_u64_strict(val, &u) && u <= 1u) {
        out->gx_on = (uint32_t)u;
        out->has_gx_on = true;
        any = true;
    }

    if (!any) {
        /* Plain integer fallback (e.g. "684\n") */
        const char *p = text;
        while (*p && isspace((unsigned char)*p)) {
            ++p;
        }
        size_t len = 0u;
        while (p[len] && !isspace((unsigned char)p[len])) {
            ++len;
        }
        const char *tail = p + len;
        while (*tail && isspace((unsigned char)*tail)) {
            ++tail;
        }
        if (*tail == '\0' && len > 0u && len < sizeof(val)) {
            memcpy(val, p, len);
            val[len] = '\0';
            if (parse_u64_strict(val, &u) && u <= 3000u) {
                out->gx_mhz = (uint32_t)u;
                out->has_gx_mhz = true;
                out->gx_on = (u > 0u) ? 1u : 0u;
                out->has_gx_on = true;
                any = true;
            }
        }
    }

    out->valid = any;
    return any;
}

int muyu_format_gpu_gx_status(const MuyuGpuGxInfo *g, char *buf, size_t cap)
{
    if (!buf || cap == 0u) {
        return -1;
    }
    if (!g || !g->valid || !g->has_gx_mhz) {
        return snprintf(buf, cap, "--");
    }
    if (g->has_gx_on && g->gx_on == 0u) {
        if (g->has_vote_mhz && g->vote_mhz > 0u) {
            return snprintf(buf, cap, "0 MHz (idle, vote %u MHz)", g->vote_mhz);
        }
        return snprintf(buf, cap, "0 MHz (idle)");
    }
    if (g->has_busy_pct) {
        return snprintf(buf, cap, "%u MHz (%u%% busy)", g->gx_mhz, g->busy_pct);
    }
    return snprintf(buf, cap, "%u MHz", g->gx_mhz);
}

int muyu_format_power_watts(int32_t load_mw, char *buf, size_t cap)
{
    if (!buf || cap == 0u) {
        return -1;
    }
    if (load_mw < 0) {
        return snprintf(buf, cap, "--");
    }
    return snprintf(buf, cap, "%.2f W", (double)load_mw / 1000.0);
}

void muyu_telemetry_set_power_flow(MuyuTelemetry *t, int valid, int32_t port,
                                   int64_t input_mw, int64_t battery_mw, int64_t load_mw,
                                   int64_t sample_sec, int64_t now_sec)
{
    if (!t) return;
    t->flow = (MuyuPowerFlow){0};
    /* Older drivers may have only thermal telemetry. Leave it alone. */
    if (valid < 0) return;
    t->has_load_mw = false;
    t->load_mw = -1;
    t->flow.quality = MUYU_POWER_INVALID;
    if (!valid || now_sec <= 0 || sample_sec <= 0) return;
    const int64_t age = now_sec - sample_sec;
    if (age < -1 || age > 15) {
        t->flow.quality = MUYU_POWER_STALE;
        return;
    }
    /* Bound the fields before subtraction, including malformed CFNumbers.
     * A clamped zero during partial USB metering cannot imply 0 W. */
    if (input_mw < 0 || input_mw > 150000 || battery_mw < -150000 ||
        battery_mw > 150000 || load_mw <= 0 || load_mw > 150000) return;
    t->flow.quality = MUYU_POWER_INCONSISTENT;
    if (input_mw - battery_mw != load_mw || port < 0 || port > 3) return;
    if ((port == 1 || port == 3) && (input_mw || t->ac == 1)) return;
    if (port == 2 && (t->ac == 0 || !input_mw)) return;
    t->flow = (MuyuPowerFlow){MUYU_POWER_FRESH, (uint32_t)port, (int32_t)input_mw,
                              (int32_t)battery_mw, age < 0 ? 0 : (int32_t)age};
    t->has_load_mw = true;
    t->load_mw = (int32_t)load_mw;
}

int muyu_format_power_flow(const MuyuPowerFlow *flow, MuyuLang lang, char *buf, size_t cap)
{
    if (!flow || !buf || !cap) return -1;
    const bool zh = lang == MUYU_LANG_ZH;
    switch (flow->quality) {
        case MUYU_POWER_ABSENT: return snprintf(buf, cap, "%s", zh ? "供电详情暂不可用" : "Power details unavailable");
        case MUYU_POWER_STALE: return snprintf(buf, cap, "%s", zh ? "电源读数已过期" : "Stale power sample");
        case MUYU_POWER_INCONSISTENT:
            return snprintf(buf, cap, "%s", zh ? "供电方向与功率不一致" : "Inconsistent power readings");
        case MUYU_POWER_FRESH: break;
        default: return snprintf(buf, cap, "%s", zh ? "电源读数无效" : "Invalid power sample");
    }
    const char *cell = flow->battery_mw > 0 ? (zh ? "电池充入" : "Battery charging")
                      : flow->battery_mw < 0 ? (zh ? "电池放电" : "Battery discharging")
                                              : (zh ? "电池净功率" : "Net battery");
    char origin[80];
    switch (flow->port) {
        case 1: snprintf(origin, sizeof origin, "%s", zh ? "仅电池" : "Battery only"); break;
        case 2: snprintf(origin, sizeof origin, "%s %.2f W", zh ? "USB 输入" : "USB input", flow->input_mw/1000.0); break;
        case 3: snprintf(origin, sizeof origin, "%s", zh ? "USB 对外供电" : "USB supplying power"); break;
        default: snprintf(origin, sizeof origin, "%s", zh ? "USB 方向未知" : "USB role unknown"); break;
    }
    return snprintf(buf, cap, "%s · %s %.2f W · %d %s", origin, cell,
                    fabs(flow->battery_mw / 1000.0), flow->age_sec, zh ? "秒前" : "s ago");
}

bool muyu_battery_limit_is_valid_pct(uint32_t pct)
{
    return pct == 0u || (pct >= 50u && pct <= 100u);
}

bool muyu_parse_battery_limit_config(const char *text, MuyuBatteryLimitConfig *out)
{
    char line[256];
    const char *p = text;
    bool found = false;
    uint32_t pct = 0u;

    if (!text || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    while (*p) {
        size_t len = 0u;
        while (p[len] && p[len] != '\n' && p[len] != '\r') {
            if (len + 1u < sizeof(line)) {
                line[len] = p[len];
            }
            ++len;
        }
        line[(len < sizeof(line)) ? len : (sizeof(line) - 1u)] = '\0';
        p += len;
        while (*p == '\n' || *p == '\r') {
            ++p;
        }

        char *s = line;
        while (*s && isspace((unsigned char)*s)) {
            ++s;
        }
        if (*s == '\0' || *s == '#') {
            continue;
        }
        char *end = s + strlen(s);
        while (end > s && isspace((unsigned char)end[-1])) {
            *--end = '\0';
        }

        const char *val = s;
        if (strncasecmp(s, "limit=", 6) == 0) {
            val = s + 6;
        } else if (strncasecmp(s, "charge_limit=", 13) == 0) {
            val = s + 13;
        } else if (strcasecmp(s, "off") == 0 || strcasecmp(s, "disabled") == 0) {
            val = "0";
        } else if (strcasecmp(s, "on") == 0 || strcasecmp(s, "enabled") == 0) {
            val = "80";
        }

        uint64_t u = 0u;
        if (!parse_u64_strict(val, &u) || u > UINT32_MAX || !muyu_battery_limit_is_valid_pct((uint32_t)u)) {
            return false;
        }
        pct = (uint32_t)u;
        found = true;
    }

    if (!found) {
        return false;
    }
    out->valid = true;
    if (pct == 0u || pct == 100u) {
        out->enabled = false;
        out->limit_pct = 0u;
    } else {
        out->enabled = true;
        out->limit_pct = pct;
    }
    return true;
}

int muyu_format_battery_limit_config(bool enabled, uint32_t limit_pct, char *buf, size_t cap)
{
    if (!buf || cap == 0u) {
        return -1;
    }
    uint32_t effective = 0u;
    if (enabled) {
        effective = (limit_pct == 0u) ? MUYU_BATTERY_LIMIT_DEFAULT_PCT : limit_pct;
        if (effective < 50u || effective > 99u) {
            return -1;
        }
    }
    return snprintf(buf, cap,
                    "# MuyuControl persistent battery charge limit (0 = off, 50..99 = cap %%)\n"
                    "limit=%u\n",
                    effective);
}

bool muyu_read_battery_limit_file(const char *path, MuyuBatteryLimitConfig *out)
{
    FILE *fp = NULL;
    char buf[512];
    size_t n = 0u;

    if (!path || !*path || !out) {
        return false;
    }
    fp = fopen(path, "r");
    if (!fp) {
        return false;
    }
    n = fread(buf, 1u, sizeof(buf) - 1u, fp);
    fclose(fp);
    buf[n] = '\0';
    return muyu_parse_battery_limit_config(buf, out);
}

bool muyu_write_battery_limit_file(const char *path, bool enabled, uint32_t limit_pct)
{
    char content[256];
    char tmp_path[1024];
    int n = 0;
    FILE *fp = NULL;

    if (!path || !*path) {
        return false;
    }
    n = muyu_format_battery_limit_config(enabled, limit_pct, content, sizeof(content));
    if (n <= 0 || (size_t)n >= sizeof(content)) {
        return false;
    }
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld", path, (long)getpid()) >= (int)sizeof(tmp_path)) {
        return false;
    }
    fp = fopen(tmp_path, "w");
    if (!fp) {
        return false;
    }
    if (fwrite(content, 1u, (size_t)n, fp) != (size_t)n || fflush(fp) != 0 || fsync(fileno(fp)) != 0) {
        fclose(fp);
        (void)unlink(tmp_path);
        return false;
    }
    if (fclose(fp) != 0) {
        (void)unlink(tmp_path);
        return false;
    }
    if (rename(tmp_path, path) != 0) {
        (void)unlink(tmp_path);
        return false;
    }
    return true;
}

bool muyu_parse_battery_limit_arg(const char *arg, bool *enabled_out, uint32_t *limit_out)
{
    uint64_t u = 0u;
    if (!arg || !enabled_out || !limit_out || strncasecmp(arg, "battery-limit:", 14) != 0) {
        return false;
    }
    const char *v = arg + 14;
    if (strcasecmp(v, "on") == 0) {
        *enabled_out = true;
        *limit_out = MUYU_BATTERY_LIMIT_DEFAULT_PCT;
        return true;
    }
    if (strcasecmp(v, "off") == 0) {
        *enabled_out = false;
        *limit_out = 0u;
        return true;
    }
    if (!parse_u64_strict(v, &u) || u > UINT32_MAX || !muyu_battery_limit_is_valid_pct((uint32_t)u)) {
        return false;
    }
    if (u == 0u || u == 100u) {
        *enabled_out = false;
        *limit_out = 0u;
    } else {
        *enabled_out = true;
        *limit_out = (uint32_t)u;
    }
    return true;
}

bool muyu_build_battery_limit_action(bool enabled, uint32_t limit_pct,
                                     char arg_buf[], size_t arg_cap,
                                     MuyuActionPlan *out)
{
    uint32_t effective = 0u;
    if (!arg_buf || arg_cap == 0u || !out) {
        return false;
    }
    if (enabled) {
        effective = (limit_pct == 0u) ? MUYU_BATTERY_LIMIT_DEFAULT_PCT : limit_pct;
        if (effective < 50u || effective > 99u) {
            return false;
        }
    }
    int n = snprintf(arg_buf, arg_cap, "%u", effective);
    if (n < 0 || (size_t)n >= arg_cap) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->requires_admin = true;
    out->argv[0] = MUYU_BATTERY_LIMIT_BIN;
    out->argv[1] = arg_buf;
    out->argc = 2u;
    out->summary = enabled ? "Enable persistent battery charge limit (muyu-battery-limit)"
                           : "Disable battery charge limit (charge to 100%)";
    return true;
}

int muyu_format_battery_limit_plist(const char *bin_path, const char *config_path,
                                    char *buf, size_t cap)
{
    const char *bin = (bin_path && bin_path[0]) ? bin_path : MUYU_BATTERY_LIMIT_BIN;
    const char *cfg = (config_path && config_path[0]) ? config_path : MUYU_BATTERY_LIMIT_CONFIG;

    if (!buf || cap == 0u) {
        return -1;
    }
    return snprintf(
        buf, cap,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "    <key>Label</key>\n"
        "    <string>org.muyu.battery-limit</string>\n"
        "    <key>ProgramArguments</key>\n"
        "    <array>\n"
        "        <string>/bin/sh</string>\n"
        "        <string>-c</string>\n"
        "        <string>if [ -f '%s' ]; then "
        "lim=$(sed -n 's/^limit=\\([0-9][0-9]*\\)$/\\1/p' '%s' | tail -n 1); "
        "if [ -n \"$lim\" ]; then exec '%s' \"$lim\"; fi; fi</string>\n"
        "    </array>\n"
        "    <key>RunAtLoad</key>\n"
        "    <true/>\n"
        "</dict>\n"
        "</plist>\n",
        cfg, cfg, bin);
}

int32_t muyu_brightness_pct(int32_t code, int32_t min_code, int32_t max_code)
{
    if (max_code <= min_code) {
        return -1;
    }
    if (code <= min_code) {
        return 0;
    }
    if (code >= max_code) {
        return 100;
    }
    const int64_t num = (int64_t)(code - min_code) * 100;
    const int64_t den = (int64_t)(max_code - min_code);
    return (int32_t)((num + den / 2) / den);
}

static const uint32_t kRefreshPresets[MUYU_REFRESH_PRESET_COUNT] = {
    60u, 120u,
};

const uint32_t *muyu_refresh_presets(size_t *count_out)
{
    if (count_out) {
        *count_out = MUYU_REFRESH_PRESET_COUNT;
    }
    return kRefreshPresets;
}

bool muyu_is_valid_refresh_hz(uint32_t hz)
{
    for (size_t i = 0u; i < MUYU_REFRESH_PRESET_COUNT; ++i) {
        if (kRefreshPresets[i] == hz) {
            return true;
        }
    }
    return false;
}

bool muyu_parse_refresh_arg(const char *arg, uint32_t *hz_out)
{
    uint64_t v = 0u;
    if (!arg || !hz_out || strncasecmp(arg, "refresh:", 8) != 0) {
        return false;
    }
    if (!parse_u64_strict(arg + 8, &v) || v > UINT32_MAX || !muyu_is_valid_refresh_hz((uint32_t)v)) {
        return false;
    }
    *hz_out = (uint32_t)v;
    return true;
}

int muyu_select_display_mode(const MuyuDisplayModeDesc *modes, size_t count,
                             const MuyuDisplayModeDesc *current, uint32_t target_hz)
{
    int best_idx = -1;
    double best_diff = 1e9;
    bool best_flags_match = false;

    if (!modes || count == 0u || !current || target_hz == 0u) {
        return -1;
    }
    for (size_t i = 0u; i < count; ++i) {
        const MuyuDisplayModeDesc *m = &modes[i];
        if (m->width != current->width || m->height != current->height) {
            continue;
        }
        if (current->pixel_width > 0u && current->pixel_height > 0u &&
            (m->pixel_width != current->pixel_width || m->pixel_height != current->pixel_height)) {
            continue;
        }
        if (current->pixel_encoding[0] != '\0' && m->pixel_encoding[0] != '\0' &&
            strcmp(current->pixel_encoding, m->pixel_encoding) != 0) {
            continue;
        }
        if (!isfinite(m->refresh_hz) || m->refresh_hz <= 0.0) {
            continue;
        }
        const double diff = fabs(m->refresh_hz - (double)target_hz);
        if (diff > 1.5) {
            continue;
        }
        const bool flags_match = (m->io_flags == current->io_flags);
        if (best_idx < 0 ||
            diff + 1e-6 < best_diff ||
            (fabs(diff - best_diff) <= 1e-6 && flags_match && !best_flags_match)) {
            best_idx = (int)i;
            best_diff = diff;
            best_flags_match = flags_match;
        }
    }
    return best_idx;
}

bool muyu_storage_compute(uint64_t total_bytes, uint64_t available_bytes,
                          bool important_usage, MuyuStorageInfo *out)
{
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (total_bytes == 0u) {
        return false;
    }
    if (available_bytes > total_bytes) {
        available_bytes = total_bytes;
    }
    const uint64_t used = total_bytes - available_bytes;
    double pct = 100.0 * (double)used / (double)total_bytes;
    if (pct < 0.0) pct = 0.0;
    if (pct > 100.0) pct = 100.0;

    out->valid = true;
    out->important_usage = important_usage;
    out->total_bytes = total_bytes;
    out->available_bytes = available_bytes;
    out->used_bytes = used;
    out->used_pct = pct;
    return true;
}

static void format_decimal_size(uint64_t bytes, char *buf, size_t cap)
{
    /* macOS System Settings & Finder use decimal units (1 GB = 10^9 B, 1 TB = 10^12 B). */
    const double gb = (double)bytes / 1000000000.0;
    if (gb >= 1000.0) {
        snprintf(buf, cap, "%.2f TB", gb / 1000.0);
    } else {
        snprintf(buf, cap, "%.1f GB", gb);
    }
}

int muyu_format_storage_status(const MuyuStorageInfo *s, char *buf, size_t cap)
{
    char used_s[24];
    char total_s[24];
    char avail_s[24];

    if (!buf || cap == 0u) {
        return -1;
    }
    if (!s || !s->valid || s->total_bytes == 0u) {
        return snprintf(buf, cap, "--");
    }
    format_decimal_size(s->used_bytes, used_s, sizeof(used_s));
    format_decimal_size(s->total_bytes, total_s, sizeof(total_s));
    format_decimal_size(s->available_bytes, avail_s, sizeof(avail_s));
    return snprintf(buf, cap, "%s / %s (%.1f%% used, %s avail)",
                    used_s, total_s, s->used_pct, avail_s);
}

const char *muyu_persist_state_name(uint32_t state)
{
    switch (state) {
    case 1u: return "blank";
    case 2u: return "resumed";
    case 3u: return "fresh";
    case 4u: return "failed/volatile";
    case 6u: return "readonly";
    case 7u: return "kept";
    default: return "unknown";
    }
}

bool muyu_persist_is_volatile(const MuyuPersistInfo *p)
{
    if (!p || !p->valid) {
        return false;
    }
    if (p->has_direct && !p->direct) {
        return true;
    }
    if (p->has_state && (p->state == 4u || p->state == 7u)) {
        return true;
    }
    if (p->unavailable[0] != '\0') {
        return true;
    }
    return false;
}

int muyu_format_persist_status(const MuyuPersistInfo *p, char *buf, size_t cap)
{
    if (!buf || cap == 0u) {
        return -1;
    }
    if (!p || !p->valid) {
        return snprintf(buf, cap, "unknown");
    }
    if (muyu_persist_is_volatile(p)) {
        if (p->unavailable[0] != '\0') {
            if (p->has_state) {
                return snprintf(buf, cap, "VOLATILE (state=%u %s) - %s",
                                p->state, muyu_persist_state_name(p->state), p->unavailable);
            }
            return snprintf(buf, cap, "VOLATILE - %s", p->unavailable);
        }
        if (p->has_state) {
            return snprintf(buf, cap, "VOLATILE (state=%u %s)",
                            p->state, muyu_persist_state_name(p->state));
        }
        return snprintf(buf, cap, "VOLATILE (RAM only)");
    }
    if (p->has_direct && p->direct) {
        if (p->has_state) {
            return snprintf(buf, cap, "OK (direct, %s)", muyu_persist_state_name(p->state));
        }
        return snprintf(buf, cap, "OK (direct)");
    }
    if (p->has_state) {
        return snprintf(buf, cap, "state=%u (%s)", p->state, muyu_persist_state_name(p->state));
    }
    return snprintf(buf, cap, "unknown");
}

bool muyu_parse_thermal(const char *text, MuyuThermalInfo *out)
{
    char val[64];
    int64_t n = 0;
    uint64_t u = 0;
    bool any = false;
    bool has_busy_valid = false;
    bool busy_valid = true;

    if (!text || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->soc_deci_c = INT32_MIN;
    out->cpu_deci_c = INT32_MIN;
    out->gpu_deci_c = INT32_MIN;
    out->ddr_deci_c = INT32_MIN;
    out->pmic_deci_c = INT32_MIN;
    out->load_mw = -1;
    out->battery_pct = -1;
    out->ac = -1;
    out->profile = MUYU_PROFILE_UNKNOWN;

    if (kv_find(text, "valid", val, sizeof(val)) && parse_u64_strict(val, &u)) {
        out->valid_count = (uint32_t)u;
        any = true;
    }
    if (parse_temp_deci_c(text, "soc", &out->soc_deci_c)) {
        any = true;
    }
    if (parse_temp_deci_c(text, "cpu", &out->cpu_deci_c)) {
        any = true;
    }
    if (parse_temp_deci_c(text, "gpu", &out->gpu_deci_c)) {
        any = true;
    }
    if (parse_temp_deci_c(text, "ddr", &out->ddr_deci_c)) {
        any = true;
    }
    /* SM8635 PMIC thermal zone calibration 待对照 muyu 实时 FDT/厂商模块核实. */
    if (parse_temp_deci_c(text, "pmic", &out->pmic_deci_c)) {
        any = true;
    }
    if (kv_find(text, "load_mW", val, sizeof(val)) && parse_i64_strict(val, &n)) {
        if (n >= 0 && n <= 200000) {
            out->load_mw = (int32_t)n;
            any = true;
        }
    }
    if (kv_find(text, "percent", val, sizeof(val)) && parse_i64_strict(val, &n)) {
        if (n >= 0 && n <= 100) {
            out->battery_pct = (int32_t)n;
            any = true;
        }
    }
    if (kv_find(text, "ac", val, sizeof(val)) && parse_i64_strict(val, &n)) {
        if (n == 0 || n == 1) {
            out->ac = (int32_t)n;
            any = true;
        }
    }
    if (kv_find(text, "gpuCap", val, sizeof(val)) && parse_u64_strict(val, &u) && u <= 32u) {
        out->gpu_cap_level = (uint32_t)u;
        out->has_gpu_cap = true;
        any = true;
    }
    if (kv_find(text, "stage", val, sizeof(val)) && parse_u64_strict(val, &u) && u <= 32u) {
        out->thermal_stage = (uint32_t)u;
        out->has_stage = true;
        any = true;
    }
    if (kv_find(text, "live_MHz", val, sizeof(val)) && parse_u32_triplet(val, out->cpu_live_mhz)) {
        out->has_cpu_mhz = true;
        any = true;
    }
    if (kv_find(text, "request_MHz", val, sizeof(val)) && parse_u32_triplet(val, out->cpu_req_mhz)) {
        out->has_cpu_req_mhz = true;
        any = true;
    }
    if (kv_find(text, "busy_valid", val, sizeof(val)) && parse_u64_strict(val, &u)) {
        has_busy_valid = true;
        busy_valid = (u != 0u);
    }
    if ((!has_busy_valid || busy_valid) &&
        kv_find(text, "busy_pct", val, sizeof(val)) &&
        parse_u32_triplet(val, out->cpu_busy_pct)) {
        bool ok = true;
        for (size_t i = 0u; i < MUYU_CONTROL_NUM_CLUSTERS; ++i) {
            if (out->cpu_busy_pct[i] > 100u) {
                ok = false;
                break;
            }
        }
        if (ok) {
            out->has_cpu_busy = true;
            any = true;
        }
    }
    if (kv_find(text, "profile", val, sizeof(val))) {
        MuyuProfile p = muyu_normalize_profile(val);
        if (p != MUYU_PROFILE_UNKNOWN) {
            out->profile = p;
            any = true;
        }
    }
    out->valid = any;
    return any;
}

static bool parse_cpuidle_raw_line(const char *line, MuyuCpuidleSample *out)
{
    char val[64];
    uint64_t cpu_id = 0;
    const char *p = line;
    uint64_t sum_ns = 0;
    uint64_t l3_ns = 0;
    bool saw_state = false;
    bool saw_l3 = false;

    if (!kv_find(line, "cpu", val, sizeof(val)) || !parse_u64_strict(val, &cpu_id)) {
        return false;
    }
    if (cpu_id >= MUYU_CONTROL_MAX_CPUS) {
        return false;
    }

    /* Walk sequential state=<name> ... ns=<u64> segments on the same line. */
    while ((p = strstr(p, "state=")) != NULL) {
        const char *name_start = p + 6;
        const char *name_end = name_start;
        char state_name[32];
        size_t nlen;

        while (*name_end && !isspace((unsigned char)*name_end)) {
            ++name_end;
        }
        nlen = (size_t)(name_end - name_start);
        if (nlen == 0u || nlen >= sizeof(state_name)) {
            p = name_end;
            continue;
        }
        memcpy(state_name, name_start, nlen);
        state_name[nlen] = '\0';

        const char *seg_end = strstr(name_end, "state=");
        const char *ns_pos = strstr(name_end, "ns=");
        if (ns_pos && (!seg_end || ns_pos < seg_end)) {
            const char *vstart = ns_pos + 3;
            const char *vend = vstart;
            char ns_str[32];
            uint64_t ns_val = 0;
            while (*vend && !isspace((unsigned char)*vend)) {
                ++vend;
            }
            size_t vlen = (size_t)(vend - vstart);
            if (vlen > 0u && vlen < sizeof(ns_str)) {
                memcpy(ns_str, vstart, vlen);
                ns_str[vlen] = '\0';
                if (parse_u64_strict(ns_str, &ns_val)) {
                    sum_ns += ns_val;
                    saw_state = true;
                    if (strcmp(state_name, "l3-off") == 0) {
                        l3_ns = ns_val;
                        saw_l3 = true;
                    }
                }
            }
        }
        p = name_end;
    }

    if (!saw_state) {
        return false;
    }
    if (saw_l3) {
        out->l3_off_ns[cpu_id] = l3_ns;
    }
    out->total_ns[cpu_id] = sum_ns;
    if ((uint32_t)(cpu_id + 1u) > out->cpu_count) {
        out->cpu_count = (uint32_t)(cpu_id + 1u);
    }
    return true;
}

static bool parse_cpuidle_text_line(const char *line, double *pct_sum, uint32_t *pct_count)
{
    /* Legacy format: "cpu0 ... state l3-off entries 12 residency 15.0% (...)" */
    if (strncmp(line, "cpu", 3) != 0 || !isdigit((unsigned char)line[3])) {
        return false;
    }
    const char *p = strstr(line, "state l3-off ");
    if (!p) {
        return false;
    }
    const char *r = strstr(p, "residency ");
    if (!r) {
        return false;
    }
    r += 10;
    const char *end = r;
    char num[32];
    double pct = 0.0;

    while (*end && (isdigit((unsigned char)*end) || *end == '.')) {
        ++end;
    }
    size_t nlen = (size_t)(end - r);
    if (nlen == 0u || nlen >= sizeof(num)) {
        return false;
    }
    memcpy(num, r, nlen);
    num[nlen] = '\0';
    if (!parse_double_strict(num, &pct) || pct < 0.0 || pct > 100.0) {
        return false;
    }
    *pct_sum += pct;
    (*pct_count)++;
    return true;
}

bool muyu_parse_cpuidle(const char *text, const MuyuCpuidleSample *prev, MuyuCpuidleSample *out)
{
    char line[512];
    const char *p = text;
    bool parsed_raw = false;
    double text_pct_sum = 0.0;
    uint32_t text_pct_count = 0u;

    if (!text || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    while (*p) {
        size_t len = 0u;
        while (p[len] && p[len] != '\n' && p[len] != '\r') {
            if (len + 1u < sizeof(line)) {
                line[len] = p[len];
            }
            ++len;
        }
        line[(len < sizeof(line)) ? len : (sizeof(line) - 1u)] = '\0';
        p += len;
        while (*p == '\n' || *p == '\r') {
            ++p;
        }
        if (line[0] == '\0') {
            continue;
        }
        if (parse_cpuidle_raw_line(line, out)) {
            parsed_raw = true;
        } else {
            (void)parse_cpuidle_text_line(line, &text_pct_sum, &text_pct_count);
        }
    }

    if (parsed_raw) {
        out->valid = true;
        uint64_t num = 0u;
        uint64_t den = 0u;
        bool use_delta = (prev && prev->valid && prev->cpu_count > 0u);
        for (uint32_t i = 0u; i < out->cpu_count; ++i) {
            if (use_delta && i < prev->cpu_count) {
                if (out->total_ns[i] < prev->total_ns[i] || out->l3_off_ns[i] < prev->l3_off_ns[i]) {
                    /* Counter reset: fall back to cumulative totals. */
                    use_delta = false;
                    num = 0u;
                    den = 0u;
                    break;
                }
                num += out->l3_off_ns[i] - prev->l3_off_ns[i];
                den += out->total_ns[i] - prev->total_ns[i];
            }
        }
        if (!use_delta) {
            for (uint32_t i = 0u; i < out->cpu_count; ++i) {
                num += out->l3_off_ns[i];
                den += out->total_ns[i];
            }
        }
        if (den > 0u) {
            double pct = 100.0 * (double)num / (double)den;
            if (pct < 0.0) {
                pct = 0.0;
            }
            if (pct > 100.0) {
                pct = 100.0;
            }
            out->l3_off_pct = pct;
            out->has_pct = true;
        }
        return true;
    }

    if (text_pct_count > 0u) {
        out->valid = true;
        out->cpu_count = text_pct_count;
        out->l3_off_pct = text_pct_sum / (double)text_pct_count;
        out->has_pct = true;
        return true;
    }
    return false;
}

bool muyu_parse_wifi_irq_stats(const char *text, MuyuWifiIrqInfo *out)
{
    char val[64];
    uint64_t u = 0;
    bool any = false;

    if (!text || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    if (kv_find(text, "enabled", val, sizeof(val)) && parse_u64_strict(val, &u)) {
        out->enabled = (uint32_t)u;
        any = true;
    }
    if (kv_find(text, "attached", val, sizeof(val)) && parse_u64_strict(val, &u)) {
        out->attached = (uint32_t)u;
        any = true;
    }
    if (kv_find(text, "irqs", val, sizeof(val)) && parse_u64_strict(val, &u)) {
        out->irqs = u;
        any = true;
    }
    if (kv_find(text, "empty", val, sizeof(val)) && parse_u64_strict(val, &u)) {
        out->empty = u;
        any = true;
    }
    if (kv_find(text, "storm_fallback", val, sizeof(val)) && parse_u64_strict(val, &u)) {
        out->storm_fallback = (uint32_t)u;
        any = true;
    }
    if (kv_find(text, "msi_mode", val, sizeof(val)) && parse_u64_strict(val, &u)) {
        out->msi_mode = (uint32_t)u;
        any = true;
    } else if (kv_find(text, "mode", val, sizeof(val)) && parse_u64_strict(val, &u)) {
        out->msi_mode = (uint32_t)u;
        any = true;
    }
    out->valid = any;
    return any;
}

void muyu_telemetry_build(const MuyuThermalInfo *thermal,
                          const MuyuBatteryInfo *battery,
                          const MuyuCpuidleSample *cpuidle,
                          const MuyuWifiIrqInfo *wifi,
                          MuyuTelemetry *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->ac = -1;
    out->profile = MUYU_PROFILE_UNKNOWN;

    if (thermal && thermal->valid) {
        if (thermal->soc_deci_c != INT32_MIN) {
            out->has_soc = true;
            out->soc_c = (double)thermal->soc_deci_c / 10.0;
        }
        if (thermal->cpu_deci_c != INT32_MIN) {
            out->has_cpu_temp = true;
            out->cpu_c = (double)thermal->cpu_deci_c / 10.0;
        }
        if (thermal->gpu_deci_c != INT32_MIN) {
            out->has_gpu_temp = true;
            out->gpu_c = (double)thermal->gpu_deci_c / 10.0;
        }
        if (thermal->ddr_deci_c != INT32_MIN) {
            out->has_ddr_temp = true;
            out->ddr_c = (double)thermal->ddr_deci_c / 10.0;
        }
        if (thermal->pmic_deci_c != INT32_MIN) {
            out->has_pmic_temp = true;
            out->pmic_c = (double)thermal->pmic_deci_c / 10.0;
        }
        if (thermal->has_cpu_mhz) {
            out->has_cpu_mhz = true;
            memcpy(out->cpu_live_mhz, thermal->cpu_live_mhz, sizeof(out->cpu_live_mhz));
        }
        if (thermal->has_cpu_req_mhz) {
            out->has_cpu_req_mhz = true;
            memcpy(out->cpu_req_mhz, thermal->cpu_req_mhz, sizeof(out->cpu_req_mhz));
        }
        if (thermal->has_cpu_busy) {
            out->has_cpu_busy = true;
            memcpy(out->cpu_busy_pct, thermal->cpu_busy_pct, sizeof(out->cpu_busy_pct));
        }
        if (thermal->has_gpu_cap) {
            out->has_gpu_cap = true;
            out->gpu_cap_level = thermal->gpu_cap_level;
        }
        if (thermal->has_stage) {
            out->has_stage = true;
            out->thermal_stage = thermal->thermal_stage;
        }
        if (thermal->load_mw >= 0) {
            out->has_load_mw = true;
            out->load_mw = thermal->load_mw;
        }
        if (thermal->battery_pct >= 0) {
            out->has_battery_pct = true;
            out->battery_pct = thermal->battery_pct;
        }
        if (thermal->ac >= 0) {
            out->ac = thermal->ac;
        }
        if (thermal->profile != MUYU_PROFILE_UNKNOWN) {
            out->profile = thermal->profile;
        }
    }

    if (battery && battery->valid) {
        if (battery->percent >= 0) {
            out->has_battery_pct = true;
            out->battery_pct = battery->percent;
        }
        if (battery->voltage_mv > 0) {
            out->has_voltage_mv = true;
            out->voltage_mv = battery->voltage_mv;
        }
        if (battery->ac >= 0) {
            out->ac = battery->ac;
        }
        if (battery->system_load_mw >= 0) {
            out->has_load_mw = true;
            out->load_mw = battery->system_load_mw;
        }
    }

    if (cpuidle && cpuidle->valid && cpuidle->has_pct) {
        out->has_l3_off = true;
        out->l3_off_pct = cpuidle->l3_off_pct;
    }

    if (wifi && wifi->valid) {
        out->has_wifi = true;
        out->wifi_irqs = wifi->irqs;
        out->wifi_empty = wifi->empty;
        out->wifi_mode = wifi->msi_mode;
    }
}

void muyu_telemetry_set_extras(MuyuTelemetry *out,
                               bool has_gpu_max_mhz, uint32_t gpu_max_mhz,
                               const MuyuDisplayInfo *display,
                               const MuyuPersistInfo *persist,
                               bool has_rotate_locked, bool rotate_locked)
{
    if (!out) {
        return;
    }
    out->has_gpu_max_mhz = has_gpu_max_mhz;
    out->gpu_max_mhz = gpu_max_mhz;
    if (display) {
        out->display = *display;
    } else {
        memset(&out->display, 0, sizeof(out->display));
    }
    if (persist) {
        out->persist = *persist;
    } else {
        memset(&out->persist, 0, sizeof(out->persist));
    }
    out->has_rotate_locked = has_rotate_locked;
    out->rotate_locked = rotate_locked;
}

void muyu_telemetry_set_storage(MuyuTelemetry *out, const MuyuStorageInfo *storage)
{
    if (!out) {
        return;
    }
    if (storage) {
        out->storage = *storage;
    } else {
        memset(&out->storage, 0, sizeof(out->storage));
    }
}

void muyu_telemetry_set_gpu_gx(MuyuTelemetry *out, const MuyuGpuGxInfo *gpu_gx)
{
    if (!out) {
        return;
    }
    if (gpu_gx) {
        out->gpu_gx = *gpu_gx;
    } else {
        memset(&out->gpu_gx, 0, sizeof(out->gpu_gx));
    }
}

void muyu_telemetry_set_battery_limit(MuyuTelemetry *out, const MuyuBatteryLimitConfig *limit)
{
    if (!out) {
        return;
    }
    if (limit) {
        out->battery_limit = *limit;
    } else {
        memset(&out->battery_limit, 0, sizeof(out->battery_limit));
    }
}

void muyu_telemetry_set_display_color(MuyuTelemetry *out, const MuyuDisplayColorState *color)
{
    if (!out) {
        return;
    }
    if (color) {
        out->display_color = *color;
    } else {
        memset(&out->display_color, 0, sizeof(out->display_color));
    }
}

int muyu_format_menubar_title(const MuyuTelemetry *t, char *buf, size_t cap)
{
    char soc[16] = "--";
    char load[16] = "--";
    char batt[16] = "--";
    const char *ram_tag = "";

    if (!t || !buf || cap == 0u) {
        return -1;
    }
    if (t->has_soc) {
        snprintf(soc, sizeof(soc), "%.0f\xc2\xb0", t->soc_c);
    }
    if (t->has_load_mw) {
        snprintf(load, sizeof(load), "%.1fW", (double)t->load_mw / 1000.0);
    }
    if (t->has_battery_pct) {
        snprintf(batt, sizeof(batt), "%d%%%s", t->battery_pct, (t->ac == 1) ? "+" : "");
    }
    if (muyu_persist_is_volatile(&t->persist)) {
        ram_tag = " [RAM]";
    }
    return snprintf(buf, cap, "%s %s %s%s", soc, load, batt, ram_tag);
}

int muyu_format_telemetry_report(const MuyuTelemetry *t, char *buf, size_t cap)
{
    char soc[32] = "--";
    char load[32] = "--";
    char power_w[24] = "--";
    char batt[48] = "--";
    char batt_limit[32] = "Off (100%)";
    char mv[24] = "--";
    const char *ac_str = (t && t->ac == 1) ? "AC" : (t && t->ac == 0) ? "Battery" : "Unknown";
    char l3[24] = "--";
    char wifi[64] = "--";
    char cpu_row[96] = "--";
    char flow[192];
    char temps_row[128] = "--";
    char gpu_row[160] = "--";
    char gpu_gx_row[64] = "--";
    char disp_row[96] = "--";
    char storage_row[96] = "--";
    char persist_row[192] = "unknown";
    const char *rot_str = (t && t->has_rotate_locked) ? (t->rotate_locked ? "Locked" : "Auto") : "Unknown";

    if (!t || !buf || cap == 0u) {
        return -1;
    }
    (void)muyu_format_power_flow(&t->flow, MUYU_LANG_EN, flow, sizeof flow);
    if (t->has_soc) {
        snprintf(soc, sizeof(soc), "%.1f C", t->soc_c);
    }
    if (t->has_load_mw) {
        snprintf(load, sizeof(load), "%d mW", t->load_mw);
        (void)muyu_format_power_watts(t->load_mw, power_w, sizeof(power_w));
    }
    if (t->has_voltage_mv) {
        snprintf(mv, sizeof(mv), "%d mV", t->voltage_mv);
    }
    if (t->has_battery_pct) {
        snprintf(batt, sizeof(batt), "%d%% / %s / %s", t->battery_pct, mv, ac_str);
    } else if (t->has_voltage_mv || t->ac >= 0) {
        snprintf(batt, sizeof(batt), "-- / %s / %s", mv, ac_str);
    }
    if (t->battery_limit.valid && t->battery_limit.enabled) {
        snprintf(batt_limit, sizeof(batt_limit), "%u%%", t->battery_limit.limit_pct);
    } else if (!t->battery_limit.valid) {
        snprintf(batt_limit, sizeof(batt_limit), "--");
    }
    if (t->has_l3_off) {
        snprintf(l3, sizeof(l3), "%.1f%%", t->l3_off_pct);
    }
    if (t->has_wifi) {
        snprintf(wifi, sizeof(wifi), "irqs=%" PRIu64 " empty=%" PRIu64 " mode=%u",
                 t->wifi_irqs, t->wifi_empty, t->wifi_mode);
    }
    if (t->has_cpu_mhz && t->has_cpu_busy) {
        snprintf(cpu_row, sizeof(cpu_row), "%u/%u/%u MHz (busy %u/%u/%u%%)",
                 t->cpu_live_mhz[0], t->cpu_live_mhz[1], t->cpu_live_mhz[2],
                 t->cpu_busy_pct[0], t->cpu_busy_pct[1], t->cpu_busy_pct[2]);
    } else if (t->has_cpu_mhz) {
        snprintf(cpu_row, sizeof(cpu_row), "%u/%u/%u MHz",
                 t->cpu_live_mhz[0], t->cpu_live_mhz[1], t->cpu_live_mhz[2]);
    } else if (t->has_cpu_busy) {
        snprintf(cpu_row, sizeof(cpu_row), "busy %u/%u/%u%%",
                 t->cpu_busy_pct[0], t->cpu_busy_pct[1], t->cpu_busy_pct[2]);
    }
    if (t->has_soc || t->has_cpu_temp || t->has_gpu_temp || t->has_ddr_temp || t->has_pmic_temp) {
        char cbuf[16] = "--", gbuf[16] = "--", dbuf[16] = "--", pbuf[16] = "--";
        if (t->has_cpu_temp) snprintf(cbuf, sizeof(cbuf), "%.1f", t->cpu_c);
        if (t->has_gpu_temp) snprintf(gbuf, sizeof(gbuf), "%.1f", t->gpu_c);
        if (t->has_ddr_temp) snprintf(dbuf, sizeof(dbuf), "%.1f", t->ddr_c);
        if (t->has_pmic_temp) snprintf(pbuf, sizeof(pbuf), "%.1f", t->pmic_c);
        snprintf(temps_row, sizeof(temps_row), "CPU %s / GPU %s / DDR %s / PMIC %s C",
                 cbuf, gbuf, dbuf, pbuf);
    }
    (void)muyu_format_gpu_gx_status(&t->gpu_gx, gpu_gx_row, sizeof(gpu_gx_row));
    {
        char gt[24] = "--";
        char cap_s[32] = "--";
        char lvl[16] = "--";
        if (t->has_gpu_temp) snprintf(gt, sizeof(gt), "%.1f C", t->gpu_c);
        if (t->has_gpu_max_mhz) {
            if (t->gpu_max_mhz == 0u) {
                snprintf(cap_s, sizeof(cap_s), "uncapped (%u MHz)", MUYU_GPU_TOP_OPP_MHZ);
            } else {
                snprintf(cap_s, sizeof(cap_s), "%u MHz", t->gpu_max_mhz);
            }
        }
        if (t->has_gpu_cap) snprintf(lvl, sizeof(lvl), "L%u", t->gpu_cap_level);
        if (t->gpu_gx.valid && t->gpu_gx.has_gx_mhz) {
            if (t->has_gpu_temp || t->has_gpu_max_mhz || t->has_gpu_cap) {
                snprintf(gpu_row, sizeof(gpu_row), "%s | %s (cap %s / %s)", gpu_gx_row, gt, cap_s, lvl);
            } else {
                snprintf(gpu_row, sizeof(gpu_row), "%s", gpu_gx_row);
            }
        } else if (t->has_gpu_temp || t->has_gpu_max_mhz || t->has_gpu_cap) {
            snprintf(gpu_row, sizeof(gpu_row), "%s (cap %s / %s)", gt, cap_s, lvl);
        }
    }
    if (t->display.valid) {
        char hz_s[24] = "--";
        char bl_s[40] = "--";
        if (t->display.refresh_hz > 0u) {
            snprintf(hz_s, sizeof(hz_s), "%u Hz", t->display.refresh_hz);
        } else if (t->display.refresh_mhz > 0u) {
            snprintf(hz_s, sizeof(hz_s), "%.2f Hz", (double)t->display.refresh_mhz / 1000.0);
        }
        if (t->display.has_brightness) {
            snprintf(bl_s, sizeof(bl_s), "%d%% (%d/%d)",
                     t->display.brightness_pct, t->display.brightness_code, t->display.brightness_max);
        }
        snprintf(disp_row, sizeof(disp_row), "%s / Brightness %s", hz_s, bl_s);
    }
    (void)muyu_format_storage_status(&t->storage, storage_row, sizeof(storage_row));
    (void)muyu_format_persist_status(&t->persist, persist_row, sizeof(persist_row));

    return snprintf(buf, cap,
                    "SoC: %s\n"
                    "CPU 3E/4P/1S: %s\n"
                    "Temps: %s\n"
                    "GPU Adreno 735: %s\n"
                    "GPU GX: %s\n"
                    "Display: %s\n"
                    "Storage: %s\n"
                    "SystemLoad: %s\n"
                    "System Power: %s\n"
                    "Power flow: %s\n"
                    "Battery: %s\n"
                    "Charge Limit: %s\n"
                    "l3-off: %s\n"
                    "Wi-Fi MBI: %s\n"
                    "Persistence: %s\n"
                    "Rotation: %s\n"
                    "Profile: %s\n",
                    soc, cpu_row, temps_row, gpu_row, gpu_gx_row, disp_row, storage_row,
                    load, power_w, flow, batt, batt_limit, l3, wifi, persist_row, rot_str,
                    muyu_profile_name(t->profile));
}

bool muyu_mailbox_encode_request(unsigned stage0_target_id, uint8_t pair_out[2])
{
    if (!pair_out || !stage0_id_is_request_target(stage0_target_id)) {
        return false;
    }
    stage0_pair_encode((stage0_u8)stage0_target_id, pair_out);
    return true;
}

bool muyu_parse_action_arg(const char *arg, MuyuAction *out)
{
    if (!arg || !out) {
        return false;
    }
    if (strcasecmp(arg, "android") == 0) {
        *out = MUYU_ACTION_REBOOT_ANDROID;
        return true;
    }
    if (strcasecmp(arg, "fastboot") == 0) {
        *out = MUYU_ACTION_REBOOT_FASTBOOT;
        return true;
    }
    if (strcasecmp(arg, "menu") == 0 || strcasecmp(arg, "boot-menu") == 0) {
        *out = MUYU_ACTION_REBOOT_MENU;
        return true;
    }
    if (strcasecmp(arg, "osk") == 0 || strcasecmp(arg, "keyboard") == 0) {
        *out = MUYU_ACTION_TOGGLE_OSK;
        return true;
    }
    if (strcasecmp(arg, "sleep") == 0 || strcasecmp(arg, "s2idle") == 0) {
        *out = MUYU_ACTION_SLEEP_NOW;
        return true;
    }
    if (strcasecmp(arg, "night-shift") == 0 || strcasecmp(arg, "night-shift:toggle") == 0) {
        *out = MUYU_ACTION_TOGGLE_NIGHT_SHIFT;
        return true;
    }
    if (strcasecmp(arg, "true-tone") == 0 || strcasecmp(arg, "true-tone:toggle") == 0) {
        *out = MUYU_ACTION_TOGGLE_TRUE_TONE;
        return true;
    }
    if (strncasecmp(arg, "default-os:", 11) == 0) {
        const char *os = arg + 11;
        if (strcasecmp(os, "macos") == 0) {
            *out = MUYU_ACTION_DEFAULT_OS_MACOS;
            return true;
        }
        if (strcasecmp(os, "linux") == 0 || strcasecmp(os, "ubuntu") == 0) {
            *out = MUYU_ACTION_DEFAULT_OS_LINUX;
            return true;
        }
        if (strcasecmp(os, "android") == 0) {
            *out = MUYU_ACTION_DEFAULT_OS_ANDROID;
            return true;
        }
        return false;
    }
    if (strncasecmp(arg, "profile:", 8) == 0) {
        switch (muyu_normalize_profile(arg + 8)) {
        case MUYU_PROFILE_PERFORMANCE:
            *out = MUYU_ACTION_PROFILE_PERFORMANCE;
            return true;
        case MUYU_PROFILE_BALANCED:
            *out = MUYU_ACTION_PROFILE_BALANCED;
            return true;
        case MUYU_PROFILE_BATTERY:
            *out = MUYU_ACTION_PROFILE_BATTERY;
            return true;
        default:
            return false;
        }
    }
    return false;
}

bool muyu_build_action(MuyuAction action,
                       const char *muyu_config_path,
                       const char *config_plist_path,
                       MuyuActionPlan *out)
{
    const char *cfg_tool = (muyu_config_path && muyu_config_path[0])
                               ? muyu_config_path
                               : MUYU_CONTROL_DEFAULT_CFG;
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->action = action;

    switch (action) {
    case MUYU_ACTION_REBOOT_ANDROID:
        out->uses_mailbox = true;
        out->requires_reboot = true;
        out->requires_confirm = true;
        out->stage0_target_id = STAGE0_ID_ANDROID;
        (void)muyu_mailbox_encode_request(STAGE0_ID_ANDROID, out->sdam_pair);
        out->mailbox_service = MUYU_CONTROL_MAILBOX_SVC;
        out->mailbox_key = "request-next";
        out->mailbox_value = "android";
        out->argv[0] = MUYU_CONTROL_BOOT_SWITCH;
        out->argv[1] = "next";
        out->argv[2] = "android";
        out->argc = 3u;
        out->summary = "Reboot to Android (Stage 0 SDAM2 one-shot)";
        return true;

    case MUYU_ACTION_REBOOT_FASTBOOT:
        out->uses_mailbox = true;
        out->requires_reboot = true;
        out->requires_confirm = true;
        out->stage0_target_id = STAGE0_ID_FASTBOOT;
        (void)muyu_mailbox_encode_request(STAGE0_ID_FASTBOOT, out->sdam_pair);
        out->mailbox_service = MUYU_CONTROL_MAILBOX_SVC;
        out->mailbox_key = "request-next";
        out->mailbox_value = "fastboot";
        out->argv[0] = MUYU_CONTROL_BOOT_SWITCH;
        out->argv[1] = "next";
        out->argv[2] = "fastboot";
        out->argc = 3u;
        out->summary = "Reboot to Fastboot (Stage 0 SDAM2 one-shot)";
        return true;

    case MUYU_ACTION_REBOOT_MENU:
        out->uses_mailbox = true;
        out->requires_reboot = true;
        out->requires_confirm = true;
        out->stage0_target_id = STAGE0_ID_MENU;
        (void)muyu_mailbox_encode_request(STAGE0_ID_MENU, out->sdam_pair);
        out->mailbox_service = MUYU_CONTROL_MAILBOX_SVC;
        out->mailbox_key = "request-next";
        out->mailbox_value = "menu";
        out->argv[0] = MUYU_CONTROL_BOOT_SWITCH;
        out->argv[1] = "next";
        out->argv[2] = "menu";
        out->argc = 3u;
        out->summary = "Reboot to Boot Menu (Stage 0 SDAM2 one-shot)";
        out->confirm_detail =
            "The tablet will restart into the UEFI boot menu. "
            "Use volume/power keys (or touch) to choose macOS, Android, Linux, "
            "Fastboot, or Install and update.";
        return true;

    case MUYU_ACTION_TOGGLE_OSK:
        out->uses_notification = true;
        out->notification_name = MUYU_TOUCH_KEYBOARD_TOGGLE_NOTIFY;
        out->summary = "Toggle Touch Keyboard";
        return true;

    case MUYU_ACTION_TOGGLE_NIGHT_SHIFT:
        out->summary = "Toggle Night Shift (CoreBrightness)";
        return true;

    case MUYU_ACTION_TOGGLE_TRUE_TONE:
        out->summary = "Toggle True Tone (CoreBrightness)";
        return true;

    case MUYU_ACTION_DEFAULT_OS_MACOS:
    case MUYU_ACTION_DEFAULT_OS_LINUX:
    case MUYU_ACTION_DEFAULT_OS_ANDROID: {
        const char *os = (action == MUYU_ACTION_DEFAULT_OS_MACOS) ? "macos"
                       : (action == MUYU_ACTION_DEFAULT_OS_LINUX) ? "linux"
                                                                  : "android";
        out->requires_confirm = true;
        out->requires_admin = true;
        out->argv[0] = MUYU_CONTROL_BOOT_SWITCH;
        out->argv[1] = "default";
        out->argv[2] = os;
        out->argc = 3u;
        out->summary = (action == MUYU_ACTION_DEFAULT_OS_MACOS) ? "Set default boot OS to macOS"
                     : (action == MUYU_ACTION_DEFAULT_OS_LINUX) ? "Set default boot OS to Linux"
                                                                : "Set default boot OS to Android";
        out->confirm_detail = "Updates [boot].default in EFI/UniXNU/unixnu.toml via boot-switch.";
        return true;
    }

    case MUYU_ACTION_SLEEP_NOW:
        out->argv[0] = MUYU_CONTROL_PMSET;
        out->argv[1] = "sleepnow";
        out->argc = 2u;
        out->summary = "Enter s2idle now (pmset sleepnow)";
        return true;

    case MUYU_ACTION_PROFILE_PERFORMANCE:
    case MUYU_ACTION_PROFILE_BALANCED:
    case MUYU_ACTION_PROFILE_BATTERY: {
        const char *prof = (action == MUYU_ACTION_PROFILE_PERFORMANCE) ? "Performance"
                         : (action == MUYU_ACTION_PROFILE_BALANCED)    ? "Balanced"
                                                                       : "Battery";
        size_t i = 0u;
        out->argv[i++] = "/usr/bin/env";
        out->argv[i++] = "python3";
        out->argv[i++] = cfg_tool;
        if (config_plist_path && config_plist_path[0]) {
            out->argv[i++] = "--file";
            out->argv[i++] = config_plist_path;
        }
        out->argv[i++] = "profile";
        out->argv[i++] = prof;
        out->argc = i;
        out->summary = (action == MUYU_ACTION_PROFILE_PERFORMANCE) ? "Switch profile to Performance"
                     : (action == MUYU_ACTION_PROFILE_BALANCED)    ? "Switch profile to Balanced"
                                                                   : "Switch profile to Battery";
        return true;
    }

    default:
        return false;
    }
}

bool muyu_parse_gpu_cap_arg(const char *arg, uint32_t *mhz_out)
{
    uint64_t v = 0;
    if (!arg || !mhz_out || strncasecmp(arg, "gpu-cap:", 8) != 0) {
        return false;
    }
    if (!parse_u64_strict(arg + 8, &v) || v > UINT32_MAX || !muyu_is_valid_gpu_cap_mhz((uint32_t)v)) {
        return false;
    }
    *mhz_out = (uint32_t)v;
    return true;
}

bool muyu_build_gpu_cap_action(uint32_t mhz,
                               char arg_buf[], size_t arg_cap,
                               MuyuActionPlan *out)
{
    if (!arg_buf || arg_cap == 0u || !out || !muyu_is_valid_gpu_cap_mhz(mhz)) {
        return false;
    }
    int n = snprintf(arg_buf, arg_cap, "%s=%u", MUYU_GPU_MAX_MHZ_SYSCTL, mhz);
    if (n < 0 || (size_t)n >= arg_cap) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->requires_admin = true;
    out->argv[0] = MUYU_CONTROL_SYSCTL;
    out->argv[1] = "-w";
    out->argv[2] = arg_buf;
    out->argc = 3u;
    out->summary = (mhz == 0u) ? "Set GPU frequency ceiling to uncapped (1100 MHz)"
                               : "Set GPU frequency ceiling (machdep.muyu_gpu_max_mhz)";
    return true;
}

int muyu_format_action_plan(const MuyuActionPlan *plan, char *buf, size_t cap)
{
    int n;
    size_t used = 0u;

    if (!plan || !buf || cap == 0u) {
        return -1;
    }
    n = snprintf(buf, cap, "action: %s\n", plan->summary ? plan->summary : "?");
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    used = (size_t)n;

    if (plan->uses_mailbox) {
        n = snprintf(buf + used, cap - used,
                     "mailbox: %s %s=%s (stage0_id=%u pair=0x%02x,0x%02x)\n",
                     plan->mailbox_service, plan->mailbox_key, plan->mailbox_value,
                     plan->stage0_target_id, plan->sdam_pair[0], plan->sdam_pair[1]);
        if (n < 0 || (size_t)n >= cap - used) {
            return -1;
        }
        used += (size_t)n;
    }
    if (plan->uses_notification && plan->notification_name) {
        n = snprintf(buf + used, cap - used, "notification: %s\n", plan->notification_name);
        if (n < 0 || (size_t)n >= cap - used) {
            return -1;
        }
        used += (size_t)n;
        return (int)used;
    }

    n = snprintf(buf + used, cap - used, "argv:");
    if (n < 0 || (size_t)n >= cap - used) {
        return -1;
    }
    used += (size_t)n;

    for (size_t i = 0u; i < plan->argc; ++i) {
        n = snprintf(buf + used, cap - used, " %s", plan->argv[i]);
        if (n < 0 || (size_t)n >= cap - used) {
            return -1;
        }
        used += (size_t)n;
    }
    n = snprintf(buf + used, cap - used, "\n");
    if (n < 0 || (size_t)n >= cap - used) {
        return -1;
    }
    return (int)(used + (size_t)n);
}

int muyu_selftest(char *errbuf, size_t errcap)
{
    const char *thermal_sample =
        "ms=12345 valid=8 soc=465 cpu=450 gpu=410 ddr=390 pmic=360 unit=deciC "
        "stage=0 gpuCap=1 profile=balanced ac=1 percent=82 load_mW=3420 "
        "busy_valid=1 busy_pct=12/45/88 live_MHz=1804/2400/3014 request_MHz=1804/2400/3014";
    const char *cpuidle_t0 =
        "cpu=0 ready=1 state=wfi entries=10 ns=100000000 state=l3-off entries=5 ns=100000000\n"
        "cpu=1 ready=1 state=wfi entries=10 ns=100000000 state=l3-off entries=5 ns=100000000\n";
    const char *cpuidle_t1 =
        "cpu=0 ready=1 state=wfi entries=20 ns=200000000 state=l3-off entries=15 ns=500000000\n"
        "cpu=1 ready=1 state=wfi entries=20 ns=200000000 state=l3-off entries=15 ns=500000000\n";
    const char *wifi_sample =
        "enabled=1 attached=1 spi=100 intid=132 irqs=420 empty=12 storm_fallback=0 msi_mode=2 wdt_ms=100";

    MuyuThermalInfo th;
    MuyuCpuidleSample c0, c1;
    MuyuWifiIrqInfo wi;
    MuyuBatteryInfo bt = {true, 82, 4390, 1, 1, 3420};
    MuyuTelemetry tel;
    MuyuActionPlan plan;
    char out[1024];

    if (!muyu_parse_thermal(thermal_sample, &th) || th.soc_deci_c != 465 ||
        th.profile != MUYU_PROFILE_BALANCED || !th.has_cpu_mhz ||
        th.cpu_live_mhz[2] != 3014u || !th.has_cpu_busy || th.cpu_busy_pct[1] != 45u ||
        !th.has_gpu_cap || th.gpu_cap_level != 1u) {
        if (errbuf && errcap) snprintf(errbuf, errcap, "thermal parse failed");
        return 1;
    }
    if (!muyu_parse_cpuidle(cpuidle_t0, NULL, &c0) || !muyu_parse_cpuidle(cpuidle_t1, &c0, &c1) ||
        !c1.has_pct || fabs(c1.l3_off_pct - 80.0) > 0.01) {
        if (errbuf && errcap) snprintf(errbuf, errcap, "cpuidle delta failed");
        return 2;
    }
    if (!muyu_parse_wifi_irq_stats(wifi_sample, &wi) || wi.irqs != 420 || wi.empty != 12 || wi.msi_mode != 2) {
        if (errbuf && errcap) snprintf(errbuf, errcap, "wifi parse failed");
        return 3;
    }
    muyu_telemetry_build(&th, &bt, &c1, &wi, &tel);
    if (muyu_format_telemetry_report(&tel, out, sizeof(out)) <= 0 || !strstr(out, "46.5 C") ||
        !strstr(out, "3420 mW") || !strstr(out, "82% / 4390 mV / AC") || !strstr(out, "80.0%") ||
        !strstr(out, "irqs=420 empty=12 mode=2") || !strstr(out, "Balanced")) {
        if (errbuf && errcap) snprintf(errbuf, errcap, "telemetry format failed");
        return 4;
    }
    if (!muyu_build_action(MUYU_ACTION_REBOOT_FASTBOOT, NULL, NULL, &plan) ||
        !plan.uses_mailbox || plan.stage0_target_id != STAGE0_ID_FASTBOOT ||
        (uint8_t)(plan.sdam_pair[0] ^ plan.sdam_pair[1]) != 0xFFu) {
        if (errbuf && errcap) snprintf(errbuf, errcap, "fastboot mailbox plan failed");
        return 5;
    }
    if (!muyu_build_action(MUYU_ACTION_REBOOT_ANDROID, NULL, NULL, &plan) ||
        plan.stage0_target_id != STAGE0_ID_ANDROID ||
        (uint8_t)(plan.sdam_pair[0] ^ plan.sdam_pair[1]) != 0xFFu) {
        if (errbuf && errcap) snprintf(errbuf, errcap, "android mailbox plan failed");
        return 6;
    }
    if (!muyu_build_action(MUYU_ACTION_REBOOT_MENU, NULL, NULL, &plan) ||
        plan.stage0_target_id != STAGE0_ID_MENU ||
        plan.sdam_pair[0] != 0x04u || plan.sdam_pair[1] != 0xFBu ||
        strcmp(plan.mailbox_value, "menu") != 0) {
        if (errbuf && errcap) snprintf(errbuf, errcap, "menu mailbox plan failed");
        return 9;
    }
    if (!muyu_build_action(MUYU_ACTION_TOGGLE_OSK, NULL, NULL, &plan) ||
        !plan.uses_notification ||
        strcmp(plan.notification_name, MUYU_TOUCH_KEYBOARD_TOGGLE_NOTIFY) != 0) {
        if (errbuf && errcap) snprintf(errbuf, errcap, "osk toggle action failed");
        return 10;
    }
    if (!muyu_is_valid_gpu_cap_mhz(0u) || !muyu_is_valid_gpu_cap_mhz(684u) ||
        muyu_is_valid_gpu_cap_mhz(999u)) {
        if (errbuf && errcap) snprintf(errbuf, errcap, "gpu cap preset check failed");
        return 11;
    }
    if (muyu_brightness_pct(17, 17, 2047) != 0 || muyu_brightness_pct(2047, 17, 2047) != 100) {
        if (errbuf && errcap) snprintf(errbuf, errcap, "brightness pct check failed");
        return 12;
    }
    {
        MuyuStorageInfo st;
        char sbuf[96];
        if (!muyu_storage_compute(256000000000ull, 200000000000ull, true, &st) ||
            st.used_bytes != 56000000000ull ||
            muyu_format_storage_status(&st, sbuf, sizeof(sbuf)) <= 0 ||
            !strstr(sbuf, "56.0 GB / 256.0 GB")) {
            if (errbuf && errcap) snprintf(errbuf, errcap, "storage compute/format failed");
            return 13;
        }
        const MuyuDisplayModeDesc cur = {1600u, 1068u, 3200u, 2136u, 120.0, 0x7u, "--------RRRRRRRRGGGGGGGGBBBBBBBB"};
        const MuyuDisplayModeDesc modes[2] = {
            {1600u, 1068u, 3200u, 2136u, 60.0, 0x7u, "--------RRRRRRRRGGGGGGGGBBBBBBBB"},
            {1600u, 1068u, 3200u, 2136u, 120.0, 0x7u, "--------RRRRRRRRGGGGGGGGBBBBBBBB"},
        };
        if (muyu_select_display_mode(modes, 2u, &cur, 60u) != 0 ||
            muyu_select_display_mode(modes, 2u, &cur, 120u) != 1) {
            if (errbuf && errcap) snprintf(errbuf, errcap, "display refresh mode select failed");
            return 14;
        }
    }
    if (!muyu_build_action(MUYU_ACTION_SLEEP_NOW, NULL, NULL, &plan) ||
        plan.argc != 2u || strcmp(plan.argv[1], "sleepnow") != 0) {
        if (errbuf && errcap) snprintf(errbuf, errcap, "sleep action plan failed");
        return 7;
    }
    if (!muyu_build_action(MUYU_ACTION_PROFILE_BATTERY, NULL, NULL, &plan) ||
        plan.argc != 5u || strcmp(plan.argv[4], "Battery") != 0) {
        if (errbuf && errcap) snprintf(errbuf, errcap, "profile action plan failed");
        return 8;
    }
    {
        MuyuGpuGxInfo gx;
        char gbuf[64];
        if (!muyu_parse_gpu_gx_mhz("gx_mhz=1090 vote_level=11 vote_mhz=1100 acd_mode=2 acd_word=0xa8285ffd busy_pct=99 gx_on=1", &gx) ||
            gx.gx_mhz != 1090u || gx.busy_pct != 99u || gx.gx_on != 1u ||
            muyu_format_gpu_gx_status(&gx, gbuf, sizeof(gbuf)) <= 0 ||
            !strstr(gbuf, "1090 MHz")) {
            if (errbuf && errcap) snprintf(errbuf, errcap, "gpu gx mhz parse/format failed");
            return 15;
        }
        char wbuf[24];
        if (muyu_format_power_watts(3420, wbuf, sizeof(wbuf)) <= 0 || strcmp(wbuf, "3.42 W") != 0) {
            if (errbuf && errcap) snprintf(errbuf, errcap, "power watts format failed");
            return 16;
        }
        MuyuBatteryLimitConfig bl;
        char blbuf[192];
        if (muyu_format_battery_limit_config(true, 80u, blbuf, sizeof(blbuf)) <= 0 ||
            !muyu_parse_battery_limit_config(blbuf, &bl) || !bl.enabled || bl.limit_pct != 80u) {
            if (errbuf && errcap) snprintf(errbuf, errcap, "battery limit config roundtrip failed");
            return 17;
        }
        if (!muyu_build_action(MUYU_ACTION_DEFAULT_OS_ANDROID, NULL, NULL, &plan) ||
            plan.argc != 3u || strcmp(plan.argv[1], "default") != 0 || strcmp(plan.argv[2], "android") != 0) {
            if (errbuf && errcap) snprintf(errbuf, errcap, "default-os action plan failed");
            return 18;
        }
        if (muyu_detect_lang("zh-Hans-CN") != MUYU_LANG_ZH ||
            muyu_detect_lang("en-US") != MUYU_LANG_EN ||
            muyu_str(MUYU_LANG_ZH, MUYU_STR_BATTERY_LIMIT_80)[0] == '\0') {
            if (errbuf && errcap) snprintf(errbuf, errcap, "localization self-test failed");
            return 19;
        }
    }
    return 0;
}
