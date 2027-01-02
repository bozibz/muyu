// SPDX-License-Identifier: BSD-2-Clause-Patent
// Freestanding OpenCore-style config.plist parser and boot-time policy engine.
//
// Zero heap allocation, zero libc headers, zero EDK II headers.
#include "MuyuCore.h"

#ifndef NULL
#define NULL ((void *)0)
#endif

// ---- Small freestanding primitives -----------------------------------------

static void mc_zero(void *dst, mc_size n)
{
    mc_u8 *p = (mc_u8 *)dst;
    for (mc_size i = 0; i < n; ++i) p[i] = 0;
}

static void mc_copy(void *dst, const void *src, mc_size n)
{
    mc_u8 *d = (mc_u8 *)dst;
    const mc_u8 *s = (const mc_u8 *)src;
    if (d < s) {
        for (mc_size i = 0; i < n; ++i) d[i] = s[i];
    } else if (d > s) {
        for (mc_size i = n; i > 0; --i) d[i - 1] = s[i - 1];
    }
}

static mc_size mc_strlen(const char *s)
{
    mc_size n = 0;
    if (!s) return 0;
    while (s[n]) ++n;
    return n;
}

static int mc_streq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static char mc_tolower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int mc_strcasecmp(const char *a, const char *b)
{
    if (!a || !b) return (a == b) ? 0 : 1;
    while (*a && mc_tolower(*a) == mc_tolower(*b)) { ++a; ++b; }
    return (int)(mc_u8)mc_tolower(*a) - (int)(mc_u8)mc_tolower(*b);
}

static int mc_memeq(const void *a, const void *b, mc_size n)
{
    const mc_u8 *pa = (const mc_u8 *)a;
    const mc_u8 *pb = (const mc_u8 *)b;
    for (mc_size i = 0; i < n; ++i) {
        if (pa[i] != pb[i]) return 0;
    }
    return 1;
}

static void mc_strcopy(char *dst, mc_size cap, const char *src)
{
    if (!dst || cap == 0) return;
    mc_size i = 0;
    if (src) {
        while (src[i] && i + 1 < cap) {
            dst[i] = src[i];
            ++i;
        }
    }
    dst[i] = '\0';
}

static void mc_strcopy_n(char *dst, mc_size cap, const char *src, mc_size n)
{
    if (!dst || cap == 0) return;
    mc_size copy_len = (n < cap - 1) ? n : (cap - 1);
    if (copy_len > 0 && src) mc_copy(dst, src, copy_len);
    dst[copy_len] = '\0';
}

static mc_u32 mc_le32(const mc_u8 *p)
{
    return (mc_u32)p[0] | ((mc_u32)p[1] << 8) | ((mc_u32)p[2] << 16) | ((mc_u32)p[3] << 24);
}

static mc_u64 mc_le64(const mc_u8 *p)
{
    return (mc_u64)mc_le32(p) | ((mc_u64)mc_le32(p + 4) << 32);
}

static void mc_put_le32(mc_u8 *p, mc_u32 v)
{
    p[0] = (mc_u8)(v & 0xFFU);
    p[1] = (mc_u8)((v >> 8) & 0xFFU);
    p[2] = (mc_u8)((v >> 16) & 0xFFU);
    p[3] = (mc_u8)((v >> 24) & 0xFFU);
}

static int mc_align4(mc_size n, mc_size *out)
{
    if (n > ((~(mc_size)0) - 3U)) return 0;
    *out = (n + 3U) & ~(mc_size)3U;
    return 1;
}

static int mc_has_nul(const mc_u8 *buf, mc_size n)
{
    for (mc_size i = 0; i < n; ++i) {
        if (buf[i] == 0) return 1;
    }
    return 0;
}

static int mc_is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int mc_is_upper_alnum(mc_u8 c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z');
}

static int mc_is_zero(const mc_u8 *p, mc_size n)
{
    mc_u8 acc = 0;
    for (mc_size i = 0; i < n; ++i) acc |= p[i];
    return acc == 0;
}

static char *mc_append_str(char *dst, char *end, const char *s)
{
    if (!dst || !s) return dst;
    while (*s && dst + 1 < end) *dst++ = *s++;
    if (dst < end) *dst = '\0';
    return dst;
}

static char *mc_append_u32(char *dst, char *end, mc_u32 v)
{
    char rev[10];
    mc_size r = 0;
    if (v == 0) {
        rev[r++] = '0';
    } else {
        while (v > 0 && r < sizeof(rev)) {
            rev[r++] = (char)('0' + (v % 10U));
            v /= 10U;
        }
    }
    while (r > 0 && dst + 1 < end) *dst++ = rev[--r];
    if (dst < end) *dst = '\0';
    return dst;
}

static void mc_add_diag(
    struct muyu_core_result *res,
    mc_u8 is_patch,
    mc_u8 status,
    mc_u32 index,
    mc_u32 replacements,
    const char *label)
{
    if (!res || res->diag_count >= MUYU_CORE_MAX_DIAG_ENTRIES) return;
    struct muyu_core_diag_entry *d = &res->diags[res->diag_count++];
    d->is_patch = is_patch;
    d->status = status;
    d->index = index;
    d->replacements = replacements;
    mc_strcopy(d->text, sizeof(d->text), label ? label : "");
}

// ---- Status strings --------------------------------------------------------

const char *muyu_core_parse_status_str(enum muyu_core_parse_status st)
{
    switch (st) {
    case MC_OK:                return "ok";
    case MC_ERR_EMPTY:         return "empty";
    case MC_ERR_TOO_LARGE:     return "too-large";
    case MC_ERR_XML_SYNTAX:    return "xml-syntax";
    case MC_ERR_ROOT_NOT_DICT: return "root-not-dict";
    case MC_ERR_DEPTH_LIMIT:   return "depth-limit";
    case MC_ERR_BAD_BASE64:    return "bad-base64";
    case MC_ERR_BAD_INT:       return "bad-int";
    case MC_ERR_BAD_TYPE:      return "bad-type";
    case MC_ERR_OVERFLOW:      return "overflow";
    default:                   return "unknown";
    }
}

const char *muyu_core_patch_status_str(enum muyu_core_patch_status st)
{
    switch (st) {
    case MC_PATCH_APPLIED:        return "applied";
    case MC_PATCH_DISABLED:       return "disabled";
    case MC_PATCH_ARCH_SKIP:      return "arch-skip";
    case MC_PATCH_KERNEL_SKIP:    return "kernel-skip";
    case MC_PATCH_INVALID_SPEC:   return "invalid-spec";
    case MC_PATCH_ID_NOT_FOUND:   return "id-not-found";
    case MC_PATCH_BASE_NOT_FOUND: return "base-not-found";
    case MC_PATCH_NOT_FOUND:      return "not-found";
    default:                      return "unknown";
    }
}

const char *muyu_core_block_status_str(enum muyu_core_block_status st)
{
    switch (st) {
    case MC_BLOCK_APPLIED:          return "applied";
    case MC_BLOCK_DISABLED:         return "disabled";
    case MC_BLOCK_ARCH_SKIP:        return "arch-skip";
    case MC_BLOCK_KERNEL_SKIP:      return "kernel-skip";
    case MC_BLOCK_INVALID_SPEC:     return "invalid-spec";
    case MC_BLOCK_ID_NOT_FOUND:     return "id-not-found";
    case MC_BLOCK_NO_PERSONALITIES: return "no-personalities";
    default:                        return "unknown";
    }
}

const char *muyu_core_devprop_status_str(enum muyu_core_devprop_status st)
{
    switch (st) {
    case MC_DEVPROP_APPLIED:      return "applied";
    case MC_DEVPROP_CREATED_NODE: return "created-node";
    case MC_DEVPROP_INVALID_PATH: return "invalid-path";
    case MC_DEVPROP_INVALID_KEY:  return "invalid-key";
    case MC_DEVPROP_ADT_INVALID:  return "adt-invalid";
    case MC_DEVPROP_NO_SPACE:     return "no-space";
    case MC_DEVPROP_DEPTH_LIMIT:  return "depth-limit";
    default:                      return "unknown";
    }
}

// ---- Defaults & Profiles ---------------------------------------------------

void muyu_core_init_defaults(struct muyu_core_config *cfg)
{
    if (!cfg) return;
    mc_zero(cfg, sizeof(*cfg));
    cfg->loaded_from_plist = 0;
    cfg->fallback_used = 0;
    cfg->parse_status = MC_OK;

    mc_strcopy(cfg->profile_name, sizeof(cfg->profile_name), "Performance");
    cfg->boot_timeout = 5;
    cfg->show_picker = 1;
    mc_strcopy(cfg->picker_mode, sizeof(cfg->picker_mode), "Builtin");

    cfg->dev_proxy = 0;
    cfg->debug_level = 1;
    cfg->debug_target = 0;

    // Three standard built-in profiles (Performance / Balanced / Battery).
    cfg->profile_count = 3;
    mc_strcopy(cfg->profiles[0].name, MUYU_CORE_MAX_PROFILE_NAME, "Performance");
    mc_strcopy(cfg->profiles[0].boot_args, MUYU_CORE_MAX_PROFILE_ARGS,
               "muyu-cpufreq=100 muyu-cpufreq-perf=100 muyu-cpufreq-mid=48 "
               "muyu-cpufreq-prime=100 muyu-cpufreq-idle=15 muyu-cpufreq-hold-ms=300 "
               "muyu-thermal-performance=1");
    mc_strcopy(cfg->profiles[0].description, MUYU_CORE_MAX_PROFILE_DESC,
               "Golden 120 fps performance profile");

    mc_strcopy(cfg->profiles[1].name, MUYU_CORE_MAX_PROFILE_NAME, "Balanced");
    mc_strcopy(cfg->profiles[1].boot_args, MUYU_CORE_MAX_PROFILE_ARGS,
               "muyu-cpufreq=55 muyu-cpufreq-perf=80 muyu-cpufreq-mid=42 "
               "muyu-cpufreq-prime=60 muyu-cpufreq-idle=12 muyu-cpufreq-hold-ms=250 "
               "muyu-thermal-performance=0");
    mc_strcopy(cfg->profiles[1].description, MUYU_CORE_MAX_PROFILE_DESC,
               "Balanced clocks and thermals");

    mc_strcopy(cfg->profiles[2].name, MUYU_CORE_MAX_PROFILE_NAME, "Battery");
    mc_strcopy(cfg->profiles[2].boot_args, MUYU_CORE_MAX_PROFILE_ARGS,
               "muyu-cpufreq=40 muyu-cpufreq-perf=60 muyu-cpufreq-mid=38 "
               "muyu-cpufreq-prime=45 muyu-cpufreq-idle=10 muyu-cpufreq-hold-ms=200 "
               "muyu-thermal-performance=0");
    mc_strcopy(cfg->profiles[2].description, MUYU_CORE_MAX_PROFILE_DESC,
               "Battery-saving lower clocks");
}

const struct muyu_core_profile *muyu_core_find_profile(
    const struct muyu_core_config *cfg,
    const char *name)
{
    if (!cfg || !name || !name[0]) return NULL;
    for (mc_u32 i = 0; i < cfg->profile_count && i < MUYU_CORE_MAX_PROFILES; ++i) {
        if (mc_strcasecmp(cfg->profiles[i].name, name) == 0) {
            return &cfg->profiles[i];
        }
    }
    return NULL;
}

// ---- Kernel version helpers ------------------------------------------------

int muyu_core_parse_kernel_version(const char *str, mc_u32 *out)
{
    if (!out) return 0;
    *out = 0;
    if (!str || str[0] == '\0') return 1;

    mc_u32 parts[3] = {0, 0, 0};
    mc_u32 part_idx = 0;
    const char *p = str;
    while (*p) {
        if (part_idx >= 3U) return 0;
        if (*p < '0' || *p > '9') return 0;
        mc_u32 val = 0;
        while (*p >= '0' && *p <= '9') {
            val = val * 10U + (mc_u32)(*p - '0');
            if (val > 255U) return 0;
            ++p;
        }
        parts[part_idx++] = val;
        if (*p == '.') {
            ++p;
            if (*p == '\0') return 0;
        } else if (*p != '\0') {
            return 0;
        }
    }
    *out = (parts[0] << 16) | (parts[1] << 8) | parts[2];
    return 1;
}

int muyu_core_kernel_version_matches(mc_u32 darwin_ver, const char *min_str, const char *max_str)
{
    mc_u32 min_v = 0, max_v = 0;
    if (!muyu_core_parse_kernel_version(min_str, &min_v)) return 0;
    if (!muyu_core_parse_kernel_version(max_str, &max_v)) return 0;
    if (min_v == 0 && max_v == 0) return 1;
    if (darwin_ver == 0) return 0; // Version unknown: conservatively skip bounded entry.
    if (min_v != 0 && darwin_ver < min_v) return 0;
    if (max_v != 0 && darwin_ver > max_v) return 0;
    return 1;
}

static int mc_arch_matches(const char *arch)
{
    if (!arch || arch[0] == '\0') return 1;
    return mc_strcasecmp(arch, "Any") == 0 ||
           mc_strcasecmp(arch, "arm64") == 0 ||
           mc_strcasecmp(arch, "arm64e") == 0;
}

// ---- XML Plist Parser ------------------------------------------------------

struct mc_xml {
    const mc_u8 *buf;
    mc_size len;
    mc_size pos;
    enum muyu_core_parse_status err;
};

static void mc_xml_fail(struct mc_xml *x, enum muyu_core_parse_status st)
{
    if (x->err == MC_OK) x->err = st;
}

static void mc_xml_skip_ws(struct mc_xml *x)
{
    while (x->pos < x->len && mc_is_space((char)x->buf[x->pos])) x->pos++;
}

static int mc_xml_match(struct mc_xml *x, const char *lit)
{
    mc_size n = mc_strlen(lit);
    if (x->len - x->pos < n) return 0;
    if (!mc_memeq(x->buf + x->pos, lit, n)) return 0;
    return 1;
}

static void mc_xml_skip_comment(struct mc_xml *x)
{
    x->pos += 4;
    while (x->pos + 3 <= x->len) {
        if (x->buf[x->pos] == '-' && x->buf[x->pos + 1] == '-' && x->buf[x->pos + 2] == '>') {
            x->pos += 3;
            return;
        }
        x->pos++;
    }
    mc_xml_fail(x, MC_ERR_XML_SYNTAX);
}

static void mc_xml_skip_trivia(struct mc_xml *x)
{
    for (;;) {
        mc_xml_skip_ws(x);
        if (mc_xml_match(x, "<!--")) {
            mc_xml_skip_comment(x);
            if (x->err != MC_OK) return;
            continue;
        }
        if (mc_xml_match(x, "<?")) {
            x->pos += 2;
            int closed = 0;
            while (x->pos + 2 <= x->len) {
                if (x->buf[x->pos] == '?' && x->buf[x->pos + 1] == '>') {
                    x->pos += 2;
                    closed = 1;
                    break;
                }
                x->pos++;
            }
            if (!closed) {
                mc_xml_fail(x, MC_ERR_XML_SYNTAX);
                return;
            }
            continue;
        }
        if (mc_xml_match(x, "<!DOCTYPE")) {
            x->pos += 9;
            int closed = 0;
            int bracket = 0;
            while (x->pos < x->len) {
                mc_u8 c = x->buf[x->pos++];
                if (c == '[') bracket++;
                else if (c == ']' && bracket > 0) bracket--;
                else if (c == '>' && bracket == 0) { closed = 1; break; }
            }
            if (!closed) {
                mc_xml_fail(x, MC_ERR_XML_SYNTAX);
                return;
            }
            continue;
        }
        break;
    }
}

struct mc_tag {
    char name[32];
    mc_u8 is_close;
    mc_u8 self_close;
};

