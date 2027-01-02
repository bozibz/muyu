// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for NativeUfs bounded macos_esp / macos_nvram write-range
// policy (WriteRangePolicy.h) and trial_boot.h dual-slot integration.
#include <cassert>
#include <cstdint>
#include <cstring>

#include "WriteRangePolicy.h"
#include "../../../boot/guard/trial_boot.h"

namespace {

// Standard EFI System Partition GUID: c12a7328-f81f-11d2-ba4b-00a0c93ec93b
constexpr uint8_t kEspGuid[16] = {
  0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
  0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b
};

// APFS GUID: 7c3457ef-0000-11aa-aa11-00306543ecac
constexpr uint8_t kApfsGuid[16] = {
  0xef, 0x57, 0x34, 0x7c, 0x00, 0x00, 0xaa, 0x11,
  0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac
};

// Synthetic LUN 0 layout matching muyu scale (4 KiB LBAs).
constexpr uint64_t kStockSuperFirst = 208896;
constexpr uint64_t kStockSuperLast  = 2961407;
constexpr uint64_t kDataFirst       = 10000000;
constexpr uint64_t kDataLast        = 11000000;
constexpr uint64_t kNvramFirst      = 20000000;
constexpr uint64_t kNvramLast       = kNvramFirst + NVRAM_LAYOUT_TOTAL_LBAS - 1;
constexpr uint64_t kEspFirst        = 21000000;
constexpr uint64_t kEspBlocks       = 65536; // 256 MiB
constexpr uint64_t kEspLast         = kEspFirst + kEspBlocks - 1;

UfsWritePolicy basePolicy (bool espWriteEnabled = true)
{
  UfsWritePolicy p = {};
  p.storeMode = 2;
  p.data = { kDataFirst, kDataLast };
  p.storeRegionFirst = kDataFirst;
  p.storeRegionBlocks = 4096;
  p.log = { kNvramFirst, kNvramLast };
  p.logRegionFirst = kNvramFirst + NVRAM_LAYOUT_DBGC_LBA_START;
  p.logRegionBlocks = 256; // 1 MiB pstore ring inside DBGC [4, 1028)
  p.esp = { kEspFirst, kEspLast };
  p.espWriteEnabled = espWriteEnabled;
  return p;
}

void testEspGptValidation ()
{
  assert (ufsEspGptTypeMatches (kEspGuid));
  assert (!ufsEspGptTypeMatches (kApfsGuid));
  assert (!ufsEspGptTypeMatches (nullptr));

  uint8_t flipped[16];
  std::memcpy (flipped, kEspGuid, sizeof (flipped));
  flipped[15] ^= 0x01;
  assert (!ufsEspGptTypeMatches (flipped));

  assert (ufsEspEntryAllowed (kEspGuid, "macos_esp", kEspFirst, kEspLast));
  assert (ufsEspEntryAllowed (kEspGuid, "macos_esp", kEspFirst, kEspFirst + kUfsEspMaxBlocks - 1));

  // Label must match "macos_esp" verbatim.
  assert (!ufsEspEntryAllowed (kEspGuid, nullptr, kEspFirst, kEspLast));
  assert (!ufsEspEntryAllowed (kEspGuid, "", kEspFirst, kEspLast));
  assert (!ufsEspEntryAllowed (kEspGuid, "MACOS_ESP", kEspFirst, kEspLast));
  assert (!ufsEspEntryAllowed (kEspGuid, "macos_esp2", kEspFirst, kEspLast));
  assert (!ufsEspEntryAllowed (kEspGuid, "macos_es", kEspFirst, kEspLast));
  assert (!ufsEspEntryAllowed (kEspGuid, "boot_a", kEspFirst, kEspLast));
  assert (!ufsEspEntryAllowed (kEspGuid, "super", kStockSuperFirst, kStockSuperLast));

  // Type GUID must be EFI System Partition.
  assert (!ufsEspEntryAllowed (kApfsGuid, "macos_esp", kEspFirst, kEspLast));
  assert (!ufsEspEntryAllowed (flipped, "macos_esp", kEspFirst, kEspLast));

  // Bounds / overflow / size cap checks.
  assert (!ufsEspEntryAllowed (kEspGuid, "macos_esp", 0, 100));
  assert (!ufsEspEntryAllowed (kEspGuid, "macos_esp", kEspLast, kEspFirst));
  assert (!ufsEspEntryAllowed (kEspGuid, "macos_esp", kEspFirst, (1ULL << 32)));
  assert (!ufsEspEntryAllowed (kEspGuid, "macos_esp", kEspFirst, kEspFirst + kUfsEspMaxBlocks));
}

void testEspWriteBounds ()
{
  const UfsWritePolicy p = basePolicy (true);

  // Exact in-bounds ESP writes allowed.
  assert (ufsWriteRangeAllowed (p, kEspFirst, 1));
  assert (ufsWriteRangeAllowed (p, kEspLast, 1));
  assert (ufsWriteRangeAllowed (p, kEspFirst, kEspBlocks));
  assert (ufsWriteRangeAllowed (p, kEspFirst + 100, 32));

  // -1 / +1 out-of-bounds and straddling rejected.
  assert (!ufsWriteRangeAllowed (p, kEspFirst - 1, 1));
  assert (!ufsWriteRangeAllowed (p, kEspFirst - 1, 2));
  assert (!ufsWriteRangeAllowed (p, kEspLast + 1, 1));
  assert (!ufsWriteRangeAllowed (p, kEspLast, 2));
  assert (!ufsWriteRangeAllowed (p, kEspFirst, kEspBlocks + 1));

  // Zero-block and overflow attacks rejected.
  assert (!ufsWriteRangeAllowed (p, kEspFirst, 0));
  assert (!ufsWriteRangeAllowed (p, UINT64_MAX, 1));
  assert (!ufsWriteRangeAllowed (p, UINT32_MAX, 2));
  assert (!ufsWriteRangeAllowed (p, (1ULL << 32) + kEspFirst, 1));
  assert (!ufsWriteRangeAllowed (p, 0, 1));

  // Stock Android partitions and unowned LUN 0 LBAs rejected.
  assert (!ufsWriteRangeAllowed (p, 6, 1));
  assert (!ufsWriteRangeAllowed (p, kStockSuperFirst, 1));
  assert (!ufsWriteRangeAllowed (p, kStockSuperLast, 1));
  assert (!ufsWriteRangeAllowed (p, kEspFirst - 1024, 64));
  assert (!ufsWriteRangeAllowed (p, kEspLast + 1024, 64));

  // Gate OFF rejects all ESP writes even inside exact bounds.
  const UfsWritePolicy pOff = basePolicy (false);
  assert (!ufsWriteRangeAllowed (pOff, kEspFirst, 1));
  assert (!ufsWriteRangeAllowed (pOff, kEspLast, 1));
  assert (!ufsWriteRangeAllowed (pOff, kEspFirst, kEspBlocks));

  // Oversized ESP range rejected even if gate is accidentally true.
  UfsWritePolicy pHuge = p;
  pHuge.esp = { kEspFirst, kEspFirst + kUfsEspMaxBlocks };
  assert (!ufsWriteRangeAllowed (pHuge, kEspFirst, 1));
}

void testNvramGuardTrialDbgcAndTail ()
{
  const UfsWritePolicy p = basePolicy (true);

  // BGRD (LBAs 0..1): single-LBA only, FUA required.
  assert (ufsWriteRangeAllowed (p, kNvramFirst + 0, 1));
  assert (ufsWriteRangeAllowed (p, kNvramFirst + 1, 1));
  assert (!ufsWriteRangeAllowed (p, kNvramFirst + 0, 2));
  assert (!ufsWriteRangeAllowed (p, kNvramFirst + 1, 2));
  assert (!ufsWriteRangeAllowed (p, kNvramFirst - 1, 1));
  assert (ufsWriteRequiresFua (p.log, kNvramFirst + 0, 1));
  assert (ufsWriteRequiresFua (p.log, kNvramFirst + 1, 1));

  // TRLB (LBAs 2..3): single-LBA only, FUA required.
  assert (ufsWriteRangeAllowed (p, kNvramFirst + 2, 1));
  assert (ufsWriteRangeAllowed (p, kNvramFirst + 3, 1));
  assert (!ufsWriteRangeAllowed (p, kNvramFirst + 2, 2));
  assert (!ufsWriteRangeAllowed (p, kNvramFirst + 2, 0));
  assert (!ufsWriteRangeAllowed (p, kNvramFirst + 3, 2));
  assert (ufsWriteRequiresFua (p.log, kNvramFirst + 2, 1));
  assert (ufsWriteRequiresFua (p.log, kNvramFirst + 3, 1));

  // DBGC (armed at [4, 260) inside [4, 1028)): no FUA requirement, strictly bounded.
  assert (ufsWriteRangeAllowed (p, kNvramFirst + 4, 1));
  assert (ufsWriteRangeAllowed (p, kNvramFirst + 4, 256));
  assert (ufsWriteRangeAllowed (p, kNvramFirst + 259, 1));
  assert (!ufsWriteRangeAllowed (p, kNvramFirst + 259, 2));
  assert (!ufsWriteRangeAllowed (p, kNvramFirst + 260, 1));
  assert (!ufsWriteRangeAllowed (p, kNvramFirst + 3, 2)); // straddles TRLB -> DBGC
  assert (!ufsWriteRequiresFua (p.log, kNvramFirst + 4, 1));
  assert (!ufsWriteRequiresFua (p.log, kEspFirst, 1));

  // Reserved tail (1028..2047) strictly denied even if logRegion expands illegally.
  assert (!ufsWriteRangeAllowed (p, kNvramFirst + 1028, 1));
  assert (!ufsWriteRangeAllowed (p, kNvramFirst + 2047, 1));
  UfsWritePolicy pBadDbgc = p;
  pBadDbgc.logRegionFirst = kNvramFirst + 4;
  pBadDbgc.logRegionBlocks = 1025; // exceeds NVRAM_LAYOUT_DBGC_LBA_COUNT
  assert (!ufsWriteRangeAllowed (pBadDbgc, kNvramFirst + 1028, 1));
  assert (!ufsWriteRangeAllowed (pBadDbgc, kNvramFirst + 4, 1));

  // DBGC attempting to start below LBA 4 (overlapping TRLB/BGRD) rejected.
  UfsWritePolicy pOverlap = p;
  pOverlap.logRegionFirst = kNvramFirst + 2;
  pOverlap.logRegionBlocks = 16;
  assert (!ufsWriteRangeAllowed (pOverlap, kNvramFirst + 4, 1));
  assert (!ufsWriteRangeAllowed (pOverlap, kNvramFirst + 2, 2));

  // Data store checks preserved.
  assert (ufsWriteRangeAllowed (p, kDataFirst, 1));
  assert (ufsWriteRangeAllowed (p, kDataFirst + 4095, 1));
  assert (!ufsWriteRangeAllowed (p, kDataFirst + 4096, 1));
  assert (!ufsWriteRangeAllowed (p, kDataFirst - 1, 1));
  UfsWritePolicy pStoreRo = p;
  pStoreRo.storeMode = 1;
  assert (!ufsWriteRangeAllowed (pStoreRo, kDataFirst, 1));
}

struct MockTrialDisk {
  UfsWritePolicy policy;
  uint8_t slot[TRIAL_BOOT_SLOTS][TRIAL_BOOT_RECORD_BYTES] = {};
  unsigned writes = 0;

