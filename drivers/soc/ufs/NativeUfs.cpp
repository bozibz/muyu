// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro @ 2438556c77c90c22c7b76e57eb8b40c44b35f1af, package/NativeUfs/NativeUfs.cpp
// leozhang, 2026-11-18: video: dispose output surface references without stopping the task client
// SM8750 UFS root image windows. Hardware access is enabled by native-ufs-root=1.
#include <IOKit/IOService.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <libkern/crypto/sha2.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
/* Newer XNU keeps the kernel memory and map protection interfaces in these headers. */
#if __has_include(<vm/vm_kern_xnu.h>)
#include <vm/vm_kern_xnu.h>
#endif
#include <mach/mach_vm.h>
#include <sys/param.h>
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK   // UniXNU-piano: the development build needs neither
#include "verified_root.h"
#include "VerifiedBlockPolicy.h"

#endif
extern "C" {
extern const struct vr_crypto vr_xnu_crypto;
extern const uint8_t verified_root_key[];
}
#endif
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSIterator.h>
#include <IOKit/IOBSD.h>
#if defined(NATIVE_UFS_UNVERIFIED_ROOT) && NATIVE_UFS_UNVERIFIED_ROOT && !(defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK)
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSUnserialize.h>
#include <uuid/uuid.h>
#endif

#include "../../common/block-io/DiskIdentity.h"
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <kern/sched_prim.h>
#if __has_include(<kern/ast.h>)
extern "C" {
#include <kern/ast.h>
}
#define NATIVE_UFS_HAVE_AST 1
#endif
#include <machine/machine_routines.h>
#include <IOKit/IOLib.h>
#include <MuyuConfig.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include <stdarg.h>
#include <LogLine.h>
#include <Sm8750PowerContract.h>   // UniXNU-piano: native-ufs-suspend=1 (RootPower.h)
#include "Muyu.h"
#include "UfsPhyCold.h"
#include "UfsSleepClocks.h"
#include "RootDiagnostics.h"
#include "RootUnmap.h"
#include "TransferPoll.h"
#include "CompletionWait.h"
#include "UfsAsyncQueue.h"
#include "UfsCpuQos.h"
#include "UfsLinkPolicy.h"
#include "UfsBusVote.h"
#include "UfsReset.h"
#include "UfsRetryQueue.h"
#include "SmmuTakeover.h"
#include <Sm8750SmmuLock.h>
#include "../../../boot/guard/boot_guard.h"
#include "../../../boot/guard/nvram_layout.h"
#include "../../../boot/guard/trial_boot.h"
#include "WriteRangePolicy.h"

// Fixed UFS DMA / SMMU device page granule (4 KiB), distinct from CPU VM page size
// (kept pinned at 4 KiB until TGran16 probing is completed on hardware).
constexpr uint32_t kUfsDmaGranule = 4096u;
constexpr uint32_t kUfsDmaGranuleMask = kUfsDmaGranule - 1u;
static_assert (kUfsDmaGranule == 4096u && kUfsDmaGranuleMask == 4095u && kUfsDmaGranule == kUfsIommuGranule,
               "UFS DMA/SMMU granule must remain 4 KiB");

extern "C" {
extern unsigned long gPhysBase, gPhysSize;
int piano_cpuidle_latency_hold (uint32_t max_exit_us);
void piano_cpuidle_latency_release (int handle);
void dcache_incoherent_io_flush64 (addr64_t pa, unsigned int count, unsigned int remaining, unsigned int *res);
void dcache_incoherent_io_store64 (addr64_t pa, unsigned int count, unsigned int remaining, unsigned int *res);
}

static UfsRootDiagnostics gRootDiagnostic;
// UniXNU-piano: every bring-up stage also goes to the console (the native-run log mailbox), so a stall shows where it is.
static inline void rootStage (const char *stage)
{
  gRootDiagnostic.stage = stage;
  IOLog ("NativeUfs: stage %s\n", stage);
}

static bool gRootDiagnosticEnabled;
static void rootDiagnosticFailure (const char *reason);
// Wave 3 default-OFF runtime/boot-arg gates (parsed via MuyuConfig::get under /arm-io/ufs):
//   native-ufs-recover=1       enable UfsReset.h host reset/restore recovery engine (default 0: quarantine-only)
//   native-ufs-ah8=1           enable 150 ms runtime Auto-Hibern8 (AHIT 0xc96) + UHES/UHXS recovery (requires native-ufs-recover=1)
//   native-ufs-coherent-dma=1  upgrade SMMU CBAR to 0x1f300 and replace per-I/O cache maintenance with dmb oshst/oshld
//   native-ufs-esp=1           publish bounded macos_esp ("Native ESP Media") and read-only macos_nvram DBGC log ("Native NVRAM Log Media")
static bool gRecoverEnabled = false;
static bool gAh8Enabled = false;
static bool gCoherentDma = false;
static uint32_t gEspArg = 0;
static uint32_t gGear5Arg = 0;
static uint32_t gWbArg = 0;
static uint32_t gBusKbpsArg = 0;
static ufs_link::UfsLinkState gNegotiatedLink;
static ufs_link::UfsWbState gNegotiatedWb;
static char gLinkSummary[192] = {};

extern "C" {
// Optional passive observer; absent in ordinary builds. It may run while a
// window lock is held, so its contract forbids blocking or transport access.
#if defined(NATIVE_UFS_SOURCE_API) && NATIVE_UFS_SOURCE_API
// The source runtime archive carries a weak no-op definition; a weak
// reference here would become an unresolved pointer-auth import instead.
void boot_progress_poll (void);
#else
void boot_progress_poll (void) __attribute__((weak));
#endif
volatile uint32_t native_ufs_probe_calls = 0;
volatile uint32_t native_ufs_matched = 0;
volatile uint32_t native_ufs_probe_requested = 0;
volatile uint32_t native_ufs_mapped = 0;
volatile uint32_t native_ufs_status = 0;
// Root start: 1 entered, 2 host up, 3 layout found; the last soft-failure reason (a static string), for the boot page.
volatile uint32_t native_ufs_root_step = 0;
const char *volatile native_ufs_root_failure = nullptr;
volatile uint32_t native_ufs_cap = 0;
volatile uint32_t native_ufs_version = 0;
volatile uint32_t native_ufs_hcs = 0;
volatile uint32_t native_ufs_hce = 0;
volatile uint32_t native_ufs_utrl_ready = 0;
volatile uint32_t native_ufs_uic_status = 0;
volatile uint32_t native_ufs_uic_result = 0;
}

// UniXNU-piano: outside NATIVE_VERIFIED_BLOCK, the read path uses these in both builds.
// Time spent hashing/verifying and reading from the UFS transport, in generic-timer ticks (diagnostic only).
volatile uint64_t native_ufs_verify_ticks = 0, native_ufs_read_ticks = 0;
static inline uint64_t timerTicks (void) {uint64_t v; __asm__ volatile ("isb\n\tmrs %0, cntpct_el0" : "=r" (v)); return v;}

#include "../../common/block-io/BlockIOQueue.h"
namespace {
#include "RootTransportLayout.h"
}
static_assert (kUfsDmaGranule == kDmaGranule, "UFS transport DMA granule mismatch");
class NativeUfsBlock;
class NativeUfs : public IOService {
  OSDeclareDefaultStructors (NativeUfs)
  bool startRoot (IOService *provider);
  bool fPowerJoined = false;   // UniXNU-piano: in the power tree (native-ufs-suspend=1, RootPower.h)
  bool fPowerSeenOn = false;   // the first setPowerState(on) came (an off before it is no system sleep)
  void joinPower (void);
public:
  BlockIOQueue<NativeUfsBlock, kSlots, false> reads = {};
  void free () override;
  IOService *probe (IOService *provider, SInt32 *score) override;
  bool start (IOService *provider) override;
  void stop (IOService *provider) override;
  void systemWillShutdown (IOOptionBits specifier) override;
  IOReturn setPowerState (unsigned long state, IOService *device) override;
  void cancelSleep (void);   // UniXNU-piano: native-ufs-suspend-cancel=1 (RootPower.h ufsCancelWanted)
};

OSDefineMetaClassAndStructors (NativeUfs, IOService)

static uint32_t read32 (uintptr_t base, unsigned offset)
{
  return *reinterpret_cast<volatile uint32_t *> (base + offset);
}

static void write32 (uintptr_t base, unsigned offset, uint32_t value)
{
  *reinterpret_cast<volatile uint32_t *> (base + offset) = value;
}

static bool contains (const char *data, size_t length, const char *needle)
{
  size_t wanted = 0;
  while (needle[wanted]) {
    wanted++;
  }
  for (size_t at = 0; at + wanted <= length; at++) {
    size_t index = 0;
    while (index < wanted && data[at + index] == needle[index]) {
      index++;
    }
    if (index == wanted) {
      return true;
    }
  }
  return false;
}

IOService *NativeUfs::probe (IOService *provider, SInt32 *score)
{
  native_ufs_probe_calls = native_ufs_probe_calls + 1;
  if (OSDynamicCast (IOPlatformExpertDevice, provider)) {
    // Second personality (KernelConfigTables: IOMatchCategory NativeUfsRoot): attaches to the
    // root device, which starts before the platform expert publishes IOResources, so the
    // hardware probes run before the original AMFI (whose start panics without a PMGR).
    native_ufs_matched = 1;
    if (score) {
      *score = 500;
    }
    return this;
  }
  OSObject *property = provider->getProperty ("compatible");
  OSData *data = OSDynamicCast (OSData, property);
  OSString *string = OSDynamicCast (OSString, property);
  bool match = false;
  if (data) {
    const char *text = static_cast<const char *> (data->getBytesNoCopy ());
    match = text && contains (text, data->getLength (), "qcom,sm8750-ufshc");
  } else if (string) {
    const char *text = string->getCStringNoCopy ();
    match = text && contains (text, string->getLength (), "qcom,sm8750-ufshc");
  }
  if (!match) {
    return nullptr;
  }
  native_ufs_matched = 1;
  if (score) {
    *score = 1000;
  }
  return this;
}

static uintptr_t mapPhys (uint64_t phys, uint64_t length, OSSharedPtr<IOMemoryMap> &keep)
{
  IODeviceMemory *memory = IODeviceMemory::withRange (phys, length);
  if (!memory) {
    return 0;
  }
  keep = OSSharedPtr<IOMemoryMap> (memory->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  memory->release ();
  return keep ? static_cast<uintptr_t> (keep->getVirtualAddress ()) : 0;
}

static void cacheClean (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc cvac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

// Origin: https://github.com/xuqian-git/UniXNU-erhai @ c18858bb442308cd6ed5dcf8539fb82e8ecb8fb1, drivers/NativeUfs/NativeUfs.cpp
// qian, 2026-10-23: NativeUfs: erhai UFS reads work (identity stage-1 SMMU context, Hibern8 exit)
static void configureStorageStream (uint16_t stream, OSSharedPtr<IOMemoryMap> &keep, uint32_t *report,
                              uint64_t dma, uint64_t bytes)
{
  uintptr_t smmu = mapPhys (UFS_SMMU_BASE, UFS_SMMU_SIZE, keep);
  if (!smmu) {
    panic ("NATIVE_UFS smmu: map failed");
  }
  static IOBufferMemoryDescriptor *table;
  if (!table) {
    table = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone), 8192, kUfsIommuGranule);
  }
  uint64_t *entry = table ? static_cast<uint64_t *> (table->getBytesNoCopy ()) : nullptr;
  IOByteCount contiguous = 0;
  uint64_t tablePhys = table ? table->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone) : 0;
  if (contiguous < 8192 || !entry || !tablePhys || (tablePhys & kUfsDmaGranuleMask)) {
    panic ("NATIVE_UFS smmu: identity table allocation");
  }
  // Hardware 2026-10-23: a single level-1 page with T0SZ for the 36-bit IDR2.IAS faulted
  // (FSR TF, FSYNR0.PLVL=0): the walk really starts at level 0. Page 0 therefore works as
  // either: entry 0 is a table pointing at page 1 (level 0 reading: 0..512 GiB), entries
  // 1.. are 1 GiB blocks (level 1 reading; DMA never sits in the first GiB). Page 1 holds
  // the 512 level-1 blocks. Block: AttrIndx 0 (write-back), AP=01, inner shareable, AF.
  constexpr uint64_t block = 0x741;
  for (unsigned index = 0; index < 512; index++) {
    entry[index] = index ? ((uint64_t (index) << 30) | block) : ((tablePhys + kUfsIommuGranule) | 3);
    entry[512 + index] = (uint64_t (index) << 30) | block;
  }
  cacheClean (entry, 8192);

  unsigned index = 0, bank = 0;
  uint32_t cbar = 0, sctlr = 0;
  {
    Sm8750AppsSmmuGuard smmuGuard (0x55465330u);
    if (!smmuGuard.held) {
      panic ("NATIVE_UFS smmu: apps SMMU lock timeout (owner=%#x)",
             __atomic_load_n (&sm8750_apps_smmu_owner, __ATOMIC_ACQUIRE));
    }
    UfsSmmuPlan plan = planUfsSmmu (stream, dma, bytes, [smmu](unsigned offset) { return read32 (smmu, offset); });
    gRootDiagnostic.smmuId1 = read32 (smmu, 0x24);
    gRootDiagnostic.smmuId2 = read32 (smmu, 0x28);
    gRootDiagnostic.smmuSlot = plan.slot;
    if (plan.error) {
      gRootDiagnostic.stage = "SMMU planning";
      gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnNotReady);
      gRootDiagnostic.smr = plan.smr; gRootDiagnostic.s2cr = plan.s2cr;
      rootDiagnosticFailure (plan.error);
      panic ("NATIVE_UFS smmu: %s slot=%u smr=%x s2cr=%x idr0=%x idr1=%x idr2=%x", plan.error, plan.slot, plan.smr, plan.s2cr,
             read32 (smmu, 0x20), gRootDiagnostic.smmuId1, gRootDiagnostic.smmuId2);
    }
    bank = plan.bank;
    index = plan.slot;
    uintptr_t cb = smmu + (plan.pages + bank) * kUfsIommuGranule;
    auto readGr = [smmu](unsigned offset) { return read32 (smmu, offset); };
    auto writeGr = [smmu](unsigned offset, uint32_t value) {
      write32 (smmu, offset, value);
      __asm__ volatile ("dsb sy" ::: "memory");
    };
    const char *failure = prepareUfsContext (plan, readGr, writeGr);
    if (!failure && gCoherentDma) failure = prepareUfsCoherentCbar (plan, readGr, writeGr);
    cbar = readGr (0x1000 + 4 * bank);
    sctlr = read32 (cb, 0);
    gRootDiagnostic.cbar = cbar;
    gRootDiagnostic.cba2r = readGr (0x1800 + 4 * bank);
    if (failure) {
      gRootDiagnostic.stage = "SMMU readback";
      gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnNotReady);
      rootDiagnosticFailure (failure);
      panic ("NATIVE_UFS smmu: %s idx=%u bank=%u cbar=%x cba2r=%x", failure, index, bank,
             cbar, gRootDiagnostic.cba2r);
    }
    unsigned ias = ufsSmmuAddressBits (read32 (smmu, 0x28) & 15);
    if (ias < 32 || ias > 39) {
      panic ("NATIVE_UFS smmu: identity map needs 32..39-bit input, idr2=%x", read32 (smmu, 0x28));
    }
    auto put = [cb] (unsigned offset, uint32_t value) {
      write32 (cb, offset, value);
      __asm__ volatile ("dsb sy" ::: "memory");
    };
    put (0x0, 0);                                         // SCTLR off while programming
    // TCR2: PASize = IDR2.OAS, SEP = upstream (7). Hardware 2026-10-23: with SEP=0 (sign bit 31)
    // the DMA address 0x8c806a000 was taken as a TTBR1 address and faulted at level 0 (EPD1).
    put (0x10, ((read32 (smmu, 0x28) >> 4) & 7) | (7U << 15));
    const uint32_t ttbr0Lo = static_cast<uint32_t> (tablePhys);
    const uint32_t ttbr0Hi = ufsSmmuTtbr0Hi (tablePhys, bank);
    const uint32_t ttbr1Hi = ufsSmmuTtbr1Hi (bank);
    put (0x20, ttbr0Lo);                                  // TTBR0, 8-bit ASID = bank (TCR2.AS=0)
    put (0x24, ttbr0Hi);
    put (0x28, 0);
    put (0x2c, ttbr1Hi);
    constexpr uint32_t kUfsSmmuTcrFlags = (1U << 8) | (1U << 10) | (3U << 12) | (0U << 14) | (1U << 23);  // WB walks, IS, TG0=4K, EPD1
    static_assert ((kUfsSmmuTcrFlags & (3U << 14)) == 0U, "UFS SMMU TCR TG0 must select 4 KiB granule");
    uint32_t tcr = (64 - ias) | kUfsSmmuTcrFlags;  // T0SZ, WB walks, IS, 4K, EPD1
    put (0x30, tcr);
    put (0x34, 0);
    put (0x38, 0x0444ff);                                 // MAIR0: attr0 WB, attr1 NC, attr2 device
    put (0x3c, 0);
    put (0x58, read32 (cb, 0x58));                        // clear stale FSR
    put (0x618, ~0U);                                       // TLBIALL
    put (0x7f0, ~0U);                                       // TLBSYNC
    for (unsigned loops = 0; (read32 (cb, 0x7f4) & 1) && loops < 100000; loops++) IODelay (1);
    if (read32 (cb, 0x7f4) & 1) panic ("NATIVE_UFS: context TLB sync timeout");
    put (0x0, 0x67);                                      // M | TRE | AFE | CFRE | CFIE, faults terminate
    sctlr = read32 (cb, 0x0);
    if (sctlr != 0x67 || read32 (cb, 0x30) != tcr || read32 (cb, 0x20) != ttbr0Lo ||
        read32 (cb, 0x24) != ttbr0Hi || read32 (cb, 0x2c) != ttbr1Hi) {
      panic ("NATIVE_UFS smmu: identity context readback sctlr=%x tcr=%x ttbr0=%x/%x ttbr1hi=%x",
             sctlr, read32 (cb, 0x30), read32 (cb, 0x20), read32 (cb, 0x24), read32 (cb, 0x2c));
    }
    gRootDiagnostic.sctlr = sctlr;
    failure = attachUfsStream (plan, stream, readGr, writeGr);
    if (failure) panic ("NATIVE_UFS smmu: %s slot=%u bank=%u", failure, index, bank);
    // Complete the firmware-to-driver translation handoff before restarting UFS.
    writeGr (0x68, ~0U); // TLBIALLNSNH
    writeGr (0x70, ~0U); // sTLBGSYNC (Qualcomm requires a non-WZR write)
    uint64_t deadline;
    clock_interval_to_deadline (100, kMillisecondScale, &deadline);
    while (readGr (0x74) & 1) {
      if (mach_absolute_time () >= deadline) panic ("NATIVE_UFS smmu: global TLB sync timeout");
    }
    gRootDiagnostic.smr = readGr (0x800 + 4 * index);
    gRootDiagnostic.s2cr = readGr (0xc00 + 4 * index);
  }
  IOLog ("NativeUfs: stage-1 active SID=%x slot=%u bank=%u asid=%u cbar=%x sctlr=%x coherent-dma=%u\n",
         stream, index, bank, ufsSmmuAsid (bank), cbar, sctlr, gCoherentDma ? 1U : 0U);
  report[0] = index | (bank << 16);
  report[1] = cbar;
  report[2] = sctlr;
}

