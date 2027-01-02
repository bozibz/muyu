// SPDX-License-Identifier: BSD-2-Clause-Patent
// Freestanding write-range and GPT ESP admission policy for NativeUfs.
// Shared between RootCommands.h (production UPIU gate) and host unit tests.
#pragma once

#include <stdint.h>
#include <string.h>
#include "../../../boot/guard/nvram_layout.h"

struct PartitionRange {
  uint64_t first, last;
  bool valid () const {
    return first && last >= first;
  }
  uint64_t blocks () const {
    return valid () ? (last - first + 1) : 0;
  }
  bool fits (uint64_t count) const {
    return valid () && count && count - 1 <= last - first;
  }
  bool contains (uint64_t lba, uint32_t count) const {
    return valid () && count && lba >= first && lba <= last && count - 1 <= last - lba;
  }
};

// EFI System Partition GUID: c12a7328-f81f-11d2-ba4b-00a0c93ec93b
// (GPT encodes the first three fields little-endian).
static constexpr uint8_t kUfsEspTypeGuid[16] = {
  0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
  0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b
};

// Sanity cap on macos_esp size (4 GiB in 4 KiB blocks) so a mislabeled large
// partition can never be exposed as writable ESP storage.
static constexpr uint64_t kUfsEspMaxBlocks = 4ULL * 1024ULL * 1024ULL * 1024ULL / 4096ULL;

static inline bool ufsEspGptTypeMatches (const uint8_t typeGuid[16])
{
  return typeGuid && memcmp (typeGuid, kUfsEspTypeGuid, sizeof (kUfsEspTypeGuid)) == 0;
}

static inline bool ufsEspEntryAllowed (const uint8_t typeGuid[16], const char *label,
                                       uint64_t first, uint64_t last)
{
  if (!label || strcmp (label, "macos_esp") != 0) return false;
  if (!ufsEspGptTypeMatches (typeGuid)) return false;
  if (!first || last < first || last > 0xffffffffULL) return false;
  return (last - first) < kUfsEspMaxBlocks;
}

struct UfsWritePolicy {
  unsigned storeMode;
  PartitionRange data;
  uint64_t storeRegionFirst;
  uint64_t storeRegionBlocks;
  PartitionRange log;
  uint64_t logRegionFirst;
  uint64_t logRegionBlocks;
  PartitionRange esp;
  bool espWriteEnabled;
};

static inline bool ufsWriteFitsRead10 (uint64_t lba, uint32_t blocks)
{
  return blocks && lba <= 0xffffffffULL && static_cast<uint64_t> (blocks) - 1 <= 0xffffffffULL - lba;
}

static inline bool ufsWriteRangeAllowed (const UfsWritePolicy &p, uint64_t lba, uint32_t blocks)
{
  if (!ufsWriteFitsRead10 (lba, blocks)) return false;
  if (p.storeMode == 2 && p.data.contains (lba, blocks) && p.storeRegionBlocks &&
      lba >= p.storeRegionFirst && lba - p.storeRegionFirst < p.storeRegionBlocks &&
      blocks <= p.storeRegionBlocks - (lba - p.storeRegionFirst)) return true;
  if (p.log.contains (lba, blocks) && p.logRegionBlocks &&
      p.logRegionBlocks <= NVRAM_LAYOUT_DBGC_LBA_COUNT &&
      p.logRegionFirst >= p.log.first &&
      p.logRegionFirst - p.log.first >= NVRAM_LAYOUT_DBGC_LBA_START &&
      p.logRegionFirst - p.log.first <= NVRAM_LAYOUT_DBGC_LBA_END - p.logRegionBlocks &&
      lba >= p.logRegionFirst && lba - p.logRegionFirst < p.logRegionBlocks &&
      blocks <= p.logRegionBlocks - (lba - p.logRegionFirst)) return true;
  if (p.log.fits (NVRAM_LAYOUT_GUARD_LBA_END) && lba >= p.log.first &&
      nvram_layout_is_guard_write (lba - p.log.first, blocks)) return true;
  if (p.log.fits (NVRAM_LAYOUT_TRIAL_LBA_END) && lba >= p.log.first &&
      nvram_layout_is_trial_write (lba - p.log.first, blocks)) return true;
  if (p.espWriteEnabled && p.esp.valid () && p.esp.last <= 0xffffffffULL &&
      (p.esp.last - p.esp.first) < kUfsEspMaxBlocks &&
      p.esp.contains (lba, blocks)) return true;
  return false;
}

// BGRD (LBAs 0..1) and TRLB (LBAs 2..3) metadata slots must be written with
// single-LBA FUA=1 so crash/power-loss never leaves torn state.
static inline bool ufsWriteRequiresFua (const PartitionRange &log, uint64_t lba, uint32_t blocks)
{
  if (!log.fits (NVRAM_LAYOUT_TRIAL_LBA_END) || lba < log.first) return false;
  const uint64_t rel = lba - log.first;
  return nvram_layout_is_guard_write (rel, blocks) || nvram_layout_is_trial_write (rel, blocks);
}
