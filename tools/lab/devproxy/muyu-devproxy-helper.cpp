// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS userland stdio helper bridging tools/devproxy newline-delimited JSON
// wire protocol (ABI v1) to MuyuDevProxyUserClient over IOKit.
//
// Build (macOS host):
//   make -C tools/devproxy
// Dry-run / host protocol self-test (no IOKit open):
//   muyu-devproxy-helper --dry-run

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <utility>
#include <vector>

#include "DevProxyPolicy.h"

#if defined(__APPLE__) && !defined(MUYU_DEVPROXY_HELPER_HOST_TEST)
#include <AvailabilityMacros.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOReturn.h>
#include <mach/mach.h>
#define MUYU_DEVPROXY_HAVE_IOKIT 1
#else
#define MUYU_DEVPROXY_HAVE_IOKIT 0
#endif

namespace {

using namespace muyu::devproxy;

constexpr size_t kMaxLineBytes = 65536u;
constexpr uint32_t kMaxRangeKind = kRangeSpmi;

// ---------------------------------------------------------------------------
// Minimal strict JSON reader/writer for flat request objects.
// ---------------------------------------------------------------------------

struct JsonValue {
  enum class Type { Null, Bool, UInt, String };
  Type type = Type::Null;
  bool boolVal = false;
  uint64_t uintVal = 0u;
  std::string strVal;
};

struct JsonObject {
  std::vector<std::pair<std::string, JsonValue>> fields;

