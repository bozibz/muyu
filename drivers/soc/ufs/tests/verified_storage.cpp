// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for NativeUfsBlock::configureVerification() policy storage
// rounding, overflow guards, and key-page alignment on 4 KiB and 16 KiB kernels.
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

// Mirrors XNU round_page() and NativeUfs.cpp configureVerification():
//   const vm_size_t pageBytes = static_cast<vm_size_t> (PAGE_SIZE);
//   vm_size_t tableBytes = round_page (static_cast<vm_size_t> (manifestBytes));
//   if (tableBytes < manifestBytes || tableBytes > UINT64_MAX - pageBytes) return false;
//   verifiedStorageBytes = tableBytes + pageBytes;
static bool computePolicyStorage (uint64_t manifestBytes, size_t pageBytes,
                                  size_t *tableBytesOut, size_t *storageBytesOut)
{
  const size_t pageMask = pageBytes - 1;
  const size_t tableBytes = (static_cast<size_t> (manifestBytes) + pageMask) & ~pageMask;
  if (tableBytes < manifestBytes || tableBytes > UINT64_MAX - pageBytes) {
    return false;
  }
  *tableBytesOut = tableBytes;
  *storageBytesOut = tableBytes + pageBytes;
  return true;
}

// Legacy pre-PR#21 logic, kept only to assert the exact failure cases it missed on 16 KiB kernels.
static bool legacyPolicyStorage4k (uint64_t manifestBytes, size_t pageBytes,
                                   size_t *tableBytesOut, size_t *storageBytesOut)
{
  const size_t pageMask = pageBytes - 1;
  const size_t tableBytes = (static_cast<size_t> (manifestBytes) + pageMask) & ~pageMask;
  if (tableBytes < manifestBytes || tableBytes > UINT64_MAX - 4096) {
    return false;
  }
  *tableBytesOut = tableBytes;
  *storageBytesOut = tableBytes + 4096;
  return true;
}

struct Case {
  uint64_t manifestBytes;
  bool expectOk;
  size_t expectTable;
  size_t expectStorage;
};

static void checkProfile (size_t pageBytes, const Case *cases, size_t count)
{
  for (size_t i = 0; i < count; ++i) {
    const Case &c = cases[i];
    size_t tableBytes = 0xdeadbeef;
    size_t storageBytes = 0xdeadbeef;
    const bool ok = computePolicyStorage (c.manifestBytes, pageBytes, &tableBytes, &storageBytes);
    assert (ok == c.expectOk);
    if (!ok) {
      continue;
    }
    assert (tableBytes == c.expectTable);
    assert (storageBytes == c.expectStorage);
    assert (tableBytes >= c.manifestBytes);
    assert ((tableBytes % pageBytes) == 0);
    assert ((storageBytes % pageBytes) == 0);
    assert (storageBytes > tableBytes);
    assert (storageBytes - tableBytes == pageBytes);
  }
}

// Exercise synthetic kmem_alloc / key placement / mach_vm_protect / kmem_free alignment contracts.
static void checkMockAllocationContract (size_t pageBytes, size_t manifestBytes)
{
  size_t tableBytes = 0;
  size_t storageBytes = 0;
  assert (computePolicyStorage (manifestBytes, pageBytes, &tableBytes, &storageBytes));

  void *base = std::aligned_alloc (pageBytes, storageBytes);
  assert (base != nullptr);
  const uintptr_t addr = reinterpret_cast<uintptr_t> (base);
  assert ((addr % pageBytes) == 0);
  assert ((storageBytes % pageBytes) == 0);

  std::memset (base, 0xA5, manifestBytes);
  // Key starts at a page-aligned boundary immediately after tableBytes.
  uint8_t *key = static_cast<uint8_t *> (base) + tableBytes;
  assert ((reinterpret_cast<uintptr_t> (key) % pageBytes) == 0);
  static constexpr size_t kKeyBytes = 32;
  assert (pageBytes >= kKeyBytes);
  std::memset (key, 0x5A, kKeyBytes);
  // Verify the key page does not overlap the manifest bytes.
  assert (tableBytes >= manifestBytes);
  if (manifestBytes > 0) {
    assert (static_cast<uint8_t *> (base)[manifestBytes - 1] == 0xA5);
  }
  assert (key[0] == 0x5A && key[kKeyBytes - 1] == 0x5A);

  // mach_vm_protect(kernel_map, verifiedStorage, verifiedStorageBytes, TRUE, VM_PROT_READ)
  // requires both start address and length to be multiples of PAGE_SIZE.
  assert ((addr & (pageBytes - 1)) == 0);
  assert ((storageBytes & (pageBytes - 1)) == 0);

  std::free (base);
}

}  // namespace

