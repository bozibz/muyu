// SPDX-License-Identifier: BSD-2-Clause-Patent
// MuyuDevProxy: gated, root-only development register proxy kext (Asahi m1n1 proxy concept).
//
// Activation gate (ALL must be false for default production safety):
//   - Misc.Debug.DevProxy=true (via MuyuConfig::get ADT injection from config.plist)
//   - boot-arg alias: muyu-devproxy=1  (or boot-arg Misc.Debug.DevProxy=true)
//   - ADT /chosen property: devproxy=1 (or devproxy=true / numeric 1)
//
// Security model:
//   - Root-only IOUserClient: IOUserClient::clientHasPrivilege(security, kIOClientPrivilegeAdministrator).
//   - MMIO read/write (8/16/32/64-bit): strictly inside DT-declared `reg` ranges
//     (translated through ancestor `ranges`), EXCLUDING all DRAM / XNU phys window /
//     /chosen/memory-map / reserved-memory ranges.
//   - Fail-closed: if deny table is empty, truncated, or exceeds depth limit, ALL ops fail.
//   - SPMI read: strictly read-only via observer channel matched by `reg-names`
//     ("core", "cnfg", "obsrvr") from the same node, under the shared Sm8750Spmi lock.
//   - RPMh read: strictly read-only inside DT-declared RPMh TCS (32-bit, DRAM-excluded)
//     or dedicated AOP cmd-db region (matched via `compatible`).
//   - Every MMIO write is audit-logged before and after execution with pid, uid, addr, width, value, status.
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <LogLine.h>
#include <MuyuConfig.h>
#include <Sm8750Spmi.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include "DevProxyPolicy.h"

extern "C" uint64_t gPhysBase, gPhysSize;

namespace {

using namespace muyu::devproxy;

constexpr uint32_t kSpmiCoreApidMapOff = 0x2000u;
constexpr uint32_t kSpmiMaxApids = 1024u;
constexpr uint32_t kSpmiObsvStride = 0x20u;
constexpr uint32_t kMaxDtDepth = 8u;
constexpr size_t kMaxDecodedRegs = 16u;
constexpr size_t kMaxBusRanges = 16u;

struct BusLevel {
  BusMapKind kind = BusMapKind::Missing;
  DtRangeMap maps[kMaxBusRanges] = {};
  size_t count = 0u;
};

// Heap-allocated DT walker scratch to keep recursive frames tiny on the 16 KiB kernel stack.
struct LoaderScratch {
  Range decoded[kMaxDecodedRegs] = {};
  BusLevel bus[kMaxDtDepth + 1u] = {};
};

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("MuyuDevProxy: ", fmt, ap);
  va_end(ap);
}

bool readMuyuConfigEnabled()
{
  MuyuConfig::Source src = MuyuConfig::Source::Default;
  MuyuConfig::Options opts;
  opts.adtPath = "/chosen";
  opts.checkChosen = false;
  opts.outSource = &src;
  const bool enabled = MuyuConfig::get("Misc.Debug.DevProxy", false, opts);
  // kGateConfig tracks config.plist-injected ADT property only; boot-args are reported via kGateBootArg.
  return enabled && src == MuyuConfig::Source::Adt;
}

bool readAdtDevProxyFlag()
{
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  if (!chosen) return false;
  bool enabled = false;
  OSObject *obj = chosen->copyProperty("devproxy");
  if (OSNumber *n = OSDynamicCast(OSNumber, obj)) {
    enabled = n->unsigned32BitValue() == 1u;
  } else if (OSBoolean *b = OSDynamicCast(OSBoolean, obj)) {
    enabled = b->isTrue();
  } else if (OSString *s = OSDynamicCast(OSString, obj)) {
    enabled = isTrueString(s->getCStringNoCopy());
  } else if (OSData *d = OSDynamicCast(OSData, obj)) {
    const uint32_t len = d->getLength();
    const auto *bytes = static_cast<const uint8_t *>(d->getBytesNoCopy());
    if (bytes && len == 4u) {
      uint32_t v = 0u;
      memcpy(&v, bytes, sizeof(v));
      enabled = v == 1u;
    } else if (bytes && len == 1u) {
      enabled = (bytes[0] == 1u || bytes[0] == '1');
    } else if (bytes && len > 0u) {
      char buf[16] = {};
      const size_t copy = len < sizeof(buf) - 1u ? len : sizeof(buf) - 1u;
      memcpy(buf, bytes, copy);
      enabled = isTrueString(buf, copy);
    }
  }
  OSSafeReleaseNULL(obj);
  chosen->release();
  return enabled;
}

uint32_t readGateSources()
{
  uint32_t alias = 0u;
  if (!PE_parse_boot_argn("muyu-devproxy", &alias, sizeof(alias))) alias = 0u;
  const uint32_t strictAlias = (alias == 1u) ? 1u : 0u;
  char cfgBuf[16] = {};
  const bool bootArgCfg =
      PE_parse_boot_argn("Misc.Debug.DevProxy", cfgBuf, sizeof(cfgBuf)) && isTrueString(cfgBuf, sizeof(cfgBuf));
  return evaluateGateSources(readMuyuConfigEnabled(), strictAlias, bootArgCfg, readAdtDevProxyFlag());
}

