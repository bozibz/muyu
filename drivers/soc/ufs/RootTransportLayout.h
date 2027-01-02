// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro @ 2438556c77c90c22c7b76e57eb8b40c44b35f1af, package/NativeUfs/RootTransportLayout.h
// leozhang, 2026-11-18: video: dispose output surface references without stopping the task client
// DMA layout. Up to kSlots commands run concurrently, each in its own command slot: a request list entry, a command descriptor and a
// data area (RootCommands.h keeps the geometry of each slot in a table).
// Region A (one contiguous, cached allocation) holds slots 0..kRegionSlots-1: slot 0 keeps the original layout (its descriptor at
// kUcdOffset, data at kDataOffset), the others follow. Offset 0 of region A holds the request list (UTRLBA) unless the list has a page
// of its own. The stream is not cache coherent and request list entries are 32 bytes, so two entries share a 64-byte line: with the
// list in region A, slot s uses entry 2s (the CPU's clean of one entry must not write a stale copy over the controller's completion of
// another). A list page mapped write-combined (not cached, as Linux's coherent DMA memory on this stream) lets slot s use entry s, so
// all 32 entries serve; region B then holds slots kRegionSlots..kSlots-1 with descriptors first and data after.
enum : uint32_t {
  // Fixed UFS host DMA descriptor / region alignment granule (4 KiB), independent of CPU VM page size.
  kDmaGranule = 4096,
  kDmaGranuleMask = kDmaGranule - 1,
  kUcdOffset = kDmaGranule,
  kRspOffset = 512,
  kPrdtOffset = 1024,
  kDataOffset = 12288,
  kDataMax = 131072,
  kSlots = 32,
  kRegionSlots = 16,
  kUcdStride = 5120,   // 1024-byte header/rsp + 256 x 16-byte PRDs (1 MiB of scattered 4 KiB pages per command)
  kExtraUcdOffset = kDataOffset + kDataMax,
  kExtraDataOffset = (kExtraUcdOffset + (kRegionSlots - 1) * kUcdStride + kDmaGranuleMask) & ~kDmaGranuleMask,
  kDmaBytes = kExtraDataOffset + (kRegionSlots - 1) * kDataMax,
  kDmaBytesOneSlot = kDataOffset + kDataMax,
  kDmaBytesEightSlots = kExtraDataOffset + 7 * kDataMax,
  kRegionBDataOffset = (kRegionSlots * kUcdStride + kDmaGranuleMask) & ~kDmaGranuleMask,
  kRegionBBytes = kRegionBDataOffset + kRegionSlots * kDataMax,
};
static_assert (kDmaGranule == 4096 && kDmaGranuleMask == 4095, "UFS DMA granule must remain 4 KiB");
// Region A offsets of slot s < kRegionSlots.
static constexpr uint32_t ufsSlotUcdOffset (unsigned slot) { return slot ? kExtraUcdOffset + (slot - 1) * kUcdStride : kUcdOffset; }
static constexpr uint32_t ufsSlotDataOffset (unsigned slot) { return slot ? kExtraDataOffset + (slot - 1) * kDataMax : kDataOffset; }
// The request list entry of slot s with the list in region A.
static constexpr uint32_t ufsSlotEntry (unsigned slot) { return 2 * slot; }
static constexpr uint32_t ufsSlotUtrdOffset (unsigned slot) { return 32 * ufsSlotEntry (slot); }
static constexpr bool ufsRangeFitsRead10 (uint64_t first, uint64_t blocks)
{
  return blocks && first <= 0xffffffffULL && blocks - 1 <= 0xffffffffULL - first;
}
static_assert (!ufsRangeFitsRead10 (0, 0) && ufsRangeFitsRead10 (0xffffffffULL, 1) &&
               !ufsRangeFitsRead10 (0xffffffffULL, 2) && !ufsRangeFitsRead10 (0x100000000ULL, 1) &&
               ufsRangeFitsRead10 (0, 0x100000000ULL) && !ufsRangeFitsRead10 (0, 0x100000001ULL),
               "READ(10) LBA/length bounds");
static_assert (kUcdOffset + kUcdStride <= kDataOffset, "slot 0 descriptor overlaps slot 0 data");
static_assert ((kUcdStride & 127) == 0 && (kDataOffset & kDmaGranuleMask) == 0 && (kRegionBDataOffset & kDmaGranuleMask) == 0,
               "UFS UCD and data region alignments");
static_assert (ufsSlotUcdOffset (kRegionSlots - 1) + kUcdStride <= kExtraDataOffset, "slot descriptors overlap data");
static_assert (ufsSlotUtrdOffset (kRegionSlots - 1) + 32 <= kUcdOffset, "request list overlaps slot 0's descriptor");
