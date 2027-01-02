// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared by the two roles. Each kext has private state in its anonymous namespace.
// The DMA region of our own xHCI probe: physically contiguous, 64 KiB aligned, below 4 GiB when possible (then every high half is
// 0 and the 64-bit write order cannot matter), else below 2^36. The core reaches it without cache coherence (a bypass bank): the
// CPU uses a second, write-combined (Normal non-cacheable) mapping only, after the cacheable alias is cleaned out of the caches
// (PianoDwc3's and PianoWifi's pattern). Kept for the life of the kernel once the controller has seen it.
struct Dma {
  IOBufferMemoryDescriptor *buffer;
  IOMemoryMap *map;
  uint8_t *va;
  uint64_t bus;
  uint32_t bytes;
  bool below4g;
};
Dma gDma;
smmudram::Map gDram;   // what PianoDwc3's stage-1 table for stream 0x40 maps (DramStage1.h): the memory XNU manages

void cleanToPoc(const void *start, size_t length)
{
  uint64_t ctr = 0;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15);
  for (uintptr_t a = uintptr_t(start) & ~(line - 1); a < uintptr_t(start) + length; a += line) {
    __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
  }
  dsb();
}

bool dmaAlloc(uint32_t bytes)
{
  if (gDma.va) return gDma.bytes >= bytes && (gArgs.smmu != 2 || gDram.covers(gDma.bus, gDma.bytes));
  const uint64_t masks[2] = {0x00000000ffff0000ull, 0x0000000fffff0000ull};
  for (unsigned i = 0; i < 2 && !gDma.va; ++i) {
    IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, masks[i]);
    if (!b) continue;
    if (b->prepare() != kIOReturnSuccess) {
      b->release();
      continue;
    }
    IOByteCount contiguous = 0;
    const uint64_t pa = b->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    uint8_t *cached = static_cast<uint8_t *>(b->getBytesNoCopy());
    if (!pa || (pa & (kRegionAlign - 1)) || contiguous < bytes || !cached || (gArgs.smmu == 2 && !gDram.covers(pa, bytes))) {
      b->complete();
      b->release();
      continue;
    }
    bzero(cached, bytes);
    if (standalone::useCoherentDma(gArgs.smmu)) {
      dsb();
      gDma = {b, nullptr, cached, pa, bytes, i == 0};
      continue;
    }
    cleanToPoc(cached, bytes);
    IOMemoryMap *m = b->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
    if (!m) {
      b->complete();
      b->release();
      continue;
    }
    gDma = {b, m, reinterpret_cast<uint8_t *>(m->getVirtualAddress()), pa, bytes, i == 0};
  }
  return gDma.va != nullptr;
}