static int mc_xml_read_tag(struct mc_xml *x, struct mc_tag *t)
{
    mc_zero(t, sizeof(*t));
    mc_xml_skip_trivia(x);
    if (x->err != MC_OK) return 0;
    if (x->pos >= x->len || x->buf[x->pos] != '<') {
        mc_xml_fail(x, MC_ERR_XML_SYNTAX);
        return 0;
    }
    x->pos++;
    if (x->pos < x->len && x->buf[x->pos] == '/') {
        t->is_close = 1;
        x->pos++;
    }
    mc_size n = 0;
    while (x->pos < x->len) {
        char c = (char)x->buf[x->pos];
        if (mc_is_space(c) || c == '/' || c == '>') break;
        if (n + 1 >= sizeof(t->name)) {
            mc_xml_fail(x, MC_ERR_XML_SYNTAX);
            return 0;
        }
        t->name[n++] = c;
        x->pos++;
    }
    t->name[n] = '\0';
    if (n == 0) {
        mc_xml_fail(x, MC_ERR_XML_SYNTAX);
        return 0;
    }
    // Skip attributes (e.g. version="1.0") until '>' or '/>'.
    char quote = 0;
    while (x->pos < x->len) {
        char c = (char)x->buf[x->pos++];
        if (quote) {
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') { quote = c; continue; }
        if (c == '/') {
            if (t->is_close || x->pos >= x->len || x->buf[x->pos] != '>') {
                mc_xml_fail(x, MC_ERR_XML_SYNTAX);
                return 0;
            }
            t->self_close = 1;
            x->pos++;
            return 1;
        }
        if (c == '>') return 1;
    }
    mc_xml_fail(x, MC_ERR_XML_SYNTAX);
    return 0;
}

static int mc_decode_entity(struct mc_xml *x, char *out)
{
    mc_size start = x->pos;
    while (x->pos < x->len && x->buf[x->pos] != ';' && x->pos - start < 12U) x->pos++;
    if (x->pos >= x->len || x->buf[x->pos] != ';') {
        mc_xml_fail(x, MC_ERR_XML_SYNTAX);
        return 0;
    }
    mc_size elen = x->pos - start;
    const char *e = (const char *)(x->buf + start);
    x->pos++; // consume ';'
    if (elen == 3 && mc_memeq(e, "amp", 3))  { *out = '&'; return 1; }
    if (elen == 2 && mc_memeq(e, "lt", 2))   { *out = '<'; return 1; }
    if (elen == 2 && mc_memeq(e, "gt", 2))   { *out = '>'; return 1; }
    if (elen == 4 && mc_memeq(e, "quot", 4)) { *out = '"'; return 1; }
    if (elen == 4 && mc_memeq(e, "apos", 4)) { *out = '\''; return 1; }
    if (elen >= 2 && e[0] == '#') {
        mc_u32 code = 0;
        mc_size i = 1;
        if (e[1] == 'x' || e[1] == 'X') {
            i = 2;
            if (i >= elen) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
            for (; i < elen; ++i) {
                char c = e[i];
                mc_u32 d;
                if (c >= '0' && c <= '9') d = (mc_u32)(c - '0');
                else if (c >= 'a' && c <= 'f') d = (mc_u32)(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') d = (mc_u32)(c - 'A' + 10);
                else { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
                if (code > (0x10FFFFU >> 4)) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
                code = (code << 4) | d;
            }
        } else {
            for (; i < elen; ++i) {
                if (e[i] < '0' || e[i] > '9') { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
                mc_u32 d = (mc_u32)(e[i] - '0');
                if (code > (0x10FFFFU - d) / 10U) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
                code = code * 10U + d;
            }
        }
        if (code == 0 || code > 0x10FFFFU) {
            mc_xml_fail(x, MC_ERR_XML_SYNTAX);
            return 0;
        }
        *out = (code <= 0x7FU) ? (char)code : '?';
        return 1;
    }
    mc_xml_fail(x, MC_ERR_XML_SYNTAX);
    return 0;
}

static int mc_xml_read_text(struct mc_xml *x, const char *close_tag, char *out, mc_size cap, mc_size *out_len)
{
    mc_size n = 0;
    mc_size close_len = mc_strlen(close_tag);
    while (x->pos < x->len) {
        if (x->buf[x->pos] == '<') {
            if (mc_xml_match(x, "<!--")) {
                // Skip only the comment itself; preserve surrounding whitespace in text nodes.
                mc_xml_skip_comment(x);
                if (x->err != MC_OK) return 0;
                continue;
            }
            if (x->pos + 2 + close_len < x->len && x->buf[x->pos + 1] == '/' &&
                mc_memeq(x->buf + x->pos + 2, close_tag, close_len) &&
                x->buf[x->pos + 2 + close_len] == '>') {
                x->pos += 3 + close_len;
                if (out && cap > 0) out[n] = '\0';
                if (out_len) *out_len = n;
                return 1;
            }
            mc_xml_fail(x, MC_ERR_XML_SYNTAX);
            return 0;
        }
        char ch = (char)x->buf[x->pos++];
        if (ch == '&') {
            if (!mc_decode_entity(x, &ch)) return 0;
        }
        if (out && cap > 0) {
            if (n + 1 >= cap) {
                mc_xml_fail(x, MC_ERR_OVERFLOW);
                return 0;
            }
            out[n] = ch;
        }
        n++;
    }
    mc_xml_fail(x, MC_ERR_XML_SYNTAX);
    return 0;
}

static int mc_b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int mc_parse_uint_str(const char *s, mc_u64 *out)
{
    if (!s || !s[0]) return 0;
    const char *p = s;
    while (mc_is_space(*p)) p++;
    if (*p == '-') return 0;
    if (*p == '+') p++;
    if (*p == '\0') return 0;
    mc_u64 val = 0;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
        if (*p == '\0') return 0;
        while (*p && !mc_is_space(*p)) {
            char c = *p++;
            mc_u64 d;
            if (c >= '0' && c <= '9') d = (mc_u64)(c - '0');
            else if (c >= 'a' && c <= 'f') d = (mc_u64)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = (mc_u64)(c - 'A' + 10);
            else return 0;
            if (val > (0xFFFFFFFFFFFFFFFFULL >> 4)) return 0;
            val = (val << 4) | d;
        }
    } else {
        while (*p && !mc_is_space(*p)) {
            if (*p < '0' || *p > '9') return 0;
            mc_u64 d = (mc_u64)(*p++ - '0');
            if (val > (0xFFFFFFFFFFFFFFFFULL - d) / 10ULL) return 0;
            val = val * 10ULL + d;
        }
    }
    while (mc_is_space(*p)) p++;
    if (*p != '\0') return 0;
    *out = val;
    return 1;
}

static int mc_xml_read_string_val(struct mc_xml *x, const struct mc_tag *t, char *out, mc_size cap)
{
    if (!mc_streq(t->name, "string")) {
        mc_xml_fail(x, MC_ERR_BAD_TYPE);
        return 0;
    }
    if (t->self_close) {
        if (out && cap > 0) out[0] = '\0';
        return 1;
    }
    return mc_xml_read_text(x, "string", out, cap, NULL);
}

// Streaming base64 decoder directly from x->buf into out (zero stack staging buffer).
static int mc_xml_read_data_val(struct mc_xml *x, const struct mc_tag *t, mc_u8 *out, mc_size cap, mc_u32 *out_len)
{
    if (!mc_streq(t->name, "data")) {
        mc_xml_fail(x, MC_ERR_BAD_TYPE);
        return 0;
    }
    if (t->self_close) {
        if (out_len) *out_len = 0;
        return 1;
    }
    mc_u32 n = 0;
    int q[4];
    mc_size qn = 0;
    int pad = 0;
    while (x->pos < x->len) {
        if (x->buf[x->pos] == '<') {
            if (mc_xml_match(x, "<!--")) {
                mc_xml_skip_comment(x);
                if (x->err != MC_OK) return 0;
                continue;
            }
            if (x->pos + 7U <= x->len && mc_memeq(x->buf + x->pos, "</data>", 7U)) {
                x->pos += 7U;
                if (qn != 0) {
                    mc_xml_fail(x, MC_ERR_BAD_BASE64);
                    return 0;
                }
                if (out_len) *out_len = n;
                return 1;
            }
            mc_xml_fail(x, MC_ERR_XML_SYNTAX);
            return 0;
        }
        char c = (char)x->buf[x->pos++];
        if (mc_is_space(c)) continue;
        if (c == '=') {
            if (qn < 2) { mc_xml_fail(x, MC_ERR_BAD_BASE64); return 0; }
            q[qn++] = 0;
            pad++;
            if (pad > 2) { mc_xml_fail(x, MC_ERR_BAD_BASE64); return 0; }
        } else {
            if (pad > 0) { mc_xml_fail(x, MC_ERR_BAD_BASE64); return 0; }
            int v = mc_b64_val(c);
            if (v < 0) { mc_xml_fail(x, MC_ERR_BAD_BASE64); return 0; }
            q[qn++] = v;
        }
        if (qn == 4) {
            mc_u32 emit = (pad == 0) ? 3U : (pad == 1 ? 2U : 1U);
            if (emit > cap - n) {
                mc_xml_fail(x, MC_ERR_OVERFLOW);
                return 0;
            }
            mc_u32 triple = ((mc_u32)q[0] << 18) | ((mc_u32)q[1] << 12) | ((mc_u32)q[2] << 6) | (mc_u32)q[3];
            out[n++] = (mc_u8)((triple >> 16) & 0xFFU);
            if (emit >= 2U) out[n++] = (mc_u8)((triple >> 8) & 0xFFU);
            if (emit >= 3U) out[n++] = (mc_u8)(triple & 0xFFU);
            qn = 0;
        }
    }
    mc_xml_fail(x, MC_ERR_XML_SYNTAX);
    return 0;
}

static int mc_xml_read_bool_val(struct mc_xml *x, const struct mc_tag *t, mc_u8 *out)
{
    if (mc_streq(t->name, "true") && t->self_close) { *out = 1; return 1; }
    if (mc_streq(t->name, "false") && t->self_close) { *out = 0; return 1; }
    mc_xml_fail(x, MC_ERR_BAD_TYPE);
    return 0;
}

static int mc_xml_read_u64_val(struct mc_xml *x, const struct mc_tag *t, mc_u64 *out)
{
    if (!mc_streq(t->name, "integer") || t->self_close) {
        mc_xml_fail(x, MC_ERR_BAD_TYPE);
        return 0;
    }
    char num[40];
    if (!mc_xml_read_text(x, "integer", num, sizeof(num), NULL)) return 0;
    if (!mc_parse_uint_str(num, out)) {
        mc_xml_fail(x, MC_ERR_BAD_INT);
        return 0;
    }
    return 1;
}

static int mc_xml_read_u32_val(struct mc_xml *x, const struct mc_tag *t, mc_u32 *out)
{
    mc_u64 v = 0;
    if (!mc_xml_read_u64_val(x, t, &v)) return 0;
    if (v > 0xFFFFFFFFULL) {
        mc_xml_fail(x, MC_ERR_BAD_INT);
        return 0;
    }
    *out = (mc_u32)v;
    return 1;
}

static int mc_xml_skip_value(struct mc_xml *x, const struct mc_tag *t, mc_u32 depth)
{
    if (depth > MUYU_CORE_MAX_XML_DEPTH) {
        mc_xml_fail(x, MC_ERR_DEPTH_LIMIT);
        return 0;
    }
    if (t->self_close) return 1;
    if (mc_streq(t->name, "dict")) {
        for (;;) {
            struct mc_tag k;
            if (!mc_xml_read_tag(x, &k)) return 0;
            if (k.is_close) {
                if (!mc_streq(k.name, "dict")) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
                return 1;
            }
            if (!mc_streq(k.name, "key")) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
            if (!k.self_close && !mc_xml_read_text(x, "key", NULL, 0, NULL)) return 0;
            struct mc_tag v;
            if (!mc_xml_read_tag(x, &v) || v.is_close) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
            if (!mc_xml_skip_value(x, &v, depth + 1)) return 0;
        }
    }
    if (mc_streq(t->name, "array")) {
        for (;;) {
            struct mc_tag e;
            if (!mc_xml_read_tag(x, &e)) return 0;
            if (e.is_close) {
                if (!mc_streq(e.name, "array")) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
                return 1;
            }
            if (!mc_xml_skip_value(x, &e, depth + 1)) return 0;
        }
    }
    if (mc_streq(t->name, "string") || mc_streq(t->name, "integer") ||
        mc_streq(t->name, "real") || mc_streq(t->name, "data") || mc_streq(t->name, "date")) {
        return mc_xml_read_text(x, t->name, NULL, 0, NULL);
    }
    mc_xml_fail(x, MC_ERR_XML_SYNTAX);
    return 0;
}

static int mc_xml_expect_dict_open(const struct mc_tag *t, struct mc_xml *x, int *empty)
{
    if (!mc_streq(t->name, "dict")) {
        mc_xml_fail(x, MC_ERR_BAD_TYPE);
        return 0;
    }
    *empty = t->self_close ? 1 : 0;
    return 1;
}

static int mc_xml_next_dict_key(struct mc_xml *x, char *key, mc_size cap, int *done)
{
    struct mc_tag t;
    *done = 0;
    if (!mc_xml_read_tag(x, &t)) return 0;
    if (t.is_close) {
        if (!mc_streq(t.name, "dict")) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
        *done = 1;
        return 1;
    }
    if (!mc_streq(t.name, "key")) {
        mc_xml_fail(x, MC_ERR_XML_SYNTAX);
        return 0;
    }
    if (t.self_close) {
        if (cap > 0) key[0] = '\0';
        return 1;
    }
    return mc_xml_read_text(x, "key", key, cap, NULL);
}

static int mc_format_nvram_name(char *out, mc_size cap, const char *guid, const char *name)
{
    mc_size nlen = mc_strlen(name);
    if (guid && guid[0]) {
        mc_size glen = mc_strlen(guid);
        if (glen >= cap || nlen >= cap - glen || glen + 1U + nlen >= cap) {
            return 0;
        }
        mc_copy(out, guid, glen);
        out[glen] = ':';
        mc_copy(out + glen + 1U, name, nlen);
        out[glen + 1U + nlen] = '\0';
        return 1;
    }
    if (nlen >= cap) return 0;
    mc_copy(out, name, nlen);
    out[nlen] = '\0';
    return 1;
}

static int mc_parse_nvram_add_guid(struct mc_xml *x, const char *guid, struct muyu_core_config *cfg)
{
    struct mc_tag dt;
    int empty = 0;
    if (!mc_xml_read_tag(x, &dt) || dt.is_close || !mc_xml_expect_dict_open(&dt, x, &empty)) return 0;
    if (empty) return 1;
    for (;;) {
        char key[MUYU_CORE_MAX_KEY_LEN];
        int done = 0;
        if (!mc_xml_next_dict_key(x, key, sizeof(key), &done)) return 0;
        if (done) return 1;
        struct mc_tag vt;
        if (!mc_xml_read_tag(x, &vt) || vt.is_close) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }

        if (mc_streq(key, "boot-args") &&
            (mc_strcasecmp(guid, MUYU_CORE_APPLE_COMMON_GUID) == 0 ||
             mc_strcasecmp(guid, MUYU_CORE_APPLE_SYSTEM_GUID) == 0)) {
            if (!mc_xml_read_string_val(x, &vt, cfg->boot_args, sizeof(cfg->boot_args))) return 0;
            cfg->has_boot_args = 1;
            continue;
        }
        if (cfg->nvram_add_count >= MUYU_CORE_MAX_NVRAM_ADD) {
            mc_xml_fail(x, MC_ERR_OVERFLOW);
            return 0;
        }
        struct muyu_core_nvram_var *var = &cfg->nvram_add[cfg->nvram_add_count];
        mc_zero(var, sizeof(*var));
        if (!mc_format_nvram_name(var->name, sizeof(var->name), guid, key)) {
            mc_xml_fail(x, MC_ERR_OVERFLOW);
            return 0;
        }
        if (mc_streq(vt.name, "string")) {
            if (!mc_xml_read_string_val(x, &vt, (char *)var->data, sizeof(var->data))) return 0;
            var->len = (mc_u32)mc_strlen((const char *)var->data);
            cfg->nvram_add_count++;
        } else if (mc_streq(vt.name, "data")) {
            if (!mc_xml_read_data_val(x, &vt, var->data, sizeof(var->data), &var->len)) return 0;
            cfg->nvram_add_count++;
        } else if (mc_streq(vt.name, "integer")) {
            mc_u64 v = 0;
            if (!mc_xml_read_u64_val(x, &vt, &v)) return 0;
            mc_size enc_len = (v > 0xFFFFFFFFULL) ? 8U : 4U;
            for (mc_size i = 0; i < enc_len; ++i) var->data[i] = (mc_u8)((v >> (i * 8)) & 0xFFU);
            var->len = (mc_u32)enc_len;
            cfg->nvram_add_count++;
        } else if (mc_streq(vt.name, "true") || mc_streq(vt.name, "false")) {
            mc_u8 b = 0;
            if (!mc_xml_read_bool_val(x, &vt, &b)) return 0;
            var->data[0] = b;
            var->len = 1;
            cfg->nvram_add_count++;
        } else {
            mc_xml_fail(x, MC_ERR_BAD_TYPE);
            return 0;
        }
    }
}

static int mc_parse_nvram_del_guid(struct mc_xml *x, const char *guid, struct muyu_core_config *cfg)
{
    struct mc_tag at;
    if (!mc_xml_read_tag(x, &at) || at.is_close || !mc_streq(at.name, "array")) {
        mc_xml_fail(x, MC_ERR_BAD_TYPE);
        return 0;
    }
    if (at.self_close) return 1;
    for (;;) {
        struct mc_tag et;
        if (!mc_xml_read_tag(x, &et)) return 0;
        if (et.is_close) {
            if (!mc_streq(et.name, "array")) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
            return 1;
        }
        char var_name[MUYU_CORE_MAX_KEY_LEN];
        if (!mc_xml_read_string_val(x, &et, var_name, sizeof(var_name))) return 0;
        if (var_name[0]) {
            if (cfg->nvram_del_count >= MUYU_CORE_MAX_NVRAM_DELETE) {
                mc_xml_fail(x, MC_ERR_OVERFLOW);
                return 0;
            }
            if (!mc_format_nvram_name(cfg->nvram_del[cfg->nvram_del_count].name,
                                      sizeof(cfg->nvram_del[0].name), guid, var_name)) {
                mc_xml_fail(x, MC_ERR_OVERFLOW);
                return 0;
            }
            cfg->nvram_del_count++;
        }
    }
}

static int mc_parse_devprops_path(struct mc_xml *x, const char *path, struct muyu_core_config *cfg)
{
    struct mc_tag dt;
    int empty = 0;
    if (!mc_xml_read_tag(x, &dt) || dt.is_close || !mc_xml_expect_dict_open(&dt, x, &empty)) return 0;
    if (empty) return 1;
    for (;;) {
        char key[MUYU_CORE_MAX_DEVPROP_KEY];
        int done = 0;
        if (!mc_xml_next_dict_key(x, key, sizeof(key), &done)) return 0;
        if (done) return 1;
        struct mc_tag vt;
        if (!mc_xml_read_tag(x, &vt) || vt.is_close) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
        if (cfg->devprop_count >= MUYU_CORE_MAX_DEVPROPS) {
            mc_xml_fail(x, MC_ERR_OVERFLOW);
            return 0;
        }
        struct muyu_core_devprop *dp = &cfg->devprops[cfg->devprop_count];
        mc_zero(dp, sizeof(*dp));
        mc_strcopy(dp->path, sizeof(dp->path), path);
        mc_strcopy(dp->key, sizeof(dp->key), key);
        if (mc_streq(vt.name, "string")) {
            if (!mc_xml_read_string_val(x, &vt, (char *)dp->data, sizeof(dp->data))) return 0;
            dp->len = (mc_u32)mc_strlen((const char *)dp->data) + 1U;
            dp->type = (mc_u8)MC_DEVPROP_STRING;
            cfg->devprop_count++;
        } else if (mc_streq(vt.name, "data")) {
            if (!mc_xml_read_data_val(x, &vt, dp->data, sizeof(dp->data), &dp->len)) return 0;
            dp->type = (mc_u8)MC_DEVPROP_DATA;
            cfg->devprop_count++;
        } else if (mc_streq(vt.name, "integer")) {
            mc_u64 v = 0;
            if (!mc_xml_read_u64_val(x, &vt, &v)) return 0;
            mc_size enc_len = (v > 0xFFFFFFFFULL) ? 8U : 4U;
            for (mc_size i = 0; i < enc_len; ++i) dp->data[i] = (mc_u8)((v >> (i * 8)) & 0xFFU);
            dp->len = (mc_u32)enc_len;
            dp->type = (mc_u8)MC_DEVPROP_INTEGER;
            cfg->devprop_count++;
        } else if (mc_streq(vt.name, "true") || mc_streq(vt.name, "false")) {
            mc_u8 b = 0;
            if (!mc_xml_read_bool_val(x, &vt, &b)) return 0;
            mc_put_le32(dp->data, b ? 1U : 0U);
            dp->len = 4U;
            dp->type = (mc_u8)MC_DEVPROP_BOOL;
            cfg->devprop_count++;
        } else {
            mc_xml_fail(x, MC_ERR_BAD_TYPE);
            return 0;
        }
    }
}

static int mc_parse_device_properties(struct mc_xml *x, struct muyu_core_config *cfg)
{
    struct mc_tag dt;
    int empty = 0;
    if (!mc_xml_read_tag(x, &dt) || dt.is_close || !mc_xml_expect_dict_open(&dt, x, &empty)) return 0;
    if (empty) return 1;
    for (;;) {
        char key[32];
        int done = 0;
        if (!mc_xml_next_dict_key(x, key, sizeof(key), &done)) return 0;
        if (done) return 1;
        if (mc_streq(key, "Add")) {
            struct mc_tag adt;
            int aempty = 0;
            if (!mc_xml_read_tag(x, &adt) || adt.is_close || !mc_xml_expect_dict_open(&adt, x, &aempty)) return 0;
            if (!aempty) {
                for (;;) {
                    char path[MUYU_CORE_MAX_DEVPATH_LEN];
                    int pdone = 0;
                    if (!mc_xml_next_dict_key(x, path, sizeof(path), &pdone)) return 0;
                    if (pdone) break;
                    if (!mc_parse_devprops_path(x, path, cfg)) return 0;
                }
            }
        } else {
            struct mc_tag vt;
            if (!mc_xml_read_tag(x, &vt) || vt.is_close || !mc_xml_skip_value(x, &vt, 3)) return 0;
        }
    }
}

static int mc_parse_nvram(struct mc_xml *x, struct muyu_core_config *cfg)
{
    struct mc_tag dt;
    int empty = 0;
    if (!mc_xml_read_tag(x, &dt) || dt.is_close || !mc_xml_expect_dict_open(&dt, x, &empty)) return 0;
    if (empty) return 1;
    for (;;) {
        char key[32];
        int done = 0;
        if (!mc_xml_next_dict_key(x, key, sizeof(key), &done)) return 0;
        if (done) return 1;
        if (mc_streq(key, "Add")) {
            struct mc_tag adt;
            int aempty = 0;
            if (!mc_xml_read_tag(x, &adt) || adt.is_close || !mc_xml_expect_dict_open(&adt, x, &aempty)) return 0;
            if (!aempty) {
                for (;;) {
                    char guid[48];
                    int gdone = 0;
                    if (!mc_xml_next_dict_key(x, guid, sizeof(guid), &gdone)) return 0;
                    if (gdone) break;
                    if (!mc_parse_nvram_add_guid(x, guid, cfg)) return 0;
                }
            }
        } else if (mc_streq(key, "Delete")) {
            struct mc_tag ddt;
            int dempty = 0;
            if (!mc_xml_read_tag(x, &ddt) || ddt.is_close || !mc_xml_expect_dict_open(&ddt, x, &dempty)) return 0;
            if (!dempty) {
                for (;;) {
                    char guid[48];
                    int gdone = 0;
                    if (!mc_xml_next_dict_key(x, guid, sizeof(guid), &gdone)) return 0;
                    if (gdone) break;
                    if (!mc_parse_nvram_del_guid(x, guid, cfg)) return 0;
                }
            }
        } else {
            struct mc_tag vt;
            if (!mc_xml_read_tag(x, &vt) || vt.is_close || !mc_xml_skip_value(x, &vt, 3)) return 0;
        }
    }
}

static int mc_parse_kernel_block_entry(struct mc_xml *x, struct muyu_core_kernel_block *b)
{
    mc_zero(b, sizeof(*b));
    mc_strcopy(b->arch, sizeof(b->arch), "Any");
    b->strategy = MC_BLOCK_STRATEGY_DISABLE;
    for (;;) {
        char key[32];
        int done = 0;
        if (!mc_xml_next_dict_key(x, key, sizeof(key), &done)) return 0;
        if (done) return 1;
        struct mc_tag vt;
        if (!mc_xml_read_tag(x, &vt) || vt.is_close) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
        if (mc_streq(key, "Identifier")) {
            if (!mc_xml_read_string_val(x, &vt, b->identifier, sizeof(b->identifier))) return 0;
        } else if (mc_streq(key, "Arch")) {
            if (!mc_xml_read_string_val(x, &vt, b->arch, sizeof(b->arch))) return 0;
        } else if (mc_streq(key, "Comment")) {
            if (!mc_xml_read_string_val(x, &vt, b->comment, sizeof(b->comment))) return 0;
        } else if (mc_streq(key, "MinKernel")) {
            if (!mc_xml_read_string_val(x, &vt, b->min_kernel, sizeof(b->min_kernel))) return 0;
        } else if (mc_streq(key, "MaxKernel")) {
            if (!mc_xml_read_string_val(x, &vt, b->max_kernel, sizeof(b->max_kernel))) return 0;
        } else if (mc_streq(key, "Strategy")) {
            char strat[MUYU_CORE_MAX_STRATEGY_LEN];
            if (!mc_xml_read_string_val(x, &vt, strat, sizeof(strat))) return 0;
            if (mc_strcasecmp(strat, "Exclude") == 0) b->strategy = MC_BLOCK_STRATEGY_EXCLUDE;
            else b->strategy = MC_BLOCK_STRATEGY_DISABLE;
        } else if (mc_streq(key, "Enabled")) {
            if (!mc_xml_read_bool_val(x, &vt, &b->enabled)) return 0;
        } else {
            if (!mc_xml_skip_value(x, &vt, 4)) return 0;
        }
    }
}

static int mc_parse_kernel_patch_entry(struct mc_xml *x, struct muyu_core_kernel_patch *p)
{
    mc_zero(p, sizeof(*p));
    mc_strcopy(p->arch, sizeof(p->arch), "Any");
    for (;;) {
        char key[32];
        int done = 0;
        if (!mc_xml_next_dict_key(x, key, sizeof(key), &done)) return 0;
        if (done) return 1;
        struct mc_tag vt;
        if (!mc_xml_read_tag(x, &vt) || vt.is_close) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
        if (mc_streq(key, "Identifier")) {
            if (!mc_xml_read_string_val(x, &vt, p->identifier, sizeof(p->identifier))) return 0;
        } else if (mc_streq(key, "Base")) {
            if (!mc_xml_read_string_val(x, &vt, p->base, sizeof(p->base))) return 0;
        } else if (mc_streq(key, "Arch")) {
            if (!mc_xml_read_string_val(x, &vt, p->arch, sizeof(p->arch))) return 0;
        } else if (mc_streq(key, "Comment")) {
            if (!mc_xml_read_string_val(x, &vt, p->comment, sizeof(p->comment))) return 0;
        } else if (mc_streq(key, "MinKernel")) {
            if (!mc_xml_read_string_val(x, &vt, p->min_kernel, sizeof(p->min_kernel))) return 0;
        } else if (mc_streq(key, "MaxKernel")) {
            if (!mc_xml_read_string_val(x, &vt, p->max_kernel, sizeof(p->max_kernel))) return 0;
        } else if (mc_streq(key, "Find")) {
            if (!mc_xml_read_data_val(x, &vt, p->find, sizeof(p->find), &p->find_len)) return 0;
        } else if (mc_streq(key, "Mask")) {
            if (!mc_xml_read_data_val(x, &vt, p->mask, sizeof(p->mask), &p->mask_len)) return 0;
        } else if (mc_streq(key, "Replace")) {
            if (!mc_xml_read_data_val(x, &vt, p->replace, sizeof(p->replace), &p->replace_len)) return 0;
        } else if (mc_streq(key, "ReplaceMask")) {
            if (!mc_xml_read_data_val(x, &vt, p->replace_mask, sizeof(p->replace_mask), &p->replace_mask_len)) return 0;
        } else if (mc_streq(key, "Count")) {
            if (!mc_xml_read_u32_val(x, &vt, &p->count)) return 0;
        } else if (mc_streq(key, "Limit")) {
            if (!mc_xml_read_u32_val(x, &vt, &p->limit)) return 0;
        } else if (mc_streq(key, "Skip")) {
            if (!mc_xml_read_u32_val(x, &vt, &p->skip)) return 0;
        } else if (mc_streq(key, "Enabled")) {
            if (!mc_xml_read_bool_val(x, &vt, &p->enabled)) return 0;
        } else {
            if (!mc_xml_skip_value(x, &vt, 4)) return 0;
        }
    }
}

static int mc_parse_kernel(struct mc_xml *x, struct muyu_core_config *cfg)
{
    struct mc_tag dt;
    int empty = 0;
    if (!mc_xml_read_tag(x, &dt) || dt.is_close || !mc_xml_expect_dict_open(&dt, x, &empty)) return 0;
    if (empty) return 1;
    for (;;) {
        char key[32];
        int done = 0;
        if (!mc_xml_next_dict_key(x, key, sizeof(key), &done)) return 0;
        if (done) return 1;
        struct mc_tag vt;
        if (!mc_xml_read_tag(x, &vt) || vt.is_close) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
        if (mc_streq(key, "Block")) {
            if (!mc_streq(vt.name, "array")) { mc_xml_fail(x, MC_ERR_BAD_TYPE); return 0; }
            if (vt.self_close) continue;
            for (;;) {
                struct mc_tag et;
                if (!mc_xml_read_tag(x, &et)) return 0;
                if (et.is_close) {
                    if (!mc_streq(et.name, "array")) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
                    break;
                }
                int bempty = 0;
                if (!mc_xml_expect_dict_open(&et, x, &bempty)) return 0;
                if (bempty) continue;
                if (cfg->block_count < MUYU_CORE_MAX_BLOCKS) {
                    if (!mc_parse_kernel_block_entry(x, &cfg->blocks[cfg->block_count++])) return 0;
                } else {
                    mc_xml_fail(x, MC_ERR_OVERFLOW);
                    return 0;
                }
            }
        } else if (mc_streq(key, "Patch")) {
            if (!mc_streq(vt.name, "array")) { mc_xml_fail(x, MC_ERR_BAD_TYPE); return 0; }
            if (vt.self_close) continue;
            for (;;) {
                struct mc_tag et;
                if (!mc_xml_read_tag(x, &et)) return 0;
                if (et.is_close) {
                    if (!mc_streq(et.name, "array")) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
                    break;
                }
                int pempty = 0;
                if (!mc_xml_expect_dict_open(&et, x, &pempty)) return 0;
                if (pempty) continue;
                if (cfg->patch_count < MUYU_CORE_MAX_PATCHES) {
                    if (!mc_parse_kernel_patch_entry(x, &cfg->patches[cfg->patch_count++])) return 0;
                } else {
                    mc_xml_fail(x, MC_ERR_OVERFLOW);
                    return 0;
                }
            }
        } else {
            if (!mc_xml_skip_value(x, &vt, 3)) return 0;
        }
    }
}

static int mc_parse_misc(struct mc_xml *x, struct muyu_core_config *cfg)
{
    struct mc_tag dt;
    int empty = 0;
    if (!mc_xml_read_tag(x, &dt) || dt.is_close || !mc_xml_expect_dict_open(&dt, x, &empty)) return 0;
    if (empty) return 1;
    for (;;) {
        char key[32];
        int done = 0;
        if (!mc_xml_next_dict_key(x, key, sizeof(key), &done)) return 0;
        if (done) return 1;
        struct mc_tag st;
        if (!mc_xml_read_tag(x, &st) || st.is_close) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
        if (mc_streq(key, "Boot")) {
            int sempty = 0;
            if (!mc_xml_expect_dict_open(&st, x, &sempty)) return 0;
            if (sempty) continue;
            for (;;) {
                char bk[32];
                int bdone = 0;
                if (!mc_xml_next_dict_key(x, bk, sizeof(bk), &bdone)) return 0;
                if (bdone) break;
                struct mc_tag vt;
                if (!mc_xml_read_tag(x, &vt) || vt.is_close) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
                if (mc_streq(bk, "Profile")) {
                    if (!mc_xml_read_string_val(x, &vt, cfg->profile_name, sizeof(cfg->profile_name))) return 0;
                } else if (mc_streq(bk, "Timeout")) {
                    mc_u32 v = 0;
                    if (!mc_xml_read_u32_val(x, &vt, &v) || v > 300U) {
                        mc_xml_fail(x, MC_ERR_BAD_INT);
                        return 0;
                    }
                    cfg->boot_timeout = v;
                } else if (mc_streq(bk, "ShowPicker")) {
                    if (!mc_xml_read_bool_val(x, &vt, &cfg->show_picker)) return 0;
                } else if (mc_streq(bk, "PickerMode")) {
                    if (!mc_xml_read_string_val(x, &vt, cfg->picker_mode, sizeof(cfg->picker_mode))) return 0;
                } else {
                    if (!mc_xml_skip_value(x, &vt, 4)) return 0;
                }
            }
        } else if (mc_streq(key, "Debug")) {
            int sempty = 0;
            if (!mc_xml_expect_dict_open(&st, x, &sempty)) return 0;
            if (sempty) continue;
            for (;;) {
                char dk[32];
                int ddone = 0;
                if (!mc_xml_next_dict_key(x, dk, sizeof(dk), &ddone)) return 0;
                if (ddone) break;
                struct mc_tag vt;
                if (!mc_xml_read_tag(x, &vt) || vt.is_close) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
                if (mc_streq(dk, "DevProxy")) {
                    if (!mc_xml_read_bool_val(x, &vt, &cfg->dev_proxy)) return 0;
                } else if (mc_streq(dk, "DebugLevel")) {
                    mc_u32 v = 0;
                    if (!mc_xml_read_u32_val(x, &vt, &v) || v > 2U) {
                        mc_xml_fail(x, MC_ERR_BAD_INT);
                        return 0;
                    }
                    cfg->debug_level = v;
                } else if (mc_streq(dk, "Target")) {
                    if (!mc_xml_read_u32_val(x, &vt, &cfg->debug_target)) return 0;
                } else {
                    if (!mc_xml_skip_value(x, &vt, 4)) return 0;
                }
            }
        } else if (mc_streq(key, "Profiles")) {
            int sempty = 0;
            if (!mc_xml_expect_dict_open(&st, x, &sempty)) return 0;
            if (sempty) continue;
            for (;;) {
                char pname[MUYU_CORE_MAX_PROFILE_NAME];
                int pdone = 0;
                if (!mc_xml_next_dict_key(x, pname, sizeof(pname), &pdone)) return 0;
                if (pdone) break;
                struct mc_tag pt;
                int pempty = 0;
                if (!mc_xml_read_tag(x, &pt) || pt.is_close || !mc_xml_expect_dict_open(&pt, x, &pempty)) return 0;
                // Update existing profile with same name or append.
                struct muyu_core_profile *prof = NULL;
                for (mc_u32 i = 0; i < cfg->profile_count; ++i) {
                    if (mc_strcasecmp(cfg->profiles[i].name, pname) == 0) {
                        prof = &cfg->profiles[i];
                        break;
                    }
                }
                if (!prof) {
                    if (cfg->profile_count >= MUYU_CORE_MAX_PROFILES) {
                        mc_xml_fail(x, MC_ERR_OVERFLOW);
                        return 0;
                    }
                    prof = &cfg->profiles[cfg->profile_count++];
                    mc_zero(prof, sizeof(*prof));
                }
                mc_strcopy(prof->name, sizeof(prof->name), pname);
                if (pempty) continue;
                for (;;) {
                    char pk[32];
                    int pkdone = 0;
                    if (!mc_xml_next_dict_key(x, pk, sizeof(pk), &pkdone)) return 0;
                    if (pkdone) break;
                    struct mc_tag vt;
                    if (!mc_xml_read_tag(x, &vt) || vt.is_close) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
                    if (mc_streq(pk, "BootArgs")) {
                        if (!mc_xml_read_string_val(x, &vt, prof->boot_args, sizeof(prof->boot_args))) return 0;
                    } else if (mc_streq(pk, "Description")) {
                        if (!mc_xml_read_string_val(x, &vt, prof->description, sizeof(prof->description))) return 0;
                    } else {
                        if (!mc_xml_skip_value(x, &vt, 5)) return 0;
                    }
                }
            }
        } else {
            if (!mc_xml_skip_value(x, &st, 3)) return 0;
        }
    }
}

static int mc_parse_platform_info(struct mc_xml *x, struct muyu_core_config *cfg)
{
    struct mc_tag dt;
    int empty = 0;
    if (!mc_xml_read_tag(x, &dt) || dt.is_close || !mc_xml_expect_dict_open(&dt, x, &empty)) return 0;
    if (empty) return 1;
    struct muyu_core_platform_info *pi = &cfg->platform;
    for (;;) {
        char key[32];
        int done = 0;
        if (!mc_xml_next_dict_key(x, key, sizeof(key), &done)) return 0;
        if (done) return 1;
        struct mc_tag st;
        if (!mc_xml_read_tag(x, &st) || st.is_close) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
        if (mc_streq(key, "Generic")) {
            int sempty = 0;
            if (!mc_xml_expect_dict_open(&st, x, &sempty)) return 0;
            if (sempty) continue;
            for (;;) {
                char gk[32];
                int gdone = 0;
                if (!mc_xml_next_dict_key(x, gk, sizeof(gk), &gdone)) return 0;
                if (gdone) break;
                struct mc_tag vt;
                if (!mc_xml_read_tag(x, &vt) || vt.is_close) { mc_xml_fail(x, MC_ERR_XML_SYNTAX); return 0; }
                if (mc_streq(gk, "SystemSerialNumber")) {
                    char s[32];
                    if (!mc_xml_read_string_val(x, &vt, s, sizeof(s))) return 0;
                    if (mc_strlen(s) == MUYU_CORE_SERIAL_LEN) {
                        int ok = 1;
                        for (mc_size i = 0; i < MUYU_CORE_SERIAL_LEN; ++i) ok &= mc_is_upper_alnum((mc_u8)s[i]);
                        if (ok) { mc_strcopy(pi->serial, sizeof(pi->serial), s); pi->has_serial = 1; }
                    }
                } else if (mc_streq(gk, "MLB")) {
                    char s[32];
                    if (!mc_xml_read_string_val(x, &vt, s, sizeof(s))) return 0;
                    if (mc_strlen(s) == MUYU_CORE_MLB_LEN) {
                        int ok = 1;
                        for (mc_size i = 0; i < MUYU_CORE_MLB_LEN; ++i) ok &= mc_is_upper_alnum((mc_u8)s[i]);
                        if (ok) { mc_strcopy(pi->mlb, sizeof(pi->mlb), s); pi->has_mlb = 1; }
                    }
                } else if (mc_streq(gk, "ROM")) {
                    mc_u8 buf[16];
                    mc_u32 blen = 0;
                    if (!mc_xml_read_data_val(x, &vt, buf, sizeof(buf), &blen)) return 0;
                    if (blen == MUYU_CORE_ROM_LEN && !mc_is_zero(buf, blen) && (buf[0] & 1U) == 0) {
                        mc_copy(pi->rom, buf, MUYU_CORE_ROM_LEN);
                        pi->has_rom = 1;
                    }
                } else if (mc_streq(gk, "ECID")) {
                    if (mc_streq(vt.name, "data")) {
                        mc_u8 buf[16];
                        mc_u32 blen = 0;
                        if (!mc_xml_read_data_val(x, &vt, buf, sizeof(buf), &blen)) return 0;
                        if (blen == MUYU_CORE_ECID_LEN && !mc_is_zero(buf, blen)) {
                            mc_copy(pi->ecid, buf, MUYU_CORE_ECID_LEN);
                            pi->has_ecid = 1;
                        }
                    } else if (mc_streq(vt.name, "integer")) {
                        mc_u64 v = 0;
                        if (!mc_xml_read_u64_val(x, &vt, &v)) return 0;
                        if (v != 0) {
                            for (mc_size i = 0; i < 8; ++i) pi->ecid[i] = (mc_u8)((v >> (i * 8)) & 0xFFU);
                            pi->has_ecid = 1;
                        }
                    } else {
                        mc_xml_fail(x, MC_ERR_BAD_TYPE);
                        return 0;
                    }
                } else {
                    if (!mc_xml_skip_value(x, &vt, 4)) return 0;
                }
            }
        } else {
            if (!mc_xml_skip_value(x, &st, 3)) return 0;
        }
    }
}

int muyu_core_parse_plist(const mc_u8 *xml, mc_size xml_len, struct muyu_core_config *cfg)
{
    if (!cfg) return 0;
    muyu_core_init_defaults(cfg);
    if (!xml || xml_len == 0) {
        cfg->fallback_used = 1;
        cfg->parse_status = MC_ERR_EMPTY;
        return 0;
    }
    if (xml_len > MUYU_CORE_MAX_PLIST_BYTES) {
        cfg->fallback_used = 1;
        cfg->parse_status = MC_ERR_TOO_LARGE;
        return 0;
    }

    struct mc_xml x;
    x.buf = xml;
    x.len = xml_len;
    x.pos = 0;
    x.err = MC_OK;

    // Strip optional UTF-8 BOM.
    if (x.len >= 3 && x.buf[0] == 0xEF && x.buf[1] == 0xBB && x.buf[2] == 0xBF) {
        x.pos = 3;
    }

    struct mc_tag plist_tag;
    if (!mc_xml_read_tag(&x, &plist_tag) || plist_tag.is_close || plist_tag.self_close ||
        !mc_streq(plist_tag.name, "plist")) {
        muyu_core_init_defaults(cfg);
        cfg->fallback_used = 1;
        cfg->parse_status = (x.err != MC_OK) ? x.err : MC_ERR_XML_SYNTAX;
        return 0;
    }

    struct mc_tag root_tag;
    int root_empty = 0;
    if (!mc_xml_read_tag(&x, &root_tag) || root_tag.is_close || !mc_streq(root_tag.name, "dict")) {
        muyu_core_init_defaults(cfg);
        cfg->fallback_used = 1;
        cfg->parse_status = (x.err != MC_OK) ? x.err : MC_ERR_ROOT_NOT_DICT;
        return 0;
    }
    root_empty = root_tag.self_close ? 1 : 0;

    if (!root_empty) {
        for (;;) {
            char section[32];
            int done = 0;
            if (!mc_xml_next_dict_key(&x, section, sizeof(section), &done)) goto fail;
            if (done) break;
            if (mc_streq(section, "NVRAM")) {
                if (!mc_parse_nvram(&x, cfg)) goto fail;
            } else if (mc_streq(section, "DeviceProperties")) {
                if (!mc_parse_device_properties(&x, cfg)) goto fail;
            } else if (mc_streq(section, "Kernel")) {
                if (!mc_parse_kernel(&x, cfg)) goto fail;
            } else if (mc_streq(section, "Misc")) {
                if (!mc_parse_misc(&x, cfg)) goto fail;
            } else if (mc_streq(section, "PlatformInfo")) {
                if (!mc_parse_platform_info(&x, cfg)) goto fail;
            } else {
                struct mc_tag vt;
                if (!mc_xml_read_tag(&x, &vt) || vt.is_close || !mc_xml_skip_value(&x, &vt, 2)) goto fail;
            }
        }
    }

    struct mc_tag close_plist;
    if (!mc_xml_read_tag(&x, &close_plist) || !close_plist.is_close || !mc_streq(close_plist.name, "plist")) {
        mc_xml_fail(&x, MC_ERR_XML_SYNTAX);
        goto fail;
    }
    mc_xml_skip_trivia(&x);
    if (x.err != MC_OK || x.pos != x.len) {
        mc_xml_fail(&x, MC_ERR_XML_SYNTAX);
        goto fail;
    }

    // PlatformInfo is considered present only if all 4 fields are valid, OR at least one valid field exists.
    // Specifically, mark present if any valid identity field is provided.
    cfg->platform.present = (cfg->platform.has_ecid || cfg->platform.has_rom ||
                             cfg->platform.has_serial || cfg->platform.has_mlb) ? 1 : 0;
    cfg->loaded_from_plist = 1;
    cfg->fallback_used = 0;
    cfg->parse_status = MC_OK;
    return 1;

fail:
    {
        enum muyu_core_parse_status err = (x.err != MC_OK) ? x.err : MC_ERR_XML_SYNTAX;
        muyu_core_init_defaults(cfg);
        cfg->fallback_used = 1;
        cfg->parse_status = err;
        return 0;
    }
}

// ---- Boot-args merge & split -----------------------------------------------

static mc_size mc_token_key_len(const char *tok, mc_size tok_len)
{
    for (mc_size i = 0; i < tok_len; ++i) {
        if (tok[i] == '=') return i;
    }
    return tok_len;
}

static int mc_key_match(const char *tok, mc_size tok_len, const char *key, mc_size key_len)
{
    mc_size tk = mc_token_key_len(tok, tok_len);
    return tk == key_len && mc_memeq(tok, key, key_len);
}

static int mc_key_is_reserved_tail(const char *key, mc_size key_len)
{
    return key_len == 15U && mc_memeq(key, "piano-boot-args", 15U);
}

static int mc_is_reserved_tail_key(const char *tok, mc_size tok_len)
{
    return mc_key_match(tok, tok_len, "piano-boot-args", 15U);
}

// Classifies a token in override (or delete-capable boot-args string):
//   0 = normal token (*out_key = tok, *out_key_len = key length before '=')
//   1 = valid delete token "!key" (*out_key = tok + 1, *out_key_len = tok_len - 1)
//  -1 = malformed delete token ("!" or "!key=val") — must be ignored/skipped
static int mc_classify_override_token(
    const char *tok,
    mc_size tok_len,
    const char **out_key,
    mc_size *out_key_len)
{
    if (tok_len > 0 && tok[0] == '!') {
        if (tok_len == 1U) return -1;
        for (mc_size i = 1U; i < tok_len; ++i) {
            if (tok[i] == '=') return -1;
        }
        if (out_key) *out_key = tok + 1U;
        if (out_key_len) *out_key_len = tok_len - 1U;
        return 1;
    }
    if (out_key) *out_key = tok;
    if (out_key_len) *out_key_len = mc_token_key_len(tok, tok_len);
    return 0;
}

static int mc_next_token(const char **cursor, const char **tok_ptr, mc_size *tok_len)
{
    if (!cursor || !*cursor) return 0;
    const char *p = *cursor;
    while (*p && mc_is_space(*p)) p++;
    if (!*p) {
        *cursor = p;
        return 0;
    }
    const char *start = p;
    while (*p && !mc_is_space(*p)) p++;
    *tok_ptr = start;
    *tok_len = (mc_size)(p - start);
    *cursor = p;
    return 1;
}

static int mc_find_last_for_key(
    const char *s,
    const char *key,
    mc_size key_len,
    const char **out_ptr,
    mc_size *out_len)
{
    int found = 0;
    const char *cur = s;
    const char *tp = NULL;
    mc_size tl = 0;
    while (mc_next_token(&cur, &tp, &tl)) {
        if (mc_key_match(tp, tl, key, key_len)) {
            if (out_ptr) *out_ptr = tp;
            if (out_len) *out_len = tl;
            found = 1;
        }
    }
    return found;
}

static int mc_find_last_action_for_key(
    const char *override,
    const char *key,
    mc_size key_len,
    const char **out_ptr,
    mc_size *out_len,
    int *out_is_del)
{
    int found = 0;
    const char *cur = override;
    const char *tp = NULL;
    mc_size tl = 0;
    while (mc_next_token(&cur, &tp, &tl)) {
        const char *kp = NULL;
        mc_size kl = 0;
        int kind = mc_classify_override_token(tp, tl, &kp, &kl);
        if (kind < 0) continue;
        if (kl == key_len && mc_memeq(kp, key, key_len)) {
            if (out_ptr) *out_ptr = (kind == 1) ? NULL : tp;
            if (out_len) *out_len = (kind == 1) ? 0U : tl;
            if (out_is_del) *out_is_del = (kind == 1);
            found = 1;
        }
    }
    return found;
}

static int mc_has_later_for_key(const char *after, const char *key, mc_size key_len)
{
    const char *cur = after;
    const char *tp = NULL;
    mc_size tl = 0;
    while (mc_next_token(&cur, &tp, &tl)) {
        if (mc_key_match(tp, tl, key, key_len)) return 1;
    }
    return 0;
}

static int mc_has_later_action_for_key(const char *after, const char *key, mc_size key_len)
{
    const char *cur = after;
    const char *tp = NULL;
    mc_size tl = 0;
    while (mc_next_token(&cur, &tp, &tl)) {
        const char *kp = NULL;
        mc_size kl = 0;
        int kind = mc_classify_override_token(tp, tl, &kp, &kl);
        if (kind < 0) continue;
        if (kl == key_len && mc_memeq(kp, key, key_len)) return 1;
    }
    return 0;
}

static int mc_extract_boot_args_del_key(const char *entry, const char **out_key, mc_size *out_len)
{
    if (!entry) return 0;
    const char *colon = NULL;
    for (const char *p = entry; *p; ++p) {
        if (*p == ':') { colon = p; break; }
    }
    if (!colon) return 0;
    mc_size glen = (mc_size)(colon - entry);
    char guid[48];
    if (glen == 0 || glen >= sizeof(guid)) return 0;
    mc_copy(guid, entry, glen);
    guid[glen] = '\0';
    if (mc_strcasecmp(guid, MUYU_CORE_APPLE_COMMON_GUID) != 0 &&
        mc_strcasecmp(guid, MUYU_CORE_APPLE_SYSTEM_GUID) != 0) {
        return 0;
    }
    const char *rest = colon + 1U;
    static const char kPrefix[] = "boot-args:";
    mc_size plen = sizeof(kPrefix) - 1U;
    mc_size rlen = mc_strlen(rest);
    if (rlen <= plen || !mc_memeq(rest, kPrefix, plen)) return 0;
    const char *key = rest + plen;
    mc_size klen = rlen - plen;
    if (mc_key_is_reserved_tail(key, klen)) return 0;
    for (mc_size i = 0; i < klen; ++i) {
        if (key[i] == '=' || mc_is_space(key[i])) return 0;
    }
    if (out_key) *out_key = key;
    if (out_len) *out_len = klen;
    return 1;
}

int muyu_core_is_boot_args_del_entry(const char *nvram_del_name)
{
    return mc_extract_boot_args_del_key(nvram_del_name, NULL, NULL);
}

static int mc_cfg_deletes_boot_arg(const struct muyu_core_config *cfg, const char *key, mc_size key_len)
{
    if (!cfg) return 0;
    for (mc_u32 i = 0; i < cfg->nvram_del_count && i < MUYU_CORE_MAX_NVRAM_DELETE; ++i) {
        const char *dk = NULL;
        mc_size dl = 0;
        if (mc_extract_boot_args_del_key(cfg->nvram_del[i].name, &dk, &dl)) {
            if (dl == key_len && mc_memeq(dk, key, key_len)) return 1;
        }
    }
    return 0;
}

int muyu_core_apply_boot_args_deletes(
    const char *base,
    const struct muyu_core_config *cfg,
    char *out,
    mc_size out_cap,
    mc_u32 *deleted_count)
{
    if (deleted_count) *deleted_count = 0;
    if (!out || out_cap == 0) return 0;
    out[0] = '\0';

    mc_size pos = 0;
    const char *cur = base;
    const char *tp = NULL;
    mc_size tl = 0;
    while (mc_next_token(&cur, &tp, &tl)) {
        if (mc_is_reserved_tail_key(tp, tl)) continue;
        mc_size klen = mc_token_key_len(tp, tl);
        if (mc_has_later_for_key(cur, tp, klen)) continue;
        if (mc_cfg_deletes_boot_arg(cfg, tp, klen)) {
            if (deleted_count) (*deleted_count)++;
            continue;
        }
        mc_size need = tl + (pos > 0 ? 1U : 0U);
        if (need >= out_cap - pos) {
            out[pos] = '\0';
            return 0;
        }
        if (pos > 0) out[pos++] = ' ';
        mc_copy(out + pos, tp, tl);
        pos += tl;
    }
    out[pos] = '\0';
    return 1;
}

int muyu_core_merge_boot_args_ex(
    const char *base,
    const char *override,
    char *out,
    mc_size out_cap,
    mc_u32 *overridden_count,
    mc_u32 *added_count,
    mc_u32 *deleted_count)
{
    if (overridden_count) *overridden_count = 0;
    if (added_count) *added_count = 0;
    if (deleted_count) *deleted_count = 0;
    if (!out || out_cap == 0) return 0;
    out[0] = '\0';

    mc_size pos = 0;
    const char *cur = base;
    const char *tp = NULL;
    mc_size tl = 0;

    // Pass 1: emit unique base tokens (last wins within base), substituting or deleting per override.
    while (mc_next_token(&cur, &tp, &tl)) {
        if (mc_is_reserved_tail_key(tp, tl)) continue;
        mc_size klen = mc_token_key_len(tp, tl);
        if (mc_has_later_for_key(cur, tp, klen)) continue;
        const char *emit_p = tp;
        mc_size emit_l = tl;
        const char *ov_p = NULL;
        mc_size ov_l = 0;
        int ov_del = 0;
        if (mc_find_last_action_for_key(override, tp, klen, &ov_p, &ov_l, &ov_del)) {
            if (ov_del) {
                if (deleted_count) (*deleted_count)++;
                continue;
            }
            if (ov_l != tl || !mc_memeq(ov_p, tp, tl)) {
                if (overridden_count) (*overridden_count)++;
            }
            emit_p = ov_p;
            emit_l = ov_l;
        }
        mc_size need = emit_l + (pos > 0 ? 1U : 0U);
        if (need >= out_cap - pos) {
            out[pos] = '\0';
            return 0;
        }
        if (pos > 0) out[pos++] = ' ';
        mc_copy(out + pos, emit_p, emit_l);
        pos += emit_l;
    }

    // Pass 2: append override tokens whose key was absent from base (last wins; deletes never emit).
    cur = override;
    while (mc_next_token(&cur, &tp, &tl)) {
        const char *kp = NULL;
        mc_size klen = 0;
        int kind = mc_classify_override_token(tp, tl, &kp, &klen);
        if (kind != 0) continue;
        if (mc_key_is_reserved_tail(kp, klen)) continue;
        if (mc_has_later_action_for_key(cur, kp, klen)) continue;
        if (mc_find_last_for_key(base, kp, klen, NULL, NULL)) continue;
        mc_size need = tl + (pos > 0 ? 1U : 0U);
        if (need >= out_cap - pos) {
            out[pos] = '\0';
            return 0;
        }
        if (pos > 0) out[pos++] = ' ';
        mc_copy(out + pos, tp, tl);
        pos += tl;
        if (added_count) (*added_count)++;
    }

    out[pos] = '\0';
    return 1;
}

int muyu_core_merge_boot_args(
    const char *base,
    const char *override,
    char *out,
    mc_size out_cap,
    mc_u32 *overridden_count,
    mc_u32 *added_count)
{
    return muyu_core_merge_boot_args_ex(
        base, override, out, out_cap, overridden_count, added_count, NULL);
}

static int mc_match_arg_key(const char *tok, mc_size len, const char *key)
{
    mc_size plen = mc_strlen(key);
    if (plen == 0 || len < plen || !mc_memeq(tok, key, plen)) return 0;
    // Explicit wildcard prefixes end with '-' (e.g. "ca-", "native-gop-display-").
    if (key[plen - 1] == '-') return 1;
    // Exact key names must match the full token or stop at '='.
    return len == plen || tok[plen] == '=';
}

static int mc_is_early_head_priority(const char *tok, mc_size len)
{
    // Critical early-boot XNU / kext keys placed first in head so they never
    // spill past the 512-byte early-read boundary into /chosen/piano-boot-args.
    static const char *const kEarlyPriority[] = {
        "-v", "piano-llcc-island-live", "kc-segment-release", "piano-sleep",
        "vm_compressor", "vm_compression_limit",
        "piano-wifi-irq", "piano-wifi-dp-msi", "piano-wifi-msi-mode",
        "piano-extra-ram", "sheng-smp", "native-ufs-root", "native-ufs-esp",
        "pstore-console", "droidvm-timebase-hz",
    };
    for (mc_size i = 0; i < sizeof(kEarlyPriority) / sizeof(kEarlyPriority[0]); ++i) {
        if (mc_match_arg_key(tok, len, kEarlyPriority[i])) return 1;
    }
    return 0;
}

static int mc_is_head_priority(const char *tok, mc_size len)
{
    if (mc_is_early_head_priority(tok, len)) return 1;
    static const char *const kPriority[] = {
        "ca-", "native-gop-display-", "offline-apfs-load", "data-persist",
        "data-store-flatten", "rootauth", "union-hide-lower", "armcpu-spi-ipi",
        "k27-deny-exec", "acm_fastsim", "panic_on_crash_disabled",
        "project-image", "piano-dpu", "piano-reset-after",
    };
    for (mc_size i = 0; i < sizeof(kPriority) / sizeof(kPriority[0]); ++i) {
        if (mc_match_arg_key(tok, len, kPriority[i])) return 1;
    }
    return 0;
}

static int mc_is_tail_only(const char *tok, mc_size len)
{
    static const char *const kTail[] = {
        "piano-wifi-", "piano-video-", "piano-usbhost-", "sm8750-bt-",
    };
    for (mc_size i = 0; i < sizeof(kTail) / sizeof(kTail[0]); ++i) {
        if (mc_match_arg_key(tok, len, kTail[i])) return 1;
    }
    return 0;
}

int muyu_core_split_boot_args(
    const char *merged,
    char *head,
    mc_size head_cap,
    char *tail,
    mc_size tail_cap)
{
    if (!head || head_cap == 0) return 0;
    head[0] = '\0';
    if (tail && tail_cap > 0) tail[0] = '\0';

    // 64-byte bitset tracks up to 512 tokens with minimal stack usage.
    enum { MAX_SPLIT_TOKENS = 512 };
    mc_u8 placed[MAX_SPLIT_TOKENS / 8];
    mc_zero(placed, sizeof(placed));
    mc_size hpos = 0, tpos = 0;

    // Pass 1a: critical early-boot keys go FIRST so they stay inside the 512B head.
    // Pass 1b: remaining priority tokens fill next in head.
    const char *cur = NULL;
    const char *tp = NULL;
    mc_size tl = 0;
    mc_size idx = 0;
    for (int pass = 0; pass < 2; ++pass) {
        cur = merged;
        idx = 0;
        while (mc_next_token(&cur, &tp, &tl)) {
            if (idx >= MAX_SPLIT_TOKENS) return 0;
            if (!(placed[idx >> 3] & (mc_u8)(1U << (idx & 7U)))) {
                int take = (pass == 0)
                    ? mc_is_early_head_priority(tp, tl)
                    : (mc_is_head_priority(tp, tl) && !mc_is_tail_only(tp, tl));
                if (take) {
                    mc_size need = tl + (hpos > 0 ? 1U : 0U);
                    if (need < head_cap - hpos) {
                        if (hpos > 0) head[hpos++] = ' ';
                        mc_copy(head + hpos, tp, tl);
                        hpos += tl;
                        placed[idx >> 3] |= (mc_u8)(1U << (idx & 7U));
                    }
                }
            }
            idx++;
        }
    }

    // Pass 2: remaining non-tail-only tokens fill head, overflow goes to tail.
    cur = merged;
    idx = 0;
    while (mc_next_token(&cur, &tp, &tl)) {
        if (placed[idx >> 3] & (mc_u8)(1U << (idx & 7U))) {
            idx++;
            continue;
        }
        if (!mc_is_tail_only(tp, tl)) {
            mc_size need = tl + (hpos > 0 ? 1U : 0U);
            if (need < head_cap - hpos) {
                if (hpos > 0) head[hpos++] = ' ';
                mc_copy(head + hpos, tp, tl);
                hpos += tl;
                idx++;
                continue;
            }
        }
        if (!tail || tail_cap == 0) return 0;
        mc_size need = tl + (tpos > 0 ? 1U : 0U);
        if (need >= tail_cap - tpos) {
            head[hpos] = '\0';
            tail[tpos] = '\0';
            return 0;
        }
        if (tpos > 0) tail[tpos++] = ' ';
        mc_copy(tail + tpos, tp, tl);
        tpos += tl;
        idx++;
    }
    head[hpos] = '\0';
    if (tail && tail_cap > 0) tail[tpos] = '\0';
    return 1;
}

// ---- Kernel collection (Mach-O 64 fileset) helpers -------------------------

static mc_u8 *mc_kc_va_to_ptr(const struct muyu_core_kc_view *kc, mc_u64 va, mc_size need)
{
    if (!kc || !kc->mem || va < kc->base_va) return NULL;
    mc_u64 off = va - kc->base_va;
    if (off > kc->mem_size || need > kc->mem_size - off) return NULL;
    return kc->mem + off;
}

static mc_u8 *mc_kc_fileoff_to_ptr(const struct muyu_core_kc_view *kc, mc_u64 fileoff, mc_size need, mc_u64 *out_va)
{
    if (!kc || !kc->mem) return NULL;
    for (mc_u32 i = 0; i < kc->segment_count; ++i) {
        const struct muyu_core_kc_segment *seg = &kc->segments[i];
        if (fileoff >= seg->file_offset && fileoff - seg->file_offset <= seg->file_size &&
            need <= seg->file_size - (fileoff - seg->file_offset)) {
            mc_u64 va = seg->address + (fileoff - seg->file_offset);
            mc_u8 *p = mc_kc_va_to_ptr(kc, va, need);
            if (p) {
                if (out_va) *out_va = va;
                return p;
            }
        }
    }
    return NULL;
}

static int mc_kc_find_fileset_header(
    const struct muyu_core_kc_view *kc,
    const char *identifier,
    mc_u64 *out_hdr_va,
    mc_u64 *out_hdr_fileoff)
{
    if (!kc || !kc->mem || !identifier || !identifier[0]) return 0;
    mc_u8 *root = mc_kc_va_to_ptr(kc, kc->base_va, 32U);
    if (!root || mc_le32(root) != 0xFEEDFACFU) return 0;
    mc_u32 filetype = mc_le32(root + 12U);
    if (filetype != 12U) {
        // Standalone MH_EXECUTE: matches "kernel" / "com.apple.kernel".
        if (mc_streq(identifier, "kernel") || mc_streq(identifier, "com.apple.kernel")) {
            if (out_hdr_va) *out_hdr_va = kc->base_va;
            if (out_hdr_fileoff) *out_hdr_fileoff = 0;
            return 1;
        }
        return 0;
    }

    mc_u32 ncmds = mc_le32(root + 16U);
    mc_u32 sizeofcmds = mc_le32(root + 20U);
    if (32U + (mc_size)sizeofcmds > kc->mem_size) return 0;

    // Normalize OpenCore's shorthand "kernel" to "com.apple.kernel".
    const char *match_id = mc_streq(identifier, "kernel") ? "com.apple.kernel" : identifier;
    mc_size off = 32U;
    mc_size end = 32U + sizeofcmds;
    for (mc_u32 i = 0; i < ncmds && off + 8U <= end; ++i) {
        mc_u32 cmd = mc_le32(root + off);
        mc_u32 cmdsize = mc_le32(root + off + 4U);
        if (cmdsize < 8U || cmdsize > end - off) break;
        if (cmd == 0x80000035U && cmdsize >= 40U) { // LC_FILESET_ENTRY
            mc_u64 vmaddr = mc_le64(root + off + 8U);
            mc_u64 fileoff = mc_le64(root + off + 16U);
            mc_u32 name_off = mc_le32(root + off + 24U);
            if (name_off >= 32U && name_off < cmdsize) {
                const char *eid = (const char *)(root + off + name_off);
                mc_size maxlen = cmdsize - name_off;
                mc_size elen = 0;
                while (elen < maxlen && eid[elen]) elen++;
                if (elen < maxlen && mc_streq(eid, match_id)) {
                    if (out_hdr_va) *out_hdr_va = vmaddr;
                    if (out_hdr_fileoff) *out_hdr_fileoff = fileoff;
                    return 1;
                }
            }
        }
        off += cmdsize;
    }
    return 0;
}

struct mc_seg_span {
    mc_u8 *ptr;
    mc_size len;
    mc_u64 vmaddr;
};

// Collect individual non-__LINKEDIT LC_SEGMENT_64 spans for a Mach-O header.
// Never merges non-contiguous segments into a single [min, max] span that could
// cross unrelated kexts inside an MH_FILESET kernel collection.
static mc_u32 mc_macho_collect_segments(
    const struct muyu_core_kc_view *kc,
    mc_u64 hdr_va,
    struct mc_seg_span *out,
    mc_u32 max_out)
{
    mc_u8 *hdr = mc_kc_va_to_ptr(kc, hdr_va, 32U);
    if (!hdr || mc_le32(hdr) != 0xFEEDFACFU || !out || max_out == 0) return 0;
    mc_u32 ncmds = mc_le32(hdr + 16U);
    mc_u32 sizeofcmds = mc_le32(hdr + 20U);
    if (32U + (mc_size)sizeofcmds > (mc_size)(kc->mem + kc->mem_size - hdr)) return 0;

    mc_u32 count = 0;
    mc_size off = 32U;
    mc_size end = 32U + sizeofcmds;
    for (mc_u32 i = 0; i < ncmds && off + 8U <= end && count < max_out; ++i) {
        mc_u32 cmd = mc_le32(hdr + off);
        mc_u32 cmdsize = mc_le32(hdr + off + 4U);
        if (cmdsize < 8U || cmdsize > end - off) break;
        if (cmd == 0x19U && cmdsize >= 72U) { // LC_SEGMENT_64
            const char *segname = (const char *)(hdr + off + 8U);
            if (mc_memeq(segname, "__LINKEDIT\0", 11U)) {
                off += cmdsize;
                continue;
            }
            mc_u64 vmaddr = mc_le64(hdr + off + 24U);
            mc_u64 vmsize = mc_le64(hdr + off + 32U);
            if (vmsize > 0) {
                mc_u8 *p = mc_kc_va_to_ptr(kc, vmaddr, (mc_size)vmsize);
                if (p) {
                    out[count].ptr = p;
                    out[count].len = (mc_size)vmsize;
                    out[count].vmaddr = vmaddr;
                    count++;
                }
            }
        }
        off += cmdsize;
    }
    return count;
}

static int mc_macho_span(const struct muyu_core_kc_view *kc, mc_u64 hdr_va, mc_u64 target_va,
                         mc_u8 **out_ptr, mc_size *out_len)
{
    struct mc_seg_span segs[MUYU_CORE_MAX_KC_SEGMENTS];
    mc_u32 count = mc_macho_collect_segments(kc, hdr_va, segs, MUYU_CORE_MAX_KC_SEGMENTS);
    for (mc_u32 i = 0; i < count; ++i) {
        if (target_va >= segs[i].vmaddr && (target_va - segs[i].vmaddr) < (mc_u64)segs[i].len) {
            mc_size off = (mc_size)(target_va - segs[i].vmaddr);
            *out_ptr = segs[i].ptr + off;
            *out_len = segs[i].len - off;
            return 1;
        }
    }
    return 0;
}

static int mc_macho_find_section(
    const struct muyu_core_kc_view *kc,
    mc_u64 hdr_va,
    const char *seg_name,
    const char *sect_name,
    mc_u8 **out_ptr,
    mc_size *out_len)
{
    mc_u8 *hdr = mc_kc_va_to_ptr(kc, hdr_va, 32U);
    if (!hdr || mc_le32(hdr) != 0xFEEDFACFU) return 0;
    mc_u32 ncmds = mc_le32(hdr + 16U);
    mc_u32 sizeofcmds = mc_le32(hdr + 20U);
    if (32U + (mc_size)sizeofcmds > (mc_size)(kc->mem + kc->mem_size - hdr)) return 0;

    mc_size slen = mc_strlen(seg_name);
    mc_size tlen = mc_strlen(sect_name);
    mc_size off = 32U;
    mc_size end = 32U + sizeofcmds;
    for (mc_u32 i = 0; i < ncmds && off + 8U <= end; ++i) {
        mc_u32 cmd = mc_le32(hdr + off);
        mc_u32 cmdsize = mc_le32(hdr + off + 4U);
        if (cmdsize < 8U || cmdsize > end - off) break;
        if (cmd == 0x19U && cmdsize >= 72U) {
            const char *sn = (const char *)(hdr + off + 8U);
            mc_u32 nsects = mc_le32(hdr + off + 64U);
            int seg_ok = (slen <= 16U && mc_memeq(sn, seg_name, slen) && (slen == 16U || sn[slen] == '\0'));
            if (seg_ok && nsects <= (cmdsize - 72U) / 80U) {
                for (mc_u32 s = 0; s < nsects; ++s) {
                    const mc_u8 *sh = hdr + off + 72U + (mc_size)s * 80U;
                    const char *tn = (const char *)sh;
                    int sect_ok = (tlen <= 16U && mc_memeq(tn, sect_name, tlen) && (tlen == 16U || tn[tlen] == '\0'));
                    if (sect_ok) {
                        mc_u64 addr = mc_le64(sh + 32U);
                        mc_u64 sz = mc_le64(sh + 40U);
                        mc_u8 *p = mc_kc_va_to_ptr(kc, addr, (mc_size)sz);
                        if (!p) return 0;
                        *out_ptr = p;
                        *out_len = (mc_size)sz;
                        return 1;
                    }
                }
            }
        }
        off += cmdsize;
    }
    return 0;
}

static int mc_macho_find_symbol(
    const struct muyu_core_kc_view *kc,
    mc_u64 hdr_va,
    const char *sym_name,
    mc_u64 *out_va)
{
    mc_u8 *hdr = mc_kc_va_to_ptr(kc, hdr_va, 32U);
    if (!hdr || mc_le32(hdr) != 0xFEEDFACFU || !sym_name || !sym_name[0]) return 0;
    mc_u32 ncmds = mc_le32(hdr + 16U);
    mc_u32 sizeofcmds = mc_le32(hdr + 20U);
    if (32U + (mc_size)sizeofcmds > (mc_size)(kc->mem + kc->mem_size - hdr)) return 0;

    mc_size off = 32U;
    mc_size end = 32U + sizeofcmds;
    for (mc_u32 i = 0; i < ncmds && off + 8U <= end; ++i) {
        mc_u32 cmd = mc_le32(hdr + off);
        mc_u32 cmdsize = mc_le32(hdr + off + 4U);
        if (cmdsize < 8U || cmdsize > end - off) break;
        if (cmd == 0x2U && cmdsize >= 24U) { // LC_SYMTAB
            mc_u32 symoff = mc_le32(hdr + off + 8U);
            mc_u32 nsyms = mc_le32(hdr + off + 12U);
            mc_u32 stroff = mc_le32(hdr + off + 16U);
            mc_u32 strsize = mc_le32(hdr + off + 20U);
            mc_u8 *syms = mc_kc_fileoff_to_ptr(kc, symoff, (mc_size)nsyms * 16U, NULL);
            mc_u8 *strs = mc_kc_fileoff_to_ptr(kc, stroff, strsize, NULL);
            if (!syms || !strs) return 0;
            for (mc_u32 j = 0; j < nsyms; ++j) {
                const mc_u8 *nl = syms + (mc_size)j * 16U;
                mc_u32 strx = mc_le32(nl);
                mc_u8 n_type = nl[4];
                mc_u64 n_value = mc_le64(nl + 8U);
                // Skip debug stab entries (N_STAB = 0xE0) and undefined symbols (N_UNDF = 0x00).
                if ((n_type & 0xE0U) != 0U || (n_type & 0x0EU) == 0x00U) continue;
                if (strx >= strsize) continue;
                const char *cand = (const char *)(strs + strx);
                mc_size rem = strsize - strx;
                mc_size clen = 0;
                while (clen < rem && cand[clen]) clen++;
                if (clen >= rem) continue;
                if (mc_streq(cand, sym_name) || (cand[0] == '_' && mc_streq(cand + 1, sym_name))) {
                    *out_va = n_value;
                    return 1;
                }
            }
            return 0;
        }
        off += cmdsize;
    }
    return 0;
}

mc_u32 muyu_core_detect_darwin_version(const struct muyu_core_kc_view *kc)
{
    static const char kNeedle[] = "Darwin Kernel Version ";
    const mc_size nlen = sizeof(kNeedle) - 1U;
    if (!kc || !kc->mem || kc->mem_size < nlen + 5U) return 0;

    // Prefer scanning __TEXT,__const of com.apple.kernel if available.
    mc_u64 kva = 0;
    mc_u8 *scan = kc->mem;
    mc_size slen = kc->mem_size;
    if (mc_kc_find_fileset_header(kc, "com.apple.kernel", &kva, NULL)) {
        mc_u8 *sp = NULL;
        mc_size sz = 0;
        if (mc_macho_find_section(kc, kva, "__TEXT", "__const", &sp, &sz)) {
            scan = sp;
            slen = sz;
        }
    }
    if (slen < nlen + 5U) return 0;
    for (mc_size i = 0; i + nlen + 5U <= slen; ++i) {
        if (scan[i] == 'D' && mc_memeq(scan + i, kNeedle, nlen)) {
            char vbuf[MUYU_CORE_MAX_VER_LEN];
            mc_size j = 0;
            while (i + nlen + j < slen && j + 1 < sizeof(vbuf)) {
                char c = (char)scan[i + nlen + j];
                if ((c >= '0' && c <= '9') || c == '.') vbuf[j++] = c;
                else break;
            }
            vbuf[j] = '\0';
            mc_u32 ver = 0;
            if (j >= 3 && muyu_core_parse_kernel_version(vbuf, &ver) && ver != 0) {
                return ver;
            }
        }
    }
    return 0;
}

// ---- Kernel.Patch ----------------------------------------------------------

static enum muyu_core_patch_status mc_apply_patch_buffer_step(
    mc_u8 *buf,
    mc_size buf_len,
    const struct muyu_core_kernel_patch *patch,
    mc_u32 *seen_io,
    mc_u32 *replaced_io,
    mc_size *limit_rem_io,
    int has_limit)
{
    if (!buf || !patch) return MC_PATCH_INVALID_SPEC;
    if (!patch->enabled) return MC_PATCH_DISABLED;
    if (patch->replace_len == 0 || patch->replace_len > MUYU_CORE_MAX_PATTERN_LEN) return MC_PATCH_INVALID_SPEC;
    if (patch->find_len > MUYU_CORE_MAX_PATTERN_LEN ||
        patch->mask_len > MUYU_CORE_MAX_PATTERN_LEN ||
        patch->replace_mask_len > MUYU_CORE_MAX_PATTERN_LEN) return MC_PATCH_INVALID_SPEC;
    if (patch->find_len > 0 && patch->find_len != patch->replace_len) return MC_PATCH_INVALID_SPEC;
    if (patch->mask_len > 0 && patch->mask_len != patch->find_len) return MC_PATCH_INVALID_SPEC;
    if (patch->replace_mask_len > 0 && patch->replace_mask_len != patch->replace_len) return MC_PATCH_INVALID_SPEC;

    mc_size search_len = buf_len;
    if (has_limit && limit_rem_io) {
        if (*limit_rem_io < search_len) search_len = *limit_rem_io;
        *limit_rem_io -= search_len;
    }

    // Empty Find with valid Replace patches directly at offset 0 (used with Base).
    if (patch->find_len == 0) {
        if (patch->replace_len > search_len) return MC_PATCH_NOT_FOUND;
        if (*seen_io < patch->skip) {
            (*seen_io)++;
            return MC_PATCH_NOT_FOUND;
        }
        for (mc_size j = 0; j < patch->replace_len; ++j) {
            mc_u8 rm = (patch->replace_mask_len > 0) ? patch->replace_mask[j] : 0xFFU;
            buf[j] = (mc_u8)((buf[j] & (mc_u8)(~rm)) | (patch->replace[j] & rm));
        }
        (*replaced_io)++;
        return MC_PATCH_APPLIED;
    }

    if (patch->find_len > search_len) return MC_PATCH_NOT_FOUND;

    mc_u32 replaced_before = *replaced_io;
    mc_size last = search_len - patch->find_len;
    for (mc_size i = 0; i <= last; ++i) {
        int matched = 1;
        for (mc_size j = 0; j < patch->find_len; ++j) {
            mc_u8 m = (patch->mask_len > 0) ? patch->mask[j] : 0xFFU;
            if ((buf[i + j] & m) != (patch->find[j] & m)) {
                matched = 0;
                break;
            }
        }
        if (!matched) continue;
        if (*seen_io < patch->skip) {
            (*seen_io)++;
            continue;
        }
        for (mc_size j = 0; j < patch->replace_len; ++j) {
            mc_u8 rm = (patch->replace_mask_len > 0) ? patch->replace_mask[j] : 0xFFU;
            buf[i + j] = (mc_u8)((buf[i + j] & (mc_u8)(~rm)) | (patch->replace[j] & rm));
        }
        (*replaced_io)++;
        if (patch->count > 0 && *replaced_io >= patch->count) break;
        i += patch->find_len - 1U; // Avoid overlapping re-match.
    }

    return (*replaced_io > replaced_before) ? MC_PATCH_APPLIED : MC_PATCH_NOT_FOUND;
}

enum muyu_core_patch_status muyu_core_apply_patch_buffer(
    mc_u8 *buf,
    mc_size buf_len,
    const struct muyu_core_kernel_patch *patch,
    mc_u32 *out_replacements)
{
    mc_u32 seen = 0, replaced = 0;
    mc_size limit_rem = (patch && patch->limit > 0) ? (mc_size)patch->limit : buf_len;
    int has_limit = (patch && patch->limit > 0) ? 1 : 0;
    enum muyu_core_patch_status st =
        mc_apply_patch_buffer_step(buf, buf_len, patch, &seen, &replaced, &limit_rem, has_limit);
    if (out_replacements) *out_replacements = replaced;
    return st;
}

// ---- Kernel.Block (in-place zero-delta __PRELINK_INFO personality disable) -

static mc_size mc_find_bytes(const mc_u8 *hay, mc_size hlen, const char *needle, mc_size nlen)
{
    if (!hay || !needle || nlen == 0 || nlen > hlen) return hlen;
    for (mc_size i = 0; i + nlen <= hlen; ++i) {
        if (hay[i] == (mc_u8)needle[0] && mc_memeq(hay + i, needle, nlen)) return i;
    }
    return hlen;
}

static enum muyu_core_block_status mc_apply_block_in_prelink(
    struct muyu_core_kc_view *kc,
    const struct muyu_core_kernel_block *blk)
{
    mc_u8 *info = NULL;
    mc_size info_len = 0;
    if (!mc_macho_find_section(kc, kc->base_va, "__PRELINK_INFO", "__info", &info, &info_len)) {
        // Fallback: check fileset entry exists even if __PRELINK_INFO is absent.
        mc_u64 va = 0;
        if (mc_kc_find_fileset_header(kc, blk->identifier, &va, NULL)) {
            return MC_BLOCK_NO_PERSONALITIES;
        }
        return MC_BLOCK_ID_NOT_FOUND;
    }

    // Locate <key>CFBundleIdentifier</key><whitespace><string>ID</string> inside this kext's dict.
    static const char kIdKey[] = "<key>CFBundleIdentifier</key>";
    static const char kIdExcludeRep[] = "<key>MuyuExcludedBundle</key>"; // exact same 29-byte length!
    static const char kStrOpen[] = "<string>";
    static const char kStrClose[] = "</string>";
    static const char kPersKey[] = "<key>IOKitPersonalities</key>";
    static const char kPersRep[] = "<key>MuyuBlocked_IOKitP</key>"; // exact same 29-byte length!
    static const char kPersArm64[] = "<key>IOKitPersonalities_arm64</key>";
    static const char kPersArm64Rep[] = "<key>MuyuBlocked_IOKitP_arm64</key>"; // exact same 35-byte length!
    static const char kPersArm[] = "<key>IOKitPersonalities_arm64e</key>";
    static const char kPersArmRep[] = "<key>MuyuBlocked_IOKitP_arm64e</key>"; // exact same 36-byte length!

    mc_size id_len = mc_strlen(blk->identifier);
    mc_size search_pos = 0;
    int found_kext = 0;
    int neutralized = 0;

    while (search_pos < info_len) {
        mc_size rel = mc_find_bytes(info + search_pos, info_len - search_pos, kIdKey, sizeof(kIdKey) - 1U);
        if (rel >= info_len - search_pos) break;
        mc_size id_key_pos = search_pos + rel;
        mc_size at = id_key_pos + (sizeof(kIdKey) - 1U);
        search_pos = at;
        while (at < info_len && mc_is_space((char)info[at])) at++;
        if (at + (sizeof(kStrOpen) - 1U) > info_len ||
            !mc_memeq(info + at, kStrOpen, sizeof(kStrOpen) - 1U)) continue;
        at += sizeof(kStrOpen) - 1U;
        if (at + id_len + (sizeof(kStrClose) - 1U) > info_len) continue;
        if (!mc_memeq(info + at, blk->identifier, id_len) ||
            !mc_memeq(info + at + id_len, kStrClose, sizeof(kStrClose) - 1U)) continue;

        found_kext = 1;
        // Walk backwards tracking nested <dict>/<dict/>/</dict> depth to find the true enclosing kext <dict>.
        mc_size dict_start = at;
        int bdepth = 0;
        while (dict_start > 0) {
            if (dict_start >= 7U && mc_memeq(info + dict_start - 7U, "<dict/>", 7U)) {
                dict_start -= 7U;
                continue;
            }
            if (dict_start >= 7U && mc_memeq(info + dict_start - 7U, "</dict>", 7U)) {
                bdepth++;
                dict_start -= 7U;
                continue;
            }
            if (dict_start >= 6U && mc_memeq(info + dict_start - 6U, "<dict>", 6U)) {
                if (bdepth == 0) {
                    dict_start -= 6U;
                    break;
                }
                bdepth--;
                dict_start -= 6U;
                continue;
            }
            dict_start--;
        }
        // Walk forwards tracking <dict>/<dict/>/</dict> depth; neutralize only at depth == 1 (kext dict top level).
        mc_size p = dict_start + 6U;
        int depth = 1;
        while (p < info_len && depth > 0) {
            if (info[p] == '<') {
                if (p + 7U <= info_len && mc_memeq(info + p, "<dict/>", 7U)) {
                    p += 7U;
                    continue;
                }
                if (p + 6U <= info_len && mc_memeq(info + p, "<dict>", 6U)) {
                    depth++;
                    p += 6U;
                    continue;
                }
                if (p + 7U <= info_len && mc_memeq(info + p, "</dict>", 7U)) {
                    depth--;
                    p += 7U;
                    continue;
                }
                if (depth == 1) {
                    if (p + (sizeof(kPersKey) - 1U) <= info_len &&
                        mc_memeq(info + p, kPersKey, sizeof(kPersKey) - 1U)) {
                        mc_copy(info + p, kPersRep, sizeof(kPersRep) - 1U);
                        neutralized++;
                        p += sizeof(kPersKey) - 1U;
                        continue;
                    }
                    if (p + (sizeof(kPersArm64) - 1U) <= info_len &&
                        mc_memeq(info + p, kPersArm64, sizeof(kPersArm64) - 1U)) {
                        mc_copy(info + p, kPersArm64Rep, sizeof(kPersArm64Rep) - 1U);
                        neutralized++;
                        p += sizeof(kPersArm64) - 1U;
                        continue;
                    }
                    if (p + (sizeof(kPersArm) - 1U) <= info_len &&
                        mc_memeq(info + p, kPersArm, sizeof(kPersArm) - 1U)) {
                        mc_copy(info + p, kPersArmRep, sizeof(kPersArmRep) - 1U);
                        neutralized++;
                        p += sizeof(kPersArm) - 1U;
                        continue;
                    }
                }
            }
            p++;
        }
        if (blk->strategy == MC_BLOCK_STRATEGY_EXCLUDE) {
            mc_copy(info + id_key_pos, kIdExcludeRep, sizeof(kIdExcludeRep) - 1U);
            neutralized++;
        }
        break;
    }

    if (!found_kext) {
        mc_u64 va = 0;
        if (mc_kc_find_fileset_header(kc, blk->identifier, &va, NULL)) {
            return MC_BLOCK_NO_PERSONALITIES;
        }
        return MC_BLOCK_ID_NOT_FOUND;
    }
    return neutralized > 0 ? MC_BLOCK_APPLIED : MC_BLOCK_NO_PERSONALITIES;
}

void muyu_core_apply_kernel_ops(
    struct muyu_core_kc_view *kc,
    const struct muyu_core_config *cfg,
    struct muyu_core_result *res)
{
    if (!kc || !cfg || !res) return;
    res->darwin_version = muyu_core_detect_darwin_version(kc);

    // 1. Kernel.Block
    for (mc_u32 i = 0; i < cfg->block_count && i < MUYU_CORE_MAX_BLOCKS; ++i) {
        const struct muyu_core_kernel_block *b = &cfg->blocks[i];
        enum muyu_core_block_status st;
        if (!b->enabled) {
            res->blocks_skipped++;
            continue;
        }
        if (!b->identifier[0]) {
            st = MC_BLOCK_INVALID_SPEC;
            res->blocks_failed++;
            mc_add_diag(res, 0, (mc_u8)st, i, 0, b->comment[0] ? b->comment : "empty-id");
            continue;
        }
        if (!mc_arch_matches(b->arch)) {
            res->blocks_skipped++;
            mc_add_diag(res, 0, MC_BLOCK_ARCH_SKIP, i, 0, b->identifier);
            continue;
        }
        if (!muyu_core_kernel_version_matches(res->darwin_version, b->min_kernel, b->max_kernel)) {
            res->blocks_skipped++;
            mc_add_diag(res, 0, MC_BLOCK_KERNEL_SKIP, i, 0, b->identifier);
            continue;
        }
        st = mc_apply_block_in_prelink(kc, b);
        if (st == MC_BLOCK_APPLIED || st == MC_BLOCK_NO_PERSONALITIES) {
            res->blocks_applied++;
        } else {
            res->blocks_failed++;
        }
        mc_add_diag(res, 0, (mc_u8)st, i, 0, b->identifier);
    }

    // 2. Kernel.Patch
    for (mc_u32 i = 0; i < cfg->patch_count && i < MUYU_CORE_MAX_PATCHES; ++i) {
        const struct muyu_core_kernel_patch *p = &cfg->patches[i];
        const char *label = p->comment[0] ? p->comment : p->identifier;
        if (!p->enabled) {
            res->patches_skipped++;
            continue;
        }
        if (!mc_arch_matches(p->arch)) {
            res->patches_skipped++;
            mc_add_diag(res, 1, MC_PATCH_ARCH_SKIP, i, 0, label);
            continue;
        }
        if (!muyu_core_kernel_version_matches(res->darwin_version, p->min_kernel, p->max_kernel)) {
            res->patches_skipped++;
            mc_add_diag(res, 1, MC_PATCH_KERNEL_SKIP, i, 0, label);
            continue;
        }
        mc_u64 hdr_va = 0;
        if (!mc_kc_find_fileset_header(kc, p->identifier, &hdr_va, NULL)) {
            res->patches_failed++;
            mc_add_diag(res, 1, MC_PATCH_ID_NOT_FOUND, i, 0, label);
            continue;
        }
        mc_u8 *region = NULL;
        mc_size region_len = 0;
        mc_u32 reps = 0;
        enum muyu_core_patch_status st = MC_PATCH_NOT_FOUND;
        if (p->base[0]) {
            // Check "SEG,SECT" syntax first, otherwise resolve via LC_SYMTAB.
            const char *comma = NULL;
            for (const char *c = p->base; *c; ++c) {
                if (*c == ',') { comma = c; break; }
            }
            if (comma) {
                char seg_name[24], sect_name[24];
                mc_strcopy_n(seg_name, sizeof(seg_name), p->base, (mc_size)(comma - p->base));
                mc_strcopy(sect_name, sizeof(sect_name), comma + 1);
                if (!mc_macho_find_section(kc, hdr_va, seg_name, sect_name, &region, &region_len)) {
                    res->patches_failed++;
                    mc_add_diag(res, 1, MC_PATCH_BASE_NOT_FOUND, i, 0, label);
                    continue;
                }
            } else {
                mc_u64 sym_va = 0;
                if (!mc_macho_find_symbol(kc, hdr_va, p->base, &sym_va)) {
                    res->patches_failed++;
                    mc_add_diag(res, 1, MC_PATCH_BASE_NOT_FOUND, i, 0, label);
                    continue;
                }
                if (!mc_macho_span(kc, hdr_va, sym_va, &region, &region_len)) {
                    res->patches_failed++;
                    mc_add_diag(res, 1, MC_PATCH_BASE_NOT_FOUND, i, 0, label);
                    continue;
                }
            }
            st = muyu_core_apply_patch_buffer(region, region_len, p, &reps);
        } else {
            struct mc_seg_span segs[MUYU_CORE_MAX_KC_SEGMENTS];
            mc_u32 nsegs = mc_macho_collect_segments(kc, hdr_va, segs, MUYU_CORE_MAX_KC_SEGMENTS);
            if (nsegs == 0) {
                res->patches_failed++;
                mc_add_diag(res, 1, MC_PATCH_ID_NOT_FOUND, i, 0, label);
                continue;
            }
            mc_u32 seen = 0;
            mc_size limit_rem = (p->limit > 0) ? (mc_size)p->limit : 0;
            int has_limit = (p->limit > 0) ? 1 : 0;
            for (mc_u32 s = 0; s < nsegs; ++s) {
                enum muyu_core_patch_status step_st =
                    mc_apply_patch_buffer_step(segs[s].ptr, segs[s].len, p, &seen, &reps, &limit_rem, has_limit);
                if (step_st == MC_PATCH_INVALID_SPEC || step_st == MC_PATCH_DISABLED) {
                    st = step_st;
                    break;
                }
                if (step_st == MC_PATCH_APPLIED) st = MC_PATCH_APPLIED;
                if (p->find_len == 0 && st == MC_PATCH_APPLIED) break;
                if (p->count > 0 && reps >= p->count) break;
                if (has_limit && limit_rem == 0) break;
            }
        }
        if (st == MC_PATCH_APPLIED) {
            res->patches_applied++;
            res->total_replacements += reps;
        } else {
            res->patches_failed++;
        }
        mc_add_diag(res, 1, (mc_u8)st, i, reps, label);
    }
}

// ---- DeviceProperties.Add ADT injection ------------------------------------

struct mc_adt_node {
    mc_size node_off;
    mc_size props_end;
    mc_size subtree_end;
    mc_u32 props_count;
    mc_u32 child_count;
};

static int mc_adt_parse_node(
    const mc_u8 *tree,
    mc_size tlen,
    mc_size node_off,
    mc_u32 depth,
    struct mc_adt_node *info_out,
    const mc_u8 **name_out,
    mc_u32 *name_len_out)
{
    if (depth > MUYU_CORE_ADT_MAX_DEPTH || node_off > tlen || tlen - node_off < 8U) {
        return 0;
    }
    mc_u32 props = mc_le32(tree + node_off);
    mc_u32 children = mc_le32(tree + node_off + 4U);
    mc_size pos = node_off + 8U;
    if (props > (tlen - pos) / 36U) return 0;
    const mc_u8 *name = NULL;
    mc_u32 name_len = 0;
    for (mc_u32 i = 0; i < props; ++i) {
        if (tlen - pos < 36U || !mc_has_nul(tree + pos, 32U)) return 0;
        const char *pname = (const char *)(tree + pos);
        mc_u32 vlen = mc_le32(tree + pos + 32U);
        pos += 36U;
        mc_size padded = 0;
        if (vlen > tlen - pos || !mc_align4((mc_size)vlen, &padded) || padded > tlen - pos) {
            return 0;
        }
        if (mc_streq(pname, "name")) {
            if (name != NULL) return 0;
            name = tree + pos;
            name_len = vlen;
        }
        pos += padded;
    }
    if (info_out) {
        info_out->node_off = node_off;
        info_out->props_end = pos;
        info_out->subtree_end = pos;
        info_out->props_count = props;
        info_out->child_count = children;
    }
    if (name_out) *name_out = name;
    if (name_len_out) *name_len_out = name_len;
    return 1;
}

static int mc_adt_skip_subtree(
    const mc_u8 *tree,
    mc_size tlen,
    mc_size *pos,
    mc_u32 depth)
{
    if (depth > MUYU_CORE_ADT_MAX_DEPTH) return 0;
    struct mc_adt_node n;
    if (!mc_adt_parse_node(tree, tlen, *pos, depth, &n, NULL, NULL)) return 0;
    *pos = n.props_end;
    if (n.child_count > (tlen - *pos) / 8U) return 0;
    for (mc_u32 i = 0; i < n.child_count; ++i) {
        if (!mc_adt_skip_subtree(tree, tlen, pos, depth + 1U)) return 0;
    }
    return 1;
}

static int mc_adt_name_eq(const mc_u8 *prop_val, mc_u32 prop_len, const char *seg, mc_size seg_len)
{
    if (!prop_val || prop_len == 0) return 0;
    mc_u32 actual = prop_len;
    while (actual > 0 && prop_val[actual - 1U] == 0) actual--;
    return actual == seg_len && mc_memeq(prop_val, seg, seg_len);
}

static int mc_adt_find_direct_child(
    const mc_u8 *tree,
    mc_size tlen,
    const struct mc_adt_node *parent,
    mc_u32 parent_depth,
    const char *seg,
    mc_size seg_len,
    struct mc_adt_node *child_out,
    mc_size *parent_end_out)
{
    mc_size pos = parent->props_end;
    if (parent->child_count > (tlen - pos) / 8U) return -1;
    int found = 0;
    for (mc_u32 i = 0; i < parent->child_count; ++i) {
        mc_size c_off = pos;
        struct mc_adt_node cn;
        const mc_u8 *cname = NULL;
        mc_u32 cname_len = 0;
        if (!mc_adt_parse_node(tree, tlen, c_off, parent_depth + 1U, &cn, &cname, &cname_len)) {
            return -1;
        }
        mc_size end_pos = c_off;
        if (!mc_adt_skip_subtree(tree, tlen, &end_pos, parent_depth + 1U)) {
            return -1;
        }
        cn.subtree_end = end_pos;
        if (!found && mc_adt_name_eq(cname, cname_len, seg, seg_len)) {
            if (child_out) *child_out = cn;
            found = 1;
        }
        pos = end_pos;
    }
    if (parent_end_out) *parent_end_out = pos;
    return found;
}

static int mc_adt_append_child(
    mc_u8 *tree,
    mc_size *tlen,
    mc_size cap,
    const struct mc_adt_node *parent,
    mc_size parent_end,
    const char *seg,
    mc_size seg_len,
    struct mc_adt_node *new_out)
{
    if (seg_len == 0 || seg_len >= MUYU_CORE_MAX_DEVPROP_KEY) return 0;
    mc_size name_vlen = seg_len + 1U;
    mc_size name_pad = 0;
    if (!mc_align4(name_vlen, &name_pad)) return 0;
    mc_size node_bytes = 8U + 36U + name_pad;
    if (node_bytes > cap - *tlen) return 0;
    mc_copy(tree + parent_end + node_bytes, tree + parent_end, *tlen - parent_end);
    mc_zero(tree + parent_end, node_bytes);
    mc_put_le32(tree + parent_end, 1U); // prop_count = 1 ("name")
    mc_put_le32(tree + parent_end + 4U, 0U); // child_count = 0
    tree[parent_end + 8U + 0] = 'n';
    tree[parent_end + 8U + 1] = 'a';
    tree[parent_end + 8U + 2] = 'm';
    tree[parent_end + 8U + 3] = 'e';
    mc_put_le32(tree + parent_end + 8U + 32U, (mc_u32)name_vlen);
    mc_copy(tree + parent_end + 8U + 36U, seg, seg_len);
    mc_put_le32(tree + parent->node_off + 4U, parent->child_count + 1U);
    *tlen += node_bytes;
    if (new_out) {
        new_out->node_off = parent_end;
        new_out->props_end = parent_end + node_bytes;
        new_out->subtree_end = parent_end + node_bytes;
        new_out->props_count = 1U;
        new_out->child_count = 0U;
    }
    return 1;
}

static int mc_adt_validate_path(const char *path)
{
    if (!path || path[0] != '/') return 0;
    if (path[1] == '\0') return 1; // root "/"
    const char *p = path + 1;
    mc_u32 depth = 0;
    while (*p) {
        const char *seg = p;
        while (*p && *p != '/') p++;
        mc_size slen = (mc_size)(p - seg);
        if (slen == 0 || slen >= MUYU_CORE_MAX_DEVPROP_KEY) return 0;
        depth++;
        if (depth > MUYU_CORE_ADT_MAX_DEPTH) return 0;
        if (*p == '/') {
            p++;
            if (*p == '\0') return 0; // disallow trailing slash
        }
    }
    return 1;
}

static int mc_adt_set_node_prop(
    mc_u8 *tree,
    mc_size *tlen,
    mc_size cap,
    const struct mc_adt_node *node,
    const char *key,
    const mc_u8 *val,
    mc_size vlen)
{
    mc_size klen = mc_strlen(key);
    if (klen == 0 || klen >= MUYU_CORE_MAX_DEVPROP_KEY) return 0;
    mc_size new_pad = 0;
    if (vlen > 0xFFFFFFFFULL || !mc_align4(vlen, &new_pad) || cap < 36U || new_pad > cap - 36U) {
        return 0;
    }
    mc_size new_span = 36U + new_pad;
    mc_size pos = node->node_off + 8U;
    int found = 0;
    mc_size prop_off = 0, old_span = 0;
    for (mc_u32 i = 0; i < node->props_count; ++i) {
        const char *pname = (const char *)(tree + pos);
        mc_u32 ovlen = mc_le32(tree + pos + 32U);
        mc_size opad = 0;
        if (!mc_align4((mc_size)ovlen, &opad)) return 0;
        if (mc_streq(pname, key)) {
            found = 1;
            prop_off = pos;
            old_span = 36U + opad;
            break;
        }
        pos += 36U + opad;
    }
    mc_size insert_at = found ? prop_off : node->props_end;
    if (new_span > old_span && (new_span - old_span) > (cap - *tlen)) {
        return 0;
    }
    if (new_span != old_span) {
        mc_copy(tree + insert_at + new_span, tree + insert_at + old_span, *tlen - (insert_at + old_span));
    }
    mc_zero(tree + insert_at, new_span);
    mc_copy(tree + insert_at, key, klen);
    mc_put_le32(tree + insert_at + 32U, (mc_u32)vlen);
    if (vlen > 0 && val) mc_copy(tree + insert_at + 36U, val, vlen);
    if (!found) {
        mc_put_le32(tree + node->node_off, node->props_count + 1U);
    }
    *tlen = *tlen - old_span + new_span;
    return 1;
}

static enum muyu_core_devprop_status mc_apply_single_devprop(
    mc_u8 *tree,
    mc_size *tlen,
    mc_size cap,
    const struct muyu_core_devprop *dp,
    mc_u32 *created_nodes_out)
{
    if (created_nodes_out) *created_nodes_out = 0;
    if (!mc_adt_validate_path(dp->path)) return MC_DEVPROP_INVALID_PATH;
    mc_size klen = mc_strlen(dp->key);
    if (klen == 0 || klen >= MUYU_CORE_MAX_DEVPROP_KEY || mc_streq(dp->key, "name")) {
        return MC_DEVPROP_INVALID_KEY;
    }
    if (mc_streq(dp->path, "/chosen") &&
        (mc_streq(dp->key, "Misc.Debug.DevProxy") ||
         mc_streq(dp->key, "devproxy") ||
         mc_streq(dp->key, "muyucore-applied") ||
         mc_streq(dp->key, "darwinboot-memory-outside") ||
         mc_streq(dp->key, "darwinboot-memory-size") ||
         mc_streq(dp->key, "nvram-proxy-data") ||
         mc_streq(dp->key, "piano-boot-args"))) {
        return MC_DEVPROP_INVALID_KEY;
    }
    if (dp->len > MUYU_CORE_MAX_DEVPROP_VAL) return MC_DEVPROP_ADT_INVALID;
    if (*tlen < 8U || *tlen > cap) return MC_DEVPROP_ADT_INVALID;

    // Validate full ADT before mutating anything so errors stay atomic.
    mc_size check_pos = 0;
    if (!mc_adt_skip_subtree(tree, *tlen, &check_pos, 0U) || check_pos != *tlen) {
        return MC_DEVPROP_ADT_INVALID;
    }

    struct mc_adt_node cur;
    if (!mc_adt_parse_node(tree, *tlen, 0U, 0U, &cur, NULL, NULL)) {
        return MC_DEVPROP_ADT_INVALID;
    }

    // Walk segments, computing space needed for any missing nodes up front.
    mc_u32 depth = 0;
    mc_u32 missing_nodes = 0;
    mc_size extra_node_bytes = 0;
    const char *p = dp->path + 1;
    int still_matching = 1;
    struct mc_adt_node last_existing = cur;
    mc_u32 last_existing_depth = 0;
    const char *missing_tail = NULL;
    while (*p) {
        const char *seg = p;
        while (*p && *p != '/') p++;
        mc_size slen = (mc_size)(p - seg);
        if (depth + 1U > MUYU_CORE_ADT_MAX_DEPTH) return MC_DEVPROP_DEPTH_LIMIT;
        if (still_matching) {
            struct mc_adt_node child;
            mc_size pend = 0;
            int found = mc_adt_find_direct_child(tree, *tlen, &cur, depth, seg, slen, &child, &pend);
            if (found < 0) return MC_DEVPROP_ADT_INVALID;
            if (found > 0) {
                cur = child;
                last_existing = child;
                last_existing_depth = depth + 1U;
            } else {
                still_matching = 0;
                missing_tail = seg;
            }
        }
        if (!still_matching) {
            mc_size npad = 0;
            if (!mc_align4(slen + 1U, &npad)) return MC_DEVPROP_NO_SPACE;
            mc_size need = 8U + 36U + npad;
            if (need > cap - *tlen || extra_node_bytes > (cap - *tlen) - need) {
                return MC_DEVPROP_NO_SPACE;
            }
            extra_node_bytes += need;
            missing_nodes++;
        }
        depth++;
        if (*p == '/') p++;
    }

    // Pre-check space for the property itself (if inserting or growing).
    mc_size prop_pad = 0;
    if (!mc_align4((mc_size)dp->len, &prop_pad)) return MC_DEVPROP_NO_SPACE;
    mc_size prop_need = 36U + prop_pad;
    if (missing_nodes > 0) {
        if (prop_need > (cap - *tlen) - extra_node_bytes) return MC_DEVPROP_NO_SPACE;
    } else {
        mc_size pos = cur.node_off + 8U;
        mc_size old_span = 0;
        for (mc_u32 i = 0; i < cur.props_count; ++i) {
            const char *pname = (const char *)(tree + pos);
            mc_u32 ovlen = mc_le32(tree + pos + 32U);
            mc_size opad = 0;
            if (!mc_align4((mc_size)ovlen, &opad)) return MC_DEVPROP_ADT_INVALID;
            if (mc_streq(pname, dp->key)) {
                old_span = 36U + opad;
                break;
            }
            pos += 36U + opad;
        }
        if (prop_need > old_span && (prop_need - old_span) > (cap - *tlen)) {
            return MC_DEVPROP_NO_SPACE;
        }
    }

    // Now mutations are guaranteed to fit within cap.
    mc_u32 created = 0;
    if (missing_nodes > 0 && missing_tail) {
        cur = last_existing;
        mc_u32 cdepth = last_existing_depth;
        p = missing_tail;
        while (*p) {
            const char *seg = p;
            while (*p && *p != '/') p++;
            mc_size slen = (mc_size)(p - seg);
            mc_size pend = 0;
            if (mc_adt_find_direct_child(tree, *tlen, &cur, cdepth, seg, slen, NULL, &pend) < 0) {
                return MC_DEVPROP_ADT_INVALID;
            }
            struct mc_adt_node next;
            if (!mc_adt_append_child(tree, tlen, cap, &cur, pend, seg, slen, &next)) {
                return MC_DEVPROP_NO_SPACE;
            }
            cur = next;
            cdepth++;
            created++;
            if (*p == '/') p++;
        }
    }

    if (!mc_adt_set_node_prop(tree, tlen, cap, &cur, dp->key, dp->data, dp->len)) {
        return MC_DEVPROP_NO_SPACE;
    }
    if (created_nodes_out) *created_nodes_out = created;
    return created > 0 ? MC_DEVPROP_CREATED_NODE : MC_DEVPROP_APPLIED;
}

int muyu_core_apply_device_properties(
    mc_u8 *tree,
    mc_size *tlen,
    mc_size cap,
    const struct muyu_core_config *cfg,
    struct muyu_core_result *res)
{
    if (!tree || !tlen || !cfg) return 0;
    int all_ok = 1;
    for (mc_u32 i = 0; i < cfg->devprop_count && i < MUYU_CORE_MAX_DEVPROPS; ++i) {
        const struct muyu_core_devprop *dp = &cfg->devprops[i];
        mc_u32 created = 0;
        enum muyu_core_devprop_status st = mc_apply_single_devprop(tree, tlen, cap, dp, &created);
        if (st == MC_DEVPROP_APPLIED || st == MC_DEVPROP_CREATED_NODE) {
            if (res) {
                res->devprops_applied++;
                res->devprops_nodes_created += created;
                if (st == MC_DEVPROP_CREATED_NODE) {
                    mc_add_diag(res, 2U, (mc_u8)st, i, created, dp->key);
                }
            }
        } else {
            all_ok = 0;
            if (res) {
                res->devprops_failed++;
                mc_add_diag(res, 2U, (mc_u8)st, i, 0U, dp->key[0] ? dp->key : dp->path);
            }
        }
    }
    return all_ok;
}

// ---- Applied summary formatting (/chosen/muyucore-applied & DBGC) ----------

static const char *mc_identity_src_str(enum muyu_core_identity_source s)
{
    switch (s) {
    case MC_IDENTITY_CONFIG_PLIST: return "plist";
    case MC_IDENTITY_IDENTITY_BIN: return "idbin";
    default:                       return "none";
    }
}

mc_size muyu_core_format_applied(
    const struct muyu_core_config *cfg,
    const struct muyu_core_result *res,
    char *out,
    mc_size out_cap)
{
    if (!out || out_cap == 0 || !res) return 0;
    char *p = out;
    char *end = out + out_cap;
    out[0] = '\0';

    p = mc_append_str(p, end, "cfg=");
    p = mc_append_str(p, end, res->loaded_from_plist ? "plist" : "fallback");
    if (res->fallback_used && res->parse_status != MC_OK) {
        p = mc_append_str(p, end, "(");
        p = mc_append_str(p, end, muyu_core_parse_status_str(res->parse_status));
        p = mc_append_str(p, end, ")");
    }
    p = mc_append_str(p, end, " profile=");
    p = mc_append_str(p, end, res->active_profile[0] ? res->active_profile : (cfg ? cfg->profile_name : "none"));
    p = mc_append_str(p, end, " ba=+");
    p = mc_append_u32(p, end, res->ba_added);
    p = mc_append_str(p, end, "/~");
    p = mc_append_u32(p, end, res->ba_overridden);
    if (res->ba_deleted > 0) {
        p = mc_append_str(p, end, "/-");
        p = mc_append_u32(p, end, res->ba_deleted);
    }
    p = mc_append_str(p, end, " nv=+");
    p = mc_append_u32(p, end, res->nvram_added);
    p = mc_append_str(p, end, "/-");
    p = mc_append_u32(p, end, res->nvram_deleted);
    p = mc_append_str(p, end, " kp=");
    p = mc_append_u32(p, end, res->patches_applied);
    p = mc_append_str(p, end, "/");
    p = mc_append_u32(p, end, res->patches_applied + res->patches_failed);
    p = mc_append_str(p, end, " kb=");
    p = mc_append_u32(p, end, res->blocks_applied);
    p = mc_append_str(p, end, "/");
    p = mc_append_u32(p, end, res->blocks_applied + res->blocks_failed);
    p = mc_append_str(p, end, " dpr=");
    p = mc_append_u32(p, end, res->devprops_applied);
    p = mc_append_str(p, end, "/");
    p = mc_append_u32(p, end, res->devprops_applied + res->devprops_failed);
    p = mc_append_str(p, end, " pi=");
    p = mc_append_str(p, end, mc_identity_src_str(res->identity_source));
    p = mc_append_str(p, end, " dp=");
    p = mc_append_u32(p, end, res->dev_proxy ? 1U : 0U);
    if (res->darwin_version != 0) {
        p = mc_append_str(p, end, " kv=");
        p = mc_append_u32(p, end, (res->darwin_version >> 16) & 0xFFU);
        p = mc_append_str(p, end, ".");
        p = mc_append_u32(p, end, (res->darwin_version >> 8) & 0xFFU);
        p = mc_append_str(p, end, ".");
        p = mc_append_u32(p, end, res->darwin_version & 0xFFU);
    }
    return (mc_size)(p - out);
}