int main ()
{
  static_assert (sizeof (size_t) == sizeof (uint64_t), "64-bit host expected for UINT64_MAX checks");

  const Case cases4k[] = {
    { 0,                 true,  0,                 4096 },
    { 4095,              true,  4096,              8192 },
    { 4096,              true,  4096,              8192 },
    { 4097,              true,  8192,              12288 },
    { 16383,             true,  16384,             20480 },
    { 16384,             true,  16384,             20480 },
    { 16385,             true,  20480,             24576 },
    { SIZE_MAX - 32767,  true,  SIZE_MAX - 32767,  SIZE_MAX - 28671 },
    { SIZE_MAX - 16383,  true,  SIZE_MAX - 16383,  SIZE_MAX - 12287 },
    { SIZE_MAX - 8191,   true,  SIZE_MAX - 8191,   SIZE_MAX - 4095 },
    { SIZE_MAX - 8190,   false, 0,                 0 },
    { SIZE_MAX - 4095,   false, 0,                 0 },
    { SIZE_MAX - 1,      false, 0,                 0 },
    { SIZE_MAX,          false, 0,                 0 },
  };
  checkProfile (4096, cases4k, sizeof (cases4k) / sizeof (cases4k[0]));

  const Case cases16k[] = {
    { 0,                 true,  0,                 16384 },
    { 4095,              true,  16384,             32768 },
    { 4096,              true,  16384,             32768 },
    { 4097,              true,  16384,             32768 },
    { 16383,             true,  16384,             32768 },
    { 16384,             true,  16384,             32768 },
    { 16385,             true,  32768,             49152 },
    { SIZE_MAX - 32767,  true,  SIZE_MAX - 32767,  SIZE_MAX - 16383 },
    { SIZE_MAX - 32766,  false, 0,                 0 },
    { SIZE_MAX - 16383,  false, 0,                 0 },
    { SIZE_MAX - 4095,   false, 0,                 0 },
    { SIZE_MAX - 1,      false, 0,                 0 },
    { SIZE_MAX,          false, 0,                 0 },
  };
  checkProfile (16384, cases16k, sizeof (cases16k) / sizeof (cases16k[0]));

  // Confirm legacy +4096 misaligns and fails to reject SIZE_MAX - 16383 on 16 KiB kernels.
  size_t legacyTable = 0, legacyStorage = 0;
  assert (legacyPolicyStorage4k (4096, 16384, &legacyTable, &legacyStorage));
  assert (legacyTable == 16384 && legacyStorage == 20480 && (legacyStorage % 16384) != 0);
  assert (legacyPolicyStorage4k (SIZE_MAX - 16383, 16384, &legacyTable, &legacyStorage));
  assert ((legacyStorage % 16384) != 0);

  // Confirm mock allocation, key-page placement, and protect alignment for non-overflow sizes.
  const std::vector<size_t> allocSizes = { 0, 1, 4095, 4096, 4097, 16383, 16384, 16385 };
  for (size_t sz : allocSizes) {
    checkMockAllocationContract (4096, sz);
    checkMockAllocationContract (16384, sz);
  }
  return 0;
}
