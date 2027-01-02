// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro @ 2438556c77c90c22c7b76e57eb8b40c44b35f1af, package/NativeRamBlock/PersistOverlay.h
// leozhang, 2026-11-18: video: dispose output surface references without stopping the task client
#pragma once
// Persistent overlay over a seeded sparse disk. The seed (the packed RAM disk the loader provides) stays the immutable base; the
// pages a running system changes are stored in a window of 4096-byte blocks on some other medium and put back on the next boot.
//
// Window layout (block = 4096 bytes, all integers little endian):
//   block 0                 header: bytes 0..63 "SHNGDATA", version 1, header bytes 64, page count, SHA-256 of the seed, generation
//                           (32 bit), crc32 of bytes 0..59; bytes 64..127 the extension (UniXNU-piano), all zero when absent:
//                           "SHNGEXT1", flags (32 bit), 0 (32 bit), pages the flatten wrote (64 bit), zeros, crc32 of bytes 0..59
//                           and 64..123 (extensionCrc)
//   blocks 1 .. B           presence bitmap, one bit per page of the disk, B = ceil(pages / 32768)
//   blocks B+1 .. B+pages   page i at B+1+i, valid only when its bit is set
// Persistence ordering:
//   - Write-through mode (writeRun with FUA ops): a run of pages is written with FUA first and the bitmap blocks that gained a bit
//     after it, both before the caller's write completes.
//   - Deferred write-back mode (markRangeDirty + syncDeferred): data pages are written cached (no FUA), bitmap bits are set in memory
//     with affected bitmap blocks tracked in dirtyBitmap, and no bitmap block is written to the medium until flush/suspend/shutdown,
//     where syncDeferred runs SYNCHRONIZE CACHE -> write dirty bitmap blocks -> SYNCHRONIZE CACHE.
// In both modes a bitmap bit on the medium never names a page that has not reached the medium. An overwrite of a page whose bit is
// already set changes only that page.
//
// Seed binding. A store is made against one seed (its digest in the header): a clear bit means "the seed's page". A header whose page
// count or seed digest differs is another seed's store (checkHeader 3). It is never applied, and (UniXNU-piano, the store guard) it is
// also KEPT: open() leaves it untouched and reports Kept, and the caller runs the disk volatile for that boot, unless the caller asks
// to replace it (data-store-replace) or to start over (sheng-data-reset). A blank (1) or damaged (2) window is initialised as before.
//
// Self-contained stores (kSelfContained, written by flatten()): every page the seed held is present in the window, so a clear bit
// means a zero page and the store no longer needs its seed: it is used with ANY seed of the same size (checkHeader 0). The flag lives
// in the extension, outside the first 64 bytes, which flatten() rewrites unchanged: a kernel without the extension sees a valid
// version 1 store for the seed it was flattened with (and reads exactly the same disk from it), and a torn header write can only lose
// the flag, never the store. The extension's CRC covers bytes 0..59 too, so it is void once anything rewrites the version 1 part.
//
// Ops: bool read(uint64_t block, uint32_t count, void *dst); bool write(uint64_t block, uint32_t count, const void *src);
//      bool sync();   (blocks are relative to the window; sync is only used while the header is made)
#include <stdint.h>
#include <string.h>