namespace {

struct UfsHost {
  OSSharedPtr<IOMemoryMap> hcMap, smmuMap;
  uintptr_t hc;
  IOBufferMemoryDescriptor *dma;
  uint8_t *virt;
  uint64_t phys;
  uint32_t dmaBytes;
  IOLock *lock;   // the command slot pool's (RootCommands.h)
  bool ready;
  bool poisoned = false;
  uintptr_t smmu = 0, cb = 0;
};
UfsHost gHost = { OSSharedPtr<IOMemoryMap> (), OSSharedPtr<IOMemoryMap> (), 0, nullptr, nullptr, 0, 0, nullptr, false };
static UfsSlotDiagnostic gSlotDiag[kSlots];
// Command slots in use (1 to kSlots), for the log.
extern "C" volatile uint32_t native_ufs_slots = 0;

static IOReturn recordTransport (IOReturn result, uint32_t ocs, unsigned slotIndex = kSlots)
{
  if (slotIndex < kSlots) {
    gSlotDiag[slotIndex].result = static_cast<uint32_t> (result);
    gSlotDiag[slotIndex].ocs = ocs;
    if (result != kIOReturnSuccess) {
      ufsDiagPublishSlot (gRootDiagnostic, gSlotDiag[slotIndex]);
    }
  } else {
    ufsDiagStore (gRootDiagnostic.result, static_cast<uint32_t> (result));
    ufsDiagStore (gRootDiagnostic.ocs, ocs);
  }
  if (result != kIOReturnSuccess && gRootDiagnosticEnabled) {
    // Read only the already mapped HC's status/registers used by this driver.
    ufsDiagStore (gRootDiagnostic.hcs, read32 (gHost.hc, 0x30));
    ufsDiagStore (gRootDiagnostic.hce, read32 (gHost.hc, 0x34));
    ufsDiagStore (gRootDiagnostic.doorbell, read32 (gHost.hc, 0x58));
    ufsDiagStore (gRootDiagnostic.interrupt, read32 (gHost.hc, 0x20));
    ufsDiagStore (gRootDiagnostic.list, uint64_t (read32 (gHost.hc, 0x50)) |
                                       (uint64_t (read32 (gHost.hc, 0x54)) << 32));
    ufsDiagStore (gRootDiagnostic.runStop, read32 (gHost.hc, 0x60));
    ufsDiagStore (gRootDiagnostic.ahit, read32 (gHost.hc, 0x18));
    for (unsigned i = 0; i < 5; ++i) ufsDiagStore (gRootDiagnostic.uic[i], read32 (gHost.hc, 0x38 + 4 * i));
    if (gHost.smmu && gHost.cb) {
      ufsDiagStore (gRootDiagnostic.gfsr, read32 (gHost.smmu, 0x48));
      ufsDiagStore (gRootDiagnostic.gsyn, read32 (gHost.smmu, 0x54));
      ufsDiagStore (gRootDiagnostic.fsr, read32 (gHost.cb, 0x58));
      ufsDiagStore (gRootDiagnostic.fsyn, read32 (gHost.cb, 0x68));
      ufsDiagStore (gRootDiagnostic.far, uint64_t (read32 (gHost.cb, 0x60)) |
                                        (uint64_t (read32 (gHost.cb, 0x64)) << 32));
    }
  }
  return result;
}

static void cacheCivac (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc civac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

// Device-owned cache lines must not be written back over DMA results. All
// callers use complete 64-byte lines from the dedicated page-aligned buffer.
static void cacheInvalidate (const void *start, size_t length)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  uintptr_t address = reinterpret_cast<uintptr_t> (start);
  for (uintptr_t end = address + length; address < end; address += 64) {
    __asm__ volatile ("dc ivac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

// SM8635 live-fdt.dts declares dma-coherent on both ufshc@1d84000 and apps-smmu@15000000.
// When native-ufs-coherent-dma=1 is enabled, outer-shareable memory barriers matching Linux
// arm64 dma_wmb() / dma_rmb() replace per-I/O software cache maintenance.
static inline void ufsDmaWmb (void)
{
#if defined(__aarch64__)
  __asm__ volatile ("dmb oshst" ::: "memory");
#else
  __atomic_thread_fence (__ATOMIC_RELEASE);
#endif
}

static inline void ufsDmaRmb (void)
{
#if defined(__aarch64__)
  __asm__ volatile ("dmb oshld" ::: "memory");
#else
  __atomic_thread_fence (__ATOMIC_ACQUIRE);
#endif
}

static void hostWrite (unsigned offset, uint32_t value)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (gHost.hc, offset, value);
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void hostManualHibern8Notify (bool on);
#include "RootQueue.h"

// Completion interrupt, async engine, DMA cache, and CPU QoS hooks of RootCommands.h / RootPower.h; defined after them.
struct UfsSlot;
struct UfsPrd;
static uint64_t gDmaLimit = 0;
static uint32_t gWaitMode = kUfsWaitSpin;       // MuyuConfig native-ufs-wait (0=paced, 1=WFE spin, 2=sleep)
static uint32_t gSpinUs = kUfsDefaultSpinUs;    // MuyuConfig native-ufs-spin-us (clamped to kUfsMaxSpinUs)
static uint64_t gSpinTicks = 0;
static uint32_t gSpinTicksUs = ~0U;
static volatile uint64_t gWaitSpinPauses = 0, gWaitPacedPauses = 0, gWaitYields = 0;
static bool hostInterruptMode (void);
static void hostWaitPolled (unsigned slot, uint64_t started);
static bool hostAsyncSubmit (const UfsSlot &slot, uint64_t deadline, UfsAsyncCallback cb, void *ctx);
static bool hostAsyncSubmitDirect (const UfsSlot &slot, uint64_t deadline);
static bool hostAsyncSubmitBatch (const UfsAsyncBatchItem *items, unsigned count);
static void hostAsyncWaitDirect (unsigned slotIndex, int *status, uint32_t *ocs, bool *live);
static void hostAsyncDisarmTimeout (void);
static void hostAsyncWaitTimeoutQuiesced (void);
static bool hostAsyncPoisoned (void);
static bool hostAsyncRecovering (void);
static bool hostRecoverEnabled (void);
static bool hostAh8MonitorEnabled (void);
static bool hostRecoverOwner (void);
static bool hostPowerClocksUp (void);
static inline bool hostPowerCanTouchMmio (void);
static bool hostPowerResumeOwner (void);
static bool hostRecoverFault (const char *reason);
static uint32_t hostFatalStatusMask (void);
static void hostAutoHibern8Notify (bool on);
static uint32_t hostOutstandingMask (void);
static uint64_t hostDmaAddress (const void *va);
static void hostDmaCleanPhysTable (const uint32_t *table, unsigned prds);
static void hostDmaCivacPhysTable (const uint32_t *table, unsigned prds);
static void hostDmaInvalPhysTable (const uint32_t *table, unsigned prds);
static void hostCpuQosBegin (void);
static void hostCpuQosEnd (void);
static void hostCpuQosQuiesce (void);
static void hostCpuQosResume (void);
static void hostAccountStoreOp (bool write, uint64_t t0);
// native-ufs-perf=1's accounting (defined below).
static uint64_t hostPerfNow (void);
static void hostPerfSpan (unsigned kind, uint64_t start, uint64_t bytes);
static void hostPerfDepth (int delta);
#include "RootCommands.h"

#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
// UniXNU-piano: the power contract's UFS side (RootPower.h: native-ufs-suspend=1, native-ufs-ahit=MS) and its port.
static uint64_t hostPowerMicros (uint64_t ticks)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds (ticks, &ns);
  return ns / 1000;
}
static void hostPowerLog (const char *format, ...) __attribute__((format(printf, 1, 2)));
static void hostPowerLog (const char *format, ...)
{
  va_list ap;
  va_start (ap, format);
  erhai_log::vlogf ("NativeUfs: ", format, ap);
  va_end (ap);
}
// The root disk cannot come back: say so on the console first (the mailbox keeps it), then a panic rather than a system that hangs on
// its next file access.
static void hostPowerPanic (const char *text)
{
  erhai_log::logLine ("NativeUfs: ", text);
  IOSleep (200);
  panic ("NativeUfs: %s", text);
}
static void probePowerTcsrBoot (void);
static bool hostPowerGateClocks (const char **why, uint32_t *gatedCount);
static bool hostPowerRestoreClocks (const char **why);
static bool hostPowerClocksUp (void);
static bool hostPowerGdscCollapsed (void);
static bool hostPowerPhyResetPending (void);
static void hostPowerClearPhyReset (void);
static bool hostPowerSetIrqEnabled (bool on);
static bool hostPowerIrqModeActive (void);
static void hostPowerMaskIrqController (void);
static bool hostPowerEnableIrqController (uint32_t *expectedOut, uint32_t *readbackOut);
static void hostPowerClearProbeQuarantine (void);
static void hostPowerFallbackToPolled (const char *why);
static void hostPowerSetResumeOwner (bool on);
static void hostRestoreWriteBooster (void);
static bool hostColdRebuild (const char *reason, bool coldPhy, unsigned *attempts);
static uint32_t gPowerArg = 0;
static uint32_t gGdscSleepArg = 0;
static uint32_t gGdscMaskArg = ufs_sleep_clocks::kGdscMaskAll;
static uint32_t gPhyColdArg = 0;
static uint32_t gPhyProbeArg = 0;
#include "RootPower.h"
#else
static bool hostPowerClocksUp (void) { return true; }
static inline bool hostPowerCanTouchMmio (void) { return true; }
static bool hostPowerResumeOwner (void) { return false; }
static bool hostPowerIrqMasked (void) { return false; }
#endif

// ---- Completion interrupt and async queue --------------------------------------------------------------------------
// The controller's interrupt (GIC SPI 265, level high) with UTRCS and fatal error bits enabled (Linux ufshcd_intr /
// ufshcd_transfer_req_compl). Completions are reaped in primary IRQ context and callbacks delivered on a deferred
// thread_call. Timeouts arm a one-shot deadline timer and quarantine the transport (failing all in-flight commands
// with live=true, without UTRLCLR, since no UTMRL ABORT TASK + controller reset stack is present); no periodic polling.
extern "C" IOReturn armcpu_spi_attach (uint32_t, bool, void (*) (void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_set_enabled (uint32_t, bool);
constexpr uint32_t kUfsIrq = kUfsSpi + 32;
static volatile uint32_t gIrqCount = 0;
static bool gIrqMode = false;
static inline bool hostIrqModeRaw (void) { return __atomic_load_n (&gIrqMode, __ATOMIC_ACQUIRE); }
static inline void hostSetIrqModeRaw (bool on) { __atomic_store_n (&gIrqMode, on, __ATOMIC_RELEASE); }
extern "C" volatile uint64_t native_ufs_irq_sleeps = 0, native_ufs_irqs = 0;
extern "C" volatile uint32_t native_ufs_irq_mode = 0;

static IOSimpleLock *gIrqLock = nullptr;
static IOInterruptState gIrqSavedState = false;
static constexpr unsigned kDeliveryWorkers = 4;
static thread_call_t gDeliveryCalls[kDeliveryWorkers] = {};
static volatile uint32_t gDeliveryNext = 0;
static thread_call_t gTimeoutCall = nullptr;
static thread_t gTimeoutThread = nullptr;
static thread_call_t gRecoverCall = nullptr;
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
static thread_t gPowerResumeOwner = nullptr;
#endif
static IOLock *gTimeoutLock = nullptr;
static IOSimpleLock *gRetryLock = nullptr;
static thread_call_t gStoreRetryCall = nullptr;
static UfsDelayedRetryQueue<UfsAsyncStoreReq> gStoreRetryQueue;
static thread_t gRecoverOwner = nullptr;
using UfsPhyReinitFn = bool (*) (const char **why);
static UfsPhyReinitFn gPhyReinitFn = nullptr;
static uint32_t gUfsSmmuBank = 0xffffffffU;
static int32_t gUfsCoherentProbed = 0; // 0=not run, 1=proven, -1=ref/alloc fail, -2=disabled, -4=snoop mismatch
static ufs_reset::Snapshot gLinkSnapshot;
extern "C" volatile uint64_t native_ufs_recoveries = 0, native_ufs_recover_failures = 0;

// Per-slot direct primary-IRQ waiter state (zero thread_call hop for synchronous callers).
struct UfsDirectWait {
  volatile uint32_t done;
  int status;
  uint32_t ocs;
  bool live;
};
static UfsDirectWait gDirectWait[kSlots];

static UfsCpuQos gCpuQos;
static IOSimpleLock *gCpuQosLock = nullptr;
static thread_call_t gCpuQosCall = nullptr;
static ufs_bus::VoteState gUfsBusVote;
static ufs_cpu_boost::BoostState gUfsCpuBoost;
static IOLock *gBusVoteLookupLock = nullptr;
static IOService *gThermalBusSvc = nullptr;
static const OSSymbol *gSymBusVote = nullptr;
static const OSSymbol *gSymStorageBoost = nullptr;

static bool acquireThermalService (const OSSymbol **symSlot, const char *symName,
                                   IOService **svcOut, const OSSymbol **symOut)
{
  if (!gBusVoteLookupLock || !symSlot || !svcOut || !symOut) return false;
  *svcOut = nullptr;
  *symOut = nullptr;
  IOLockLock (gBusVoteLookupLock);
  if (!*symSlot) *symSlot = OSSymbol::withCStringNoCopy (symName);
  if (!gThermalBusSvc || gThermalBusSvc->isInactive ()) {
    if (gThermalBusSvc) { gThermalBusSvc->release (); gThermalBusSvc = nullptr; }
    if (OSDictionary *match = IOService::serviceMatching ("MuyuThermal")) {
      gThermalBusSvc = IOService::copyMatchingService (match);
      match->release ();
    }
  }
  if (gThermalBusSvc && !gThermalBusSvc->isInactive () && *symSlot) {
    *svcOut = gThermalBusSvc;
    *symOut = *symSlot;
    (*svcOut)->retain ();
    (*symOut)->retain ();
  }
  IOLockUnlock (gBusVoteLookupLock);
  return *svcOut != nullptr;
}

struct XnuUfsBusPort {
  uint64_t now () { return mach_absolute_time (); }
  uint64_t retryCooldownTicks () {
    uint64_t abs = 0;
    clock_interval_to_absolutetime_interval (1000U, kMillisecondScale, &abs);
    return abs;
  }
  bool sendVote (uint32_t client, uint64_t avgKbps, uint64_t peakKbps, bool llccNeeded, bool active) {
    IOService *svc = nullptr;
    const OSSymbol *sym = nullptr;
    if (!acquireThermalService (&gSymBusVote, "muyu-bus-vote", &svc, &sym)) return false;
    const uintptr_t flags = (active ? 1u : 0u) | (llccNeeded ? 2u : 0u);
    const IOReturn kr = svc->callPlatformFunction (sym, false,
                                                   reinterpret_cast<void *> (uintptr_t (client)),
                                                   reinterpret_cast<void *> (uintptr_t (avgKbps)),
                                                   reinterpret_cast<void *> (uintptr_t (peakKbps)),
                                                   reinterpret_cast<void *> (flags));
    sym->release ();
    svc->release ();
    return kr == kIOReturnSuccess;
  }
};
static XnuUfsBusPort gUfsBusPort;

struct XnuStorageBoostPort {
  uint64_t now () { return mach_absolute_time (); }
  uint64_t retryCooldownTicks () {
    uint64_t abs = 0;
    clock_interval_to_absolutetime_interval (1000U, kMillisecondScale, &abs);
    return abs;
  }
  uint64_t refreshIntervalTicks () {
    uint64_t abs = 0;
    clock_interval_to_absolutetime_interval (250U, kMillisecondScale, &abs);
    return abs;
  }
  bool sendBoost (bool active) {
    IOService *svc = nullptr;
    const OSSymbol *sym = nullptr;
    if (!acquireThermalService (&gSymStorageBoost, "muyu-storage-boost", &svc, &sym)) return false;
    const IOReturn kr = svc->callPlatformFunction (sym, false,
                                                   reinterpret_cast<void *> (uintptr_t (active ? 1u : 0u)),
                                                   nullptr, nullptr, nullptr);
    sym->release ();
    svc->release ();
    return kr == kIOReturnSuccess;
  }
};
static XnuStorageBoostPort gUfsCpuBoostPort;

struct XnuCpuQosPort {
  uint64_t now () { return mach_absolute_time (); }
  uint64_t ticks (uint32_t us) {
    uint64_t abs = 0;
    clock_interval_to_absolutetime_interval (us, kMicrosecondScale, &abs);
    return abs;
  }
  int hold (uint32_t limitUs) { return piano_cpuidle_latency_hold (limitUs); }
  void release (int handle) { piano_cpuidle_latency_release (handle); }
  bool wanted () { return hostInterruptMode (); }
  void arm (uint64_t delayTicks) {
    if (gCpuQosCall) thread_call_enter_delayed (gCpuQosCall, mach_absolute_time () + delayTicks);
  }
  void cancel () {
    if (gCpuQosCall) thread_call_cancel (gCpuQosCall);
  }
  void lock () { IOSimpleLockLock (gCpuQosLock); }
  void unlock () { IOSimpleLockUnlock (gCpuQosLock); }
};
static XnuCpuQosPort gCpuQosPort;

static bool hostCpuQosBusActive (void)
{
  if (!gCpuQosLock) return false;
  IOSimpleLockLock (gCpuQosLock);
  const bool active = !gCpuQos.quiesced &&
                      (__atomic_load_n (&gCpuQos.handle, __ATOMIC_SEQ_CST) >= 0 ||
                       __atomic_load_n (&gCpuQos.inflight, __ATOMIC_SEQ_CST) > 0);
  IOSimpleLockUnlock (gCpuQosLock);
  return active;
}
static void hostCpuQosTimerFn (thread_call_param_t, thread_call_param_t)
{
  if (gCpuQosLock) {
    ufsCpuQosTimer (gCpuQosPort, gCpuQos);
    const bool active = hostCpuQosBusActive ();
    ufs_bus::sync (gUfsBusPort, gUfsBusVote, active);
    ufs_cpu_boost::sync (gUfsCpuBoostPort, gUfsCpuBoost, active);
  }
}
static void hostCpuQosBegin (void)
{
  if (gCpuQosLock) {
    ufsCpuQosBegin (gCpuQosPort, gCpuQos);
    const bool active = hostCpuQosBusActive ();
    ufs_bus::sync (gUfsBusPort, gUfsBusVote, active);
    ufs_cpu_boost::sync (gUfsCpuBoostPort, gUfsCpuBoost, active);
  }
}
static void hostCpuQosEnd (void)
{
  if (gCpuQosLock) {
    ufsCpuQosEnd (gCpuQosPort, gCpuQos);
    if (!hostCpuQosBusActive ()) {
      ufs_bus::sync (gUfsBusPort, gUfsBusVote, false);
      ufs_cpu_boost::sync (gUfsCpuBoostPort, gUfsCpuBoost, false);
    }
  }
}
static void hostCpuQosQuiesce (void)
{
  if (gCpuQosLock) ufsCpuQosQuiesce (gCpuQosPort, gCpuQos);
  ufs_bus::sync (gUfsBusPort, gUfsBusVote, false, true);
  ufs_cpu_boost::sync (gUfsCpuBoostPort, gUfsCpuBoost, false, true);
}
static void hostCpuQosResume (void)
{
  if (gCpuQosLock) {
    ufsCpuQosResume (gCpuQosPort, gCpuQos);
    const bool active = hostCpuQosBusActive ();
    ufs_bus::sync (gUfsBusPort, gUfsBusVote, active);
    ufs_cpu_boost::sync (gUfsCpuBoostPort, gUfsCpuBoost, active);
  }
}

struct XnuUfsMmio {
  uint32_t read32 (unsigned offset) {
    const uint32_t v = ::read32 (gHost.hc, offset);
    // Match Linux arm64 readl() / __iormb() (arch/arm64/include/asm/io.h):
    // order subsequent Normal-NC UTRD OCS loads after Device-memory MMIO reads (UTRLDBR 0x58).
    __asm__ volatile ("dmb oshld" ::: "memory");
    return v;
  }
  void write32 (unsigned offset, uint32_t value) {
    __asm__ volatile ("dsb sy" ::: "memory");
    ::write32 (gHost.hc, offset, value);
    __asm__ volatile ("dsb sy" ::: "memory");
  }
};
static XnuUfsMmio gUfsMmio;
static UfsSdbQueue<XnuUfsMmio> gUfsQueue = { gUfsMmio };

struct XnuUfsAsyncPort {
  void lockIrq () { gIrqSavedState = IOSimpleLockLockDisableInterrupt (gIrqLock); }
  void unlockIrq () {
    const IOInterruptState s = gIrqSavedState;
    IOSimpleLockUnlockEnableInterrupt (gIrqLock, s);
  }
  uint64_t now () { return mach_absolute_time (); }
  uint32_t readOcs (unsigned slotIndex) {
    const UfsSlot &slot = gSlotGeom[slotIndex];
    if (gCoherentDma && !gUfsProbing) {
      ufsDmaRmb ();
    } else if (!gListUncached || gUfsProbing) {
      cacheInvalidate (reinterpret_cast<const uint8_t *> (reinterpret_cast<uintptr_t> (slot.utrd) & ~uintptr_t (63)), 64);
    } else {
      __asm__ volatile ("dsb oshld" ::: "memory");
    }
    return *reinterpret_cast<volatile uint32_t *> (slot.utrd + 8) & 0xff;
  }
  void wakeDirect (unsigned slotIndex, int status, uint32_t ocs, bool live) {
    UfsDirectWait &w = gDirectWait[slotIndex];
    w.status = status;
    w.ocs = ocs;
    w.live = live;
    __atomic_store_n (&w.done, 1U, __ATOMIC_SEQ_CST);
    thread_wakeup_prim (reinterpret_cast<event_t> (&w), TRUE, THREAD_AWAKENED);
  }
  void scheduleDelivery (unsigned count) {
    if (!count) return;
    const unsigned n = count < kDeliveryWorkers ? count : kDeliveryWorkers;
    const uint32_t base = __atomic_fetch_add (&gDeliveryNext, n, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < n; ++i) {
      thread_call_t call = gDeliveryCalls[(base + i) % kDeliveryWorkers];
      if (call) thread_call_enter (call);
    }
  }
  void armTimeout (uint64_t deadline) {
    if (gTimeoutCall) thread_call_enter_delayed (gTimeoutCall, deadline);
  }
  void cancelTimeout () {
    // Invoked under gTimeoutLock by UfsAsyncQueue.h; must stay non-blocking to avoid AB-BA
    // deadlock with hostTimeoutWatchdog() -> onTimeoutSkipped()/checkTimeouts() -> lockTimeout().
    // Callers needing synchronous watchdog quiesce invoke hostAsyncWaitTimeoutQuiesced() unlocked.
    if (gTimeoutCall) thread_call_cancel (gTimeoutCall);
  }
  void lockTimeout () { IOLockLock (gTimeoutLock); }
  void unlockTimeout () { IOLockUnlock (gTimeoutLock); }
  void scheduleRecovery () { if (gRecoverCall) thread_call_enter (gRecoverCall); }
  void prepareRequeue (unsigned slotIndex) { hostPrepareRequeue (slotIndex); }
};
static XnuUfsAsyncPort gUfsAsyncPort;
static UfsAsyncEngine<UfsSdbQueue<XnuUfsMmio>, XnuUfsAsyncPort> gAsyncEngine (gUfsQueue, gUfsAsyncPort);

static bool hostRecoverEnabled (void) { return gRecoverEnabled && gRecoverCall != nullptr; }
static bool hostAh8MonitorEnabled (void) { return gAh8Enabled && hostRecoverEnabled (); }
static bool hostRecoverOwner (void) { return gRecoverOwner && gRecoverOwner == current_thread (); }
static bool hostAsyncRecovering (void) { return gAsyncEngine.isRecovering (); }
static bool hostInterruptMode (void) { return hostIrqModeRaw () && !gHostPanic && !hostRecoverOwner () && !hostPowerIrqMasked (); }
static uint32_t hostFatalStatusMask (void)
{
  return ufsFatalStatusMask (gAsyncEngine.isAutoHibern8 (), gAsyncEngine.isManualHibern8 ());
}
static void hostAutoHibern8Notify (bool on)
{
  if (gIrqLock) gAsyncEngine.setAutoHibern8 (on, hostInterruptMode ());
  else gAsyncEngine.setAutoHibern8Unlocked (on);
}
static void hostManualHibern8Notify (bool on)
{
  if (gIrqLock) gAsyncEngine.setManualHibern8 (on, hostInterruptMode ());
  else gAsyncEngine.setManualHibern8Unlocked (on);
}
static bool hostAsyncSubmit (const UfsSlot &slot, uint64_t deadline, UfsAsyncCallback cb, void *ctx)
{
  if (!hostInterruptMode ()) return false;
  return gAsyncEngine.submit (slot.index, slot.entry, deadline, cb, ctx);
}
static bool hostAsyncSubmitDirect (const UfsSlot &slot, uint64_t deadline)
{
  if (!hostInterruptMode ()) return false;
  UfsDirectWait &w = gDirectWait[slot.index];
  w.status = kUfsAsyncIoError;
  w.ocs = kUfsOcsInvalid;
  w.live = false;
  __atomic_store_n (&w.done, 0U, __ATOMIC_SEQ_CST);
  return gAsyncEngine.submitDirect (slot.index, slot.entry, deadline);
}
static bool hostAsyncSubmitBatch (const UfsAsyncBatchItem *items, unsigned count)
{
  if (!hostInterruptMode ()) return false;
  for (unsigned i = 0; i < count; ++i) {
    if (items[i].directWait && items[i].slot < kSlots) {
      UfsDirectWait &w = gDirectWait[items[i].slot];
      w.status = kUfsAsyncIoError;
      w.ocs = kUfsOcsInvalid;
      w.live = false;
      __atomic_store_n (&w.done, 0U, __ATOMIC_SEQ_CST);
    }
  }
  return gAsyncEngine.submitBatch (items, count);
}
static uint64_t hostSpinBudgetTicks (void)
{
  const uint32_t spinUs = ufsClampSpinUs (__atomic_load_n (&gSpinUs, __ATOMIC_RELAXED));
  if (spinUs != __atomic_load_n (&gSpinTicksUs, __ATOMIC_RELAXED)) {
    uint64_t ticks = 0;
    clock_interval_to_absolutetime_interval (spinUs, kMicrosecondScale, &ticks);
    __atomic_store_n (&gSpinTicks, ticks, __ATOMIC_RELAXED);
    __atomic_store_n (&gSpinTicksUs, spinUs, __ATOMIC_RELEASE);
  }
  return __atomic_load_n (&gSpinTicks, __ATOMIC_ACQUIRE);
}
static inline bool hostPreemptPending (bool canBlock)
{
#if defined(NATIVE_UFS_HAVE_AST) && NATIVE_UFS_HAVE_AST
  return canBlock && (*ast_pending () & AST_PREEMPTION) != 0;
#else
  (void) canBlock;
  return false;
#endif
}
static inline uint32_t hostBusySlotCount (void)
{
  return static_cast<uint32_t> (__builtin_popcount (hostOutstandingMask ()));
}
static void hostWaitPolled (unsigned slot, uint64_t started)
{
  (void) slot;
  const uint64_t now = mach_absolute_time ();
  const uint64_t elapsed = now >= started ? (now - started) : 0ULL;
  const bool interruptMode = hostInterruptMode ();
  const bool canBlock = interruptMode && ml_get_interrupts_enabled () && preemption_enabled ();
  const bool preemptPending = hostPreemptPending (canBlock);
  const uint64_t effSpin = ufsAdaptiveSpinTicks (hostSpinBudgetTicks (), hostBusySlotCount ());
  const UfsWaitStep step = ufsWaitStep (gWaitMode, interruptMode, canBlock, preemptPending, elapsed, effSpin);
  if (step == UfsWaitStep::Spin) {
#if defined(__aarch64__)
    __builtin_arm_wfe ();
#else
    IODelay (1);
#endif
    __atomic_fetch_add (&gWaitSpinPauses, 1, __ATOMIC_RELAXED);
    return;
  }
  IODelay (2);
  __atomic_fetch_add (&gWaitPacedPauses, 1, __ATOMIC_RELAXED);
}
static void hostAsyncWaitDirect (unsigned slotIndex, int *status, uint32_t *ocs, bool *live)
{
  UfsDirectWait &w = gDirectWait[slotIndex];
  const uint64_t started = mach_absolute_time ();
  while (!__atomic_load_n (&w.done, __ATOMIC_ACQUIRE)) {
    const uint64_t now = mach_absolute_time ();
    const uint64_t elapsed = now >= started ? (now - started) : 0ULL;
    const uint64_t baseSpin = hostSpinBudgetTicks ();
    const uint64_t effSpin = ufsAdaptiveSpinTicks (baseSpin, hostBusySlotCount ());
    const bool interruptMode = hostInterruptMode ();
    const bool canBlock = ml_get_interrupts_enabled () && preemption_enabled ();
    const bool preemptPending = hostPreemptPending (canBlock);
    const UfsWaitStep step = ufsWaitStep (gWaitMode, interruptMode, canBlock, preemptPending, elapsed, effSpin);
    if (step == UfsWaitStep::Spin) {
#if defined(__aarch64__)
      __builtin_arm_wfe ();
#else
      IODelay (1);
#endif
      __atomic_fetch_add (&gWaitSpinPauses, 1, __ATOMIC_RELAXED);
      continue;
    }
    if (step == UfsWaitStep::Pause) {
      IODelay (2);
      __atomic_fetch_add (&gWaitPacedPauses, 1, __ATOMIC_RELAXED);
      continue;
    }
    if (preemptPending && gWaitMode == kUfsWaitSpin && elapsed < effSpin) {
      __atomic_fetch_add (&gWaitYields, 1, __ATOMIC_RELAXED);
    }
    assert_wait (reinterpret_cast<event_t> (&w), THREAD_UNINT);
    if (__atomic_load_n (&w.done, __ATOMIC_ACQUIRE)) {
      clear_wait (current_thread (), THREAD_AWAKENED);
      break;
    }
    __atomic_fetch_add (&native_ufs_irq_sleeps, 1, __ATOMIC_RELAXED);
    thread_block (THREAD_CONTINUE_NULL);
  }
  *status = w.status;
  *ocs = w.ocs;
  *live = w.live;
}
static void hostAsyncDisarmTimeout (void) { if (gIrqLock && gTimeoutLock) gAsyncEngine.disarmTimeout (); }
static void hostAsyncWaitTimeoutQuiesced (void)
{
  // Must be invoked strictly outside gTimeoutLock (gTimeoutCall is allocated with THREAD_CALL_OPTIONS_ONCE).
  if (gTimeoutCall && __atomic_load_n (&gTimeoutThread, __ATOMIC_ACQUIRE) != current_thread ()) {
    thread_call_cancel_wait (gTimeoutCall);
  }
}
static bool hostAsyncPoisoned (void) { return gAsyncEngine.isPoisoned (); }
static uint32_t hostOutstandingMask (void)
{
  return gAsyncEngine.outstandingMask () | __atomic_load_n (&gPolledOutstanding, __ATOMIC_ACQUIRE);
}

static void hostDeliverCompletions (thread_call_param_t, thread_call_param_t)
{
  gAsyncEngine.drainCompletions ();
}

static void hostTimeoutWatchdog (thread_call_param_t, thread_call_param_t)
{
  __atomic_store_n (&gTimeoutThread, current_thread (), __ATOMIC_RELEASE);
  if (!hostPowerClocksUp ()
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
      || !hostPowerCanTouchMmio ()
#endif
  ) {
    gAsyncEngine.onTimeoutSkipped ();
  } else {
    gAsyncEngine.checkTimeouts (mach_absolute_time ());
  }
  __atomic_store_n (&gTimeoutThread, static_cast<thread_t> (nullptr), __ATOMIC_RELEASE);
}

static void hostStoreRetryWorker (thread_call_param_t, thread_call_param_t)
{
  if (!gRetryLock) return;
  const uint64_t now = mach_absolute_time ();
  bool needRearm = false;
  uint64_t rearmTarget = 0;
  IOSimpleLockLock (gRetryLock);
  UfsAsyncStoreReq *due = gStoreRetryQueue.popDueLocked (now, &needRearm, &rearmTarget);
  IOSimpleLockUnlock (gRetryLock);
  if (needRearm && gStoreRetryCall) {
    thread_call_enter_delayed (gStoreRetryCall, rearmTarget);
  }
  while (due) {
    UfsAsyncStoreReq *next = due->nextRetry;
    due->nextRetry = nullptr;
    hostStoreAsyncResubmit (due);
    due = next;
  }
}

static bool hostScheduleStoreRetry (UfsAsyncStoreReq *req, uint32_t delayUs)
{
  if (!gRetryLock || !gStoreRetryCall || !req) return false;
  uint64_t delta = 0;
  clock_interval_to_absolutetime_interval (delayUs, kMicrosecondScale, &delta);
  const uint64_t dueTick = mach_absolute_time () + (delta ? delta : 1ULL);
  uint64_t armTarget = 0;
  IOSimpleLockLock (gRetryLock);
  const bool needArm = gStoreRetryQueue.pushLocked (req, dueTick, &armTarget);
  IOSimpleLockUnlock (gRetryLock);
  if (needArm) thread_call_enter_delayed (gStoreRetryCall, armTarget);
  return true;
}

#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
static void hostPowerSetResumeOwner (bool on)
{
  __atomic_store_n (&gPowerResumeOwner, on ? current_thread () : static_cast<thread_t> (nullptr), __ATOMIC_RELEASE);
}
static bool hostPowerResumeOwner (void)
{
  const thread_t owner = __atomic_load_n (&gPowerResumeOwner, __ATOMIC_ACQUIRE);
  return owner != nullptr && owner == current_thread ();
}
static void hostRestoreWriteBoosterOnSlot (const UfsSlot &slot, const char *when)
{
  if (gWbArg != 1 || !hostCommandCanTouchMmio ()) return;
  struct WbPort {
    UfsSlot slot;
    bool readDesc (uint8_t idn, uint8_t index, uint8_t selector, uint8_t *out, uint32_t cap, uint32_t *outLen) {
      return hostQueryReadDescOn (slot, idn, index, selector, out, cap, outLen) == kIOReturnSuccess;
    }
    bool readFlag (uint8_t idn, uint8_t index, uint32_t *val) {
      return hostQueryReadOn (slot, ufs_link::kQueryOpcodeReadFlag, idn, val, index, 0) == kIOReturnSuccess;
    }
    bool readAttr (uint8_t idn, uint8_t index, uint32_t *val) {
      return hostQueryReadOn (slot, ufs_link::kQueryOpcodeReadAttr, idn, val, index, 0) == kIOReturnSuccess;
    }
    bool setFlag (uint8_t idn, uint8_t index) {
      return hostQuerySetFlagOn (slot, idn, index, 0) == kIOReturnSuccess;
    }
  } wp { slot };
  ufs_link::UfsWbState wb;
  bool changed = false;
  const char *why = "";
  ufs_link::probeAndEnableWb (wp, true, wb, &changed, &why);
  if (wb.probed) {
    gNegotiatedWb = wb;
    ufs_link::formatLinkSummary (gLinkSummary, sizeof (gLinkSummary), gNegotiatedLink, gNegotiatedWb);
  }
  hostPowerLog ("wb (%s): probed=%u supported=%u enabled=%u flushHib=%u flushEn=%u changed=%u avail=%u%% cur=%u%s%s",
                when, wb.probed ? 1U : 0U, wb.supported ? 1U : 0U, wb.enabled ? 1U : 0U,
                wb.flushDuringHibernate ? 1U : 0U, wb.flushEn ? 1U : 0U, changed ? 1U : 0U,
                wb.availPct (), wb.currentBufSize,
                (why && why[0]) ? " note=" : "", why ? why : "");
}
static void hostRestoreWriteBooster (void)
{
  if (gWbArg != 1 || !gHost.ready || gHost.poisoned || hostAsyncPoisoned () || !hostPowerCanTouchMmio ()) return;
  hostRestoreWriteBoosterOnSlot (ufsSlot (0), "resume");
}

struct XnuResetPort {
  UfsSlot slot;
  uint32_t read32 (unsigned offset) { return ::read32 (gHost.hc, offset); }
  void write32 (unsigned offset, uint32_t value) { hostWrite (offset, value); }
  void delayUs (unsigned us) { IODelay (us); }
  void sleepMs (unsigned ms) { IOSleep (ms); }
  bool waitRegister (unsigned offset, uint32_t mask, uint32_t value, unsigned ms) { return hostWaitRegister (offset, mask, value, ms); }
  bool uic (uint32_t command, uint32_t arg1, uint32_t arg3, uint32_t *value, uint32_t follow, const char **why)
  {
    if (!hostWaitRegister (0x30, 8, 8, 500)) { *why = "UIC not ready"; return false; }
    hostWrite (0x20, ufs_reset::kIsUccs | follow);
    hostWrite (0x94, arg1);
    hostWrite (0x98, 0);
    hostWrite (0x9c, arg3);
    hostWrite (0x90, command);
    bool done = hostWaitRegister (0x20, ufs_reset::kIsUccs, ufs_reset::kIsUccs, 500);
    const uint32_t result = ::read32 (gHost.hc, 0x98) & 0xff;
    if (done && !result && follow && !(::read32 (gHost.hc, 0x20) & kUfsFatalStatus)) done = hostWaitRegister (0x20, follow, follow, 500);
    const uint32_t is = ::read32 (gHost.hc, 0x20);
    if (value) *value = ::read32 (gHost.hc, 0x9c);
    hostWrite (0x20, ufs_reset::kIsUccs | follow);
    if (!done) { *why = "UIC command timed out"; return false; }
    if (result) { *why = "UIC command refused"; return false; }
    if (is & kUfsFatalStatus) { *why = "fatal status during a UIC command"; return false; }
    if (follow && ((::read32 (gHost.hc, 0x30) >> 8) & 7) != 1) { *why = "power mode change not PWR_LOCAL"; return false; }
    return true;
  }
  bool startQueue (const char **why) { return hostStartQueue (why); }
  bool phyReinit (const char **why)
  {
    if (!gPhyReinitFn) {
      // No board-verified SM8635 QMP UFS PHY SerDes cold-init sequence is installed yet.
      // Continue with controller + vendor/UniPro snapshot restore + DME_LINKSTARTUP so
      // retention-preserving resets recover cleanly; if the PHY truly lost CX power,
      // DME_LINKSTARTUP fails boundedly and reports the missing hook explicitly.
      hostPowerLog ("recover: no SM8635 QMP UFS PHY cold-init hook installed; attempting controller+link rebuild");
      return true;
    }
    return gPhyReinitFn (why);
  }
  bool nop (uint32_t timeoutUs)
  {
    if (!hostClearUcd (slot)) return false;
    slot.ucd[3] = 1;
    uint32_t ocs = 15;
    if (hostSubmit (slot, 0, 0, timeoutUs, &ocs) != kIOReturnSuccess) return false;
    if (hostResponseHeader (slot, 0x20, 0, 1) != kIOReturnSuccess) return false;
    const uint8_t *rsp = slot.ucd + kRspOffset;
    return !rsp[10] && !rsp[11] && !rsp[6] && !rsp[7];
  }
  bool query (uint8_t opcode, uint8_t idn, uint32_t *value)
  {
    if (!hostClearUcd (slot)) return false;
    uint8_t *ucd = slot.ucd;
    ucd[0] = 0x16;
    ucd[3] = 1;
    ucd[5] = opcode == 0x06 ? 0x81 : 0x01;
    ucd[12] = opcode;
    ucd[13] = idn;
    uint32_t ocs = 15;
    if (hostSubmit (slot, 0, 0, 200000, &ocs) != kIOReturnSuccess) return false;
    if (hostResponseHeader (slot, 0x36, 0, 1) != kIOReturnSuccess) return false;
    const uint8_t *rsp = ucd + kRspOffset;
    if (rsp[10] || rsp[11] || rsp[12] != opcode || rsp[13] != idn || rsp[6] != 0) return false;
    if (value) *value = loadBe32 (rsp + 20);
    return true;
  }
  int scsi (uint8_t lun, const uint8_t *cdb, unsigned length, uint32_t *status)
  {
    const IOReturn r = hostScsiDir (slot, lun, cdb, length, 0, 0, 500000, status);
    return r == kIOReturnSuccess ? 0 : *status != 0xffff ? 1 : -1;
  }
  void failed (unsigned attempt, const char *step, const char *why)
  {
    hostPowerLog ("recover: host reset attempt %u of %u FAILED at %s: %s (IS %08x HCS %08x HCE %08x)", attempt, ufs_reset::kHostResets,
                  step, why, ::read32 (gHost.hc, 0x20), ::read32 (gHost.hc, 0x30), ::read32 (gHost.hc, 0x34));
  }
};

static bool hostRecoverRun (const char *reason, bool coldPhy, bool startedEngine, unsigned *outAttempts)
{
  const uint64_t t0 = mach_absolute_time ();
  IOLockLock (gHost.lock);
  if (!hostPowerClocksUp ()) {
    IOLockUnlock (gHost.lock);
    if (outAttempts) *outAttempts = 0;
    hostPowerLog ("recover: %s: the controller sleeps; the wake resets it", reason);
    return false;
  }
  const uint32_t is = read32 (gHost.hc, 0x20), hcs = read32 (gHost.hc, 0x30), db = read32 (gHost.hc, 0x58);
  uint32_t uec[5];
  for (unsigned i = 0; i < 5; ++i) uec[i] = read32 (gHost.hc, 0x38 + 4 * i);
  gRecoverOwner = current_thread ();
  const UfsSlot slot = gSlotPool.count > 1 ? ufsSlot (gSlotPool.allocPanic ()) : ufsSlot (0);
  alignas (64) static uint8_t saved[32 + kUcdStride];
  if (gSlotPool.count == 1) { memcpy (saved, slot.utrd, 32); memcpy (saved + 32, slot.ucd, kUcdStride); }
  XnuResetPort port { slot };
  const char *step = "", *why = "";
  bool stopped = false;
  unsigned attempts = 0;
  if (gIrqLock) gAsyncEngine.setAutoHibern8 (false, false);
  else gAsyncEngine.setAutoHibern8Unlocked (false);
  auto phyHook = [&port] (const char **phyWhy) { return port.phyReinit (phyWhy); };
  const bool ok = ufs_reset::resetAndRestoreWithPhy (port, gLinkSnapshot, coldPhy, phyHook, &step, &why, &stopped, &attempts);
  bool ahitRestored = false;
  if (ok && gPower.ahitRuntime && hostAh8MonitorEnabled ()) {
    hostWrite (0x20, kUfsHibern8Status);
    hostWrite (0x18, gPower.ahitRuntime);
    ahitRestored = read32 (gHost.hc, 0x18) == gPower.ahitRuntime;
    if (!ahitRestored) hostWrite (0x18, 0);
  }
  if (gIrqLock) gAsyncEngine.setAutoHibern8 (ahitRestored, false);
  else gAsyncEngine.setAutoHibern8Unlocked (ahitRestored);
  if (ok && gWbArg == 1) {
    hostRestoreWriteBoosterOnSlot (slot, "recover");
  }
  if (gSlotPool.count == 1) {
    memcpy (slot.utrd, saved, 32);
    memcpy (slot.ucd, saved + 32, kUcdStride);
    if (gCoherentDma && !gUfsProbing) {
      ufsDmaWmb ();
    } else {
      if (!gListUncached || gUfsProbing) cacheCivac (slot.utrd, 32);
      cacheCivac (slot.ucd, kUcdStride);
    }
  }
  gRecoverOwner = nullptr;
  IOLockUnlock (gHost.lock);
  if (ok) {
    gHost.poisoned = false;
    gHost.ready = true;
  } else {
    gHost.poisoned = true;
    gHost.ready = false;
  }
  if (outAttempts) *outAttempts = attempts;
  if (ok || stopped) {
    __atomic_store_n (&gPolledOutstanding, 0U, __ATOMIC_RELEASE);
    (void) hostSlotsReleaseQuarantined ();
  }
  const unsigned rung = startedEngine ? gAsyncEngine.finishRecovery (ok, stopped, !hostPowerIrqMasked ()) : 0U;
  __atomic_fetch_add (ok ? &native_ufs_recoveries : &native_ufs_recover_failures, 1, __ATOMIC_RELAXED);
  if (ok)
    hostPowerLog ("recover: %s (coldPhy=%u IS %08x HCS %08x DB %08x UIC errors %08x/%08x/%08x/%08x/%08x): host reset in %u attempt(s), %llu us; "
                  "%u commands rung again (%llu timeouts, %llu fatal so far)", reason, coldPhy ? 1U : 0U, is, hcs, db, uec[0], uec[1], uec[2], uec[3], uec[4],
                  attempts, (unsigned long long) hostPowerMicros (mach_absolute_time () - t0), rung,
                  (unsigned long long) gAsyncEngine.timeouts, (unsigned long long) gAsyncEngine.fatalCount);
  else
    hostPowerLog ("recover: %s (coldPhy=%u phyHook=%u IS %08x HCS %08x DB %08x UIC errors %08x/%08x/%08x/%08x/%08x): NOT recovered after %u host resets "
                  "(%s: %s); the controller %s; every held command failed, the transport is down", reason, coldPhy ? 1U : 0U,
                  gPhyReinitFn ? 1U : 0U, is, hcs, db, uec[0], uec[1], uec[2], uec[3], uec[4], attempts, step, why,
                  stopped ? "is stopped" : "did not stop");
  return ok;
}

static bool hostColdRebuild (const char *reason, bool coldPhy, unsigned *attempts)
{
  bool startedEngine = false;
  if (hostIrqModeRaw ()) {
    startedEngine = gAsyncEngine.startRecovery (true);
    if (!startedEngine) {
      if (attempts) *attempts = 0;
      hostPowerLog ("recover: %s: async engine unavailable (recovering=%u down=%u poisoned=%u); failing closed without clearing quarantine",
                    reason, gAsyncEngine.isRecovering () ? 1U : 0U, gAsyncEngine.isDown () ? 1U : 0U,
                    gAsyncEngine.isPoisoned () ? 1U : 0U);
      return false;
    }
  }
  return hostRecoverRun (reason, coldPhy, startedEngine, attempts);
}

static void hostRecoverCall (thread_call_param_t, thread_call_param_t)
{
  hostRecoverRun ("a fatal status or a command timeout", false, true, nullptr);
}

static bool hostRecoverFault (const char *reason)
{
  if (!hostRecoverEnabled ()) return false;
  if (gAsyncEngine.startRecovery ()) return hostRecoverRun (reason, false, true, nullptr);
  // Never report success while another thread's recovery is still in progress.
  return !gAsyncEngine.isRecovering () && !gHost.poisoned && !gAsyncEngine.isDown ();
}
#else
static bool hostRecoverFault (const char *) { return false; }
#endif

// ---- Read path switches (UniXNU-piano, 2026-11-14, the boot-time lane) --------------------------------------------------------------
// Window I/O always runs on driver threads. Four workers serve reads by default.
//   native-ufs-perf=1        collect transfer and queue timing.
//   native-ufs-async=N       select the number of read workers up to the transport's command slots.
//   native-ufs-bounce=KiB    each window's bounces this big (128..1024; physically contiguous, DMA-reachable, else 128 KiB as before):
//                            one command of up to 1 MiB per bounce instead of 128 KiB.
//   native-ufs-maxio=KiB     publish IOMaximumByteCountRead / IOMaximumBlockCountRead on each window (64..16384), so the layers above
//                            size their reads to it. Absent: no property, as before. Read side only.
//   native-ufs-nap=US        a read worker whose command has run longer than native-ufs-nap-spin=US (default 30) sleeps US
//                            microseconds between polls (1..1000) instead of spinning. Only the workers; every other caller spins.
//   native-ufs-direct=0|1    a window read whose start and length are whole device blocks and whose buffer is whole, reachable pages is
//                            read by DMA straight into those pages (one command per 1 MiB, the pages cleaned before and invalidated
//                            after by physical address), no bounce and no copy; any other read goes through a bounce as before.
//                            Defaults to 1 on development (unverified) builds (0 disables); verified builds always bounce.
//   native-ufs-fast=1        async 8, bounce 1024, nap 25 (each explicit switch above wins; keeps maxio 4096 for hostReadSegmentsBatch; not direct).
static bool gPerf = false, gDirect = false;
static unsigned gReadWorkers = 0;
static uint32_t gBounceBytes = kDataMax, gMaxIoBytes = 0;

// native-ufs-perf=1: sums of spans (count, time, bytes, longest) per kind, the request size histogram, and the time-weighted depth of
// the requests in the windows and of the commands on the device (from which the busy share of each second).
enum : unsigned { kUfsPerfRequest = kUfsPerfCommandKinds, kUfsPerfQueue, kUfsPerfCopy, kUfsPerfBounceWait, kUfsPerfDirect, kUfsPerfFlush,
                  kUfsPerfKinds };
struct UfsPerfSum { uint64_t count, ticks, bytes, maxTicks; };
static UfsPerfSum gPerfSum[kUfsPerfKinds];
static constexpr unsigned kPerfSizeBuckets = 10;   // <=4K, 8K, 16K, 32K, 64K, 128K, 256K, 512K, 1M, more
static uint64_t gPerfSize[kPerfSizeBuckets], gPerfUnaligned = 0;
struct UfsPerfDepth { uint32_t now, max; uint64_t last, area, busy; };
static UfsPerfDepth gPerfRequests = {}, gPerfCommands = {};
static IOSimpleLock *gPerfLock = nullptr;

static uint64_t hostPerfNow (void) { return gPerf ? mach_absolute_time () : 0; }
static void hostPerfSpan (unsigned kind, uint64_t start, uint64_t bytes)
{
  if (!start || kind >= kUfsPerfKinds) return;
  const uint64_t spent = mach_absolute_time () - start;
  UfsPerfSum &sum = gPerfSum[kind];
  __atomic_fetch_add (&sum.count, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (&sum.ticks, spent, __ATOMIC_RELAXED);
  __atomic_fetch_add (&sum.bytes, bytes, __ATOMIC_RELAXED);
  uint64_t seen = __atomic_load_n (&sum.maxTicks, __ATOMIC_RELAXED);
  while (spent > seen && !__atomic_compare_exchange_n (&sum.maxTicks, &seen, spent, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
}
static void perfDepth (UfsPerfDepth &depth, int delta)
{
  if (!gPerf || !gPerfLock || gHostPanic) return;
  const uint64_t now = mach_absolute_time ();
  IOSimpleLockLock (gPerfLock);
  if (depth.last && now > depth.last) {
    depth.area += (now - depth.last) * depth.now;
    if (depth.now) depth.busy += now - depth.last;
  }
  depth.last = now;
  if (delta > 0) ++depth.now;
  else if (depth.now) --depth.now;
  if (depth.now > depth.max) depth.max = depth.now;
  IOSimpleLockUnlock (gPerfLock);
}
static void hostPerfDepth (int delta) { perfDepth (gPerfCommands, delta); }

static void hostInterrupt (void *)
{
  if (!hostPowerClocksUp ()) {
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
    __atomic_fetch_add (&gPower.spuriousBlockedIrqs, 1U, __ATOMIC_RELAXED);
    (void) armcpu_spi_set_enabled (kUfsIrq, false);
#endif
    return;
  }
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
  if (!hostPowerInterruptEnter ()) {
    __atomic_fetch_add (&gPower.spuriousBlockedIrqs, 1U, __ATOMIC_RELAXED);
    (void) armcpu_spi_set_enabled (kUfsIrq, false);
    return;
  }
#endif
  __atomic_add_fetch (&gIrqCount, 1, __ATOMIC_RELEASE);
  __atomic_fetch_add (&native_ufs_irqs, 1, __ATOMIC_RELAXED);
  gAsyncEngine.handleInterrupt ();
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
  hostPowerInterruptLeave ();
#endif
}

#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
static bool hostPowerSetIrqEnabled (bool on)
{
  if (!hostIrqModeRaw ()) return true;
  const IOReturn r = armcpu_spi_set_enabled (kUfsIrq, on);
  __asm__ volatile ("dsb sy" ::: "memory");
  if (r != kIOReturnSuccess) {
    IOLog ("NativeUfs: power: armcpu_spi_set_enabled(%u, %s) failed (%#x)\n",
           kUfsIrq, on ? "true" : "false", r);
    return false;
  }
  if (!on) {
    // Wait (bounded 50 ms) for any primary IRQ handler already running on another core to finish before gating clocks.
    for (unsigned i = 0; i < 5000; ++i) {
      if (hostPowerIrqActiveZero ()) return true;
      IODelay (10);
    }
    IOLog ("NativeUfs: power: UFS IRQ handler still active after 50 ms; aborting clock gate\n");
    return false;
  }
  return true;
}

static bool hostPowerIrqModeActive (void)
{
  return hostIrqModeRaw ();
}

static void hostPowerMaskIrqController (void)
{
  if (!gHost.hc || !hostPowerClocksUp ()) return;
  if (gIrqLock) gUfsAsyncPort.lockIrq ();
  gUfsQueue.maskInterrupts ();
  const uint32_t stale = read32 (gHost.hc, 0x20) & kUfsIrqNonFatalMask;
  if (stale) hostWrite (0x20, stale);
  (void) read32 (gHost.hc, 0x24);
  if (gIrqLock) gUfsAsyncPort.unlockIrq ();
}

static bool hostPowerEnableIrqController (uint32_t *expectedOut, uint32_t *readbackOut)
{
  if (expectedOut) *expectedOut = 0;
  if (readbackOut) *readbackOut = 0;
  if (!hostIrqModeRaw ()) return true;
  if (!gHost.hc) {
    if (expectedOut) *expectedOut = kUfsIrqEnableMask;
    return false;
  }
  if (gIrqLock) gUfsAsyncPort.lockIrq ();
  const bool ah8Active = gAsyncEngine.isAutoHibern8 () && !gAsyncEngine.isManualHibern8 ();
  const uint32_t expected = kUfsIrqEnableMask | (ah8Active ? kUfsIrqHibern8 : 0U);
  const uint32_t isRaw = read32 (gHost.hc, 0x20);
  if (isRaw & kUfsIrqFatal) {
    gUfsQueue.maskInterrupts ();
    if (gIrqLock) gUfsAsyncPort.unlockIrq ();
    if (expectedOut) *expectedOut = expected;
    if (readbackOut) *readbackOut = 0U;
    return false;
  }
  // Ensure interrupt aggregation stays disabled across s2idle/warm resume.
  hostWrite (0x4c, 0);
  const uint32_t stale = isRaw & kUfsIrqNonFatalMask;
  if (stale) hostWrite (0x20, stale);
  gUfsQueue.enableInterrupts (expected);
  const uint32_t back = read32 (gHost.hc, 0x24);
  if (gIrqLock) gUfsAsyncPort.unlockIrq ();
  if (expectedOut) *expectedOut = expected;
  if (readbackOut) *readbackOut = back;
  return ufsIrqReadbackValid (back, ah8Active);
}

static void hostPowerClearProbeQuarantine (void)
{
  __atomic_store_n (&gPolledOutstanding, 0U, __ATOMIC_RELEASE);
  if (gIrqLock && gTimeoutLock) gAsyncEngine.clearProbeQuarantine ();
  gHost.poisoned = false;
  gHost.ready = true;
}

static void hostPowerFallbackToPolled (const char *why)
{
  hostPowerMaskIrqController ();
  (void) hostPowerSetIrqEnabled (false);
  hostSetIrqModeRaw (false);
  __atomic_store_n (&native_ufs_irq_mode, 0U, __ATOMIC_RELEASE);
  __atomic_store_n (&gPolledOutstanding, 0U, __ATOMIC_RELEASE);
  if (gIrqLock && gTimeoutLock) gAsyncEngine.clearProbeQuarantine ();
  if (gHost.hc && hostPowerClocksUp ()) {
    hostWrite (0x24, 0);
    const uint32_t stale = read32 (gHost.hc, 0x20) & kUfsIrqNonFatalMask;
    if (stale) hostWrite (0x20, stale);
  }
  gHost.poisoned = false;
  gHost.ready = true;
  hostPowerLog ("power: disabling UFS IRQ mode -> polled fallback (%s)", why ? why : "IRQ verify failed");
}
#endif

// Zero copy (RootCommands.h): a kernel page's physical address, if the storage stream can reach it (gDmaLimit, from the SMMU's
// bypass width and the controller's 64-bit addressing, set at bring-up; 0 until then, so no zero copy).
static uint64_t hostDmaAddress (const void *va)
{
  const uint64_t address = ml_vtophys (reinterpret_cast<vm_offset_t> (va));
  return address && address < gDmaLimit && gDmaLimit - address >= kUfsDmaGranule ? address : 0;
}
// Direction-appropriate cache maintenance over physical PRD ranges: translates DRAM pages via the
// kernel physical aperture (per 4 KiB page, never crossing a ptov_table boundary) with one final dsb sy,
// falling back to dcache_incoherent_io_{store,flush}64 for addresses outside [gPhysBase, gPhysBase + gPhysSize).
enum : unsigned { kDmaCacheClean = 0, kDmaCacheCivac = 1, kDmaCacheInval = 2 };
static void hostDmaCachePhys (const uint32_t *table, unsigned prds, unsigned op)
{
  if (gCoherentDma && !gUfsProbing) {
    if (op == kDmaCacheInval) ufsDmaRmb ();
    else ufsDmaWmb ();
    return;
  }
  const uint64_t start = hostPerfNow ();
  uint64_t bytes = 0;
  const uint64_t physBase = static_cast<uint64_t> (gPhysBase);
  const uint64_t physSize = static_cast<uint64_t> (gPhysSize);
  if (op == kDmaCacheInval) __asm__ volatile ("dsb sy" ::: "memory");
  for (unsigned i = 0; i < prds; ++i) {
    const uint64_t basePa = uint64_t (table[4 * i]) | (uint64_t (table[4 * i + 1]) << 32);
    const uint32_t len = table[4 * i + 3] + 1U;
    bytes += len;
    if (physSize && basePa >= physBase && len <= physSize && basePa - physBase <= physSize - len) {
      for (uint32_t off = 0; off < len; off += kUfsDmaGranule) {
        const vm_offset_t va = ml_static_ptovirt (static_cast<vm_offset_t> (basePa + off));
        const uint32_t step = (len - off < kUfsDmaGranule) ? (len - off) : kUfsDmaGranule;
        uintptr_t addr = static_cast<uintptr_t> (va) & ~uintptr_t (63);
        const uintptr_t end = static_cast<uintptr_t> (va) + step;
        if (op == kDmaCacheClean) {
          for (; addr < end; addr += 64) __asm__ volatile ("dc cvac, %0" :: "r" (addr) : "memory");
        } else if (op == kDmaCacheCivac) {
          for (; addr < end; addr += 64) __asm__ volatile ("dc civac, %0" :: "r" (addr) : "memory");
        } else {
          for (; addr < end; addr += 64) __asm__ volatile ("dc ivac, %0" :: "r" (addr) : "memory");
        }
      }
    } else {
      unsigned int result = 0;
      if (op == kDmaCacheClean) dcache_incoherent_io_store64 (basePa, len, 0, &result);
      else dcache_incoherent_io_flush64 (basePa, len, 0, &result);
    }
  }
  __asm__ volatile ("dsb sy" ::: "memory");
  hostPerfSpan (kUfsPerfFlush, start, bytes);
}
static void hostDmaCleanPhysTable (const uint32_t *table, unsigned prds) { hostDmaCachePhys (table, prds, kDmaCacheClean); }
static void hostDmaCivacPhysTable (const uint32_t *table, unsigned prds) { hostDmaCachePhys (table, prds, kDmaCacheCivac); }
static void hostDmaInvalPhysTable (const uint32_t *table, unsigned prds) { hostDmaCachePhys (table, prds, kDmaCacheInval); }
extern "C" void native_ufs_set_zero_copy (int on) { gZeroCopy = on != 0; }

static void hostEnableInterrupt (void)
{
  if (hostIrqModeRaw ()) return;
  if (!gIrqLock) gIrqLock = IOSimpleLockAlloc ();
  if (!gRetryLock) gRetryLock = IOSimpleLockAlloc ();
  if (!gCpuQosLock) gCpuQosLock = IOSimpleLockAlloc ();
  if (!gCpuQosCall) gCpuQosCall = thread_call_allocate_with_priority (hostCpuQosTimerFn, nullptr, THREAD_CALL_PRIORITY_KERNEL);
  for (unsigned i = 0; i < kDeliveryWorkers; ++i) {
    if (!gDeliveryCalls[i]) {
      gDeliveryCalls[i] = thread_call_allocate_with_priority (hostDeliverCompletions, nullptr, THREAD_CALL_PRIORITY_KERNEL);
    }
  }
  if (!gTimeoutCall) {
    gTimeoutCall = thread_call_allocate_with_options (hostTimeoutWatchdog, nullptr,
                                                      THREAD_CALL_PRIORITY_KERNEL,
                                                      THREAD_CALL_OPTIONS_ONCE);
  }
  if (!gStoreRetryCall) gStoreRetryCall = thread_call_allocate_with_priority (hostStoreRetryWorker, nullptr, THREAD_CALL_PRIORITY_KERNEL);
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
  if (gRecoverEnabled && !gRecoverCall) {
    gRecoverCall = thread_call_allocate_with_priority (hostRecoverCall, nullptr, THREAD_CALL_PRIORITY_KERNEL);
    if (!gRecoverCall) IOLog ("NativeUfs: recover: thread_call allocation failed; staying quarantine-only\n");
  }
#endif
  if (!gTimeoutLock) gTimeoutLock = IOLockAlloc ();
  if (!gIrqLock || !gRetryLock || !gTimeoutLock || !gCpuQosLock || !gCpuQosCall || !gTimeoutCall || !gStoreRetryCall) return;
  for (unsigned i = 0; i < kDeliveryWorkers; ++i) {
    if (!gDeliveryCalls[i]) return;
  }
  gAsyncEngine.reset (gSlotPool.count);
  gAsyncEngine.setRecoveryEnabled (hostRecoverEnabled ());
  uint32_t readback = 0;
  uint64_t router = 0;
  if (armcpu_spi_attach (kUfsIrq, false, hostInterrupt, nullptr, &readback, &router) != kIOReturnSuccess) return;
  hostWrite (0x20, kUfsIrqUtrcs);
  gUfsQueue.enableInterrupts ();
  if (armcpu_spi_set_enabled (kUfsIrq, true) != kIOReturnSuccess) {
    gUfsQueue.maskInterrupts ();
    return;
  }
  hostSetIrqModeRaw (true);
  __atomic_store_n (&native_ufs_irq_mode, 1U, __ATOMIC_RELEASE);
  IOLog ("NativeUfs: interrupt mode enabled (INTID %u, IE %08x, %u data slots + 1 panic slot, %u delivery workers, cpu qos %u us)\n",
         kUfsIrq, kUfsIrqEnableMask, gSlotPool.poolCount (), kDeliveryWorkers, kUfsCpuQosLimitUs);
}

// The request list on a write-combined page of its own (RootTransportLayout.h): every entry serves a slot, and region A's slots use
// entries 0..n-1. With 32 entries and region A's 16 slots, region B adds slots 16..31. Any refusal (allocation, address beyond the
// stream's bypass width or 32 bits without 64-bit addressing, mapping) keeps region A's list and entries 0, 2, ...
static OSSharedPtr<IOMemoryMap> gListMap;
static IOBufferMemoryDescriptor *gListDma, *gRegionB;
extern "C" volatile uint32_t native_ufs_list_mode = 0;   // 0 list in region A (entry 2s), 1 own write-combined page, 2 also region B
static bool hostReachable (uint64_t phys, uint64_t bytes, bool wide)
{
  if (!wide && phys + bytes > 0x100000000ULL) return false;
  if (!gHost.smmu) return false;
  const uint32_t idr2 = read32 (gHost.smmu, 0x28);
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    const unsigned bits = ufsSmmuAddressBits ((idr2 >> shift) & 15);
    if (!bits || phys >= (1ULL << bits) || bytes > (1ULL << bits) - phys) return false;
  }
  return true;
}
static IOBufferMemoryDescriptor *hostContiguous (uint32_t bytes, IOOptionBits cache, bool wide, uint8_t **virt, uint64_t *phys)
{
  IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits> (kIOMemoryMapperNone) | cache, bytes, kUfsDmaGranule);
  if (!dma) return nullptr;
  IOByteCount contiguous = 0;
  *virt = static_cast<uint8_t *> (dma->getBytesNoCopy ());
  *phys = dma->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone);
  if (!*virt || !*phys || (*phys & kUfsDmaGranuleMask) || contiguous < bytes || !hostReachable (*phys, bytes, wide)) {
    dma->release ();
    return nullptr;
  }
  bzero (*virt, bytes);
  if (gCoherentDma) ufsDmaWmb ();
  else cacheCivac (*virt, bytes);
  return dma;
}
static void hostSlotsUpgrade (unsigned regionSlots, unsigned entries, bool wide)
{
  if (gListDma || regionSlots < 2 || entries < regionSlots) return;
  uint8_t *listVirt = nullptr; uint64_t listPhys = 0;
  IOBufferMemoryDescriptor *list = nullptr;
  OSSharedPtr<IOMemoryMap> map;
  IOOptionBits listCache = 0;
  bool listUncached = false;
  if (gCoherentDma) {
    // Coherent DMA path: plain Normal WB cacheable page avoids ARMv8 mismatched attributes.
    list = hostContiguous (kUfsDmaGranule, 0, wide, &listVirt, &listPhys);
    if (!list) return;
  } else {
    uint8_t *cached = nullptr;
    list = hostContiguous (kUfsDmaGranule, kIOMapWriteCombineCache, wide, &cached, &listPhys);
    if (!list) return;
    map = OSSharedPtr<IOMemoryMap> (list->createMappingInTask (kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
    listVirt = map ? reinterpret_cast<uint8_t *> (map->getVirtualAddress ()) : nullptr;
    if (!listVirt) { list->release (); return; }
    for (unsigned i = 0; i < kUfsDmaGranule; ++i) listVirt[i] = 0;
    cacheCivac (listVirt, kUfsDmaGranule);
    listCache = map->getMapOptions () & kIOMapCacheMask;
    listUncached = (listCache == kIOMapWriteCombineCache || listCache == kIOMapInhibitCache);
  }
  gListDma = list; gListMap = map; gUtrlPhys = listPhys;
  for (unsigned e = 0; e < 32; ++e) gEntrySlot[e] = -1;
  for (unsigned s = 0; s < regionSlots; ++s)
    hostSlotGeometry (s, listVirt + 32 * s, s, gHost.virt + ufsSlotUcdOffset (s), gHost.phys + ufsSlotUcdOffset (s),
                      gHost.virt + ufsSlotDataOffset (s), gHost.phys + ufsSlotDataOffset (s));
  gListUncached = listUncached;
  IOLog ("NativeUfs: UTRL upgrade phys=%llx cache=%#x uncached=%d coherent-dma=%u\n", (unsigned long long) listPhys,
         static_cast<unsigned> (listCache), listUncached ? 1 : 0, gCoherentDma ? 1U : 0U);
  unsigned total = regionSlots;
  native_ufs_list_mode = 1;
  uint8_t *b = nullptr; uint64_t bPhys = 0;
  if (regionSlots == kRegionSlots && entries >= kSlots && (gRegionB = hostContiguous (kRegionBBytes, 0, wide, &b, &bPhys))) {
    for (unsigned k = 0; k < kRegionSlots; ++k)
      hostSlotGeometry (kRegionSlots + k, listVirt + 32 * (kRegionSlots + k), kRegionSlots + k, b + k * kUcdStride,
                        bPhys + k * kUcdStride, b + kRegionBDataOffset + k * kDataMax, bPhys + kRegionBDataOffset + k * kDataMax);
    total = kSlots;
    native_ufs_list_mode = 2;
  }
  hostSlotsInit (total, gHost.lock);
  native_ufs_slots = gSlotPool.count;
}

// Bring the live controller up for reading: map, SMMU pass-through for the UFS stream, take over
// the request list, wake the device from UFS-PowerDown and wait for LUN 0 to be ready.
// `why` receives a short reason on failure.
static bool ufsBusClocksOn (unsigned gdsc, unsigned axi, unsigned ahb, unsigned aggre)
{
  auto on = [](unsigned v) { return (v & 3) && (!(v & 0x80000000U) || (v & 2)); };
  return (gdsc & 0x80000000U) && on (axi) && on (ahb) && on (aggre);
}

static bool hostDmeCmd (uint32_t command, uint32_t arg1, uint32_t arg3, uint32_t *outVal, uint32_t follow)
{
  if (!hostWaitRegister (0x30, 8, 8, 500)) return false;
  hostWrite (0x20, ufs_reset::kIsUccs | follow);
  hostWrite (0x94, arg1);
  hostWrite (0x98, 0);
  hostWrite (0x9c, arg3);
  hostWrite (0x90, command);
  bool done = hostWaitRegister (0x20, ufs_reset::kIsUccs, ufs_reset::kIsUccs, 500);
  const uint32_t result = read32 (gHost.hc, 0x98) & 0xff;
  if (done && !result && follow && !(read32 (gHost.hc, 0x20) & kUfsFatalStatus)) {
    done = hostWaitRegister (0x20, follow, follow, 500);
  }
  const uint32_t is = read32 (gHost.hc, 0x20);
  if (outVal) *outVal = read32 (gHost.hc, 0x9c);
  hostWrite (0x20, ufs_reset::kIsUccs | follow);
  if (!done || result || (is & kUfsFatalStatus)) return false;
  if (follow && ((read32 (gHost.hc, 0x30) >> 8) & 7) != 1) return false;
  return true;
}

static void hostProbeAndTuneLinkAndWb (void)
{
  struct LinkPort {
    bool dmeGet (uint16_t attr, uint32_t *val, bool peer) {
      return hostDmeCmd (peer ? 0x03U : 0x01U, uint32_t (attr) << 16, 0, val, 0);
    }
    bool dmeSet (uint16_t attr, uint32_t val, uint32_t follow) {
      return hostDmeCmd (0x02U, uint32_t (attr) << 16, val, nullptr, follow);
    }
  } lp;
  IOLockLock (gHost.lock);
  ufs_link::probeLinkState (lp, gNegotiatedLink);
  const ufs_link::UfsLinkState beforeLink = gNegotiatedLink;
  bool gearUpgraded = false, gearRolledBack = false;
  const char *gearWhy = "";
  if (gGear5Arg == 1) {
    ufs_link::negotiateGear5 (lp, beforeLink, gNegotiatedLink, &gearUpgraded, &gearRolledBack, &gearWhy);
  }
  IOLockUnlock (gHost.lock);
  if (gearUpgraded) {
    if (hostNop () != kIOReturnSuccess) {
      IOLockLock (gHost.lock);
      gearRolledBack = ufs_link::restoreLinkState (lp, beforeLink);
      ufs_link::probeLinkState (lp, gNegotiatedLink);
      IOLockUnlock (gHost.lock);
      gearUpgraded = false;
      gearWhy = "NOP OUT failed after HS-Gear5 change; rolled back";
    }
  }
  if (gGear5Arg == 1) {
    IOLog ("NativeUfs: gear5: %s (upgraded=%u rolledBack=%u tx=%u->%u rx=%u->%u)\n",
           gearWhy, gearUpgraded ? 1U : 0U, gearRolledBack ? 1U : 0U,
           beforeLink.txGear, gNegotiatedLink.txGear, beforeLink.rxGear, gNegotiatedLink.rxGear);
  }

  struct WbPort {
    bool readDesc (uint8_t idn, uint8_t index, uint8_t selector, uint8_t *out, uint32_t cap, uint32_t *outLen) {
      return hostQueryReadDesc (idn, index, selector, out, cap, outLen) == kIOReturnSuccess;
    }
    bool readFlag (uint8_t idn, uint8_t index, uint32_t *val) {
      return hostQueryRead (ufs_link::kQueryOpcodeReadFlag, idn, val, index, 0) == kIOReturnSuccess;
    }
    bool readAttr (uint8_t idn, uint8_t index, uint32_t *val) {
      return hostQueryRead (ufs_link::kQueryOpcodeReadAttr, idn, val, index, 0) == kIOReturnSuccess;
    }
    bool setFlag (uint8_t idn, uint8_t index) {
      return hostQuerySetFlag (idn, index, 0) == kIOReturnSuccess;
    }
  } wp;
  bool wbChanged = false;
  const char *wbWhy = "";
  ufs_link::probeAndEnableWb (wp, gWbArg == 1, gNegotiatedWb, &wbChanged, &wbWhy);
  ufs_link::formatLinkSummary (gLinkSummary, sizeof (gLinkSummary), gNegotiatedLink, gNegotiatedWb);
  const uint64_t busKbps = ufs_bus::clampOverrideKbps (gBusKbpsArg, gNegotiatedLink);
  __atomic_store_n (&gUfsBusVote.activeKbps, busKbps, __ATOMIC_RELEASE);
  IOLog ("NativeUfs: bus-vote: enabled=%u target_kbps=%llu override_kbps=%u (client=%u; 待对照 muyu 实时 FDT/厂商模块核实)\n",
         __atomic_load_n (&gUfsBusVote.enabled, __ATOMIC_RELAXED) ? 1U : 0U,
         (unsigned long long) busKbps, gBusKbpsArg, unsigned (MUYU_BUS_CLIENT_UFS));
  IOLog ("NativeUfs: link: %s (txTerm=%u rxTerm=%u adapt=%u ahit=%08x slots=%u listMode=%u coherent=%u zc=%u)\n",
         gLinkSummary, gNegotiatedLink.txTerm, gNegotiatedLink.rxTerm, gNegotiatedLink.adaptType,
         read32 (gHost.hc, 0x18), native_ufs_slots, native_ufs_list_mode,
         gCoherentDma ? 1U : 0U, gZeroCopy ? 1U : 0U);
  IOLog ("NativeUfs: wb: probed=%u supported=%u extFeat=%08x enabled=%u flushHib=%u type=%u avail=%u%% "
         "life=%u cur=%u sharedUnits=%u maxUnits=%u%s%s\n",
         gNegotiatedWb.probed ? 1U : 0U, gNegotiatedWb.supported ? 1U : 0U, gNegotiatedWb.extFeatures,
         gNegotiatedWb.enabled ? 1U : 0U, gNegotiatedWb.flushDuringHibernate ? 1U : 0U,
         gNegotiatedWb.bufferType, gNegotiatedWb.availPct (), gNegotiatedWb.lifeTimeEst,
         gNegotiatedWb.currentBufSize, gNegotiatedWb.sharedAllocUnits, gNegotiatedWb.maxAllocUnits,
         (gWbArg == 1 && wbWhy && wbWhy[0]) ? " note=" : "", (gWbArg == 1 && wbWhy) ? wbWhy : "");
}

static void hostRevertSmmuNonCoherent (void)
{
  if (!gHost.smmu || !gHost.cb || gUfsSmmuBank == 0xffffffffU) return;
  Sm8750AppsSmmuGuard smmuGuard (0x55465331u);
  if (!smmuGuard.held) {
    IOLog ("NativeUfs: coherence fallback: apps SMMU lock timeout; keeping existing CBAR\n");
    return;
  }
  auto put = [] (uintptr_t base, unsigned offset, uint32_t value) {
    write32 (base, offset, value);
    __asm__ volatile ("dsb sy" ::: "memory");
  };
  const uint32_t savedSctlr = read32 (gHost.cb, 0x0);
  put (gHost.cb, 0x0, 0);
  put (gHost.smmu, 0x1000 + 4 * gUfsSmmuBank, 0x10000U);
  put (gHost.cb, 0x618, ~0U);
  put (gHost.cb, 0x7f0, ~0U);
  for (unsigned loops = 0; (read32 (gHost.cb, 0x7f4) & 1) && loops < 100000; loops++) IODelay (1);
  put (gHost.cb, 0x0, savedSctlr ? savedSctlr : 0x67U);
  put (gHost.smmu, 0x68, ~0U);
  put (gHost.smmu, 0x70, ~0U);
  for (unsigned loops = 0; (read32 (gHost.smmu, 0x74) & 1) && loops < 100000; loops++) IODelay (1);
}

// Verify hardware IO coherence on cold boot (ported from UniXNU/ShengUfs PR #18 e4bff38):
// keep UTRD/UCD cache maintenance active (gUfsProbing) while skipping only data-buffer maintenance.
// On a non-snooping cold boot, roll back cleanly via hostRestartQueue to non-coherent CBAR=0x10000
// and 64-byte-strided region A / WC request list, then re-verify with NOP + LBA 1 read.
static bool probeUfsCoherence (unsigned regionSlots, unsigned entries, bool wide, const char **why)
{
  if (!gCoherentDma) {
    gUfsCoherentProbed = -2;
    return true;
  }
  uint8_t *ref = gZeroCopy ? static_cast<uint8_t *> (IOMalloc (kUfsDmaGranule)) : nullptr;
  bool haveRef = false;
  if (ref) {
    // Force full UTRD/UCD/data cache maintenance while reading the reference block so a
    // non-snooping cold boot still reads LBA 1 cleanly without poisoning gHost or returning stale zeros.
    const bool prevCoherent = gCoherentDma;
    const bool prevProbing = gUfsProbing;
    gCoherentDma = false;
    gUfsProbing = false;
    haveRef = hostRead4k (0, 1, 1, ref) == kIOReturnSuccess && memcmp (ref, "EFI PART", 8) == 0;
    gUfsProbing = prevProbing;
    gCoherentDma = prevCoherent;
    if (gHost.poisoned) {
      IOFree (ref, kUfsDmaGranule);
      *why = "coherence reference read";
      return false;
    }
  }
  IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits> (kIOMemoryMapperNone), kUfsDmaGranule, kUfsDmaGranule);
  uint8_t *probe = dma ? static_cast<uint8_t *> (dma->getBytesNoCopy ()) : nullptr;
  IOByteCount segLen = 0;
  const uint64_t phys = dma ? dma->getPhysicalSegment (0, &segLen, kIOMemoryMapperNone) : 0;
  int32_t outcome = -1;
  if (haveRef && probe && phys && !(phys & kUfsDmaGranuleMask) && segLen >= kUfsDmaGranule && phys < gDmaLimit) {
    constexpr uint32_t kUfsSmmuFaults = 0x1ffU;
    outcome = hostProbeSnoop (probe, phys, ref, [] {
      return gHost.cb && (read32 (gHost.cb, 0x58) & kUfsSmmuFaults) != 0;
    }) ? 1 : -4;
  }
  const bool abandoned = gHost.poisoned;
  if (dma && !abandoned) dma->release ();
  bool usable = true;
  if (outcome != 1) {
    IOLog ("NativeUfs: coherence probe failed (outcome=%d poisoned=%u); falling back to non-coherent DMA\n",
           static_cast<int> (outcome), abandoned ? 1U : 0U);
    usable = hostRestartQueue (why, [=] {
      gCoherentDma = false;
      hostRevertSmmuNonCoherent ();
      if (gRegionB) { gRegionB->release (); gRegionB = nullptr; }
      if (gListDma) { gListDma->release (); gListDma = nullptr; }
      gListMap.reset ();
      gUtrlPhys = 0;
      hostSlotGeometryRegionA (regionSlots);
      hostSlotsInit (regionSlots, gHost.lock);
      native_ufs_slots = gSlotPool.count;
      native_ufs_list_mode = 0;
      hostSlotsUpgrade (regionSlots, entries, wide);
    });
    if (usable && haveRef) {
      uint8_t *again = static_cast<uint8_t *> (IOMalloc (kUfsDmaGranule));
      if (again) {
        if (hostRead4k (0, 1, 1, again) != kIOReturnSuccess || memcmp (again, ref, kUfsDmaGranule) != 0) {
          gHost.ready = false;
          gHost.poisoned = true;
          *why = "read after the coherence fallback";
          usable = false;
        }
        IOFree (again, kUfsDmaGranule);
      }
    }
  }
  if (ref) IOFree (ref, kUfsDmaGranule);
  gUfsCoherentProbed = outcome;
  return usable;
}

static bool hostBringUp (const char **why)
{
  if (gHost.poisoned) {
    *why = "transport quarantined";
    return false;
  }
  if (gHost.ready) {
    return true;
  }
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
  // UniXNU-piano: never touch the controller with its power domain or bus clocks off (a stalled bus access hangs the CPU).
  {
    rootStage ("GCC power and clocks");
    OSSharedPtr<IOMemoryMap> gccMap;
    uintptr_t gcc = mapPhys (GCC_BASE + GCC_UFS_PAGE_OFFSET, 0x1000, gccMap);
    if (!gcc) {
      *why = "GCC map";
      return false;
    }
    uint32_t gdsc = read32 (gcc, GCC_UFS_PHY_GDSCR - GCC_UFS_PAGE_OFFSET), axi = read32 (gcc, GCC_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET);
    uint32_t ahb = read32 (gcc, GCC_UFS_PHY_AHB_ENABLE - GCC_UFS_PAGE_OFFSET), aggre = read32 (gcc, GCC_AGGRE_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET);
    IOLog ("NativeUfs: GCC gdsc=%08x axi=%08x ahb=%08x aggre=%08x\n", gdsc, axi, ahb, aggre);
    if (!ufsBusClocksOn (gdsc, axi, ahb, aggre)) {
      *why = "UFS power/clocks off after the firmware; cold initialization required";
      return false;
    }
    probePowerTcsrBoot ();
  }
#endif
  rootStage ("controller map");
  gHost.hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, gHost.hcMap);
  if (!gHost.hc) {
    *why = "controller map";
    return false;
  }
  IOLog ("NativeUfs: HC cap=%08x ver=%08x hcs=%08x hce=%08x is=%08x\n", read32 (gHost.hc, 0x00), read32 (gHost.hc, 0x08),
         read32 (gHost.hc, 0x30), read32 (gHost.hc, 0x34), read32 (gHost.hc, 0x20));
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.cap = read32 (gHost.hc, 0x00);
    gRootDiagnostic.version = read32 (gHost.hc, 0x08);
    gRootDiagnostic.hcs = read32 (gHost.hc, 0x30);
    gRootDiagnostic.hce = read32 (gHost.hc, 0x34);
  }
  rootStage ("DMA allocation");
  // All kSlots command slots when the region is physically contiguous and addressable, else slot 0's original layout alone. The
  // request list must also have entries for them (CAP.NUTRS, entries 0, 2, ...).
  const bool wide = read32 (gHost.hc, 0) & 0x01000000;
  const unsigned entries = (read32 (gHost.hc, 0) & 0x1f) + 1;
  unsigned slots = (entries + 1) / 2 < kRegionSlots ? (entries + 1) / 2 : kRegionSlots;
  gHost.lock = IOLockAlloc ();
  // Smaller regions keep the same layout for their first slots: 16, then 8, then 1.
  const uint32_t sizes[3] = { uint32_t (kDmaBytes), uint32_t (kDmaBytesEightSlots), uint32_t (kDmaBytesOneSlot) };
  const unsigned counts[3] = { kRegionSlots, 8, 1 };
  for (unsigned attempt = 0; attempt < 3 && !gHost.virt; ++attempt) {
    const uint32_t bytes = sizes[attempt];
    if (counts[attempt] > slots && counts[attempt] > 1) continue;
    IOLog ("NativeUfs: DMA attempt %u: %u bytes (slots %u, wide %d)\n", attempt, bytes, slots, wide);
    IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone),
      bytes, kUfsDmaGranule);
    if (!dma) continue;
    uint8_t *virt = static_cast<uint8_t *> (dma->getBytesNoCopy ());
    IOByteCount contiguous = 0;
    uint64_t phys = dma->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone);
    IOLog ("NativeUfs: DMA virt=%p phys=%llx contiguous=%llx\n", virt, (unsigned long long) phys, (unsigned long long) contiguous);
    gRootDiagnostic.dma = phys;
    gRootDiagnostic.contiguous = contiguous;
    if (!virt || !phys || (phys & kUfsDmaGranuleMask) || contiguous < bytes || (!wide && phys + bytes > 0x100000000ULL)) {
      dma->release ();
      continue;
    }
    gHost.dma = dma; gHost.virt = virt; gHost.phys = phys; gHost.dmaBytes = bytes;
  }
  if (!gHost.virt || !gHost.lock) {
    *why = !gHost.lock ? "dma buffer" : "DMA address/contiguity";
    return false;
  }
  const unsigned regionSlots = gHost.dmaBytes == kDmaBytes ? slots : gHost.dmaBytes == kDmaBytesEightSlots ? (slots < 8 ? slots : 8) : 1;
  IOLog ("NativeUfs: DMA region %u bytes, %u slots\n", gHost.dmaBytes, regionSlots);
  hostSlotGeometryRegionA (regionSlots);
  hostSlotsInit (regionSlots, gHost.lock);
  native_ufs_slots = gSlotPool.count;
  IOLog ("NativeUfs: slots initialised (%u)\n", gSlotPool.count);
  bzero (gHost.virt, gHost.dmaBytes);
  IOLog ("NativeUfs: DMA region cleared\n");
  if (gCoherentDma) {
    ufsDmaWmb ();
    IOLog ("NativeUfs: DMA region ordered (coherent)\n");
  } else {
    cacheCivac (gHost.virt, gHost.dmaBytes);
    IOLog ("NativeUfs: DMA region cleaned to PoC\n");
  }
  uint32_t report[3] = { 0, 0, 0 };
  rootStage ("SMMU and request list");
  if (!hostStopQueue (why)) return false;
  configureStorageStream (kUfsStream, gHost.smmuMap, report, gHost.phys, gHost.dmaBytes);
  gHost.smmu = gHost.smmuMap->getVirtualAddress ();
  gUfsSmmuBank = report[0] >> 16;
  uint32_t idr1 = read32 (gHost.smmu, 0x24);
  gHost.cb = gHost.smmu + ((1U << (((idr1 >> 28) & 7) + 1)) + (report[0] >> 16)) * kUfsIommuGranule;
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.gfsrBefore = read32 (gHost.smmu, 0x48);
    gRootDiagnostic.fsrBefore = read32 (gHost.cb, 0x58);
    gRootDiagnostic.smmuId2 = read32 (gHost.smmu, 0x28);
    gRootDiagnostic.cba2r = read32 (gHost.smmu, 0x1800 + 4 * (report[0] >> 16));
  }
  {
    uint64_t limit = wide ? ~0ULL : 0x100000000ULL;
    const uint32_t idr2 = gHost.smmu ? read32 (gHost.smmu, 0x28) : 0;
    for (unsigned shift = 0; shift <= 8; shift += 4) {
      const unsigned bits = ufsSmmuAddressBits ((idr2 >> shift) & 15);
      const uint64_t width = bits ? (bits >= 64 ? ~0ULL : 1ULL << bits) : 0;
      if (width < limit) limit = width;
    }
    gDmaLimit = limit;
  }
  hostSlotsUpgrade (regionSlots, entries, wide);
  if (!hostStartQueue (why)) return false;
  rootStage ("NOP OUT");
  // NOP OUT proves the transport before touching the SCSI layer.
  if (hostNop () != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "NOP OUT";
    return false;
  }
  uint32_t power = 0;
  rootStage ("power mode query");
  if (hostQueryRead (0x03, 0x02, &power) != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "power mode query";
    return false;
  }
  gRootDiagnostic.power = power;
  if ((power & 0xff) != 0x11) {
    rootStage ("device wake");
    // START STOP UNIT, power condition ACTIVE, to the UFS Device well-known LU (as Linux resumes).
    uint8_t ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };
    uint32_t scsi = 0;
    if (hostScsi (0xd0, ssu, 6, false, 0, 500000, &scsi) != kIOReturnSuccess) {
      gHost.ready = false;
      *why = "wake (START STOP UNIT)";
      return false;
    }
    IOSleep (50);
  }
  rootStage ("LUN ready");
  for (unsigned attempt = 0; attempt < 20; attempt++) {
    uint8_t tur[6] = { 0, 0, 0, 0, 0, 0 };
    uint32_t scsi = 0;
    if (hostScsi (0, tur, 6, false, 0, 200000, &scsi) == kIOReturnSuccess) {
      gHost.ready = true;
      if (!probeUfsCoherence (regionSlots, entries, wide, why)) {
        gHost.ready = false;
        return false;
      }
      hostProbeAndTuneLinkAndWb ();
      if (gHost.poisoned) {
        gHost.ready = false;
        *why = "transport quarantined during link/WriteBooster probe";
        return false;
      }
      hostEnableInterrupt ();
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
      if (hostRecoverEnabled () || gPowerArg) {
        XnuResetPort snapPort { gSlotPool.count > 1 ? ufsSlot (gSlotPool.allocPanic ()) : ufsSlot (0) };
        gLinkSnapshot = ufs_reset::take (snapPort);
        IOLog ("NativeUfs: recover: link snapshot taken (local %u/%u, peer %u/%u)\n",
               unsigned (__builtin_popcount (gLinkSnapshot.localOk)), ufs_reset::kLocals,
               unsigned (__builtin_popcount (gLinkSnapshot.peerOk)), ufs_reset::kPeers);
      }
      // Wave 3 Auto-Hibern8 (native-ufs-ah8=1, default OFF): requires native-ufs-recover=1 for UHES/UHXS error recovery.
      // Stock SM8635 live FDT declares qcom,broken-ahit-wa; validate carefully in CP3 A/B before changing default.
      MuyuConfig::Source ahitSrc = MuyuConfig::Source::Default;
      MuyuConfig::Options ahitOpts;
      ahitOpts.adtPath = "/arm-io/ufs";
      ahitOpts.outSource = &ahitSrc;
      const uint32_t ahitMs = MuyuConfig::get ("native-ufs-ahit", uint32_t(0), ahitOpts);
      if (gAh8Enabled) {
        if (!hostRecoverEnabled ()) {
          IOLog ("NativeUfs: auto-hibernate: native-ufs-ah8=1 refused: requires native-ufs-recover=1 for UHES/UHXS recovery; AHIT stays 0\n");
        } else {
          const uint32_t targetMs = (ahitSrc != MuyuConfig::Source::Default && ahitMs) ? ahitMs : kAhitDefaultMs;
          hostAutoHibernateStart (targetMs, true);
        }
      } else if (ahitSrc != MuyuConfig::Source::Default) {
        hostAutoHibernateStart (ahitMs, false);
      }
#endif
      return true;
    }
    if (gHost.poisoned) break;
    IOSleep (10);
  }
  gHost.ready = false;
  *why = "LUN 0 not ready";
  return false;
}
}

