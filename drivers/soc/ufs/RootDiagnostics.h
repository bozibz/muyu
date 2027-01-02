// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro @ 2438556c77c90c22c7b76e57eb8b40c44b35f1af, package/NativeUfs/RootDiagnostics.h
// leozhang, 2026-11-18: video: dispose output surface references without stopping the task client
// Passive snapshot formatter; caller supplies integer types and snprintf.
// No hardware access or decision about trust, transport or publication here.
// Concurrent 31-slot command paths write cache-line-isolated UfsSlotDiagnostic records and publish
// atomically into UfsRootDiagnostics on errors/failures; native_ufs_progress_text() reads fields
// with relaxed atomics so there are zero data races under IRQ or multi-slot concurrency.
#pragma once

struct alignas (64) UfsSlotDiagnostic {
  uint64_t lba = 0;
  uint32_t type = 0, opcode = 0, lun = 0, ocs = 0xff, scsi = 0xffff;
  uint32_t response = 0, result = 0, protocol = 0, residual = 0, sense = 0;
  uint32_t polls = 0, dbSeen = 0, isSeen = 0;
};

struct UfsRootDiagnostics {
  const char *stage = "not started";
  uint64_t dma = 0, list = 0, lba = 0, first = 0, last = 0;
  uint64_t windowBytes = 0, policyCount = 0, reads = 0, failures = 0;
  uint32_t cap = 0, version = 0, hcs = 0, hce = 0, doorbell = 0, interrupt = 0;
  uint32_t smr = 0, s2cr = 0, cbar = 0, sctlr = 0;
  uint32_t type = 0, opcode = 0, lun = 0, command = 0, ocs = 0xff, scsi = 0xffff;
  uint32_t response = 0, result = 0, power = 0, manifest = 0xffffffff;
  uint32_t magic0 = 0, magic1 = 0, windows = 0, prepared = 0, published = 0;
  uint32_t verify = 0xffffffff;
  uint32_t protocol = 0, residual = 0, sense = 0;
  uint64_t far = 0, contiguous = 0;
  uint32_t runStop = 0, ahit = 0, polls = 0, dbSeen = 0, isSeen = 0, isBefore = 0;
  uint32_t gfsrBefore = 0, gfsr = 0, gsyn = 0, fsrBefore = 0, fsr = 0, fsyn = 0;
  uint32_t smmuId2 = 0, cba2r = 0, uic[5] = {};
  uint32_t smmuId1 = 0, smmuSlot = 0xffffffff;
  uint32_t publicationPhase = 0, publicationWindow = 0xffffffff;
  uint64_t waitTicks = 0, elapsedTicks = 0;
  uint32_t counterHz = 0, counterControl = 0, dmaOcs = 0xff, dmaResponse = 0;
  uint32_t ie = 0, iacrBefore = 0, iacr = 0, memcfg = 0, tlbStatus = 0xffffffff;
  uint32_t txBefore = 0xffffffff, txAfter = 0xffffffff, linkCommand = 0;
  uint32_t linkResult = 0xffffffff, linkStatus = 0, linkAhit = 0;
};

template <typename T>
static inline T ufsDiagLoad (const T &field)
{
  return __atomic_load_n (&field, __ATOMIC_RELAXED);
}

template <typename T>
static inline void ufsDiagStore (T &field, T value)
{
  __atomic_store_n (&field, value, __ATOMIC_RELAXED);
}

static inline uint32_t ufsDiagInc (uint32_t &field)
{
  return __atomic_fetch_add (&field, 1U, __ATOMIC_RELAXED) + 1U;
}

static inline void ufsDiagPublishSlot (UfsRootDiagnostics &dst, const UfsSlotDiagnostic &src)
{
  ufsDiagStore (dst.lba, src.lba);
  ufsDiagStore (dst.type, src.type);
  ufsDiagStore (dst.opcode, src.opcode);
  ufsDiagStore (dst.lun, src.lun);
  ufsDiagStore (dst.ocs, src.ocs);
  ufsDiagStore (dst.scsi, src.scsi);
  ufsDiagStore (dst.response, src.response);
  ufsDiagStore (dst.result, src.result);
  ufsDiagStore (dst.protocol, src.protocol);
  ufsDiagStore (dst.residual, src.residual);
  ufsDiagStore (dst.sense, src.sense);
  ufsDiagStore (dst.polls, src.polls);
  ufsDiagStore (dst.dbSeen, src.dbSeen);
  ufsDiagStore (dst.isSeen, src.isSeen);
}