// Window binding (UniXNU-piano, 2026-11-13: the 27.3 line's second store): a store made with a binding (kBound,
// the window's absolute first LBA at bytes 88..95 of the extension) is resumed only by a kernel that opens it at that LBA and asks
// for it (data-store-lba=N); a kernel asking for a binding keeps every valid store that is not bound to its LBA (Kept, as another
// seed's), and makes its new stores bound. Without the request nothing changes: old stores, old kernels, byte for byte. A kernel
// without the binding reads a bound store as an ordinary one of its seed (it ignores the flag).
namespace persist {
constexpr uint32_t kBlock = 4096;
constexpr uint32_t kHeaderBytes = 64;
constexpr uint32_t kSelfContained = 1;   // extension flag: every seed page is in the window; a clear bit reads as zero
constexpr uint32_t kBound = 2;           // extension flag: the store belongs to the window at bytes 88..95's LBA

// zlib's crc32: crc32(b, n, crc32(a, m)) is the CRC of a followed by b.
inline uint32_t crc32 (const uint8_t *data, size_t bytes, uint32_t prior = 0)
{
  uint32_t crc = ~prior;
  for (size_t i = 0; i < bytes; ++i) {
    crc ^= data[i];
    for (unsigned bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1)));
  }
  return ~crc;
}
// The extension's CRC: bytes 0..59 and 64..123, so it is void once the version 1 part changes. (Not bytes 0..123: a CRC over a block
// that ends in its own CRC is a constant, so bytes 0..63 would add nothing.)
inline uint32_t extensionCrc (const uint8_t *block) { return crc32 (block + 64, 60, crc32 (block, 60)); }
inline void put32 (uint8_t *p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t (v >> (8 * i)); }
inline void put64 (uint8_t *p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = uint8_t (v >> (8 * i)); }
inline uint32_t get32 (const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; --i) v = (v << 8) | p[i]; return v; }
inline uint64_t get64 (const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; --i) v = (v << 8) | p[i]; return v; }
// The first 4 bytes of a seed digest as one number: what the console prints as 8 hex digits and data-store-replace=0x... names.
inline uint32_t seedTag (const uint8_t seed[32]) { return uint32_t (seed[0]) << 24 | uint32_t (seed[1]) << 16 | uint32_t (seed[2]) << 8 | seed[3]; }

inline uint64_t bitmapBlocks (uint64_t pages) { return (pages + 8ULL * kBlock - 1) / (8ULL * kBlock); }
inline uint64_t dirtyBitmapBytes (uint64_t pages) { return (bitmapBlocks (pages) + 7ULL) / 8ULL; }
inline uint64_t windowBlocks (uint64_t pages) { return 1 + bitmapBlocks (pages) + pages; }
inline uint64_t pageBlock (uint64_t pages, uint64_t index) { return 1 + bitmapBlocks (pages) + index; }

// flags 0: a plain version 1 header (bytes 64.. zero), byte for byte what every earlier kernel wrote.
inline void encodeHeader (uint8_t block[kBlock], uint64_t pages, const uint8_t seed[32], uint64_t generation, uint32_t flags = 0,
                          uint64_t flattened = 0, uint64_t boundLba = 0)
{
  if (boundLba) flags |= kBound;
  memset (block, 0, kBlock);
  memcpy (block, "SHNGDATA", 8);
  put32 (block + 8, 1);
  put32 (block + 12, kHeaderBytes);
  put64 (block + 16, pages);
  memcpy (block + 24, seed, 32);
  put32 (block + 56, uint32_t (generation));
  // The CRC covers the first 60 bytes (the generation included); bytes 60..63 hold it.
  put32 (block + 60, crc32 (block, 60));
  if (!flags) return;
  memcpy (block + 64, "SHNGEXT1", 8);
  put32 (block + 72, flags);
  put64 (block + 80, flattened);
  if (flags & kBound) put64 (block + 88, boundLba);
  put32 (block + 124, extensionCrc (block));
}

struct HeaderInfo {
  uint64_t pages = 0, generation = 0, flattened = 0, boundLba = 0;   // boundLba: 0 unless flags has kBound
  uint32_t flags = 0;              // 0 unless the extension is present and intact
  uint8_t seed[32] = {};
};
// 1 blank or foreign (no magic); 2 damaged (CRC, version, size); 0 a valid header, described in *info.
inline int parseHeader (const uint8_t block[kBlock], HeaderInfo *info)
{
  if (memcmp (block, "SHNGDATA", 8)) return 1;
  if (get32 (block + 8) != 1 || get32 (block + 12) != kHeaderBytes || get32 (block + 60) != crc32 (block, 60)) return 2;
  info->pages = get64 (block + 16);
  info->generation = get32 (block + 56);
  memcpy (info->seed, block + 24, 32);
  info->flags = 0;
  info->flattened = 0;
  info->boundLba = 0;
  if (!memcmp (block + 64, "SHNGEXT1", 8) && get32 (block + 124) == extensionCrc (block)) {
    info->flags = get32 (block + 72);
    info->flattened = get64 (block + 80);
    if (info->flags & kBound) info->boundLba = get64 (block + 88);
  }
  return 0;
}
// 0 valid and usable with this seed (made for it, or self-contained and of this size); 1 blank or foreign (no magic); 2 damaged
// (CRC, version, size); 3 valid but another seed's (or another size's), not self-contained.
inline int checkHeader (const uint8_t block[kBlock], uint64_t pages, const uint8_t seed[32], uint64_t *generation, uint32_t *flags = nullptr)
{
  HeaderInfo info;
  int base = parseHeader (block, &info);
  if (base) return base;
  if (generation) *generation = info.generation;
  if (flags) *flags = info.flags;
  if (info.pages != pages) return 3;
  if (memcmp (info.seed, seed, 32) && !(info.flags & kSelfContained)) return 3;
  return 0;
}