  const JsonValue *find(const char *key) const
  {
    for (const auto &kv : fields) {
      if (kv.first == key) return &kv.second;
    }
    return nullptr;
  }
};

void skipWs(const char *&p)
{
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
}

bool parseHexDigit(char c, uint32_t *out)
{
  if (c >= '0' && c <= '9') {
    *out = uint32_t(c - '0');
    return true;
  }
  if (c >= 'a' && c <= 'f') {
    *out = uint32_t(c - 'a' + 10);
    return true;
  }
  if (c >= 'A' && c <= 'F') {
    *out = uint32_t(c - 'A' + 10);
    return true;
  }
  return false;
}

bool parseJsonString(const char *&p, std::string *out)
{
  if (*p != '"') return false;
  ++p;
  out->clear();
  while (*p != '\0' && *p != '"') {
    const unsigned char ch = static_cast<unsigned char>(*p);
    if (ch < 0x20u) return false;
    if (*p == '\\') {
      ++p;
      switch (*p) {
        case '"': out->push_back('"'); break;
        case '\\': out->push_back('\\'); break;
        case '/': out->push_back('/'); break;
        case 'b': out->push_back('\b'); break;
        case 'f': out->push_back('\f'); break;
        case 'n': out->push_back('\n'); break;
        case 'r': out->push_back('\r'); break;
        case 't': out->push_back('\t'); break;
        case 'u': {
          uint32_t cp = 0u;
          for (int i = 0; i < 4; ++i) {
            uint32_t d = 0u;
            if (!parseHexDigit(p[1 + i], &d)) return false;
            cp = (cp << 4) | d;
          }
          p += 4;
          if (cp >= 0x80u) return false;  // ASCII-only keys/ops
          out->push_back(static_cast<char>(cp));
          break;
        }
        default: return false;
      }
      ++p;
    } else {
      out->push_back(*p++);
    }
  }
  if (*p != '"') return false;
  ++p;
  return true;
}

bool parseJsonUInt(const char *&p, uint64_t *out)
{
  if (*p < '0' || *p > '9') return false;
  const char *start = p;
  if (*p == '0' && (p[1] >= '0' && p[1] <= '9')) return false;
  while (*p >= '0' && *p <= '9') ++p;
  if (*p == '.' || *p == 'e' || *p == 'E') return false;
  const std::string digits(start, static_cast<size_t>(p - start));
  errno = 0;
  char *end = nullptr;
  const unsigned long long val = strtoull(digits.c_str(), &end, 10);
  if (errno == ERANGE || !end || *end != '\0') return false;
  *out = static_cast<uint64_t>(val);
  return true;
}

bool parseJsonObject(const char *line, JsonObject *out)
{
  out->fields.clear();
  const char *p = line;
  skipWs(p);
  if (*p != '{') return false;
  ++p;
  skipWs(p);
  if (*p == '}') {
    ++p;
    skipWs(p);
    return *p == '\0';
  }
  for (;;) {
    skipWs(p);
    std::string key;
    if (!parseJsonString(p, &key)) return false;
    skipWs(p);
    if (*p != ':') return false;
    ++p;
    skipWs(p);

    JsonValue val;
    if (*p == '"') {
      val.type = JsonValue::Type::String;
      if (!parseJsonString(p, &val.strVal)) return false;
    } else if (strncmp(p, "true", 4) == 0) {
      val.type = JsonValue::Type::Bool;
      val.boolVal = true;
      p += 4;
    } else if (strncmp(p, "false", 5) == 0) {
      val.type = JsonValue::Type::Bool;
      val.boolVal = false;
      p += 5;
    } else if (strncmp(p, "null", 4) == 0) {
      val.type = JsonValue::Type::Null;
      p += 4;
    } else if (*p >= '0' && *p <= '9') {
      val.type = JsonValue::Type::UInt;
      if (!parseJsonUInt(p, &val.uintVal)) return false;
    } else {
      return false;
    }
    out->fields.emplace_back(std::move(key), std::move(val));
    skipWs(p);
    if (*p == '}') {
      ++p;
      skipWs(p);
      return *p == '\0';
    }
    if (*p != ',') return false;
    ++p;
  }
}

std::string jsonEscape(const char *s)
{
  std::string out;
  out.push_back('"');
  for (const unsigned char *p = reinterpret_cast<const unsigned char *>(s ? s : ""); *p != '\0'; ++p) {
    switch (*p) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (*p < 0x20u) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", unsigned(*p));
          out += buf;
        } else {
          out.push_back(static_cast<char>(*p));
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

bool getReqUInt(const JsonObject &obj, const char *key, uint64_t *out)
{
  const JsonValue *v = obj.find(key);
  if (!v || v->type != JsonValue::Type::UInt) return false;
  *out = v->uintVal;
  return true;
}

bool getOptUInt(const JsonObject &obj, const char *key, uint64_t *out, bool *present)
{
  const JsonValue *v = obj.find(key);
  if (!v || v->type == JsonValue::Type::Null) {
    *present = false;
    return true;
  }
  if (v->type != JsonValue::Type::UInt) return false;
  *present = true;
  *out = v->uintVal;
  return true;
}

bool getOptBool(const JsonObject &obj, const char *key, bool fallback)
{
  const JsonValue *v = obj.find(key);
  if (!v || v->type != JsonValue::Type::Bool) return fallback;
  return v->boolVal;
}

void writeError(Status st, const char *msg)
{
  const std::string esc = jsonEscape(msg);
  fprintf(stdout, "{\"error\":%s,\"status\":%d}\n", esc.c_str(), static_cast<int>(st));
  fflush(stdout);
}

void writeRangeJson(const RangeOut &r)
{
  const std::string name = jsonEscape(r.name);
  fprintf(stdout,
          "{\"base\":%" PRIu64 ",\"flags\":%u,\"kind\":%u,\"name\":%s,\"size\":%" PRIu64 "}",
          r.base, r.flags, r.kind, name.c_str(), r.size);
}

// ---------------------------------------------------------------------------
// Backend interface: real IOKit client or offline dry-run policy simulator.
// ---------------------------------------------------------------------------

class Backend {
 public:
  virtual ~Backend() = default;
  virtual Status getInfo(InfoOut *out) = 0;
  virtual Status getRanges(bool hasKind, uint32_t kind, std::vector<RangeOut> *out) = 0;
  virtual Status mmioRead(const MmioReq &req, MmioResp *resp) = 0;
  virtual Status mmioWrite(const MmioReq &req, MmioResp *resp) = 0;
  virtual Status spmiRead(const SpmiReadReq &req, SpmiReadResp *resp) = 0;
  virtual Status rpmhRead(const RpmhReadReq &req, RpmhReadResp *resp) = 0;
  virtual Status getAuditStats(AuditStats *out) = 0;
};

class DryRunBackend final : public Backend {
 public:
  DryRunBackend()
  {
    policy_.reset();
    policy_.gateSources = kGateBootArg;
    policy_.addDeny(0x80000000ULL, 0x40000000ULL, kFlagSystemDram, "memory");
    policy_.addDeny(0x81D00000ULL, 0x00200000ULL, kFlagReservedMem, "smem");
    policy_.addDeny(0xFF800000ULL, 0x00380000ULL, kFlagReservedMem, "llcc-lpi");
    policy_.registerReadOnlyLlccRanges();
    policy_.registerReadOnlyAuditRanges();
  }

  Status getInfo(InfoOut *out) override
  {
    *out = InfoOut{};
    out->abiVersion = kAbiVersion;
    out->gateSources = policy_.gateSources;
    out->allowCount = policy_.allowCount;
    out->denyCount = policy_.denyCount;
    out->rpmhCount = policy_.rpmhCount;
    out->spmiCount = policy_.spmiCount;
    out->spmiReady = policy_.spmiReady ? 1u : 0u;
    out->denyIncomplete = policy_.denyIncomplete ? 1u : 0u;
    return Status::Ok;
  }

  Status getRanges(bool hasKind, uint32_t kind, std::vector<RangeOut> *out) override
  {
    out->clear();
    if (hasKind && kind > kMaxRangeKind) return Status::InvalidArg;
    const uint32_t first = hasKind ? kind : 0u;
    const uint32_t last = hasKind ? kind : kMaxRangeKind;
    for (uint32_t k = first; k <= last; ++k) {
      RangeOut ro{};
      for (uint32_t i = 0u; policy_.getRange(k, i, &ro); ++i) {
        out->push_back(ro);
      }
    }
    return Status::Ok;
  }

  Status mmioRead(const MmioReq &req, MmioResp *resp) override
  {
    *resp = MmioResp{};
    const Status st = policy_.validateMmio(req.addr, req.width, false);
    resp->status = static_cast<int32_t>(st);
    if (st == Status::Ok) ++stats_.mmioReads;
    else ++stats_.deniedCount;
    return st;
  }

  Status mmioWrite(const MmioReq &req, MmioResp *resp) override
  {
    *resp = MmioResp{};
    const Status st = policy_.validateMmio(req.addr, req.width, true);
    resp->status = static_cast<int32_t>(st);
    resp->value = req.value;
    if (st == Status::Ok) ++stats_.mmioWrites;
    else ++stats_.deniedCount;
    return st;
  }

  Status spmiRead(const SpmiReadReq &req, SpmiReadResp *resp) override
  {
    *resp = SpmiReadResp{};
    const Status st = policy_.validateSpmiRead(req.slaveId, req.periph, req.reg, req.byteCount);
    resp->status = static_cast<int32_t>(st);
    if (st == Status::Ok) ++stats_.spmiReads;
    else ++stats_.deniedCount;
    return st;
  }

  Status rpmhRead(const RpmhReadReq &req, RpmhReadResp *resp) override
  {
    *resp = RpmhReadResp{};
    const Status st = policy_.validateRpmhRead(req.addr, req.width, false);
    resp->status = static_cast<int32_t>(st);
    if (st == Status::Ok) ++stats_.rpmhReads;
    else ++stats_.deniedCount;
    return st;
  }

  Status getAuditStats(AuditStats *out) override
  {
    *out = stats_;
    return Status::Ok;
  }

 private:
  Policy policy_;
  AuditStats stats_;
};

#if MUYU_DEVPROXY_HAVE_IOKIT

Status ioReturnToStatus(kern_return_t kr)
{
  switch (kr) {
    case kIOReturnSuccess: return Status::Ok;
    case kIOReturnNotPrivileged: return Status::PermissionDenied;
    case kIOReturnNotReady: return Status::Disabled;
    case kIOReturnBadArgument: return Status::InvalidArg;
    case kIOReturnUnsupported: return Status::NotSupported;
    case kIOReturnTimeout: return Status::Timeout;
    default: return Status::IoError;
  }
}

uint32_t maxRangesForKind(uint32_t kind)
{
  switch (kind) {
    case kRangeAllowMmio: return kMaxAllowRanges;
    case kRangeDenyDram: return kMaxDenyRanges;
    case kRangeRpmh: return kMaxRpmhRanges;
    case kRangeSpmi: return kMaxSpmiWindows;
    default: return 0u;
  }
}

class IOKitBackend final : public Backend {
 public:
  ~IOKitBackend() override
  {
    if (conn_ != IO_OBJECT_NULL) {
      IOServiceClose(conn_);
      conn_ = IO_OBJECT_NULL;
    }
    if (service_ != IO_OBJECT_NULL) {
      IOObjectRelease(service_);
      service_ = IO_OBJECT_NULL;
    }
  }

  bool open(std::string *errOut)
  {
#if defined(MAC_OS_X_VERSION_MIN_REQUIRED) && MAC_OS_X_VERSION_MIN_REQUIRED >= 120000
    const mach_port_t mainPort = kIOMainPortDefault;
#else
    const mach_port_t mainPort = kIOMasterPortDefault;
#endif
    CFMutableDictionaryRef match = IOServiceMatching("MuyuDevProxy");
    if (!match) {
      *errOut = "IOServiceMatching(MuyuDevProxy) failed";
      return false;
    }
    service_ = IOServiceGetMatchingService(mainPort, match);
    if (service_ == IO_OBJECT_NULL) {
      *errOut = "MuyuDevProxy service not found (is muyu-devproxy=1 enabled?)";
      return false;
    }
    const kern_return_t kr = IOServiceOpen(service_, mach_task_self(), 0u, &conn_);
    if (kr != kIOReturnSuccess || conn_ == IO_OBJECT_NULL) {
      char buf[128];
      snprintf(buf, sizeof(buf), "IOServiceOpen(MuyuDevProxy) failed: 0x%x%s",
               unsigned(kr), kr == kIOReturnNotPrivileged ? " (root required)" : "");
      *errOut = buf;
      return false;
    }
    return true;
  }

  Status getInfo(InfoOut *out) override
  {
    size_t outSize = sizeof(*out);
    const kern_return_t kr =
        IOConnectCallStructMethod(conn_, kSelGetInfo, nullptr, 0u, out, &outSize);
    if (kr != kIOReturnSuccess) return ioReturnToStatus(kr);
    return outSize == sizeof(*out) ? Status::Ok : Status::IoError;
  }

  Status getRanges(bool hasKind, uint32_t kind, std::vector<RangeOut> *out) override
  {
    out->clear();
    if (hasKind && kind > kMaxRangeKind) return Status::InvalidArg;
    const uint32_t first = hasKind ? kind : 0u;
    const uint32_t last = hasKind ? kind : kMaxRangeKind;
    for (uint32_t k = first; k <= last; ++k) {
      const uint32_t limit = maxRangesForKind(k);
      for (uint32_t idx = 0u; idx < limit; ++idx) {
        const uint64_t scalars[2] = {k, idx};
        RangeOut ro{};
        size_t outSize = sizeof(ro);
        const kern_return_t kr = IOConnectCallMethod(
            conn_, kSelGetRange, scalars, 2u, nullptr, 0u, nullptr, nullptr, &ro, &outSize);
        if (kr == kIOReturnNotFound) break;
        if (kr != kIOReturnSuccess) return ioReturnToStatus(kr);
        if (outSize != sizeof(ro)) return Status::IoError;
        ro.name[kMaxRangeName - 1u] = '\0';
        out->push_back(ro);
      }
    }
    return Status::Ok;
  }

  Status mmioRead(const MmioReq &req, MmioResp *resp) override
  {
    size_t outSize = sizeof(*resp);
    const kern_return_t kr =
        IOConnectCallStructMethod(conn_, kSelMmioRead, &req, sizeof(req), resp, &outSize);
    if (kr != kIOReturnSuccess) return ioReturnToStatus(kr);
    return outSize == sizeof(*resp) ? static_cast<Status>(resp->status) : Status::IoError;
  }

  Status mmioWrite(const MmioReq &req, MmioResp *resp) override
  {
    size_t outSize = sizeof(*resp);
    const kern_return_t kr =
        IOConnectCallStructMethod(conn_, kSelMmioWrite, &req, sizeof(req), resp, &outSize);
    if (kr != kIOReturnSuccess) return ioReturnToStatus(kr);
    return outSize == sizeof(*resp) ? static_cast<Status>(resp->status) : Status::IoError;
  }

  Status spmiRead(const SpmiReadReq &req, SpmiReadResp *resp) override
  {
    size_t outSize = sizeof(*resp);
    const kern_return_t kr =
        IOConnectCallStructMethod(conn_, kSelSpmiRead, &req, sizeof(req), resp, &outSize);
    if (kr != kIOReturnSuccess) return ioReturnToStatus(kr);
    return outSize == sizeof(*resp) ? static_cast<Status>(resp->status) : Status::IoError;
  }

  Status rpmhRead(const RpmhReadReq &req, RpmhReadResp *resp) override
  {
    size_t outSize = sizeof(*resp);
    const kern_return_t kr =
        IOConnectCallStructMethod(conn_, kSelRpmhRead, &req, sizeof(req), resp, &outSize);
    if (kr != kIOReturnSuccess) return ioReturnToStatus(kr);
    return outSize == sizeof(*resp) ? static_cast<Status>(resp->status) : Status::IoError;
  }

  Status getAuditStats(AuditStats *out) override
  {
    size_t outSize = sizeof(*out);
    const kern_return_t kr =
        IOConnectCallStructMethod(conn_, kSelGetAuditStats, nullptr, 0u, out, &outSize);
    if (kr != kIOReturnSuccess) return ioReturnToStatus(kr);
    return outSize == sizeof(*out) ? Status::Ok : Status::IoError;
  }

 private:
  io_service_t service_ = IO_OBJECT_NULL;
  io_connect_t conn_ = IO_OBJECT_NULL;
};

#endif  // MUYU_DEVPROXY_HAVE_IOKIT

void handleRequest(Backend &backend, const JsonObject &obj)
{
  const JsonValue *opVal = obj.find("op");
  if (!opVal || opVal->type != JsonValue::Type::String) {
    writeError(Status::InvalidArg, "missing or invalid op");
    return;
  }
  const std::string &op = opVal->strVal;

  if (op == "info") {
    InfoOut info{};
    const Status st = backend.getInfo(&info);
    if (st != Status::Ok) {
      writeError(st, statusName(st));
      return;
    }
    fprintf(stdout,
            "{\"abi_version\":%u,\"allow_count\":%u,\"deny_count\":%u,\"deny_incomplete\":%u,"
            "\"gate_sources\":%u,\"rpmh_count\":%u,\"spmi_count\":%u,\"spmi_ready\":%s,\"status\":0}\n",
            info.abiVersion, info.allowCount, info.denyCount, info.denyIncomplete,
            info.gateSources, info.rpmhCount, info.spmiCount,
            info.spmiReady ? "true" : "false");
    fflush(stdout);
    return;
  }

  if (op == "ranges") {
    uint64_t kind = 0u;
    bool hasKind = false;
    if (!getOptUInt(obj, "kind", &kind, &hasKind) || (hasKind && kind > kMaxRangeKind)) {
      writeError(Status::InvalidArg, "invalid kind");
      return;
    }
    std::vector<RangeOut> list;
    const Status st = backend.getRanges(hasKind, static_cast<uint32_t>(kind), &list);
    if (st != Status::Ok) {
      writeError(st, statusName(st));
      return;
    }
    fputs("{\"ranges\":[", stdout);
    for (size_t i = 0u; i < list.size(); ++i) {
      if (i > 0u) fputc(',', stdout);
      writeRangeJson(list[i]);
    }
    fputs("],\"status\":0}\n", stdout);
    fflush(stdout);
    return;
  }

  if (op == "mmio_read") {
    uint64_t addr = 0u;
    uint64_t width = 0u;
    if (!getReqUInt(obj, "addr", &addr) || !getReqUInt(obj, "width", &width) || width > UINT32_MAX) {
      writeError(Status::InvalidArg, "mmio_read requires uint addr and width");
      return;
    }
    MmioReq req{};
    req.addr = addr;
    req.width = static_cast<uint32_t>(width);
    MmioResp resp{};
    const Status st = backend.mmioRead(req, &resp);
    if (st != Status::Ok) {
      writeError(st, statusName(st));
      return;
    }
    fprintf(stdout, "{\"status\":0,\"value\":%" PRIu64 "}\n", resp.value);
    fflush(stdout);
    return;
  }

  if (op == "mmio_write") {
    uint64_t addr = 0u;
    uint64_t width = 0u;
    uint64_t value = 0u;
    if (!getReqUInt(obj, "addr", &addr) || !getReqUInt(obj, "width", &width) ||
        !getReqUInt(obj, "value", &value) || width > UINT32_MAX) {
      writeError(Status::InvalidArg, "mmio_write requires uint addr, width, and value");
      return;
    }
    MmioReq req{};
    req.addr = addr;
    req.width = static_cast<uint32_t>(width);
    req.value = value;
    MmioResp resp{};
    const Status st = backend.mmioWrite(req, &resp);
    if (st != Status::Ok) {
      writeError(st, statusName(st));
      return;
    }
    fprintf(stdout, "{\"status\":0,\"value\":%" PRIu64 "}\n", resp.value);
    fflush(stdout);
    return;
  }

  if (op == "spmi_read") {
    uint64_t sid = 0u, periph = 0u, reg = 0u, count = 0u;
    if (!getReqUInt(obj, "sid", &sid) || !getReqUInt(obj, "periph", &periph) ||
        !getReqUInt(obj, "reg", &reg) || !getReqUInt(obj, "count", &count) ||
        sid > UINT32_MAX || periph > UINT32_MAX || reg > UINT32_MAX || count > UINT32_MAX) {
      writeError(Status::InvalidArg, "spmi_read requires uint sid, periph, reg, and count");
      return;
    }
    SpmiReadReq req{};
    req.slaveId = static_cast<uint32_t>(sid);
    req.periph = static_cast<uint32_t>(periph);
    req.reg = static_cast<uint32_t>(reg);
    req.byteCount = static_cast<uint32_t>(count);
    SpmiReadResp resp{};
    const Status st = backend.spmiRead(req, &resp);
    if (st != Status::Ok) {
      writeError(st, statusName(st));
      return;
    }
    fputs("{\"data\":[", stdout);
    const uint32_t emit = req.byteCount <= kSpmiMaxBytes ? req.byteCount : kSpmiMaxBytes;
    for (uint32_t i = 0u; i < emit; ++i) {
      if (i > 0u) fputc(',', stdout);
      fprintf(stdout, "%u", unsigned(resp.data[i]));
    }
    fprintf(stdout, "],\"spmi_status\":%u,\"status\":0}\n", resp.spmiStatus);
    fflush(stdout);
    return;
  }

  if (op == "rpmh_read") {
    uint64_t addr = 0u;
    uint64_t width = 0u;
    if (!getReqUInt(obj, "addr", &addr) || !getReqUInt(obj, "width", &width) || width > UINT32_MAX) {
      writeError(Status::InvalidArg, "rpmh_read requires uint addr and width");
      return;
    }
    if (getOptBool(obj, "is_write", false)) {
      writeError(Status::ReadOnly, statusName(Status::ReadOnly));
      return;
    }
    RpmhReadReq req{};
    req.addr = addr;
    req.width = static_cast<uint32_t>(width);
    RpmhReadResp resp{};
    const Status st = backend.rpmhRead(req, &resp);
    if (st != Status::Ok) {
      writeError(st, statusName(st));
      return;
    }
    fprintf(stdout, "{\"status\":0,\"value\":%" PRIu64 "}\n", resp.value);
    fflush(stdout);
    return;
  }

  if (op == "audit_stats") {
    AuditStats stats{};
    const Status st = backend.getAuditStats(&stats);
    if (st != Status::Ok) {
      writeError(st, statusName(st));
      return;
    }
    fprintf(stdout,
            "{\"denied_count\":%" PRIu64 ",\"mmio_reads\":%" PRIu64 ",\"mmio_writes\":%" PRIu64
            ",\"rpmh_reads\":%" PRIu64 ",\"spmi_reads\":%" PRIu64 ",\"status\":0}\n",
            stats.deniedCount, stats.mmioReads, stats.mmioWrites,
            stats.rpmhReads, stats.spmiReads);
    fflush(stdout);
    return;
  }

  writeError(Status::InvalidArg, "unknown op");
}

void printUsage(FILE *fp)
{
  fputs("usage: muyu-devproxy-helper [--dry-run] [--help]\n"
        "Reads newline-delimited JSON commands (tools/devproxy ABI v1) from stdin\n"
        "and writes one JSON response per line to stdout.\n",
        fp);
}

}  // namespace

int main(int argc, char **argv)
{
  bool dryRun = false;
  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--dry-run") == 0) {
      dryRun = true;
    } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      printUsage(stdout);
      return 0;
    } else {
      fprintf(stderr, "muyu-devproxy-helper: unknown argument: %s\n", argv[i]);
      printUsage(stderr);
      return 2;
    }
  }

  DryRunBackend dryBackend;
  Backend *backend = &dryBackend;

