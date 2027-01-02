// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// UNMAP (SBC-4 UNMAP, opcode 42h) of the persistent Data store's freed blocks: whether LUN 0 supports it, the command, and the rule
// the command path (RootCommands.h hostIssue) holds every UNMAP to. Pure functions, no I/O: tests/unmap.cpp runs them on the host.
//
// Support, decided as Linux decides it for a UFS LU (drivers/scsi/sd.c of the board's kernel: read_capacity_16 LBPME/LBPRZ,
// sd_read_block_limits, sd_read_block_provisioning, sd_discard_mode, sd_config_discard):
//   READ CAPACITY(16) parameter data byte 14 bit 7 LBPME (logical block provisioning management; a UFS LU with bProvisioningType 2
//     or 3), bit 6 LBPRZ (an unmapped block reads as zeros). Without LBPME there is no UNMAP.
//   Block Limits VPD page (B0h), at least 64 bytes: MAXIMUM UNMAP LBA COUNT (bytes 20..23) and MAXIMUM UNMAP BLOCK DESCRIPTOR COUNT
//     (bytes 24..27), both nonzero; OPTIMAL UNMAP GRANULARITY (28..31) and UNMAP GRANULARITY ALIGNMENT (32..35, valid with bit 31).
//   Logical Block Provisioning VPD page (B2h), when the LU has one (at least 8 bytes): LBPU (byte 5 bit 7) must be set. Without the
//     page, the B0h limits alone decide (sd_discard_mode: !lbpvpd && max_unmap_blocks).
//   The blocks per command: the device's MAXIMUM UNMAP LBA COUNT, at most 0x7fffff (sd_config_discard: min_not_zero with
//     SD_MAX_WS16_BLOCKS).
// The command (sd_setup_unmap_cmnd): CDB 42h with PARAMETER LIST LENGTH 8 + 16*N; the list is UNMAP DATA LENGTH 6 + 16*N, UNMAP BLOCK
// DESCRIPTOR DATA LENGTH 16*N, four reserved bytes, then N descriptors: LBA (8 bytes), NUMBER OF LOGICAL BLOCKS (4 bytes), four
// reserved bytes; all big endian. Multi-descriptor batching respects the LU's MAXIMUM UNMAP BLOCK DESCRIPTOR COUNT and caps at 255
// descriptors (4088 bytes <= 4 KiB).
#include <stdint.h>

static constexpr uint32_t kUfsUnmapListBytes = 24;
static constexpr uint32_t kUfsUnmapHeaderBytes = 8;
static constexpr uint32_t kUfsUnmapDescBytes = 16;
static constexpr uint32_t kUfsUnmapMaxBatchDescs = 255;   // 8 + 16 * 255 = 4088 <= 4096 bytes
static constexpr uint32_t kUfsUnmapLinuxMaxBlocks = 0x7fffff;   // sd.h SD_MAX_WS16_BLOCKS

struct UfsUnmapDesc {
  uint64_t lba = 0;
  uint32_t blocks = 0;
};

struct UfsUnmapLimits {
  uint32_t maxBlocks = 0;          // blocks per command (0: no UNMAP)
  uint32_t deviceMaxBlocks = 0;    // MAXIMUM UNMAP LBA COUNT as reported (0xffffffff: no limit)
  uint32_t maxDescriptors = 0;     // MAXIMUM UNMAP BLOCK DESCRIPTOR COUNT as reported
  uint32_t granularity = 0;        // OPTIMAL UNMAP GRANULARITY (blocks)
  uint32_t alignment = 0;          // UNMAP GRANULARITY ALIGNMENT when valid, else 0
  bool lbprz = false;              // unmapped blocks read as zeros
  bool provisioningPage = false;   // the LU answered the B2h page
};

static inline uint32_t ufsBe32 (const uint8_t *p) { return uint32_t (p[0]) << 24 | uint32_t (p[1]) << 16 | uint32_t (p[2]) << 8 | p[3]; }
static inline uint16_t ufsBe16 (const uint8_t *p) { return uint16_t (p[0] << 8 | p[1]); }
static inline uint64_t ufsBe64 (const uint8_t *p) { return uint64_t (ufsBe32 (p)) << 32 | ufsBe32 (p + 4); }
static inline uint32_t ufsUnmapListBytes (unsigned count) { return kUfsUnmapHeaderBytes + count * kUfsUnmapDescBytes; }