namespace {
#include "RootLayout.h"
#include "RootWindowRead.h"
#include "RootPublication.h"

}

// Persistent Data uses the dedicated GPT partition.
namespace {
struct StoreGeometry {
  uint64_t entriesLba;
  uint32_t headerCrc, entriesCrc, entryCount;
};
StoreGeometry gStoreGeometry;
bool gLayoutReady;
static bool layoutReady ()
{
  return __atomic_load_n (&gLayoutReady, __ATOMIC_ACQUIRE);
}
static unsigned storeMode (void)
{
  static int cached = -1;
  if (cached < 0) {
    MuyuConfig::Options opts;
    opts.adtPath = "/arm-io/ufs";
    uint32_t value = MuyuConfig::get ("data-persist", uint32_t(0), opts);
    if (value > 2) value = 0;
#if !NATIVE_UFS_DATA_WRITES
    if (value == 2) value = 0;
#endif
    cached = static_cast<int> (value);
  }
  return static_cast<unsigned> (cached);
}
}

extern "C" unsigned native_ufs_store_mode (void) { return storeMode (); }
extern "C" uint32_t native_ufs_max_io_bytes (void) { return gMaxIoBytes; }

// Returns 1 and the first absolute 4096-byte LBA of the window, 0 on refusal (reason in *why, may be null).
// The window starts at the partition's first block whatever its size, so every store on a partition has its header in the same
// block: a kernel whose Data size differs from the installed store's (a build for another layout) finds that header and keeps
// the store (PersistOverlay checkHeader 3), where a window placed by its own size would start inside the other store's pages.
extern "C" int native_ufs_store_open (uint64_t blocks, uint64_t *firstLba, const char **why)
{
  const char *reason = "";
  int ok = 0;
  if (!storeMode ()) reason = "off";
  else if (!layoutReady () || !gHost.ready) reason = "no root layout";
  else if (gStoreRegionBlocks) reason = "already open";
  else if (!gAllowedData.fits (blocks) || !ufsRangeFitsRead10 (gAllowedData.first, blocks)) reason = "no suitable Data partition";
  else {
    gStoreRegionFirst = gAllowedData.first;
    gStoreRegionBlocks = blocks;
    if (firstLba) *firstLba = gStoreRegionFirst;
    ok = 1;
  }
  if (why) *why = reason;
  return ok;
}