uint32_t readDtCells(IORegistryEntry *entry, const char *propName, uint32_t fallback)
{
  if (!entry) return fallback;
  OSObject *obj = entry->copyProperty(propName);
  uint32_t val = fallback;
  if (OSData *d = OSDynamicCast(OSData, obj)) {
    const auto *b = static_cast<const uint8_t *>(d->getBytesNoCopy());
    if (b && d->getLength() == 4u) {
      val = (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | uint32_t(b[3]);
    }
  } else if (OSNumber *n = OSDynamicCast(OSNumber, obj)) {
    val = n->unsigned32BitValue();
  }
  OSSafeReleaseNULL(obj);
  return (val == 1u || val == 2u) ? val : fallback;
}

bool containsSubstr(const char *haystack, const char *needle)
{
  if (!haystack || !needle) return false;
  const size_t nlen = strlen(needle);
  if (nlen == 0u) return true;
  const size_t hlen = strlen(haystack);
  if (hlen < nlen) return false;
  for (size_t i = 0u; i + nlen <= hlen; ++i) {
    if (memcmp(haystack + i, needle, nlen) == 0) return true;
  }
  return false;
}

bool propContainsToken(IORegistryEntry *entry, const char *propName, const char *token)
{
  if (!entry || !propName || !token) return false;
  OSObject *obj = entry->copyProperty(propName);
  bool found = false;
  if (OSString *s = OSDynamicCast(OSString, obj)) {
    found = containsSubstr(s->getCStringNoCopy(), token);
  } else if (OSData *d = OSDynamicCast(OSData, obj)) {
    const uint32_t len = d->getLength();
    const auto *b = static_cast<const uint8_t *>(d->getBytesNoCopy());
    const size_t tlen = strlen(token);
    if (b && tlen > 0u && len >= tlen) {
      for (uint32_t i = 0u; i + tlen <= len; ++i) {
        if (memcmp(b + i, token, tlen) == 0) {
          found = true;
          break;
        }
      }
    }
  }
  OSSafeReleaseNULL(obj);
  return found;
}

// Match an exact NUL-separated string entry in a DT `compatible` property.
bool compatibleHasExact(IORegistryEntry *entry, const char *token)
{
  if (!entry || !token) return false;
  OSObject *obj = entry->copyProperty("compatible");
  bool found = false;
  if (OSString *s = OSDynamicCast(OSString, obj)) {
    const char *cs = s->getCStringNoCopy();
    found = cs && strcmp(cs, token) == 0;
  } else if (OSData *d = OSDynamicCast(OSData, obj)) {
    const auto *b = static_cast<const uint8_t *>(d->getBytesNoCopy());
    const uint32_t len = d->getLength();
    if (b && len > 0u) {
      found = findDtRegNameIndex(b, len, token) >= 0;
    }
  }
  OSSafeReleaseNULL(obj);
  return found;
}

// Read and decode `reg` into scratch->decoded. Sets *hasReg=true if `reg` exists,
// and *truncated=true if malformed or exceeds maxOut.
size_t readEntryReg(IORegistryEntry *entry, uint32_t parentAddrCells, uint32_t parentSizeCells,
                    Range *out, size_t maxOut, bool *hasReg, bool *truncated)
{
  if (hasReg) *hasReg = false;
  if (truncated) *truncated = false;
  if (!entry || !out || maxOut == 0u) return 0u;
  OSObject *obj = entry->copyProperty("reg");
  if (!obj) return 0u;
  if (hasReg) *hasReg = true;
  size_t n = 0u;
  if (OSData *d = OSDynamicCast(OSData, obj)) {
    const auto *bytes = static_cast<const uint8_t *>(d->getBytesNoCopy());
    const uint32_t len = d->getLength();
    if (!bytes && len > 0u) {
      if (truncated) *truncated = true;
    } else if (bytes && len > 0u) {
      const char *name = entry->getName(gIODTPlane);
      n = parseBigEndianRegCells(bytes, len, parentAddrCells, parentSizeCells,
                                 out, maxOut, name ? name : "unnamed", truncated);
    }
  } else {
    if (truncated) *truncated = true;
  }
  OSSafeReleaseNULL(obj);
  return n;
}

void loadBusLevel(IORegistryEntry *node, uint32_t childAddrCells, uint32_t parentAddrCells,
                  uint32_t childSizeCells, uint32_t depth, BusLevel &level)
{
  level.count = 0u;
  if (depth == 0u) {
    level.kind = BusMapKind::Identity;
    return;
  }
  OSObject *obj = node->copyProperty("ranges");
  if (!obj) {
    // Missing `ranges` on a non-root bus: fail-closed (do not assume 1:1 identity).
    level.kind = BusMapKind::Missing;
    return;
  }
  if (OSData *d = OSDynamicCast(OSData, obj)) {
    const uint32_t len = d->getLength();
    const auto *bytes = static_cast<const uint8_t *>(d->getBytesNoCopy());
    if (len == 0u) {
      level.kind = BusMapKind::Identity;
    } else if (!bytes) {
      level.kind = BusMapKind::Invalid;
    } else {
      level.kind = parseBigEndianBusRanges(bytes, len, childAddrCells, parentAddrCells,
                                           childSizeCells, level.maps, kMaxBusRanges, &level.count);
    }
  } else {
    level.kind = BusMapKind::Invalid;
  }
  OSSafeReleaseNULL(obj);
}

// Translate [addr, addr + size) from child bus at `parentDepth` up to root physical address.
bool translateToRoot(uint64_t addr, uint64_t size, uint32_t parentDepth,
                     const LoaderScratch &scratch, uint64_t *outPhys)
{
  uint64_t cur = addr;
  for (int32_t d = static_cast<int32_t>(parentDepth); d >= 0; --d) {
    const BusLevel &lvl = scratch.bus[d];
    uint64_t next = 0u;
    if (!translateBusRangeOnce(cur, size, lvl.kind, lvl.maps, lvl.count, &next)) {
      return false;
    }
    cur = next;
  }
  if (outPhys) *outPhys = cur;
  return true;
}

bool isMemoryNode(IORegistryEntry *entry)
{
  if (!entry) return false;
  const char *name = entry->getName(gIODTPlane);
  if (name && (strncmp(name, "memory", 6) == 0)) return true;
  return propContainsToken(entry, "device_type", "memory");
}

bool isReservedMemoryRoot(IORegistryEntry *entry)
{
  if (!entry) return false;
  const char *name = entry->getName(gIODTPlane);
  return name && strcmp(name, "reserved-memory") == 0;
}

// Strictly match AOP cmd-db via `compatible` property (never substring of arbitrary node name).
bool isCmdDbNode(IORegistryEntry *entry)
{
  return compatibleHasExact(entry, "qcom,cmd-db") || compatibleHasExact(entry, "cmd-db");
}

bool isRpmhRscNode(IORegistryEntry *entry)
{
  return compatibleHasExact(entry, "qcom,rpmh-rsc") || propContainsToken(entry, "compatible", "rpmh-rsc");
}

bool isSpmiNode(IORegistryEntry *entry)
{
  return compatibleHasExact(entry, "qcom,spmi-pmic-arb") || propContainsToken(entry, "compatible", "spmi-pmic-arb");
}

bool isLlccNode(IORegistryEntry *entry)
{
  if (!entry) return false;
  if (isReadOnlyLlccName(entry->getName(gIODTPlane))) return true;
  return compatibleHasExact(entry, "qcom,llcc-v50") ||
         compatibleHasExact(entry, "qcom,cliffs-llcc");
}

bool isReadOnlyAuditNode(IORegistryEntry *entry)
{
  if (!entry) return false;
  if (isLlccNode(entry)) return true;
  return isReadOnlyAuditName(entry->getName(gIODTPlane));
}

void collectChosenMemoryMapDenies(Policy &policy)
{
  IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
  if (!map) return;
  OSDictionary *dict = map->dictionaryWithProperties();
  if (dict) {
    OSCollectionIterator *it = OSCollectionIterator::withCollection(dict);
    if (it) {
      while (OSObject *keyObj = it->getNextObject()) {
        const OSSymbol *key = OSDynamicCast(OSSymbol, keyObj);
        OSData *data = key ? OSDynamicCast(OSData, dict->getObject(key)) : nullptr;
        if (!data || data->getLength() != 16u) continue;
        const auto *bytes = static_cast<const uint8_t *>(data->getBytesNoCopy());
        if (!bytes) {
          policy.denyIncomplete = true;
          continue;
        }
        uint64_t phys = 0u;
        uint64_t size = 0u;
        memcpy(&phys, bytes, 8u);
        memcpy(&size, bytes + 8u, 8u);
        if (size == 0u) continue;
        if (!policy.addDeny(phys, size, kFlagReservedMem, key->getCStringNoCopy())) {
          policy.denyIncomplete = true;
        }
      }
      it->release();
    }
    dict->release();
  }
  map->release();
}

void collectDenyRanges(IORegistryEntry *node, uint32_t parentAddrCells, uint32_t parentSizeCells,
                       bool insideReserved, uint32_t depth, LoaderScratch &scratch, Policy &policy)
{
  if (!node) return;
  if (depth > kMaxDtDepth) {
    policy.denyIncomplete = true;
    return;
  }
  const bool memNode = isMemoryNode(node);
  const bool resRoot = isReservedMemoryRoot(node);
  if (memNode || insideReserved) {
    bool hasReg = false;
    bool truncated = false;
    const size_t n = readEntryReg(node, parentAddrCells, parentSizeCells,
                                  scratch.decoded, kMaxDecodedRegs, &hasReg, &truncated);
    if (truncated) policy.denyIncomplete = true;
    for (size_t i = 0u; i < n; ++i) {
      uint64_t physBase = scratch.decoded[i].base;
      if (depth > 0u && !translateToRoot(scratch.decoded[i].base, scratch.decoded[i].size,
                                         depth - 1u, scratch, &physBase)) {
        policy.denyIncomplete = true;
        continue;
      }
      const uint32_t flags = insideReserved ? kFlagReservedMem : kFlagSystemDram;
      if (!policy.addDeny(physBase, scratch.decoded[i].size, flags, scratch.decoded[i].name)) {
        policy.denyIncomplete = true;
      }
      if (insideReserved && isCmdDbNode(node)) {
        policy.addRpmh(physBase, scratch.decoded[i].size, kFlagRpmhCmdDb | kFlagReadOnly,
                       scratch.decoded[i].name);
      }
    }
  }
  const uint32_t myAddr = readDtCells(node, "#address-cells", parentAddrCells);
  const uint32_t mySize = readDtCells(node, "#size-cells", parentSizeCells);
  loadBusLevel(node, myAddr, parentAddrCells, mySize, depth, scratch.bus[depth]);
  OSIterator *it = node->getChildIterator(gIODTPlane);
  if (!it) return;
  while (OSObject *obj = it->getNextObject()) {
    if (IORegistryEntry *child = OSDynamicCast(IORegistryEntry, obj)) {
      collectDenyRanges(child, myAddr, mySize, insideReserved || resRoot, depth + 1u, scratch, policy);
    }
  }
  it->release();
}

void tryRegisterSpmiNode(IORegistryEntry *node, const Range *decoded, size_t count,
                         uint32_t parentDepth, const LoaderScratch &scratch, Policy &policy)
{
  if (policy.spmiReady) return;
  OSObject *namesObj = node->copyProperty("reg-names");
  OSData *namesData = OSDynamicCast(OSData, namesObj);
  const uint8_t *namesBytes = namesData ? static_cast<const uint8_t *>(namesData->getBytesNoCopy()) : nullptr;
  const uint32_t namesLen = namesData ? namesData->getLength() : 0u;
  const SpmiWindowIndices idx = (namesBytes && namesLen > 0u)
                                    ? resolveSpmiRegNames(namesBytes, namesLen)
                                    : SpmiWindowIndices{};
  OSSafeReleaseNULL(namesObj);
  if (!idx.ok) return;
  if (size_t(idx.core) >= count || size_t(idx.cnfg) >= count || size_t(idx.obsv) >= count) return;

  const int picks[3] = {idx.core, idx.cnfg, idx.obsv};
  const uint32_t flags[3] = {kFlagReadOnly | kFlagSpmiCore,
                             kFlagReadOnly | kFlagSpmiCnfg,
                             kFlagReadOnly | kFlagSpmiObsv};
  Range resolved[3] = {};
  for (int i = 0; i < 3; ++i) {
    const Range &src = decoded[picks[i]];
    uint64_t physBase = src.base;
    if (!translateToRoot(src.base, src.size, parentDepth, scratch, &physBase)) return;
    if (policy.overlapsDeny(physBase, src.size)) return;
    resolved[i] = src;
    resolved[i].base = physBase;
    resolved[i].flags = flags[i];
  }
  // Install all three windows atomically from the same SPMI node only.
  policy.spmiCount = 0u;
  for (int i = 0; i < 3; ++i) {
    if (!policy.addSpmiWindow(resolved[i].base, resolved[i].size, resolved[i].flags, resolved[i].name)) {
      policy.spmiCount = 0u;
      policy.spmiReady = false;
      return;
    }
  }
  policy.spmiReady = true;
}

void collectAllowRanges(IORegistryEntry *node, uint32_t parentAddrCells, uint32_t parentSizeCells,
                        bool insideReserved, uint32_t depth, LoaderScratch &scratch, Policy &policy)
{
  if (!node || depth > kMaxDtDepth) return;
  const bool memNode = isMemoryNode(node);
  const bool resRoot = isReservedMemoryRoot(node);
  const bool skipSubtree = memNode || resRoot || insideReserved;
  if (!skipSubtree && depth > 0u) {
    bool hasReg = false;
    bool truncated = false;
    const size_t n = readEntryReg(node, parentAddrCells, parentSizeCells,
                                  scratch.decoded, kMaxDecodedRegs, &hasReg, &truncated);
    if (!truncated && n > 0u) {
      if (isRpmhRscNode(node)) {
        for (size_t i = 0u; i < n; ++i) {
          uint64_t physBase = scratch.decoded[i].base;
          if (!translateToRoot(scratch.decoded[i].base, scratch.decoded[i].size,
                               depth - 1u, scratch, &physBase)) {
            continue;
          }
          if (!policy.overlapsDeny(physBase, scratch.decoded[i].size)) {
            policy.addRpmh(physBase, scratch.decoded[i].size, kFlagRpmhTcs | kFlagReadOnly,
                           scratch.decoded[i].name);
          }
        }
      } else if (isSpmiNode(node)) {
        tryRegisterSpmiNode(node, scratch.decoded, n, depth - 1u, scratch, policy);
      } else {
        const uint32_t allowFlags = isReadOnlyAuditNode(node) ? kFlagReadOnly : kFlagNone;
        for (size_t i = 0u; i < n; ++i) {
          uint64_t physBase = scratch.decoded[i].base;
          if (!translateToRoot(scratch.decoded[i].base, scratch.decoded[i].size,
                               depth - 1u, scratch, &physBase)) {
            continue;
          }
          // Never admit any DT reg range that overlaps DRAM or reserved-memory.
          if (!policy.overlapsDeny(physBase, scratch.decoded[i].size)) {
            policy.addAllow(physBase, scratch.decoded[i].size, allowFlags, scratch.decoded[i].name);
          }
        }
      }
    }
  }
  if (skipSubtree) return;
  const uint32_t myAddr = readDtCells(node, "#address-cells", parentAddrCells);
  const uint32_t mySize = readDtCells(node, "#size-cells", parentSizeCells);
  loadBusLevel(node, myAddr, parentAddrCells, mySize, depth, scratch.bus[depth]);
  OSIterator *it = node->getChildIterator(gIODTPlane);
  if (!it) return;
  while (OSObject *obj = it->getNextObject()) {
    if (IORegistryEntry *child = OSDynamicCast(IORegistryEntry, obj)) {
      collectAllowRanges(child, myAddr, mySize, false, depth + 1u, scratch, policy);
    }
  }
  it->release();
}

void loadPolicyFromDeviceTree(Policy &policy)
{
  // Always exclude the kernel's active DRAM window when known.
  if (gPhysSize > 0u) {
    if (!policy.addDeny(gPhysBase, gPhysSize, kFlagSystemDram, "xnu-phys-window")) {
      policy.denyIncomplete = true;
    }
  }
  collectChosenMemoryMapDenies(policy);

  IORegistryEntry *root = IORegistryEntry::getRegistryRoot();
  if (!root) {
    policy.denyIncomplete = true;
    return;
  }
  LoaderScratch *scratch = static_cast<LoaderScratch *>(IOMallocZero(sizeof(LoaderScratch)));
  if (!scratch) {
    policy.denyIncomplete = true;
    return;
  }
  const uint32_t rootAddr = readDtCells(root, "#address-cells", 2u);
  const uint32_t rootSize = readDtCells(root, "#size-cells", 2u);
  // Two-pass load: collect ALL DRAM / reserved-memory exclusions BEFORE admitting any allow range.
  collectDenyRanges(root, rootAddr, rootSize, false, 0u, *scratch, policy);
  if (policy.isDenyReady()) {
    collectAllowRanges(root, rootAddr, rootSize, false, 0u, *scratch, policy);
    policy.registerReadOnlyLlccRanges();
    policy.registerReadOnlyAuditRanges();
  }
  IOFree(scratch, sizeof(LoaderScratch));
}

Status mmioReadPhys(uint64_t physAddr, uint32_t width, uint64_t *outVal)
{
  if (!outVal || !isValidWidth(width)) return Status::BadWidth;
  IOMemoryDescriptor *desc =
      IOMemoryDescriptor::withPhysicalAddress(IOPhysicalAddress(physAddr), IOByteCount(width), kIODirectionIn);
  if (!desc) return Status::IoError;
  IOMemoryMap *map = desc->map(kIOMapInhibitCache | kIOMapReadOnly);
  if (!map) {
    desc->release();
    return Status::IoError;
  }
  const IOVirtualAddress va = map->getVirtualAddress();
  if (!va) {
    map->release();
    desc->release();
    return Status::IoError;
  }
  const volatile void *ptr = reinterpret_cast<const volatile void *>(static_cast<uintptr_t>(va));
  uint64_t v = 0u;
  switch (width) {
    case 1u: v = *reinterpret_cast<const volatile uint8_t *>(ptr); break;
    case 2u: v = *reinterpret_cast<const volatile uint16_t *>(ptr); break;
    case 4u: v = *reinterpret_cast<const volatile uint32_t *>(ptr); break;
    case 8u: v = *reinterpret_cast<const volatile uint64_t *>(ptr); break;
    default: break;
  }
  map->release();
  desc->release();
  *outVal = v;
  return Status::Ok;
}

Status mmioWritePhys(uint64_t physAddr, uint32_t width, uint64_t val)
{
  if (!isValidWidth(width)) return Status::BadWidth;
  IOMemoryDescriptor *desc =
      IOMemoryDescriptor::withPhysicalAddress(IOPhysicalAddress(physAddr), IOByteCount(width), kIODirectionOut);
  if (!desc) return Status::IoError;
  IOMemoryMap *map = desc->map(kIOMapInhibitCache);
  if (!map) {
    desc->release();
    return Status::IoError;
  }
  const IOVirtualAddress va = map->getVirtualAddress();
  if (!va) {
    map->release();
    desc->release();
    return Status::IoError;
  }
  volatile void *ptr = reinterpret_cast<volatile void *>(static_cast<uintptr_t>(va));
  switch (width) {
    case 1u: *reinterpret_cast<volatile uint8_t *>(ptr) = uint8_t(val); break;
    case 2u: *reinterpret_cast<volatile uint16_t *>(ptr) = uint16_t(val); break;
    case 4u: *reinterpret_cast<volatile uint32_t *>(ptr) = uint32_t(val); break;
    case 8u: *reinterpret_cast<volatile uint64_t *>(ptr) = val; break;
    default: break;
  }
  __asm__ volatile("dmb sy" ::: "memory");
  map->release();
  desc->release();
  return Status::Ok;
}

Status spmiObserverRead(const Policy &policy, const SpmiReadReq &req, SpmiReadResp *resp)
{
  if (!resp) return Status::InvalidArg;
  const Range *core = nullptr;
  const Range *obsv = nullptr;
  for (uint32_t i = 0u; i < policy.spmiCount; ++i) {
    if (policy.spmi[i].flags & kFlagSpmiCore) core = &policy.spmi[i];
    if (policy.spmi[i].flags & kFlagSpmiObsv) obsv = &policy.spmi[i];
  }
  if (!core || !obsv || core->size < 8u || obsv->size < 0x20u) return Status::NotSupported;

  IOMemoryDescriptor *coreDesc =
      IOMemoryDescriptor::withPhysicalAddress(IOPhysicalAddress(core->base), IOByteCount(core->size), kIODirectionIn);
  IOMemoryDescriptor *obsvDesc =
      IOMemoryDescriptor::withPhysicalAddress(IOPhysicalAddress(obsv->base), IOByteCount(obsv->size), kIODirectionInOut);
  if (!coreDesc || !obsvDesc) {
    OSSafeReleaseNULL(coreDesc);
    OSSafeReleaseNULL(obsvDesc);
    return Status::IoError;
  }
  IOMemoryMap *coreMap = coreDesc->map(kIOMapInhibitCache | kIOMapReadOnly);
  IOMemoryMap *obsvMap = obsvDesc->map(kIOMapInhibitCache);
  if (!coreMap || !obsvMap) {
    OSSafeReleaseNULL(coreMap);
    OSSafeReleaseNULL(obsvMap);
    coreDesc->release();
    obsvDesc->release();
    return Status::IoError;
  }

  const IOVirtualAddress coreVaRaw = coreMap->getVirtualAddress();
  const IOVirtualAddress obsvVaRaw = obsvMap->getVirtualAddress();
  if (!coreVaRaw || !obsvVaRaw) {
    obsvMap->release();
    coreMap->release();
    obsvDesc->release();
    coreDesc->release();
    return Status::IoError;
  }
  const uintptr_t coreVa = static_cast<uintptr_t>(coreVaRaw);
  const uintptr_t obsvVa = static_cast<uintptr_t>(obsvVaRaw);
  auto rdCore = [coreVa](uint32_t off) -> uint32_t {
    return *reinterpret_cast<const volatile uint32_t *>(coreVa + off);
  };
  const uint32_t version = rdCore(0x00u);
  const uint32_t count = rdCore(0x04u) & 0x7ffu;
  const bool v7 = version >= 0x70000000u && version < 0x80000000u && count > 0u && count <= kSpmiMaxApids;
  if (!v7 || core->size < kSpmiCoreApidMapOff + uint64_t(count) * 4u) {
    obsvMap->release();
    coreMap->release();
    obsvDesc->release();
    coreDesc->release();
    return Status::NotSupported;
  }

  const uint16_t ppid = uint16_t((req.slaveId << 8) | req.periph);
  int foundApid = -1;
  for (uint32_t i = 0u; i < count; ++i) {
    const uint32_t entry = rdCore(kSpmiCoreApidMapOff + i * 4u);
    if (entry && uint16_t((entry >> 8) & 0xfffu) == ppid) {
      foundApid = int(i);
      break;
    }
  }
  if (foundApid < 0 || uint64_t(foundApid) * kSpmiObsvStride + 0x20u > obsv->size) {
    obsvMap->release();
    coreMap->release();
    obsvDesc->release();
    coreDesc->release();
    return Status::OutOfRange;
  }

  const uintptr_t chVa = obsvVa + size_t(foundApid) * kSpmiObsvStride;
  uint32_t spmiStatus = 0u;
  const sm8750spmi::Result r = sm8750spmi::read(
      [chVa](uint32_t off) -> uint32_t {
        return *reinterpret_cast<const volatile uint32_t *>(chVa + off);
      },
      [chVa](uint32_t off, uint32_t v) {
        *reinterpret_cast<volatile uint32_t *>(chVa + off) = v;
      },
      [](unsigned us) { IODelay(us); },
      uint8_t(req.reg), resp->data, req.byteCount, &spmiStatus);
  resp->spmiStatus = spmiStatus;

  obsvMap->release();
  coreMap->release();
  obsvDesc->release();
  coreDesc->release();

  if (r == sm8750spmi::Result::ok) return Status::Ok;
  return r == sm8750spmi::Result::timeout ? Status::Timeout : Status::IoError;
}

}  // namespace