// Resumed: a valid store (this seed's, or self-contained). Fresh: initialised now (blank, damaged, or replaced on request).
// Blank: read-only open of a window that is not a valid store. Kept: another seed's store, left untouched (the caller runs volatile).
enum class Open { Resumed, Fresh, Blank, Failed, Kept };

struct Overlay {
  uint64_t pages = 0, generation = 0, present = 0, flattened = 0;
  uint8_t *bitmap = nullptr;       // bitmapBlocks(pages) * kBlock bytes, owned by the caller
  uint8_t *dirtyBitmap = nullptr;  // dirtyBitmapBytes(pages) bytes, owned by the caller (deferred write-back mode)
  bool readOnly = true, active = false;
  int header = -1;                 // checkHeader result at open
  uint32_t flags = 0;              // the header's extension flags
  bool selfContained = false;      // a clear bit reads as zero, not as the seed's page
  bool sameSeed = false;           // the header names this seed (and size)
  bool replaced = false;           // Fresh because a valid store of another seed (or this one) was replaced on request
  uint8_t storeSeed[32] = {};      // the seed digest in the header (zero when there is no valid header)
  uint64_t boundLba = 0;           // the window LBA the store is bound to (kBound), 0 when unbound
  bool boundElsewhere = false;     // open(bindLba): a valid store not bound to bindLba, kept as another seed's

  bool has (uint64_t i) const { return (__atomic_load_n (&bitmap[i >> 3], __ATOMIC_ACQUIRE) >> (i & 7)) & 1; }

  // Fast check whether every page in [first, first + count) has its presence bit set.
  bool hasRange (uint64_t first, uint64_t count) const
  {
    if (!bitmap || !count || first >= pages || count > pages - first) return false;
    uint64_t i = first;
    const uint64_t end = first + count;
    if (i & 7ULL) {
      const uint8_t b = __atomic_load_n (&bitmap[i >> 3], __ATOMIC_ACQUIRE);
      const unsigned startBit = static_cast<unsigned> (i & 7ULL);
      const unsigned bits = static_cast<unsigned> ((end - i) < (8ULL - startBit) ? (end - i) : (8ULL - startBit));
      const uint8_t mask = static_cast<uint8_t> (((1U << bits) - 1U) << startBit);
      if ((b & mask) != mask) return false;
      i += bits;
    }
    while (i + 8ULL <= end) {
      if (__atomic_load_n (&bitmap[i >> 3], __ATOMIC_ACQUIRE) != 0xffU) return false;
      i += 8ULL;
    }
    if (i < end) {
      const uint8_t b = __atomic_load_n (&bitmap[i >> 3], __ATOMIC_ACQUIRE);
      const unsigned bits = static_cast<unsigned> (end - i);
      const uint8_t mask = static_cast<uint8_t> ((1U << bits) - 1U);
      if ((b & mask) != mask) return false;
    }
    return true;
  }

  void setDirtyBitmap (uint8_t *dirty)
  {
    dirtyBitmap = dirty;
    if (dirtyBitmap && pages) memset (dirtyBitmap, 0, dirtyBitmapBytes (pages));
  }

  bool hasDirtyBitmap () const
  {
    if (!dirtyBitmap || !pages) return false;
    const uint64_t n = dirtyBitmapBytes (pages);
    for (uint64_t i = 0; i < n; ++i) if (dirtyBitmap[i]) return true;
    return false;
  }