static inline void ufsDiagSnapshot (UfsRootDiagnostics &dst, const UfsRootDiagnostics &src)
{
  dst.stage = ufsDiagLoad (src.stage);
  dst.dma = ufsDiagLoad (src.dma);
  dst.list = ufsDiagLoad (src.list);
  dst.lba = ufsDiagLoad (src.lba);
  dst.first = ufsDiagLoad (src.first);
  dst.last = ufsDiagLoad (src.last);
  dst.windowBytes = ufsDiagLoad (src.windowBytes);
  dst.policyCount = ufsDiagLoad (src.policyCount);
  dst.reads = ufsDiagLoad (src.reads);
  dst.failures = ufsDiagLoad (src.failures);
  dst.cap = ufsDiagLoad (src.cap);
  dst.version = ufsDiagLoad (src.version);
  dst.hcs = ufsDiagLoad (src.hcs);
  dst.hce = ufsDiagLoad (src.hce);
  dst.doorbell = ufsDiagLoad (src.doorbell);
  dst.interrupt = ufsDiagLoad (src.interrupt);
  dst.smr = ufsDiagLoad (src.smr);
  dst.s2cr = ufsDiagLoad (src.s2cr);
  dst.cbar = ufsDiagLoad (src.cbar);
  dst.sctlr = ufsDiagLoad (src.sctlr);
  dst.type = ufsDiagLoad (src.type);
  dst.opcode = ufsDiagLoad (src.opcode);
  dst.lun = ufsDiagLoad (src.lun);
  dst.command = ufsDiagLoad (src.command);
  dst.ocs = ufsDiagLoad (src.ocs);
  dst.scsi = ufsDiagLoad (src.scsi);
  dst.response = ufsDiagLoad (src.response);
  dst.result = ufsDiagLoad (src.result);
  dst.power = ufsDiagLoad (src.power);
  dst.manifest = ufsDiagLoad (src.manifest);
  dst.magic0 = ufsDiagLoad (src.magic0);
  dst.magic1 = ufsDiagLoad (src.magic1);
  dst.windows = ufsDiagLoad (src.windows);
  dst.prepared = ufsDiagLoad (src.prepared);
  dst.published = ufsDiagLoad (src.published);
  dst.verify = ufsDiagLoad (src.verify);
  dst.protocol = ufsDiagLoad (src.protocol);
  dst.residual = ufsDiagLoad (src.residual);
  dst.sense = ufsDiagLoad (src.sense);
  dst.far = ufsDiagLoad (src.far);
  dst.contiguous = ufsDiagLoad (src.contiguous);
  dst.runStop = ufsDiagLoad (src.runStop);
  dst.ahit = ufsDiagLoad (src.ahit);
  dst.polls = ufsDiagLoad (src.polls);
  dst.dbSeen = ufsDiagLoad (src.dbSeen);
  dst.isSeen = ufsDiagLoad (src.isSeen);
  dst.isBefore = ufsDiagLoad (src.isBefore);
  dst.gfsrBefore = ufsDiagLoad (src.gfsrBefore);
  dst.gfsr = ufsDiagLoad (src.gfsr);
  dst.gsyn = ufsDiagLoad (src.gsyn);
  dst.fsrBefore = ufsDiagLoad (src.fsrBefore);
  dst.fsr = ufsDiagLoad (src.fsr);
  dst.fsyn = ufsDiagLoad (src.fsyn);
  dst.smmuId2 = ufsDiagLoad (src.smmuId2);
  dst.cba2r = ufsDiagLoad (src.cba2r);
  for (unsigned i = 0; i < 5; ++i) dst.uic[i] = ufsDiagLoad (src.uic[i]);
  dst.smmuId1 = ufsDiagLoad (src.smmuId1);
  dst.smmuSlot = ufsDiagLoad (src.smmuSlot);
  dst.publicationPhase = ufsDiagLoad (src.publicationPhase);
  dst.publicationWindow = ufsDiagLoad (src.publicationWindow);
  dst.waitTicks = ufsDiagLoad (src.waitTicks);
  dst.elapsedTicks = ufsDiagLoad (src.elapsedTicks);
  dst.counterHz = ufsDiagLoad (src.counterHz);
  dst.counterControl = ufsDiagLoad (src.counterControl);
  dst.dmaOcs = ufsDiagLoad (src.dmaOcs);
  dst.dmaResponse = ufsDiagLoad (src.dmaResponse);
  dst.ie = ufsDiagLoad (src.ie);
  dst.iacrBefore = ufsDiagLoad (src.iacrBefore);
  dst.iacr = ufsDiagLoad (src.iacr);
  dst.memcfg = ufsDiagLoad (src.memcfg);
  dst.tlbStatus = ufsDiagLoad (src.tlbStatus);
  dst.txBefore = ufsDiagLoad (src.txBefore);
  dst.txAfter = ufsDiagLoad (src.txAfter);
  dst.linkCommand = ufsDiagLoad (src.linkCommand);
  dst.linkResult = ufsDiagLoad (src.linkResult);
  dst.linkStatus = ufsDiagLoad (src.linkStatus);
  dst.linkAhit = ufsDiagLoad (src.linkAhit);
}