class MuyuDevProxy : public IOService {
  OSDeclareDefaultStructors(MuyuDevProxy)

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  IOReturn newUserClient(task_t owningTask, void *security, UInt32 type,
                         OSDictionary *properties, IOUserClient **handler) override;
  IOReturn newUserClient(task_t owningTask, void *security, UInt32 type,
                         IOUserClient **handler) override;

  const Policy &policy() const { return *fPolicy; }
  IOLock *lock() const { return fLock; }
  AuditStats &stats() { return fStats; }

  void recordAudit(const AuditEntry &entry)
  {
    char line[256] = {};
    formatAuditLog(entry, line, sizeof(line));
    note("%s", line);
  }

  void incrementDenied()
  {
    if (!fLock) return;
    IOLockLock(fLock);
    ++fStats.deniedCount;
    IOLockUnlock(fLock);
  }

 private:
  IOReturn openClient(task_t owningTask, void *security, UInt32 type,
                      OSDictionary *properties, IOUserClient **handler);

  Policy *fPolicy = nullptr;
  AuditStats fStats;
  IOLock *fLock = nullptr;
};

class MuyuDevProxyUserClient : public IOUserClient {
  OSDeclareDefaultStructors(MuyuDevProxyUserClient)

 public:
  bool initWithTask(task_t owningTask, void *security, UInt32 type, OSDictionary *properties) override;
  bool start(IOService *provider) override;
  IOReturn clientClose() override;
  void stop(IOService *provider) override;
  void free() override;
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                          IOExternalMethodDispatch *dispatch, OSObject *target, void *ref) override;

 private:
  MuyuDevProxy *retainOwner();
  void releaseOwnerRef();

  static IOReturn sGetInfo(OSObject *target, void *ref, IOExternalMethodArguments *args);
  static IOReturn sGetRange(OSObject *target, void *ref, IOExternalMethodArguments *args);
  static IOReturn sMmioRead(OSObject *target, void *ref, IOExternalMethodArguments *args);
  static IOReturn sMmioWrite(OSObject *target, void *ref, IOExternalMethodArguments *args);
  static IOReturn sSpmiRead(OSObject *target, void *ref, IOExternalMethodArguments *args);
  static IOReturn sRpmhRead(OSObject *target, void *ref, IOExternalMethodArguments *args);
  static IOReturn sGetAuditStats(OSObject *target, void *ref, IOExternalMethodArguments *args);

  static const IOExternalMethodDispatch sMethods[kSelCount];

  IOLock *fOwnerLock = nullptr;
  MuyuDevProxy *fOwner = nullptr;
  void *fSecurity = nullptr;
  uint32_t fClientPid = 0u;
  uint32_t fClientUid = 0u;
};