  // `ro`: never write; a stale or blank window is reported (Blank) and left alone. Otherwise a blank or damaged window is
  // initialised: bitmap first, header last, so a tear leaves no valid header. Another seed's valid store is Kept unless `discard`
  // (start over whatever the store holds: sheng-data-reset) or `replace` asks for it: 1 replaces any other seed's store, any other
  // nonzero value only the store whose seedTag it is (data-store-replace=0x<8 hex>).
  // `bindLba` (data-store-lba): this window's LBA; a valid store bound elsewhere or not bound is Kept (as header 3), a new store is
  // bound to it. 0: no binding asked for, every store as before.
  template <class Ops> Open open (Ops &ops, uint64_t pageCount, const uint8_t seed[32], bool ro, uint8_t *bits, bool discard = false,
                                  uint32_t replace = 0, uint64_t bindLba = 0)
  {
    pages = pageCount; bitmap = bits; readOnly = ro; present = 0; active = false;
    if (dirtyBitmap && pageCount) memset (dirtyBitmap, 0, dirtyBitmapBytes (pageCount));
    flags = 0; flattened = 0; selfContained = sameSeed = replaced = boundElsewhere = false; generation = 0; boundLba = 0;
    memset (storeSeed, 0, sizeof storeSeed);
    uint64_t bb = bitmapBlocks (pages);
    // A kernel stack is 16 KiB: the bitmap's first block holds the header until the bitmap itself is needed.
    if (!pages || !bitmap || !ops.read (0, 1, bitmap)) return Open::Failed;
    HeaderInfo info;
    header = parseHeader (bitmap, &info);
    if (!header) {
      generation = info.generation;
      flags = info.flags;
      flattened = info.flattened;
      memcpy (storeSeed, info.seed, 32);
      sameSeed = info.pages == pages && !memcmp (info.seed, seed, 32);
      header = checkHeader (bitmap, pages, seed, nullptr);
      boundLba = info.boundLba;
      if (bindLba && boundLba != bindLba) {   // another window's store (or one made without a binding): never used here
        boundElsewhere = true;
        header = 3;
      }
      selfContained = header == 0 && (flags & kSelfContained);
    }
    const bool replaceIt = replace == 1 || (replace && replace == seedTag (storeSeed));
    const bool startOver = !ro && header != 1 && header != 2 && (discard || (header == 3 && replaceIt));
    if (header == 0 && !startOver) {
      for (uint64_t b = 0; b < bb; ++b) if (!ops.read (1 + b, 1, bitmap + b * kBlock)) return Open::Failed;
      // Bits past the last page must be clear, or the loader would read blocks outside the window.
      for (uint64_t i = pages; i < bb * 8ULL * kBlock; ++i) if (has (i)) return Open::Failed;
      for (uint64_t i = 0; i < pages; ++i) present += has (i);
      active = true;
      return Open::Resumed;
    }
    if (header == 3 && !startOver) {
      // Another seed's store: never applied, nothing written. Its bitmap is only read to report how many pages it holds (present),
      // so a later boot can show that the store is unchanged; then it is cleared again.
      bool counted = info.pages == pages;
      for (uint64_t b = 0; b < bb && counted; ++b) counted = ops.read (1 + b, 1, bitmap + b * kBlock);
      for (uint64_t i = 0; counted && i < pages; ++i) present += has (i);
      memset (bitmap, 0, bb * kBlock);
      return Open::Kept;
    }
    memset (bitmap, 0, bb * kBlock);
    if (ro) return Open::Blank;
    for (uint64_t b = 0; b < bb; ++b) if (!ops.write (1 + b, 1, bitmap)) return Open::Failed;
    if (!ops.sync ()) return Open::Failed;
    generation = (header == 3 || header == 0) ? generation + 1 : 1;
    replaced = startOver;
    encodeHeader (bitmap, pages, seed, generation, 0, 0, bindLba);
    const bool wroteHeader = ops.write (0, 1, bitmap) && ops.sync ();
    memset (bitmap, 0, kBlock);
    if (!wroteHeader) return Open::Failed;
    flags = bindLba ? kBound : 0; flattened = 0; selfContained = false; sameSeed = true; boundLba = bindLba; boundElsewhere = false;
    memcpy (storeSeed, seed, 32);
    active = true;
    return Open::Fresh;
  }