// UniXNU-piano: NativeRamBlock publishes the Data disk from a thread that can run before the root layout is read; it waits on this
// before opening its store. 1 ready, 0 root bring-up still running, -1 it failed (the store will never open).
extern "C" int native_ufs_store_ready (void)
{
  if (layoutReady () && gHost.ready) return 1;
  return native_ufs_root_failure ? -1 : 0;
}

// Store window commands, in mach_absolute_time ticks: count and time of reads, writes and cache flushes, and the longest single call.
extern "C" volatile uint64_t native_ufs_store_rd_ops = 0, native_ufs_store_rd_ticks = 0, native_ufs_store_wr_ops = 0,
                             native_ufs_store_wr_ticks = 0, native_ufs_store_sync_ops = 0, native_ufs_store_sync_ticks = 0,
                             native_ufs_store_max_ticks = 0;
static void storeAccount (volatile uint64_t *ops, volatile uint64_t *ticks, uint64_t t0)
{
  const uint64_t spent = mach_absolute_time () - t0;
  __atomic_fetch_add (ops, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (ticks, spent, __ATOMIC_RELAXED);
  uint64_t seen = native_ufs_store_max_ticks;
  while (spent > seen && !__atomic_compare_exchange_n (&native_ufs_store_max_ticks, &seen, spent, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
}
namespace {
static void hostAccountStoreOp (bool write, uint64_t t0)
{
  storeAccount (write ? &native_ufs_store_wr_ops : &native_ufs_store_rd_ops,
                write ? &native_ufs_store_wr_ticks : &native_ufs_store_rd_ticks, t0);
}
}

extern "C" int native_ufs_store_read (uint64_t rel, uint32_t blocks, void *dst)
{
  if (!gStoreRegionBlocks || !dst || !blocks || rel >= gStoreRegionBlocks || blocks > gStoreRegionBlocks - rel) return 0;
  const uint64_t t0 = mach_absolute_time ();
  int ok = 1;
  if (blocks > kXferMax / 4096 && hostInterruptMode ()) {
    if (hostTransferBatch4k (false, false, 0, gStoreRegionFirst + rel, blocks, dst) != kIOReturnSuccess) ok = 0;
    storeAccount (&native_ufs_store_rd_ops, &native_ufs_store_rd_ticks, t0);
    return ok;
  }
  while (blocks) {
    uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t> (kXferMax / 4096) : blocks;
    if (hostRead4k (0, gStoreRegionFirst + rel, chunk, dst) != kIOReturnSuccess) { ok = 0; break; }
    dst = static_cast<uint8_t *> (dst) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  storeAccount (&native_ufs_store_rd_ops, &native_ufs_store_rd_ticks, t0);
  return ok;
}

static int storeWrite (uint64_t rel, uint32_t blocks, const void *src, bool fua)
{
  if (storeMode () != 2 || !gStoreRegionBlocks || !src || !blocks || rel >= gStoreRegionBlocks ||
      blocks > gStoreRegionBlocks - rel) return 0;
  const uint64_t t0 = mach_absolute_time ();
  int ok = 1;
  if (blocks > kXferMax / 4096 && hostInterruptMode ()) {
    if (hostTransferBatch4k (true, fua, 0, gStoreRegionFirst + rel, blocks, const_cast<void *> (src)) != kIOReturnSuccess) ok = 0;
    storeAccount (&native_ufs_store_wr_ops, &native_ufs_store_wr_ticks, t0);
    return ok;
  }
  while (blocks) {
    uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t> (kXferMax / 4096) : blocks;
    if (hostWrite4k (0, gStoreRegionFirst + rel, chunk, src, fua) != kIOReturnSuccess) { ok = 0; break; }
    src = static_cast<const uint8_t *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  storeAccount (&native_ufs_store_wr_ops, &native_ufs_store_wr_ticks, t0);
  return ok;
}

// Forced unit access: durable on completion (used for store header and metadata).
extern "C" int native_ufs_store_write (uint64_t rel, uint32_t blocks, const void *src)
{
  return storeWrite (rel, blocks, src, true);
}

// Write-back data write (no FUA); durability is enforced by native_ufs_store_sync() (SYNCHRONIZE CACHE(10)).
extern "C" int native_ufs_store_write_cached (uint64_t rel, uint32_t blocks, const void *src)
{
  return storeWrite (rel, blocks, src, false);
}

// Non-blocking asynchronous store read/write (single command <= kXferMax); completion callback finishes the I/O.
// Returns: 1 submitted (callback will fire once), -1 refused before submission (caller may fall back to chunked
// sync I/O), 0 store/transport error.
extern "C" int native_ufs_store_read_async (uint64_t rel, uint32_t blocks, void *dst,
                                            void (*cb) (void *ctx, int ok, bool live), void *ctx)
{
  if (!cb || !gStoreRegionBlocks || !dst || !blocks || rel >= gStoreRegionBlocks || blocks > gStoreRegionBlocks - rel ||
      !gHost.ready || gHost.poisoned || hostAsyncPoisoned ()) return 0;
  if (blocks > kXferMax / 4096) return -1;
  const IOReturn r = hostStoreSubmitAsync (false, false, gStoreRegionFirst + rel, blocks, dst, cb, ctx);
  if (r != kIOReturnSuccess) return r == kIOReturnUnsupported ? -1 : 0;
  return 1;
}

extern "C" int native_ufs_store_write_async (uint64_t rel, uint32_t blocks, const void *src, int fua,
                                             void (*cb) (void *ctx, int ok, bool live), void *ctx)
{
  if (!cb || storeMode () != 2 || !gStoreRegionBlocks || !src || !blocks || rel >= gStoreRegionBlocks ||
      blocks > gStoreRegionBlocks - rel || !gHost.ready || gHost.poisoned || hostAsyncPoisoned ()) return 0;
  if (blocks > kXferMax / 4096) return -1;
  const IOReturn r = hostStoreSubmitAsync (true, fua != 0, gStoreRegionFirst + rel, blocks, const_cast<void *> (src), cb, ctx);
  if (r != kIOReturnSuccess) return r == kIOReturnUnsupported ? -1 : 0;
  return 1;
}

// A lost watchdog or completion wake must not strand the RamBlock waiter.
// Called from a worker without its wait lock, with a submitted batch pinned.
extern "C" void native_ufs_store_recover_wait (void)
{
  if (!hostPowerClocksUp ()) return;
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
  if (!hostPowerCanTouchMmio ()) return;
#endif
  gAsyncEngine.checkTimeouts (mach_absolute_time ());
  gAsyncEngine.drainCompletions ();
}

// Non-blocking zero-copy batch. A positive short count is a failed batch
// with exactly that many callbacks still owned by the transport.
// Returns: -1 refused before any doorbell (fallback), 0 transport/bounds error, >0 sub-commands submitted.
extern "C" int native_ufs_store_submit_pages_batch_async (int write, int fua, uint64_t rel, uint32_t blocks,
                                                          void *mdPtr, uint64_t baseOffset,
                                                          void (*cb) (void *ctx, int ok, bool live), void *ctx)
{
  if (!cb || !mdPtr || !gStoreRegionBlocks || !blocks || rel >= gStoreRegionBlocks ||
      blocks > gStoreRegionBlocks - rel) return 0;
  if (write && storeMode () != 2) return 0;
  IOMemoryDescriptor *md = static_cast<IOMemoryDescriptor *> (mdPtr);
  struct Segments {
    IOMemoryDescriptor *md;
    uint64_t operator() (uint64_t at, uint64_t *length) {
      IOByteCount seg = 0;
      const addr64_t addr = md->getPhysicalSegment (at, &seg, kIOMemoryMapperNone);
      *length = seg;
      return addr;
    }
  } segments = { md };
  return hostStoreSubmitPagesBatchAsync (write != 0, fua != 0, gStoreRegionFirst + rel, blocks,
                                         segments, baseOffset, cb, ctx);
}

// Per-layer UFS timing counters in mach_absolute_time ticks for diagnostics:
// out[0]=completions, out[1]=devTicks (submit->IRQ), out[2]=irq2cbCount, out[3]=irq2cbTicks, out[4]=qosHolds, out[5]=qosHeldTicks.
extern "C" void native_ufs_perf_snapshot (uint64_t out[6])
{
  if (!out) return;
  out[0] = __atomic_load_n (&gAsyncEngine.completions, __ATOMIC_RELAXED);
  out[1] = __atomic_load_n (&gAsyncEngine.devTicks, __ATOMIC_RELAXED);
  out[2] = __atomic_load_n (&gAsyncEngine.irq2cbCount, __ATOMIC_RELAXED);
  out[3] = __atomic_load_n (&gAsyncEngine.irq2cbTicks, __ATOMIC_RELAXED);
  out[4] = __atomic_load_n (&gCpuQos.holds, __ATOMIC_RELAXED);
  uint64_t held = __atomic_load_n (&gCpuQos.heldTicks, __ATOMIC_RELAXED);
  if (gCpuQosLock) {
    IOSimpleLockLock (gCpuQosLock);
    held = gCpuQos.heldTicks;
    if (gCpuQos.handle >= 0) {
      const uint64_t now = mach_absolute_time ();
      if (now > gCpuQos.since) held += now - gCpuQos.since;
    }
    IOSimpleLockUnlock (gCpuQosLock);
  }
  out[5] = held;
}

extern "C" int native_ufs_store_sync (void)
{
  if (storeMode () != 2 || !gStoreRegionBlocks) return 0;
  const uint64_t t0 = mach_absolute_time ();
  const int ok = hostSyncCache () == kIOReturnSuccess ? 1 : 0;
  storeAccount (&native_ufs_store_sync_ops, &native_ufs_store_sync_ticks, t0);
  return ok;
}

// Unmap of the store's freed pages (RootUnmap.h). native_ufs_store_unmap_open asks LUN 0, once the window is open read-write, what
// Linux's sd asks it: READ CAPACITY(16), the Block Limits and the Logical Block Provisioning VPD pages. When the LU supports UNMAP
// it returns 1 with the blocks per command in *maxBlocks, and native_ufs_store_unmap may then unmap the window's blocks from `floor`
// on (the caller's page area; the window blocks below it, the store's header and bitmap, never). 0 with the reason in *why otherwise,
// and nothing is ever unmapped.
static uint64_t gStoreUnmapFailures;   // the first four get a console line
static volatile uint32_t gStoreUnmapMultiBroken = 0;
extern "C" int native_ufs_store_unmap_open (uint64_t floor, uint32_t *maxBlocks, const char **why)
{
  const char *reason = "";
  *maxBlocks = 0;
#if !NATIVE_UFS_DATA_WRITES
  (void) floor;
  reason = "this NativeUfs writes nothing";
#else
  if (storeMode () != 2) reason = "the store is not read-write";
  else if (!layoutReady () || !gHost.ready) reason = "no root layout";
  else if (!gStoreRegionBlocks) reason = "no store window";
  else if (gStoreUnmapFloor) reason = "already open";
  else if (floor < 2 || floor >= gStoreRegionBlocks) reason = "no page area in the window";
  else {
    uint8_t rc16[32] = {}, b0[64] = {}, b2[8] = {};
    uint32_t rc16Bytes = 0, b0Bytes = 0, b2Bytes = 0, rcScsi = 0, b0Scsi = 0, b2Scsi = 0;
    // READ CAPACITY(16) (SBC-4: 9Eh, service action 10h, allocation length in bytes 10..13); INQUIRY with EVPD (SPC-4: 12h, page
    // code in byte 2, allocation length in bytes 3..4). An LU that refuses a page answers CHECK CONDITION: the page is absent.
    const uint8_t readCapacity[16] = { 0x9e, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, sizeof rc16, 0, 0 };
    const uint8_t blockLimits[6] = { 0x12, 1, 0xb0, 0, sizeof b0, 0 };
    const uint8_t provisioning[6] = { 0x12, 1, 0xb2, 0, sizeof b2, 0 };
    const IOReturn rc = hostScsiReadShort (0, readCapacity, sizeof readCapacity, sizeof rc16, rc16, &rc16Bytes, &rcScsi);
    if (rc == kIOReturnSuccess && hostScsiReadShort (0, blockLimits, sizeof blockLimits, sizeof b0, b0, &b0Bytes, &b0Scsi) != kIOReturnSuccess)
      b0Bytes = 0;
    if (rc == kIOReturnSuccess && hostScsiReadShort (0, provisioning, sizeof provisioning, sizeof b2, b2, &b2Bytes, &b2Scsi) != kIOReturnSuccess)
      b2Bytes = 0;
    UfsUnmapLimits limits;
    const uint32_t max = ufsUnmapSupport (rc16, rc16Bytes, b0, b0Bytes, b2, b2Bytes, &limits, &reason);
    IOLog ("NativeUfs: unmap probe: READ CAPACITY(16) %#x/%#x (%u bytes) LBPME %u LBPRZ %u; Block Limits VPD %#x (%u bytes): max %u "
           "blocks, %u descriptors, granularity %u, alignment %u; Provisioning VPD %#x (%u bytes) LBPU %u\n", rc, rcScsi, rc16Bytes,
           rc16[14] >> 7 & 1, rc16[14] >> 6 & 1, b0Scsi, b0Bytes, limits.deviceMaxBlocks, limits.maxDescriptors, limits.granularity,
           limits.alignment, b2Scsi, b2Bytes, b2Bytes >= 8 ? b2[5] >> 7 : 0);
    if (max) {
      gStoreUnmapMax = max;
      gStoreUnmapMaxDescs = limits.maxDescriptors < kUfsUnmapMaxBatchDescs
                              ? limits.maxDescriptors : kUfsUnmapMaxBatchDescs;
      gStoreUnmapFloor = floor;
      *maxBlocks = max;
    }
  }
#endif
  if (why) *why = reason;
  return *maxBlocks != 0;
}

// UNMAP of the window's blocks [rel, rel + blocks), in commands of at most the LU's limit. Only inside the page area that
// native_ufs_store_unmap_open was given (and hostIssue checks every command again). 1 done, 0 refused or failed (the blocks then
// hold what they held, or zeros where the device got to them).
extern "C" int native_ufs_store_unmap (uint64_t rel, uint64_t blocks)
{
  uint64_t lba = 0;
  if (!gStoreUnmapFloor || !ufsUnmapWindowRun (gStoreRegionFirst, gStoreRegionBlocks, gStoreUnmapFloor, rel, blocks, &lba)) return 0;
  while (blocks) {
    const uint32_t chunk = blocks > gStoreUnmapMax ? gStoreUnmapMax : static_cast<uint32_t> (blocks);
    uint32_t scsi = 0, sense = 0;
    const IOReturn status = hostUnmap4k (lba, chunk, &scsi, &sense);
    if (status != kIOReturnSuccess) {
      const uint64_t failures = __atomic_add_fetch (&gStoreUnmapFailures, 1, __ATOMIC_RELAXED);
      if (failures <= 4)
        IOLog ("NativeUfs: UNMAP of %u blocks at LBA %llu failed: %#x, SCSI status %#x, sense %05x%s\n", chunk, lba, status, scsi,
               sense, failures == 4 ? " (later failures are only counted by NativeRamBlock)" : "");
      return 0;
    }
    lba += chunk;
    blocks -= chunk;
  }
  return 1;
}

// Multi-descriptor UNMAP batch: packs validated runs into SBC-4 UNMAP commands respecting both
// gStoreUnmapMaxDescs and gStoreUnmapMax (sum of LBA counts per command). Falls back cleanly to
// single-descriptor UNMAP if a device refuses a multi-descriptor command with CHECK CONDITION.
extern "C" int native_ufs_store_unmap_multi (const uint64_t *rels, const uint64_t *counts, uint32_t n,
                                             uint64_t *unmappedPages, uint32_t *failedExtents)
{
  if (unmappedPages) *unmappedPages = 0;
  if (failedExtents) *failedExtents = 0;
  if (!gStoreUnmapFloor || !rels || !counts || !n) return 0;
  unsigned maxDescs = (gStoreUnmapMaxDescs && !__atomic_load_n (&gStoreUnmapMultiBroken, __ATOMIC_RELAXED))
                        ? gStoreUnmapMaxDescs : 1U;
  if (maxDescs > kUfsUnmapMaxBatchDescs) maxDescs = kUfsUnmapMaxBatchDescs;
  // Keep stack frame strictly under -Wframe-larger-than=2048 when NATIVE_UFS_DATA_WRITES=1.
  constexpr unsigned kStackFallbackDescs = 32;
  UfsUnmapDesc fallbackBatch[kStackFallbackDescs];
  UfsUnmapDesc *batch = fallbackBatch;
  size_t heapBytes = 0;
  if (maxDescs > kStackFallbackDescs) {
    const size_t bytes = sizeof (UfsUnmapDesc) * maxDescs;
    UfsUnmapDesc *allocated = static_cast<UfsUnmapDesc *> (IOMallocData (bytes));
    if (allocated) {
      batch = allocated;
      heapBytes = bytes;
    } else {
      maxDescs = kStackFallbackDescs;
    }
  }
  uint64_t totalUnmapped = 0;
  uint32_t totalFailed = 0;
  auto flushBatch = [&] (unsigned count, uint64_t batchBlocks) {
    if (!count) return;
    uint32_t scsi = 0, sense = 0;
    IOReturn status = hostUnmapMulti4k (batch, count, &scsi, &sense);
    if (status == kIOReturnSuccess) {
      totalUnmapped += batchBlocks;
      return;
    }
    if (count > 1) {
      if (scsi == 0x02) __atomic_store_n (&gStoreUnmapMultiBroken, 1U, __ATOMIC_RELAXED);
      for (unsigned i = 0; i < count; ++i) {
        if (hostUnmap4k (batch[i].lba, batch[i].blocks, &scsi, &sense) == kIOReturnSuccess) {
          totalUnmapped += batch[i].blocks;
        } else {
          ++totalFailed;
          const uint64_t failures = __atomic_add_fetch (&gStoreUnmapFailures, 1, __ATOMIC_RELAXED);
          if (failures <= 4)
            IOLog ("NativeUfs: UNMAP (fallback) of %u blocks at LBA %llu failed: %#x, SCSI %#x, sense %05x\n",
                   batch[i].blocks, batch[i].lba, status, scsi, sense);
        }
      }
      return;
    }
    ++totalFailed;
    const uint64_t failures = __atomic_add_fetch (&gStoreUnmapFailures, 1, __ATOMIC_RELAXED);
    if (failures <= 4)
      IOLog ("NativeUfs: UNMAP of %u blocks at LBA %llu failed: %#x, SCSI %#x, sense %05x\n",
             batch[0].blocks, batch[0].lba, status, scsi, sense);
  };
  unsigned batchCount = 0;
  uint64_t batchBlocks = 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint64_t lba = 0, left = counts[i];
    if (!ufsUnmapWindowRun (gStoreRegionFirst, gStoreRegionBlocks, gStoreUnmapFloor, rels[i], left, &lba)) {
      ++totalFailed;
      continue;
    }
    while (left) {
      const uint32_t chunk = left > gStoreUnmapMax ? gStoreUnmapMax : static_cast<uint32_t> (left);
      if (batchCount && (batchCount >= maxDescs || batchBlocks + chunk > gStoreUnmapMax)) {
        flushBatch (batchCount, batchBlocks);
        batchCount = 0;
        batchBlocks = 0;
      }
      batch[batchCount++] = { lba, chunk };
      batchBlocks += chunk;
      lba += chunk;
      left -= chunk;
    }
  }
  flushBatch (batchCount, batchBlocks);
  if (heapBytes) IOFreeData (batch, heapBytes);
  if (unmappedPages) *unmappedPages = totalUnmapped;
  if (failedExtents) *failedExtents = totalFailed;
  return totalFailed == 0 ? 1 : 0;
}

// ---- UniPro attributes (read only) --------------------------------------------------------------------------------
// DME_GET through the UIC command registers (UFSHCI 5.6): wait for HCS.UCRDY, write UCMDARG1..3 and UICCMD, poll IS.UCCS, read the
// result code (UCMDARG2[7:0]) and the value (UCMDARG3). Interrupts stay masked, so completion is polled. Under the slot pool lock: one
// UIC command at a time. Returns 1 with *value, 0 on refusal, timeout or a nonzero result code (*value then holds 0xffff0000 | code).
extern "C" int native_ufs_dme_get (uint32_t attribute, uint32_t selector, uint32_t *value)
{
  if (!gHost.ready || !value || gHostPanic || !hostPowerClocksUp ()) return 0;
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
  if (!hostPowerCanTouchMmio ()) return 0;
#endif
  IOLockLock (gHost.lock);
  int ok = 0;
  *value = 0xffffffffU;
  // UniXNU-piano: not while a system sleep holds the queue (the link is going into, or is in, Hibern8: RootPower.h).
  if (hostPowerClocksUp () && !gHostHeld && hostWaitRegister (0x30, 1U << 3, 1U << 3)) {
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
    if (hostPowerCanTouchMmio ()) {
#endif
    hostWrite (0x20, 1U << 10);                       // clear a stale UIC completion
    hostWrite (0x94, (attribute << 16) | (selector & 0xffff));
    hostWrite (0x98, 0);
    hostWrite (0x9c, 0);
    hostWrite (0x90, 0x01);                           // DME_GET
    if (hostWaitRegister (0x20, 1U << 10, 1U << 10)) {
      const uint32_t code = read32 (gHost.hc, 0x98) & 0xff;
      if (!code) { *value = read32 (gHost.hc, 0x9c); ok = 1; }
      else *value = 0xffff0000U | code;
      hostWrite (0x20, 1U << 10);
    }
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
    }
#endif
  }
  IOLockUnlock (gHost.lock);
  return ok;
}

extern "C" int native_ufs_part_find (const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks)
{
  if (!gHost.ready || !name || !lun || !first || !blocks) return 0;
  uint8_t *buffer = static_cast<uint8_t *> (IOMalloc (4096));
  if (!buffer) return 0;
  int found = 0;
  const size_t length = strlen (name);
  for (uint32_t l = 0; l < 6 && !found; ++l) {
    if (hostRead4k (static_cast<uint8_t> (l), 1, 1, buffer) != kIOReturnSuccess || memcmp (buffer, "EFI PART", 8)) continue;
    uint64_t entriesLba;
    uint32_t count, size;
    memcpy (&entriesLba, buffer + 72, 8);
    memcpy (&count, buffer + 80, 4);
    memcpy (&size, buffer + 84, 4);
    if (size < 128 || size > 4096 || count > 512) continue;
    for (uint32_t i = 0; i < count && !found; ++i) {
      const uint64_t at = static_cast<uint64_t> (i) * size;
      if (i == 0 || at % 4096 < size) {
        if (hostRead4k (static_cast<uint8_t> (l), entriesLba + at / 4096, 1, buffer) != kIOReturnSuccess) break;
      }
      const uint8_t *entry = buffer + at % 4096;
      uint64_t firstLba, lastLba;
      memcpy (&firstLba, entry + 32, 8);
      memcpy (&lastLba, entry + 40, 8);
      if (!firstLba || lastLba < firstLba) continue;
      size_t n = 0;
      while (n < length && n < 36 && entry[56 + 2 * n] == static_cast<uint8_t> (name[n]) && entry[57 + 2 * n] == 0) ++n;
      if (n == length && (n == 36 || (entry[56 + 2 * n] == 0 && entry[57 + 2 * n] == 0))) {
        *lun = l;
        *first = firstLba;
        *blocks = lastLba - firstLba + 1;
        found = 1;
      }
    }
  }
  IOFree (buffer, 4096);
  return found;
}

// Reads `blocks` 4096-byte blocks from lba of the LUN (absolute, as native_ufs_part_find returned them).
extern "C" int native_ufs_part_read (uint32_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
  if (!gHost.ready || !dst || lun > 5 || !ufsRangeFitsRead10 (lba, blocks)) return 0;
  while (blocks) {
    uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t> (kXferMax / 4096) : blocks;
    if (hostRead4k (static_cast<uint8_t> (lun), lba, chunk, dst) != kIOReturnSuccess) return 0;
    dst = static_cast<uint8_t *> (dst) + chunk * 4096ULL;
    lba += chunk;
    blocks -= chunk;
  }
  return 1;
}

// Command slots: in use, the most taken at once, takes that waited for a free slot (RootCommands.h), for the log.
extern "C" void native_ufs_slot_stats (uint32_t *slots, uint32_t *peak, uint64_t *waits)
{
  *slots = gSlotPool.count; *peak = gSlotPool.peak; *waits = gSlotPool.waits;
}

#if !NATIVE_UFS_DATA_WRITES
extern "C" int native_ufs_log_panic (void) { return 0; }
#endif

// Origin: erhai @ 190aa67, drivers/soc/ufs/NativeUfs.cpp (adapted from gAllowedNvram to gAllowedLog).
// The boot guard slots (boot/guard/boot_guard.h) in macos_nvram: 4096-byte LBAs on LUN 0, one per slot (LBAs 0..1,
// before trial_boot at LBAs 2..3 and the DBGC log starting at NVRAM_LAYOUT_DBGC_LBA_START = 4). Each returns 1 on
// success, 0 without the partition or on a transport error. A write stores the 64-byte record, then zeros, with
// forced unit access.
static bool nvramSlot (uint32_t slot, uint64_t *lba)
{
  static_assert (BOOT_GUARD_SLOTS == NVRAM_LAYOUT_GUARD_LBA_COUNT,
                 "macos_nvram LBAs 0..1 reserved for boot_guard dual-slot");
  if (!layoutReady () || !gHost.ready || slot >= NVRAM_LAYOUT_GUARD_LBA_COUNT ||
      !gAllowedLog.fits (NVRAM_LAYOUT_GUARD_LBA_END)) return false;
  *lba = gAllowedLog.first + NVRAM_LAYOUT_GUARD_LBA_START + slot;
  return true;
}

extern "C" int native_ufs_nvram_read (uint32_t slot, void *record)
{
  uint64_t lba;
  if (!record || !nvramSlot (slot, &lba)) return 0;
  uint8_t *block = static_cast<uint8_t *> (IOMalloc (BOOT_GUARD_SLOT_BYTES));
  if (!block) return 0;
  const int ok = hostRead4k (0, lba, 1, block) == kIOReturnSuccess;
  if (ok) memcpy (record, block, BOOT_GUARD_RECORD_BYTES);
  IOFree (block, BOOT_GUARD_SLOT_BYTES);
  return ok;
}

extern "C" int native_ufs_nvram_write (uint32_t slot, const void *record)
{
  uint64_t lba;
  if (!record || !nvramSlot (slot, &lba)) return 0;
  uint8_t *block = static_cast<uint8_t *> (IOMallocZero (BOOT_GUARD_SLOT_BYTES));
  if (!block) return 0;
  memcpy (block, record, BOOT_GUARD_RECORD_BYTES);
  const int ok = hostWrite4k (0, lba, 1, block, true) == kIOReturnSuccess;
  IOFree (block, BOOT_GUARD_SLOT_BYTES);
  return ok;
}

// Trial-boot dual-slot metadata (boot/guard/trial_boot.h) in macos_nvram LBAs 2..3.
// Strictly single-LBA FUA=1 writes gated by nvram_layout_is_trial_write().
static bool trialSlot (uint32_t slot, uint64_t *lba)
{
  static_assert (TRIAL_BOOT_SLOTS == NVRAM_LAYOUT_TRIAL_LBA_COUNT,
                 "macos_nvram LBAs 2..3 reserved for trial_boot dual-slot");
  static_assert (TRIAL_BOOT_LBA_START == NVRAM_LAYOUT_TRIAL_LBA_START,
                 "trial_boot LBA start must match nvram_layout.h");
  if (!layoutReady () || !gHost.ready || slot >= NVRAM_LAYOUT_TRIAL_LBA_COUNT ||
      !gAllowedLog.fits (NVRAM_LAYOUT_TRIAL_LBA_END)) return false;
  *lba = gAllowedLog.first + NVRAM_LAYOUT_TRIAL_LBA_START + slot;
  return true;
}

extern "C" int native_ufs_trial_read (uint32_t slot, void *record)
{
  uint64_t lba;
  if (!record || !trialSlot (slot, &lba)) return 0;
  uint8_t *block = static_cast<uint8_t *> (IOMalloc (TRIAL_BOOT_SLOT_BYTES));
  if (!block) return 0;
  const int ok = hostRead4k (0, lba, 1, block) == kIOReturnSuccess;
  if (ok) memcpy (record, block, TRIAL_BOOT_RECORD_BYTES);
  IOFree (block, TRIAL_BOOT_SLOT_BYTES);
  return ok;
}

extern "C" int native_ufs_trial_write (uint32_t slot, const void *record)
{
  uint64_t lba;
  if (!record || !trialSlot (slot, &lba)) return 0;
  uint8_t *block = static_cast<uint8_t *> (IOMallocZero (TRIAL_BOOT_SLOT_BYTES));
  if (!block) return 0;
  memcpy (block, record, TRIAL_BOOT_RECORD_BYTES);
  const int ok = hostWrite4k (0, lba, 1, block, true) == kIOReturnSuccess;
  IOFree (block, TRIAL_BOOT_SLOT_BYTES);
  return ok;
}

// Re-read the GPT header and entry array and compare their CRCs with what was recorded at root start. 0 = unchanged.
extern "C" unsigned native_ufs_store_gpt_check (void)
{
  if (!layoutReady () || !gHost.ready) return 1;
  static uint8_t block[4096];
  if (hostRead4k (0, 1, 1, block) != kIOReturnSuccess) return 2;
  uint32_t headerBytes = le32 (block + 12);
  if (headerBytes < 92 || headerBytes > 4096 || rootCrc32 (block, headerBytes, true) != le32 (block + 16) ||
      le32 (block + 16) != gStoreGeometry.headerCrc) return 3;
  uint32_t blocks = (gStoreGeometry.entryCount * 128 + 4095) / 4096;
  static uint8_t entries[4096 * 4];
  if (blocks > 4 || hostRead4k (0, gStoreGeometry.entriesLba, blocks, entries) != kIOReturnSuccess) return 4;
  return rootCrc32 (entries, gStoreGeometry.entryCount * 128) == gStoreGeometry.entriesCrc ? 0 : 5;
}

// One read-only window of the root image as a block device: 512-byte sectors on top of 4096-byte
// UFS blocks, so the unchanged dmg disk images (GPT with 512-byte sectors) parse as they do on
// the virtio path.
class NativeUfsBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors (NativeUfsBlock)
  NativeUfs *controller = nullptr;
  uint64_t absolute = 0;      // byte offset of the window on LUN 0
  uint64_t bytes = 0;
  char label[32] = {};
  // Requests run concurrently, each with its own bounce buffer from the pool: a request verifies and copies the snapshot in its
  // own buffer, so no lock is held across the read, the integrity check or the copy (RootWindowRead.h).
  // UniXNU-piano: 4 bounces of kDataMax by default (as before); native-ufs-async=N gives N (one per read worker, at most kBounces),
  // native-ufs-bounce=KiB makes them bigger (physically contiguous, so one command fills one; bounceMd keeps their descriptors).
  static constexpr unsigned kBounces = kSlots - 1;
  uint8_t *bounces[kBounces] = {};
  uint32_t bounceBytes[kBounces] = {};
  IOBufferMemoryDescriptor *bounceMd[kBounces] = {};
  uint32_t bounceFree = 0;
  IOLock *windowLock = nullptr;   // guards bounceFree
  bool online = false;
  bool allocBounce (unsigned k);
  unsigned takeBounce ()
  {
    const uint64_t waitStart = hostPerfNow ();
    bool waited = false;
    IOLockLock (windowLock);
    while (!bounceFree) {
      waited = true;
      IOLockSleep (windowLock, &bounceFree, THREAD_UNINT);
    }
    const unsigned k = static_cast<unsigned> (__builtin_ctz (bounceFree));
    bounceFree &= ~(1U << k);
    IOLockUnlock (windowLock);
    if (waited) hostPerfSpan (kUfsPerfBounceWait, waitStart, 0);
    return k;
  }
  void giveBounce (unsigned k)
  {
    IOLockLock (windowLock);
    bounceFree |= 1U << k;
    IOLockWakeup (windowLock, &bounceFree, true);
    IOLockUnlock (windowLock);
  }
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  struct vr_view verified = {};
  vm_offset_t verifiedStorage = 0;
  vm_size_t verifiedStorageBytes = 0;
  bool configureVerification ();
#endif
public:
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  bool authenticatesVolume (const char *uuid, uint8_t *manifestDigest = nullptr) const;
  bool signedVolumeUuid (char out[37]) const;
#endif
  const char *windowLabel () const { return label; }
  bool configure (const char *name, uint64_t absoluteOffset, uint64_t size);
  bool start (IOService *provider) override;
  void free () override;
  IOReturn doEjectMedia () override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia (UInt64) override { return kIOReturnNotWritable; }
  UInt32 doGetFormatCapacities (UInt64 *, UInt32) const override { return 0; }
  char *getVendorString () override { return const_cast<char *> ("Native"); }
  char *getProductString () override { return label; }
  char *getRevisionString () override { return const_cast<char *> ("1.0"); }
  char *getAdditionalDeviceInfoString () override { return const_cast<char *> ("UFS root image window, read-only"); }
  IOReturn reportBlockSize (UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock (UInt64 *value) override { *value = bytes / 512 - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState (bool *present, bool *changed) override {
    *present = online; if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection (bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache () override {
    if (!online) return kIOReturnNotReady;
    return kIOReturnSuccess;
  }
  IOReturn doSynchronize (UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache (); }
  IOReturn getWriteCacheState (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState (bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite (IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
  // One window read, start to completion (the caller's thread, or a read worker with native-ufs-async).
  __attribute__((noinline)) BlockIOResult transfer (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UInt64 requestStart);
  // native-ufs-direct: the read straight into the buffer's pages; false (nothing read) when it does not qualify. *held: a command of
  // it may still be live on a quarantined transport (the request must then never be completed).
  bool readDirect (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UfsWindowResult *outcome, bool *held);
};
OSDefineMetaClassAndStructors (NativeUfsBlock, IOBlockStorageDevice)

// Bounded auxiliary partition block device (native-ufs-esp=1, default 1).
// Exposes ONLY:
//   - macos_esp ("Native ESP Media"): 4 KiB sectors, strictly bounded to [gAllowedEsp.first, gAllowedEsp.last];
//     read/write only when NATIVE_UFS_DATA_WRITES=1 AND GPT CRC check passes, else read-only.
//   - macos_nvram DBGC log ("Native NVRAM Log Media"): 4 KiB sectors, strictly bounded to
//     [gAllowedLog.first + 4, gAllowedLog.first + 1027], ALWAYS read-only (BGRD/TRLB/reserved never exposed).
// Whole LUN 0 and all stock Android partitions are never exposed.
class NativeUfsAuxBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors (NativeUfsAuxBlock)
  NativeUfs *controller = nullptr;
  uint64_t firstLba = 0;
  uint64_t lastLba = 0;
  uint64_t totalBlocks = 0;
  bool writable = false;
  bool online = false;
  char product[32] = {};
  char info[64] = {};
  char partLabel[24] = {};
  char kind[16] = {};
  uint8_t *bounce = nullptr;
  IOLock *auxLock = nullptr;
public:
  const char *productName () const { return product; }
  bool configure (const char *productStr, const char *infoStr, const char *labelStr,
                  const char *kindStr, uint64_t first, uint64_t last, bool allowWrite)
  {
    if (!productStr || !infoStr || !labelStr || !kindStr || !first || last < first || last > 0xffffffffULL)
      return false;
    firstLba = first;
    lastLba = last;
    totalBlocks = last - first + 1;
#if NATIVE_UFS_DATA_WRITES
    writable = allowWrite;
#else
    (void) allowWrite;
    writable = false;
#endif
    strlcpy (product, productStr, sizeof (product));
    strlcpy (info, infoStr, sizeof (info));
    strlcpy (partLabel, labelStr, sizeof (partLabel));
    strlcpy (kind, kindStr, sizeof (kind));
    auxLock = IOLockAlloc ();
    bounce = static_cast<uint8_t *> (IOMallocAligned (kDataMax, kUfsDmaGranule));
    return auxLock && bounce;
  }
  bool start (IOService *provider) override
  {
    controller = OSDynamicCast (NativeUfs, provider);
    if (controller) controller->retain ();
    if (!controller || !auxLock || !bounce || !totalBlocks || !IOBlockStorageDevice::start (provider))
      return false;
    markInternalStorage (this, "UFS");
    setProperty ("MuyuPartitionLabel", partLabel);
    setProperty ("MuyuAuxKind", kind);
    setProperty (kIOMaximumByteCountReadKey, kDataMax, 64);
    setProperty (kIOMaximumBlockCountReadKey, kDataMax / 4096, 64);
    if (writable) {
      setProperty (kIOMaximumByteCountWriteKey, kDataMax, 64);
      setProperty (kIOMaximumBlockCountWriteKey, kDataMax / 4096, 64);
    }
    online = true;
    registerService ();
    return true;
  }
  void free () override
  {
    online = false;
    if (bounce) {
      IOFreeAligned (bounce, kDataMax);
      bounce = nullptr;
    }
    if (auxLock) {
      IOLockFree (auxLock);
      auxLock = nullptr;
    }
    if (controller) {
      controller->release ();
      controller = nullptr;
    }
    IOBlockStorageDevice::free ();
  }
  IOReturn doEjectMedia () override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia (UInt64) override { return kIOReturnNotWritable; }
  UInt32 doGetFormatCapacities (UInt64 *, UInt32) const override { return 0; }
  char *getVendorString () override { return const_cast<char *> ("Native"); }
  char *getProductString () override { return product; }
  char *getRevisionString () override { return const_cast<char *> ("1.0"); }
  char *getAdditionalDeviceInfoString () override { return info; }
  IOReturn reportBlockSize (UInt64 *value) override { *value = 4096; return kIOReturnSuccess; }
  IOReturn reportEjectability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock (UInt64 *value) override { *value = totalBlocks - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState (bool *present, bool *changed) override {
    *present = online; if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection (bool *value) override { *value = !writable; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache () override {
    if (!online) return kIOReturnNotReady;
    return writable ? hostSyncCache () : kIOReturnSuccess;
  }
  IOReturn doSynchronize (UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache (); }
  IOReturn getWriteCacheState (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState (bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                             IOStorageAttributes *, IOStorageCompletion *completion) override
  {
    if (!buffer || !completion || !completion->action || !count ||
        block >= totalBlocks || count > totalBlocks - block ||
        count > UINT64_MAX / 4096ULL || buffer->getLength () < count * 4096ULL) {
      return kIOReturnBadArgument;
    }
    if (!online) return kIOReturnNotReady;
    const IODirection dir = buffer->getDirection ();
    if (dir != kIODirectionIn && dir != kIODirectionOut) return kIOReturnBadArgument;
    if (dir == kIODirectionOut && !writable) return kIOReturnNotWritable;

    const uint64_t startLba = firstLba + block;
    if (startLba < firstLba || startLba > lastLba || count - 1 > lastLba - startLba)
      return kIOReturnBadArgument;

    const uint64_t maxBlocks = kDataMax / 4096ULL;
    uint64_t doneBlocks = 0;
    IOReturn status = kIOReturnSuccess;

    IOLockLock (auxLock);
    while (doneBlocks < count) {
      const uint32_t chunk = static_cast<uint32_t> ((count - doneBlocks) > maxBlocks ? maxBlocks : (count - doneBlocks));
      const uint32_t chunkBytes = chunk * 4096U;
      const uint64_t offsetBytes = doneBlocks * 4096ULL;
      if (dir == kIODirectionIn) {
        status = hostRead4k (0, startLba + doneBlocks, chunk, bounce);
        if (status != kIOReturnSuccess) break;
        if (buffer->writeBytes (offsetBytes, bounce, chunkBytes) != chunkBytes) {
          status = kIOReturnUnderrun;
          break;
        }
      } else {
        if (buffer->readBytes (offsetBytes, bounce, chunkBytes) != chunkBytes) {
          status = kIOReturnUnderrun;
          break;
        }
        status = hostWrite4k (0, startLba + doneBlocks, chunk, bounce, true);
        if (status != kIOReturnSuccess) break;
      }
      doneBlocks += chunk;
    }
    IOLockUnlock (auxLock);

    IOStorage::complete (completion, status, doneBlocks * 4096ULL);
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors (NativeUfsAuxBlock, IOBlockStorageDevice)

extern "C" volatile uint32_t native_ufs_aux_blocks_published = 0;

#if defined(NATIVE_UFS_SOURCE_API) && NATIVE_UFS_SOURCE_API
// The source runtime owns registration and attachment after IOStorageFamily
// has loaded. No second IOKit personality starts this service in that mode.
extern "C" IOService *native_ufs_source_create (void)
{
  return new NativeUfs;
}
#endif

extern "C" {
volatile uint32_t native_ufs_blocks_published = 0;
volatile uint64_t native_ufs_block_reads = 0;
volatile uint64_t native_ufs_bytes_read = 0;   // the root and Data windows' bytes handed up (native-ufs-iolog)
volatile uint64_t native_ufs_block_failures = 0;
}

static char gRootDiagnosticText[2500];
static char gRootMediaText[1000];
// Passive diagnostic reader: cached software values only. It must remain safe
// when called from an IRQ while the transport is busy: no locks, allocations,
// MMIO reads, queue resets, or changes to the command/trust state. Fields can
// represent adjacent updates; this is explicitly not an atomic HW snapshot.
extern "C" void native_ufs_progress_text (char *out, size_t size)
{
  UfsRootDiagnostics sample;
  ufsDiagSnapshot (sample, gRootDiagnostic);
  sample.published = native_ufs_blocks_published;
  sample.reads = native_ufs_block_reads;
  sample.failures = native_ufs_block_failures;
  formatUfsRootDiagnostics (out, size, sample, "cached values; not a new HW fault sample", "UFS CACHED SNAPSHOT");
}

static void rootDiagnosticFailure (const char *reason)
{
  // Kept even when the panic diagnostic is off, so the boot page can say why nothing was published.
  native_ufs_root_failure = reason;
  IOLog ("NativeUfs: FAILED at %s: %s\n", gRootDiagnostic.stage ? gRootDiagnostic.stage : "?", reason ? reason : "?");
  if (!gRootDiagnosticEnabled) return;
  gRootDiagnostic.published = native_ufs_blocks_published;
  gRootDiagnostic.reads = native_ufs_block_reads;
  gRootDiagnostic.failures = native_ufs_block_failures;
  formatUfsRootDiagnostics (gRootDiagnosticText, sizeof (gRootDiagnosticText), gRootDiagnostic, reason);
  strlcat (gRootDiagnosticText, gRootMediaText, sizeof (gRootDiagnosticText));
  IOLog ("%s\n", gRootDiagnosticText);   // UniXNU-piano: the panic text does not reach the pstore mailbox yet
  IOSleep (200);
  panic ("%s", gRootDiagnosticText);
}

bool NativeUfsBlock::configure (const char *name, uint64_t absoluteOffset, uint64_t size)
{
  if (!name || !ufsWindowGeometry (absoluteOffset, size)) {
    return false;
  }
  strlcpy (label, name, sizeof (label));
  absolute = absoluteOffset;
  bytes = size;
  windowLock = IOLockAlloc ();
  if (!windowLock) return false;
  const unsigned wanted = gReadWorkers > 4 ? (gReadWorkers < kBounces ? gReadWorkers : kBounces) : 4;
  unsigned big = 0;
  for (unsigned k = 0; k < wanted; ++k) {
    if (!allocBounce (k)) {
      if (!k) return false;
      break;
    }
    if (bounceBytes[k] > kDataMax) ++big;
    bounceFree |= 1U << k;
  }
  if (gReadWorkers || gBounceBytes > kDataMax || gPerf)
    IOLog ("NativeUfs: %s window: %u bounces, %u of them %u KiB (physically contiguous), the others %u KiB\n", label,
           static_cast<unsigned> (__builtin_popcount (bounceFree)), big, gBounceBytes >> 10, kDataMax >> 10);
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  // Reads are served only after each 4096-byte integrity block verifies against the owner-signed
  // policy; without a matching policy the device is never published.
  return configureVerification ();
#else
  return true;
#endif
}

// Data objects of the root image (version 2 manifest), recorded by startRoot before windows are configured.
static RootWindow gRootObject[4];
static uint32_t gRootObjects;
static uint64_t gRootObjectBase;

#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
volatile uint64_t native_ufs_verified_blocks = 0;

// Read the hash table of a header-only policy from the root image object "<window>.vroot" into `table`.
// The bytes are untrusted here; vr_open checks them against the digest in the signed header.
static bool readPolicyTable (const char *window, uint8_t *table, uint64_t tableBytes)
{
  char name[32];
  if (snprintf (name, sizeof (name), "%s.vroot", window) >= static_cast<int> (sizeof (name))) return false;
  const RootWindow *object = nullptr;
  for (unsigned i = 0; i < gRootObjects; ++i)
    if (!strcmp (gRootObject[i].name, name)) object = &gRootObject[i];
  if (!object || object->size != tableBytes) return false;
  uint64_t lba = (gRootObjectBase + object->offset) / 4096, done = 0;
  while (done < tableBytes) {
    uint64_t left = tableBytes - done;
    uint32_t blocks = static_cast<uint32_t> (left >= kDataMax ? kDataMax / 4096 : (left + 4095) / 4096);
    if (hostRead4k (0, lba, blocks, gScratch) != kIOReturnSuccess) return false;
    uint64_t take = left < blocks * 4096ULL ? left : blocks * 4096ULL;
    memcpy (table + done, gScratch, take);
    done += take;
    lba += blocks;
  }
  return true;
}
volatile uint32_t native_ufs_integrity_failures = 0;

bool NativeUfsBlock::configureVerification ()
{
  rootStage ("policy selection");
  gRootDiagnostic.windowBytes = bytes;
  gRootDiagnostic.policyCount = verified_root_policy_count;
  gRootDiagnostic.verify = 0xffffffff;
  // Select the one policy whose signed image size equals this window; two matches are refused.
  const uint8_t *manifest = nullptr;
  uint64_t manifestBytes = 0;
  if (!verified_root_policy_count || verified_root_policy_count > 16) {
    rootStage ("policy count invalid");
    return false;
  }
  for (uint64_t index = 0; index < verified_root_policy_count; ++index) {
    const NativeVerifiedBlockPolicy &policy = verified_root_policies[index];
    if (!policy.manifest || policy.manifestBytes < VR_HEADER_BYTES + VR_SIGNATURE_BYTES) {
      rootStage ("policy envelope invalid");
      return false;
    }
    uint64_t imageBytes = 0;
    for (unsigned i = 0; i < 8; ++i) {
      imageBytes |= static_cast<uint64_t> (policy.manifest[24 + i]) << (8 * i);
    }
    if (imageBytes != bytes) {
      continue;
    }
    if (manifest) {
      rootStage ("duplicate capacity-matching policy");
      return false;
    }
    manifest = policy.manifest;
    manifestBytes = policy.manifestBytes;
  }
  if (!manifest) {
    rootStage ("no capacity-matching policy");
    return false;
  }
  // A header-only policy carries its hash table in the root image instead of the boot image.
  const bool headerOnly = manifestBytes == VR_HEADER_BYTES + VR_SIGNATURE_BYTES;
  uint64_t hashBytes = 0;
  if (headerOnly) {
    uint64_t count = 0;
    for (unsigned i = 0; i < 8; ++i) count |= static_cast<uint64_t> (manifest[32 + i]) << (8 * i);
    if (!count || count > (UINT64_MAX - manifestBytes) / 32) {
      rootStage ("policy header block count");
      return false;
    }
    hashBytes = count * 32;
    manifestBytes += hashBytes;
  }
  rootStage ("policy storage");
  const vm_size_t pageBytes = static_cast<vm_size_t> (PAGE_SIZE);
  vm_size_t tableBytes = round_page (static_cast<vm_size_t> (manifestBytes));
  if (tableBytes < manifestBytes || tableBytes > UINT64_MAX - pageBytes) {
    rootStage ("policy size overflow");
    return false;
  }
  verifiedStorageBytes = tableBytes + pageBytes;
  rootStage ("policy allocation");
  if (kmem_alloc (kernel_map, &verifiedStorage, verifiedStorageBytes,
                  static_cast<kma_flags_t> (KMA_KOBJECT | KMA_DATA), VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    return false;
  }
  if (headerOnly) {
    memcpy (reinterpret_cast<void *> (verifiedStorage), manifest, VR_HEADER_BYTES + VR_SIGNATURE_BYTES);
    rootStage ("policy table object read");
    if (!readPolicyTable (label, reinterpret_cast<uint8_t *> (verifiedStorage) + VR_HEADER_BYTES + VR_SIGNATURE_BYTES,
                          hashBytes)) {
      return false;
    }
  } else {
    memcpy (reinterpret_cast<void *> (verifiedStorage), manifest, manifestBytes);
  }
  uint8_t *key = reinterpret_cast<uint8_t *> (verifiedStorage + tableBytes);
  memcpy (key, verified_root_key, VR_KEY_BYTES);
  rootStage ("policy read-only protection");
  if (mach_vm_protect (kernel_map, verifiedStorage, verifiedStorageBytes,
                       TRUE, VM_PROT_READ) != KERN_SUCCESS) {
    return false;
  }
  rootStage ("owner signature and hash table");
  int status = vr_open (reinterpret_cast<const uint8_t *> (verifiedStorage), manifestBytes, key, 1,
                        &vr_xnu_crypto, &verified);
  gRootDiagnostic.verify = static_cast<uint32_t> (status);
  return status == VR_OK && verified.image_bytes == bytes;
}

bool NativeUfsBlock::authenticatesVolume (const char *uuid, uint8_t *manifestDigest) const
{
  if (!uuid || !online || !verifiedStorage || !verified.hashes) {
    return false;
  }
  static const char hex[] = "0123456789ABCDEF";
  char expected[37];
  unsigned at = 0;
  for (unsigned i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      expected[at++] = '-';
    }
    expected[at++] = hex[verified.volume_uuid[i] >> 4];
    expected[at++] = hex[verified.volume_uuid[i] & 15];
  }
  expected[at] = 0;
  if (strcmp (uuid, expected)) {
    return false;
  }
  if (manifestDigest) {
    // Hash only the authenticated envelope, excluding allocation padding and the key.
    const uint64_t envelope = VR_HEADER_BYTES + VR_SIGNATURE_BYTES + verified.block_count * 32;
    SHA384_CTX context;
    SHA384_Init (&context);
    SHA384_Update (&context, reinterpret_cast<const void *> (verifiedStorage), envelope);
    SHA384_Final (manifestDigest, &context);
  }
  return true;
}

bool NativeUfsBlock::signedVolumeUuid (char out[37]) const
{
  if (!verifiedStorage || !verified.hashes) {
    return false;
  }
  static const char hex[] = "0123456789ABCDEF";
  unsigned at = 0;
  for (unsigned i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      out[at++] = '-';
    }
    out[at++] = hex[verified.volume_uuid[i] >> 4];
    out[at++] = hex[verified.volume_uuid[i] & 15];
  }
  out[at] = 0;
  return true;
}

// Called from the root authorization query in NativeVirtioBlock: -1 when `provider` is not a
// UFS window, otherwise 1 if its signed volume UUID equals `uuid`, else 0.
extern "C" int native_ufs_block_authenticates (IOService *provider, const char *uuid, uint8_t *digest)
{
  NativeUfsBlock *block = OSDynamicCast (NativeUfsBlock, provider);
  if (!block) {
    return -1;
  }
  return block->authenticatesVolume (uuid, digest) ? 1 : 0;
}
#endif

extern "C" volatile uint64_t native_ufs_async_queued = 0;

// One bounce of the window: today's kDataMax from IOMalloc, or with native-ufs-bounce one physically contiguous, DMA-reachable buffer
// of gBounceBytes (hostRead4k then reads it with one zero-copy command); a refusal falls back to kDataMax.
bool NativeUfsBlock::allocBounce (unsigned k)
{
  if (gBounceBytes > kDataMax) {
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone), gBounceBytes, kUfsDmaGranule);
    if (md) {
      uint8_t *va = static_cast<uint8_t *> (md->getBytesNoCopy ());
      IOByteCount contiguous = 0;
      const uint64_t pa = md->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone);
      if (va && pa && !(pa & kUfsDmaGranuleMask) && !(reinterpret_cast<uintptr_t> (va) & kUfsDmaGranuleMask) && contiguous >= gBounceBytes &&
          hostDmaAddress (va) == pa && hostDmaAddress (va + gBounceBytes - kUfsDmaGranule) == pa + gBounceBytes - kUfsDmaGranule) {
        bounces[k] = va;
        bounceBytes[k] = gBounceBytes;
        bounceMd[k] = md;
        return true;
      }
      md->release ();
    }
  }
  bounces[k] = static_cast<uint8_t *> (IOMalloc (kDataMax));
  bounceBytes[k] = kDataMax;
  return bounces[k] != nullptr;
}

bool NativeUfsBlock::start (IOService *provider)
{
  controller = OSDynamicCast (NativeUfs, provider);
  if (controller) controller->retain ();
  if (!controller || !bounceFree || !windowLock || !IOBlockStorageDevice::start (provider)) {
    return false;
  }
  markInternalStorage (this, "UFS");
  online = true;
  // native-ufs-maxio=KiB: the read size the layers above may send (IOBlockStorageDriver, the BSD client's DKIOCGETMAXBYTECOUNTREAD that
  // sizes the file systems' clusters); set before registerService, which starts IOBlockStorageDriver. Write keys stay absent on this
  // read-only root window.
  if (gMaxIoBytes) {
    const uint32_t xferChunks = gMaxIoBytes / kXferMax;
    uint32_t maxSegs = (xferChunks ? xferChunks : 1U) * kMaxPrds;
    if (maxSegs > 4096U) maxSegs = 4096U;
    setProperty (kIOMaximumByteCountReadKey, gMaxIoBytes, 64);
    setProperty (kIOMaximumBlockCountReadKey, gMaxIoBytes / 512, 64);
    setProperty (kIOMaximumSegmentByteCountReadKey, gMaxIoBytes, 64);
    setProperty (kIOMaximumSegmentCountReadKey, maxSegs, 64);
  }
  registerService ();
  return true;
}

IOReturn NativeUfsBlock::doAsyncReadWrite (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                           IOStorageAttributes *, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !count || block >= bytes / 512 ||
      count > bytes / 512 - block || buffer->getLength () < count * 512) {
    return kIOReturnBadArgument;
  }
  if (!online) {
    return kIOReturnNotReady;
  }
  if (buffer->getDirection () != kIODirectionIn) {
    return kIOReturnNotWritable;
  }
  // native-ufs-perf: the request's size and alignment on the 4 KiB device blocks, and its time from here to its completion.
  const uint64_t requestStart = hostPerfNow ();
  if (requestStart) {
    const uint64_t length = count * 512;
    unsigned bucket = 0;
    while (bucket < kPerfSizeBuckets - 1 && length > (4096ULL << bucket)) ++bucket;
    __atomic_fetch_add (&gPerfSize[bucket], 1, __ATOMIC_RELAXED);
    if (((absolute + block * 512) | length) & 4095) __atomic_fetch_add (&gPerfUnaligned, 1, __ATOMIC_RELAXED);
    perfDepth (gPerfRequests, 1);
  }
  const IOReturn result = controller->reads.submit(this, buffer, block, count, *completion, requestStart);
  if (result == kIOReturnSuccess) __atomic_fetch_add (&native_ufs_async_queued, 1, __ATOMIC_RELAXED);
  else if (requestStart) perfDepth (gPerfRequests, -1);
  return result;
}

BlockIOResult NativeUfsBlock::transfer (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UInt64 requestStart)
{
  hostPerfSpan (kUfsPerfQueue, requestStart, 0);
  struct Operations {
    IOMemoryDescriptor *buffer;
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
    const vr_view *view;
#endif
    void lock () {}     // the request's own bounce buffer holds its snapshot
    void unlock () {}
    IOReturn read (uint64_t lba, uint32_t blocks, void *out) {
      uint64_t t0 = timerTicks ();
      IOReturn r = hostRead4k (0, lba, blocks, out);
      __atomic_fetch_add (&native_ufs_read_ticks, timerTicks () - t0, __ATOMIC_RELAXED);
      return r;
    }
    IOReturn verify (uint64_t index, const void *data, size_t length) {
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
      uint64_t t0 = timerTicks ();
      int status = vr_verify_block (view, index, data, length, &vr_xnu_crypto);
      __atomic_fetch_add (&native_ufs_verify_ticks, timerTicks () - t0, __ATOMIC_RELAXED);
      if (status != VR_OK) {
        rootStage ("read block integrity");
        gRootDiagnostic.verify = static_cast<uint32_t> (status);
        __atomic_fetch_add (&native_ufs_integrity_failures, 1, __ATOMIC_RELAXED);
        return kIOReturnNotPrivileged;
      }
      __atomic_fetch_add (&native_ufs_verified_blocks, 1, __ATOMIC_RELAXED);
#if defined(NATIVE_UFS_SOURCE_API) && NATIVE_UFS_SOURCE_API
      boot_progress_poll ();
#else
      if (boot_progress_poll) boot_progress_poll ();
#endif
#else
      (void) index; (void) data; (void) length;
#endif
      return kIOReturnSuccess;
    }
    uint64_t copy (uint64_t offset, const void *data, uint64_t length) {
      const uint64_t copyStart = hostPerfNow ();
      uint64_t copied = buffer->writeBytes (offset, data, length);
      hostPerfSpan (kUfsPerfCopy, copyStart, length);
      if (copied == length) {
        __atomic_fetch_add (&native_ufs_block_reads, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add (&native_ufs_bytes_read, length, __ATOMIC_RELAXED);
      }
      return copied;
    }
  } operations = { buffer
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
    , &verified
#endif
  };
  UfsWindowResult outcome;
  bool held = false;
  if (!gDirect || !readDirect (buffer, block, count, &outcome, &held)) {
    const unsigned bounceIndex = takeBounce ();
    outcome = ufsReadWindow (operations, absolute, bytes, block, count, bounces[bounceIndex], bounceBytes[bounceIndex]);
    giveBounce (bounceIndex);
  }
  IOReturn result = outcome.status;
  uint64_t done = outcome.done;
  if (held) {
    // A direct command timed out or met a fatal status: the controller may still write these pages. The request is never completed
    // and its descriptor stays retained and prepared, so the client cannot drop the pages under that DMA (review N2, 2026-11-14).
    __atomic_fetch_add (&native_ufs_block_failures, 1, __ATOMIC_RELAXED);
    gRootDiagnostic.result = static_cast<uint32_t> (result);
    IOLog ("NativeUfs: %s: direct read of %llu sectors at %llu held: the transport is quarantined with its command possibly live; "
           "the request is never completed (its pages stay the controller's)\n", label, count, block);
    if (requestStart) perfDepth (gPerfRequests, -1);
    rootDiagnosticFailure ("root window read failed (direct, held)");
    return {result, done, true};
  }
  if (result != kIOReturnSuccess) {
    __atomic_fetch_add (&native_ufs_block_failures, 1, __ATOMIC_RELAXED);
    gRootDiagnostic.result = static_cast<uint32_t> (result);
    rootDiagnosticFailure ("root window read failed");
  }
  if (requestStart) {
    hostPerfSpan (kUfsPerfRequest, requestStart, done);
    perfDepth (gPerfRequests, -1);
  }
  return {result, done};
}

// native-ufs-direct=1 (UniXNU-piano, 2026-11-14): the request's device blocks DMA'd into the client's own pages. The buffer is prepared
// (wired) for the read and completed after it; the whole request is checked before the first command (whole device blocks, every
// segment page aligned, whole pages, within the stream's reach, at most kMaxPrds entries per 1 MiB), so a request either goes
// entirely this way or entirely through a bounce. Each command's pages are cleaned and invalidated before it and invalidated after it
// (nothing writes them meanwhile: a read is in flight into them). A failed piece ends the read with its error and the bytes of the pieces
// before it, never a short success (review N1): a quarantine by another command shows as the next piece's refusal. A piece whose own
// command was rung and did not complete (a timeout or a transfer error: the controller may still own its pages) sets *held: the
// buffer stays prepared and the driver withholds completion (review N2). Since review H1 (2026-11-14) only that: a piece
// refused before its doorbell (another command's quarantine, a fatal status seen first) or completed with a bad response fails
// with its error like any other, even when it is the one that quarantined the transport.
bool NativeUfsBlock::readDirect (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UfsWindowResult *outcome, bool *held)
{
  *held = false;
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  (void) buffer; (void) block; (void) count; (void) outcome;
  return false;
#else
  // The window's geometry and the request's bounds, as the bounce path's ufsReadWindow checks them (review N3): a refusal here sends the
  // request there, which answers kIOReturnBadArgument.
  if (!ufsWindowGeometry (absolute, bytes) || !count || block >= bytes / 512 || count > bytes / 512 - block) return false;
  const uint64_t start = absolute + block * 512, length = count * 512;
  if (((start | length) & 4095) || !gDmaLimit) return false;
  if (buffer->prepare (kIODirectionIn) != kIOReturnSuccess) return false;
  struct Segments {
    IOMemoryDescriptor *buffer;
    uint64_t operator() (uint64_t at, uint64_t *length) {
      IOByteCount segment = 0;
      const addr64_t address = buffer->getPhysicalSegment (at, &segment, kIOMemoryMapperNone);
      *length = segment;
      return address;
    }
  } segments = { buffer };
  for (uint64_t at = 0; at < length; at += kXferMax) {
    const uint64_t piece = length - at < kXferMax ? length - at : kXferMax;
    if (!hostPrdsFromSegmentsToTable (segments, at, piece, nullptr, gDmaLimit)) {
      buffer->complete (kIODirectionIn);
      return false;
    }
  }
  const uint64_t directStart = hostPerfNow ();
  UfsWindowResult result = { kIOReturnSuccess, 0 };
  if (length > kXferMax && hostInterruptMode ()) {
    uint64_t doneBytes = 0;
    const uint64_t t0 = timerTicks ();
    result.status = hostReadSegmentsBatch (0, start / 4096, static_cast<uint32_t> (length / 4096), segments, 0, gDmaLimit, &doneBytes, held);
    __atomic_fetch_add (&native_ufs_read_ticks, timerTicks () - t0, __ATOMIC_RELAXED);
    result.done = doneBytes;
    if (doneBytes) {
      __atomic_fetch_add (&native_ufs_block_reads, (doneBytes + kXferMax - 1ULL) / kXferMax, __ATOMIC_RELAXED);
      __atomic_fetch_add (&native_ufs_bytes_read, doneBytes, __ATOMIC_RELAXED);
    }
  } else {
    for (uint64_t at = 0; at < length; at += kXferMax) {
      const uint64_t piece = length - at < kXferMax ? length - at : kXferMax;
      bool live = false;
      const uint64_t t0 = timerTicks ();
      result.status = hostReadSegments (0, (start + at) / 4096, static_cast<uint32_t> (piece / 4096), segments, at, gDmaLimit, &live);
      __atomic_fetch_add (&native_ufs_read_ticks, timerTicks () - t0, __ATOMIC_RELAXED);
      if (result.status != kIOReturnSuccess && live) {
        *held = true;   // this command may still be live: no CPU access to its pages, the buffer stays prepared
        break;
      }
      if (result.status != kIOReturnSuccess) break;   // the error and the pieces before it
      result.done += piece;
      __atomic_fetch_add (&native_ufs_block_reads, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add (&native_ufs_bytes_read, piece, __ATOMIC_RELAXED);
    }
  }
  if (result.status == kIOReturnSuccess && result.done != length) result.status = kIOReturnIOError;   // never a short success
  if (!*held) buffer->complete (kIODirectionIn);
  hostPerfSpan (kUfsPerfDirect, directStart, result.done);
  *outcome = result;
  return true;
#endif
}

void NativeUfsBlock::free ()
{
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  if (verifiedStorage) {
    kmem_free (kernel_map, verifiedStorage, verifiedStorageBytes);
    verifiedStorage = 0;
  }
#endif
  for (unsigned k = 0; k < kBounces; ++k) {
    if (bounceMd[k]) bounceMd[k]->release ();
    else if (bounces[k]) IOFree (bounces[k], kDataMax);
    bounceMd[k] = nullptr;
    bounces[k] = nullptr;
    bounceBytes[k] = 0;
  }
  bounceFree = 0;
  if (windowLock) {
    IOLockFree (windowLock);
    windowLock = nullptr;
  }
  if (controller) controller->release ();
  IOBlockStorageDevice::free ();
}

// Ordered publication of the root windows. The original owner-trust code resolves the SystemOS
// volume by UUID immediately after the root is mounted, so SystemOS must already have published its
// volume media by then; the OS window (whose volume is the root being waited for) goes last.
static NativeUfsBlock *gPendingDevice[4];
static unsigned gPending;
static bool gPendingAttached[4];
static char gPendingUuid[4][37];
static UfsRootPlan gPublicationPlan;
static NativeUfs *gPendingProvider;

static bool mediaWithUuidExists (const char *uuid, NativeUfsBlock *window)
{
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  OSDictionary *properties = OSDictionary::withCapacity (1);
  OSString *wanted = OSString::withCString (uuid);
  bool found = false;
  if (matching && properties && wanted && properties->setObject ("UUID", wanted) &&
      matching->setObject ("IOPropertyMatch", properties)) {
    OSIterator *iterator = IOService::getMatchingServices (matching);
    if (iterator) {
      for (unsigned matches = 0; matches < 64 && !found; ++matches) {
        IORegistryEntry *media = OSDynamicCast (IORegistryEntry, iterator->getNextObject ());
        if (!media) break;
        IORegistryIterator *parents = IORegistryIterator::iterateOver (
          media, gIOServicePlane, kIORegistryIterateRecursively | kIORegistryIterateParents);
        if (parents) {
          found = ufsMediaHasAncestor (*parents, window);
          parents->release ();
        }
      }
      iterator->release ();
    }
  }
  OSSafeReleaseNULL (wanted);
  OSSafeReleaseNULL (properties);
  OSSafeReleaseNULL (matching);
  return found;
}

static uint64_t rootNowNs ()
{
  uint64_t ns;
  absolutetime_to_nanoseconds (mach_absolute_time (), &ns);
  return ns;
}

// XNU iokit/IOKit/IOLib.h:628 takes unsigned milliseconds; round a partial millisecond up.
static void rootSleepNs (uint64_t ns)
{
  IOSleep (static_cast<unsigned> ((ns + kMillisecondScale - 1) / kMillisecondScale));
}

#if defined(NATIVE_UFS_UNVERIFIED_ROOT) && NATIVE_UFS_UNVERIFIED_ROOT && !(defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK)
// Follow the selectors used by native_owner_systemos_volume_uuid and IOFindBSDRoot.
// Other window labels and other valid root selectors have no per-window UUID.
static void chosenVolumeUuid (const char *label, uuid_string_t uuid)
{
  const bool system = !strcmp (label, "SystemOS");
  if (!system && strcmp (label, "OS")) return;
  IORegistryEntry *chosen = IORegistryEntry::fromPath ("/chosen", gIODTPlane);
  if (!chosen) return;
  OSObject *selector = chosen->copyProperty (system ? "owner-systemos-uuid" : "root-matching");
  chosen->release ();
  OSData *data = OSDynamicCast (OSData, selector);
  const char *bytes = data ? static_cast<const char *> (data->getBytesNoCopy ()) : nullptr;
  const unsigned length = data ? data->getLength () : 0;
  uuid_t parsed;
  if (bytes && length && !bytes[length - 1]) {
    if (system) {
      if (length == sizeof (uuid_string_t) && !uuid_parse (bytes, parsed)) uuid_unparse_upper (parsed, uuid);
    } else {
      OSObject *decoded = OSUnserializeXML (bytes, length);
      OSDictionary *dict = OSDynamicCast (OSDictionary, decoded);
      OSString *provider = dict ? OSDynamicCast (OSString, dict->getObject (kIOProviderClassKey)) : nullptr;
      OSDictionary *props = dict ? OSDynamicCast (OSDictionary, dict->getObject (kIOPropertyMatchKey)) : nullptr;
      OSString *id = props ? OSDynamicCast (OSString, props->getObject ("UUID")) : nullptr;
      if (id && ufsIsBootVolumeSelector (dict->getCount (), provider ? provider->getCStringNoCopy () : nullptr, props->getCount ()) &&
          id->getLength () == sizeof (uuid_string_t) - 1 && !uuid_parse (id->getCStringNoCopy (), parsed))
        strlcpy (uuid, id->getCStringNoCopy (), sizeof (uuid_string_t));
      OSSafeReleaseNULL (decoded);
    }
  }
  OSSafeReleaseNULL (selector);
}

static UfsMediaWait waitForWindowVolume (NativeUfsBlock *window, const char *uuid)
{
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  OSDictionary *parent = IOService::registryEntryIDMatching (window->getRegistryEntryID ());
  OSDictionary *properties = OSDictionary::withCapacity (1);
  OSString *wanted = OSString::withCString (uuid);
  UfsMediaWait result = UfsMediaWait::Error;
  if (matching && matching->getObject (kIOProviderClassKey) && parent && parent->getObject (kIORegistryEntryIDKey) &&
      properties && wanted && properties->setObject ("UUID", wanted) &&
      matching->setObject (kIOPropertyMatchKey, properties) && matching->setObject (kIOParentMatchKey, parent)) {
    struct Operations {
      OSDictionary *matching;
      NativeUfsBlock *window;
      const char *uuid;
      uint64_t now () { return rootNowNs (); }
      void sleep (uint64_t ns) { rootSleepNs (ns); }
      IOService *wait (uint64_t ns) { return IOService::waitForMatchingService (matching, ns); }
      bool ready (IOService *media) {
        OSDictionary *snapshot = media->dictionaryWithProperties ();
        if (!snapshot) return false;
        struct Properties {
          OSDictionary *dict;
          const char *string (const char *key) const {
            OSString *value = OSDynamicCast (OSString, dict->getObject (key));
            return value ? value->getCStringNoCopy () : nullptr;
          }
          bool number (const char *key) const { return OSDynamicCast (OSNumber, dict->getObject (key)) != nullptr; }
        };
        const bool usable = ufsHasBsdVolume (Properties{snapshot}, uuid);
        snapshot->release ();
        if (!usable) return false;
        // IOParentMatch also follows legacy aliases; require the physical window.
        IORegistryIterator *parents = IORegistryIterator::iterateOver (
          media, gIOServicePlane, kIORegistryIterateRecursively | kIORegistryIterateParents);
        const bool found = parents && ufsMediaHasAncestor (*parents, window);
        OSSafeReleaseNULL (parents);
        return found && !window->isInactive () && !media->isInactive () && (media->getState () & kIOServiceMatchedState);
      }
      bool findReady () {
        OSIterator *iter = IOService::getMatchingServices (matching);
        bool found = false;
        while (iter && iter->isValid () && !found) {
          IOService *media = OSDynamicCast (IOService, iter->getNextObject ());
          if (!media) break;
          found = ready (media);
        }
        OSSafeReleaseNULL (iter);
        return found;
      }
    } ops = { matching, window, uuid };
    result = ufsWaitForVolume (ops);
    if (result == UfsMediaWait::Error)
      IOLog ("NativeUfs: %s volume match returned early without media (unverified)\n", window->windowLabel ());
  } else {
    IOLog ("NativeUfs: %s volume matching dictionary failed (unverified)\n", window->windowLabel ());
  }
  OSSafeReleaseNULL (wanted);
  OSSafeReleaseNULL (properties);
  OSSafeReleaseNULL (parent);
  OSSafeReleaseNULL (matching);
  return result;
}
#endif

// What sits below the window in the service plane, matched or not (getMatchingServices lists only services whose matching has
// finished, so media held up in matching would not show): each entry's class, BSD name, busy count and whether its matching is done.
static void captureMissingMedia (const char *uuid, IOService *window)
{
  int used = snprintf (gRootMediaText, sizeof (gRootMediaText), "Waiting for signed UUID %s\n", uuid);
  IORegistryIterator *children = window ? IORegistryIterator::iterateOver (window, gIOServicePlane, kIORegistryIterateRecursively) : nullptr;
  unsigned count = 0;
  while (children && used < int (sizeof (gRootMediaText)) - 160 && count++ < 8) {
    IOService *entry = OSDynamicCast (IOService, children->getNextObject ());
    if (!entry) break;
    OSString *id = OSDynamicCast (OSString, entry->getProperty ("UUID"));
    OSString *bsd = OSDynamicCast (OSString, entry->getProperty (kIOBSDNameKey));
    used += snprintf (gRootMediaText + used, sizeof (gRootMediaText) - used, "%.32s %.12s busy=%u matched=%u uuid=%.36s\n",
                      entry->getMetaClass ()->getClassName (), bsd ? bsd->getCStringNoCopy () : "-", entry->getBusyState (),
                      entry->isInactive () ? 2u : (entry->getState () & kIOServiceMatchedState) ? 1u : 0u,
                      id ? id->getCStringNoCopy () : "-");
  }
  OSSafeReleaseNULL (children);
}

// Used only for objects that were never started/published. Started objects
// retain their owner references even on a later failure; clients can have I/O.
static void discardPendingWindow (unsigned index)
{
  NativeUfsBlock *device = gPendingDevice[index];
  if (!device) return;
  if (gPendingAttached[index]) device->detach (gPendingProvider);
  gPendingAttached[index] = false;
  gPendingDevice[index] = nullptr;
  device->release ();
}

static void publishThread (void *, wait_result_t)
{
  // UniXNU-piano (2026-11-11): publish no window before IOResources has matched IOBSD. Otherwise AppleAPFSContainer::start can run on
  // a window first: it takes APFS's module lock and waits for that matching, which itself waits in com_apple_filesystems_apfs::start
  // for the lock (the same deadlock NativeRamBlock's publishWhenBSDMatched avoids). Seen on the tablet as "!BSD", both windows busy
  // for 30 s and no root, whenever the windows came up before IOBSD (a slower display start or an accelerator shifted the timing).
  // The same match as IOKitBSDInit's "!BSD" wait: IOResources once its matching for the IOBSD resource has finished.
  struct Operations {
    void sleep (uint64_t ns) { rootSleepNs (ns); }
    uint64_t now () { return rootNowNs (); }
    bool waitForBsd (uint64_t ns, bool &matched) {
      OSDictionary *matching = IOService::serviceMatching ("IOResources");
      const OSSymbol *bsd = OSSymbol::withCString (kIOBSDKey);
      const bool valid = matching && matching->getObject (kIOProviderClassKey) && bsd &&
        matching->setObject (kIOResourceMatchedKey, bsd);
      if (valid) {
        rootStage ("waiting for IOBSD");
        IOService *resources = IOService::waitForMatchingService (matching, ns);
        matched = resources != nullptr;
        OSSafeReleaseNULL (resources);
      }
      OSSafeReleaseNULL (bsd);
      OSSafeReleaseNULL (matching);
      return valid;
    }
    void bsdWaitFailed (bool valid) {
      IOLog ("NativeUfs: IOBSD %s; published=0; waiting until the 60 s deadline\n",
             valid ? "wait returned early without a match" : "matching dictionary failed");
    }
    void bsdTimedOut () { IOLog ("NativeUfs: IOBSD not matched after 60 s; published=0; publishing anyway\n"); }
    bool start (unsigned index) {
      NativeUfsBlock *device = gPendingDevice[index];
      rootStage ("root window service start");
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Start);
      gRootDiagnostic.publicationWindow = index;
      if (!device->start (gPendingProvider)) return false;
      native_ufs_blocks_published = native_ufs_blocks_published + 1;
      IOLog ("NativeUfs: published %s\n", device->windowLabel ());
      return true;
    }
    bool wait (unsigned index) {
      NativeUfsBlock *device = gPendingDevice[index];
      const char *uuid = gPendingUuid[index];
      rootStage ("media publication");
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Media);
      gRootDiagnostic.publicationWindow = index;
      bool ready = false;
#if defined(NATIVE_UFS_UNVERIFIED_ROOT) && NATIVE_UFS_UNVERIFIED_ROOT && !(defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK)
      if (!uuid[0]) {
        uuid_string_t chosenUuid = {};
        chosenVolumeUuid (device->windowLabel (), chosenUuid);
        const UfsMediaWait result = chosenUuid[0] ? waitForWindowVolume (device, chosenUuid) : UfsMediaWait::Error;
        unsigned ticks = ufsSettleUnverifiedWindow (result, *device, [] (unsigned ms) { IOSleep (ms); });
        if (ticks) {
          IOLog ("NativeUfs: %s %s; %s after %u ms (unverified)\n", device->windowLabel (),
                 chosenUuid[0] ? "volume match unavailable" : "has no boot volume selector",
                 ticks == 300 ? "busy wait timed out" : "window quiet", ticks * 100);
        } else {
          IOLog ("NativeUfs: %s volume %s (unverified)\n", device->windowLabel (),
                 result == UfsMediaWait::Ready ? "ready" : "timed out after 30 s; continuing");
        }
        return true;
      }
#endif
      // Diagnostic mode affects reporting only, never the dependency gate.
      for (unsigned tick = 0; tick <= 300; ++tick) {
        ready = mediaWithUuidExists (uuid, device);
        if (ready || tick == 300) break;
        if (tick && tick % 50 == 0) {
          // Every 5 s: what the IOKit side has published so far, and whether the window's own matching is still busy.
          captureMissingMedia (uuid, device);
          IOLog ("NativeUfs: %s volume %s still missing after %u s, window busy %u\n%s", device->windowLabel (), uuid,
                 tick / 10, device->getBusyState (), gRootMediaText);
        }
        IOSleep (100);
      }
      IOLog ("NativeUfs: %s volume %s %s\n", device->windowLabel (), uuid, ready ? "ready" : "not ready");
      if (!ready) {
        captureMissingMedia (uuid, device);
        IOLog ("NativeUfs: media at timeout, window busy %u\n%s", device->getBusyState (), gRootMediaText);
      }
      return ready;
    }
    void discard (unsigned index) { discardPendingWindow (index); }
  } operations;
  UfsRootPublicationResult result = ufsPublishAfterBsd (operations, gPublicationPlan);
  if (result.phase != UfsRootPhase::Complete) {
    gRootDiagnostic.result = result.phase == UfsRootPhase::Media ? kIOReturnTimeout : kIOReturnIOError;
    const char *reason = result.phase == UfsRootPhase::Start ? "root window service start failed" :
      (!strcmp (gPendingDevice[result.index]->windowLabel (), "SystemOS") ?
       "SystemOS signed volume not found" : "signed root window volume not found");
    IOLog ("NativeUfs: root publisher stopped at window %u; published=%u\n", result.index, result.published);
    // Start failures have already released their unpublished object; do not
    // dereference it here. The media-failure object is deliberately retained.
    rootDiagnosticFailure (reason);
  } else if (gEspArg == 1) {
    auto publishAux = [] (const char *product, const char *info, const char *label, const char *kind,
                          uint64_t first, uint64_t last, bool allowWrite) {
      NativeUfsAuxBlock *aux = OSTypeAlloc (NativeUfsAuxBlock);
      if (!aux || !aux->init (static_cast<OSDictionary *> (nullptr)) ||
          !aux->configure (product, info, label, kind, first, last, allowWrite)) {
        if (aux) aux->release ();
        IOLog ("NativeUfs: aux block %s configure failed\n", product);
        return false;
      }
      if (!aux->attach (gPendingProvider)) {
        aux->release ();
        IOLog ("NativeUfs: aux block %s attach failed\n", product);
        return false;
      }
      if (!aux->start (gPendingProvider)) {
        aux->detach (gPendingProvider);
        aux->release ();
        IOLog ("NativeUfs: aux block %s start failed\n", product);
        return false;
      }
      __atomic_fetch_add (&native_ufs_aux_blocks_published, 1, __ATOMIC_RELAXED);
      IOLog ("NativeUfs: published %s (%s LBAs %llu..%llu %s)\n",
             product, label, first, last, allowWrite ? "rw-fua" : "ro");
      return true;
    };
    if (gAllowedEsp.valid ()) {
      const unsigned gptStatus = native_ufs_store_gpt_check ();
      bool espWritable = false;
#if NATIVE_UFS_DATA_WRITES
      if (gptStatus == 0) {
        gEspWriteEnabled = true;
        espWritable = true;
      } else {
        IOLog ("NativeUfs: ESP GPT check failed (status=%u); publishing Native ESP Media read-only\n", gptStatus);
      }
#else
      (void) gptStatus;
#endif
      if (!publishAux ("Native ESP Media", "UFS macos_esp bounded partition",
                       kEspName, "esp", gAllowedEsp.first, gAllowedEsp.last, espWritable)) {
        gEspWriteEnabled = false;
      }
    } else {
      IOLog ("NativeUfs: native-ufs-esp=1 set, but no valid EFI macos_esp GPT entry found\n");
    }
    if (gAllowedLog.fits (NVRAM_LAYOUT_DBGC_LBA_END)) {
      const uint64_t dbgcFirst = gAllowedLog.first + NVRAM_LAYOUT_DBGC_LBA_START;
      const uint64_t dbgcLast = gAllowedLog.first + NVRAM_LAYOUT_DBGC_LBA_END - 1;
      publishAux ("Native NVRAM Log Media", "UFS macos_nvram DBGC log, read-only",
                  kNvramName, "nvram-log", dbgcFirst, dbgcLast, false);
    }
  }
  gPendingProvider->release ();  // Balanced with successful thread dispatch.
}

// Memory snapshot (native-ufs-probe=13): root mode as usual, then, after a delay, the kernel's own
// page counters on the panic screen. Observation only.
extern "C" {
extern unsigned int vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
  vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count;
extern uint32_t vm_page_pages;
extern unsigned int memorystatus_available_pages;
extern int nprocs;
}

// native-ufs-iolog=S (UniXNU-piano, 2026-11-14, the boot-time question): for S seconds after NativeUfs starts, one line a second with
// the reads and MiB handed up in that second, so a boot log tells an I/O-bound stretch (launchd's 40 s before its first line) from
// a CPU-bound one. Off by default; nothing else changes.
// native-ufs-perf=1: two lines after each iolog second with reads in it (UniXNU-piano, 2026-11-14). Times in microseconds.
//   perf N s: req R (K KiB) avg A us max M us, queue Q us, copy C us/MiB; qd D max X busy B%; sizes s4K/8K/16K/32K/64K/128K/256K/512K/
//             1M/more, unaligned U, bounce waits W
//   perf N s: cmd Z zc + S slot (K KiB) avg A us; dev avg D us max M us, F MB/s busy; clean C inval I slotcopy P us/MiB; take T us;
//             qd D max X busy B%
// req: window reads handed to NativeUfs (from doAsyncReadWrite to the completion; queue: waiting for a read worker); cmd: the UFS
// READ(10) commands (zc straight into the bounce, slot through the slot's 128 KiB data area); dev: doorbell to completion seen;
// qd/busy: the time-weighted number in flight and the share of the second with at least one.
static uint64_t perfMicros (uint64_t ticks)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds (ticks, &ns);
  return ns / 1000;
}
static UfsPerfSum perfTake (unsigned kind)
{
  UfsPerfSum &sum = gPerfSum[kind];
  UfsPerfSum out;
  out.count = __atomic_exchange_n (&sum.count, 0, __ATOMIC_RELAXED);
  out.ticks = __atomic_exchange_n (&sum.ticks, 0, __ATOMIC_RELAXED);
  out.bytes = __atomic_exchange_n (&sum.bytes, 0, __ATOMIC_RELAXED);
  out.maxTicks = __atomic_exchange_n (&sum.maxTicks, 0, __ATOMIC_RELAXED);
  return out;
}
static UfsPerfDepth perfDepthTake (UfsPerfDepth &depth, uint64_t now)
{
  IOSimpleLockLock (gPerfLock);
  if (depth.last && now > depth.last) {
    depth.area += (now - depth.last) * depth.now;
    if (depth.now) depth.busy += now - depth.last;
  }
  depth.last = now;
  UfsPerfDepth out = depth;
  depth.area = depth.busy = 0;
  depth.max = depth.now;
  IOSimpleLockUnlock (gPerfLock);
  return out;
}
static uint64_t perfAvg (const UfsPerfSum &sum) { return sum.count ? perfMicros (sum.ticks) / sum.count : 0; }
static uint64_t perfPerMiB (const UfsPerfSum &sum) { return sum.bytes ? perfMicros (sum.ticks) * 1048576 / sum.bytes : 0; }

// The kernel's native 4K code-signing counters (k27, XNU_NATIVE_CS_HASH_CACHE, bsd/kern/ubc_subr.c): on 4 KiB pages a signature with
// 16 KiB hash pages is authenticated when it is added (ubc_cs_blob_add -> cs_native4k_prepare): the whole signed range is read with
// vn_rdwr 16 KiB at a time, each 16 KiB block hashed against the signature and its four 4 KiB pages hashed again for the fault-time
// table. full_blocks counts those 16 KiB blocks, ready_blobs the signatures done, page_checks the 4 KiB fault validations against the
// table. Read only, for the third perf line: whether the root windows' bytes in a second are a signature's pre-hash.
extern "C" {
#if !defined(XNU_NATIVE_CS_HASH_CACHE) || XNU_NATIVE_CS_HASH_CACHE
extern unsigned long cs_native4k_full_blocks __attribute__ ((weak_import));
extern unsigned long cs_native4k_page_checks __attribute__ ((weak_import));
extern unsigned long cs_native4k_ready_blobs __attribute__ ((weak_import));
#endif
extern unsigned long cs_validate_page_bad_hash;
}
static unsigned long gCsSeen[4];
#if !defined(XNU_NATIVE_CS_HASH_CACHE) || XNU_NATIVE_CS_HASH_CACHE
static unsigned long perfCsLoad (const unsigned long *sym)
{
  return sym ? __atomic_load_n (sym, __ATOMIC_RELAXED) : 0ul;
}
#endif
static void perfCsTake (unsigned long out[4])
{
  const unsigned long now[4] = {
#if !defined(XNU_NATIVE_CS_HASH_CACHE) || XNU_NATIVE_CS_HASH_CACHE
                                 perfCsLoad (&cs_native4k_full_blocks),
                                 perfCsLoad (&cs_native4k_ready_blobs),
                                 perfCsLoad (&cs_native4k_page_checks),
#else
                                 0ul, 0ul, 0ul,
#endif
                                 __atomic_load_n (&cs_validate_page_bad_hash, __ATOMIC_RELAXED) };
  for (unsigned i = 0; i < 4; ++i) {
    out[i] = now[i] - gCsSeen[i];
    gCsSeen[i] = now[i];
  }
}

static void perfLines (unsigned second, uint64_t windowTicks, bool print)
{
  if (!gPerf || !gPerfLock || !windowTicks) return;
  const uint64_t now = mach_absolute_time ();
  unsigned long cs[4];
  perfCsTake (cs);
  const UfsPerfSum req = perfTake (kUfsPerfRequest), queue = perfTake (kUfsPerfQueue), copy = perfTake (kUfsPerfCopy),
                   bounce = perfTake (kUfsPerfBounceWait), take = perfTake (kUfsPerfTake), clean = perfTake (kUfsPerfClean),
                   dev = perfTake (kUfsPerfDevice), inval = perfTake (kUfsPerfInval), slotCopy = perfTake (kUfsPerfSlotCopy),
                   cmdSlot = perfTake (kUfsPerfCommand), cmdZc = perfTake (kUfsPerfCommandZc),
                   cmdDirect = perfTake (kUfsPerfCommandDirect), direct = perfTake (kUfsPerfDirect), flush = perfTake (kUfsPerfFlush);
  uint64_t size[kPerfSizeBuckets];
  for (unsigned i = 0; i < kPerfSizeBuckets; ++i) size[i] = __atomic_exchange_n (&gPerfSize[i], 0, __ATOMIC_RELAXED);
  const uint64_t unaligned = __atomic_exchange_n (&gPerfUnaligned, 0, __ATOMIC_RELAXED);
  const UfsPerfDepth rq = perfDepthTake (gPerfRequests, now), cq = perfDepthTake (gPerfCommands, now);
  const uint64_t rqx10 = rq.area * 10 / windowTicks, cqx10 = cq.area * 10 / windowTicks;
  const uint64_t busyUs = perfMicros (cq.busy);
  const uint64_t cmds = cmdSlot.count + cmdZc.count + cmdDirect.count, cmdBytes = cmdSlot.bytes + cmdZc.bytes + cmdDirect.bytes;
  const uint64_t cmdAvg = cmds ? perfMicros (cmdSlot.ticks + cmdZc.ticks + cmdDirect.ticks) / cmds : 0;
  if (!print) return;
  IOLog ("NativeUfs: perf %u s: req %llu (%llu KiB) avg %llu us max %llu us, queue %llu us, copy %llu us/MiB; qd %llu.%llu max %u busy "
         "%llu%%; sizes %llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu, unaligned %llu, bounce waits %llu, direct %llu\n",
         second, req.count, req.bytes >> 10, perfAvg (req), perfMicros (req.maxTicks), perfAvg (queue), perfPerMiB (copy),
         rqx10 / 10, rqx10 % 10, rq.max, rq.busy * 100 / windowTicks, size[0], size[1], size[2], size[3], size[4], size[5], size[6],
         size[7], size[8], size[9], unaligned, bounce.count, direct.count);
  IOLog ("NativeUfs: perf %u s: cmd %llu zc + %llu slot + %llu direct (%llu KiB) avg %llu us; dev avg %llu us max %llu us, %llu MB/s "
         "busy; clean %llu inval %llu slotcopy %llu flush %llu us/MiB; take %llu us; qd %llu.%llu max %u busy %llu%%\n",
         second, cmdZc.count, cmdSlot.count, cmdDirect.count, cmdBytes >> 10, cmdAvg, perfAvg (dev), perfMicros (dev.maxTicks),
         busyUs ? dev.bytes / busyUs : 0, perfPerMiB (clean), perfPerMiB (inval), perfPerMiB (slotCopy), perfPerMiB (flush),
         perfAvg (take), cqx10 / 10, cqx10 % 10, cq.max, cq.busy * 100 / windowTicks);
  IOLog ("NativeUfs: perf %u s: cs native4k: %lu 16K blocks (%lu MiB) pre-hashed, %lu signatures ready, %lu 4K page checks, %lu bad hashes\n",
         second, cs[0], cs[0] >> 6, cs[1], cs[2], cs[3]);
}

// native-ufs-perf=1, once after the bring-up (no command is in flight then): the link as the boot firmware left it (UniPro PA
// attributes through DME_GET), the slots and the DMA reach.
static void perfLinkLine (void)
{
  static const uint16_t kAttr[] = { 0x1568, 0x1560, 0x1561, 0x1583, 0x1580, 0x1581, 0x1571, 0x156a, 0x1569, 0x1584 };
  uint32_t v[sizeof (kAttr) / sizeof (kAttr[0])];
  for (unsigned i = 0; i < sizeof (kAttr) / sizeof (kAttr[0]); ++i)
    if (!native_ufs_dme_get (kAttr[i], 0, &v[i])) v[i] = 0xffffffffU;
  IOLog ("NativeUfs: perf link: tx gear %u lanes %u of %u, rx gear %u lanes %u of %u, pwrmode %02x (rx<<4|tx: 1 fast, 2 slow, 4 fastauto,"
         " 5 slowauto), hs series %u (1 A, 2 B), termination tx %u rx %u; ahit %08x; slots %u, list mode %u, zero copy %d, dma limit %llx\n",
         v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], read32 (gHost.hc, 0x18), native_ufs_slots, native_ufs_list_mode,
         gZeroCopy ? 1 : 0, static_cast<unsigned long long> (gDmaLimit));
}

static void ioLogThread (void *argument, wait_result_t)
{
  unsigned seconds = static_cast<unsigned> (reinterpret_cast<uintptr_t> (argument));
  uint64_t lastReads = native_ufs_block_reads, lastBytes = native_ufs_bytes_read, totalBytes = 0;
  uint64_t lastTick = mach_absolute_time ();
  for (unsigned s = 1; s <= seconds; s++) {
    IOSleep (1000);
    uint64_t reads = native_ufs_block_reads, bytes = native_ufs_bytes_read;
    uint64_t dr = reads - lastReads, db = bytes - lastBytes;
    totalBytes += db;
    if (dr) IOLog ("NativeUfs: iolog %u s: %llu reads, %llu KiB (%llu MiB so far)\n", s, dr, db >> 10, totalBytes >> 20);
    const uint64_t tick = mach_absolute_time ();
    perfLines (s, tick - lastTick, dr != 0);   // a second without reads: its sums are taken and dropped
    lastTick = tick;
    lastReads = reads;
    lastBytes = bytes;
  }
  IOLog ("NativeUfs: iolog ends after %u s: %llu MiB read in it\n", seconds, totalBytes >> 20);
}

#if NATIVE_UFS_DATA_WRITES
static OSSharedPtr<IOMemoryMap> gLogPstoreMap;
static uintptr_t gLogPstoreVa = 0;
static uint64_t gLogPstoreBytes = 0;
static uint8_t *gLogPanicBounce = nullptr;
static int (*gOrigHaltRestart) (unsigned int type) = nullptr;
static volatile uint32_t gPanicFlushed = 0;

static bool nvramFlushToUfs (uintptr_t va, uint64_t pstoreBytes, uint8_t *bounce,
                             uint32_t *outStart, uint32_t *outSize,
                             bool checkUnchanged, uint32_t lastStart, uint32_t lastSize)
{
  volatile const uint32_t *hdr = reinterpret_cast<volatile const uint32_t *> (va);
  const uint32_t sig = hdr[0];
  const uint32_t start = hdr[1];
  const uint32_t size = hdr[2];
  __asm__ volatile ("dmb ishld" ::: "memory");
  if (sig != 0x43474244U) return true;
  if (checkUnchanged && start == lastStart && size == lastSize) return true;
  const uint32_t cap = static_cast<uint32_t> (pstoreBytes) - 12U;
  const uint32_t clampedSize = size <= cap ? size : cap;
  uint32_t writeBlocks = (12U + clampedSize + 4095U) / 4096U;
  if (writeBlocks == 0) writeBlocks = 1;
  if (writeBlocks > gLogRegionBlocks) writeBlocks = static_cast<uint32_t> (gLogRegionBlocks);
  const uint32_t maxChunkBlocks = kDataMax / 4096U;
  for (uint32_t done = 0; done < writeBlocks; done += maxChunkBlocks) {
    const uint32_t chunk = (writeBlocks - done > maxChunkBlocks) ? maxChunkBlocks : (writeBlocks - done);
    const uint32_t words = chunk * (4096U / 8U);
    // Use aligned 64-bit volatile reads from kIOMapInhibitCache (Device memory) — never libc memcpy!
    volatile const uint64_t *src64 = reinterpret_cast<volatile const uint64_t *> (va + static_cast<uintptr_t> (done) * 4096U);
    uint64_t *dst64 = reinterpret_cast<uint64_t *> (bounce);
    for (uint32_t w = 0; w < words; ++w) dst64[w] = src64[w];
    if (hostWrite4k (0, gLogRegionFirst + done, chunk, bounce, true) != kIOReturnSuccess) return false;
  }
  (void) hostSyncCache ();
  if (outStart) *outStart = start;
  if (outSize) *outSize = size;
  return true;
}

extern "C" int native_ufs_log_panic (void)
{
  if (__atomic_load_n (&gPanicClockBlocked, __ATOMIC_ACQUIRE) || gPower.state != UfsPower::On || gPower.clocksGated) return 0;
  if (__atomic_exchange_n (&gPanicFlushed, 1U, __ATOMIC_ACQ_REL)) return 0;
  const uintptr_t va = __atomic_load_n (&gLogPstoreVa, __ATOMIC_ACQUIRE);
  if (!va || !gLogPanicBounce || !gLogRegionBlocks || !gHost.ready || gHost.poisoned) return 0;
  gHostPanic = true;
  __asm__ volatile ("dsb sy" ::: "memory");
  uint32_t start = 0, size = 0;
  return nvramFlushToUfs (va, gLogPstoreBytes, gLogPanicBounce, &start, &size, false, 0, 0) ? 1 : 0;
}

static int nvramPanicHaltRestart (unsigned int type)
{
  if (type == kPEPanicRestartCPU || type == kPERestartCPU || type == kPEHaltCPU ||
      type == kPEPanicRestartCPUNoCallouts || panic_active ()) {
    (void) native_ufs_log_panic ();
  }
  return gOrigHaltRestart ? gOrigHaltRestart (type) : -1;
}

static void nvramLogThread (void *, wait_result_t)
{
  MuyuConfig::Options opts;
  opts.adtPath = "/arm-io/ufs";
  const uint64_t pstoreBase = MuyuConfig::get ("pstore-console", uint64_t(0), opts);
  if (!pstoreBase) return;
  const uint64_t pstoreBytes = MuyuConfig::get ("pstore-console-size", uint64_t(0x100000), opts);
  if ((pstoreBase & 4095ULL) || pstoreBytes < 0x10000ULL || pstoreBytes > 0x400000ULL || (pstoreBytes & 4095ULL)) return;
  const uint64_t totalBlocks = pstoreBytes / 4096ULL;
  constexpr uint64_t guardBlocks = NVRAM_LAYOUT_DBGC_LBA_START; // Reserve LBAs 0..1 (boot_guard) and 2..3 (trial_boot).
  if (totalBlocks > NVRAM_LAYOUT_DBGC_LBA_COUNT ||
      !gAllowedLog.fits (guardBlocks + totalBlocks) ||
      !ufsRangeFitsRead10 (gAllowedLog.first + guardBlocks, totalBlocks)) {
    IOLog ("NativeUfs: nvram-log: macos_nvram range invalid for %llu blocks (+%llu guard blocks)\n",
           totalBlocks, guardBlocks);
    return;
  }
  const uintptr_t va = mapPhys (pstoreBase, pstoreBytes, gLogPstoreMap);
  if (!va) {
    IOLog ("NativeUfs: nvram-log: mapPhys(0x%llx, 0x%llx) failed\n", pstoreBase, pstoreBytes);
    return;
  }
  uint8_t *bounce = static_cast<uint8_t *> (IOMallocAligned (kDataMax, kUfsDmaGranule));
  if (!bounce) {
    IOLog ("NativeUfs: nvram-log: bounce alloc failed\n");
    return;
  }
  gLogPanicBounce = static_cast<uint8_t *> (IOMallocAligned (kDataMax, kUfsDmaGranule));
  gLogRegionFirst = gAllowedLog.first + guardBlocks;
  gLogRegionBlocks = totalBlocks;
  gLogPstoreBytes = pstoreBytes;
  __atomic_store_n (&gLogPstoreVa, va, __ATOMIC_RELEASE);
  if (gLogPanicBounce && PE_halt_restart && PE_halt_restart != nvramPanicHaltRestart) {
    gOrigHaltRestart = PE_halt_restart;
    PE_halt_restart = nvramPanicHaltRestart;
    IOLog ("NativeUfs: nvram-log panic flush armed via PE_halt_restart (slot 31 polling)\n");
  }
  IOLog ("NativeUfs: nvram-log armed: LBA %llu (+%llu blocks) <- pstore 0x%llx (+0x%llx)\n",
         gLogRegionFirst, gLogRegionBlocks, pstoreBase, pstoreBytes);
  uint32_t lastStart = 0xffffffffU, lastSize = 0xffffffffU;
  bool errLogged = false;
  IOSleep (3000);
  for (unsigned tick = 0; tick < 720; ++tick) {
    if (!gHost.ready || gHost.poisoned || hostAsyncPoisoned () || gHostPanic) break;
    if (!nvramFlushToUfs (va, pstoreBytes, bounce, &lastStart, &lastSize, true, lastStart, lastSize)) {
      if (!errLogged) {
        errLogged = true;
        IOLog ("NativeUfs: nvram-log write failed\n");
      }
    }
    IOSleep (5000);
  }
  IOFreeAligned (bounce, kDataMax);
}
#endif

// ---- System sleep: the power tree (UniXNU-piano, native-ufs-suspend=1; RootPower.h has the sequence) ----------------------------
// native-ufs-suspend=1 joins NativeUfs to the power tree once the root windows are prepared (startRoot), so IOPMrootDomain takes it
// to off before a system sleep and back on after; the Data disk (NativeRamBlock) joins as its power child, so it is held and synced
// before the link goes down and released after the link is back. 0 (the default): not in the power tree at all, as before.
// native-ufs-gdsc-sleep=1 (default 0, overridable to 1): after gating the 9 GCC UFS branch clocks in Hibern8, also gate tcsr_ufs_clkref_en
// and collapse gcc_ufs_mem_phy_gdsc / gcc_ufs_phy_gdsc (with RETAIN_FF_ENABLE preserved) so VDD_CX can collapse (fail-closed if TCSR bit0!=1).
#if !(defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635)
static uint32_t gPowerArg = 0;
static uint32_t gGdscSleepArg = 0;
static uint32_t gGdscMaskArg = ufs_sleep_clocks::kGdscMaskAll;
static uint32_t gPhyColdArg = 0;
static uint32_t gPhyProbeArg = 0;
#endif
// native-ufs-suspend-cancel=1 (2026-11-12, default 0): a suspend NativeUfs had to abort for a state the system
// must not sleep in (RootPower.h ufsCancelWanted: the Data store not synced, I/O in flight, the cache not synced, a link that cannot
// enter Hibern8) asks the kernel to cancel the whole sleep (sm8750power::cancelSystemSleep; honoured by k27 0064 with
// piano-sleep-cancel=1, else refused and the sleep goes on with UFS up, as before).
static uint32_t gCancelArg = 0;
static uint32_t gCancels = 0, gCancelRefusals = 0;
// native-ufs-suspend-abort-test=N (a test's switch, default 0): suspend N is aborted as "I/O in flight" before anything is held or
// touched (no hold, no drain, no sync, no UIC command), so an unattended run proves the cancel path with the link never in Hibern8.
static uint32_t gAbortTest = 0;
static volatile int gPowerJoin = 0;   // 0 root start still running, 1 joined, -1 not taking part
static NativeUfs *gPowerOwner = nullptr;
// UEFI's UFS clocks and power domains, read only, for the log: NativeUfs holds none of them and never writes GCC (GccUfs.h).
static OSSharedPtr<IOMemoryMap> gPowerGccMap, gPowerPhyGdscMap, gPowerTcsrMap;
static uintptr_t gPowerGcc = 0, gPowerPhyGdsc = 0, gPowerTcsr = 0;
// Keep the boot probe for diagnostic reads only. Never pass this pointer
// to the clock gate callbacks or use it to authorize a PHY reset.
static uintptr_t gTcsrTraceBase = 0;
static bool gTcsrTraceRequested = false;
static bool gPowerTcsrBootProbed = false, gPowerTcsrBootOk = false;
static uint32_t gPowerTcsrBootRaw = 0;
static ufs_sleep_clocks::State gPowerClockState;

#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
static OSSharedPtr<IOMemoryMap> gPhyMap;
static uintptr_t gPhyBase = 0;
static bool gPowerGdscAllowed = false;
static ufs_phy_cold::PhyLayout gPhyColdLayout = ufs_phy_cold::cliffsLayout ();
static ufs_phy_cold::Snapshot gPhyColdSnapshot;
static ufs_phy_cold::Diag gPhyColdDiag;
static ufs_phy_cold::ProbeReport gPhyProbeReport;
static bool gPhyBootProbed = false, gPhyColdReady = false;
namespace {
static void probePowerTcsrBoot (void)
{
  if (gPowerTcsrBootProbed) return;
  gPowerTcsrBootProbed = true;
  if (TCSR_UFS_CLKREF_PAGE == 0) {
    IOLog ("NativeUfs: TCSR tcsr_ufs_clkref_en unconfigured; gdsc-sleep=%u fail-closed\n", gGdscSleepArg == 1 ? 1U : 0U);
    return;
  }
  OSSharedPtr<IOMemoryMap> tcsrMap;
  const uintptr_t tcsr = mapPhys (TCSR_UFS_CLKREF_PAGE, 0x1000, tcsrMap);
  const bool mapped = tcsr != 0;
  const uint32_t raw = mapped ? read32 (tcsr, TCSR_UFS_CLKREF_OFF) : 0U;
  gPowerTcsrBootRaw = raw;
  gPowerTcsrBootOk = ufs_sleep_clocks::tcsrClkrefBootOk (mapped, raw);
  if (gTcsrTraceRequested && gPowerTcsrBootOk && !gGdscSleepArg) {
    gPowerTcsrMap = tcsrMap;
    gTcsrTraceBase = tcsr;
  }
  const bool allowGdsc = ufs_sleep_clocks::shouldCollapseGdsc (gGdscSleepArg == 1, gPowerTcsrBootOk);
  IOLog ("NativeUfs: TCSR tcsr_ufs_clkref_en @%#llx mapped=%u raw=%08x bit0=%u gdsc-sleep=%u->%s\n",
         static_cast<unsigned long long> (TCSR_UFS_CLKREF_PAGE + TCSR_UFS_CLKREF_OFF),
         mapped ? 1U : 0U, raw, raw & ufs_sleep_clocks::kCbcrEnable,
         gGdscSleepArg == 1 ? 1U : 0U, allowGdsc ? "enabled" : "fail-closed");
}

static void ufsMmioWrite (uintptr_t base, uint32_t off, uint32_t v)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (base, off, v);
  __asm__ volatile ("dsb sy" ::: "memory");
}
static ufs_phy_cold::Io hostPhyColdIo (void)
{
  return {
    nullptr, gPhyBase != 0, gHost.hc != 0,
    [] (void *, uint32_t off) { return read32 (gPhyBase, off); },
    [] (void *, uint32_t off, uint32_t v) { ufsMmioWrite (gPhyBase, off, v); },
    [] (void *, uint32_t off) { return read32 (gHost.hc, off); },
    [] (void *, uint32_t off, uint32_t v) { ufsMmioWrite (gHost.hc, off, v); },
    [] (void *, uint32_t us) { IODelay (us); },
  };
}
static bool hostPhyColdReinit (const char **why)
{
  if (!gPhyColdReady) {
    if (why) *why = "UFS PHY cold snapshot not ready";
    IOLog ("NativeUfs: phy-cold: reinit refused: snapshot not ready\n");
    return false;
  }
  if (!hostPowerClocksUp ()) {
    if (why) *why = "UFS clocks are not up for PHY cold reinit";
    IOLog ("NativeUfs: phy-cold: reinit refused: UFS clocks not up\n");
    return false;
  }
  const char *localWhy = "";
  const bool ok = ufs_phy_cold::reinit (hostPhyColdIo (), gPhyColdLayout, gPhyColdSnapshot,
                                        gPhyColdArg == 1, gPhyColdDiag, &localWhy);
  if (why) *why = localWhy;
  const uint32_t pcs0580 = gPhyBase ? read32 (gPhyBase, 0x0580U) : 0U;
  const uint32_t pcs05a8 = gPhyBase ? read32 (gPhyBase, 0x05a8U) : 0U;
  const uint32_t pcs05cc = gPhyBase ? read32 (gPhyBase, 0x05ccU) : 0U;
  IOLog ("NativeUfs: phy-cold: reinit %s step=%s off=%#x val=%08x writes=%u replayed=%u elapsed=%uus pcs0580=%08x pcs05a8=%08x pcs05cc=%08x%s%s\n",
         ok ? "OK" : "FAILED", gPhyColdDiag.step, gPhyColdDiag.lastOff, gPhyColdDiag.lastVal,
         gPhyColdDiag.writes, gPhyColdDiag.replayed, gPhyColdDiag.elapsedUs,
         pcs0580, pcs05a8, pcs05cc,
         ok ? "" : " why=", ok ? "" : localWhy);
  return ok;
}
static void probeAndCaptureUfsPhyBoot (void)
{
  if (gPhyBootProbed) return;
  gPhyBootProbed = true;
  if (!hostPowerClocksUp ()) {
    IOLog ("NativeUfs: phy-cold: boot probe skipped (clocks not up)\n");
    return;
  }
  OSSharedPtr<IOMemoryMap> tmpGccMap, tmpPhyGdscMap, tmpTcsrMap;
  const uintptr_t gccBase = gPowerGcc ? gPowerGcc : mapPhys (GCC_BASE + GCC_UFS_PAGE_OFFSET, 0x1000, tmpGccMap);
  const uintptr_t phyGdscBase = gPowerPhyGdsc ? gPowerPhyGdsc : mapPhys (GCC_BASE + GCC_UFS_MEM_PHY_GDSCR, 0x1000, tmpPhyGdscMap);
  const uintptr_t tcsrBase = gPowerTcsr ? gPowerTcsr :
      (TCSR_UFS_CLKREF_PAGE != 0 ? mapPhys (TCSR_UFS_CLKREF_PAGE, 0x1000, tmpTcsrMap) : 0);
  const uint32_t memPhyGdscRaw = phyGdscBase ? read32 (phyGdscBase, 0) : 0U;
  const uint32_t phyAuxRaw = gccBase ? read32 (gccBase, GCC_UFS_PHY_PHY_AUX_ENABLE - GCC_UFS_PAGE_OFFSET) : 0U;
  const uint32_t tcsrRaw = tcsrBase ? read32 (tcsrBase, TCSR_UFS_CLKREF_OFF) : 0U;
  const bool memPhyOk = (phyGdscBase != 0) && ((memPhyGdscRaw & ufs_sleep_clocks::kGdscPwrOn) != 0);
  const bool phyAuxOk = (gccBase != 0) &&
                        ((phyAuxRaw & ufs_sleep_clocks::kCbcrEnable) != 0) &&
                        ((phyAuxRaw & ufs_sleep_clocks::kCbcrClkOff) == 0);
  const bool tcsrOk = (tcsrBase != 0) && ((tcsrRaw & ufs_sleep_clocks::kCbcrEnable) != 0);
  if (!memPhyOk || !phyAuxOk || !tcsrOk) {
    IOLog ("NativeUfs: phy-cold: boot probe fail-closed (hw clock check failed): "
           "mem_phy_gdsc@%#llx=%08x(map=%u,ok=%u) phy_aux_clk@%#llx=%08x(map=%u,ok=%u) tcsr_clkref@%#llx=%08x(map=%u,ok=%u)\n",
           static_cast<unsigned long long> (GCC_BASE + GCC_UFS_MEM_PHY_GDSCR),
           memPhyGdscRaw, phyGdscBase ? 1U : 0U, memPhyOk ? 1U : 0U,
           static_cast<unsigned long long> (GCC_BASE + GCC_UFS_PHY_PHY_AUX_ENABLE),
           phyAuxRaw, gccBase ? 1U : 0U, phyAuxOk ? 1U : 0U,
           static_cast<unsigned long long> (TCSR_UFS_CLKREF_PAGE + TCSR_UFS_CLKREF_OFF),
           tcsrRaw, tcsrBase ? 1U : 0U, tcsrOk ? 1U : 0U);
    return;
  }
  IOLog ("NativeUfs: phy-cold: hw clock check ok (mem_phy_gdsc=%08x phy_aux_clk=%08x tcsr_clkref=%08x); "
         "mapping ufsphy_mem @%#llx size=%#llx (phy-probe=%u phy-cold=%u gdsc-sleep=%u)\n",
         memPhyGdscRaw, phyAuxRaw, tcsrRaw,
         static_cast<unsigned long long> (UFS_PHY_BASE), static_cast<unsigned long long> (UFS_PHY_SIZE),
         gPhyProbeArg, gPhyColdArg, gGdscSleepArg);
  if (!gPhyBase) gPhyBase = mapPhys (UFS_PHY_BASE, UFS_PHY_SIZE, gPhyMap);
  if (!gPhyBase) {
    IOLog ("NativeUfs: phy-cold: failed to map ufsphy_mem @%#llx (%#llx)\n",
           static_cast<unsigned long long> (UFS_PHY_BASE), static_cast<unsigned long long> (UFS_PHY_SIZE));
    return;
  }
  const ufs_phy_cold::Io io = hostPhyColdIo ();
  if (gPhyProbeArg > 0) {
    IOLog ("NativeUfs: phy-probe: starting read-only probe @%#llx size=%#llx mode=%u verified=%u\n",
           static_cast<unsigned long long> (UFS_PHY_BASE), static_cast<unsigned long long> (UFS_PHY_SIZE),
           gPhyProbeArg, ufs_phy_cold::layoutReadyForLive () ? 1U : 0U);
    if (ufs_phy_cold::probeReadOnly (io, gPhyColdLayout, gPhyProbeReport)) {
      const auto &rep = gPhyProbeReport;
      IOLog ("NativeUfs: phy-probe: @%#llx size=%#llx nonZero=%u/%u first=%#x last=%#x hash=%08x hcCfg1=%08x verified=%u\n",
             static_cast<unsigned long long> (UFS_PHY_BASE), static_cast<unsigned long long> (UFS_PHY_SIZE),
             rep.nonZeroWords, rep.totalWords, rep.firstNonZeroOff, rep.lastNonZeroOff, rep.fullHash,
             rep.hasHcCfg1 ? rep.hcCfg1 : 0U, ufs_phy_cold::layoutReadyForLive () ? 1U : 0U);
      if (rep.hasPcs) {
        IOLog ("NativeUfs: phy-probe: pcs swReset=%08x powerDown=%08x start=%08x ready=%08x\n",
               rep.swReset, rep.powerDown, rep.start, rep.readyStatus);
      }
      char line[192];
      size_t pos = 0;
      unsigned inLine = 0;
      for (uint32_t b = 0; b < ufs_phy_cold::kBucketCount; ++b) {
        const auto &bk = rep.buckets[b];
        if (!bk.nonZero) continue;
        const int n = snprintf (line + pos, sizeof (line) - pos, "%s%04x:%u(%04x..%04x,%08x)",
                                inLine ? " " : "", bk.baseOff, bk.nonZero, bk.firstNonZero, bk.lastNonZero, bk.hash);
        if (n > 0 && pos + static_cast<size_t> (n) < sizeof (line)) pos += static_cast<size_t> (n);
        if (++inLine == 4U) {
          IOLog ("NativeUfs: phy-probe: b %s\n", line);
          pos = 0;
          inLine = 0;
        }
      }
      if (inLine) IOLog ("NativeUfs: phy-probe: b %s\n", line);
      if (gPhyProbeArg >= 2) {
        static constexpr unsigned kMaxDump = 512U;
        unsigned dumped = 0;
        pos = 0;
        inLine = 0;
        for (uint32_t off = 0; off < ufs_phy_cold::kPhyWindowBytes && dumped < kMaxDump; off += 4U) {
          const uint32_t v = read32 (gPhyBase, off);
          if (!v) continue;
          const int n = snprintf (line + pos, sizeof (line) - pos, "%s%04x:%08x", inLine ? " " : "", off, v);
          if (n > 0 && pos + static_cast<size_t> (n) < sizeof (line)) pos += static_cast<size_t> (n);
          ++dumped;
          if (++inLine == 8U) {
            IOLog ("NativeUfs: phy-probe: r %s\n", line);
            pos = 0;
            inLine = 0;
          }
        }
        if (inLine) IOLog ("NativeUfs: phy-probe: r %s\n", line);
      }
    }
  }
  if (gPhyColdArg == 1 || gGdscSleepArg == 1) {
    const char *capWhy = "";
    const bool capOk = ufs_phy_cold::capture (io, gPhyColdLayout, gPhyColdSnapshot, &capWhy);
    if (capOk && gPhyColdArg == 1) {
      gPhyColdReady = true;
      gPhyReinitFn = hostPhyColdReinit;
      IOLog ("NativeUfs: phy-cold: snapshot valid (count=%u nonZero=%u skipped=%u lhash=%08x csum=%08x ready=%08x pcs0580=%08x pcs05a8=%08x pcs05cc=%08x)\n",
             gPhyColdSnapshot.count, gPhyColdSnapshot.nonZeroCount, gPhyColdSnapshot.skippedExcluded,
             gPhyColdSnapshot.layoutHash, gPhyColdSnapshot.checksum, gPhyColdSnapshot.pcsReadyBoot,
             read32 (gPhyBase, 0x0580U), read32 (gPhyBase, 0x05a8U), read32 (gPhyBase, 0x05ccU));
    } else {
      gPhyColdReady = false;
      gPhyReinitFn = nullptr;
      if (gPhyColdArg == 1) {
        IOLog ("NativeUfs: phy-cold: snapshot refused (fail-closed): %s (pcs0580=%08x pcs05a8=%08x pcs05cc=%08x)\n",
               capWhy, read32 (gPhyBase, 0x0580U), read32 (gPhyBase, 0x05a8U), read32 (gPhyBase, 0x05ccU));
      } else {
        IOLog ("NativeUfs: phy-cold: snapshot refused (fail-closed): %s\n",
               capOk ? "native-ufs-phy-cold=0 (opt-in disabled)" : capWhy);
      }
    }
  }
}
static ufs_sleep_clocks::Io hostPowerClockIo (void)
{
  ufs_sleep_clocks::Io io = {
    nullptr, gPowerGcc != 0, gPowerPhyGdsc != 0, gPowerTcsr != 0 && gPowerGdscAllowed,
    [] (void *, uint32_t off) { return read32 (gPowerGcc, off); },
    [] (void *, uint32_t off, uint32_t v) { ufsMmioWrite (gPowerGcc, off, v); },
    [] (void *, uint32_t off) { return read32 (gPowerPhyGdsc, off); },
    [] (void *, uint32_t off, uint32_t v) { ufsMmioWrite (gPowerPhyGdsc, off, v); },
    [] (void *) { return read32 (gPowerTcsr, TCSR_UFS_CLKREF_OFF); },
    [] (void *, uint32_t v) { ufsMmioWrite (gPowerTcsr, TCSR_UFS_CLKREF_OFF, v); },
    [] (void *, uint32_t us) { IODelay (us); },
  };
  if (gPhyBase != 0) {
    io.hasPhy = true;
    io.phyWrite = [] (void *, uint32_t off, uint32_t v) { ufsMmioWrite (gPhyBase, off, v); };
  }
  return io;
}
static bool hostPowerGateClocks (const char **why, uint32_t *gatedCount)
{
  const bool collapseGdsc = gPowerGdscAllowed && ufs_phy_cold::canCollapseGdsc (
      gGdscSleepArg == 1, gPowerTcsrBootOk, gPhyColdArg == 1, gPhyColdLayout, gPhyColdSnapshot, nullptr);
  const bool ok = ufs_sleep_clocks::gate (hostPowerClockIo (), gPowerClockState,
                                          collapseGdsc ? gGdscMaskArg : 0U, why);
  *gatedCount = ok ? ufs_sleep_clocks::gatedCount (gPowerClockState) : 0;
  if (!ok) IOLog ("NativeUfs: clock gate failed on %s (reg=%08x): %s\n", gPowerClockState.failedName, gPowerClockState.failedReg, why && *why ? *why : "error");
  return ok;
}
static bool hostPowerRestoreClocks (const char **why)
{
  const bool ok = ufs_sleep_clocks::ungate (hostPowerClockIo (), gPowerClockState, why);
  if (!ok) IOLog ("NativeUfs: clock restore failed on %s (reg=%08x): %s\n", gPowerClockState.failedName, gPowerClockState.failedReg, why && *why ? *why : "error");
  return ok;
}
static bool hostPowerClocksUp (void)
{
  return !__atomic_load_n (&gPowerClockState.active, __ATOMIC_ACQUIRE) &&
         !__atomic_load_n (&gPowerClockState.gatedMask, __ATOMIC_ACQUIRE) &&
         !__atomic_load_n (&gPowerClockState.tcsrGated, __ATOMIC_ACQUIRE) &&
         !__atomic_load_n (&gPowerClockState.memPhyCollapsed, __ATOMIC_ACQUIRE) &&
         !__atomic_load_n (&gPowerClockState.phyGdscCollapsed, __ATOMIC_ACQUIRE) &&
         !__atomic_load_n (&gPowerClockState.phyTornDown, __ATOMIC_ACQUIRE);
}
static bool hostPowerGdscCollapsed (void)
{
  return gPowerClockState.memPhyCollapsed || gPowerClockState.phyGdscCollapsed ||
         gPowerClockState.tcsrGated || __atomic_load_n (&gPowerClockState.phyResetPending, __ATOMIC_ACQUIRE);
}
static bool hostPowerPhyResetPending (void)
{
  return __atomic_load_n (&gPowerClockState.phyResetPending, __ATOMIC_ACQUIRE);
}
static void hostPowerClearPhyReset (void)
{
  ufs_sleep_clocks::clearPhyResetPending (gPowerClockState);
}
}
#endif

static void powerClockLine (const char *when)
{
  if (!gPowerGcc) return;
  const uintptr_t tcsr = gPowerTcsr ? gPowerTcsr : gTcsrTraceBase;
  const auto r = [] (unsigned offset) { return read32 (gPowerGcc, offset - GCC_UFS_PAGE_OFFSET); };
  erhai_log::logf ("NativeUfs: ",
                   "%s: UFS clocks/GDSCs (gated %u, gdsc-sleep=%u, gdsc-mask=%u, tcsr-ok=%u, tcsr-%s=%08x): GDSC %08x/%08x, PHY GDSC %08x/%08x, AXI %08x, "
                   "AHB %08x, UniPro %08x, ICE %08x, TX symbol 0 %08x, RX symbol 0/1 %08x/%08x, PHY aux %08x, aggre AXI %08x", when,
                   ufs_sleep_clocks::gatedCount (gPowerClockState), gGdscSleepArg == 1 ? 1u : 0u, gGdscMaskArg,
                   gPowerTcsrBootOk ? 1u : 0u, tcsr ? "live" : "boot",
                   tcsr ? read32 (tcsr, TCSR_UFS_CLKREF_OFF) : gPowerTcsrBootRaw,
                   r (GCC_UFS_PHY_GDSCR), r (GCC_UFS_PHY_GDSCR + 4),
                   gPowerPhyGdsc ? read32 (gPowerPhyGdsc, 0) : 0, gPowerPhyGdsc ? read32 (gPowerPhyGdsc, 4) : 0,
                   r (GCC_UFS_PHY_AXI_ENABLE), r (GCC_UFS_PHY_AHB_ENABLE),
                   r (GCC_UFS_PHY_UNIPRO_CORE_ENABLE), r (GCC_UFS_PHY_ICE_CORE_ENABLE), r (GCC_UFS_PHY_TX_SYMBOL0_ENABLE),
                   r (GCC_UFS_PHY_RX_SYMBOL0_ENABLE), r (GCC_UFS_PHY_RX_SYMBOL1_ENABLE), r (GCC_UFS_PHY_PHY_AUX_ENABLE),
                   r (GCC_AGGRE_UFS_PHY_AXI_ENABLE));
}

void NativeUfs::joinPower (void)
{
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
  gPowerGcc = mapPhys (GCC_BASE + GCC_UFS_PAGE_OFFSET, 0x1000, gPowerGccMap);
  gPowerPhyGdsc = mapPhys (GCC_BASE + GCC_UFS_MEM_PHY_GDSCR, 0x1000, gPowerPhyGdscMap);
  probePowerTcsrBoot ();
  if (gPhyProbeArg || gPhyColdArg || gGdscSleepArg) probeAndCaptureUfsPhyBoot ();
  const char *gdscRefuseWhy = nullptr;
  gPowerGdscAllowed = ufs_phy_cold::canCollapseGdsc (
      gGdscSleepArg == 1, gPowerTcsrBootOk, gPhyColdArg == 1, gPhyColdLayout, gPhyColdSnapshot, &gdscRefuseWhy);
  if (gPowerGdscAllowed && TCSR_UFS_CLKREF_PAGE != 0) {
    gPowerTcsr = mapPhys (TCSR_UFS_CLKREF_PAGE, 0x1000, gPowerTcsrMap);
    if (!gPowerTcsr) {
      gPowerGdscAllowed = false;
      IOLog ("NativeUfs: power: TCSR re-map failed; failing closed for native-ufs-gdsc-sleep=1\n");
    }
  } else if (gGdscSleepArg == 1 && !gPowerGdscAllowed) {
    IOLog ("NativeUfs: power: native-ufs-gdsc-sleep=1 refused (fail-closed): %s; staying at branch-gate only\n",
           gdscRefuseWhy ? gdscRefuseWhy : "PHY cold snapshot unavailable");
  }
  fPowerJoined = true;
  const IOReturn r = sm8750power::join (this);
  if (r != kIOReturnSuccess) {
    fPowerJoined = false;
    fPowerSeenOn = false;
    IOLog ("NativeUfs: power: native-ufs-suspend=1 but registerPowerDriver failed (%#x): no part in a system sleep\n", r);
    PMstop ();
    gPowerJoin = -1;
    return;
  }
  gPowerOwner = this;
  __atomic_store_n (&gPowerJoin, 1, __ATOMIC_RELEASE);   // after gPowerOwner: native_ufs_power_parent reads them in that order
  IOLog ("NativeUfs: power: native-ufs-suspend=1: in the power tree; a system sleep holds and drains the queue, syncs the cache, "
         "turns auto-hibernate off and puts the link into Hibern8; any failure first undoes it and %s\n",
         gCancelArg ? "the kernel is asked to cancel the sleep (native-ufs-suspend-cancel=1)" : "the sleep goes on with UFS up");
  powerClockLine ("power");
#else
  IOLog ("NativeUfs: power: native-ufs-suspend=1 needs the SM8750 link handling; no part in a system sleep\n");
  gPowerJoin = -1;
#endif
}

#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
extern "C" void piano_s2idle_set_ufs_quiesced (bool quiesced);
#endif

IOReturn NativeUfs::setPowerState (unsigned long state, IOService *)
{
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
  if (!fPowerJoined) return kIOPMAckImplied;
  piano_s2idle_set_ufs_quiesced (false);
  if (state != sm8750power::kOff) {
    fPowerSeenOn = true;   // IOKit's initial change is to on (the root domain supplies it): nothing to undo then
    hostResume ();
  } else if (!fPowerSeenOn) {
    IOLog ("NativeUfs: power: an off before the first on (not a system sleep): ignored\n");
  } else if (gAbortTest && gPower.state == UfsPower::On && gPower.suspends + 1 == gAbortTest) {
    ++gPower.suspends;
    ++gPower.aborts;
    gPower.abortKind = UfsAbort::InFlight;
    gPower.lastStep = "test";
    gPower.lastWhy = "native-ufs-suspend-abort-test";
    IOLog ("NativeUfs: power: suspend %u ABORTED by native-ufs-suspend-abort-test=%u (as I/O in flight; nothing held or touched)\n",
           gPower.suspends, gAbortTest);
    cancelSleep ();
  } else if (hostSuspend ()) {
    // hostSuspend holds the queue through resume. An abort or partial gate
    // must never qualify the shared A1NOC path for a sleep vote.
    piano_s2idle_set_ufs_quiesced (gPower.state == UfsPower::Suspended &&
        gPower.txAfter == kTxHibern8 && gPower.clocksGated == ufs_sleep_clocks::kBranchCount &&
        __atomic_load_n (&gPower.irqDisabled, __ATOMIC_ACQUIRE) &&
        __atomic_load_n (&gPanicClockBlocked, __ATOMIC_ACQUIRE));
    powerClockLine ("suspended");
  } else if (gPower.state != UfsPower::Failed && ufsCancelWanted (gPower.abortKind)) {
    cancelSleep ();
  }
#else
  (void) state;
#endif
  return kIOPMAckImplied;
}

#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
// The abort just made is one a sleep must not happen in (ufsCancelWanted): native-ufs-suspend-cancel=1 asks the kernel to cancel it.
void NativeUfs::cancelSleep (void)
{
  if (!gCancelArg) {
    IOLog ("NativeUfs: power: suspend %u aborted (%s): a sleep that should not happen; native-ufs-suspend-cancel=1 would ask the "
           "kernel to cancel it\n", gPower.suspends, ufsAbortName (gPower.abortKind));
  } else {
    char why[96];
    snprintf (why, sizeof (why), "%s (%s: %s)", ufsAbortName (gPower.abortKind), gPower.lastStep, gPower.lastWhy);
    const IOReturn r = sm8750power::cancelSystemSleep ("NativeUfs", why);
    if (r == kIOReturnSuccess) ++gCancels;
    else ++gCancelRefusals;
    erhai_log::logf ("NativeUfs: ",
                     "power: suspend %u aborted (%s): asked the kernel to cancel this sleep (native-ufs-suspend-cancel=1): %s "
                     "(%u cancelled, %u refused)", gPower.suspends, why,
                     r == kIOReturnSuccess ? "cancelled, nothing is suspended" : r == kIOReturnUnsupported ?
                     "refused (piano-sleep-cancel=0, no piano-sleep, or a kernel before k27 0064): the sleep goes on with UFS up" :
                     r == kIOReturnNotReady ? "no system sleep in progress" : "too late", gCancels, gCancelRefusals);
  }
}
#endif

// For NativeRamBlock: the power parent of the Data disk (waits up to 10 s for the root start to decide); nullptr when
// native-ufs-suspend is off or the join failed: the Data disk then takes no part either.
extern "C" IOService *native_ufs_power_parent (void)
{
  for (unsigned i = 0; i < 100 && __atomic_load_n (&gPowerJoin, __ATOMIC_ACQUIRE) == 0; ++i) IOSleep (100);
  return __atomic_load_n (&gPowerJoin, __ATOMIC_ACQUIRE) == 1 ? gPowerOwner : nullptr;
}

// From a power child's off (NativeRamBlock: its store's cache sync failed): the next suspend leaves the link up and says who.
extern "C" void native_ufs_power_veto (const char *who)
{
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
  __atomic_store_n (&gPowerVeto, who ? who : "a power child", __ATOMIC_RELEASE);
#else
  (void) who;
#endif
}

bool NativeUfs::start (IOService *provider)
{
  MuyuConfig::Options ufsOpts;
  ufsOpts.adtPath = "/arm-io/ufs";
  // Validated UFS 4.0 daily defaults (from winZ28-16k-daily.plist); every key remains overridable
  // via boot-arg/ADT/sysctl including explicit =0 opt-out.
  const unsigned rootMode = MuyuConfig::get ("native-ufs-root", uint32_t(1), ufsOpts);
  gPowerArg = MuyuConfig::get ("native-ufs-suspend", uint32_t(1), ufsOpts) == 1 ? 1 : 0;
  gGdscSleepArg = MuyuConfig::get ("native-ufs-gdsc-sleep", uint32_t(0), ufsOpts) == 1 ? 1 : 0;
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
  gTcsrTraceRequested = MuyuConfig::get ("native-ufs-clkref-trace", uint32_t(0), ufsOpts) == 1;
#endif
  gGdscMaskArg = MuyuConfig::get ("native-ufs-gdsc-mask", uint32_t(7), ufsOpts) & ufs_sleep_clocks::kGdscMaskAll;
  gPhyColdArg = MuyuConfig::get ("native-ufs-phy-cold", uint32_t(0), ufsOpts) == 1 ? 1 : 0;
  gPhyProbeArg = MuyuConfig::get ("native-ufs-phy-probe", uint32_t(0), ufsOpts);
  gCancelArg = MuyuConfig::get ("native-ufs-suspend-cancel", uint32_t(0), ufsOpts) == 1 ? 1 : 0;
  gAbortTest = MuyuConfig::get ("native-ufs-suspend-abort-test", uint32_t(0), ufsOpts);
  gRecoverEnabled = MuyuConfig::get ("native-ufs-recover", uint32_t(0), ufsOpts) == 1;
  gAh8Enabled = MuyuConfig::get ("native-ufs-ah8", uint32_t(0), ufsOpts) == 1;
  gCoherentDma = MuyuConfig::get ("native-ufs-coherent-dma", uint32_t(1), ufsOpts) == 1;
  gEspArg = MuyuConfig::get ("native-ufs-esp", uint32_t(1), ufsOpts) == 1 ? 1 : 0;
  gGear5Arg = MuyuConfig::get ("native-ufs-gear5", uint32_t(0), ufsOpts) == 1 ? 1 : 0;
  gWbArg = MuyuConfig::get ("native-ufs-wb", uint32_t(1), ufsOpts) == 1 ? 1 : 0;
  const uint32_t busVoteArg = MuyuConfig::get ("native-ufs-bus-vote", uint32_t(1), ufsOpts);
  const uint32_t cpuBoostArg = MuyuConfig::get ("native-ufs-cpu-boost", uint32_t(1), ufsOpts);
  gBusKbpsArg = MuyuConfig::get ("native-ufs-bus-kbps", uint32_t(0), ufsOpts);
  __atomic_store_n (&gUfsBusVote.enabled, busVoteArg == 1, __ATOMIC_RELEASE);
  __atomic_store_n (&gUfsCpuBoost.enabled, cpuBoostArg == 1, __ATOMIC_RELEASE);
  if (!gBusVoteLookupLock) gBusVoteLookupLock = IOLockAlloc ();
  gWaitMode = ufsWaitModeNorm (MuyuConfig::get ("native-ufs-wait", kUfsWaitSpin, ufsOpts));
  gSpinUs = ufsClampSpinUs (MuyuConfig::get ("native-ufs-spin-us", kUfsDefaultSpinUs, ufsOpts));
  if (!gPowerArg) gPowerJoin = -1;
  IOLog ("NativeUfs: start on %s root=%u root-part=%s recover=%u ah8=%u coherent-dma=%u gdsc-sleep=%u gdsc-mask=%u phy-cold=%u phy-probe=%u esp=%u gear5=%u wb=%u bus-vote=%u bus-kbps=%u cpu-boost=%u wait=%u spin-us=%u\n",
         provider ? provider->getName () : "?", rootMode, kRootName,
         gRecoverEnabled ? 1U : 0U, gAh8Enabled ? 1U : 0U, gCoherentDma ? 1U : 0U, gGdscSleepArg, gGdscMaskArg,
         gPhyColdArg, gPhyProbeArg, gEspArg, gGear5Arg, gWbArg,
         busVoteArg == 1 ? 1U : 0U, gBusKbpsArg, cpuBoostArg == 1 ? 1U : 0U,
         gWaitMode, gSpinUs);
  // Default: active for root mount (native-ufs-root=0 reverts to observation-only). Hardware work runs once,
  // from the root-device personality; the ufshc nub match stays observation-only.
  if (!rootMode || !OSDynamicCast (IOPlatformExpertDevice, provider)) {
    return false;
  }
  if (!gScratch) {
    gScratch = static_cast<uint8_t *> (IOMallocAligned (kDataMax, kUfsDmaGranule));
    if (!gScratch) {
      gPowerJoin = -1;
      return false;
    }
    bzero (gScratch, kDataMax);
  }
  // Select the worker count independently of the optional performance tuning.
  {
    const uint32_t fast = MuyuConfig::get ("native-ufs-fast", uint32_t(0), ufsOpts) == 1 ? 1u : 0u;
    uint32_t workers = 8, bounceKiB = 1024, maxioKiB = 4096;
    if (fast) { workers = kSlots - 1; bounceKiB = 1024; }
    const uint32_t perf = MuyuConfig::get ("native-ufs-perf", uint32_t(0), ufsOpts);
    workers = MuyuConfig::get ("native-ufs-async", workers, ufsOpts);
    bounceKiB = MuyuConfig::get ("native-ufs-bounce", bounceKiB, ufsOpts);
    maxioKiB = MuyuConfig::get ("native-ufs-maxio", maxioKiB, ufsOpts);
    const uint32_t direct = MuyuConfig::get ("native-ufs-direct", uint32_t(1), ufsOpts);
#if !(defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK)
    gDirect = direct == 1;
#endif
    gPerf = perf == 1;
    if (gPerf && !(gPerfLock = IOSimpleLockAlloc ())) gPerf = false;
    if (gPerf) {
      unsigned long before[4];
      perfCsTake (before);   // the code-signing counters from here on
      IOLog ("NativeUfs: perf: cs native4k before the root: %lu 16K blocks pre-hashed, %lu signatures ready\n", before[0], before[1]);
    }
    if (!workers) workers = kSlots - 1;
    if (workers > kSlots - 1) workers = kSlots - 1;
    gBounceBytes = bounceKiB > kDataMax / 1024 ? (bounceKiB >= kXferMax / 1024 ? kXferMax : (bounceKiB * 1024) & ~(kDataMax - 1)) : kDataMax;
    gMaxIoBytes = maxioKiB >= 64 && maxioKiB <= 16384 ? maxioKiB * 1024 : 0;
    gReadWorkers = reads.start(workers, "NativeUfs.read");
    if (!gReadWorkers) { gPowerJoin = -1; return false; }
    IOLog ("NativeUfs: read path: async %u of %u workers, bounce %u KiB, maxio %u KiB, direct %u, perf %u\n",
           gReadWorkers, workers, gBounceBytes >> 10, gMaxIoBytes >> 10, gDirect ? 1 : 0, gPerf ? 1 : 0);
  }
  unsigned iolog = MuyuConfig::get ("native-ufs-iolog", uint32_t(0), ufsOpts);
  if (iolog || (gPerf && (iolog = 120))) {
    if (iolog > 600) iolog = 600;
    thread_t thread = nullptr;
    if (kernel_thread_start (ioLogThread, reinterpret_cast<void *> (static_cast<uintptr_t> (iolog)), &thread) == KERN_SUCCESS) {
      thread_deallocate (thread);
    }
  }
  const unsigned diagnostic = MuyuConfig::get ("native-ufs-diagnostics", uint32_t(0), ufsOpts);
  gRootDiagnosticEnabled = diagnostic == 1;
  const bool started = startRoot (provider);
  if (gPowerJoin == 0) gPowerJoin = -1;
  if (!started) { reads.stop(); }
  return started;
}

static void publishLinkProperties (IOService *service)
{
  if (!service) return;
  service->setProperty ("MuyuUfsTxGear", gNegotiatedLink.txGear, 32);
  service->setProperty ("MuyuUfsRxGear", gNegotiatedLink.rxGear, 32);
  service->setProperty ("MuyuUfsTxLanes", gNegotiatedLink.txActiveLanes, 32);
  service->setProperty ("MuyuUfsRxLanes", gNegotiatedLink.rxActiveLanes, 32);
  service->setProperty ("MuyuUfsTxConnectedLanes", gNegotiatedLink.txConnectedLanes, 32);
  service->setProperty ("MuyuUfsRxConnectedLanes", gNegotiatedLink.rxConnectedLanes, 32);
  service->setProperty ("MuyuUfsPwrMode", gNegotiatedLink.pwrMode, 32);
  service->setProperty ("MuyuUfsHsSeries", gNegotiatedLink.hsSeries, 32);
  service->setProperty ("MuyuUfsTxTerm", gNegotiatedLink.txTerm, 32);
  service->setProperty ("MuyuUfsRxTerm", gNegotiatedLink.rxTerm, 32);
  service->setProperty ("MuyuUfsMaxLocalRxHsGear", gNegotiatedLink.localMaxRxHsGear, 32);
  service->setProperty ("MuyuUfsMaxPeerRxHsGear", gNegotiatedLink.peerMaxRxHsGear, 32);
  service->setProperty ("MuyuUfsWbSupported", gNegotiatedWb.supported);
  service->setProperty ("MuyuUfsWbEnabled", gNegotiatedWb.enabled);
  service->setProperty ("MuyuUfsWbFlushDuringHibernate", gNegotiatedWb.flushDuringHibernate);
  service->setProperty ("MuyuUfsWbBufferType", gNegotiatedWb.bufferType, 32);
  service->setProperty ("MuyuUfsWbAvailPct", gNegotiatedWb.availPct (), 32);
  service->setProperty ("MuyuUfsWbLifeTimeEst", gNegotiatedWb.lifeTimeEst, 32);
  service->setProperty ("MuyuUfsWbCurrentSize", gNegotiatedWb.currentBufSize, 32);
  service->setProperty ("MuyuUfsWbSharedAllocUnits", gNegotiatedWb.sharedAllocUnits, 32);
  service->setProperty ("MuyuUfsWbMaxAllocUnits", gNegotiatedWb.maxAllocUnits, 32);
  service->setProperty ("MuyuUfsCoherentDma", gCoherentDma);
  service->setProperty ("MuyuUfsZeroCopy", gZeroCopy);
  service->setProperty ("MuyuUfsSlots", static_cast<uint32_t> (native_ufs_slots), 32);
  service->setProperty ("MuyuUfsListMode", static_cast<uint32_t> (native_ufs_list_mode), 32);
  service->setProperty ("MuyuUfsBounceKiB", gBounceBytes >> 10, 32);
  service->setProperty ("MuyuUfsMaxIoKiB", gMaxIoBytes >> 10, 32);
  service->setProperty ("MuyuUfsDirect", gDirect);
  service->setProperty ("MuyuUfsWorkers", static_cast<uint32_t> (gReadWorkers), 32);
  if (gLinkSummary[0]) service->setProperty ("MuyuUfsLinkSummary", gLinkSummary);
}

// Boot the root image's windows as block devices. Soft-fails (logs, publishes nothing).
bool NativeUfs::startRoot (IOService *provider)
{
  const char *why = "";
  native_ufs_root_step = 1;
  if (!hostBringUp (&why)) {
    rootDiagnosticFailure (why);
    IOLog ("NativeUfs: root bring-up failed: %s\n", why);
    return false;
  }
  native_ufs_root_step = 2;
  if (gPerf) perfLinkLine ();
  RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
  if (!layout || !findRootLayout (layout, &why)) {
    rootDiagnosticFailure (layout ? why : "root layout allocation failed");
    IOLog ("NativeUfs: root layout failed: %s\n", why);
    if (layout) IOFree (layout, sizeof (RootLayout));
    return false;
  }
  native_ufs_root_step = 3;
  if (layout->manifestStatus != 0) {
    rootDiagnosticFailure ("root manifest rejected");
    IOLog ("NativeUfs: no valid root manifest in macos_root (status %u, magic %08x %08x)\n",
           layout->manifestStatus, layout->magic0, layout->magic1);
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  gAllowedData = layout->data;
  gAllowedLog = layout->nvram;
  gAllowedEsp = (gEspArg == 1 && layout->esp.valid ()) ? layout->esp : PartitionRange {};
  gEspWriteEnabled = false;
  gStoreGeometry = { layout->gptEntriesLba,
                     layout->gptHeaderCrc, layout->gptEntriesCrc, layout->gptEntryCount };
  __atomic_store_n (&gLayoutReady, true, __ATOMIC_RELEASE);
  gRootObjects = layout->objects;
  for (unsigned i = 0; i < layout->objects; ++i) gRootObject[i] = layout->object[i];
  gRootObjectBase = layout->rootFirst * 4096ULL;
  const char *names[4] = {};
  for (unsigned i = 0; i < layout->windows; ++i) names[i] = layout->window[i].name;
  if (!ufsBuildRootPlan (names, layout->windows, gPublicationPlan)) {
    rootDiagnosticFailure ("root windows require distinct OS and SystemOS");
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  if (!IOService::start (provider)) {
    rootDiagnosticFailure ("root IOService start failed");
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  publishLinkProperties (this);
  // Prepare all windows or publish none. Diagnostics never decide policy.
  gPending = 0;
  gPendingProvider = this;
  struct Operations {
    NativeUfs *owner;
    RootLayout *layout;
    bool prepare (unsigned index) {
      rootStage ("root window allocation/configuration");
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Prepare);
      gRootDiagnostic.publicationWindow = index;
      gRootDiagnostic.windowBytes = layout->window[index].size;
      NativeUfsBlock *device = OSTypeAlloc (NativeUfsBlock);
      gPendingDevice[index] = device;
      gPendingAttached[index] = false;
      gPendingUuid[index][0] = 0;
      uint64_t absolute = layout->rootFirst * 4096ULL + layout->window[index].offset;
      if (!device || !device->init (static_cast<OSDictionary *> (nullptr)) ||
          !device->configure (layout->window[index].name, absolute, layout->window[index].size)) return false;
      rootStage ("root window attachment");
      if (!device->attach (owner)) return false;
      gPendingAttached[index] = true;
      ++gPending;
      gRootDiagnostic.prepared = gPending;
      return true;
    }
    bool validate () {
      rootStage ("signed window identities");
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Identity);
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
      for (unsigned i = 0; i < gPending; ++i) {
        gRootDiagnostic.publicationWindow = i;
        if (!gPendingDevice[i]->signedVolumeUuid (gPendingUuid[i])) return false;
        for (unsigned j = 0; j < i; ++j) if (!strcmp (gPendingUuid[i], gPendingUuid[j])) return false;
      }
      return true;
#elif defined(NATIVE_UFS_UNVERIFIED_ROOT) && NATIVE_UFS_UNVERIFIED_ROOT
      // UniXNU-piano development build: the windows are published unverified, as k27's NativeVirtioBlock disks are in the VM.
      // The boot selectors identify the OS and SystemOS media; they do not verify the windows.
      IOLog ("NativeUfs: UNVERIFIED development root: %u windows published without owner policies\n", gPending);
      return true;
#else
      return false; // Root publication requires owner verification in every build.
#endif
    }
    bool schedule () {
      rootStage ("root publisher thread");
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Schedule);
      gRootDiagnostic.publicationWindow = 0xffffffff;
      thread_t thread = nullptr;
      owner->retain ();
      if (kernel_thread_start (publishThread, nullptr, &thread) != KERN_SUCCESS) {
        owner->release ();
        return false;
      }
      thread_deallocate (thread);
      return true;
    }
    void discard (unsigned index) { discardPendingWindow (index); }
  } operations = { this, layout };
  UfsRootPublicationResult result = ufsPrepareRootWindows (operations, layout->windows);
  IOFree (layout, sizeof (RootLayout));
  if (result.phase != UfsRootPhase::Complete) {
    gPending = 0;
    gRootDiagnostic.result = result.phase == UfsRootPhase::Identity ? kIOReturnNotPrivileged :
      result.phase == UfsRootPhase::Schedule ? kIOReturnNoResources : kIOReturnError;
    IOLog ("NativeUfs: root preparation failed phase=%u window=%u; nothing published\n",
           static_cast<unsigned> (result.phase), result.index);
    IOService::stop (provider);
    rootDiagnosticFailure (result.phase == UfsRootPhase::Schedule ? "root publisher thread creation failed" :
                          result.phase == UfsRootPhase::Identity ? "signed window identities rejected" :
                          "root window preparation failed");
    return false;
  }
  if (gPowerArg) joinPower ();   // UniXNU-piano: native-ufs-suspend=1, once the windows are prepared
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
  else if (gPhyProbeArg || gPhyColdArg) probeAndCaptureUfsPhyBoot ();
#endif
#if NATIVE_UFS_DATA_WRITES
  MuyuConfig::Options logOpts;
  logOpts.adtPath = "/arm-io/ufs";
  if (MuyuConfig::get ("piano-nvram-log", uint32_t(0), logOpts) == 1 &&
      gAllowedLog.first) {
    thread_t logThread = nullptr;
    if (kernel_thread_start (nvramLogThread, nullptr, &logThread) == KERN_SUCCESS) {
      thread_deallocate (logThread);
    }
  }
#endif
  return true;
}

void NativeUfs::systemWillShutdown (IOOptionBits specifier)
{
  if (gHost.ready && !gHost.poisoned && !hostAsyncPoisoned () && hostPowerClocksUp ()) {
    (void) hostSyncCache ();
  }
  IOService::systemWillShutdown (specifier);
}

void NativeUfs::stop (IOService *provider)
{
  hostCpuQosQuiesce ();
  if (gBusVoteLookupLock) {
    IOLockLock (gBusVoteLookupLock);
    if (gThermalBusSvc) { gThermalBusSvc->release (); gThermalBusSvc = nullptr; }
    if (gSymBusVote) { gSymBusVote->release (); gSymBusVote = nullptr; }
    if (gSymStorageBoost) { gSymStorageBoost->release (); gSymStorageBoost = nullptr; }
    IOLockUnlock (gBusVoteLookupLock);
  }
  hostAsyncDisarmTimeout ();
  hostAsyncWaitTimeoutQuiesced ();
  if (fPowerJoined) {
    PMstop ();
    fPowerJoined = false;
  }
  reads.stop();
  IOService::stop (provider);
}

void NativeUfs::free ()
{
  reads.destroy();
  IOService::free ();
}