OSDefineMetaClassAndStructors(MuyuDevProxy, IOService)
OSDefineMetaClassAndStructors(MuyuDevProxyUserClient, IOUserClient)

const IOExternalMethodDispatch MuyuDevProxyUserClient::sMethods[kSelCount] = {
    [kSelGetInfo] = {&MuyuDevProxyUserClient::sGetInfo, 0, 0, 0, sizeof(InfoOut)},
    [kSelGetRange] = {&MuyuDevProxyUserClient::sGetRange, 2, 0, 0, sizeof(RangeOut)},
    [kSelMmioRead] = {&MuyuDevProxyUserClient::sMmioRead, 0, sizeof(MmioReq), 0, sizeof(MmioResp)},
    [kSelMmioWrite] = {&MuyuDevProxyUserClient::sMmioWrite, 0, sizeof(MmioReq), 0, sizeof(MmioResp)},
    [kSelSpmiRead] = {&MuyuDevProxyUserClient::sSpmiRead, 0, sizeof(SpmiReadReq), 0, sizeof(SpmiReadResp)},
    [kSelRpmhRead] = {&MuyuDevProxyUserClient::sRpmhRead, 0, sizeof(RpmhReadReq), 0, sizeof(RpmhReadResp)},
    [kSelGetAuditStats] = {&MuyuDevProxyUserClient::sGetAuditStats, 0, 0, 0, sizeof(AuditStats)},
};