// rc16: the READ CAPACITY(16) data (rc16Bytes received). b0, b2: the pages as received (bytes counts the page header; null or 0: the
// LU refused the page). Returns limits->maxBlocks: nonzero when UNMAP may be used, 0 with the reason in *why.
static inline uint32_t ufsUnmapSupport (const uint8_t *rc16, uint32_t rc16Bytes, const uint8_t *b0, uint32_t b0Bytes, const uint8_t *b2,
                                        uint32_t b2Bytes, UfsUnmapLimits *limits, const char **why)
{
  *limits = UfsUnmapLimits ();
  if (!rc16 || rc16Bytes < 16) { *why = "no READ CAPACITY(16) data"; return 0; }
  if (!(rc16[14] & 0x80)) { *why = "LBPME clear (the LU is not thin provisioned)"; return 0; }
  limits->lbprz = rc16[14] & 0x40;
  // A page's length is its header's PAGE LENGTH plus the 4 header bytes, and only what arrived counts.
  const uint32_t b0Length = b0 && b0Bytes >= 4 && b0[1] == 0xb0 ? 4U + ufsBe16 (b0 + 2) : 0;
  if (b0Length < 64 || b0Bytes < 36) { *why = "no Block Limits VPD page with the unmap fields"; return 0; }
  limits->deviceMaxBlocks = ufsBe32 (b0 + 20);
  limits->maxDescriptors = ufsBe32 (b0 + 24);
  limits->granularity = ufsBe32 (b0 + 28);
  limits->alignment = b0[32] & 0x80 ? ufsBe32 (b0 + 32) & 0x7fffffffU : 0;
  if (!limits->deviceMaxBlocks || !limits->maxDescriptors) { *why = "Block Limits VPD page: no UNMAP (zero LBA or descriptor count)"; return 0; }
  limits->provisioningPage = b2 && b2Bytes >= 8 && b2[1] == 0xb2 && 4U + ufsBe16 (b2 + 2) >= 8;
  if (limits->provisioningPage && !(b2[5] & 0x80)) { *why = "Logical Block Provisioning VPD page: LBPU clear"; return 0; }
  limits->maxBlocks = limits->deviceMaxBlocks < kUfsUnmapLinuxMaxBlocks ? limits->deviceMaxBlocks : kUfsUnmapLinuxMaxBlocks;
  *why = "";
  return limits->maxBlocks;
}

// Multi-descriptor UNMAP (SBC-4 §5.32): cdb (10 bytes) and list (ufsUnmapListBytes(count) bytes).
static inline uint32_t ufsUnmapCommandMulti (uint8_t cdb[10], uint8_t *list, const UfsUnmapDesc *descs, unsigned count)
{
  const uint32_t listBytes = ufsUnmapListBytes (count);
  for (unsigned i = 0; i < 10; ++i) cdb[i] = 0;
  for (uint32_t i = 0; i < listBytes; ++i) list[i] = 0;
  cdb[0] = 0x42;
  cdb[7] = uint8_t (listBytes >> 8);
  cdb[8] = uint8_t (listBytes);
  const uint32_t dataLen = listBytes - 2U;
  const uint32_t descDataLen = count * kUfsUnmapDescBytes;
  list[0] = uint8_t (dataLen >> 8);
  list[1] = uint8_t (dataLen);
  list[2] = uint8_t (descDataLen >> 8);
  list[3] = uint8_t (descDataLen);
  for (unsigned k = 0; k < count; ++k) {
    uint8_t *d = list + kUfsUnmapHeaderBytes + k * kUfsUnmapDescBytes;
    const uint64_t lba = descs[k].lba;
    const uint32_t blocks = descs[k].blocks;
    for (unsigned i = 0; i < 8; ++i) d[i] = uint8_t (lba >> (56 - 8 * i));
    for (unsigned i = 0; i < 4; ++i) d[8 + i] = uint8_t (blocks >> (24 - 8 * i));
  }
  return listBytes;
}