  // Calls load(index, page) for every present page, in order, reading runs of up to maxRun consecutive present pages with one
  // read into scratch (maxRun * kBlock bytes). Stops at the first failure.
  template <class Ops, class Load> bool forEachPresent (Ops &ops, Load &load, uint8_t *scratch, uint32_t maxRun)
  {
    if (!maxRun) return false;
    for (uint64_t i = 0; i < pages;) {
      if (!has (i)) { ++i; continue; }
      uint32_t n = 1;
      while (n < maxRun && i + n < pages && has (i + n)) ++n;
      if (!ops.read (pageBlock (pages, i), n, scratch)) return false;
      for (uint32_t k = 0; k < n; ++k) if (!load (i + k, scratch + (uint64_t) k * kBlock)) return false;
      i += n;
    }
    return true;
  }

  // Marks pages [index, index + count) present in the in-memory bitmap and records dirty bitmap blocks
  // without issuing any medium bitmap write. Call syncDeferred() at flush/suspend/shutdown to persist
  // cached data and dirty bitmap blocks in order. Caller serializes with a bitmap lock.
  bool markRangeDirty (uint64_t index, uint32_t count)
  {
    if (readOnly || !active || !dirtyBitmap || !count || index >= pages || count > pages - index) return false;
    uint64_t added = 0;
    for (uint64_t i = index; i < index + count; ++i) {
      const uint8_t mask = static_cast<uint8_t> (1U << (i & 7));
      if (!(__atomic_fetch_or (&bitmap[i >> 3], mask, __ATOMIC_RELEASE) & mask)) {
        ++added;
        const uint64_t b = i / (8ULL * kBlock);
        dirtyBitmap[b >> 3] |= static_cast<uint8_t> (1U << (b & 7));
      }
    }
    if (added) __atomic_fetch_add (&present, added, __ATOMIC_RELAXED);
    return true;
  }

  // Persists write-back data and dirty bitmap blocks in crash-safe order:
  //   1. ops.sync()  — flush all cached data writes to non-volatile medium;
  //   2. write every dirty bitmap block (coalescing contiguous runs up to 256 blocks = 1 MiB);
  //   3. ops.sync()  — flush written bitmap blocks to non-volatile medium, then clear dirty marks.
  // If no bitmap block is dirty, step 1 alone suffices. On any failure dirty marks stay set.
  // Caller must drain concurrent writers (BlockBarrier) and hold the bitmap lock.
  template <class Ops> bool syncDeferred (Ops &ops)
  {
    if (readOnly || !active) return false;
    if (!ops.sync ()) return false;
    if (!dirtyBitmap) return true;
    const uint64_t bb = bitmapBlocks (pages);
    bool wroteBitmap = false;
    for (uint64_t b = 0; b < bb;) {
      if (!((dirtyBitmap[b >> 3] >> (b & 7)) & 1)) { ++b; continue; }
      uint32_t run = 1;
      while (b + run < bb && run < 256 && ((dirtyBitmap[(b + run) >> 3] >> ((b + run) & 7)) & 1)) ++run;
      if (!ops.write (1 + b, run, bitmap + b * kBlock)) return false;
      wroteBitmap = true;
      b += run;
    }
    if (wroteBitmap) {
      if (!ops.sync ()) return false;
      memset (dirtyBitmap, 0, dirtyBitmapBytes (pages));
    }
    return true;
  }