static inline int formatUfsRootDiagnostics(char *buffer, size_t capacity,
                                          const UfsRootDiagnostics &d, const char *reason,
                                          const char *title = "UFS ROOT FAILURE")
{
  return snprintf(buffer, capacity,
    "%s: %s\nstage=%s result=%08x\n"
    "HC cap=%08x ver=%08x hcs=%08x hce=%08x db=%08x is=%08x\n"
    "DMA=%llx UTRL=%llx SMMU smr=%08x s2cr=%08x cbar=%08x sctlr=%08x\n"
    "CMD n=%u type=%02x op=%02x lun=%02x ocs=%02x rsp=%08x scsi=%04x power=%02x\n"
    "PROTOCOL reject=%u residual=%u sense=%06x SMMU slot=%u id1=%x\n"
    "QUEUE rsr=%x ahit=%x polls=%u dbSeen=%x isSeen=%x isBefore=%x contiguous=%llx\n"
    "WAIT ticks=%llx/%llx hz=%x cntkctl=%x DMA ocs=%x rsp=%08x\n"
    "PATH ie=%x iacr=%x->%x memcfg=%x tlb=%x\n"
    "LINK tx=%x->%x cmd=%x rc=%x is=%x ahitBefore=%x\n"
    "FAULT global=%x->%x syn=%x cb=%x->%x syn=%x far=%llx id2=%x cba2r=%x\n"
    "UIC pa=%08x dl=%08x net=%08x tr=%08x dme=%08x\n"
    "GPT/read lba=%llx partition=%llx..%llx magic=%08x %08x manifest=%u\n"
    "WINDOWS found=%u prepared=%u published=%u bytes=%llx policies=%llu verify=%08x\n"
    "IO reads=%llu failures=%llu pubPhase=%u window=%u\n",
    title, reason, d.stage ? d.stage : "?", d.result, d.cap, d.version, d.hcs, d.hce, d.doorbell, d.interrupt,
    (unsigned long long)d.dma, (unsigned long long)d.list, d.smr, d.s2cr, d.cbar, d.sctlr,
    d.command, d.type, d.opcode, d.lun, d.ocs, d.response, d.scsi, d.power,
    d.protocol, d.residual, d.sense, d.smmuSlot, d.smmuId1,
    d.runStop, d.ahit, d.polls, d.dbSeen, d.isSeen, d.isBefore, (unsigned long long)d.contiguous,
    (unsigned long long)d.elapsedTicks, (unsigned long long)d.waitTicks,
    d.counterHz, d.counterControl, d.dmaOcs, d.dmaResponse,
    d.ie, d.iacrBefore, d.iacr, d.memcfg, d.tlbStatus,
    d.txBefore, d.txAfter, d.linkCommand, d.linkResult, d.linkStatus, d.linkAhit,
    d.gfsrBefore, d.gfsr, d.gsyn, d.fsrBefore, d.fsr, d.fsyn, (unsigned long long)d.far,
    d.smmuId2, d.cba2r, d.uic[0], d.uic[1], d.uic[2], d.uic[3], d.uic[4],
    (unsigned long long)d.lba, (unsigned long long)d.first, (unsigned long long)d.last,
    d.magic0, d.magic1, d.manifest, d.windows, d.prepared, d.published,
    (unsigned long long)d.windowBytes, (unsigned long long)d.policyCount, d.verify,
    (unsigned long long)d.reads, (unsigned long long)d.failures, d.publicationPhase, d.publicationWindow);
}
