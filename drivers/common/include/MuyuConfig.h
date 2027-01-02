// SPDX-License-Identifier: BSD-2-Clause-Patent
// Unified driver configuration reader for Xiaomi Pad 7 Pro (muyu) kexts.
//
// Strict priority order (highest to lowest):
//   1. Runtime sysctl override (optional caller-supplied hook / value)
//   2. ADT DeviceProperties-injected property (optional adtPath, plus /chosen)
//   3. boot-args (exact key, explicit alias, and piano-*/muyu-*/sm8750-* aliases)
//   4. Compile-time default
//
// Header-only C++17/20 with zero heap allocation and zero external link
// dependencies. Compiles identically inside arm64e XNU kexts (KERNEL defined)
// and in ASan/UBSan host unit tests via injectable Backend callbacks.
#ifndef MUYU_CONFIG_H
#define MUYU_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#if defined(KERNEL)
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#endif

namespace MuyuConfig {

enum class Source : uint8_t {
  Default = 0,
  BootArg = 1,
  Adt = 2,
  Sysctl = 3,
};

inline const char *sourceName(Source s)
{
  switch (s) {
    case Source::Sysctl:  return "sysctl";
    case Source::Adt:     return "adt";
    case Source::BootArg: return "boot-arg";
    case Source::Default: return "default";
  }
  return "unknown";
}

// Raw typed value returned by a Backend callback or ADT/boot-arg lookup.
enum class ValueKind : uint8_t {
  None = 0,
  Bool,
  Uint,
  Int,
  String,
  Bytes,
};

struct RawValue {
  ValueKind kind = ValueKind::None;
  bool b = false;
  uint64_t u = 0;
  int64_t i = 0;
  const uint8_t *bytes = nullptr;
  size_t len = 0;
  char text[128] = {};
};

// Optional injectable backend for unit tests or custom runtime sysctl hooks.
// Returning false means "key not found" (caller continues to next alias/tier).
struct Backend {
  void *ctx = nullptr;
  bool (*readSysctl)(void *ctx, const char *key, RawValue *out) = nullptr;
  bool (*readAdt)(void *ctx, const char *path, const char *key, RawValue *out) = nullptr;
  bool (*readBootArg)(void *ctx, const char *key, RawValue *out) = nullptr;
};

struct Options {
  const char *adtPath = nullptr;     // e.g. "/arm-io/dpu" (nullptr => "/chosen" only)
  const char *alias = nullptr;       // optional extra alias (e.g. "erhai-backlight")
  bool checkChosen = true;           // when adtPath != nullptr, also check "/chosen"
  const Backend *backend = nullptr;  // nullptr => default KERNEL IOKit/PE backend
  Source *outSource = nullptr;       // optional output receiving winning tier
};

namespace detail {

inline size_t mcStrLen(const char *s)
{
  size_t n = 0;
  if (!s) return 0;
  while (s[n] != '\0') ++n;
  return n;
}

inline bool mcStrEq(const char *a, const char *b)
{
  if (!a || !b) return false;
  while (*a && *a == *b) {
    ++a;
    ++b;
  }
  return *a == *b;
}

inline bool mcStartsWith(const char *s, const char *prefix)
{
  if (!s || !prefix) return false;
  while (*prefix) {
    if (*s++ != *prefix++) return false;
  }
  return true;
}

inline char mcToLower(char c)
{
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

inline bool mcIsSpace(char c)
{
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline bool mcIsAlpha(char c)
{
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

inline bool mcStrCaseEq(const char *a, const char *b)
{
  if (!a || !b) return false;
  while (*a && mcToLower(*a) == mcToLower(*b)) {
    ++a;
    ++b;
  }
  return mcToLower(*a) == mcToLower(*b);
}

inline bool mcCopyStr(char *dst, size_t cap, const char *src, size_t srcLen)
{
  if (!dst || cap == 0) return false;
  if (srcLen >= cap) return false;
  for (size_t i = 0; i < srcLen; ++i) dst[i] = src[i];
  dst[srcLen] = '\0';
  return true;
}

inline void mcCopyStrDefault(char *dst, size_t cap, const char *src)
{
  if (!dst || cap == 0) return;
  size_t i = 0;
  if (src) {
    while (src[i] != '\0' && i + 1 < cap) {
      dst[i] = src[i];
      ++i;
    }
  }
  dst[i] = '\0';
}

inline bool mcTrimmedCopy(const char *src, size_t len, char *out, size_t cap)
{
  if (!src || !out || cap == 0) return false;
  size_t start = 0;
  while (start < len && mcIsSpace(src[start])) ++start;
  while (len > start && (src[len - 1] == '\0' || mcIsSpace(src[len - 1]))) --len;
  const size_t n = len - start;
  if (n == 0 || n >= cap) return false;
  for (size_t i = 0; i < n; ++i) out[i] = src[start + i];
  out[n] = '\0';
  return true;
}

inline uint32_t mcReadLe32(const uint8_t *p)
{
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline uint64_t mcReadLe64(const uint8_t *p)
{
  return uint64_t(mcReadLe32(p)) | (uint64_t(mcReadLe32(p + 4)) << 32);
}

inline bool mcParseU64(const char *s, uint64_t *out)
{
  if (!s || !out) return false;
  while (mcIsSpace(*s)) ++s;
  if (*s == '\0' || *s == '-') return false;
  if (*s == '+') ++s;
  if (*s == '\0') return false;
  uint64_t val = 0;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    s += 2;
    if (*s == '\0' || mcIsSpace(*s)) return false;
    while (*s && !mcIsSpace(*s)) {
      const char c = *s++;
      uint64_t d = 0;
      if (c >= '0' && c <= '9') d = uint64_t(c - '0');
      else if (c >= 'a' && c <= 'f') d = uint64_t(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') d = uint64_t(c - 'A' + 10);
      else return false;
      if (val > (UINT64_MAX >> 4)) return false;
      val = (val << 4) | d;
    }
  } else {
    while (*s && !mcIsSpace(*s)) {
      if (*s < '0' || *s > '9') return false;
      const uint64_t d = uint64_t(*s++ - '0');
      if (val > (UINT64_MAX - d) / 10ULL) return false;
      val = val * 10ULL + d;
    }
  }
  while (mcIsSpace(*s)) ++s;
  if (*s != '\0') return false;
  *out = val;
  return true;
}

inline bool mcParseI64(const char *s, int64_t *out)
{
  if (!s || !out) return false;
  while (mcIsSpace(*s)) ++s;
  if (*s == '\0') return false;
  bool neg = false;
  if (*s == '-') {
    neg = true;
    ++s;
  } else if (*s == '+') {
    ++s;
  }
  uint64_t mag = 0;
  if (!mcParseU64(s, &mag)) return false;
  if (neg) {
    constexpr uint64_t kMaxNeg = uint64_t(INT64_MAX) + 1ULL;
    if (mag > kMaxNeg) return false;
    if (mag == kMaxNeg) *out = INT64_MIN;
    else *out = -static_cast<int64_t>(mag);
  } else {
    if (mag > uint64_t(INT64_MAX)) return false;
    *out = static_cast<int64_t>(mag);
  }
  return true;
}

inline bool mcParseBoolStr(const char *s, bool *out)
{
  if (!s || !out) return false;
  char tmp[16] = {};
  if (!mcTrimmedCopy(s, mcStrLen(s), tmp, sizeof(tmp))) return false;
  if (mcStrCaseEq(tmp, "1") || mcStrCaseEq(tmp, "true") ||
      mcStrCaseEq(tmp, "yes") || mcStrCaseEq(tmp, "on")) {
    *out = true;
    return true;
  }
  if (mcStrCaseEq(tmp, "0") || mcStrCaseEq(tmp, "false") ||
      mcStrCaseEq(tmp, "no") || mcStrCaseEq(tmp, "off")) {
    *out = false;
    return true;
  }
  return false;
}

inline bool mcAllAlpha(const uint8_t *b, size_t n)
{
  while (n > 0 && b[n - 1] == 0) --n;
  if (n == 0) return false;
  for (size_t i = 0; i < n; ++i) {
    if (!mcIsAlpha(static_cast<char>(b[i]))) return false;
  }
  return true;
}

inline bool mcExtractU64(const RawValue &rv, uint64_t *out)
{
  if (!out) return false;
  switch (rv.kind) {
    case ValueKind::Uint:
      *out = rv.u;
      return true;
    case ValueKind::Int:
      if (rv.i < 0) return false;
      *out = static_cast<uint64_t>(rv.i);
      return true;
    case ValueKind::Bool:
      *out = rv.b ? 1ULL : 0ULL;
      return true;
    case ValueKind::String:
      return mcParseU64(rv.text, out);
    case ValueKind::Bytes:
      if (!rv.bytes || rv.len == 0) return false;
      if (rv.len == 1) { *out = rv.bytes[0]; return true; }
      if (rv.len == 4) { *out = mcReadLe32(rv.bytes); return true; }
      if (rv.len == 8) { *out = mcReadLe64(rv.bytes); return true; }
      {
        char tmp[40] = {};
        if (!mcTrimmedCopy(reinterpret_cast<const char *>(rv.bytes), rv.len, tmp, sizeof(tmp))) return false;
        return mcParseU64(tmp, out);
      }
    case ValueKind::None:
      return false;
  }
  return false;
}

inline bool mcExtractI64(const RawValue &rv, int64_t *out)
{
  if (!out) return false;
  switch (rv.kind) {
    case ValueKind::Int:
      *out = rv.i;
      return true;
    case ValueKind::Uint:
      if (rv.u > uint64_t(INT64_MAX)) return false;
      *out = static_cast<int64_t>(rv.u);
      return true;
    case ValueKind::Bool:
      *out = rv.b ? 1 : 0;
      return true;
    case ValueKind::String:
      return mcParseI64(rv.text, out);
    case ValueKind::Bytes:
      if (!rv.bytes || rv.len == 0) return false;
      if (rv.len == 1) { *out = static_cast<int8_t>(rv.bytes[0]); return true; }
      if (rv.len == 4) { *out = static_cast<int32_t>(mcReadLe32(rv.bytes)); return true; }
      if (rv.len == 8) { *out = static_cast<int64_t>(mcReadLe64(rv.bytes)); return true; }
      {
        char tmp[40] = {};
        if (!mcTrimmedCopy(reinterpret_cast<const char *>(rv.bytes), rv.len, tmp, sizeof(tmp))) return false;
        return mcParseI64(tmp, out);
      }
    case ValueKind::None:
      return false;
  }
  return false;
}

inline bool mcExtractBool(const RawValue &rv, bool *out)
{
  if (!out) return false;
  switch (rv.kind) {
    case ValueKind::Bool:
      *out = rv.b;
      return true;
    case ValueKind::Uint:
      *out = (rv.u != 0ULL);
      return true;
    case ValueKind::Int:
      *out = (rv.i != 0);
      return true;
    case ValueKind::String:
      return mcParseBoolStr(rv.text, out);
    case ValueKind::Bytes:
      if (!rv.bytes || rv.len == 0) return false;
      if (mcAllAlpha(rv.bytes, rv.len)) {
        char tmp[16] = {};
        if (!mcTrimmedCopy(reinterpret_cast<const char *>(rv.bytes), rv.len, tmp, sizeof(tmp))) return false;
        return mcParseBoolStr(tmp, out);
      }
      if (rv.len == 1) {
        if (rv.bytes[0] == '1') { *out = true; return true; }
        if (rv.bytes[0] == '0') { *out = false; return true; }
        *out = (rv.bytes[0] != 0);
        return true;
      }
      if (rv.len == 4) { *out = (mcReadLe32(rv.bytes) != 0); return true; }
      if (rv.len == 8) { *out = (mcReadLe64(rv.bytes) != 0); return true; }
      {
        char tmp[16] = {};
        if (!mcTrimmedCopy(reinterpret_cast<const char *>(rv.bytes), rv.len, tmp, sizeof(tmp))) return false;
        return mcParseBoolStr(tmp, out);
      }
    case ValueKind::None:
      return false;
  }
  return false;
}

inline bool mcExtractString(const RawValue &rv, char *out, size_t cap)
{
  if (!out || cap == 0) return false;
  const char *src = nullptr;
  size_t len = 0;
  if (rv.kind == ValueKind::String) {
    src = rv.text;
    len = mcStrLen(rv.text);
  } else if (rv.kind == ValueKind::Bytes && rv.bytes && rv.len > 0) {
    src = reinterpret_cast<const char *>(rv.bytes);
    len = rv.len;
    while (len > 0 && src[len - 1] == '\0') --len;
    for (size_t i = 0; i < len; ++i) {
      if (src[i] == '\0') return false;
    }
  } else {
    return false;
  }
  if (len == 0 || len >= cap) return false;
  return mcCopyStr(out, cap, src, len);
}

// Builds ordered candidate keys:
//   [0] exact key
//   [1] explicit alias (if non-null and distinct)
//   [2..4] piano-* / muyu-* / sm8750-* prefix equivalents
struct AliasList {
  const char *ptrs[5] = {};
  char storage[2][96] = {};
  size_t count = 0;

  void add(const char *s)
  {
    if (!s || s[0] == '\0' || count >= 5) return;
    for (size_t i = 0; i < count; ++i) {
      if (mcStrEq(ptrs[i], s)) return;
    }
    ptrs[count++] = s;
  }

  void addPrefixAlias(const char *prefix, const char *suffix, size_t slot)
  {
    if (slot >= 2) return;
    const size_t plen = mcStrLen(prefix);
    const size_t slen = mcStrLen(suffix);
    if (plen + slen >= sizeof(storage[slot])) return;
    for (size_t i = 0; i < plen; ++i) storage[slot][i] = prefix[i];
    for (size_t i = 0; i < slen; ++i) storage[slot][plen + i] = suffix[i];
    storage[slot][plen + slen] = '\0';
    add(storage[slot]);
  }
};

inline void buildAliases(const char *key, const char *explicitAlias, AliasList *out)
{
  out->count = 0;
  if (!key || key[0] == '\0') return;
  out->add(key);
  if (explicitAlias && explicitAlias[0] != '\0') out->add(explicitAlias);

  static const char *const kPrefixes[3] = { "piano-", "muyu-", "sm8750-" };
  for (size_t i = 0; i < 3; ++i) {
    if (mcStartsWith(key, kPrefixes[i])) {
      const char *suffix = key + mcStrLen(kPrefixes[i]);
      if (suffix[0] == '\0') break;
      size_t slot = 0;
      for (size_t j = 0; j < 3; ++j) {
        if (j == i) continue;
        out->addPrefixAlias(kPrefixes[j], suffix, slot++);
      }
      break;
    }
  }
}

#if defined(KERNEL)
inline bool kernelReadAdt(const char *path, const char *key, RawValue *out)
{
  if (!path || !key || !out || !gIODTPlane) return false;
  IORegistryEntry *entry = IORegistryEntry::fromPath(path, gIODTPlane);
  if (!entry) return false;
  bool found = false;
  OSObject *obj = entry->copyProperty(key);
  if (OSBoolean *b = OSDynamicCast(OSBoolean, obj)) {
    out->kind = ValueKind::Bool;
    out->b = b->isTrue();
    found = true;
  } else if (OSNumber *n = OSDynamicCast(OSNumber, obj)) {
    out->kind = ValueKind::Uint;
    out->u = n->unsigned64BitValue();
    found = true;
  } else if (OSString *s = OSDynamicCast(OSString, obj)) {
    const char *cs = s->getCStringNoCopy();
    if (cs && mcCopyStr(out->text, sizeof(out->text), cs, mcStrLen(cs))) {
      out->kind = ValueKind::String;
      found = true;
    }
  } else if (OSData *d = OSDynamicCast(OSData, obj)) {
    const uint32_t len = d->getLength();
    const auto *bytes = static_cast<const uint8_t *>(d->getBytesNoCopy());
    if (bytes && len > 0) {
      out->kind = ValueKind::Bytes;
      out->bytes = bytes;
      out->len = len;
      found = true;
    }
  }
  OSSafeReleaseNULL(obj);
  entry->release();
  return found;
}

inline bool kernelReadBootArg(const char *key, RawValue *out)
{
  if (!key || !out) return false;
  char buf[sizeof(out->text)] = {};
  if (!PE_parse_boot_arg_str(key, buf, int(sizeof(buf)))) return false;
  buf[sizeof(buf) - 1] = '\0';
  out->kind = ValueKind::String;
  return mcCopyStr(out->text, sizeof(out->text), buf, mcStrLen(buf));
}
#endif

// Generic 4-tier resolver. `parse` validates/converts a RawValue into T;
// invalid values are ignored so resolution falls through to lower tiers.
template <typename T, typename ParseFn>
inline T resolve(const char *key, T defaultVal, const Options &opts, ParseFn parse)
{
  if (opts.outSource) *opts.outSource = Source::Default;
  if (!key || key[0] == '\0') return defaultVal;

  AliasList aliases;
  buildAliases(key, opts.alias, &aliases);

  const Backend *be = opts.backend;

  // Tier 1: runtime sysctl override.
  if (be && be->readSysctl) {
    for (size_t i = 0; i < aliases.count; ++i) {
      RawValue rv;
      if (be->readSysctl(be->ctx, aliases.ptrs[i], &rv)) {
        T val = defaultVal;
        if (parse(rv, &val)) {
          if (opts.outSource) *opts.outSource = Source::Sysctl;
          return val;
        }
      }
    }
  }

  // Tier 2: ADT DeviceProperties-injected property.
  const char *paths[2] = { opts.adtPath ? opts.adtPath : "/chosen", nullptr };
  size_t pathCount = 1;
  if (opts.adtPath && opts.checkChosen && !mcStrEq(opts.adtPath, "/chosen")) {
    paths[pathCount++] = "/chosen";
  }
  for (size_t p = 0; p < pathCount; ++p) {
    for (size_t i = 0; i < aliases.count; ++i) {
      RawValue rv;
      bool got = false;
      if (be && be->readAdt) {
        got = be->readAdt(be->ctx, paths[p], aliases.ptrs[i], &rv);
      }
#if defined(KERNEL)
      else if (!be) {
        got = kernelReadAdt(paths[p], aliases.ptrs[i], &rv);
      }
#endif
      if (got) {
        T val = defaultVal;
        if (parse(rv, &val)) {
          if (opts.outSource) *opts.outSource = Source::Adt;
          return val;
        }
      }
    }
  }

  // Tier 3: boot-args (exact key, explicit alias, piano-/muyu-/sm8750- aliases).
  for (size_t i = 0; i < aliases.count; ++i) {
    RawValue rv;
    bool got = false;
    if (be && be->readBootArg) {
      got = be->readBootArg(be->ctx, aliases.ptrs[i], &rv);
    }
#if defined(KERNEL)
    else if (!be) {
      got = kernelReadBootArg(aliases.ptrs[i], &rv);
    }
#endif
    if (got) {
      T val = defaultVal;
      if (parse(rv, &val)) {
        if (opts.outSource) *opts.outSource = Source::BootArg;
        return val;
      }
    }
  }

  // Tier 4: compile-time default.
  return defaultVal;
}

}  // namespace detail

// ---- Typed getters ---------------------------------------------------------

inline bool getBool(const char *key, bool defaultVal, const Options &opts = {})
{
  return detail::resolve<bool>(key, defaultVal, opts, [](const RawValue &rv, bool *out) {
    return detail::mcExtractBool(rv, out);
  });
}

inline uint32_t getU32(const char *key, uint32_t defaultVal, const Options &opts = {})
{
  return detail::resolve<uint32_t>(key, defaultVal, opts, [](const RawValue &rv, uint32_t *out) {
    uint64_t u = 0;
    if (!detail::mcExtractU64(rv, &u) || u > UINT32_MAX) return false;
    *out = static_cast<uint32_t>(u);
    return true;
  });
}

inline uint64_t getU64(const char *key, uint64_t defaultVal, const Options &opts = {})
{
  return detail::resolve<uint64_t>(key, defaultVal, opts, [](const RawValue &rv, uint64_t *out) {
    return detail::mcExtractU64(rv, out);
  });
}

inline int32_t getI32(const char *key, int32_t defaultVal, const Options &opts = {})
{
  return detail::resolve<int32_t>(key, defaultVal, opts, [](const RawValue &rv, int32_t *out) {
    int64_t v = 0;
    if (!detail::mcExtractI64(rv, &v) || v < INT32_MIN || v > INT32_MAX) return false;
    *out = static_cast<int32_t>(v);
    return true;
  });
}

inline bool getString(const char *key, const char *defaultVal, char *outBuf, size_t outCap, const Options &opts = {})
{
  if (!outBuf || outCap == 0) {
    if (opts.outSource) *opts.outSource = Source::Default;
    return false;
  }
  if (opts.outSource) *opts.outSource = Source::Default;
  if (!key || key[0] == '\0') {
    detail::mcCopyStrDefault(outBuf, outCap, defaultVal);
    return false;
  }

  detail::AliasList aliases;
  detail::buildAliases(key, opts.alias, &aliases);
  const Backend *be = opts.backend;

  // Tier 1: sysctl.
  if (be && be->readSysctl) {
    for (size_t i = 0; i < aliases.count; ++i) {
      RawValue rv;
      if (be->readSysctl(be->ctx, aliases.ptrs[i], &rv) && detail::mcExtractString(rv, outBuf, outCap)) {
        if (opts.outSource) *opts.outSource = Source::Sysctl;
        return true;
      }
    }
  }

  // Tier 2: ADT DeviceProperties.
  const char *paths[2] = { opts.adtPath ? opts.adtPath : "/chosen", nullptr };
  size_t pathCount = 1;
  if (opts.adtPath && opts.checkChosen && !detail::mcStrEq(opts.adtPath, "/chosen")) {
    paths[pathCount++] = "/chosen";
  }
  for (size_t p = 0; p < pathCount; ++p) {
    for (size_t i = 0; i < aliases.count; ++i) {
      RawValue rv;
      bool got = false;
      if (be && be->readAdt) {
        got = be->readAdt(be->ctx, paths[p], aliases.ptrs[i], &rv);
      }
#if defined(KERNEL)
      else if (!be) {
        got = detail::kernelReadAdt(paths[p], aliases.ptrs[i], &rv);
      }
#endif
      if (got && detail::mcExtractString(rv, outBuf, outCap)) {
        if (opts.outSource) *opts.outSource = Source::Adt;
        return true;
      }
    }
  }

  // Tier 3: boot-args.
  for (size_t i = 0; i < aliases.count; ++i) {
    RawValue rv;
    bool got = false;
    if (be && be->readBootArg) {
      got = be->readBootArg(be->ctx, aliases.ptrs[i], &rv);
    }
#if defined(KERNEL)
    else if (!be) {
      got = detail::kernelReadBootArg(aliases.ptrs[i], &rv);
    }
#endif
    if (got && detail::mcExtractString(rv, outBuf, outCap)) {
      if (opts.outSource) *opts.outSource = Source::BootArg;
      return true;
    }
  }

  // Tier 4: compile-time default.
  detail::mcCopyStrDefault(outBuf, outCap, defaultVal);
  return false;
}

// ---- Overloaded MuyuConfig::get(key, default, opts) ------------------------

inline bool get(const char *key, bool defaultVal, const Options &opts = {})
{
  return getBool(key, defaultVal, opts);
}

inline uint32_t get(const char *key, uint32_t defaultVal, const Options &opts = {})
{
  return getU32(key, defaultVal, opts);
}

inline uint64_t get(const char *key, uint64_t defaultVal, const Options &opts = {})
{
  return getU64(key, defaultVal, opts);
}

inline int32_t get(const char *key, int32_t defaultVal, const Options &opts = {})
{
  return getI32(key, defaultVal, opts);
}

inline bool get(const char *key, const char *defaultVal, char *outBuf, size_t outCap, const Options &opts = {})
{
  return getString(key, defaultVal, outBuf, outCap, opts);
}

// Returns true if any tier (sysctl / ADT / boot-arg) supplied a value for key/aliases.
inline bool present(const char *key, const Options &opts = {})
{
  Source src = Source::Default;
  Options check = opts;
  check.outSource = &src;
  char buf[128] = {};
  (void)getString(key, "", buf, sizeof(buf), check);
  if (src != Source::Default) return true;
  (void)getU64(key, 0ULL, check);
  return src != Source::Default;
}

}  // namespace MuyuConfig

#endif  // MUYU_CONFIG_H