#if MUYU_DEVPROXY_HAVE_IOKIT
  IOKitBackend ioBackend;
  if (!dryRun) {
    std::string err;
    if (!ioBackend.open(&err)) {
      fprintf(stderr, "muyu-devproxy-helper: %s\n", err.c_str());
      return 1;
    }
    backend = &ioBackend;
  }
#else
  if (!dryRun) {
    fprintf(stderr, "muyu-devproxy-helper: built without IOKit; pass --dry-run on non-macOS hosts\n");
    return 1;
  }
#endif

  std::vector<char> buf(kMaxLineBytes + 1u, 0);
  while (fgets(buf.data(), static_cast<int>(kMaxLineBytes), stdin) != nullptr) {
    const size_t len = strlen(buf.data());
    if (len == kMaxLineBytes - 1u && buf[len - 1u] != '\n') {
      // Drain oversized line to keep framing synchronized.
      int ch = 0;
      while ((ch = fgetc(stdin)) != '\n' && ch != EOF) {}
      writeError(Status::InvalidArg, "request frame too large");
      continue;
    }
    JsonObject obj;
    if (!parseJsonObject(buf.data(), &obj)) {
      writeError(Status::InvalidArg, "malformed JSON request");
      continue;
    }
    handleRequest(*backend, obj);
  }
  return 0;
}