IOService *MuyuDevProxy::probe(IOService *provider, SInt32 *score)
{
  const uint32_t gates = readGateSources();
  if (!isEnabled(gates)) return nullptr;
  if (!OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool MuyuDevProxy::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  const uint32_t gates = readGateSources();
  if (!isEnabled(gates)) {
    IOService::stop(provider);
    return false;
  }
  fPolicy = static_cast<Policy *>(IOMallocZero(sizeof(Policy)));
  if (!fPolicy) {
    IOService::stop(provider);
    return false;
  }
  fPolicy->reset();
  fPolicy->gateSources = gates;
  fLock = IOLockAlloc();
  if (!fLock) {
    IOFree(fPolicy, sizeof(Policy));
    fPolicy = nullptr;
    IOService::stop(provider);
    return false;
  }
  loadPolicyFromDeviceTree(*fPolicy);
  setProperty("IOUserClientClass", "MuyuDevProxyUserClient");
  setProperty("DevProxyAbiVersion", kAbiVersion, 32);
  setProperty("DevProxyGateSources", fPolicy->gateSources, 32);
  setProperty("DevProxyAllowRanges", fPolicy->allowCount, 32);
  setProperty("DevProxyDenyRanges", fPolicy->denyCount, 32);
  setProperty("DevProxyDenyIncomplete", fPolicy->denyIncomplete);
  setProperty("DevProxyRpmhRanges", fPolicy->rpmhCount, 32);
  setProperty("DevProxySpmiReady", fPolicy->spmiReady);
  note("enabled (gates=0x%x allow=%u deny=%u deny_incomplete=%u rpmh=%u spmi=%u ready=%u)",
       fPolicy->gateSources, fPolicy->allowCount, fPolicy->denyCount,
       fPolicy->denyIncomplete ? 1u : 0u,
       fPolicy->rpmhCount, fPolicy->spmiCount, fPolicy->spmiReady ? 1u : 0u);
  registerService();
  return true;
}

void MuyuDevProxy::stop(IOService *provider)
{
  IOService::stop(provider);
}

void MuyuDevProxy::free()
{
  if (fLock) {
    IOLockFree(fLock);
    fLock = nullptr;
  }
  if (fPolicy) {
    IOFree(fPolicy, sizeof(Policy));
    fPolicy = nullptr;
  }
  IOService::free();
}

IOReturn MuyuDevProxy::openClient(task_t owningTask, void *security, UInt32 type,
                                  OSDictionary *properties, IOUserClient **handler)
{
  if (handler) *handler = nullptr;
  if (!handler || !owningTask || !fPolicy || !isEnabled(fPolicy->gateSources)) return kIOReturnNotReady;
  const bool isAdmin =
      IOUserClient::clientHasPrivilege(security, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
  if (checkPrivilege(isAdmin) != Status::Ok) {
    incrementDenied();
    note("AUDIT op=open pid=%d uid=%u status=permission-denied",
         proc_selfpid(), static_cast<unsigned>(kauth_getuid()));
    return kIOReturnNotPrivileged;
  }
  MuyuDevProxyUserClient *client = new MuyuDevProxyUserClient;
  if (!client) return kIOReturnNoMemory;
  if (!client->initWithTask(owningTask, security, type, properties) || !client->attach(this)) {
    client->release();
    return kIOReturnError;
  }
  if (!client->start(this)) {
    client->detach(this);
    client->release();
    return kIOReturnError;
  }
  *handler = client;
  return kIOReturnSuccess;
}

IOReturn MuyuDevProxy::newUserClient(task_t t, void *s, UInt32 type,
                                     OSDictionary *p, IOUserClient **handler)
{
  return openClient(t, s, type, p, handler);
}

IOReturn MuyuDevProxy::newUserClient(task_t t, void *s, UInt32 type, IOUserClient **handler)
{
  return openClient(t, s, type, nullptr, handler);
}

bool MuyuDevProxyUserClient::initWithTask(task_t owningTask, void *security, UInt32 type,
                                          OSDictionary *properties)
{
  if (!IOUserClient::initWithTask(owningTask, security, type, properties)) return false;
  fOwnerLock = IOLockAlloc();
  if (!fOwnerLock) return false;
  fSecurity = security;
  fClientPid = static_cast<uint32_t>(proc_selfpid());
  fClientUid = static_cast<uint32_t>(kauth_getuid());
  return true;
}

bool MuyuDevProxyUserClient::start(IOService *provider)
{
  MuyuDevProxy *owner = OSDynamicCast(MuyuDevProxy, provider);
  if (!owner || !fOwnerLock || !IOUserClient::start(provider)) return false;
  owner->retain();
  IOLockLock(fOwnerLock);
  fOwner = owner;
  IOLockUnlock(fOwnerLock);
  return true;
}

MuyuDevProxy *MuyuDevProxyUserClient::retainOwner()
{
  if (!fOwnerLock) return nullptr;
  IOLockLock(fOwnerLock);
  MuyuDevProxy *owner = fOwner;
  if (owner) owner->retain();
  IOLockUnlock(fOwnerLock);
  return owner;
}

void MuyuDevProxyUserClient::releaseOwnerRef()
{
  if (!fOwnerLock) return;
  IOLockLock(fOwnerLock);
  MuyuDevProxy *owner = fOwner;
  fOwner = nullptr;
  IOLockUnlock(fOwnerLock);
  if (owner) owner->release();
}

IOReturn MuyuDevProxyUserClient::clientClose()
{
  releaseOwnerRef();
  terminate();
  return kIOReturnSuccess;
}

void MuyuDevProxyUserClient::stop(IOService *provider)
{
  releaseOwnerRef();
  IOUserClient::stop(provider);
}

void MuyuDevProxyUserClient::free()
{
  releaseOwnerRef();
  if (fOwnerLock) {
    IOLockFree(fOwnerLock);
    fOwnerLock = nullptr;
  }
  IOUserClient::free();
}

IOReturn MuyuDevProxyUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                                IOExternalMethodDispatch *dispatch, OSObject *target,
                                                void *ref)
{
  if (selector >= kSelCount) return kIOReturnBadArgument;
  MuyuDevProxy *owner = retainOwner();
  if (!owner) return kIOReturnNotReady;
  const bool isAdmin =
      IOUserClient::clientHasPrivilege(fSecurity, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
  if (checkPrivilege(isAdmin) != Status::Ok) {
    owner->incrementDenied();
    owner->release();
    return kIOReturnNotPrivileged;
  }
  const IOReturn ret = IOUserClient::externalMethod(
      selector, args, const_cast<IOExternalMethodDispatch *>(&sMethods[selector]), this, owner);
  owner->release();
  return ret;
}

IOReturn MuyuDevProxyUserClient::sGetInfo(OSObject *, void *ref, IOExternalMethodArguments *args)
{
  auto *owner = static_cast<MuyuDevProxy *>(ref);
  if (!owner || !args->structureOutput || args->structureOutputSize < sizeof(InfoOut)) {
    return kIOReturnBadArgument;
  }
  const Policy &p = owner->policy();
  InfoOut info{};
  info.abiVersion = kAbiVersion;
  info.gateSources = p.gateSources;
  info.allowCount = p.allowCount;
  info.denyCount = p.denyCount;
  info.rpmhCount = p.rpmhCount;
  info.spmiCount = p.spmiCount;
  info.spmiReady = p.spmiReady ? 1u : 0u;
  info.denyIncomplete = p.denyIncomplete ? 1u : 0u;
  memcpy(args->structureOutput, &info, sizeof(info));
  args->structureOutputSize = sizeof(info);
  return kIOReturnSuccess;
}

IOReturn MuyuDevProxyUserClient::sGetRange(OSObject *, void *ref, IOExternalMethodArguments *args)
{
  auto *owner = static_cast<MuyuDevProxy *>(ref);
  if (!owner || !args->scalarInput || args->scalarInputCount < 2u ||
      !args->structureOutput || args->structureOutputSize < sizeof(RangeOut)) {
    return kIOReturnBadArgument;
  }
  if (args->scalarInput[0] > UINT32_MAX || args->scalarInput[1] > UINT32_MAX) {
    return kIOReturnBadArgument;
  }
  RangeOut out{};
  const uint32_t kind = static_cast<uint32_t>(args->scalarInput[0]);
  const uint32_t idx = static_cast<uint32_t>(args->scalarInput[1]);
  if (!owner->policy().getRange(kind, idx, &out)) return kIOReturnNotFound;
  memcpy(args->structureOutput, &out, sizeof(out));
  args->structureOutputSize = sizeof(out);
  return kIOReturnSuccess;
}

IOReturn MuyuDevProxyUserClient::sMmioRead(OSObject *, void *ref, IOExternalMethodArguments *args)
{
  auto *owner = static_cast<MuyuDevProxy *>(ref);
  if (!owner || !args->structureInput || args->structureInputSize < sizeof(MmioReq) ||
      !args->structureOutput || args->structureOutputSize < sizeof(MmioResp)) {
    return kIOReturnBadArgument;
  }
  MmioReq req{};
  MmioResp resp{};
  memcpy(&req, args->structureInput, sizeof(req));
  Status st = owner->policy().validateMmio(req.addr, req.width, false);
  if (st == Status::Ok) {
    st = mmioReadPhys(req.addr, req.width, &resp.value);
  }
  IOLockLock(owner->lock());
  if (st == Status::Ok) ++owner->stats().mmioReads;
  else ++owner->stats().deniedCount;
  IOLockUnlock(owner->lock());
  resp.status = static_cast<int32_t>(st);
  memcpy(args->structureOutput, &resp, sizeof(resp));
  args->structureOutputSize = sizeof(resp);
  return kIOReturnSuccess;
}

IOReturn MuyuDevProxyUserClient::sMmioWrite(OSObject *target, void *ref, IOExternalMethodArguments *args)
{
  auto *self = static_cast<MuyuDevProxyUserClient *>(target);
  auto *owner = static_cast<MuyuDevProxy *>(ref);
  if (!owner || !args->structureInput || args->structureInputSize < sizeof(MmioReq) ||
      !args->structureOutput || args->structureOutputSize < sizeof(MmioResp)) {
    return kIOReturnBadArgument;
  }
  MmioReq req{};
  MmioResp resp{};
  memcpy(&req, args->structureInput, sizeof(req));
  Status st = owner->policy().validateMmio(req.addr, req.width, true);

  AuditEntry audit{};
  audit.addr = req.addr;
  audit.value = req.value;
  audit.width = req.width;
  audit.pid = self->fClientPid;
  audit.uid = self->fClientUid;

  if (st == Status::Ok) {
    // Log BEFORE performing the hardware store so faults/hangs leave an audit trail.
    audit.op = "mmio-write-pre";
    audit.status = static_cast<int32_t>(Status::Ok);
    owner->recordAudit(audit);
    st = mmioWritePhys(req.addr, req.width, req.value);
  }

  IOLockLock(owner->lock());
  if (st == Status::Ok) ++owner->stats().mmioWrites;
  else ++owner->stats().deniedCount;
  IOLockUnlock(owner->lock());

  audit.op = "mmio-write";
  audit.status = static_cast<int32_t>(st);
  owner->recordAudit(audit);

  resp.status = static_cast<int32_t>(st);
  resp.value = req.value;
  memcpy(args->structureOutput, &resp, sizeof(resp));
  args->structureOutputSize = sizeof(resp);
  return kIOReturnSuccess;
}

IOReturn MuyuDevProxyUserClient::sSpmiRead(OSObject *, void *ref, IOExternalMethodArguments *args)
{
  auto *owner = static_cast<MuyuDevProxy *>(ref);
  if (!owner || !args->structureInput || args->structureInputSize < sizeof(SpmiReadReq) ||
      !args->structureOutput || args->structureOutputSize < sizeof(SpmiReadResp)) {
    return kIOReturnBadArgument;
  }
  SpmiReadReq req{};
  SpmiReadResp resp{};
  memcpy(&req, args->structureInput, sizeof(req));
  Status st = owner->policy().validateSpmiRead(req.slaveId, req.periph, req.reg, req.byteCount);
  if (st == Status::Ok) {
    st = spmiObserverRead(owner->policy(), req, &resp);
  }
  IOLockLock(owner->lock());
  if (st == Status::Ok) ++owner->stats().spmiReads;
  else ++owner->stats().deniedCount;
  IOLockUnlock(owner->lock());
  resp.status = static_cast<int32_t>(st);
  memcpy(args->structureOutput, &resp, sizeof(resp));
  args->structureOutputSize = sizeof(resp);
  return kIOReturnSuccess;
}

IOReturn MuyuDevProxyUserClient::sRpmhRead(OSObject *, void *ref, IOExternalMethodArguments *args)
{
  auto *owner = static_cast<MuyuDevProxy *>(ref);
  if (!owner || !args->structureInput || args->structureInputSize < sizeof(RpmhReadReq) ||
      !args->structureOutput || args->structureOutputSize < sizeof(RpmhReadResp)) {
    return kIOReturnBadArgument;
  }
  RpmhReadReq req{};
  RpmhReadResp resp{};
  memcpy(&req, args->structureInput, sizeof(req));
  Status st = owner->policy().validateRpmhRead(req.addr, req.width, false);
  if (st == Status::Ok) {
    st = mmioReadPhys(req.addr, req.width, &resp.value);
  }
  IOLockLock(owner->lock());
  if (st == Status::Ok) ++owner->stats().rpmhReads;
  else ++owner->stats().deniedCount;
  IOLockUnlock(owner->lock());
  resp.status = static_cast<int32_t>(st);
  memcpy(args->structureOutput, &resp, sizeof(resp));
  args->structureOutputSize = sizeof(resp);
  return kIOReturnSuccess;
}

IOReturn MuyuDevProxyUserClient::sGetAuditStats(OSObject *, void *ref, IOExternalMethodArguments *args)
{
  auto *owner = static_cast<MuyuDevProxy *>(ref);
  if (!owner || !args->structureOutput || args->structureOutputSize < sizeof(AuditStats)) {
    return kIOReturnBadArgument;
  }
  AuditStats snap{};
  IOLockLock(owner->lock());
  snap = owner->stats();
  IOLockUnlock(owner->lock());
  memcpy(args->structureOutput, &snap, sizeof(snap));
  args->structureOutputSize = sizeof(snap);
  return kIOReturnSuccess;
}