// The UNMAP of `blocks` blocks at `lba`: cdb (10 bytes) and list (kUfsUnmapListBytes bytes).
static inline void ufsUnmapCommand (uint8_t cdb[10], uint8_t list[kUfsUnmapListBytes], uint64_t lba, uint32_t blocks)
{
  const UfsUnmapDesc desc = { lba, blocks };
  (void) ufsUnmapCommandMulti (cdb, list, &desc, 1);
}

static inline void ufsUnmapReadDesc (const uint8_t *list, unsigned index, uint64_t *lba, uint32_t *blocks)
{
  const uint8_t *d = list + kUfsUnmapHeaderBytes + index * kUfsUnmapDescBytes;
  *lba = ufsBe64 (d);
  *blocks = ufsBe32 (d + 8);
}

// Multi-descriptor validation: CDB, parameter list header, descriptor count <= maxDescs,
// and EVERY descriptor's range strictly inside [floor, end) with zero reserved bytes.
static inline bool ufsUnmapAllowedMulti (const uint8_t *cdb, const uint8_t *list, uint32_t dataBytes,
                                         uint64_t floor, uint64_t end, unsigned maxDescs,
                                         unsigned *outCount, uint64_t *outTotalBlocks = nullptr)
{
  if (outCount) *outCount = 0;
  if (outTotalBlocks) *outTotalBlocks = 0;
  if (!cdb || !list || !maxDescs || maxDescs > kUfsUnmapMaxBatchDescs) return false;
  if (cdb[0] != 0x42 || dataBytes < kUfsUnmapListBytes || ufsBe16 (cdb + 7) != dataBytes) return false;
  if (((dataBytes - kUfsUnmapHeaderBytes) % kUfsUnmapDescBytes) != 0) return false;
  const unsigned count = (dataBytes - kUfsUnmapHeaderBytes) / kUfsUnmapDescBytes;
  if (!count || count > maxDescs) return false;
  for (unsigned i = 1; i < 7; ++i) if (cdb[i]) return false;   // ANCHOR clear, group 0
  if (cdb[9] || ufsBe16 (list) != dataBytes - 2U || ufsBe16 (list + 2) != count * kUfsUnmapDescBytes || ufsBe32 (list + 4))
    return false;
  if (!floor || floor >= end) return false;
  uint64_t total = 0;
  for (unsigned k = 0; k < count; ++k) {
    const uint8_t *d = list + kUfsUnmapHeaderBytes + k * kUfsUnmapDescBytes;
    if (ufsBe32 (d + 12)) return false;
    const uint64_t lba = ufsBe64 (d);
    const uint32_t blocks = ufsBe32 (d + 8);
    if (!blocks || lba < floor || lba >= end || blocks > end - lba) return false;
    total += blocks;
  }
  if (outCount) *outCount = count;
  if (outTotalBlocks) *outTotalBlocks = total;
  return true;
}

// The command path's rule for a single-descriptor UNMAP: the CDB and the list exactly as ufsUnmapCommand makes them (dataBytes: the
// bytes the controller sends), and the descriptor's blocks inside [floor, end): the store window's page area. True with *lba and *blocks.
static inline bool ufsUnmapAllowed (const uint8_t *cdb, const uint8_t *list, uint32_t dataBytes, uint64_t floor, uint64_t end,
                                    uint64_t *lba, uint32_t *blocks)
{
  unsigned count = 0;
  if (!ufsUnmapAllowedMulti (cdb, list, dataBytes, floor, end, 1, &count) || count != 1) return false;
  ufsUnmapReadDesc (list, 0, lba, blocks);
  return true;
}

// The absolute LBA of the window's blocks [rel, rel + blocks): only when they lie in [floor, windowBlocks), the part of the window
// at `first` (windowBlocks blocks) that unmap may touch.
static inline bool ufsUnmapWindowRun (uint64_t first, uint64_t windowBlocks, uint64_t floor, uint64_t rel, uint64_t blocks, uint64_t *lba)
{
  if (!first || !floor || floor >= windowBlocks || !blocks || rel < floor || rel >= windowBlocks || blocks > windowBlocks - rel)
    return false;
  *lba = first + rel;
  return true;
}