  // Marks pages [index, index + count) present in the bitmap and writes any newly dirty bitmap blocks.
  // For write-through (FUA) paths where page data is already durable on the medium before this call.
  // Caller must serialize concurrent calls with a bitmap lock.
  template <class Ops> bool publishRange (Ops &ops, uint64_t index, uint32_t count)
  {
    if (readOnly || !active || !count || index >= pages || count > pages - index) return false;
    uint64_t firstBlock = ~0ULL, lastBlock = 0;
    for (uint64_t i = index; i < index + count; ++i) {
      if (has (i)) continue;
      uint64_t b = i / (8ULL * kBlock);
      if (firstBlock == ~0ULL) firstBlock = b;
      lastBlock = b;
    }
    if (firstBlock == ~0ULL) return true;
    uint64_t added = 0;
    for (uint64_t i = index; i < index + count; ++i) {
      const uint8_t mask = static_cast<uint8_t> (1U << (i & 7));
      if (!(__atomic_fetch_or (&bitmap[i >> 3], mask, __ATOMIC_RELEASE) & mask)) ++added;
    }
    __atomic_fetch_add (&present, added, __ATOMIC_RELAXED);
    for (uint64_t b = firstBlock; b <= lastBlock; ++b) if (!ops.write (1 + b, 1, bitmap + b * kBlock)) return false;
    return true;
  }

  // Writes `count` consecutive pages starting at `index` (count * kBlock bytes at data), syncs them durable on the medium,
  // then writes the bitmap blocks that gained a bit so power loss can never persist bitmap ahead of data.
  // On false the run may be partly on the medium but no bit names a page that is not; the caller must stop using the overlay.
  template <class Ops> bool writeRun (Ops &ops, uint64_t index, uint32_t count, const void *data)
  {
    if (readOnly || !active || !count || index >= pages || count > pages - index) return false;
    if (!ops.write (pageBlock (pages, index), count, data)) return false;
    if (!ops.sync ()) return false;
    return publishRange (ops, index, count);
  }
  template <class Ops> bool writePage (Ops &ops, uint64_t index, const void *page) { return writeRun (ops, index, 1, page); }

  // data-store-flatten: makes this seed's store self-contained. Every page the seed holds (seed.find(i) non-null: its nonzero pages)
  // whose bit is clear is written into the window with its bit, in runs of up to stagePages through writeRun (pages, then the bitmap
  // blocks that gained bits, each run durable before the next), so the disk reads the same at every point of the pass. When every
  // seed page is present the header is rewritten with kSelfContained, last; its first 64 bytes are the ones already on the medium.
  // A cut anywhere leaves a valid store of this seed with more pages present; the next flatten skips them and finishes.
  // `stage`: stagePages (at least 2) * kBlock bytes, also used for the header blocks.
  // Returns 1 done (the store is self-contained, *written pages written now), 0 nothing to do (not this seed's store, read-only, or
  // already self-contained: *written 0), -1 a store error (stop writing; the store stays valid for this seed).
  template <class Ops, class Seed> int flatten (Ops &ops, const Seed &seed, uint8_t *stage, uint32_t stagePages, uint64_t *written)
  {
    *written = 0;
    if (readOnly || !active || !sameSeed || selfContained || stagePages < 2) return 0;
    for (uint64_t i = 0; i < pages;) {
      if (has (i) || !seed.find (i)) { ++i; continue; }
      uint32_t n = 0;
      while (n < stagePages && i + n < pages && !has (i + n)) {
        const uint8_t *page = seed.find (i + n);
        if (!page) break;
        memcpy (stage + (uint64_t) n * kBlock, page, kBlock);
        ++n;
      }
      if (!writeRun (ops, i, n, stage)) return -1;
      *written += n;
      i += n;
    }
    for (uint64_t i = 0; i < pages; ++i) if (!has (i) && seed.find (i)) return -1;   // never claim what is not there
    uint8_t *now = stage, *block = stage + kBlock;           // the run buffer (no 8 KiB on the kernel stack)
    if (!ops.read (0, 1, now)) return -1;
    encodeHeader (block, pages, storeSeed, generation);
    if (memcmp (now, block, kHeaderBytes)) return -1;        // the header on the medium is not the one this store was opened with
    encodeHeader (block, pages, storeSeed, generation, flags | kSelfContained, flattened + *written, boundLba);
    if (!ops.write (0, 1, block) || !ops.sync ()) return -1;
    flags |= kSelfContained;
    flattened += *written;
    selfContained = true;
    return 1;
  }
};
}  // namespace persist