// XhciHost.h's Hal: MMIO through the on-demand pages (load/store), the DMA region through its write-combined mapping.
struct KernelHal {
  uint32_t rd(uint64_t pa) { return load(pa); }
  void wr(uint64_t pa, uint32_t v) { store(pa, v); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  // The USB30 GDSC and the four branch clocks of the core and its glue, re-read now (the QSCRATCH store gate, K:7dffd78b342d).
  bool glueClocked()
  {
    using namespace pianohw;
    return gdscOn(load(kGcc + kGccUsb30Gdsc)) && branchOn(load(kGcc + kGccUsb30Master)) && branchOn(load(kGcc + kGccUsb30Sleep)) &&
           branchOn(load(kGcc + kGccCfgNocUsb3Axi)) && branchOn(load(kGcc + kGccAggreUsb3Axi));
  }
  uint32_t memRd(uint32_t off) { return off + 4 <= gDma.bytes ? rd32(uintptr_t(gDma.va) + off) : 0; }
  void memWr(uint32_t off, uint32_t v)
  {
    if (off + 4 <= gDma.bytes) wr32(uintptr_t(gDma.va) + off, v);
  }
  void memBarrier() { dsb(); }
  uint64_t dmaBus() const { return gDma.bus; }
};
KernelHal gHal;

// In device mode only PianoDwc3 prepares SID 0x40. A borrowing host never
// calls smmuSetup and uses the same pinned WB mapping for the entire loan.
Region gSmmu;
IOBufferMemoryDescriptor *gIdentityTable;
uint64_t gIdentityPa;
pianousbhost::IdentityPlan gIdentity;
pianousbhost::IdentityTxn gIdentityTx;
bool gIdentityReady;
uint32_t smmuRd(uint32_t off) { return rd32(gSmmu.va + off); }
void smmuWr(uint32_t off, uint32_t v)
{
  wr32(gSmmu.va + off, v);
  dsb();
}
bool smmuSetup(uint32_t mode)
{
  using namespace pianohw;
  if (!mapRegion(gSmmu, kSmmu, kSmmuBytes)) {
    note("smmu: the apps SMMU does not map: stream %#x left alone", kUsbStream);
    return false;
  }
  if (mode == 1) {
    Sm8750AppsSmmuGuard guard(0x55484231u);
    if (!guard.held) return false;
    const uint64_t deadline = nowMs() + 100;
    const auto expired = [deadline] { return nowMs() >= deadline; };
    const pianousb::SmmuPlan p = pianousb::planSmmuStream(kUsbStream, kSmmuBytes, smmuRd);
    const char *failure = pianousb::applySmmuStream(p, kUsbStream, smmuRd, smmuWr, expired);
    note("smmu: stream %#x: %s (groups %u banks %u; slot %u bank %u%s; smr %08x s2cr %08x)", kUsbStream,
         failure ? failure : p.keep ? "kept: it already bypasses" : "through a bypass bank (non-coherent: our rings are non-cacheable)",
         p.groups, p.banks, p.slot, p.bank, p.reuse ? ", the existing entry" : "", p.slot < 128 ? smmuRd(0x800 + 4 * p.slot) : 0,
         p.slot < 128 ? smmuRd(0xc00 + 4 * p.slot) : 0);
    return failure == nullptr;
  }
  if (mode != 2) return false;
  if (gIdentityReady) return true;
  if (gIdentityTx.held) {
    note("smmu: prior unwind held DMA/table; stream %#x left alone", kUsbStream);
    return false;
  }
  if (!gHal.glueClocked()) {
    note("smmu: core/glue not clocked: stream %#x left alone", kUsbStream);
    return false;
  }
  const char *haltErr = nullptr;
  if (!standalone::quiesceDwc3ForSmmu(
          [](uint64_t pa) { return load(pa); },
          [](uint64_t pa, uint32_t v) { store(pa, v); },
          [](uint32_t us) { IODelay(us); }, &haltErr)) {
    note("smmu: %s; no SMMU writes", haltErr ? haltErr : "controller halt failed");
    return false;
  }
  smmudram::collectXnu(gDram);
  const unsigned pages = smmudram::buildTables(gDram, nullptr, 0, ~0u);
  if (!pages) {
    note("smmu: no stage-1 tables for memory map (%u runs, overflow %u)", gDram.count, gDram.overflow);
    return false;
  }
  const uint32_t bytes = pages * 4096;
  IOBufferMemoryDescriptor *tbl = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, 0x0000000ffffff000ull);
  if (!tbl || tbl->prepare() != kIOReturnSuccess) {
    if (tbl) tbl->release();
    note("smmu: stage-1 table allocation failed (%u pages)", pages);
    return false;
  }
  IOByteCount contiguous = 0;
  const uint64_t pa = tbl->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
  auto *table = static_cast<uint64_t *>(tbl->getBytesNoCopy());
  if (!table || contiguous < bytes || (pa & 4095) || smmudram::buildTables(gDram, table, pa, pages) != pages) {
    tbl->complete();
    tbl->release();
    note("smmu: stage-1 table build failed (pa %#llx contiguous %llu/%u)", (unsigned long long)pa, (unsigned long long)contiguous, bytes);
    return false;
  }
  cleanToPoc(table, bytes);
  bool lockTimedOut = false, verified = false, safe = false;
  const char *failure = nullptr;
  uint64_t elapsedMs = 0;
  uint32_t fsr = 0;
  {
    Sm8750AppsSmmuGuard guard(0x55484231u);
    if (!guard.held) {
      lockTimedOut = true;
    } else {
      gIdentity = planSmmuIdentity(kUsbStream, kSmmuBytes, smmuRd);
      if (!gIdentity.error) {
        const uint64_t startMs = nowMs(), deadline = startMs + 100;
        failure = applySmmuIdentity(gIdentity, kUsbStream, pa, smmuRd, smmuWr,
                                    [deadline] { return nowMs() >= deadline; }, gIdentityTx,
                                    [](uint32_t, uint32_t, uint32_t, uint32_t) {});
        elapsedMs = nowMs() - startMs;
        if (failure) {
          const uint64_t uEnd = nowMs() + 100;
          safe = unwindSmmuIdentity(gIdentity, smmuRd, smmuWr, [uEnd] { return nowMs() >= uEnd; }, gIdentityTx);
        } else {
          fsr = smmuRd(gIdentity.cb() + kCbFsr);
          uint64_t stamp = 0;
          verified = verifySmmuIdentity(gIdentity, pa, smmuRd, [](uint32_t, uint32_t, uint32_t, uint32_t) {}) &&
                     smmuRd(0x800 + 4 * gIdentity.slot) == (0x80000000u | kUsbStream) &&
                     (smmuRd(0xc00 + 4 * gIdentity.slot) & kS2crFields) == gIdentity.bank &&
                     !identityOwners(gIdentity, smmuRd, stamp) && !(fsr & kFsrFaults);
          if (!verified) {
            const uint64_t uEnd = nowMs() + 100;
            safe = unwindSmmuIdentity(gIdentity, smmuRd, smmuWr, [uEnd] { return nowMs() >= uEnd; }, gIdentityTx);
          }
        }
      }
    }
  }
  auto releaseTableIfUnpinned = [&]() {
    if (gIdentityTx.held) {
      gIdentityTable = tbl;
      gIdentityPa = pa;
    } else {
      tbl->complete();
      tbl->release();
    }
  };
  if (lockTimedOut) {
    releaseTableIfUnpinned();
    note("smmu: apps SMMU lock timeout for stream %#x", kUsbStream);
    return false;
  }
  note("smmu: stream %#x idr %08x/%08x/%08x scr0 %08x slot %u bank %u ASID %u old %08x/%08x", kUsbStream, gIdentity.idr0,
       gIdentity.idr1, gIdentity.idr2, gIdentity.scr0, gIdentity.slot, gIdentity.bank, gIdentity.asid, gIdentity.smr,
       gIdentity.s2cr);
  if (gIdentity.error) {
    releaseTableIfUnpinned();
    note("smmu: plan failed: %s", gIdentity.error);
    return false;
  }
  if (failure) {
    releaseTableIfUnpinned();
    note("smmu: apply failed: %s (unwind %u, DMA pinned %u)", failure, safe, gIdentityTx.held);
    return false;
  }
  if (!verified) {
    releaseTableIfUnpinned();
    note("smmu: post-commit validation failed (unwind %u, fsr %08x)", safe, fsr);
    return false;
  }
  gIdentityTable = tbl;   // retained for boot lifetime once committed to SMMU
  gIdentityPa = pa;
  gIdentityReady = true;
  note("smmu: stream %#x READY WB S1 table %#llx pages %u mapped-mib %llu runs %u slot %u bank %u ASID %u sync-ms %llu fsr %08x",
       kUsbStream, (unsigned long long)gIdentityPa, pages, (unsigned long long)(gDram.bytes() >> 20), gDram.count, gIdentity.slot,
       gIdentity.bank, gIdentity.asid, (unsigned long long)elapsedMs, fsr);
  return true;
}
