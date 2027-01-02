// SPDX-License-Identifier: BSD-2-Clause-Patent
// Thorough ASan + UBSan host unit tests for MuyuDevProxy policy, bounds,
// DRAM exclusion, alignment, overflow, privilege, SPMI, RPMh, DT parsing, and audit log.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "DevProxyPolicy.h"

using namespace muyu::devproxy;

namespace {

constexpr uint64_t kMmioBase = 0x0c400000ULL;
constexpr uint64_t kMmioSize = 0x00010000ULL;
constexpr uint64_t kDramBase = 0x80000000ULL;
constexpr uint64_t kDramSize = 0x40000000ULL;
constexpr uint64_t kCmdDbBase = 0x81c60000ULL;
constexpr uint64_t kCmdDbSize = 0x00020000ULL;
constexpr uint64_t kRscBase = 0x17a20000ULL;
constexpr uint64_t kRscSize = 0x00010000ULL;
constexpr uint64_t kSpmiCoreBase = 0x0c400000ULL;
constexpr uint64_t kSpmiCnfgBase = 0x0c42d000ULL;
constexpr uint64_t kSpmiObsvBase = 0x0c440000ULL;

Policy makeBasePolicy()
{
  Policy p;
  p.gateSources = kGateBootArg;
  assert(p.addDeny(kDramBase, kDramSize, kFlagSystemDram, "memory"));
  assert(p.addDeny(kCmdDbBase, kCmdDbSize, kFlagReservedMem, "aop-cmd-db"));
  assert(p.addAllow(kMmioBase, kMmioSize, kFlagNone, "test-mmio"));
  assert(p.addAllow(0x01000000ULL, 0x1000ULL, kFlagReadOnly, "ro-mmio"));
  assert(p.addRpmh(kRscBase, kRscSize, kFlagRpmhTcs, "apps-rsc"));
  assert(p.addRpmh(kCmdDbBase, kCmdDbSize, kFlagRpmhCmdDb, "aop-cmd-db"));
  assert(p.addSpmiWindow(kSpmiCoreBase, 0x3000ULL, kFlagSpmiCore, "spmi-core"));
  assert(p.addSpmiWindow(kSpmiCnfgBase, 0x1000ULL, kFlagSpmiCnfg, "spmi-cnfg"));
  assert(p.addSpmiWindow(kSpmiObsvBase, 0x8000ULL, kFlagSpmiObsv, "spmi-obsv"));
  p.spmiReady = true;
  return p;
}

void testGatingAndPrivilege()
{
  assert(!isEnabled(evaluateGateSources(false, 0u, false, false)));
  assert(evaluateGateSources(true, 0u, false, false) == kGateConfig);
  assert(evaluateGateSources(false, 1u, false, false) == kGateBootArg);
  assert(evaluateGateSources(false, 0u, true, false) == kGateBootArg);
  assert(evaluateGateSources(false, 0u, false, true) == kGateAdtProp);
  assert(evaluateGateSources(true, 1u, false, true) == (kGateConfig | kGateBootArg | kGateAdtProp));

  assert(isTrueString("1"));
  assert(isTrueString("true"));
  assert(isTrueString("TRUE"));
  assert(!isTrueString("Yes"));
  assert(!isTrueString("on"));
  assert(!isTrueString("0"));
  assert(!isTrueString("false"));
  assert(!isTrueString(""));
  assert(!isTrueString(nullptr));

  assert(checkPrivilege(true) == Status::Ok);
  assert(checkPrivilege(false) == Status::PermissionDenied);

  Policy disabled;
  assert(disabled.validateMmio(kMmioBase, 4u, false) == Status::Disabled);
  assert(disabled.validateMmio(kMmioBase, 4u, true) == Status::Disabled);
  assert(disabled.validateSpmiRead(0u, 0x10u, 0x04u, 1u) == Status::Disabled);
  assert(disabled.validateRpmhRead(kRscBase, 4u, false) == Status::Disabled);
}

void testWidthAndAlignment()
{
  Policy p = makeBasePolicy();
  // Valid widths: 1, 2, 4, 8
  assert(p.validateMmio(kMmioBase, 1u, false) == Status::Ok);
  assert(p.validateMmio(kMmioBase, 2u, false) == Status::Ok);
  assert(p.validateMmio(kMmioBase, 4u, false) == Status::Ok);
  assert(p.validateMmio(kMmioBase, 8u, false) == Status::Ok);
  // Invalid widths
  const uint32_t badWidths[] = {0u, 3u, 5u, 6u, 7u, 16u, 64u};
  for (uint32_t bad : badWidths) {
    assert(p.validateMmio(kMmioBase, bad, false) == Status::BadWidth);
    assert(p.validateMmio(kMmioBase, bad, true) == Status::BadWidth);
  }
  // Unaligned accesses
  assert(p.validateMmio(kMmioBase + 1u, 1u, false) == Status::Ok);
  assert(p.validateMmio(kMmioBase + 1u, 2u, false) == Status::Unaligned);
  assert(p.validateMmio(kMmioBase + 2u, 2u, false) == Status::Ok);
  assert(p.validateMmio(kMmioBase + 2u, 4u, false) == Status::Unaligned);
  assert(p.validateMmio(kMmioBase + 3u, 4u, true) == Status::Unaligned);
  assert(p.validateMmio(kMmioBase + 4u, 8u, false) == Status::Unaligned);
  assert(p.validateMmio(kMmioBase + 8u, 8u, true) == Status::Ok);
}

void testBoundariesAndOverflow()
{
  Policy p = makeBasePolicy();
  const uint64_t end = kMmioBase + kMmioSize;

  // Lower boundary: base-1, base
  assert(p.validateMmio(kMmioBase - 1u, 1u, false) == Status::OutOfRange);
  assert(p.validateMmio(kMmioBase - 4u, 4u, false) == Status::OutOfRange);
  assert(p.validateMmio(kMmioBase, 4u, false) == Status::Ok);

  // Upper boundary: last valid, straddling end, exactly at end, past end
  assert(p.validateMmio(end - 1u, 1u, false) == Status::Ok);
  assert(p.validateMmio(end, 1u, false) == Status::OutOfRange);
  assert(p.validateMmio(end - 4u, 4u, false) == Status::Ok);
  assert(p.validateMmio(end - 4u, 8u, false) == Status::Unaligned);
  assert(p.validateMmio(end - 8u, 8u, false) == Status::Ok);
  assert(p.validateMmio(end, 4u, false) == Status::OutOfRange);
  assert(p.validateMmio(end + 4u, 4u, false) == Status::OutOfRange);

  // Narrow boundary straddling for 2/4/8-byte aligned tail using small allow range
  Policy small;
  small.gateSources = kGateConfig;
  assert(small.addDeny(kDramBase, kDramSize, kFlagSystemDram, "memory"));
  assert(small.addAllow(0x2000ULL, 6ULL, kFlagNone, "odd-6b"));
  assert(small.validateMmio(0x2000ULL, 4u, false) == Status::Ok);
  assert(small.validateMmio(0x2004ULL, 4u, false) == Status::OutOfRange);  // [0x2004, 0x2008) straddles 0x2006
  assert(small.validateMmio(0x2004ULL, 2u, false) == Status::Ok);
  assert(small.validateMmio(0x2006ULL, 2u, false) == Status::OutOfRange);

  // Integer overflow checks: addr + len wraps around UINT64_MAX
  assert(!rangeFits64(UINT64_MAX, 1u));
  assert(rangeFits64(UINT64_MAX - 1u, 1u));
  assert(!rangeFits64(UINT64_MAX - 3u, 8u));
  assert(!rangeFits64(UINT64_MAX - 7u, 8u));
  assert(rangeFits64(UINT64_MAX - 8u, 8u));
  assert(!rangeFits64(0x1000ULL, UINT64_MAX));
  assert(rangesOverlap(UINT64_MAX - 3u, 8u, 0x1000ULL, 0x1000ULL));  // fail-closed on overflow

  assert(p.validateMmio(UINT64_MAX, 1u, false) == Status::Overflow);
  assert(p.validateMmio(UINT64_MAX - 1u, 2u, false) == Status::Overflow);
  assert(p.validateMmio(UINT64_MAX - 3u, 4u, false) == Status::Overflow);
  assert(p.validateMmio(UINT64_MAX - 7u, 8u, false) == Status::Overflow);
  assert(p.validateMmio(UINT64_MAX - 7u, 8u, true) == Status::Overflow);
  assert(p.validateMmio(UINT64_MAX - 2u, 4u, false) == Status::Unaligned);
  assert(p.validateMmio(UINT64_MAX - 14u, 8u, false) == Status::Unaligned);
  assert(p.validateMmio(UINT64_MAX - 14u, 4u, false) == Status::Unaligned);
  assert(p.validateMmio(0xfffffffffffffff0ULL, 8u, false) == Status::OutOfRange);
  assert(!p.addAllow(UINT64_MAX - 7u, 16u, kFlagNone, "wrap"));
  assert(p.validateMmio(UINT64_MAX, 1u, true) == Status::Overflow);
  // Aligned 8-byte address whose end wraps exactly to 0 (0xfffffffffffffff8 + 8 == 0):
  assert(p.validateMmio(0xfffffffffffffff8ULL, 8u, false) == Status::Overflow);
  assert(p.validateMmio(0xfffffffffffffffcULL, 4u, false) == Status::Overflow);
  assert(p.validateMmio(0xfffffffffffffffeULL, 2u, false) == Status::Overflow);
  // Wrapping addDeny poisons the policy (denyIncomplete -> fail-closed for all accesses).
  assert(!p.addDeny(UINT64_MAX - 3u, 16u, kFlagSystemDram, "wrap-deny"));
  assert(p.denyIncomplete);
  assert(p.validateMmio(kMmioBase, 4u, false) == Status::DramExcluded);
}

void testExactOverflowAndUint64Max()
{
  Policy p;
  p.gateSources = kGateBootArg;
  assert(p.addDeny(kDramBase, kDramSize, kFlagSystemDram, "memory"));
  assert(p.validateMmio(UINT64_MAX, 1u, false) == Status::Overflow);
  assert(p.validateMmio(0xfffffffffffffff8ULL, 8u, false) == Status::Overflow);
  assert(p.validateMmio(0xfffffffffffffff0ULL, 8u, false) == Status::OutOfRange);
  // RPMh overflow check
  assert(p.validateRpmhRead(UINT64_MAX, 1u, false) == Status::Overflow);
  assert(p.validateRpmhRead(0xfffffffffffffffcULL, 4u, false) == Status::Overflow);
}

void testDenyFailClosed()
{
  // Empty deny table MUST fail closed even if allow/rpmh/spmi are populated.
  Policy emptyDeny;
  emptyDeny.gateSources = kGateBootArg;
  assert(emptyDeny.addAllow(kMmioBase, kMmioSize, kFlagNone, "test-mmio"));
  assert(emptyDeny.addRpmh(kRscBase, kRscSize, kFlagRpmhTcs, "apps-rsc"));
  assert(emptyDeny.addSpmiWindow(kSpmiObsvBase, 0x8000ULL, kFlagSpmiObsv, "spmi-obsv"));
  emptyDeny.spmiReady = true;
  assert(!emptyDeny.isDenyReady());
  assert(emptyDeny.validateMmio(kMmioBase, 4u, false) == Status::DramExcluded);
  assert(emptyDeny.validateMmio(kMmioBase, 4u, true) == Status::DramExcluded);
  assert(emptyDeny.validateSpmiRead(0u, 0x10u, 0x04u, 1u) == Status::DramExcluded);
  assert(emptyDeny.validateRpmhRead(kRscBase, 4u, false) == Status::DramExcluded);

  // Truncated / incomplete deny table MUST fail closed.
  Policy inc = makeBasePolicy();
  assert(inc.isDenyReady());
  inc.denyIncomplete = true;
  assert(!inc.isDenyReady());
  assert(inc.validateMmio(kMmioBase, 4u, false) == Status::DramExcluded);
  assert(inc.validateSpmiRead(0u, 0x10u, 0x04u, 1u) == Status::DramExcluded);
  assert(inc.validateRpmhRead(kRscBase, 4u, false) == Status::DramExcluded);

  // Overflowing deny capacity automatically sets denyIncomplete.
  Policy full;
  full.gateSources = kGateBootArg;
  assert(full.addAllow(kMmioBase, kMmioSize, kFlagNone, "test-mmio"));
  for (uint32_t i = 0u; i < kMaxDenyRanges; ++i) {
    assert(full.addDeny(0x80000000ULL + uint64_t(i) * 0x10000ULL, 0x1000ULL, kFlagSystemDram, "seg"));
  }
  assert(full.isDenyReady());
  assert(!full.addDeny(0x90000000ULL, 0x1000ULL, kFlagSystemDram, "overflow-seg"));
  assert(full.denyIncomplete);
  assert(!full.isDenyReady());
  assert(full.validateMmio(kMmioBase, 4u, false) == Status::DramExcluded);

  // Invalid addDeny sets denyIncomplete immediately.
  Policy badAdd = makeBasePolicy();
  assert(!badAdd.addDeny(UINT64_MAX - 3u, 16u, kFlagSystemDram, "wrap"));
  assert(badAdd.denyIncomplete);
  assert(!badAdd.isDenyReady());
}

void testRegNamesLookup()
{
  // Real Qualcomm SPMI PMIC arbiter v7 ordering: core, chnls, obsrvr, intr, cnfg.
  const uint8_t v7Names[] = "core\0chnls\0obsrvr\0intr\0cnfg";
  const size_t v7Len = sizeof(v7Names);
  assert(findDtRegNameIndex(v7Names, v7Len, "core") == 0);
  assert(findDtRegNameIndex(v7Names, v7Len, "chnls") == 1);
  assert(findDtRegNameIndex(v7Names, v7Len, "obsrvr") == 2);
  assert(findDtRegNameIndex(v7Names, v7Len, "intr") == 3);
  assert(findDtRegNameIndex(v7Names, v7Len, "cnfg") == 4);
  assert(findDtRegNameIndex(v7Names, v7Len, "missing") == -1);

  const SpmiWindowIndices ok = resolveSpmiRegNames(v7Names, v7Len);
  assert(ok.ok && ok.core == 0 && ok.obsv == 2 && ok.cnfg == 4);

  // Reordered: core, chnls, intr, cnfg, obsrvr (proves index 2 is NOT assumed to be obsrvr!).
  const uint8_t reordered[] = "core\0chnls\0intr\0cnfg\0obsrvr";
  const SpmiWindowIndices ro = resolveSpmiRegNames(reordered, sizeof(reordered));
  assert(ro.ok && ro.core == 0 && ro.cnfg == 3 && ro.obsv == 4);

  // Missing obsrvr
  const uint8_t missingObs[] = "core\0chnls\0intr\0cnfg";
  assert(!resolveSpmiRegNames(missingObs, sizeof(missingObs)).ok);

  // Ambiguous duplicate name
  const uint8_t dupNames[] = "core\0obsrvr\0obsrvr\0cnfg";
  assert(findDtRegNameIndex(dupNames, sizeof(dupNames), "obsrvr") == -2);
  assert(!resolveSpmiRegNames(dupNames, sizeof(dupNames)).ok);
}

void testBusRangesTranslation()
{
  DtRangeMap maps[4] = {};
  size_t count = 0u;

  // Empty `ranges` property -> identity mapping
  assert(parseBigEndianBusRanges(nullptr, 0u, 2u, 2u, 2u, maps, 4u, &count) == BusMapKind::Identity);
  uint64_t out = 0u;
  assert(translateBusRangeOnce(0x0c400000ULL, 0x3000ULL, BusMapKind::Identity, nullptr, 0u, &out));
  assert(out == 0x0c400000ULL);

  // Missing `ranges` -> fail-closed
  assert(!translateBusRangeOnce(0x0c400000ULL, 0x3000ULL, BusMapKind::Missing, nullptr, 0u, &out));

  // Non-identity 1-cell child -> 2-cell parent, 1-cell size:
  // child 0x00100000 -> parent 0x00000000_1c400000, len 0x00100000
  const uint8_t table[] = {
      0x00, 0x10, 0x00, 0x00,                         // child base (1 cell)
      0x00, 0x00, 0x00, 0x00, 0x1c, 0x40, 0x00, 0x00, // parent base (2 cells)
      0x00, 0x10, 0x00, 0x00,                         // length (1 cell)
  };
  assert(parseBigEndianBusRanges(table, sizeof(table), 1u, 2u, 1u, maps, 4u, &count) == BusMapKind::Table);
  assert(count == 1u);
  assert(translateBusRangeOnce(0x00102000ULL, 0x1000ULL, BusMapKind::Table, maps, count, &out));
  assert(out == 0x1c402000ULL);
  // Out of mapped window / straddling end -> rejected
  assert(!translateBusRangeOnce(0x000ff000ULL, 0x1000ULL, BusMapKind::Table, maps, count, &out));
  assert(!translateBusRangeOnce(0x001ff800ULL, 0x1000ULL, BusMapKind::Table, maps, count, &out));

  // Malformed length (not multiple of tuple size) -> Invalid
  assert(parseBigEndianBusRanges(table, sizeof(table) - 4u, 1u, 2u, 1u, maps, 4u, &count) == BusMapKind::Invalid);

  // Overflowing parent translation -> Invalid
  const uint8_t wrapTable[] = {
      0x00, 0x00, 0x00, 0x00,
      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xf0,
      0x00, 0x00, 0x00, 0x20,
  };
  assert(parseBigEndianBusRanges(wrapTable, sizeof(wrapTable), 1u, 2u, 1u, maps, 4u, &count) == BusMapKind::Invalid);
}

void testDramExclusionAndReadOnly()
{
  Policy p = makeBasePolicy();
  // Explicitly add an allow range that overlaps DRAM and reserved memory.
  // Deny table MUST ALWAYS win (fail-closed).
  assert(p.addAllow(kDramBase, 0x10000ULL, kFlagNone, "evil-dram-allow"));
  assert(p.addAllow(kDramBase - 0x1000ULL, 0x2000ULL, kFlagNone, "straddle-dram"));
  assert(p.addAllow(kCmdDbBase, kCmdDbSize, kFlagNone, "evil-cmddb-allow"));

  // Inside DRAM
  assert(p.validateMmio(kDramBase, 4u, false) == Status::DramExcluded);
  assert(p.validateMmio(kDramBase, 4u, true) == Status::DramExcluded);
  assert(p.validateMmio(kDramBase + 0x1000ULL, 8u, true) == Status::DramExcluded);

  // Just before DRAM (inside straddle range, outside DRAM)
  assert(p.validateMmio(kDramBase - 4u, 4u, false) == Status::Ok);
  // Straddling into DRAM: 8-byte read at kDramBase - 4 is unaligned; test 4-byte boundary via 2/4/8
  assert(p.validateMmio(kDramBase - 1u, 1u, false) == Status::Ok);
  assert(p.validateMmio(kDramBase, 1u, false) == Status::DramExcluded);

  // Reserved-memory cmd-db MUST be excluded from general MMIO R/W
  assert(p.validateMmio(kCmdDbBase, 4u, false) == Status::DramExcluded);
  assert(p.validateMmio(kCmdDbBase, 4u, true) == Status::DramExcluded);

  // Read-only MMIO allow range
  assert(p.validateMmio(0x01000000ULL, 4u, false) == Status::Ok);
  assert(p.validateMmio(0x01000000ULL, 4u, true) == Status::ReadOnly);

  // Partial overlap check
  assert(rangesOverlap(0x1000ULL, 0x1000ULL, 0x1ff0ULL, 0x1000ULL));
  assert(!rangesOverlap(0x1000ULL, 0x1000ULL, 0x2000ULL, 0x1000ULL));
  assert(!rangesOverlap(0x1000ULL, 0x1000ULL, 0x0000ULL, 0x1000ULL));
  assert(!rangesOverlap(0x1000ULL, 0u, 0x1000ULL, 0x1000ULL));
}

void testSpmiValidation()
{
  Policy p = makeBasePolicy();
  // Valid observer reads
  assert(p.validateSpmiRead(0u, 0x00u, 0x00u, 1u) == Status::Ok);
  assert(p.validateSpmiRead(15u, 0xffu, 0xf8u, 8u) == Status::Ok);
  assert(p.validateSpmiRead(3u, 0x1bu, 0xffu, 1u) == Status::Ok);

  // Invalid SID / peripheral / byte count
  assert(p.validateSpmiRead(16u, 0x00u, 0x00u, 1u) == Status::InvalidArg);
  assert(p.validateSpmiRead(0u, 0x100u, 0x00u, 1u) == Status::InvalidArg);
  assert(p.validateSpmiRead(0u, 0x00u, 0x00u, 0u) == Status::InvalidArg);
  assert(p.validateSpmiRead(0u, 0x00u, 0x00u, 9u) == Status::InvalidArg);

  // Register offset + byteCount overflow past 0x100
  assert(p.validateSpmiRead(0u, 0x00u, 0xf9u, 8u) == Status::OutOfRange);
  assert(p.validateSpmiRead(0u, 0x00u, 0x100u, 1u) == Status::OutOfRange);
  assert(p.validateSpmiRead(0u, 0x00u, 0xffu, 2u) == Status::OutOfRange);

  // Unavailable SPMI
  Policy noSpmi = makeBasePolicy();
  noSpmi.spmiReady = false;
  assert(noSpmi.validateSpmiRead(0u, 0x00u, 0x00u, 1u) == Status::NotSupported);

  // SPMI window overlapping DRAM must be rejected
  Policy badSpmi = makeBasePolicy();
  badSpmi.spmiCount = 0u;
  assert(badSpmi.addSpmiWindow(kDramBase, 0x1000ULL, kFlagSpmiObsv, "bad-spmi"));
  badSpmi.spmiReady = true;
  assert(badSpmi.validateSpmiRead(0u, 0x00u, 0x00u, 1u) == Status::DramExcluded);
}

void testRpmhValidation()
{
  Policy p = makeBasePolicy();
  // TCS read-only 32-bit aligned
  assert(p.validateRpmhRead(kRscBase, 4u, false) == Status::Ok);
  assert(p.validateRpmhRead(kRscBase + kRscSize - 4u, 4u, false) == Status::Ok);
  assert(p.validateRpmhRead(kRscBase, 1u, false) == Status::BadWidth);
  assert(p.validateRpmhRead(kRscBase, 2u, false) == Status::BadWidth);
  assert(p.validateRpmhRead(kRscBase, 8u, false) == Status::BadWidth);
  assert(p.validateRpmhRead(kRscBase + 2u, 4u, false) == Status::Unaligned);
  assert(p.validateRpmhRead(kRscBase, 4u, true) == Status::ReadOnly);
  assert(p.validateRpmhRead(kRscBase - 4u, 4u, false) == Status::OutOfRange);
  assert(p.validateRpmhRead(kRscBase + kRscSize, 4u, false) == Status::OutOfRange);

  // Dedicated AOP cmd-db region is readable via RPMh read only (1/2/4/8-byte aligned)
  assert(p.validateRpmhRead(kCmdDbBase, 4u, false) == Status::Ok);
  assert(p.validateRpmhRead(kCmdDbBase, 1u, false) == Status::Ok);
  assert(p.validateRpmhRead(kCmdDbBase, 8u, false) == Status::Ok);
  assert(p.validateRpmhRead(kCmdDbBase + kCmdDbSize - 4u, 4u, false) == Status::Ok);
  assert(p.validateRpmhRead(kCmdDbBase + kCmdDbSize, 4u, false) == Status::DramExcluded);
  assert(p.validateRpmhRead(kCmdDbBase, 4u, true) == Status::ReadOnly);

  // General DRAM outside cmd-db is strictly rejected
  assert(p.validateRpmhRead(kDramBase, 4u, false) == Status::DramExcluded);

  // TCS range overlapping DRAM must fail closed
  Policy badRpmh;
  badRpmh.gateSources = kGateBootArg;
  assert(badRpmh.addDeny(kRscBase, 0x100ULL, kFlagSystemDram, "conflict"));
  assert(badRpmh.addRpmh(kRscBase, kRscSize, kFlagRpmhTcs, "apps-rsc"));
  assert(badRpmh.validateRpmhRead(kRscBase, 4u, false) == Status::DramExcluded);
  assert(badRpmh.validateRpmhRead(kRscBase + 0x100ULL, 4u, false) == Status::Ok);
}

void testDtRegParsingAndAuditFormat()
{
  // Big-endian 2-cell addr, 2-cell size: two entries
  const uint8_t reg22[] = {
      0x00, 0x00, 0x00, 0x00, 0x0c, 0x40, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x30, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x0c, 0x42, 0xd0, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
  };
  Range out[4];
  assert(parseBigEndianRegCells(reg22, sizeof(reg22), 2u, 2u, out, 4u, "spmi") == 2u);
  assert(out[0].base == 0x0c400000ULL && out[0].size == 0x3000ULL);
  assert(out[1].base == 0x0c42d000ULL && out[1].size == 0x1000ULL);
  assert(strcmp(out[0].name, "spmi") == 0);

  // Big-endian 1-cell addr, 1-cell size
  const uint8_t reg11[] = {0x17, 0xa2, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00};
  assert(parseBigEndianRegCells(reg11, sizeof(reg11), 1u, 1u, out, 4u, "rsc") == 1u);
  assert(out[0].base == 0x17a20000ULL && out[0].size == 0x10000ULL);

  // Zero-size and wrapping entries are skipped
  const uint8_t badReg[] = {
      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xf0,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20,
      0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  };
  bool truncated = false;
  assert(parseBigEndianRegCells(badReg, sizeof(badReg), 2u, 2u, out, 4u, "bad", &truncated) == 0u);
  assert(!truncated);
  // Buffer too small triggers truncated=true
  assert(parseBigEndianRegCells(reg22, sizeof(reg22), 2u, 2u, out, 1u, "spmi", &truncated) == 1u);
  assert(truncated);
  // Malformed trailing bytes trigger truncated=true
  assert(parseBigEndianRegCells(reg22, sizeof(reg22) - 4u, 2u, 2u, out, 4u, "spmi", &truncated) == 1u);
  assert(truncated);

  // Audit formatting
  AuditEntry e{};
  e.op = "mmio-write";
  e.pid = 42u;
  e.uid = 0u;
  e.addr = kMmioBase + 0x10u;
  e.width = 4u;
  e.value = 0xdeadbeefULL;
  e.status = static_cast<int32_t>(Status::Ok);
  char buf[256] = {};
  const int n = formatAuditLog(e, buf, sizeof(buf));
  assert(n > 0 && size_t(n) < sizeof(buf));
  assert(strstr(buf, "AUDIT op=mmio-write") != nullptr);
  assert(strstr(buf, "pid=42") != nullptr);
  assert(strstr(buf, "uid=0") != nullptr);
  assert(strstr(buf, "addr=0x000000000c400010") != nullptr);
  assert(strstr(buf, "width=4") != nullptr);
  assert(strstr(buf, "value=0x00000000deadbeef") != nullptr);
  assert(strstr(buf, "status=ok(0)") != nullptr);
}

void testSm8635LlccReadOnly()
{
  Policy p;
  p.gateSources = kGateBootArg;
  // Empty deny table must fail closed and refuse to register LLCC windows.
  assert(p.registerReadOnlyLlccRanges() == 0u);
  assert(p.validateMmio(0x25034000ULL, 4u, false) == Status::DramExcluded);
  assert(p.validateMmio(0x25821060ULL, 4u, true) == Status::DramExcluded);

  assert(p.addDeny(kDramBase, kDramSize, kFlagSystemDram, "memory"));
  assert(p.addDeny(0xff800000ULL, 0x00380000ULL, kFlagReservedMem, "llcc-lpi"));
  assert(p.registerReadOnlyLlccRanges() == 2u);
  // Idempotent registration
  assert(p.registerReadOnlyLlccRanges() == 0u);

  // Target SM8635 LLCC registers MUST be ALLOWED for read.
  const uint64_t requiredReadAddrs[] = {
      0x25034000ULL,  // bank0 COMMON_HW_INFO
      0x2503400cULL,  // bank0 COMMON_STATUS0
      0x2580c004ULL,  // broadcast SCID 12 (ISLAND1) TRP_STATUS
      0x25821060ULL,  // broadcast SCID 12 TRP_ATTR0 (res_ways)
      0x25821064ULL,  // broadcast SCID 12 TRP_ATTR1 (cfg)
      0x25821130ULL,  // broadcast SCID 12 TRP_ATTR2 (bonus_ways)
      0x25801004ULL,  // broadcast SCID 1 (CPUSS) TRP_STATUS
      0x25809004ULL,  // broadcast SCID 9 (GPU) TRP_STATUS
      0x2580b004ULL,  // broadcast SCID 11 (GPUHTW) TRP_STATUS
      0x25821f00ULL,  // broadcast DIS_CAP
      0x25821f20ULL,  // broadcast WR_SCID_EN
      0x25821f2cULL,  // broadcast WR_SCID_CACHE_EN
  };
  for (uint64_t addr : requiredReadAddrs) {
    assert(p.validateMmio(addr, 4u, false) == Status::Ok);
    assert(p.validateMmio(addr, 4u, true) == Status::ReadOnly);
    assert(p.validateMmio(addr, 1u, true) == Status::ReadOnly);
    assert(p.validateMmio(addr, 2u, true) == Status::ReadOnly);
    if ((addr & 7u) == 0u) {
      assert(p.validateMmio(addr, 8u, false) == Status::Ok);
      assert(p.validateMmio(addr, 8u, true) == Status::ReadOnly);
    }
  }

  // Exact window boundaries
  assert(p.validateMmio(0x25033ffcULL, 4u, false) == Status::OutOfRange);
  assert(p.validateMmio(0x25035000ULL, 4u, false) == Status::OutOfRange);
  assert(p.validateMmio(0x257ffffcULL, 4u, false) == Status::OutOfRange);
  assert(p.validateMmio(0x25822000ULL, 4u, false) == Status::OutOfRange);
  assert(p.validateMmio(0x25034ffcULL, 4u, false) == Status::Ok);
  assert(p.validateMmio(0x25034ffcULL, 4u, true) == Status::ReadOnly);
  assert(p.validateMmio(0x25821ffcULL, 4u, false) == Status::Ok);
  assert(p.validateMmio(0x25821ffcULL, 4u, true) == Status::ReadOnly);

  // Defense-in-depth: even adding an overlapping RW allow entry MUST remain read-only.
  assert(p.addAllow(0x25034000ULL, 0x1000ULL, kFlagNone, "evil-llcc-rw"));
  assert(p.addAllow(0x25000000ULL, 0x00900000ULL, kFlagNone, "cache-controller@25000000"));
  for (uint32_t i = 0u; i < p.allowCount; ++i) {
    RangeOut ro{};
    assert(p.getRange(kRangeAllowMmio, i, &ro));
    assert((ro.flags & kFlagReadOnly) != 0u);
  }
  for (uint64_t addr : requiredReadAddrs) {
    assert(p.validateMmio(addr, 4u, true) == Status::ReadOnly);
  }
  // Even an unallowed write to an LLCC address on a bare policy is rejected as ReadOnly.
  Policy bare;
  bare.gateSources = kGateBootArg;
  assert(bare.addDeny(kDramBase, kDramSize, kFlagSystemDram, "memory"));
  assert(bare.validateMmio(0x25034000ULL, 4u, true) == Status::ReadOnly);
  assert(bare.validateMmio(0x25821060ULL, 4u, true) == Status::ReadOnly);
  assert(bare.validateMmio(0x25034000ULL, 4u, false) == Status::OutOfRange);

  // DRAM and llcc-lpi@ff800000 reserved-memory MUST remain REJECTED for both read and write.
  assert(p.addAllow(0xff800000ULL, 0x00380000ULL, kFlagNone, "evil-llcc-lpi-allow"));
  assert(p.validateMmio(0xff800000ULL, 4u, false) == Status::DramExcluded);
  assert(p.validateMmio(0xff800000ULL, 4u, true) == Status::DramExcluded);
  assert(p.validateMmio(0xffb7fffcULL, 4u, false) == Status::DramExcluded);
  assert(p.validateMmio(0xffb7fffcULL, 4u, true) == Status::DramExcluded);
  assert(p.validateMmio(kDramBase, 4u, false) == Status::DramExcluded);
  assert(p.validateMmio(kDramBase, 4u, true) == Status::DramExcluded);
}

void testSm8635PmAndDpuReadOnlyAudit()
{
  // Empty deny table must fail closed and refuse to register audit windows.
  Policy empty;
  empty.gateSources = kGateBootArg;
  assert(empty.registerReadOnlyAuditRanges() == 0u);
  assert(empty.validateMmio(kSm8635AossQmpBase, 4u, false) == Status::DramExcluded);
  assert(empty.validateMmio(kSm8635DpuVig0Base + 0x38u, 4u, true) == Status::DramExcluded);
  assert(empty.validateRpmhRead(kSm8635AppsRscDrv2Base, 4u, false) == Status::DramExcluded);

  Policy p;
  p.gateSources = kGateBootArg;
  assert(p.addDeny(kDramBase, kDramSize, kFlagSystemDram, "memory"));
  assert(p.addDeny(0x81d00000ULL, 0x00200000ULL, kFlagReservedMem, "smem"));
  assert(p.addDeny(kCmdDbBase, kCmdDbSize, kFlagReservedMem, "aop-cmd-db"));
  assert(p.addDeny(0xff800000ULL, 0x00380000ULL, kFlagReservedMem, "llcc-lpi"));

  assert(p.registerReadOnlyLlccRanges() == 2u);
  assert(p.registerReadOnlyAuditRanges() == 26u);  // 7 PM + 10 DPU + 4 s2idle RO2 + 4 UFS RO + 1 RPMh DRV-2
  assert(p.registerReadOnlyAuditRanges() == 0u);   // idempotent
  assert(p.allowCount == 27u);
  assert(p.rpmhCount == 1u);

  // Every allow entry must carry kFlagReadOnly.
  for (uint32_t i = 0u; i < p.allowCount; ++i) {
    RangeOut ro{};
    assert(p.getRange(kRangeAllowMmio, i, &ro));
    assert((ro.flags & kFlagReadOnly) != 0u);
  }

  // Every SM8635 PM MMIO audit window: read allowed, write ALWAYS ReadOnly.
  for (const auto &r : kSm8635PmReadOnlyRanges) {
    assert(p.validateMmio(r.base, 4u, false) == Status::Ok);
    assert(p.validateMmio(r.base + r.size - 4u, 4u, false) == Status::Ok);
    assert(p.validateMmio(r.base, 4u, true) == Status::ReadOnly);
    assert(p.validateMmio(r.base + r.size - 4u, 4u, true) == Status::ReadOnly);
    if (r.base != kSm8635TlmmWakeGpio99Base) {  // GPIO99 is immediately adjacent to GPIO100.
      assert(p.validateMmio(r.base + r.size, 4u, false) == Status::OutOfRange);
    } else {
      assert(p.validateMmio(r.base + r.size, 4u, false) == Status::Ok);
      assert(p.validateMmio(r.base + r.size, 4u, true) == Status::ReadOnly);
    }
    // Reserved SM8635 TLMM GPIOs (8..11, 56..60) must never overlap PM windows.
    assert(!rangesOverlap(r.base, r.size, kSm8635TlmmBase + 8ULL * kSm8635TlmmPinSize, 4ULL * kSm8635TlmmPinSize));
    assert(!rangesOverlap(r.base, r.size, kSm8635TlmmBase + 56ULL * kSm8635TlmmPinSize, 5ULL * kSm8635TlmmPinSize));
  }
  // Explicitly verify reserved TLMM pins are rejected.
  assert(p.validateMmio(kSm8635TlmmBase + 8ULL * kSm8635TlmmPinSize, 4u, false) == Status::OutOfRange);
  assert(p.validateMmio(kSm8635TlmmBase + 56ULL * kSm8635TlmmPinSize, 4u, false) == Status::OutOfRange);

  // RPMh apps_rsc DRV-2: 32-bit read-only via kSelRpmhRead, write always ReadOnly in both paths.
  assert(p.validateRpmhRead(kSm8635AppsRscDrv2Base, 4u, false) == Status::Ok);
  assert(p.validateRpmhRead(kSm8635AppsRscDrv2Base + 0xd00u, 4u, false) == Status::Ok);
  assert(p.validateRpmhRead(kSm8635AppsRscDrv2Base, 8u, false) == Status::BadWidth);
  assert(p.validateRpmhRead(kSm8635AppsRscDrv2Base, 4u, true) == Status::ReadOnly);
  assert(p.validateMmio(kSm8635AppsRscDrv2Base, 4u, true) == Status::ReadOnly);
  assert(p.validateMmio(kSm8635AppsRscDrv2Base, 4u, false) == Status::OutOfRange);

  // Every DPU 10.x cursor / pipe audit window: read allowed, write ALWAYS ReadOnly.
  for (const auto &r : kSm8635DpuReadOnlyRanges) {
    assert(p.validateMmio(r.base, 4u, false) == Status::Ok);
    assert(p.validateMmio(r.base + r.size - 4u, 4u, false) == Status::Ok);
    assert(p.validateMmio(r.base, 4u, true) == Status::ReadOnly);
    assert(p.validateMmio(r.base + r.size - 4u, 4u, true) == Status::ReadOnly);
  }
  // Exact DpuCursor.h / DpuHw.h target registers across VIG0, DMA0, LM0/1, CTL0.
  const uint64_t dpuCursorAddrs[] = {
      0x0ae00000ULL,  // MDSS HW_VERSION
      0x0ae01360ULL,  // DPU TOP danger
      0x0ae05038ULL,  // VIG0 OP_MODE / PE_OVERRIDE
      0x0ae05060ULL,  // VIG0 danger_lut
      0x0ae05064ULL,  // VIG0 safe_lut
      0x0ae05074ULL,  // VIG0 creq0
      0x0ae05078ULL,  // VIG0 creq1
      0x0ae05134ULL,  // VIG0 cdp_cntl
      0x0ae05100ULL,  // VIG0 SW_PIX_EXT c0
      0x0ae05110ULL,  // VIG0 SW_PIX_EXT c1c2
      0x0ae05120ULL,  // VIG0 SW_PIX_EXT c3
      0x0ae25038ULL,  // DMA0 OP_MODE
      0x0ae25060ULL,  // DMA0 QoS danger_lut
      0x0ae25100ULL,  // DMA0 SW_PIX_EXT c0
      0x0ae25110ULL,  // DMA0 SW_PIX_EXT c1c2
      0x0ae25120ULL,  // DMA0 SW_PIX_EXT c3
      0x0ae16000ULL,  // CTL0 LAYER0
      0x0ae16040ULL,  // CTL0 LAYER_EXT
      0x0ae16070ULL,  // CTL0 LAYER_EXT2
      0x0ae160b8ULL,  // CTL0 LAYER_EXT4
      0x0ae160fcULL,  // CTL0 FETCH_ACTIVE
      0x0ae45020ULL,  // LM0 stage 0 BLEND_OP
      0x0ae45024ULL,  // LM0 stage 0 CONST_ALPHA
      0x0ae46110ULL,  // LM1 stage 10 BLEND_OP
      0x0ae46114ULL,  // LM1 stage 10 CONST_ALPHA
  };
  for (uint64_t addr : dpuCursorAddrs) {
    assert(p.validateMmio(addr, 4u, false) == Status::Ok);
    assert(p.validateMmio(addr, 4u, true) == Status::ReadOnly);
  }

  // Defense-in-depth: writes rejected as ReadOnly BEFORE allow-list lookup on bare policy.
  Policy bare;
  bare.gateSources = kGateBootArg;
  assert(bare.addDeny(kDramBase, kDramSize, kFlagSystemDram, "memory"));
  assert(bare.validateMmio(kSm8635AossQmpBase, 4u, true) == Status::ReadOnly);
  assert(bare.validateMmio(kSm8635IpccBase, 4u, true) == Status::ReadOnly);
  assert(bare.validateMmio(kSm8635TlmmWakeGpio97Base, 4u, true) == Status::ReadOnly);
  assert(bare.validateMmio(kSm8635AppsRscDrv2Base, 4u, true) == Status::ReadOnly);
  assert(bare.validateMmio(kSm8635DpuVig0Base + 0x38u, 4u, true) == Status::ReadOnly);
  assert(bare.validateMmio(kSm8635DpuLmBase + 0x20u, 4u, true) == Status::ReadOnly);
  assert(bare.validateMmio(kSm8635DpuVig0Base + 0x38u, 4u, false) == Status::OutOfRange);

  // Even adding an overlapping RW allow entry MUST remain read-only.
  assert(bare.addAllow(kSm8635DpuVig0Base, 0x1000ULL, kFlagNone, "evil-dpu-rw"));
  assert(bare.addAllow(kSm8635AossQmpBase, 0x400ULL, kFlagNone, "evil-aoss-rw"));
  assert(bare.validateMmio(kSm8635DpuVig0Base, 4u, true) == Status::ReadOnly);
  assert(bare.validateMmio(kSm8635AossQmpBase, 4u, true) == Status::ReadOnly);

  // SMEM@0x81d00000 and cmd-db@0x81c60000 sit in DRAM carveout: ALWAYS DramExcluded via MMIO.
  assert(p.addAllow(0x81d00000ULL, 0x00200000ULL, kFlagNone, "evil-smem-allow"));
  assert(p.validateMmio(0x81d00000ULL, 4u, false) == Status::DramExcluded);
  assert(p.validateMmio(0x81d00000ULL, 4u, true) == Status::DramExcluded);
  assert(p.validateMmio(0x81effffcULL, 4u, false) == Status::DramExcluded);
  assert(p.validateMmio(kCmdDbBase, 4u, false) == Status::DramExcluded);
  assert(p.validateMmio(kCmdDbBase, 4u, true) == Status::DramExcluded);

  // Unverified provisional PDC base is NOT exposed.
  assert(p.validateMmio(0x0b220000ULL, 4u, false) == Status::OutOfRange);
}

void testSm8635S2idleRo2Audit()
{
  // Fail-closed: empty deny table refuses registration and denies every read/write.
  Policy empty;
  empty.gateSources = kGateBootArg;
  assert(empty.registerReadOnlyAuditRanges() == 0u);
  for (const auto &r : kSm8635S2idleReadOnlyRanges) {
    assert(empty.validateMmio(r.base, 4u, false) == Status::DramExcluded);
    assert(empty.validateMmio(r.base, 4u, true) == Status::DramExcluded);
  }

  Policy p;
  p.gateSources = kGateBootArg;
  assert(p.addDeny(kDramBase, kDramSize, kFlagSystemDram, "memory"));
  assert(p.addDeny(0x81d00000ULL, 0x00200000ULL, kFlagReservedMem, "smem"));
  assert(p.addDeny(kCmdDbBase, kCmdDbSize, kFlagReservedMem, "aop-cmd-db"));
  assert(p.addDeny(0xff800000ULL, 0x00380000ULL, kFlagReservedMem, "llcc-lpi"));

  assert(p.registerReadOnlyAuditRanges() == 26u);
  assert(p.registerReadOnlyAuditRanges() == 0u);  // idempotent

  // Every allow entry for the 3 new windows must exist and carry kFlagReadOnly.
  for (const auto &r : kSm8635S2idleReadOnlyRanges) {
    const Range *matched = nullptr;
    assert(p.validateMmio(r.base, 4u, false, &matched) == Status::Ok);
    assert(matched != nullptr && (matched->flags & kFlagReadOnly) != 0u);
    assert(matched->base == r.base && matched->size == r.size);
    assert(p.validateMmio(r.base + r.size - 4u, 4u, false) == Status::Ok);

    // Out-of-bounds immediately before and after each window.
    assert(p.validateMmio(r.base - 4u, 4u, false) == Status::OutOfRange);
    assert(p.validateMmio(r.base + r.size, 4u, false) == Status::OutOfRange);
    // Straddling upper boundary (8-byte read starting at last 4 bytes).
    if (((r.base + r.size - 4u) & 7u) == 0u) {
      assert(p.validateMmio(r.base + r.size - 4u, 8u, false) == Status::OutOfRange);
    }

    // Write rejection at start and end of each window.
    assert(p.validateMmio(r.base, 4u, true) == Status::ReadOnly);
    assert(p.validateMmio(r.base + r.size - 4u, 4u, true) == Status::ReadOnly);
  }

  // Exact target audit addresses across all 3 windows.
  const uint64_t ro2Targets[] = {
      0x0c3f0000ULL,  // rpmh-stats-sram start
      0x0c3f03fcULL,  // rpmh-stats-sram last u32
      0x60000728ULL,  // PCIe0 DBI PORT_DEBUG0 (LTSSM)
      0x6000072cULL,  // PCIe0 DBI PORT_DEBUG1 (link up bit 4)
      0x60000f20ULL,  // PCIe0 ELBI+0x00
      0x60000f24ULL,  // PCIe0 ELBI+0x04 candidate SYS_CTRL / PME_Turn_Off
      0x60000fc4ULL,  // PCIe0 ELBI end (0xf20 + 0xa8 - 4)
      0x01c00024ULL,  // PCIe0 PARF PM_STTS
      0x01c001b0ULL,  // PCIe0 PARF LTSSM [5:0]
      0x01c00230ULL,  // PCIe0 PARF STATUS
      0x0af20000ULL,  // disp-rsc-drv0 base
      0x0af21c00ULL,  // disp-rsc-drv0 tcs-offset 0x1c00
      0x0af23ffcULL,  // disp-rsc-drv0 last u32
  };
  for (uint64_t addr : ro2Targets) {
    assert(p.validateMmio(addr, 4u, false) == Status::Ok);
    assert(p.validateMmio(addr, 4u, true) == Status::ReadOnly);
  }

  // Negative write rejection BEFORE allow-list lookup on a bare policy (empty allow[]).
  Policy bare;
  bare.gateSources = kGateBootArg;
  assert(bare.addDeny(kDramBase, kDramSize, kFlagSystemDram, "memory"));
  for (uint64_t addr : ro2Targets) {
    assert(bare.validateMmio(addr, 4u, true) == Status::ReadOnly);
    assert(bare.validateMmio(addr, 4u, false) == Status::OutOfRange);
  }
  // Even if an overlapping RW allow entry is force-added, kFlagReadOnly and static check win.
  assert(bare.addAllow(kSm8635RpmhStatsSramBase, kSm8635RpmhStatsSramSize, kFlagNone, "evil-rpmh-stats-rw"));
  assert(bare.addAllow(kSm8635Pcie0ElbiBase, kSm8635Pcie0ElbiSize, kFlagNone, "evil-pcie0-elbi-rw"));
  assert(bare.addAllow(kSm8635Pcie0ParfBase, kSm8635Pcie0ParfSize, kFlagNone, "evil-pcie0-parf-rw"));
  assert(bare.addAllow(kSm8635DispRscDrv0Base, kSm8635DispRscDrv0Size, kFlagNone, "evil-disp-rsc-rw"));
  for (const auto &r : kSm8635S2idleReadOnlyRanges) {
    assert(bare.validateMmio(r.base, 4u, true) == Status::ReadOnly);
  }
  assert(isReadOnlyAuditName("rpmh-stats-sram"));
  assert(isReadOnlyAuditName("pcie0-elbi"));
  assert(isReadOnlyAuditName("pcie0-parf"));
  assert(isReadOnlyAuditName("disp-rsc-drv0"));

  // Overflow-safe rangesOverlap check: wrapping intervals fail closed.
  assert(rangesOverlap(UINT64_MAX - 3u, 8u, kSm8635Pcie0ElbiBase, kSm8635Pcie0ElbiSize));
  assert(overlapsStaticReadOnly(UINT64_MAX - 3u, 8u));
  assert(p.validateMmio(0xfffffffffffffff8ULL, 8u, false) == Status::Overflow);
  assert(p.validateMmio(0xfffffffffffffff8ULL, 8u, true) == Status::Overflow);

  // DRAM exclusion always wins even over the 3 new static RO windows.
  Policy denyWins;
  denyWins.gateSources = kGateBootArg;
  assert(denyWins.addDeny(kDramBase, kDramSize, kFlagSystemDram, "memory"));
  assert(denyWins.addDeny(kSm8635Pcie0ElbiBase, kSm8635Pcie0ElbiSize, kFlagReservedMem, "test-deny-elbi"));
  assert(denyWins.registerReadOnlyAuditRanges() == 25u);  // pcie0-elbi skipped because denied
  assert(denyWins.validateMmio(0x60000f24ULL, 4u, false) == Status::DramExcluded);
  assert(denyWins.validateMmio(0x60000f24ULL, 4u, true) == Status::DramExcluded);
  // Existing DRAM carveouts remain excluded.
  assert(p.validateMmio(0x80000000ULL, 4u, false) == Status::DramExcluded);
  assert(p.validateMmio(0x81d00000ULL, 4u, false) == Status::DramExcluded);
  assert(p.validateMmio(0xff800000ULL, 4u, false) == Status::DramExcluded);
}

void testSm8635UfsReadOnlyAudit()
{
  // Fail-closed: empty deny table refuses registration and denies every read/write.
  Policy empty;
  empty.gateSources = kGateBootArg;
  assert(empty.registerReadOnlyAuditRanges() == 0u);
  for (const auto &r : kSm8635UfsReadOnlyRanges) {
    assert(empty.validateMmio(r.base, 4u, false) == Status::DramExcluded);
    assert(empty.validateMmio(r.base, 4u, true) == Status::DramExcluded);
  }

  Policy p;
  p.gateSources = kGateBootArg;
  assert(p.addDeny(kDramBase, kDramSize, kFlagSystemDram, "memory"));
  assert(p.registerReadOnlyAuditRanges() == 26u);
  assert(p.registerReadOnlyAuditRanges() == 0u);  // idempotent

  // Every allow entry for the 4 UFS RO windows must exist and carry kFlagReadOnly.
  for (const auto &r : kSm8635UfsReadOnlyRanges) {
    assert(isReadOnlyAuditName(r.name));
    const Range *matched = nullptr;
    assert(p.validateMmio(r.base, 4u, false, &matched) == Status::Ok);
    assert(matched != nullptr && (matched->flags & kFlagReadOnly) != 0u);
    assert(matched->base == r.base && matched->size == r.size);
    assert(p.validateMmio(r.base + r.size / 2u, 4u, false) == Status::Ok);
    assert(p.validateMmio(r.base + r.size - 4u, 4u, false) == Status::Ok);

    // 4-byte reads immediately outside bounds must be rejected.
    assert(p.validateMmio(r.base - 4u, 4u, false) == Status::OutOfRange);
    assert(p.validateMmio(r.base + r.size, 4u, false) == Status::OutOfRange);

    // Writes inside bounds must be rejected as ReadOnly for all valid widths.
    assert(p.validateMmio(r.base, 4u, true) == Status::ReadOnly);
    assert(p.validateMmio(r.base + r.size / 2u, 4u, true) == Status::ReadOnly);
    assert(p.validateMmio(r.base + r.size - 4u, 4u, true) == Status::ReadOnly);
    assert(p.validateMmio(r.base, 1u, true) == Status::ReadOnly);
    assert(p.validateMmio(r.base, 2u, true) == Status::ReadOnly);
    assert(p.validateMmio(r.base, 8u, true) == Status::ReadOnly);

    // Partial overlaps at lower and upper edges must be flagged by overlapsStaticReadOnly().
    assert(overlapsStaticReadOnly(r.base - 4u, 8u));
    assert(overlapsStaticReadOnly(r.base + r.size - 4u, 8u));
    assert(!overlapsStaticReadOnly(r.base - 4u, 4u));
    assert(!overlapsStaticReadOnly(r.base + r.size, 4u));
  }

  // Exact target UFS PHY & clock/power audit registers.
  const uint64_t ufsRoTargets[] = {
      0x01d80000ULL,  // ufs-phy-ro start
      0x01d81ffcULL,  // ufs-phy-ro last u32
      0x00177004ULL,  // gcc_ufs_phy_gdscr
      0x001770b0ULL,  // gcc_ufs_phy_phy_aux_clk
      0x00177ffcULL,  // ufs-gcc-ro last u32
      0x0019e000ULL,  // gcc_ufs_mem_phy_gdsc
      0x0019effcULL,  // ufs-mem-phy-gdsc-ro last u32
      0x01ff1110ULL,  // tcsr_ufs_clkref_en
      0x01ff1ffcULL,  // ufs-tcsr-clkref-ro last u32
  };
  for (uint64_t addr : ufsRoTargets) {
    assert(p.validateMmio(addr, 4u, false) == Status::Ok);
    assert(p.validateMmio(addr, 4u, true) == Status::ReadOnly);
  }

  // Negative write rejection BEFORE allow-list lookup on a bare policy (empty allow[]).
  Policy bare;
  bare.gateSources = kGateBootArg;
  assert(bare.addDeny(kDramBase, kDramSize, kFlagSystemDram, "memory"));
  for (uint64_t addr : ufsRoTargets) {
    assert(bare.validateMmio(addr, 4u, true) == Status::ReadOnly);
    assert(bare.validateMmio(addr, 4u, false) == Status::OutOfRange);
  }
  // Force-adding overlapping RW allow entries (exact and partial overlap) must still reject writes.
  assert(bare.addAllow(kSm8635UfsPhyRoBase - 0x100ULL, 0x200ULL, kFlagNone, "evil-ufs-phy-partial-lo"));
  assert(bare.addAllow(kSm8635UfsPhyRoBase + kSm8635UfsPhyRoSize - 0x100ULL, 0x200ULL, kFlagNone, "evil-ufs-phy-partial-hi"));
  assert(bare.addAllow(kSm8635UfsGccRoBase, kSm8635UfsGccRoSize, kFlagNone, "evil-ufs-gcc-rw"));
  assert(bare.addAllow(kSm8635UfsMemPhyGdscRoBase, kSm8635UfsMemPhyGdscRoSize, kFlagNone, "evil-ufs-gdsc-rw"));
  assert(bare.addAllow(kSm8635UfsTcsrClkrefRoBase, kSm8635UfsTcsrClkrefRoSize, kFlagNone, "evil-ufs-tcsr-rw"));
  for (uint32_t i = 0u; i < bare.allowCount; ++i) {
    RangeOut ro{};
    assert(bare.getRange(kRangeAllowMmio, i, &ro));
    assert((ro.flags & kFlagReadOnly) != 0u);
  }
  for (const auto &r : kSm8635UfsReadOnlyRanges) {
    assert(bare.validateMmio(r.base, 4u, true) == Status::ReadOnly);
  }
  assert(bare.validateMmio(kSm8635UfsPhyRoBase - 0x100ULL, 4u, true) == Status::ReadOnly);
  assert(bare.validateMmio(kSm8635UfsPhyRoBase + kSm8635UfsPhyRoSize + 0x10ULL, 4u, true) == Status::ReadOnly);
  assert(bare.validateMmio(kSm8635UfsPhyRoBase + kSm8635UfsPhyRoSize + 0x10ULL, 4u, false) == Status::Ok);

  // Overflow-safe check on partial overlap.
  assert(rangesOverlap(UINT64_MAX - 3u, 8u, kSm8635UfsPhyRoBase, kSm8635UfsPhyRoSize));
  assert(overlapsStaticReadOnly(UINT64_MAX - 3u, 8u));

  // Deny table always wins even over the 4 UFS RO windows.
  Policy denyWins;
  denyWins.gateSources = kGateBootArg;
  assert(denyWins.addDeny(kDramBase, kDramSize, kFlagSystemDram, "memory"));
  assert(denyWins.addDeny(kSm8635UfsPhyRoBase, kSm8635UfsPhyRoSize, kFlagReservedMem, "test-deny-ufs-phy"));
  assert(denyWins.registerReadOnlyAuditRanges() == 25u);  // ufs-phy-ro skipped because denied
  assert(denyWins.validateMmio(kSm8635UfsPhyRoBase, 4u, false) == Status::DramExcluded);
  assert(denyWins.validateMmio(kSm8635UfsPhyRoBase, 4u, true) == Status::DramExcluded);
}

void testRangeEnumeration()
{
  Policy p = makeBasePolicy();
  RangeOut ro{};
  assert(p.getRange(kRangeAllowMmio, 0u, &ro));
  assert(ro.base == kMmioBase && ro.size == kMmioSize);
  assert(p.getRange(kRangeDenyDram, 0u, &ro));
  assert(ro.base == kDramBase && ro.size == kDramSize);
  assert(p.getRange(kRangeRpmh, 0u, &ro));
  assert(ro.base == kRscBase && (ro.flags & kFlagRpmhTcs));
  assert(p.getRange(kRangeSpmi, 2u, &ro));
  assert(ro.base == kSpmiObsvBase && (ro.flags & kFlagSpmiObsv));
  assert(!p.getRange(kRangeSpmi, 3u, &ro));
  assert(!p.getRange(99u, 0u, &ro));
}

}  // namespace

int main()
{
  testGatingAndPrivilege();
  testWidthAndAlignment();
  testBoundariesAndOverflow();
  testExactOverflowAndUint64Max();
  testDenyFailClosed();
  testDramExclusionAndReadOnly();
  testSpmiValidation();
  testRpmhValidation();
  testRegNamesLookup();
  testBusRangesTranslation();
  testDtRegParsingAndAuditFormat();
  testSm8635LlccReadOnly();
  testSm8635PmAndDpuReadOnlyAudit();
  testSm8635S2idleRo2Audit();
  testSm8635UfsReadOnlyAudit();
  testRangeEnumeration();
  printf("MuyuDevProxy host policy tests PASSED\n");
  return 0;
}