  static int readSlot (void *ctx, unsigned s, trial_u8 record[TRIAL_BOOT_RECORD_BYTES])
  {
    auto *self = static_cast<MockTrialDisk *> (ctx);
    if (s >= TRIAL_BOOT_SLOTS) return -1;
    std::memcpy (record, self->slot[s], TRIAL_BOOT_RECORD_BYTES);
    return 0;
  }

  static int writeSlot (void *ctx, unsigned s, const trial_u8 record[TRIAL_BOOT_RECORD_BYTES])
  {
    auto *self = static_cast<MockTrialDisk *> (ctx);
    if (s >= TRIAL_BOOT_SLOTS) return -1;
    const uint64_t lba = self->policy.log.first + NVRAM_LAYOUT_TRIAL_LBA_START + s;
    assert (ufsWriteRangeAllowed (self->policy, lba, 1));
    assert (ufsWriteRequiresFua (self->policy.log, lba, 1));
    std::memcpy (self->slot[s], record, TRIAL_BOOT_RECORD_BYTES);
    ++self->writes;
    return 0;
  }
};

void testTrialBootRoundTrip ()
{
  MockTrialDisk disk;
  disk.policy = basePolicy (false); // TRLB must work even when macos_esp writes are disabled.
  const trial_boot_io io = { MockTrialDisk::readSlot, MockTrialDisk::writeSlot, &disk };
  const trial_u8 prefix[TRIAL_BOOT_SHA256_PREFIX_BYTES] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };

  assert (trial_boot_peek (&io, nullptr) == TRIAL_BOOT_USE_PRIMARY);
  assert (trial_boot_arm (&io, prefix, 123456u) == 0);
  assert (disk.writes == 1);
  assert (trial_boot_peek (&io, nullptr) == TRIAL_BOOT_USE_NEXT);

  trial_boot_record consumed = {};
  assert (trial_boot_consume_on_boot (&io, &consumed) == TRIAL_BOOT_USE_NEXT);
  assert (consumed.state == TRIAL_STATE_CONSUMED && consumed.pending == 0);
  assert (consumed.bundle_bytes == 123456u);
  assert (std::memcmp (consumed.sha256_prefix, prefix, sizeof (prefix)) == 0);
  assert (disk.writes == 2);

  // One-shot guarantee: second boot falls back to primary.
  assert (trial_boot_consume_on_boot (&io, nullptr) == TRIAL_BOOT_USE_PRIMARY);

  // Promote succeeds with matching SHA-256 prefix.
  assert (trial_boot_promote (&io, prefix) == 0);
  assert (disk.writes == 3);
}

} // namespace

int main ()
{
  testEspGptValidation ();
  testEspWriteBounds ();
  testNvramGuardTrialDbgcAndTail ();
  testTrialBootRoundTrip ();
  return 0;
}
