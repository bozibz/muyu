// SPDX-License-Identifier: BSD-2-Clause-Patent
// MuyuCdsp.cpp: Clean-room XNU IOService driver for SM8635 ("muyu") CDSP/NPU.
//
// Guardrails:
//   - Opt-in `muyu-cdsp` boot-arg defaults to 0: default boots publish
//     `muyu-cdsp-state="disabled"` and exit start() with ZERO MMIO/SCM/RPMh/
//     SMMU/UFS touches.
//   - Bring-up runs on a dedicated non-blocking worker thread (`muyu-cdsp`).
//   - Delayed-boot VPU readiness gate waits for PianoVideo READY (unless
//     `muyu-cdsp-skip-vpu-gate=1`) and fails closed on timeout/error/loss.
//   - Shared `cx.lvl` and `mxc.lvl` are NEVER zeroed or touched during
//     handover, teardown, error rollback, or perf votes.
//   - All yielding SCM calls are serialized under `Sm8750ScmLock` (`'CDSP'`),
//     and all APPS SMMU programming is serialized under `Sm8750AppsSmmuGuard`.
//   - Secure `compute_cb9` (SID 0x0c09, VMID 0x0a) is NEVER touched.
#include "MuyuCdsp.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>

extern "C" {
boolean_t pmap_valid_address(uint64_t addr);
void thread_set_thread_name(thread_t thread, const char *name);

struct piano_rpmh_cmd {
    uint32_t addr;
    uint32_t data;
    uint32_t wait;
};
int piano_rpmh_write_batch(uint32_t state, const struct piano_rpmh_cmd *cmds, uint32_t count);

int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);

#include "FatVolume.h"
#include "MuyuAdspHw.h"
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomRpmh.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "SensorsPack.h"
#include "Sm8750Scm.h"
}

#include "MuyuAdspGlink.h"
#include "MuyuCdspBackpressure.h"
#define SM8750_SCM_LOCK_KERNEL
#include <Sm8750ScmLock.h>
#include <Sm8750SmmuLock.h>

#define super IOService
OSDefineMetaClassAndStructors(MuyuCdsp, IOService)

namespace {

constexpr uint32_t kEvSmp2p  = 1u << 0;
constexpr uint32_t kEvGlink  = 1u << 1;
constexpr uint32_t kEvSend   = 1u << 2;
constexpr uint32_t kEvStop   = 1u << 3;

constexpr uint32_t kGlinkIntentSize  = 512u;
constexpr uint32_t kGlinkIntentCount = 16u; /* leaves 8 slots free for dynamic intents (max 24) */
constexpr uint32_t kCtrlBufBytes = 128u * 1024u;
// A pending listener next2 must not block the call which generates its reply.
constexpr uint32_t kCtrlStorageBytes = 2u * kCtrlBufBytes;
constexpr uint32_t kMaxL2TablesPerCb = 4u;
constexpr uint32_t kMaxL3TablesPerCb = 64u;
constexpr uint32_t kSmmuGranule      = 4096u;
constexpr uint32_t kSmmuSyncPolls    = 100000u;

// ARM SMMUv2 register offsets (matching VideoSmmu.h / SmmuStream.h)
constexpr uint32_t kSmmuScr0        = 0x000u;
constexpr uint32_t kSmmuIdr0        = 0x020u;
constexpr uint32_t kSmmuIdr1        = 0x024u;
constexpr uint32_t kSmmuIdr2        = 0x028u;
constexpr uint32_t kSmmuGfsr        = 0x048u;
constexpr uint32_t kSmmuGfsynr0     = 0x050u;
constexpr uint32_t kSmmuGfsynr1     = 0x054u;
constexpr uint32_t kSmmuTlbiAllNsnh = 0x068u;
constexpr uint32_t kSmmuTlbGsync    = 0x070u;
constexpr uint32_t kSmmuTlbGstatus  = 0x074u;
constexpr uint32_t kSmmuSmrBase     = 0x800u;
constexpr uint32_t kSmmuS2crBase    = 0xC00u;
constexpr uint32_t kSmmuCbarBase    = 0x1000u;
constexpr uint32_t kSmmuCba2rBase   = 0x1800u;

// Context bank offsets
constexpr uint32_t kCbSctlr   = 0x000u;
constexpr uint32_t kCbActlr   = 0x004u;
constexpr uint32_t kCbTcr2    = 0x010u;
constexpr uint32_t kCbTtbr0Lo = 0x020u;
constexpr uint32_t kCbTtbr0Hi = 0x024u;
constexpr uint32_t kCbTtbr1Lo = 0x028u;
constexpr uint32_t kCbTtbr1Hi = 0x02Cu;
constexpr uint32_t kCbTcr     = 0x030u;
constexpr uint32_t kCbMair0   = 0x038u;
constexpr uint32_t kCbMair1   = 0x03Cu;
constexpr uint32_t kCbFsr     = 0x058u;
constexpr uint32_t kCbFarLo   = 0x060u;
constexpr uint32_t kCbFarHi   = 0x064u;
constexpr uint32_t kCbFsynr0  = 0x068u;
constexpr uint32_t kCbTlbiAll = 0x618u;
constexpr uint32_t kCbTlbSync = 0x7F0u;
constexpr uint32_t kCbTlbStat = 0x7F4u;

// RPMh TCS states matching XNU piano_rpmh_write_batch / MuyuThermalGuard.h
constexpr uint32_t kRpmhStateActive = 0u;
constexpr uint32_t kRpmhStateWake   = 1u;
constexpr uint32_t kRpmhStateSleep  = 2u;

// Stage-1 SCTLR: M | TRE | AFE | CFRE | HUPCF | ASIDPNE (matches DT stall-disable + HUPCF + VideoSmmu.h)
constexpr uint32_t kCbSctlrStage1 = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 8) | (1u << 12);
constexpr uint32_t kCbCbarStage1  = (1u << 16) | (0xFu << 12) | (3u << 8);
constexpr uint32_t kCbTcr32       = 32u | (1u << 23); // T0SZ=32, TG0=4K, EPD1=1
// MAIR0: attr0 = 0xFF (WB-RWA, coherent), attr1 = 0x44 (Normal-NC, non-coherent)
constexpr uint32_t kCbMair0Val    = 0x000044FFu;

static IOPMPowerState gCdspPowerStates[2] = {
    { 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 1, kIOPMPowerOn, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};

SM8750_SCM_KERNEL_LOCK(gCdspScmShared, MUYU_CDSP_SCM_LOCK_TAG, "MuyuCdsp");

void cdspLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void cdspLog(const char *fmt, ...)
{
    char buf[224];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    IOLog("MuyuCdsp: %s\n", buf);
}

uint32_t bootArgU32(const char *name, uint32_t def)
{
    uint32_t val = def;
    if (!PE_parse_boot_argn(name, &val, sizeof(val))) {
        return def;
    }
    return val;
}

uint64_t nowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

uint64_t nowUs(void *)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

void sleepUs(void *, uint32_t us)
{
    if (us >= 1000u) IOSleep(us / 1000u);
    else IODelay(us);
}

void cleanToPoc(const void *start, size_t length)
{
    if (!start || length == 0u) return;
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4u) << ((ctr >> 16) & 15u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1u); a < end; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

struct MmioWindow {
    IOMemoryMap      *map = nullptr;
    volatile uint8_t *va  = nullptr;
};

bool mapMmio(MmioWindow &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache)
{
    if (w.va) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(base, size);
    if (!mem) return false;
    w.map = mem->map(kIOMapAnywhere | cache);
    mem->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}

void unmapMmio(MmioWindow &w)
{
    if (w.map) w.map->release();
    w.map = nullptr;
    w.va  = nullptr;
}

inline uint32_t mmioRd32(const MmioWindow &w, uint64_t off)
{
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(w.va + off) : "memory");
    return v;
}

inline void mmioWr32(const MmioWindow &w, uint64_t off, uint32_t v)
{
    __asm__ volatile("str %w0, [%1]" :: "r"(v), "r"(w.va + off) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

void copyOutWc(volatile uint8_t *to, const uint8_t *from, uint64_t n)
{
    while (n && (reinterpret_cast<uintptr_t>(to) & 7u)) {
        *to++ = *from++;
        --n;
    }
    for (; n >= 8u; n -= 8u, to += 8, from += 8) {
        uint64_t v = 0;
        memcpy(&v, from, 8);
        *reinterpret_cast<volatile uint64_t *>(to) = v;
    }
    while (n--) *to++ = *from++;
}

void zeroOutWc(volatile uint8_t *to, uint64_t n)
{
    while (n && (reinterpret_cast<uintptr_t>(to) & 7u)) {
        *to++ = 0;
        --n;
    }
    for (; n >= 8u; n -= 8u, to += 8) {
        *reinterpret_cast<volatile uint64_t *>(to) = 0;
    }
    while (n--) *to++ = 0;
}

void wr32Le(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void wr64Le(uint8_t *p, uint64_t v)
{
    wr32Le(p, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    wr32Le(p + 4, static_cast<uint32_t>(v >> 32));
}

// ---- UFS FAT partition + SSCPACK1 / QcomMdt firmware loader ----

struct UfsFatPartition {
    uint32_t lun;
    uint64_t first;
    uint64_t cached;
    uint8_t  block[4096];
};

int ufsPartRead(void *ctx, uint64_t offset, void *to, size_t length)
{
    auto *p = static_cast<UfsFatPartition *>(ctx);
    auto *out = static_cast<uint8_t *>(to);
    while (length > 0u) {
        const uint64_t lba = offset / 4096u;
        const size_t within = static_cast<size_t>(offset % 4096u);
        if (within == 0u && length >= 4096u) {
            const uint32_t n = (length / 4096u > 256u) ? 256u : static_cast<uint32_t>(length / 4096u);
            if (!native_ufs_part_read(p->lun, p->first + lba, n, out)) return -1;
            const size_t bytes = static_cast<size_t>(n) * 4096u;
            out += bytes;
            offset += bytes;
            length -= bytes;
            continue;
        }
        if (p->cached != lba) {
            p->cached = UINT64_MAX;
            if (!native_ufs_part_read(p->lun, p->first + lba, 1u, p->block)) return -1;
            p->cached = lba;
        }
        const size_t take = (4096u - within < length) ? (4096u - within) : length;
        memcpy(out, p->block + within, take);
        out += take;
        offset += take;
        length -= take;
    }
    return 0;
}

struct CdspFwSource {
    UfsFatPartition *part    = nullptr;
    FatVolume       *vol     = nullptr;
    bool             isPack  = false;
    FatFile          packFat = {};
    uint8_t         *packTbl = nullptr;
    uint32_t         packTblBytes = 0;
    SspPack          pack    = {};
    char             dirPrefix[MUYU_CDSP_FW_PATH_MAX] = {};
};

void closeFwSource(CdspFwSource *src)
{
    if (!src) return;
    if (src->packTbl) {
        IOFreeData(src->packTbl, src->packTblBytes);
        src->packTbl = nullptr;
        src->packTblBytes = 0;
    }
    if (src->vol) {
        IOFreeType(src->vol, FatVolume);
        src->vol = nullptr;
    }
    if (src->part) {
        IOFreeType(src->part, UfsFatPartition);
        src->part = nullptr;
    }
    src->isPack = false;
}

bool tryOpenPack(CdspFwSource *src, const char *packPath)
{
    FatFile pf{};
    if (fat_open(src->vol, packPath, &pf) != FatOk || pf.directory || pf.size < SSP_HEADER) {
        return false;
    }
    uint8_t hdrBytes[SSP_HEADER];
    if (fat_read(src->vol, &pf, 0u, hdrBytes, SSP_HEADER) != FatOk) return false;
    SspHeader hdr{};
    if (ssp_header(hdrBytes, SSP_HEADER, &hdr) != 0 || hdr.total > pf.size) return false;
    const uint32_t tblBytes = ssp_table_bytes(&hdr);
    if (tblBytes == 0u || tblBytes > (2u * 1024u * 1024u)) return false;

    uint8_t *tbl = static_cast<uint8_t *>(IOMallocData(tblBytes));
    if (!tbl) return false;
    if (fat_read(src->vol, &pf, SSP_HEADER, tbl, tblBytes) != FatOk ||
        ssp_open(&src->pack, &hdr, tbl) != 0) {
        IOFreeData(tbl, tblBytes);
        return false;
    }
    src->packFat = pf;
    src->packTbl = tbl;
    src->packTblBytes = tblBytes;
    src->isPack = true;
    return true;
}

int openFwSource(CdspFwSource *src, const char *fwPath)
{
    if (!src || !fwPath) return MUYU_CDSP_ERR_INVAL;
    memset(src, 0, sizeof(*src));
    src->part = IOMallocType(UfsFatPartition);
    src->vol  = IOMallocType(FatVolume);
    if (!src->part || !src->vol) {
        closeFwSource(src);
        return MUYU_CDSP_ERR_NOMEM;
    }

    const bool useModem = muyu_cdsp_str_starts_with(fwPath, "modem:");
    const char *candidates[3] = { nullptr, nullptr, nullptr };
    unsigned nCand = 0;
    if (useModem) {
        candidates[nCand++] = "modem_a";
        candidates[nCand++] = "modem_b";
        strlcpy(src->dirPrefix, "image", sizeof(src->dirPrefix));
    } else {
        candidates[nCand++] = "macos_esp";
        strlcpy(src->dirPrefix, fwPath, sizeof(src->dirPrefix));
    }

    bool mounted = false;
    for (unsigned i = 0; i < nCand; ++i) {
        uint64_t blocks = 0;
        if (!native_ufs_part_find(candidates[i], &src->part->lun, &src->part->first, &blocks)) {
            continue;
        }
        src->part->cached = UINT64_MAX;
        if (fat_mount(src->vol, blocks * 4096ULL, ufsPartRead, src->part) == FatOk) {
            mounted = true;
            cdspLog("firmware volume mounted: %s (LUN %u, %llu blocks)",
                    candidates[i], src->part->lun, static_cast<unsigned long long>(blocks));
            break;
        }
    }
    if (!mounted) {
        closeFwSource(src);
        return MUYU_CDSP_ERR_NOENT;
    }

    if (!useModem) {
        if (muyu_cdsp_str_ends_with(fwPath, ".pack")) {
            if (!tryOpenPack(src, fwPath)) {
                closeFwSource(src);
                return MUYU_CDSP_ERR_NOENT;
            }
        } else {
            char packPath[192];
            snprintf(packPath, sizeof(packPath), "%s/%s", fwPath, MUYU_CDSP_DEFAULT_PACK_NAME);
            (void)tryOpenPack(src, packPath);
        }
    }
    return MUYU_CDSP_OK;
}

struct CdspImage {
    CdspFwSource             *src      = nullptr;
    bool                      isSplit  = false;
    bool                      fromPack = false;
    FatFile                   singleFat = {};
    SspEntry                  singlePack = {};
    QcomMdtSplit              split    = {};
    FatFile                   pieceFat[QCOM_MDT_MAX_SEGMENTS];
    SspEntry                  piecePack[QCOM_MDT_MAX_SEGMENTS];
    uint64_t                  fileSize = 0;
    QcomMdtImage              mdt      = {};
    IOBufferMemoryDescriptor *metaDesc = nullptr;
    bool                      metaPrepared = false;
    uint64_t                  metaPhys = 0;
};

int cdspPieceRead(void *ctx, unsigned piece, uint64_t offset, void *to, size_t length)
{
    auto *img = static_cast<CdspImage *>(ctx);
    if (piece >= QCOM_MDT_MAX_SEGMENTS) return -1;
    if (img->fromPack) {
        const SspEntry &e = img->piecePack[piece];
        if (offset > e.size || length > e.size - offset) return -1;
        return fat_read(img->src->vol, &img->src->packFat, e.offset + offset, to, length) == FatOk ? 0 : -1;
    }
    return fat_read(img->src->vol, &img->pieceFat[piece], offset, to, length) == FatOk ? 0 : -1;
}

int cdspImageRead(void *ctx, uint64_t offset, void *to, size_t length)
{
    auto *img = static_cast<CdspImage *>(ctx);
    if (img->isSplit) {
        return qcom_mdt_split_read(&img->split, cdspPieceRead, img, offset, to, length) == QcomMdtOk ? 0 : -1;
    }
    if (img->fromPack) {
        if (offset > img->singlePack.size || length > img->singlePack.size - offset) return -1;
        return fat_read(img->src->vol, &img->src->packFat, img->singlePack.offset + offset, to, length) == FatOk ? 0 : -1;
    }
    return fat_read(img->src->vol, &img->singleFat, offset, to, length) == FatOk ? 0 : -1;
}

void releaseCdspImage(CdspImage *img)
{
    if (!img) return;
    if (img->metaPrepared && img->metaDesc) {
        img->metaDesc->complete();
    }
    img->metaPrepared = false;
    if (img->metaDesc) {
        img->metaDesc->release();
        img->metaDesc = nullptr;
    }
    img->metaPhys = 0;
}

bool findPackEntry(const SspPack *pack, const char *baseName, const char *ext, SspEntry *out)
{
    char path[128];
    const char *prefixes[3] = { "/", "/image/", "/firmware/" };
    for (unsigned p = 0; p < 3u; ++p) {
        snprintf(path, sizeof(path), "%s%s.%s", prefixes[p], baseName, ext);
        const int idx = ssp_find(pack, path);
        if (idx >= 0) {
            ssp_entry(pack, static_cast<uint32_t>(idx), out);
            if (!(out->flags & SSP_DIRECTORY) && out->size > 0u) return true;
        }
    }
    return false;
}

int openCdspImage(CdspFwSource *src, const char *name, CdspImage *img)
{
    if (!src || !name || !img) return MUYU_CDSP_ERR_INVAL;
    memset(img, 0, sizeof(*img));
    img->src = src;

    // 1. Try single-file .mbn first (in pack or directory)
    if (src->isPack) {
        if (findPackEntry(&src->pack, name, "mbn", &img->singlePack)) {
            img->fromPack = true;
            img->isSplit  = false;
            img->fileSize = img->singlePack.size;
            return qcom_mdt_parse(&img->mdt, img->fileSize, cdspImageRead, img) == QcomMdtOk
                 ? MUYU_CDSP_OK : MUYU_CDSP_ERR_PROTO;
        }
        // Try split .mdt / .b00 + .bNN inside pack
        SspEntry hdrEntry{};
        if (findPackEntry(&src->pack, name, "b00", &hdrEntry) ||
            findPackEntry(&src->pack, name, "mdt", &hdrEntry)) {
            const uint32_t hBytes = (hdrEntry.size > 65536u) ? 65536u : static_cast<uint32_t>(hdrEntry.size);
            uint8_t *copy = static_cast<uint8_t *>(IOMallocData(hBytes));
            if (!copy) return MUYU_CDSP_ERR_NOMEM;
            int rc = (fat_read(src->vol, &src->packFat, hdrEntry.offset, copy, hBytes) == FatOk &&
                      qcom_mdt_split(&img->split, copy, hBytes) == QcomMdtOk)
                   ? MUYU_CDSP_OK : MUYU_CDSP_ERR_PROTO;
            IOFreeData(copy, hBytes);
            if (rc != MUYU_CDSP_OK) return rc;
            img->fromPack = true;
            img->isSplit  = true;
            for (unsigned i = 0; i < img->split.count; ++i) {
                if (img->split.piece[i].size == 0u) continue;
                if (i == 0u) {
                    img->piecePack[0] = hdrEntry;
                    continue;
                }
                char ext[8];
                snprintf(ext, sizeof(ext), "b%02u", i);
                if (!findPackEntry(&src->pack, name, ext, &img->piecePack[i]) ||
                    img->piecePack[i].size < img->split.piece[i].size) {
                    return MUYU_CDSP_ERR_NOENT;
                }
            }
            img->fileSize = img->split.size;
            return qcom_mdt_parse(&img->mdt, img->fileSize, cdspImageRead, img) == QcomMdtOk
                 ? MUYU_CDSP_OK : MUYU_CDSP_ERR_PROTO;
        }
        return MUYU_CDSP_ERR_NOENT;
    }

    // Directory mode on FAT volume
    char path[192];
    snprintf(path, sizeof(path), "%s/%s.mbn", src->dirPrefix, name);
    if (fat_open(src->vol, path, &img->singleFat) == FatOk && !img->singleFat.directory &&
        img->singleFat.size >= 52u) {
        img->isSplit  = false;
        img->fromPack = false;
        img->fileSize = img->singleFat.size;
        return qcom_mdt_parse(&img->mdt, img->fileSize, cdspImageRead, img) == QcomMdtOk
             ? MUYU_CDSP_OK : MUYU_CDSP_ERR_PROTO;
    }

    // Split .mdt / .b00 + .bNN on FAT volume
    FatFile hdrFat{};
    snprintf(path, sizeof(path), "%s/%s.b00", src->dirPrefix, name);
    int frc = fat_open(src->vol, path, &hdrFat);
    if (frc == FatNotFound) {
        snprintf(path, sizeof(path), "%s/%s.mdt", src->dirPrefix, name);
        frc = fat_open(src->vol, path, &hdrFat);
    }
    if (frc != FatOk || hdrFat.directory || hdrFat.size < 52u || hdrFat.size > (1024u * 1024u)) {
        return MUYU_CDSP_ERR_NOENT;
    }
    const uint32_t hBytes = (hdrFat.size > 65536u) ? 65536u : hdrFat.size;
    uint8_t *copy = static_cast<uint8_t *>(IOMallocData(hBytes));
    if (!copy) return MUYU_CDSP_ERR_NOMEM;
    int rc = (fat_read(src->vol, &hdrFat, 0u, copy, hBytes) == FatOk &&
              qcom_mdt_split(&img->split, copy, hBytes) == QcomMdtOk)
           ? MUYU_CDSP_OK : MUYU_CDSP_ERR_PROTO;
    IOFreeData(copy, hBytes);
    if (rc != MUYU_CDSP_OK) return rc;

    img->isSplit = true;
    for (unsigned i = 0; i < img->split.count; ++i) {
        if (img->split.piece[i].size == 0u) continue;
        if (i == 0u) {
            img->pieceFat[0] = hdrFat;
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s.b%02u", src->dirPrefix, name, i);
        if (fat_open(src->vol, path, &img->pieceFat[i]) != FatOk ||
            img->pieceFat[i].size < img->split.piece[i].size) {
            return MUYU_CDSP_ERR_NOENT;
        }
    }
    img->fileSize = img->split.size;
    return qcom_mdt_parse(&img->mdt, img->fileSize, cdspImageRead, img) == QcomMdtOk
         ? MUYU_CDSP_OK : MUYU_CDSP_ERR_PROTO;
}

int prepareCdspMetadata(CdspImage *img, uint64_t *metaPhys, uint64_t *spanOut, uint8_t *relocOut)
{
    const uint64_t bytes = qcom_mdt_metadata_size(&img->mdt);
    if (bytes == 0u || bytes > (2u * 1024u * 1024u)) return MUYU_CDSP_ERR_PROTO;

    img->metaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
        bytes,
        0xFFFFFFFFFFFFF000ULL);
    if (!img->metaDesc || img->metaDesc->prepare() != kIOReturnSuccess) {
        releaseCdspImage(img);
        return MUYU_CDSP_ERR_NOMEM;
    }
    img->metaPrepared = true;
    auto *va = static_cast<uint8_t *>(img->metaDesc->getBytesNoCopy());
    if (!va || qcom_mdt_metadata(&img->mdt, cdspImageRead, img, va, bytes) != QcomMdtOk) {
        releaseCdspImage(img);
        return MUYU_CDSP_ERR_PROTO;
    }
    cleanToPoc(va, static_cast<size_t>(bytes));
    const uint64_t phys = img->metaDesc->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    if (phys == 0ULL || (phys & 0xFFFULL) != 0ULL) {
        releaseCdspImage(img);
        return MUYU_CDSP_ERR_INVAL;
    }
    img->metaPhys = phys;
    *metaPhys = phys;
    *spanOut  = img->mdt.relocatable ? qcom_mdt_span(&img->mdt) : img->mdt.max_address - img->mdt.min_address;
    *relocOut = img->mdt.relocatable;
    return MUYU_CDSP_OK;
}

int loadCdspSegments(CdspImage *img, uint64_t base, uint64_t size)
{
    if (base == 0ULL || size == 0ULL || (base & 0xFFFULL) != 0ULL || (size & 0xFFFULL) != 0ULL) {
        return MUYU_CDSP_ERR_INVAL;
    }
    for (uint64_t off = 0; off < size; off += 4096ULL) {
        if (pmap_valid_address(base + off)) {
            cdspLog("refusing firmware write to XNU-managed page %#llx",
                    static_cast<unsigned long long>(base + off));
            return MUYU_CDSP_ERR_PERM;
        }
    }

    MmioWindow region{};
    if (!mapMmio(region, base, size, kIOMapWriteCombineCache)) {
        return MUYU_CDSP_ERR_NOMEM;
    }
    constexpr size_t kChunk = 256u * 1024u;
    uint8_t *bounce = static_cast<uint8_t *>(IOMallocData(kChunk));
    int rc = bounce ? MUYU_CDSP_OK : MUYU_CDSP_ERR_NOMEM;

    for (unsigned i = 0; rc == MUYU_CDSP_OK && i < img->mdt.count; ++i) {
        const QcomMdtSegment &s = img->mdt.segment[i];
        if (!s.load) continue;
        uint64_t at = 0;
        if (qcom_mdt_place(&img->mdt, i, base, size, &at) != QcomMdtOk) {
            rc = MUYU_CDSP_ERR_INVAL;
            break;
        }
        volatile uint8_t *to = region.va + at;
        for (uint64_t done = 0; rc == MUYU_CDSP_OK && done < s.file_size;) {
            const size_t n = (s.file_size - done < kChunk)
                           ? static_cast<size_t>(s.file_size - done) : kChunk;
            if (cdspImageRead(img, s.file_offset + done, bounce, n) != 0) {
                rc = MUYU_CDSP_ERR_PROTO;
                break;
            }
            copyOutWc(to + done, bounce, n);
            done += n;
        }
        if (rc == MUYU_CDSP_OK && s.memory_size > s.file_size) {
            zeroOutWc(to + s.file_size, s.memory_size - s.file_size);
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (bounce) IOFreeData(bounce, kChunk);
    unmapMmio(region);
    return rc;
}

// ---- Per-compute-CB SMMU Stage-1 page table & slot state ----

struct SmmuPtPage {
    IOBufferMemoryDescriptor *desc = nullptr;
    uint64_t                 *va   = nullptr;
    uint64_t                  pa   = 0;
    uint32_t                  indexKey = UINT32_MAX;
};

struct SmmuCbHw {
    bool       programmed = false;
    bool       reusedSmr  = false;
    uint16_t   sid        = 0;
    uint32_t   cbReg      = 0;
    uint32_t   actlr      = 0;
    uint32_t   smrSlot    = UINT32_MAX;
    uint32_t   bank       = UINT32_MAX;
    uint8_t    coherent   = 1u;
    SmmuPtPage l1         = {};
    SmmuPtPage l2[kMaxL2TablesPerCb];
    SmmuPtPage l3[kMaxL3TablesPerCb];
};

bool allocPtPage(SmmuPtPage *pg, uint32_t key)
{
    IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
        kSmmuGranule,
        0xFFFFFFFFFFFFF000ULL);
    if (!d || d->prepare() != kIOReturnSuccess) {
        if (d) d->release();
        return false;
    }
    auto *va = static_cast<uint64_t *>(d->getBytesNoCopy());
    const uint64_t pa = d->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    if (!va || pa == 0ULL || (pa & 0xFFFULL) != 0ULL) {
        d->complete();
        d->release();
        return false;
    }
    memset(va, 0, kSmmuGranule);
    cleanToPoc(va, kSmmuGranule);
    pg->desc     = d;
    pg->va       = va;
    pg->pa       = pa;
    pg->indexKey = key;
    return true;
}

void freePtPage(SmmuPtPage *pg)
{
    if (!pg || !pg->desc) return;
    pg->desc->complete();
    pg->desc->release();
    pg->desc     = nullptr;
    pg->va       = nullptr;
    pg->pa       = 0;
    pg->indexKey = UINT32_MAX;
}

struct InvokeWaiter {
    bool     used   = false;
    bool     done   = false;
    uint32_t ctxId  = 0;
    uint64_t txCtx  = 0;
    int32_t  dspRet = 0;
};

}  // namespace

struct MuyuCdspRuntimeState {
    MuyuCdspBootConfig  bootCfg;
    MuyuCdspCore        core;

    IOLock             *scmMutex       = nullptr;
    Sm8750Scm           scm            = {};
    Sm8750ScmOps        scmOps         = {};
    uint8_t             ownDtb         = 0;
    uint8_t             ownCdsp        = 0;
    int32_t             pasDtbRc       = 0;
    int32_t             pasCdspRc      = 0;

    volatile uint32_t   pendingEvents  = 0;
    volatile uint32_t   stopFlag       = 0;
    volatile uint32_t   workerRunning  = 0;
    volatile uint32_t   suspended      = 0;
    bool                pmRegistered   = false;
    bool                qmpLoadStateOn = false;
    bool                globalSyncDone = false;
    int32_t             globalSyncRc   = 0;
    uint64_t            qmpOnMs        = 0;
    uint64_t            pasDoneMs      = 0;
    bool                ipccRegistered = false;
    bool                glinkStarted   = false;
    bool                glinkChannelUp = false;
    bool                glinkVerLogged = false;
    bool                smp2pInLogged  = false;
    bool                smp2pHandover  = false;
    uint32_t            smp2pSlave     = 0;
    uint32_t            lastRxHead     = 0;
    MuyuCdspBackpressure unsent{};
    uint32_t            lastUnkOpens   = 0;
    volatile uint32_t   ipccIrqCount   = 0;
    volatile uint32_t   ipccGlinkIrqs  = 0;
    volatile uint32_t   ipccSmp2pIrqs  = 0;
    volatile uint32_t   ipccSendFails  = 0;

    // Optional live-resolved SM8635 cmd-db proxy interconnect BCMs & clocks for CDSP PAS bring-up
    // (rproc_ddr -> CO0, crypto_ddr -> CE0, clocks="xo" -> xo.lvl, shared mx.lvl).
    uint32_t            bcmCo0Addr     = 0;
    uint32_t            bcmCe0Addr     = 0;
    uint32_t            arcXoAddr      = 0;
    uint32_t            arcMxAddr      = 0;
    uint32_t            arcMxBootLvl   = 0;
    bool                proxyBcmsVoted = false;

    // Persistent IORegistry bring-up diagnostics (survive dmesg ring wrap)
    char                diagRails[192] = {};
    char                diagPas[192]   = {};
    char                diagGlink[256] = {};

    MmioWindow          smemW          = {};
    MmioWindow          mutexW         = {};
    MmioWindow          smmuW          = {};
    uint32_t            smmuPages      = 0;
    uint32_t            smmuBanks      = 0;
    uint32_t            smmuGroups     = 0;
    uint32_t            smmuPasize     = 0;
    SmmuCbHw            smmuCbs[MUYU_CDSP_MAX_COMPUTE_CBS];

    QcomSmem            smem           = {};
    QcomSmemPartition   smemPart       = {};
    bool                haveSmemPart   = false;
    QcomSmp2p           smp2p          = {};
    int                 smp2pStopEntry = -1;
    QcomGlink           glink          = {};
    QcomGlinkChannel   *fastrpcChan    = nullptr;
    uint8_t             glinkStorage[kGlinkIntentSize * kGlinkIntentCount];

    IOBufferMemoryDescriptor *ctrlDesc     = nullptr;
    uint8_t                  *ctrlVa       = nullptr;
    uint32_t                  ctrlIova32   = 0;
    bool                      ctrlPrepared = false;
    bool                      invokeBusy   = false;
    bool                      listenerBusy = false;
    uint32_t                  hwGeneration = 1u;
    MuyuCdspClientState      *clientsHead  = nullptr;
    IOLock                   *invokeLock   = nullptr;
    InvokeWaiter              waiters[MUYU_CDSP_MAX_INVOKES];
};

namespace {

void cdspScmLock(void *cookie)
{
    auto *rt = static_cast<MuyuCdspRuntimeState *>(cookie);
    if (rt && rt->scmMutex) IOLockLock(rt->scmMutex);
    sm8750_scm_kernel_take(&gCdspScmShared);
}

void cdspScmUnlock(void *cookie)
{
    auto *rt = static_cast<MuyuCdspRuntimeState *>(cookie);
    sm8750_scm_kernel_give(&gCdspScmShared);
    if (rt && rt->scmMutex) IOLockUnlock(rt->scmMutex);
}

bool lockSmemHw(const MmioWindow &mutexW)
{
    for (unsigned i = 0; i < 1000u; ++i) {
        mmioWr32(mutexW, 0u, 1u);
        if (mmioRd32(mutexW, 0u) == 1u) return true;
        IODelay(10);
    }
    return false;
}

void unlockSmemHw(const MmioWindow &mutexW)
{
    mmioWr32(mutexW, 0u, 0u);
}

void cdspIpccIrqCallback(void *ctx, uint32_t client, uint32_t signal)
{
    // Lock-free, allocation-free primary IRQ handler (called by MuyuAdspCore SPI 229 demux)
    if (!ctx || client != MUYU_CDSP_SM8635_IPCC_CLIENT_ID) return;
    auto *rt = static_cast<MuyuCdspRuntimeState *>(ctx);
    __atomic_fetch_add(&rt->ipccIrqCount, 1u, __ATOMIC_RELAXED);
    uint32_t bits = 0;
    if (signal == MUYU_CDSP_SM8635_IPCC_SIG_GLINK) {
        __atomic_fetch_add(&rt->ipccGlinkIrqs, 1u, __ATOMIC_RELAXED);
        bits |= kEvGlink;
    } else if (signal == MUYU_CDSP_SM8635_IPCC_SIG_SMP2P) {
        __atomic_fetch_add(&rt->ipccSmp2pIrqs, 1u, __ATOMIC_RELAXED);
        bits |= kEvSmp2p;
    }
    if (bits != 0u) {
        __atomic_fetch_or(&rt->pendingEvents, bits, __ATOMIC_RELEASE);
        thread_wakeup_prim(reinterpret_cast<event_t>(const_cast<uint32_t *>(&rt->pendingEvents)),
                           FALSE, THREAD_AWAKENED);
    }
}

void cdspGlinkKick(void *ctx)
{
    const int rc = muyu_adsp_ipcc_send(MUYU_CDSP_SM8635_IPCC_CLIENT_ID, MUYU_CDSP_SM8635_IPCC_SIG_GLINK);
    if (rc != 0 && ctx) {
        auto *rt = static_cast<MuyuCdspRuntimeState *>(ctx);
        __atomic_fetch_add(&rt->ipccSendFails, 1u, __ATOMIC_RELAXED);
    }
}

uint8_t *cdspAllocIntent(uint32_t size)
{
    return static_cast<uint8_t *>(IOMallocData(size));
}

void cdspFreeIntent(uint8_t *data, uint32_t size)
{
    if (data && size > 0u) IOFreeData(data, size);
}

void cdspGlinkStateCb(void *ctx, QcomGlinkChannel *, int up)
{
    auto *rt = static_cast<MuyuCdspRuntimeState *>(ctx);
    if (!rt) return;
    rt->glinkChannelUp = (up != 0);
    cdspLog("GLINK channel %s %s", MUYU_CDSP_GLINK_CHANNEL_NAME, up ? "UP" : "DOWN");
}

void cdspGlinkRxCb(void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t length)
{
    auto *rt = static_cast<MuyuCdspRuntimeState *>(ctx);
    if (!rt || !data || length == 0u) return;

    MuyuCdspRsp rsp{};
    if (muyu_cdsp_parse_rsp(data, length, &rsp) != MUYU_CDSP_OK) return;

    if (rt->invokeLock) {
        IOLockLock(rt->invokeLock);
        for (uint32_t i = 0u; i < MUYU_CDSP_MAX_INVOKES; ++i) {
            if (rt->waiters[i].used && rt->waiters[i].txCtx == rsp.ctx) {
                rt->waiters[i].dspRet = rsp.retval;
                rt->waiters[i].done   = true;
                IOLockWakeup(rt->invokeLock, &rt->waiters[i], false);
                break;
            }
        }
        IOLockUnlock(rt->invokeLock);
    }
}

bool readPianoVideoProperties(IOService *provider,
                              char *bringupBuf, size_t bringupCap,
                              char *errBuf, size_t errCap)
{
    bringupBuf[0] = '\0';
    errBuf[0]     = '\0';

    // 1. PianoVideo attaches to IOPlatformExpertDevice without calling registerService(),
    //    so locate it directly among provider's IOService children first.
    IORegistryEntry *vpuEntry = nullptr;
    if (provider) {
        if (OSIterator *it = provider->getChildIterator(gIOServicePlane)) {
            while (OSObject *obj = it->getNextObject()) {
                IORegistryEntry *child = OSDynamicCast(IORegistryEntry, obj);
                if (!child) continue;
                const char *cname = child->getName();
                if ((cname && strcmp(cname, "PianoVideo") == 0) ||
                    child->metaCast("PianoVideo") != nullptr) {
                    vpuEntry = child;
                    vpuEntry->retain();
                    break;
                }
            }
            it->release();
        }
    }
    if (!vpuEntry) {
        if (OSDictionary *matching = IOService::serviceMatching("PianoVideo")) {
            vpuEntry = IOService::waitForMatchingService(matching, 10ULL * kMillisecondScale);
            matching->release();
        }
    }

    bool found = false;
    if (vpuEntry) {
        found = true;
        if (OSObject *prop = vpuEntry->copyProperty("piano-video-bringup")) {
            if (OSString *s = OSDynamicCast(OSString, prop)) {
                strlcpy(bringupBuf, s->getCStringNoCopy(), bringupCap);
            }
            prop->release();
        }
        if (OSObject *prop = vpuEntry->copyProperty("piano-video-first-error")) {
            if (OSString *s = OSDynamicCast(OSString, prop)) {
                strlcpy(errBuf, s->getCStringNoCopy(), errCap);
            }
            prop->release();
        }
        vpuEntry->release();
    }

    // 2. Production boots (piano-video=6) do not run diagnostic bringup() levels 2..5;
    //    instead PianoVideo registers AppleVideoToolboxParavirtualizationDriver with
    //    piano-video-vt-ready=1 and piano-video-vt-quarantine=0.
    if (bringupBuf[0] == '\0' && errBuf[0] == '\0') {
        if (OSDictionary *vtMatch = IOService::serviceMatching("AppleVideoToolboxParavirtualizationDriver")) {
            IOService *vt = IOService::waitForMatchingService(vtMatch, 50ULL * kMillisecondScale);
            vtMatch->release();
            if (vt) {
                found = true;
                int64_t quarantine = 0;
                if (OSObject *qProp = vt->copyProperty("piano-video-vt-quarantine")) {
                    if (OSNumber *qn = OSDynamicCast(OSNumber, qProp)) {
                        quarantine = static_cast<int64_t>(qn->unsigned64BitValue());
                    }
                    qProp->release();
                }
                if (quarantine != 0) {
                    snprintf(errBuf, errCap, "V6 vt quarantine=%lld", static_cast<long long>(quarantine));
                } else if (OSObject *rProp = vt->copyProperty("piano-video-vt-ready")) {
                    if (OSNumber *rn = OSDynamicCast(OSNumber, rProp)) {
                        if (rn->unsigned64BitValue() != 0u) {
                            strlcpy(bringupBuf, "V6 vt ready", bringupCap);
                        }
                    }
                    rProp->release();
                }
                vt->release();
            }
        }
    }
    return found;
}

struct PasBringupCtx {
    MuyuCdspRuntimeState *rt;
    CdspImage            *dtbImg;
    CdspImage            *cdspImg;
};

void pasOpsLock(void *) { sm8750_scm_kernel_take(&gCdspScmShared); }
void pasOpsUnlock(void *) { sm8750_scm_kernel_give(&gCdspScmShared); }

int pasOpsPrepareDtb(void *c, uint64_t *metaPhys, uint64_t *span, uint8_t *reloc)
{
    auto *p = static_cast<PasBringupCtx *>(c);
    return prepareCdspMetadata(p->dtbImg, metaPhys, span, reloc);
}

int pasOpsLoadDtb(void *c, uint64_t base, uint64_t size)
{
    auto *p = static_cast<PasBringupCtx *>(c);
    return loadCdspSegments(p->dtbImg, base, size);
}

int pasOpsPrepareCdsp(void *c, uint64_t *metaPhys, uint64_t *span, uint8_t *reloc)
{
    auto *p = static_cast<PasBringupCtx *>(c);
    return prepareCdspMetadata(p->cdspImg, metaPhys, span, reloc);
}

int pasOpsLoadCdsp(void *c, uint64_t base, uint64_t size)
{
    auto *p = static_cast<PasBringupCtx *>(c);
    return loadCdspSegments(p->cdspImg, base, size);
}

int pasOpsInitImage(void *c, uint32_t pasId, uint64_t metaPhys)
{
    auto *p = static_cast<PasBringupCtx *>(c);
    Sm8750SmcResult r{};
    const Sm8750ScmStatus st = Sm8750ScmPasInitImage(&p->rt->scm, pasId, metaPhys, &r);
    cdspLog("PAS init_image(%u): status=%d x0=%lld x1=%#llx",
            pasId, static_cast<int>(st), static_cast<long long>(r.x0),
            static_cast<unsigned long long>(r.x1));
    return (st == Sm8750ScmOk) ? MUYU_CDSP_OK : -static_cast<int>(st);
}

int pasOpsMemSetup(void *c, uint32_t pasId, uint64_t base, uint64_t size)
{
    auto *p = static_cast<PasBringupCtx *>(c);
    Sm8750SmcResult r{};
    const Sm8750ScmStatus st = Sm8750ScmPasMemSetup(&p->rt->scm, pasId, base, size, &r);
    cdspLog("PAS mem_setup(%u, %#llx + %#llx): status=%d x0=%lld x1=%#llx",
            pasId, static_cast<unsigned long long>(base), static_cast<unsigned long long>(size),
            static_cast<int>(st), static_cast<long long>(r.x0),
            static_cast<unsigned long long>(r.x1));
    return (st == Sm8750ScmOk) ? MUYU_CDSP_OK : -static_cast<int>(st);
}

int pasOpsAuthAndReset(void *c, uint32_t pasId)
{
    auto *p = static_cast<PasBringupCtx *>(c);
    Sm8750SmcResult r{};
    const Sm8750ScmStatus st = Sm8750ScmPasAuthAndReset(&p->rt->scm, pasId, &r);
    cdspLog("PAS auth_and_reset(%u): status=%d x0=%lld x1=%#llx",
            pasId, static_cast<int>(st), static_cast<long long>(r.x0),
            static_cast<unsigned long long>(r.x1));
    return (st == Sm8750ScmOk) ? MUYU_CDSP_OK : -static_cast<int>(st);
}

int pasOpsShutdown(void *c, uint32_t pasId)
{
    auto *p = static_cast<PasBringupCtx *>(c);
    const uint64_t args[4] = { pasId, 0, 0, 0 };
    Sm8750SmcResult r{};
    const Sm8750ScmStatus st = Sm8750ScmCall(
        &p->rt->scm,
        SM8750_SCM_FID(0, Sm8750ScmSvcPil, 0x06),
        SM8750_SCM_ARGS(1, 0, 0, 0, 0),
        args,
        &r);
    cdspLog("PAS shutdown(%u): status=%d x0=%lld x1=%#llx",
            pasId, static_cast<int>(st), static_cast<long long>(r.x0),
            static_cast<unsigned long long>(r.x1));
    return (st == Sm8750ScmOk) ? MUYU_CDSP_OK : -static_cast<int>(st);
}

// ---- FastRPC control-buffer allocation/prepare callbacks ----

void *ctrlBufAlloc(void *, uint32_t bytes)
{
    return IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
        bytes,
        0xFFFFFFFFFFFFF000ULL);
}

int ctrlBufPrepare(void *, void *desc)
{
    auto *d = static_cast<IOBufferMemoryDescriptor *>(desc);
    return (d && d->prepare() == kIOReturnSuccess) ? 0 : -1;
}

uint8_t *ctrlBufMapVa(void *, void *desc)
{
    auto *d = static_cast<IOBufferMemoryDescriptor *>(desc);
    return d ? static_cast<uint8_t *>(d->getBytesNoCopy()) : nullptr;
}

void ctrlBufComplete(void *, void *desc)
{
    auto *d = static_cast<IOBufferMemoryDescriptor *>(desc);
    if (d) d->complete();
}

void ctrlBufRelease(void *, void *desc)
{
    auto *d = static_cast<IOBufferMemoryDescriptor *>(desc);
    if (d) d->release();
}

void cleanClientDmaRange(const MuyuCdspDmaBacking *backing, uint64_t offset, uint64_t length)
{
    if (!backing || !backing->desc || length == 0u) return;
    if (offset >= backing->aligned_size) return;
    if (length > backing->aligned_size - offset) {
        length = backing->aligned_size - offset;
    }

    if (!backing->imported) {
        auto *buf = static_cast<IOBufferMemoryDescriptor *>(backing->desc);
        const auto *base = static_cast<const uint8_t *>(buf->getBytesNoCopy());
        if (base) {
            cleanToPoc(base + offset, static_cast<size_t>(length));
            return;
        }
    }
    if (IOMemoryMap *m = backing->desc->createMappingInTask(
            kernel_task,
            0,
            kIOMapAnywhere,
            static_cast<mach_vm_size_t>(offset),
            static_cast<mach_vm_size_t>(length))) {
        const auto *va = reinterpret_cast<const void *>(m->getVirtualAddress());
        if (va) cleanToPoc(va, static_cast<size_t>(length));
        m->release();
    }
}

void freeClientDmaBackingOnly(void *, void *cookie)
{
    auto *backing = static_cast<MuyuCdspDmaBacking *>(cookie);
    if (!backing) return;
    if (backing->desc) {
        if (backing->prepared) backing->desc->complete(kIODirectionInOut);
        backing->desc->release();
    }
    IOFreeData(backing, sizeof(MuyuCdspDmaBacking));
}

// ---- UserClient backend callbacks ----

struct KernelUcCtx {
    MuyuCdsp            *owner;
    task_t               task;
    MuyuCdspClientState *clientState;
};

int ucAllocDma(void *c, uint32_t ctxId, uint32_t cbReg, uint32_t flags,
               uint64_t userVa, uint32_t iova32, uint64_t alignedSize,
               void **outCookie)
{
    auto *k = static_cast<KernelUcCtx *>(c);
    return k->owner->allocClientDma(k->task, ctxId, cbReg, flags, userVa, iova32, alignedSize, outCookie);
}

void ucFreeDma(void *c, uint32_t ctxId, uint32_t cbReg, uint32_t iova32,
               uint64_t alignedSize, void *cookie)
{
    auto *k = static_cast<KernelUcCtx *>(c);
    k->owner->freeClientDma(ctxId, cbReg, iova32, alignedSize, cookie);
}

int ucExecuteInvoke(void *c, const MuyuCdspInvokeIn *in, MuyuCdspInvokeOut *out)
{
    auto *k = static_cast<KernelUcCtx *>(c);
    return k->owner->executeClientInvoke(k->clientState, k->task, in, out);
}

int ucApplyRails(void *c, const MuyuCdspRailBatch *batch)
{
    auto *k = static_cast<KernelUcCtx *>(c);
    return k->owner->applyRailBatch(batch, "perf-vote");
}

int ucDspInitAttach(void *c, uint32_t ctxId, uint32_t pdMode,
                    int32_t clientId, uint32_t cbReg, int32_t *outDspRet)
{
    auto *k = static_cast<KernelUcCtx *>(c);
    return k->owner->dspInitAttach(k->clientState, ctxId, pdMode, clientId, cbReg, outDspRet);
}

int ucDspInitCreate(void *c, uint32_t ctxId, int32_t clientId, uint32_t cbReg,
                    const MuyuCdspInitCreateIn *in,
                    void **outShellCookie, uint32_t *outShellIova32,
                    uint64_t *outShellAligned,
                    void **outInitmemCookie, uint32_t *outInitmemIova32,
                    uint64_t *outInitmemAligned,
                    int32_t *outDspRet)
{
    auto *k = static_cast<KernelUcCtx *>(c);
    return k->owner->dspInitCreate(k->clientState, k->task, ctxId, clientId, cbReg, in,
                                   outShellCookie, outShellIova32, outShellAligned,
                                   outInitmemCookie, outInitmemIova32, outInitmemAligned,
                                   outDspRet);
}

void ucDspInitRelease(void *c, uint32_t ctxId, uint32_t pdMode,
                      int32_t clientId, uint32_t cbReg)
{
    auto *k = static_cast<KernelUcCtx *>(c);
    k->owner->dspInitRelease(k->clientState, ctxId, pdMode, clientId, cbReg);
}

int ucDspMemMap(void *c, uint32_t ctxId, uint32_t pdMode,
                int32_t clientId, uint32_t cbReg, uint32_t bufId,
                uint32_t flags, uint64_t dspIova, uint64_t alignedSize,
                uint64_t *outDspVaddr, int32_t *outDspRet)
{
    auto *k = static_cast<KernelUcCtx *>(c);
    return k->owner->dspMemMap(k->clientState, ctxId, pdMode, clientId, cbReg, bufId,
                               flags, dspIova, alignedSize, outDspVaddr, outDspRet);
}

void ucDspMemUnmap(void *c, uint32_t ctxId, uint32_t pdMode,
                   int32_t clientId, uint32_t cbReg, uint32_t bufId,
                   uint64_t dspVaddr, uint64_t alignedSize)
{
    auto *k = static_cast<KernelUcCtx *>(c);
    k->owner->dspMemUnmap(k->clientState, ctxId, pdMode, clientId, cbReg, bufId,
                          dspVaddr, alignedSize);
}

}  // namespace

// ==================== IOService Lifecycle ====================

bool MuyuCdsp::init(OSDictionary *dictionary)
{
    if (!super::init(dictionary)) return false;
    fLock = nullptr;
    fRt   = nullptr;
    return true;
}

IOService *MuyuCdsp::probe(IOService *provider, SInt32 *score)
{
    return super::probe(provider, score);
}

bool MuyuCdsp::start(IOService *provider)
{
    if (!super::start(provider)) return false;

    fLock = IOLockAlloc();
    fRt   = static_cast<MuyuCdspRuntimeState *>(IOMallocData(sizeof(MuyuCdspRuntimeState)));
    if (!fLock || !fRt) {
        if (fRt) { IOFreeData(fRt, sizeof(MuyuCdspRuntimeState)); fRt = nullptr; }
        if (fLock) { IOLockFree(fLock); fLock = nullptr; }
        super::stop(provider);
        return false;
    }
    memset(fRt, 0, sizeof(MuyuCdspRuntimeState));
    fRt->hwGeneration = 1u;

    // Parse opt-in boot-args (muyu-cdsp defaults strictly to 0!)
    char fwPathArg[MUYU_CDSP_FW_PATH_MAX];
    fwPathArg[0] = '\0';
    (void)PE_parse_boot_argn("muyu-cdsp-fw-path", fwPathArg, sizeof(fwPathArg));
    muyu_cdsp_boot_config_apply(
        &fRt->bootCfg,
        bootArgU32("muyu-cdsp", 0u),
        bootArgU32("muyu-cdsp-skip-vpu-gate", 0u),
        bootArgU32("muyu-cdsp-vpu-settle-ms", 0u),
        bootArgU32("muyu-cdsp-vpu-timeout-ms", 0u),
        bootArgU32("muyu-cdsp-vpu-stable-ms", 0u),
        fwPathArg);

    muyu_cdsp_core_init(&fRt->core, nullptr);
    setProperty("IOUserClientClass", "MuyuCdspUserClient");

    if (!fRt->bootCfg.enabled) {
        // SACRED GUARDRAIL: zero MMIO, zero SCM, zero RPMh, zero SMMU, zero UFS touches.
        publishDiagnostics();
        registerService();
        cdspLog("disabled (muyu-cdsp=0); zero hardware touches");
        return true;
    }

    fRt->scmMutex   = IOLockAlloc();
    fRt->invokeLock = IOLockAlloc();
    if (!fRt->scmMutex || !fRt->invokeLock) {
        cdspLog("failed to allocate internal locks");
        fRt->bootCfg.enabled = 0u;
        publishDiagnostics();
        registerService();
        return true;
    }

    fRt->scmOps.cookie   = fRt;
    fRt->scmOps.smc      = Sm8750ScmSmcInstruction;
    fRt->scmOps.now_us   = nowUs;
    fRt->scmOps.sleep_us = sleepUs;
    fRt->scmOps.lock     = cdspScmLock;
    fRt->scmOps.unlock   = cdspScmUnlock;
    Sm8750ScmInit(&fRt->scm, &fRt->scmOps);
    fRt->scm.budget_us = 30u * 1000u * 1000u;

    PMinit();
    if (getPlatform()) {
        getPlatform()->PMRegisterDevice(provider, this);
    }
    if (registerPowerDriver(this, gCdspPowerStates, 2) == kIOReturnSuccess) {
        fRt->pmRegistered = true;
    }

    setProperty("muyu-cdsp-state", "starting");
    setProperty("muyu-cdsp-enabled", kOSBooleanTrue);
    publishDiagnostics();
    registerService();

    // Launch non-blocking bring-up worker thread so start() NEVER blocks macOS boot.
    retain();
    __atomic_store_n(&fRt->workerRunning, 1u, __ATOMIC_RELEASE);
    thread_t thr = nullptr;
    if (kernel_thread_start(&MuyuCdsp::workerEntry, this, &thr) != KERN_SUCCESS) {
        __atomic_store_n(&fRt->workerRunning, 0u, __ATOMIC_RELEASE);
        release();
        cdspLog("failed to start bring-up worker thread");
        setProperty("muyu-cdsp-state", "faulted");
        return true;
    }
    thread_deallocate(thr);
    cdspLog("enabled (muyu-cdsp=1, skip_vpu_gate=%u, fw_path=%s); async worker started",
            fRt->bootCfg.skip_vpu_gate, fRt->bootCfg.fw_path);
    return true;
}

void MuyuCdsp::stop(IOService *provider)
{
    if (fRt && fRt->bootCfg.enabled) {
        teardownHardware(false);
    }
    if (fRt && fRt->pmRegistered) {
        PMstop();
        fRt->pmRegistered = false;
    }
    super::stop(provider);
}

void MuyuCdsp::free()
{
    if (fRt) {
        if (fRt->ctrlPrepared && fRt->ctrlDesc) {
            fRt->ctrlDesc->complete();
            fRt->ctrlPrepared = false;
        }
        if (fRt->ctrlDesc) {
            fRt->ctrlDesc->release();
            fRt->ctrlDesc = nullptr;
        }
        if (fRt->invokeLock) {
            IOLockFree(fRt->invokeLock);
            fRt->invokeLock = nullptr;
        }
        if (fRt->scmMutex) {
            IOLockFree(fRt->scmMutex);
            fRt->scmMutex = nullptr;
        }
        IOFreeData(fRt, sizeof(MuyuCdspRuntimeState));
        fRt = nullptr;
    }
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    super::free();
}

IOReturn MuyuCdsp::setPowerState(unsigned long powerStateOrdinal, IOService *)
{
    if (!fRt || !fRt->bootCfg.enabled) return kIOPMAckImplied;
    if (powerStateOrdinal == 0) {
        if (!__atomic_exchange_n(&fRt->suspended, 1u, __ATOMIC_ACQ_REL)) {
            cdspLog("entering sleep: tearing down CDSP (preserving mxc.lvl)");
            teardownHardware(true);
        }
    } else {
        if (__atomic_exchange_n(&fRt->suspended, 0u, __ATOMIC_ACQ_REL)) {
            cdspLog("resumed from sleep: restarting CDSP bring-up worker");
            __atomic_store_n(&fRt->stopFlag, 0u, __ATOMIC_RELEASE);
            if (!__atomic_exchange_n(&fRt->workerRunning, 1u, __ATOMIC_ACQ_REL)) {
                retain();
                thread_t thr = nullptr;
                if (kernel_thread_start(&MuyuCdsp::workerEntry, this, &thr) == KERN_SUCCESS) {
                    thread_deallocate(thr);
                } else {
                    __atomic_store_n(&fRt->workerRunning, 0u, __ATOMIC_RELEASE);
                    release();
                }
            }
        }
    }
    return kIOPMAckImplied;
}

// ==================== Diagnostics & Helpers ====================

void MuyuCdsp::publishDiagnostics()
{
    if (!fRt) return;
    MuyuCdspStatus st{};
    MuyuCdspStats stats{};
    int32_t dtbRc = 0, cdspRc = 0;
    uint32_t enabled = 0;
    uint32_t archRev = 0, unsignedPd = 0, hvx128 = 0;
    uint64_t listenerEnds = 0, unsentBusy = 0;
    MuyuCdspBackpressure unsent{};

    if (fLock) IOLockLock(fLock);
    enabled    = fRt->bootCfg.enabled;
    muyu_cdsp_core_get_status(&fRt->core, &st);
    muyu_cdsp_core_get_stats(&fRt->core, &stats);
    listenerEnds = fRt->core.listener_end_returns;
    unsentBusy = fRt->core.unsent_busy_returns;
    unsent = fRt->unsent;
    dtbRc      = fRt->pasDtbRc;
    cdspRc     = fRt->pasCdspRc;
    archRev    = fRt->core.board.hexagon.dsp_arch_rev;
    unsignedPd = fRt->core.dsp_unsigned_pd_supported;
    hvx128     = fRt->core.dsp_hvx_128b_units;
    if (fLock) IOLockUnlock(fLock);

    const bool glinkOpen  = (st.flags & MUYU_CDSP_STATUS_FLAG_GLINK_UP) != 0u;
    const bool hmxPresent = enabled && ((st.flags & MUYU_CDSP_STATUS_FLAG_HMX_PRESENT) != 0u);
    const uint32_t cbCnt  = enabled ? st.cb_count : 0u;
    const uint64_t errs   = stats.invoke_err + stats.fault_count + stats.vpu_gate_rejections;

    setProperty("muyu-cdsp-state", muyu_cdsp_state_name(enabled, st.boot_state));
    setProperty("muyu-cdsp-enabled", enabled ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("cdsp-pas-dtb-rc", static_cast<uint64_t>(static_cast<uint32_t>(dtbRc)), 32);
    setProperty("cdsp-pas-rc", static_cast<uint64_t>(static_cast<uint32_t>(cdspRc)), 32);
    setProperty("cdsp-glink-open", glinkOpen ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("cdsp-hmx-present", hmxPresent ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("cdsp-cb-count", cbCnt, 32);
    setProperty("cdsp-dsp-arch-rev", archRev, 32);
    setProperty("cdsp-vtcm-size-bytes", st.vtcm_size_bytes, 64);
    setProperty("cdsp-unsigned-pd-support", unsignedPd, 32);
    setProperty("cdsp-hvx-128b", hvx128, 32);
    setProperty("cdsp-invokes", stats.invoke_total, 64);
    setProperty("cdsp-errors", errs, 64);
    setProperty("cdsp-invoke-ok", stats.invoke_ok, 64);
    setProperty("cdsp-invoke-nonzero", stats.invoke_err, 64);
    setProperty("cdsp-listener-end-returns", listenerEnds, 64);
    setProperty("cdsp-unsent-busy-returns", unsentBusy, 64);
    if (unsentBusy) {
        // One coherent sample. rx_wakes is a subset, not another failure.
        char detail[192];
        const int n = snprintf(detail, sizeof detail,
            "total=%llu waiter=%llu intent=%llu fifo=%llu other=%llu rx_wakes=%llu",
            unsentBusy, unsent.waiter, unsent.intent, unsent.fifo, unsent.other, unsent.rxWakes);
        if (n > 0 && size_t(n) < sizeof detail) setProperty("cdsp-unsent-busy-detail", detail);
    }
    setProperty("cdsp-fault-count", stats.fault_count, 64);
    setProperty("cdsp-vpu-gate-rejections", stats.vpu_gate_rejections, 64);
    if (fRt->diagRails[0]) setProperty("cdsp-diag-rails", fRt->diagRails);
    if (fRt->diagPas[0])   setProperty("cdsp-diag-pas", fRt->diagPas);
    if (fRt->diagGlink[0]) setProperty("cdsp-diag-glink", fRt->diagGlink);
}

bool MuyuCdsp::stopRequested() const
{
    return !fRt || __atomic_load_n(&fRt->stopFlag, __ATOMIC_ACQUIRE) != 0u;
}

void MuyuCdsp::wakeWorker(uint32_t eventBits)
{
    if (!fRt) return;
    __atomic_fetch_or(&fRt->pendingEvents, eventBits, __ATOMIC_RELEASE);
    thread_wakeup_prim(reinterpret_cast<event_t>(const_cast<uint32_t *>(&fRt->pendingEvents)),
                       FALSE, THREAD_AWAKENED);
}

void MuyuCdsp::sleepWorkerMs(uint32_t ms)
{
    if (!fRt || ms == 0u || stopRequested()) return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(&fRt->pendingEvents)),
                         THREAD_UNINT, deadline);
    if (stopRequested() || __atomic_load_n(&fRt->pendingEvents, __ATOMIC_ACQUIRE) != 0u) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return;
    }
    (void)thread_block(THREAD_CONTINUE_NULL);
}

// ==================== RPMh Rail Application ====================

int MuyuCdsp::applyRailBatch(const MuyuCdspRailBatch *batch, const char *why, bool quiet)
{
    if (!fRt || !batch || batch->count == 0u) return MUYU_CDSP_OK;
    if (batch->count > MUYU_CDSP_RAIL_BATCH_MAX) return MUYU_CDSP_ERR_INVAL;

    // Sacred invariant: NEVER lower or touch shared cx.lvl / mxc.lvl on release/perf batches!
    if (!muyu_cdsp_power_batch_preserves_shared_rails(
            batch, fRt->core.board.rails.cx_addr, fRt->core.board.rails.mxc_addr)) {
        cdspLog("REFUSING rail batch (%s): shared cx/mxc preservation violated!", why ? why : "?");
        return MUYU_CDSP_ERR_PERM;
    }

    piano_rpmh_cmd cmds[MUYU_CDSP_RAIL_BATCH_MAX];
    for (uint32_t i = 0u; i < batch->count; ++i) {
        cmds[i].addr = batch->addrs[i];
        cmds[i].data = batch->vals[i];
        cmds[i].wait = 1u;
    }
    const int kr = piano_rpmh_write_batch(kRpmhStateActive, cmds, batch->count);

    // Mirror ONLY nsp.lvl (qcom,set = <0x03> in fdt.dts) into WAKE and SLEEP TCS sets so
    // idle CPU sleep transitions during post-VPU-gate bring-up never collapse nsp.lvl.
    // NEVER mirror mxc.lvl or cx.lvl into WAKE/SLEEP sets.
    int krWake = 0, krSleep = 0;
    uint32_t nspVal = 0u;
    if (kr == 0 && muyu_cdsp_extract_nsp_vote(batch,
                                              fRt->core.board.rails.nsp_addr,
                                              fRt->core.board.rails.mxc_addr,
                                              &nspVal)) {
        const piano_rpmh_cmd nspCmd = { fRt->core.board.rails.nsp_addr, nspVal, 1u };
        krWake  = piano_rpmh_write_batch(kRpmhStateWake, &nspCmd, 1u);
        krSleep = piano_rpmh_write_batch(kRpmhStateSleep, &nspCmd, 1u);
    }

    const int rc = (kr == 0) ? MUYU_CDSP_OK : (kr == 6 ? MUYU_CDSP_ERR_BUSY : MUYU_CDSP_ERR_PROTO);
    if (!quiet || rc != MUYU_CDSP_OK || krWake != 0 || krSleep != 0) {
        cdspLog("rpmh %s: op=%u count=%u kr=%d nsp_ws=%d/%d rc=%d",
                why ? why : "vote", batch->op_kind, batch->count, kr, krWake, krSleep, rc);
    }
    return rc;
}

void MuyuCdsp::applyProxyInterconnects(bool enable, const char *why, bool quiet)
{
    if (!fRt) return;
    constexpr uint32_t kBcmVoteOn      = 0x60004001u; // COMMIT | VALID | avg=1 | peak=1
    constexpr uint32_t kBcmVoteRelease = 0x40000000u; // COMMIT-only release
    constexpr uint32_t kXoVoteOn       = 3u;          // RPMH_CXO_CLK active (same as clk-rpmh bi_tcxo)

    if (enable) {
        piano_rpmh_cmd actCmds[4] = {};
        uint32_t actCount = 0u;
        piano_rpmh_cmd bcmCmds[2] = {};
        uint32_t bcmCount = 0u;
        if (fRt->bcmCo0Addr != 0u) {
            actCmds[actCount++] = { fRt->bcmCo0Addr, kBcmVoteOn, 1u };
            bcmCmds[bcmCount++] = { fRt->bcmCo0Addr, kBcmVoteOn, 1u };
        }
        if (fRt->bcmCe0Addr != 0u) {
            actCmds[actCount++] = { fRt->bcmCe0Addr, kBcmVoteOn, 1u };
            bcmCmds[bcmCount++] = { fRt->bcmCe0Addr, kBcmVoteOn, 1u };
        }
        if (fRt->arcXoAddr != 0u) {
            actCmds[actCount++] = { fRt->arcXoAddr, kXoVoteOn, 1u };
        }
        if (fRt->arcMxAddr != 0u && fRt->arcMxBootLvl != 0u) {
            actCmds[actCount++] = { fRt->arcMxAddr, fRt->arcMxBootLvl, 1u };
        }
        if (actCount == 0u) return;
        const int krAct = piano_rpmh_write_batch(kRpmhStateActive, actCmds, actCount);
        int krWake = 0, krSleep = 0;
        if (bcmCount > 0u) {
            krWake  = piano_rpmh_write_batch(kRpmhStateWake, bcmCmds, bcmCount);
            krSleep = piano_rpmh_write_batch(kRpmhStateSleep, bcmCmds, bcmCount);
            if (krAct == 0) fRt->proxyBcmsVoted = true;
        }
        if (fRt->arcXoAddr != 0u) {
            const piano_rpmh_cmd xoCmd = { fRt->arcXoAddr, kXoVoteOn, 1u };
            (void)piano_rpmh_write_batch(kRpmhStateWake, &xoCmd, 1u);
        }
        if (!quiet || krAct != 0 || krWake != 0 || krSleep != 0) {
            cdspLog("proxy-icc %s(on): act=%u(kr=%d) bcm=%u(ws=%d/%d)",
                    why ? why : "?", actCount, krAct, bcmCount, krWake, krSleep);
        }
        return;
    }

    // Release ONLY CDSP-private proxy BCMs (CO0/CE0); NEVER drop shared cx/mxc/mx/xo!
    if (!fRt->proxyBcmsVoted) return;
    fRt->proxyBcmsVoted = false;
    piano_rpmh_cmd relCmds[2] = {};
    uint32_t relCount = 0u;
    if (fRt->bcmCo0Addr != 0u) relCmds[relCount++] = { fRt->bcmCo0Addr, kBcmVoteRelease, 1u };
    if (fRt->bcmCe0Addr != 0u) relCmds[relCount++] = { fRt->bcmCe0Addr, kBcmVoteRelease, 1u };
    if (relCount == 0u) return;
    const int krAct   = piano_rpmh_write_batch(kRpmhStateActive, relCmds, relCount);
    const int krWake  = piano_rpmh_write_batch(kRpmhStateWake, relCmds, relCount);
    const int krSleep = piano_rpmh_write_batch(kRpmhStateSleep, relCmds, relCount);
    cdspLog("proxy-icc %s(off): bcm=%u kr=%d ws=%d/%d",
            why ? why : "?", relCount, krAct, krWake, krSleep);
}

// ==================== Runtime Board Resolution ====================

bool MuyuCdsp::resolveRuntimeBoard()
{
    // 1. Read AOP cmd-db (0x81c60000, 128 KiB) into a heap buffer
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(MUYU_ADSP_CMD_DB_SIZE));
    if (!db) return false;

    MmioWindow dbW{};
    bool ok = mapMmio(dbW, MUYU_ADSP_CMD_DB, MUYU_ADSP_CMD_DB_SIZE);
    if (ok) {
        for (uint64_t off = 0; off < MUYU_ADSP_CMD_DB_SIZE; off += 4u) {
            const uint32_t w = mmioRd32(dbW, off);
            memcpy(db + off, &w, 4u);
        }
        unmapMmio(dbW);
    }

    QcomRpmhResource cxRes{}, mxcRes{}, nspRes{};
    QcomRpmhResource co0Res{}, ce0Res{}, xoRes{}, mxRes{};
    uint32_t cxLvl = 0, mxcLvl = 0, nspLvl = 0, nspPerfLvl = 0, mxLvl = 0;
    if (ok) {
        ok = (qcom_cmd_db_find(db, MUYU_ADSP_CMD_DB_SIZE, MUYU_CDSP_SM8635_RAIL_CX_NAME, &cxRes) == QcomRpmhOk) &&
             (qcom_cmd_db_find(db, MUYU_ADSP_CMD_DB_SIZE, MUYU_CDSP_SM8635_RAIL_MXC_NAME, &mxcRes) == QcomRpmhOk) &&
             (qcom_cmd_db_find(db, MUYU_ADSP_CMD_DB_SIZE, MUYU_CDSP_SM8635_RAIL_NSP_NAME, &nspRes) == QcomRpmhOk);
        (void)qcom_cmd_db_find(db, MUYU_ADSP_CMD_DB_SIZE, "CO0", &co0Res);
        (void)qcom_cmd_db_find(db, MUYU_ADSP_CMD_DB_SIZE, "CE0", &ce0Res);
        (void)qcom_cmd_db_find(db, MUYU_ADSP_CMD_DB_SIZE, "xo.lvl", &xoRes);
        if (qcom_cmd_db_find(db, MUYU_ADSP_CMD_DB_SIZE, "mx.lvl", &mxRes) == QcomRpmhOk && mxRes.address != 0u) {
            (void)qcom_rpmh_level_index(&mxRes, MUYU_CDSP_SM8635_RAIL_BOOT_VLVL, &mxLvl);
        }
    }
    IOFreeData(db, MUYU_ADSP_CMD_DB_SIZE);

    if (!ok || !cxRes.address || !mxcRes.address || !nspRes.address) {
        cdspLog("cmd-db rail lookup failed (cx=%#x mxc=%#x nsp=%#x)",
                cxRes.address, mxcRes.address, nspRes.address);
        return false;
    }
    if (qcom_rpmh_level_index(&cxRes, MUYU_CDSP_SM8635_RAIL_BOOT_VLVL, &cxLvl) != QcomRpmhOk ||
        qcom_rpmh_level_index(&mxcRes, MUYU_CDSP_SM8635_RAIL_BOOT_VLVL, &mxcLvl) != QcomRpmhOk ||
        qcom_rpmh_level_index(&nspRes, MUYU_CDSP_SM8635_RAIL_BOOT_VLVL, &nspLvl) != QcomRpmhOk) {
        cdspLog("cmd-db ARC level lookup failed for vlvl=%#x", MUYU_CDSP_SM8635_RAIL_BOOT_VLVL);
        return false;
    }
    if (qcom_rpmh_level_index(&nspRes, 0x200u, &nspPerfLvl) != QcomRpmhOk || nspPerfLvl == 0u) {
        nspPerfLvl = nspLvl;
    }

    // 2. Verify PAS support via live Sm8750ScmPasIsSupported under Sm8750ScmLock
    int cdspSupp = 0, dtbSupp = 0;
    uint32_t dtbPasId = bootArgU32("muyu-cdsp-dtb-pas", 0u);
    Sm8750SmcResult r{};
    if (Sm8750ScmPasIsSupported(&fRt->scm, MUYU_CDSP_SM8635_PAS_ID, &cdspSupp, &r) != Sm8750ScmOk || !cdspSupp) {
        cdspLog("PAS_IS_SUPPORTED(%u) unsupported or failed (x0=%lld x1=%#llx)",
                MUYU_CDSP_SM8635_PAS_ID, static_cast<long long>(r.x0), static_cast<unsigned long long>(r.x1));
        return false;
    }

    if (dtbPasId != 0u) {
        if (Sm8750ScmPasIsSupported(&fRt->scm, dtbPasId, &dtbSupp, &r) != Sm8750ScmOk || !dtbSupp) {
            cdspLog("PAS_IS_SUPPORTED(%u override) failed", dtbPasId);
            return false;
        }
    } else {
        // Probe expected CDSP DTB PAS 37 (0x25) first; fallback to 36 (0x24) only if 37 unsupported.
        if (Sm8750ScmPasIsSupported(&fRt->scm, MUYU_CDSP_SM8635_DTB_PAS_ID, &dtbSupp, &r) == Sm8750ScmOk && dtbSupp) {
            dtbPasId = MUYU_CDSP_SM8635_DTB_PAS_ID;
        } else if (Sm8750ScmPasIsSupported(&fRt->scm, MUYU_CDSP_SM8635_DTB_PAS_ALT_ID, &dtbSupp, &r) == Sm8750ScmOk && dtbSupp) {
            dtbPasId = MUYU_CDSP_SM8635_DTB_PAS_ALT_ID;
        } else {
            cdspLog("PAS_IS_SUPPORTED for CDSP DTB (37/36) unsupported");
            return false;
        }
    }

    IOLockLock(fLock);
    fRt->core.board.pas_cdsp           = MUYU_CDSP_SM8635_PAS_ID;
    fRt->core.board.pas_cdsp_dtb       = dtbPasId;
    fRt->core.board.rails.cx_addr      = cxRes.address;
    fRt->core.board.rails.mxc_addr     = mxcRes.address;
    fRt->core.board.rails.nsp_addr     = nspRes.address;
    fRt->core.board.rails.cx_boot_lvl  = cxLvl;
    fRt->core.board.rails.mxc_boot_lvl = mxcLvl;
    fRt->core.board.rails.nsp_boot_lvl = nspLvl;
    fRt->core.board.rails.nsp_perf_lvl = nspPerfLvl;
    fRt->bcmCo0Addr                    = co0Res.address;
    fRt->bcmCe0Addr                    = ce0Res.address;
    fRt->arcXoAddr                     = xoRes.address;
    fRt->arcMxAddr                     = mxRes.address;
    fRt->arcMxBootLvl                  = mxLvl;
    snprintf(fRt->diagRails, sizeof(fRt->diagRails),
             "pas=%u/%u cx=%#x(%u) mxc=%#x(%u) nsp=%#x(%u/%u) co0=%#x ce0=%#x xo=%#x mx=%#x(%u)",
             MUYU_CDSP_SM8635_PAS_ID, dtbPasId,
             cxRes.address, cxLvl, mxcRes.address, mxcLvl,
             nspRes.address, nspLvl, nspPerfLvl,
             co0Res.address, ce0Res.address, xoRes.address, mxRes.address, mxLvl);
    const bool valid = muyu_cdsp_board_is_configured(&fRt->core.board);
    IOLockUnlock(fLock);

    cdspLog("runtime board resolved: %s valid=%u", fRt->diagRails, valid ? 1u : 0u);
    return valid;
}

// ==================== VPU-Ready Gate ====================

bool MuyuCdsp::waitVpuReadyGate(MuyuCdspRailBatch *outStartupRails)
{
    muyu_cdsp_rail_batch_clear(outStartupRails);
    const uint64_t t0 = nowMs();

    if (fRt->bootCfg.skip_vpu_gate) {
        IOLockLock(fLock);
        int rc = muyu_cdsp_core_start(&fRt->core, t0, 1u, 1000u, 1u);
        if (rc == MUYU_CDSP_OK) {
            MuyuCdspVpuSnapshot s1{};
            s1.now_ms = t0 + 1u;
            s1.vpu_ready = 1u;
            rc = muyu_cdsp_core_poll_vpu(&fRt->core, &s1, outStartupRails);
        }
        if (rc == MUYU_CDSP_OK && fRt->core.boot_state == MuyuCdspBootWaitingVpu) {
            MuyuCdspVpuSnapshot s2{};
            s2.now_ms = t0 + 2u;
            s2.vpu_ready = 1u;
            rc = muyu_cdsp_core_poll_vpu(&fRt->core, &s2, outStartupRails);
        }
        const bool passed = (rc == MUYU_CDSP_OK && fRt->core.boot_state == MuyuCdspBootPasAuth);
        IOLockUnlock(fLock);
        cdspLog("VPU-ready gate bypassed by muyu-cdsp-skip-vpu-gate=1 (passed=%u)", passed ? 1u : 0u);
        return passed;
    }

    IOLockLock(fLock);
    const int startRc = muyu_cdsp_core_start(
        &fRt->core, t0,
        fRt->bootCfg.vpu_settle_ms,
        fRt->bootCfg.vpu_timeout_ms,
        fRt->bootCfg.vpu_stable_ms);
    IOLockUnlock(fLock);
    if (startRc != MUYU_CDSP_OK) return false;
    publishDiagnostics();

    char bringupStr[240];
    char errStr[160];
    while (!stopRequested()) {
        (void)readPianoVideoProperties(getProvider(), bringupStr, sizeof(bringupStr), errStr, sizeof(errStr));
        MuyuCdspVpuSnapshot snap{};
        muyu_cdsp_parse_vpu_properties(bringupStr, errStr, nowMs(), &snap);

        IOLockLock(fLock);
        const int rc = muyu_cdsp_core_poll_vpu(&fRt->core, &snap, outStartupRails);
        const MuyuCdspBootState st = fRt->core.boot_state;
        IOLockUnlock(fLock);

        if (rc != MUYU_CDSP_OK) {
            cdspLog("VPU-ready gate FAILED CLOSED (rc=%d state=%u bringup='%s' err='%s')",
                    rc, static_cast<unsigned>(st), bringupStr, errStr);
            return false;
        }
        if (st == MuyuCdspBootPasAuth) {
            cdspLog("VPU-ready gate PASSED (bringup='%s')", bringupStr);
            return true;
        }
        sleepWorkerMs(250u);
    }
    return false;
}

// ==================== AOSS QMP load_state ====================

bool MuyuCdsp::setQmpLoadState(bool on, const char *why)
{
    if (!fRt) return false;
    const char *msg = on ? MUYU_CDSP_QMP_LOAD_STATE_ON : MUYU_CDSP_QMP_LOAD_STATE_OFF;
    const uint32_t msgLen = static_cast<uint32_t>(strlen(msg));

    if (on) {
        if (fRt->qmpLoadStateOn) return true;
        int rc = -19;
        // If muyu-cdsp-skip-vpu-gate=1 races with MuyuAdspCore early boot, wait boundedly
        // (up to 5 s) for ADSP's AOSS QMP / IPCC doorbells to come online.
        const uint64_t deadline = nowMs() + 5000ULL;
        while (!stopRequested()) {
            rc = muyu_adsp_qmp_send(msg, msgLen);
            if (rc != -19 || nowMs() >= deadline) break;
            sleepWorkerMs(100u);
        }
        cdspLog("qmp %s: load_state=on rc=%d", why ? why : "?", rc);
        if (rc == 0) {
            fRt->qmpLoadStateOn = true;
            fRt->qmpOnMs = nowMs();
            return true;
        }
        return false;
    }

    if (!fRt->qmpLoadStateOn) return true;
    fRt->qmpLoadStateOn = false;
    const int rc = muyu_adsp_qmp_send(msg, msgLen);
    cdspLog("qmp %s: load_state=off rc=%d", why ? why : "?", rc);
    return rc == 0;
}

// ==================== Global Sync Region Hypervisor Assignment ====================

void MuyuCdsp::assignGlobalSyncRegion()
{
    if (!fRt || fRt->globalSyncDone) return;
    const uint64_t pa = fRt->core.board.global_sync_pa;
    const uint64_t sz = fRt->core.board.global_sync_size;
    if (pa == 0ULL || sz == 0ULL) return;
    if (pmap_valid_address(pa)) {
        cdspLog("refusing global_sync MP_ASSIGN on XNU-managed page %#llx",
                static_cast<unsigned long long>(pa));
        fRt->globalSyncRc = MUYU_CDSP_ERR_PERM;
        return;
    }

    // Matches Linux qcom_q6v5_pas.c sm8650_cdsp_resource (.region_assign_idx=2,
    // .region_assign_shared=true, .region_assign_vmid=QCOM_SCM_VMID_CDSP) and
    // fdt.dts remoteproc-cdsp@32300000 global-sync-mem-reg = <global_sync_region@82600000>.
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
        kSmmuGranule,
        0xFFFFFFFFFFFFF000ULL);
    if (!desc || desc->prepare() != kIOReturnSuccess) {
        if (desc) desc->release();
        fRt->globalSyncRc = MUYU_CDSP_ERR_NOMEM;
        cdspLog("global_sync assign: failed to allocate DMA descriptor");
        return;
    }

    void *va = desc->getBytesNoCopy();
    const uint64_t bufPhys = desc->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    const Sm8750ScmVmPerm dst[2] = {
        { Sm8750ScmVmidHlos, Sm8750ScmPermRw },
        { Sm8750ScmVmidCdsp, Sm8750ScmPermRw },
    };
    if (!va || bufPhys == 0ULL ||
        Sm8750ScmPackAssignMem(va, bufPhys, pa, sz, Sm8750ScmVmidHlos, dst, 2u) != 0) {
        desc->complete();
        desc->release();
        fRt->globalSyncRc = MUYU_CDSP_ERR_INVAL;
        cdspLog("global_sync assign: pack failed (bufPhys=%#llx)",
                static_cast<unsigned long long>(bufPhys));
        return;
    }
    cleanToPoc(va, Sm8750ScmAssignBufBytes);

    Sm8750SmcResult r{};
    const Sm8750ScmStatus st = Sm8750ScmMpAssign(&fRt->scm, bufPhys, &r);
    desc->complete();
    desc->release();

    fRt->globalSyncDone = (st == Sm8750ScmOk);
    fRt->globalSyncRc   = (st == Sm8750ScmOk) ? 0 : -static_cast<int32_t>(st);
    cdspLog("global_sync MP_ASSIGN(%#llx + %#llx, HLOS->HLOS+CDSP): status=%d x0=%lld x1=%#llx",
            static_cast<unsigned long long>(pa), static_cast<unsigned long long>(sz),
            static_cast<int>(st), static_cast<long long>(r.x0),
            static_cast<unsigned long long>(r.x1));
}

// ==================== PAS Firmware Load & Auth ====================

bool MuyuCdsp::runPasBringup(int32_t *outDtbRc, int32_t *outCdspRc, const MuyuCdspRailBatch *reassertRails)
{
    *outDtbRc  = MUYU_CDSP_ERR_NOENT;
    *outCdspRc = MUYU_CDSP_ERR_NOENT;

    auto *fwSrc  = static_cast<CdspFwSource *>(IOMallocData(sizeof(CdspFwSource)));
    auto *dtbImg = static_cast<CdspImage *>(IOMallocData(sizeof(CdspImage)));
    auto *cdspImg = static_cast<CdspImage *>(IOMallocData(sizeof(CdspImage)));
    if (!fwSrc || !dtbImg || !cdspImg) {
        if (fwSrc) IOFreeData(fwSrc, sizeof(CdspFwSource));
        if (dtbImg) IOFreeData(dtbImg, sizeof(CdspImage));
        if (cdspImg) IOFreeData(cdspImg, sizeof(CdspImage));
        *outDtbRc = MUYU_CDSP_ERR_NOMEM;
        return false;
    }
    memset(fwSrc, 0, sizeof(CdspFwSource));
    memset(dtbImg, 0, sizeof(CdspImage));
    memset(cdspImg, 0, sizeof(CdspImage));

    int rc = openFwSource(fwSrc, fRt->bootCfg.fw_path);
    if (rc == MUYU_CDSP_OK) {
        rc = openCdspImage(fwSrc, "cdsp_dtb", dtbImg);
        *outDtbRc = rc;
    }
    if (rc == MUYU_CDSP_OK) {
        rc = openCdspImage(fwSrc, "cdsp", cdspImg);
        *outCdspRc = rc;
    }
    if (rc != MUYU_CDSP_OK && !muyu_cdsp_str_starts_with(fRt->bootCfg.fw_path, "modem:")) {
        closeFwSource(fwSrc);
        memset(dtbImg, 0, sizeof(CdspImage));
        memset(cdspImg, 0, sizeof(CdspImage));
        cdspLog("'%s' unavailable (rc=%d); falling back to UFS modem_a/modem_b /image",
                fRt->bootCfg.fw_path, rc);
        rc = openFwSource(fwSrc, "modem:");
        if (rc == MUYU_CDSP_OK) {
            rc = openCdspImage(fwSrc, "cdsp_dtb", dtbImg);
            *outDtbRc = rc;
        }
        if (rc == MUYU_CDSP_OK) {
            rc = openCdspImage(fwSrc, "cdsp", cdspImg);
            *outCdspRc = rc;
        }
    }

    if (rc == MUYU_CDSP_OK) {
        // Re-assert startup proxy rails right after UFS image open (immediately before PAS)
        // so MuyuBusDcvs idle transitions during UFS I/O cannot leave cx.lvl below 0x180 NOM.
        if (reassertRails && reassertRails->count > 0u) {
            (void)applyRailBatch(reassertRails, "pre-pas-refresh", true);
        }
        applyProxyInterconnects(true, "pre-pas", true);
        PasBringupCtx pctx = { fRt, dtbImg, cdspImg };
        MuyuCdspPasOps ops{};
        ops.ctx                = &pctx;
        ops.scm_lock           = pasOpsLock;
        ops.scm_unlock         = pasOpsUnlock;
        ops.prepare_dtb        = pasOpsPrepareDtb;
        ops.load_dtb_segments  = pasOpsLoadDtb;
        ops.prepare_cdsp       = pasOpsPrepareCdsp;
        ops.load_cdsp_segments = pasOpsLoadCdsp;
        ops.pas_init_image     = pasOpsInitImage;
        ops.pas_mem_setup      = pasOpsMemSetup;
        ops.pas_auth_and_reset = pasOpsAuthAndReset;
        ops.pas_shutdown       = pasOpsShutdown;

        MuyuCdspPasOutcome outcome{};
        rc = muyu_cdsp_run_pas_bringup(&fRt->core.board, &ops, &outcome);
        *outDtbRc  = outcome.dtb_rc;
        *outCdspRc = outcome.cdsp_rc;
        if (rc == MUYU_CDSP_OK) {
            fRt->pasDoneMs = nowMs();
        }
        const uint64_t dtbSpan  = dtbImg->mdt.relocatable
                                ? qcom_mdt_span(&dtbImg->mdt)
                                : (dtbImg->mdt.max_address - dtbImg->mdt.min_address);
        const uint64_t cdspSpan = cdspImg->mdt.relocatable
                                ? qcom_mdt_span(&cdspImg->mdt)
                                : (cdspImg->mdt.max_address - cdspImg->mdt.min_address);
        IOLockLock(fLock);
        fRt->ownDtb    = outcome.own_dtb;
        fRt->ownCdsp   = outcome.own_cdsp;
        fRt->pasDtbRc  = outcome.dtb_rc;
        fRt->pasCdspRc = outcome.cdsp_rc;
        snprintf(fRt->diagPas, sizeof(fRt->diagPas),
                 "dtb=%lluB/s%u/r%u/sp%#llx(rc=%d) cdsp=%lluB/s%u/r%u/sp%#llx(rc=%d) gsync=%u(%d)",
                 static_cast<unsigned long long>(dtbImg->fileSize), dtbImg->mdt.count,
                 dtbImg->mdt.relocatable, static_cast<unsigned long long>(dtbSpan), outcome.dtb_rc,
                 static_cast<unsigned long long>(cdspImg->fileSize), cdspImg->mdt.count,
                 cdspImg->mdt.relocatable, static_cast<unsigned long long>(cdspSpan), outcome.cdsp_rc,
                 fRt->globalSyncDone ? 1u : 0u, fRt->globalSyncRc);
        IOLockUnlock(fLock);
        cdspLog("PAS bring-up rc=%d dtb_rc=%d cdsp_rc=%d own=%u/%u rollback=%u",
                rc, outcome.dtb_rc, outcome.cdsp_rc,
                outcome.own_dtb, outcome.own_cdsp, outcome.rolled_back);
    } else {
        IOLockLock(fLock);
        fRt->pasDtbRc  = *outDtbRc;
        fRt->pasCdspRc = *outCdspRc;
        IOLockUnlock(fLock);
        cdspLog("firmware open failed for '%s' (rc=%d dtb=%d cdsp=%d)",
                fRt->bootCfg.fw_path, rc, *outDtbRc, *outCdspRc);
    }

    releaseCdspImage(cdspImg);
    releaseCdspImage(dtbImg);
    closeFwSource(fwSrc);
    IOFreeData(cdspImg, sizeof(CdspImage));
    IOFreeData(dtbImg, sizeof(CdspImage));
    IOFreeData(fwSrc, sizeof(CdspFwSource));
    return rc == MUYU_CDSP_OK;
}

// ==================== Compute SMMU Stage-1 Setup & Page Mapping ====================

bool MuyuCdsp::setupComputeSmmu()
{
    if (!mapMmio(fRt->smmuW, fRt->core.board.apps_smmu_pa, fRt->core.board.apps_smmu_size)) {
        cdspLog("failed to map APPS SMMU %#llx", static_cast<unsigned long long>(fRt->core.board.apps_smmu_pa));
        return false;
    }

    Sm8750AppsSmmuGuard guard(MUYU_CDSP_SMMU_LOCK_TAG);
    if (!guard.held) {
        cdspLog("timed out acquiring Sm8750AppsSmmuGuard");
        return false;
    }

    const uint32_t scr0 = mmioRd32(fRt->smmuW, kSmmuScr0);
    const uint32_t idr0 = mmioRd32(fRt->smmuW, kSmmuIdr0);
    const uint32_t idr1 = mmioRd32(fRt->smmuW, kSmmuIdr1);
    const uint32_t idr2 = mmioRd32(fRt->smmuW, kSmmuIdr2);
    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) || (scr0 & (1u << 3))) {
        cdspLog("unsupported SMMU capabilities (scr0=%#x idr0=%#x idr2=%#x)", scr0, idr0, idr2);
        return false;
    }

    uint32_t groups = idr0 & 0xFFu;
    if (groups > 128u) groups = 128u;
    const uint32_t banks = idr1 & 0xFFu;
    const uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if ((idr1 >> 31) || groups < fRt->core.board.compute_cb_count || banks < 2u || banks > 128u ||
        pages > 128u || static_cast<uint64_t>(pages + banks) * kSmmuGranule > fRt->core.board.apps_smmu_size) {
        cdspLog("unsupported SMMU geometry (groups=%u banks=%u pages=%u)", groups, banks, pages);
        return false;
    }
    const uint32_t oas = (idr2 >> 4) & 0xFu;
    fRt->smmuGroups = groups;
    fRt->smmuBanks  = banks;
    fRt->smmuPages  = pages;
    fRt->smmuPasize = (oas > 5u) ? 5u : oas;

    uint64_t usedBanks[2] = { 0, 0 };
    uint64_t usedSlots[2] = { 0, 0 };
    for (uint32_t i = 0; i < groups; ++i) {
        const uint32_t smr = mmioRd32(fRt->smmuW, kSmmuSmrBase + 4u * i);
        if (!(smr & 0x80000000u)) continue;
        usedSlots[i / 64u] |= 1ULL << (i % 64u);
        const uint32_t s2cr = mmioRd32(fRt->smmuW, kSmmuS2crBase + 4u * i);
        if (((s2cr >> 16) & 3u) == 0u && (s2cr & 0xFFu) < banks) {
            const uint32_t b = s2cr & 0x7Fu;
            usedBanks[b / 64u] |= 1ULL << (b % 64u);
        }
    }

    uint32_t programmedCount = 0;
    uint32_t skippedPreExisting = 0;
    uint32_t clearedFsrCount = 0;
    for (uint32_t idx = 0; idx < fRt->core.board.compute_cb_count; ++idx) {
        const MuyuCdspComputeCbSpec &spec = fRt->core.board.compute_cbs[idx];
        if (spec.sid == MUYU_CDSP_SM8635_SECURE_CB9_SID || spec.sid == 0u) continue;

        // Guard against duplicate SMR matches (SMMU GFSR.MULTI): never install a second SMR
        // if an existing valid SMR already covers spec.sid.
        bool alreadyCovered = false;
        for (uint32_t s = 0; s < groups; ++s) {
            const uint32_t existingSmr = mmioRd32(fRt->smmuW, kSmmuSmrBase + 4u * s);
            if (muyu_cdsp_smmu_smr_covers(existingSmr, spec.sid)) {
                cdspLog("compute CB[%u] (sid=%#x): already covered by SMR[%u]=%#x; skipping duplicate",
                        idx, spec.sid, s, existingSmr);
                alreadyCovered = true;
                skippedPreExisting++;
                break;
            }
        }
        if (alreadyCovered) continue;

        SmmuCbHw &hw = fRt->smmuCbs[idx];
        hw.sid      = spec.sid;
        hw.cbReg    = spec.cb_reg;
        hw.actlr    = spec.actlr;
        hw.coherent = spec.dma_coherent;

        // Pick a free SMR slot (searching downward from groups-1 to avoid colliding with low-slot drivers)
        uint32_t slot = UINT32_MAX;
        for (uint32_t s = groups; s-- > 0u;) {
            if (!((usedSlots[s / 64u] >> (s % 64u)) & 1ULL)) {
                slot = s;
                break;
            }
        }
        // Pick a free CB bank (searching downward from banks-2)
        uint32_t bank = UINT32_MAX;
        for (uint32_t b = banks - 1u; b-- > 0u;) {
            if ((usedBanks[b / 64u] >> (b % 64u)) & 1ULL) continue;
            const uint32_t cbOff = (pages + b) * kSmmuGranule;
            if (mmioRd32(fRt->smmuW, cbOff + kCbSctlr) & 1u) continue;
            bank = b;
            break;
        }
        if (slot == UINT32_MAX || bank == UINT32_MAX || !allocPtPage(&hw.l1, 0u)) {
            cdspLog("compute CB[%u] (sid=%#x): no free SMMU slot/bank or L1 PT", idx, spec.sid);
            break;
        }

        const uint32_t cbOff = (pages + bank) * kSmmuGranule;
        mmioWr32(fRt->smmuW, cbOff + kCbSctlr, 0u);
        mmioWr32(fRt->smmuW, kSmmuCba2rBase + 4u * bank, 1u); // VA64
        mmioWr32(fRt->smmuW, kSmmuCbarBase + 4u * bank, kCbCbarStage1);
        if (spec.actlr != 0u) {
            mmioWr32(fRt->smmuW, cbOff + kCbActlr, spec.actlr);
        }
        mmioWr32(fRt->smmuW, cbOff + kCbTcr2, fRt->smmuPasize | (7u << 15));
        mmioWr32(fRt->smmuW, cbOff + kCbTcr, kCbTcr32);
        mmioWr32(fRt->smmuW, cbOff + kCbTtbr0Lo, static_cast<uint32_t>(hw.l1.pa & 0xFFFFFFFFULL));
        mmioWr32(fRt->smmuW, cbOff + kCbTtbr0Hi,
                 static_cast<uint32_t>(hw.l1.pa >> 32) | ((bank & 0xFFu) << 16));
        mmioWr32(fRt->smmuW, cbOff + kCbTtbr1Lo, 0u);
        mmioWr32(fRt->smmuW, cbOff + kCbTtbr1Hi, 0u);
        mmioWr32(fRt->smmuW, cbOff + kCbMair0, kCbMair0Val);
        mmioWr32(fRt->smmuW, cbOff + kCbMair1, 0u);
        const uint32_t faults = mmioRd32(fRt->smmuW, cbOff + kCbFsr) & muyu_cdsp_smmu_fsr_clear_mask();
        if (faults) {
            mmioWr32(fRt->smmuW, cbOff + kCbFsr, faults);
            clearedFsrCount++;
        }
        mmioWr32(fRt->smmuW, cbOff + kCbTlbiAll, 0xFFFFFFFFu);
        mmioWr32(fRt->smmuW, cbOff + kCbTlbSync, 0xFFFFFFFFu);
        for (unsigned p = 0; p < kSmmuSyncPolls && (mmioRd32(fRt->smmuW, cbOff + kCbTlbStat) & 1u); ++p) {
            IODelay(1);
        }
        mmioWr32(fRt->smmuW, cbOff + kCbSctlr, kCbSctlrStage1);
        mmioWr32(fRt->smmuW, kSmmuS2crBase + 4u * slot, bank);
        mmioWr32(fRt->smmuW, kSmmuSmrBase + 4u * slot, 0x80000000u | static_cast<uint32_t>(spec.sid));

        usedSlots[slot / 64u] |= 1ULL << (slot % 64u);
        usedBanks[bank / 64u] |= 1ULL << (bank % 64u);
        hw.smrSlot    = slot;
        hw.bank       = bank;
        hw.programmed = true;
        programmedCount++;
    }

    if (programmedCount > 0u) {
        mmioWr32(fRt->smmuW, kSmmuTlbiAllNsnh, 0xFFFFFFFFu);
        mmioWr32(fRt->smmuW, kSmmuTlbGsync, 0xFFFFFFFFu);
        for (unsigned p = 0; p < kSmmuSyncPolls && (mmioRd32(fRt->smmuW, kSmmuTlbGstatus) & 1u); ++p) {
            IODelay(1);
        }
    }

    // mapPagesOnCb takes this same non-recursive guard for each TLB sync.
    guard.release();
    cdspLog("compute SMMU initialized: %u/%u unpriv CBs programmed (skipped=%u, cleared_fsr=%u, secure cb9 excluded)",
            programmedCount, fRt->core.board.compute_cb_count, skippedPreExisting, clearedFsrCount);
    if (programmedCount > 0u && fRt->ctrlDesc && fRt->ctrlIova32 != 0u) {
        for (uint32_t i = 0; i < fRt->core.board.compute_cb_count; ++i) {
            if (!fRt->smmuCbs[i].programmed) continue;
            const int mrc = mapPagesOnCb(fRt->smmuCbs[i].cbReg,
                                         fRt->ctrlIova32,
                                         fRt->ctrlDesc,
                                         kCtrlStorageBytes,
                                         fRt->smmuCbs[i].coherent != 0u);
            if (mrc != MUYU_CDSP_OK) {
                cdspLog("failed to map control buffer on CB reg=%u (rc=%d)",
                        fRt->smmuCbs[i].cbReg, mrc);
                teardownComputeSmmu();
                return false;
            }
        }
    }
    return programmedCount > 0u;
}

void MuyuCdsp::teardownComputeSmmu()
{
    if (!fRt) return;
    if (fRt->smmuW.va) {
        Sm8750AppsSmmuGuard guard(MUYU_CDSP_SMMU_LOCK_TAG);
        bool any = false;
        for (uint32_t i = 0; i < MUYU_CDSP_MAX_COMPUTE_CBS; ++i) {
            SmmuCbHw &hw = fRt->smmuCbs[i];
            if (!hw.programmed) continue;
            if (guard.held) {
                mmioWr32(fRt->smmuW, kSmmuSmrBase + 4u * hw.smrSlot, 0u);
                mmioWr32(fRt->smmuW, kSmmuS2crBase + 4u * hw.smrSlot, (2u << 16)); // fault
                const uint32_t cbOff = (fRt->smmuPages + hw.bank) * kSmmuGranule;
                mmioWr32(fRt->smmuW, cbOff + kCbSctlr, 0u);
                any = true;
            }
            hw.programmed = false;
        }
        if (guard.held && any) {
            mmioWr32(fRt->smmuW, kSmmuTlbiAllNsnh, 0xFFFFFFFFu);
            mmioWr32(fRt->smmuW, kSmmuTlbGsync, 0xFFFFFFFFu);
            for (unsigned p = 0; p < kSmmuSyncPolls && (mmioRd32(fRt->smmuW, kSmmuTlbGstatus) & 1u); ++p) {
                IODelay(1);
            }
        }
        unmapMmio(fRt->smmuW);
    }

    for (uint32_t i = 0; i < MUYU_CDSP_MAX_COMPUTE_CBS; ++i) {
        SmmuCbHw &hw = fRt->smmuCbs[i];
        for (uint32_t j = 0; j < kMaxL3TablesPerCb; ++j) freePtPage(&hw.l3[j]);
        for (uint32_t j = 0; j < kMaxL2TablesPerCb; ++j) freePtPage(&hw.l2[j]);
        freePtPage(&hw.l1);
    }
}

int MuyuCdsp::mapPagesOnCb(uint32_t cbReg, uint32_t iova32, IOMemoryDescriptor *desc,
                           uint64_t alignedSize, bool coherent)
{
    if (!fRt || !desc || alignedSize == 0u || (alignedSize & 0xFFFULL) != 0ULL) {
        return MUYU_CDSP_ERR_INVAL;
    }
    SmmuCbHw *hw = nullptr;
    for (uint32_t i = 0; i < MUYU_CDSP_MAX_COMPUTE_CBS; ++i) {
        if (fRt->smmuCbs[i].programmed && fRt->smmuCbs[i].cbReg == cbReg) {
            hw = &fRt->smmuCbs[i];
            break;
        }
    }
    if (!hw || !hw->l1.va) return MUYU_CDSP_ERR_BAD_STATE;

    const uint64_t pageAttr = muyu_cdsp_smmu_page_attr(
        coherent ? MuyuCdspDmaCoherent : MuyuCdspDmaNonCoherent);

    uint64_t offset = 0;
    while (offset < alignedSize) {
        IOByteCount segLen = 0;
        const addr64_t pa = desc->getPhysicalSegment(offset, &segLen, kIOMemoryMapperNone);
        if (pa == 0ULL || segLen == 0u) {
            unmapPagesOnCb(cbReg, iova32, offset);
            return MUYU_CDSP_ERR_NOMEM;
        }
        const uint64_t step = (segLen > (alignedSize - offset)) ? (alignedSize - offset) : segLen;
        for (uint64_t sub = 0; sub < step; sub += kSmmuGranule) {
            const uint32_t va = iova32 + static_cast<uint32_t>(offset + sub);
            const uint32_t l1Idx = (va >> 30) & 3u;
            const uint32_t l2Idx = (va >> 21) & 0x1FFu;
            const uint32_t l3Idx = (va >> 12) & 0x1FFu;
            const uint32_t l3Key = (l1Idx << 9) | l2Idx;

            SmmuPtPage *l2 = &hw->l2[l1Idx];
            if (!l2->va) {
                if (!allocPtPage(l2, l1Idx)) {
                    unmapPagesOnCb(cbReg, iova32, offset + sub);
                    return MUYU_CDSP_ERR_NOMEM;
                }
                hw->l1.va[l1Idx] = (l2->pa & ~0xFFFULL) | 0x3ULL;
                cleanToPoc(&hw->l1.va[l1Idx], sizeof(uint64_t));
            }

            SmmuPtPage *l3 = nullptr;
            for (uint32_t k = 0; k < kMaxL3TablesPerCb; ++k) {
                if (hw->l3[k].va && hw->l3[k].indexKey == l3Key) {
                    l3 = &hw->l3[k];
                    break;
                }
            }
            if (!l3) {
                for (uint32_t k = 0; k < kMaxL3TablesPerCb; ++k) {
                    if (!hw->l3[k].va) {
                        if (!allocPtPage(&hw->l3[k], l3Key)) {
                            unmapPagesOnCb(cbReg, iova32, offset + sub);
                            return MUYU_CDSP_ERR_NOMEM;
                        }
                        l3 = &hw->l3[k];
                        l2->va[l2Idx] = (l3->pa & ~0xFFFULL) | 0x3ULL;
                        cleanToPoc(&l2->va[l2Idx], sizeof(uint64_t));
                        break;
                    }
                }
            }
            if (!l3) {
                unmapPagesOnCb(cbReg, iova32, offset + sub);
                return MUYU_CDSP_ERR_NOMEM;
            }

            l3->va[l3Idx] = ((pa + sub) & ~0xFFFULL) | pageAttr;
            cleanToPoc(&l3->va[l3Idx], sizeof(uint64_t));
        }
        offset += step;
    }

    if (fRt->smmuW.va) {
        Sm8750AppsSmmuGuard guard(MUYU_CDSP_SMMU_LOCK_TAG);
        if (guard.held) {
            const uint32_t cbOff = (fRt->smmuPages + hw->bank) * kSmmuGranule;
            mmioWr32(fRt->smmuW, cbOff + kCbTlbiAll, 0xFFFFFFFFu);
            mmioWr32(fRt->smmuW, cbOff + kCbTlbSync, 0xFFFFFFFFu);
            for (unsigned p = 0; p < kSmmuSyncPolls && (mmioRd32(fRt->smmuW, cbOff + kCbTlbStat) & 1u); ++p) {
                IODelay(1);
            }
        }
    }
    return MUYU_CDSP_OK;
}

void MuyuCdsp::unmapPagesOnCb(uint32_t cbReg, uint32_t iova32, uint64_t alignedSize)
{
    if (!fRt || alignedSize == 0u) return;
    SmmuCbHw *hw = nullptr;
    for (uint32_t i = 0; i < MUYU_CDSP_MAX_COMPUTE_CBS; ++i) {
        if (fRt->smmuCbs[i].programmed && fRt->smmuCbs[i].cbReg == cbReg) {
            hw = &fRt->smmuCbs[i];
            break;
        }
    }
    if (!hw) return;

    for (uint64_t off = 0; off < alignedSize; off += kSmmuGranule) {
        const uint32_t va    = iova32 + static_cast<uint32_t>(off);
        const uint32_t l1Idx = (va >> 30) & 3u;
        const uint32_t l2Idx = (va >> 21) & 0x1FFu;
        const uint32_t l3Idx = (va >> 12) & 0x1FFu;
        const uint32_t l3Key = (l1Idx << 9) | l2Idx;
        for (uint32_t k = 0; k < kMaxL3TablesPerCb; ++k) {
            if (hw->l3[k].va && hw->l3[k].indexKey == l3Key) {
                hw->l3[k].va[l3Idx] = 0ULL;
                cleanToPoc(&hw->l3[k].va[l3Idx], sizeof(uint64_t));
                break;
            }
        }
    }
    if (fRt->smmuW.va) {
        Sm8750AppsSmmuGuard guard(MUYU_CDSP_SMMU_LOCK_TAG);
        if (guard.held) {
            const uint32_t cbOff = (fRt->smmuPages + hw->bank) * kSmmuGranule;
            mmioWr32(fRt->smmuW, cbOff + kCbTlbiAll, 0xFFFFFFFFu);
            mmioWr32(fRt->smmuW, cbOff + kCbTlbSync, 0xFFFFFFFFu);
            for (unsigned p = 0; p < kSmmuSyncPolls && (mmioRd32(fRt->smmuW, cbOff + kCbTlbStat) & 1u); ++p) {
                IODelay(1);
            }
        }
    }
}

// ==================== IPC / SMEM / SMP2P / GLINK ====================

bool MuyuCdsp::setupSmp2pAndIpcc()
{
    if (!mapMmio(fRt->smemW, MUYU_ADSP_SMEM, MUYU_ADSP_SMEM_SIZE) ||
        !mapMmio(fRt->mutexW, MUYU_ADSP_MUTEX, 0x1000u)) {
        cdspLog("failed to map SMEM / TCSR mutex");
        return false;
    }
    fRt->smem.base = fRt->smemW.va;
    fRt->smem.size = MUYU_ADSP_SMEM_SIZE;

    if (qcom_smem_partition(&fRt->smem, QCOM_SMEM_HOST_APPS,
                            static_cast<uint16_t>(fRt->core.board.remote_pid),
                            &fRt->smemPart) != QcomSmemOk) {
        cdspLog("SMEM partition (0, %u) not found", fRt->core.board.remote_pid);
        return false;
    }
    fRt->haveSmemPart = true;

    // Register IPCC SPI 229 client demux with MuyuAdspCore (client=6, signals 0=GLINK & 2=SMP2P)
    const uint32_t sigMask = (1u << fRt->core.board.ipcc_sig_glink) |
                             (1u << fRt->core.board.ipcc_sig_smp2p);
    const int ipccRc = muyu_adsp_ipcc_register_client(
        fRt->core.board.ipcc_client_id, sigMask, cdspIpccIrqCallback, fRt);
    if (ipccRc != 0) {
        cdspLog("muyu_adsp_ipcc_register_client(client=%u, mask=%#x) failed: %d",
                fRt->core.board.ipcc_client_id, sigMask, ipccRc);
        return false;
    }
    fRt->ipccRegistered = true;

    // Allocate ONLY outbound SMP2P item (432) before PAS (matching MuyuAdspGlink.cpp coldStart()).
    // GLINK items 478/479 are deferred to setupGlinkTransport() after PAS auth_and_reset.
    if (!lockSmemHw(fRt->mutexW)) {
        cdspLog("failed to acquire SMEM hw mutex for SMP2P out");
        return false;
    }
    const int allocRc = qcom_smem_alloc(
        &fRt->smem, &fRt->smemPart,
        static_cast<uint16_t>(fRt->core.board.smem_smp2p_out_item),
        QCOM_SMP2P_ITEM_BYTES);
    unlockSmemHw(fRt->mutexW);
    uint32_t smpOff = 0, smpOutSz = 0;
    if ((allocRc != QcomSmemOk && allocRc != QcomSmemExists) ||
        qcom_smem_find(&fRt->smem, &fRt->smemPart,
                       static_cast<uint16_t>(fRt->core.board.smem_smp2p_out_item),
                       &smpOff, &smpOutSz) != QcomSmemOk ||
        smpOutSz < QCOM_SMP2P_ITEM_BYTES) {
        cdspLog("SMEM SMP2P out item %u alloc/find failed (rc=%d sz=%u)",
                fRt->core.board.smem_smp2p_out_item, allocRc, smpOutSz);
        return false;
    }

    qcom_smp2p_init_out(&fRt->smp2p,
                        reinterpret_cast<volatile uint32_t *>(fRt->smemW.va + smpOff),
                        QCOM_SMEM_HOST_APPS,
                        static_cast<uint16_t>(fRt->core.board.remote_pid));
    fRt->smp2pStopEntry = qcom_smp2p_add_entry(&fRt->smp2p, "master-kernel");
    const int p2pKickRc = muyu_adsp_ipcc_send(
        fRt->core.board.ipcc_client_id, fRt->core.board.ipcc_sig_smp2p);
    if (p2pKickRc != 0) {
        __atomic_fetch_add(&fRt->ipccSendFails, 1u, __ATOMIC_RELAXED);
        cdspLog("initial SMP2P IPCC kick failed: rc=%d (MuyuAdspCore doorbells ready?)", p2pKickRc);
    }
    fRt->smp2pInLogged = false;
    cdspLog("SMP2P/IPCC ready: part(0,%u) smp2p=%u/%u ipcc_client=%u",
            fRt->core.board.remote_pid,
            fRt->core.board.smem_smp2p_in_item, fRt->core.board.smem_smp2p_out_item,
            fRt->core.board.ipcc_client_id);
    return true;
}

bool MuyuCdsp::setupGlinkTransport()
{
    if (fRt->glinkStarted) return true;
    if (!fRt->haveSmemPart || !fRt->smemW.va || !fRt->mutexW.va) return false;

    auto allocSmemItem = [&](uint16_t id, uint32_t bytes, uint32_t *outSz) -> volatile uint8_t * {
        if (!lockSmemHw(fRt->mutexW)) return nullptr;
        const int rc = qcom_smem_alloc(&fRt->smem, &fRt->smemPart, id, bytes);
        unlockSmemHw(fRt->mutexW);
        if (rc != QcomSmemOk && rc != QcomSmemExists) return nullptr;
        uint32_t off = 0, sz = 0;
        if (qcom_smem_find(&fRt->smem, &fRt->smemPart, id, &off, &sz) != QcomSmemOk) return nullptr;
        if (outSz) *outSz = sz;
        return fRt->smemW.va + off;
    };

    uint32_t glDescSz = 0, glTxSz = 0;
    volatile uint8_t *glDesc = allocSmemItem(
        static_cast<uint16_t>(fRt->core.board.smem_glink_desc_item), MUYU_CDSP_GLINK_DESC_BYTES, &glDescSz);
    volatile uint8_t *glTx = allocSmemItem(
        static_cast<uint16_t>(fRt->core.board.smem_glink_tx_item), fRt->core.board.glink_fifo_bytes, &glTxSz);
    if (!glDesc || !glTx || glDescSz < MUYU_CDSP_GLINK_DESC_BYTES || glTxSz == 0u) {
        cdspLog("GLINK SMEM alloc failed (glDesc=%d(%u) glTx=%d(%u))",
                glDesc != nullptr, glDescSz, glTx != nullptr, glTxSz);
        return false;
    }

    // Qualcomm GLINK SMEM descriptor layout (32 bytes, matching MuyuAdspGlink.cpp):
    //   d[0] = tx_tail, d[1] = tx_head, d[2] = rx_tail, d[3] = rx_head
    volatile auto *desc32 = reinterpret_cast<volatile uint32_t *>(glDesc);
    QcomGlinkFifo txFifo = {
        &desc32[MUYU_CDSP_GLINK_DESC_TX_HEAD_WORD],
        &desc32[MUYU_CDSP_GLINK_DESC_TX_TAIL_WORD],
        glTx,
        glTxSz
    };
    QcomGlinkFifo rxFifo = {
        &desc32[MUYU_CDSP_GLINK_DESC_RX_HEAD_WORD],
        &desc32[MUYU_CDSP_GLINK_DESC_RX_TAIL_WORD],
        nullptr,
        0u
    };
    qcom_glink_init(&fRt->glink, txFifo, rxFifo, cdspGlinkKick, fRt);
    fRt->glink.dynamic_intents = 1u;
    fRt->glink.intent_alloc    = cdspAllocIntent;
    fRt->glink.intent_free     = cdspFreeIntent;

    static const QcomGlinkClient kFastrpcGlinkClient = {
        cdspGlinkStateCb,
        cdspGlinkRxCb,
    };
    // Remote-initiated (open_now=0), matching MuyuAdspGlink.cpp and Linux qcom_glink_native
    fRt->fastrpcChan = qcom_glink_channel(
        &fRt->glink,
        MUYU_CDSP_GLINK_CHANNEL_NAME,
        kGlinkIntentSize,
        kGlinkIntentCount,
        fRt->glinkStorage,
        &kFastrpcGlinkClient,
        fRt,
        0);
    if (!fRt->fastrpcChan) {
        cdspLog("qcom_glink_channel('%s') failed", MUYU_CDSP_GLINK_CHANNEL_NAME);
        return false;
    }
    fRt->glinkStarted   = true;
    fRt->glinkVerLogged = false;
    fRt->lastUnkOpens   = 0u;
    cdspLog("GLINK ready: part(0,%u) glink=%u(%uB)/%u(%uB) ch='%s'",
            fRt->core.board.remote_pid,
            fRt->core.board.smem_glink_desc_item, glDescSz,
            fRt->core.board.smem_glink_tx_item, glTxSz,
            MUYU_CDSP_GLINK_CHANNEL_NAME);

    // Allocate shared 128 KiB control buffer for SMQ v2 invoke metadata
    if (!fRt->ctrlDesc) {
        MuyuCdspCtrlBuf cb{};
        const MuyuCdspCtrlBufOps cops = {
            nullptr, ctrlBufAlloc, ctrlBufPrepare, ctrlBufMapVa, ctrlBufComplete, ctrlBufRelease
        };
        if (!muyu_cdsp_ctrl_buf_ensure(&cb, kCtrlStorageBytes, fRt->core.board.iova_base, &cops)) {
            cdspLog("failed to allocate/prepare FastRPC control buffer");
            return false;
        }
        fRt->ctrlDesc     = static_cast<IOBufferMemoryDescriptor *>(cb.desc);
        fRt->ctrlPrepared = (cb.prepared != 0u);
        fRt->ctrlVa       = cb.va;
        fRt->ctrlIova32   = cb.iova32;
    }
    return true;
}

void MuyuCdsp::shutdownPasIfOwned()
{
    if (!fRt || (!fRt->ownCdsp && !fRt->ownDtb)) return;
    PasBringupCtx pctx = { fRt, nullptr, nullptr };
    MuyuCdspPasOps ops{};
    ops.ctx          = &pctx;
    ops.scm_lock     = pasOpsLock;
    ops.scm_unlock   = pasOpsUnlock;
    ops.pas_shutdown = pasOpsShutdown;
    muyu_cdsp_run_pas_shutdown(&fRt->core.board, &ops, &fRt->ownDtb, &fRt->ownCdsp);
}

void MuyuCdsp::logGlinkDiagnostics(const char *tag)
{
    if (!fRt) return;
    QcomSmemPartition globalPart{};
    const bool haveGlobal = fRt->smemW.va != nullptr &&
                            qcom_smem_partition(&fRt->smem, QCOM_SMEM_HOST_GLOBAL,
                                                QCOM_SMEM_HOST_GLOBAL, &globalPart) == QcomSmemOk;

    uint32_t rxOff = 0, rxSz = 0;
    const bool have480 = fRt->haveSmemPart &&
                         (qcom_smem_find(&fRt->smem, &fRt->smemPart,
                                         static_cast<uint16_t>(fRt->core.board.smem_glink_rx_item),
                                         &rxOff, &rxSz) == QcomSmemOk);
    uint32_t smpGlbOff = 0, smpGlbSz = 0;
    const bool haveSmpGlb = haveGlobal &&
                            (qcom_smem_find(&fRt->smem, &globalPart,
                                            static_cast<uint16_t>(fRt->core.board.smem_smp2p_in_item),
                                            &smpGlbOff, &smpGlbSz) == QcomSmemOk);
    uint32_t smpLegOff = 0, smpLegSz = 0;
    const bool haveSmpLeg = fRt->smemW.va != nullptr &&
                            (qcom_smem_find_legacy(&fRt->smem,
                                                   static_cast<uint16_t>(fRt->core.board.smem_smp2p_in_item),
                                                   &smpLegOff, &smpLegSz) == QcomSmemOk);
    const int smpChk = fRt->smp2p.in
                     ? qcom_smp2p_check_in(fRt->smp2p.in, QCOM_SMEM_HOST_APPS,
                                           static_cast<uint16_t>(fRt->core.board.remote_pid))
                     : -99;
    const uint32_t txH = fRt->glink.tx.head ? *fRt->glink.tx.head : 0u;
    const uint32_t txT = fRt->glink.tx.tail ? *fRt->glink.tx.tail : 0u;
    const uint32_t rxH = fRt->glink.rx.head ? *fRt->glink.rx.head : 0u;
    const uint32_t rxT = fRt->glink.rx.tail ? *fRt->glink.rx.tail : 0u;
    const uint32_t irqs = __atomic_load_n(&fRt->ipccIrqCount, __ATOMIC_RELAXED);
    const uint32_t gIrqs = __atomic_load_n(&fRt->ipccGlinkIrqs, __ATOMIC_RELAXED);
    const uint32_t pIrqs = __atomic_load_n(&fRt->ipccSmp2pIrqs, __ATOMIC_RELAXED);
    const uint32_t sFails = __atomic_load_n(&fRt->ipccSendFails, __ATOMIC_RELAXED);
    const QcomGlinkChannel *ch = fRt->fastrpcChan;
    const uint64_t qmpDelta = (fRt->pasDoneMs >= fRt->qmpOnMs && fRt->qmpOnMs != 0ULL)
                            ? (fRt->pasDoneMs - fRt->qmpOnMs) : 0ULL;

    cdspLog("diag(%s): qmp_on=%u(dt=%llums) gsync=%u(rc=%d) smp2p_in=%d(chk=%d glb=%d leg=%d bits=%#x ho=%u) smem480=%d(%uB) rx_bound=%d ipcc=%u(gl=%u,p2p=%u,txerr=%u)",
            tag ? tag : "?",
            fRt->qmpLoadStateOn ? 1u : 0u, static_cast<unsigned long long>(qmpDelta),
            fRt->globalSyncDone ? 1u : 0u, fRt->globalSyncRc,
            fRt->smp2p.in != nullptr ? 1 : 0, smpChk, haveSmpGlb ? 1 : 0, haveSmpLeg ? 1 : 0,
            fRt->smp2pSlave, fRt->smp2pHandover ? 1u : 0u,
            have480 ? 1 : 0, rxSz, fRt->glink.rx.data != nullptr ? 1 : 0,
            irqs, gIrqs, pIrqs, sFails);
    cdspLog("diag(%s): fifo tx=%u/%u rx=%u/%u ver=%u/%u brk=%u msg=%u/%u unk=%u('%s') ch[os=%u oa=%u ro=%u up=%u]",
            tag ? tag : "?",
            txH, txT, rxH, rxT,
            fRt->glink.version_sent, fRt->glink.version_agreed, fRt->glink.broken,
            fRt->glink.tx_messages, fRt->glink.rx_messages,
            fRt->glink.unknown_opens, fRt->glink.unknown_names,
            ch ? ch->open_sent : 0u, ch ? ch->open_acked : 0u,
            ch ? ch->remote_open : 0u, ch ? ch->up : 0u);
    {
        uint32_t tmpOff = 0, tmpSz = 0;
        const bool p94  = fRt->haveSmemPart && (qcom_smem_find(&fRt->smem, &fRt->smemPart, 94u, &tmpOff, &tmpSz) == QcomSmemOk);
        const bool p432 = fRt->haveSmemPart && (qcom_smem_find(&fRt->smem, &fRt->smemPart, 432u, &tmpOff, &tmpSz) == QcomSmemOk);
        const bool p478 = fRt->haveSmemPart && (qcom_smem_find(&fRt->smem, &fRt->smemPart, 478u, &tmpOff, &tmpSz) == QcomSmemOk);
        const bool p479 = fRt->haveSmemPart && (qcom_smem_find(&fRt->smem, &fRt->smemPart, 479u, &tmpOff, &tmpSz) == QcomSmemOk);
        const bool p601 = fRt->haveSmemPart && (qcom_smem_find(&fRt->smem, &fRt->smemPart, 601u, &tmpOff, &tmpSz) == QcomSmemOk);
        snprintf(fRt->diagGlink, sizeof(fRt->diagGlink),
                 "%s: qmp=%u(%llums) gs=%u(%d) smp=%d(chk=%d,g=%d,l=%d,b=%#x,ho=%u) p5[94=%u,432=%u,478=%u,479=%u,480=%u,601=%u] ipcc=%u(%u/%u/e%u) tx=%u/%u rx=%u/%u v=%u/%u",
                 tag ? tag : "?",
                 fRt->qmpLoadStateOn ? 1u : 0u, static_cast<unsigned long long>(qmpDelta),
                 fRt->globalSyncDone ? 1u : 0u, fRt->globalSyncRc,
                 fRt->smp2p.in != nullptr ? 1 : 0, smpChk, haveSmpGlb ? 1 : 0, haveSmpLeg ? 1 : 0,
                 fRt->smp2pSlave, fRt->smp2pHandover ? 1u : 0u,
                 p94 ? 1u : 0u, p432 ? 1u : 0u, p478 ? 1u : 0u, p479 ? 1u : 0u,
                 have480 ? 1u : 0u, p601 ? 1u : 0u,
                 irqs, gIrqs, pIrqs, sFails,
                 txH, txT, rxH, rxT,
                 fRt->glink.version_sent, fRt->glink.version_agreed);
    }

    // Inspect APPS SMMU global fault registers (SCR0/GFSR/GFSYNR0/GFSYNR1), any CDSP-range SMRs
    // (0x0c00..0x0cff), and any programmed compute CB fault registers (CBn_FSR/FAR/FSYNR0).
    {
        MmioWindow tmpSmmu{};
        const bool hadMap = (fRt->smmuW.va != nullptr);
        const MmioWindow *sw = hadMap ? &fRt->smmuW : nullptr;
        if (!hadMap && mapMmio(tmpSmmu, fRt->core.board.apps_smmu_pa, fRt->core.board.apps_smmu_size)) {
            sw = &tmpSmmu;
        }
        if (sw && sw->va) {
            Sm8750AppsSmmuGuard guard(MUYU_CDSP_SMMU_LOCK_TAG);
            if (guard.held) {
                const uint32_t scr0   = mmioRd32(*sw, kSmmuScr0);
                const uint32_t gfsr   = mmioRd32(*sw, kSmmuGfsr);
                const uint32_t gfsyn0 = mmioRd32(*sw, kSmmuGfsynr0);
                const uint32_t gfsyn1 = mmioRd32(*sw, kSmmuGfsynr1);
                uint32_t groups = mmioRd32(*sw, kSmmuIdr0) & 0xFFu;
                if (groups > 128u) groups = 128u;
                uint32_t cdspSmrs = 0u;
                uint32_t firstSmr = 0u, firstS2cr = 0u;
                for (uint32_t s = 0u; s < groups; ++s) {
                    const uint32_t smr = mmioRd32(*sw, kSmmuSmrBase + 4u * s);
                    if (!(smr & 0x80000000u)) continue;
                    const uint32_t sid = smr & 0x7FFFu;
                    if (sid >= 0x0C00u && sid < 0x0D00u) {
                        if (cdspSmrs == 0u) {
                            firstSmr  = smr;
                            firstS2cr = mmioRd32(*sw, kSmmuS2crBase + 4u * s);
                        }
                        cdspSmrs++;
                    }
                }
                uint32_t cbFaults = 0u;
                for (uint32_t i = 0u; i < MUYU_CDSP_MAX_COMPUTE_CBS; ++i) {
                    const SmmuCbHw &hw = fRt->smmuCbs[i];
                    if (!hw.programmed) continue;
                    const uint32_t cbOff = (fRt->smmuPages + hw.bank) * kSmmuGranule;
                    const uint32_t fsr   = mmioRd32(*sw, cbOff + kCbFsr);
                    if (muyu_cdsp_smmu_fsr_has_fault(fsr)) {
                        const uint64_t far = static_cast<uint64_t>(mmioRd32(*sw, cbOff + kCbFarLo)) |
                                             (static_cast<uint64_t>(mmioRd32(*sw, cbOff + kCbFarHi)) << 32);
                        const uint32_t syn = mmioRd32(*sw, cbOff + kCbFsynr0);
                        cdspLog("diag(%s): smmu CB fault sid=%#x bank=%u fsr=%#x far=%#llx fsynr0=%#x",
                                tag ? tag : "?", hw.sid, hw.bank, fsr,
                                static_cast<unsigned long long>(far), syn);
                        cbFaults++;
                    }
                }
                cdspLog("diag(%s): smmu scr0=%#x gfsr=%#x gfsynr=%#x/%#x cdsp_smrs=%u(0:%#x->%#x) cb_faults=%u",
                        tag ? tag : "?", scr0, gfsr, gfsyn0, gfsyn1,
                        cdspSmrs, firstSmr, firstS2cr, cbFaults);
            }
        }
        if (!hadMap) unmapMmio(tmpSmmu);
    }

    // Inspect SMEM crash reason slots 601 (SMEM_SSR_REASON_CDSP) & 421 in part(0,5), global, and legacy TOC.
    // Note: Q6SS MMIO (0x32300000) is PAS/TZ XPU-owned and never mapped by EL1 (matching MuyuAdspCore).
    if (fRt->smemW.va) {
        auto readCrashAt = [&](uint32_t cOff, uint32_t cSz, char *out, size_t cap) -> int {
            size_t n = 0;
            for (; n + 1u < cap && n < cSz; ++n) {
                const char c = static_cast<char>(fRt->smemW.va[cOff + n]);
                if (!c) break;
                out[n] = (c >= 32 && c < 127) ? c : '.';
            }
            out[n] = '\0';
            return (n > 0u) ? 2 : 1; // 0=absent, 1=present-empty, 2=present-text
        };
        auto readCrashSlot = [&](const QcomSmemPartition *part, bool validPart, uint16_t itemId,
                                 char *out, size_t cap, uint32_t *sizeOut) -> int {
            out[0] = '\0';
            *sizeOut = 0u;
            if (!validPart || !part) return -1;
            uint32_t cOff = 0, cSz = 0;
            if (qcom_smem_find(&fRt->smem, part, itemId, &cOff, &cSz) != QcomSmemOk) return 0;
            *sizeOut = cSz;
            return readCrashAt(cOff, cSz, out, cap);
        };
        auto readCrashLegacy = [&](uint16_t itemId, char *out, size_t cap, uint32_t *sizeOut) -> int {
            out[0] = '\0';
            *sizeOut = 0u;
            uint32_t cOff = 0, cSz = 0;
            if (qcom_smem_find_legacy(&fRt->smem, itemId, &cOff, &cSz) != QcomSmemOk) return 0;
            *sizeOut = cSz;
            return readCrashAt(cOff, cSz, out, cap);
        };

        const uint16_t crashIds[2] = {
            static_cast<uint16_t>(MUYU_CDSP_SMEM_CRASH_ITEM),
            static_cast<uint16_t>(MUYU_CDSP_SMEM_CRASH_ITEM_ALT),
        };
        char pBuf[2][64];
        char gBuf[2][64];
        char lBuf[2][64];
        uint32_t pSz[2] = {}, gSz[2] = {}, lSz[2] = {};
        int pSt[2] = {}, gSt[2] = {}, lSt[2] = {};
        for (unsigned i = 0u; i < 2u; ++i) {
            pSt[i] = readCrashSlot(&fRt->smemPart, fRt->haveSmemPart, crashIds[i], pBuf[i], sizeof(pBuf[i]), &pSz[i]);
            gSt[i] = readCrashSlot(&globalPart, haveGlobal, crashIds[i], gBuf[i], sizeof(gBuf[i]), &gSz[i]);
            lSt[i] = readCrashLegacy(crashIds[i], lBuf[i], sizeof(lBuf[i]), &lSz[i]);
            if (pSt[i] == 2) {
                cdspLog("diag(%s): SMEM part(0,%u) item %u crash: %s",
                        tag ? tag : "?", fRt->core.board.remote_pid, crashIds[i], pBuf[i]);
            }
            if (gSt[i] == 2) {
                cdspLog("diag(%s): SMEM global item %u crash: %s",
                        tag ? tag : "?", crashIds[i], gBuf[i]);
            }
            if (lSt[i] == 2) {
                cdspLog("diag(%s): SMEM legacy item %u crash: %s",
                        tag ? tag : "?", crashIds[i], lBuf[i]);
            }
        }
        cdspLog("diag(%s): crash_slots p601=%d(%uB) g601=%d(%uB) p421=%d(%uB) g421=%d(%uB) l421=%d(%uB)",
                tag ? tag : "?",
                pSt[0], pSz[0], gSt[0], gSz[0], pSt[1], pSz[1], gSt[1], gSz[1], lSt[1], lSz[1]);
    }
}

void MuyuCdsp::serviceSmp2p()
{
    if (!fRt->haveSmemPart) return;
    if (!fRt->smp2p.in) {
        uint32_t off = 0, sz = 0;
        const char *where = "part(0,5)";
        bool found = (qcom_smem_find(&fRt->smem, &fRt->smemPart,
                                     static_cast<uint16_t>(fRt->core.board.smem_smp2p_in_item),
                                     &off, &sz) == QcomSmemOk);
        if (!found && fRt->smemW.va) {
            QcomSmemPartition globalPart{};
            if (qcom_smem_partition(&fRt->smem, QCOM_SMEM_HOST_GLOBAL,
                                    QCOM_SMEM_HOST_GLOBAL, &globalPart) == QcomSmemOk &&
                qcom_smem_find(&fRt->smem, &globalPart,
                               static_cast<uint16_t>(fRt->core.board.smem_smp2p_in_item),
                               &off, &sz) == QcomSmemOk) {
                found = true;
                where = "global";
            }
        }
        if (!found && fRt->smemW.va &&
            qcom_smem_find_legacy(&fRt->smem,
                                  static_cast<uint16_t>(fRt->core.board.smem_smp2p_in_item),
                                  &off, &sz) == QcomSmemOk) {
            found = true;
            where = "legacy";
        }
        if (found) {
            fRt->smp2p.in = reinterpret_cast<volatile uint32_t *>(fRt->smemW.va + off);
            if (!fRt->smp2pInLogged) {
                fRt->smp2pInLogged = true;
                cdspLog("SMP2P inbound item %u bound (%u bytes, %s)",
                        fRt->core.board.smem_smp2p_in_item, sz, where);
            }
        } else {
            return;
        }
    }
    uint32_t val = 0, changed = 0;
    if (qcom_smp2p_service(&fRt->smp2p, "slave-kernel", &val, &changed)) {
        const int krc = muyu_adsp_ipcc_send(fRt->core.board.ipcc_client_id, fRt->core.board.ipcc_sig_smp2p);
        if (krc != 0) __atomic_fetch_add(&fRt->ipccSendFails, 1u, __ATOMIC_RELAXED);
    }
    if (val != fRt->smp2pSlave) {
        cdspLog("SMP2P slave-kernel bits=%#x (changed=%#x)", val, changed);
        fRt->smp2pSlave = val;
    }
    if ((val & MUYU_CDSP_SMP2P_HANDOVER) != 0u && !fRt->smp2pHandover) {
        fRt->smp2pHandover = true;
        MuyuCdspRailBatch rel{};
        IOLockLock(fLock);
        (void)muyu_cdsp_core_on_handover(&fRt->core, &rel);
        IOLockUnlock(fLock);
        if (rel.count > 0u) {
            (void)applyRailBatch(&rel, "smp2p-handover");
        }
        applyProxyInterconnects(false, "smp2p-handover");
        cdspLog("SMP2P handover observed; proxy nsp rail & CO0/CE0 released (shared cx/mxc preserved)");
    }
    if ((changed & val & MUYU_CDSP_SMP2P_FATAL) != 0u) {
        cdspLog("CDSP reported FATAL via SMP2P; entering faulted state (preserving shared cx/mxc)");
        logGlinkDiagnostics("smp2p-fatal");
        wakeAllInvokeWaiters();
        IOLockLock(fLock);
        IOLockWakeup(fLock, &fRt->invokeBusy, false);
        waitInvokeBusyDrainLocked(2000u);
        IOLockUnlock(fLock);
        teardownComputeSmmu();
        shutdownPasIfOwned();
        MuyuCdspRailBatch rel{};
        IOLockLock(fLock);
        fRt->hwGeneration++;
        (void)muyu_cdsp_core_on_fault(&fRt->core, MUYU_CDSP_ERR_PROTO, &rel);
        invalidateAllClientsLocked();
        IOLockUnlock(fLock);
        if (rel.count > 0u) (void)applyRailBatch(&rel, "fault-release");
        applyProxyInterconnects(false, "smp2p-fatal");
        (void)setQmpLoadState(false, "smp2p-fatal");
        publishDiagnostics();
    }
}

void MuyuCdsp::serviceGlink(bool allowTxVersion)
{
    if (!fRt->glinkStarted) return;
    bool newlyBoundRx = false;
    bool needFallbackKick = false;
    IOLockLock(fLock);
    if (!fRt->glink.rx.data && fRt->haveSmemPart) {
        uint32_t off = 0, sz = 0;
        if (qcom_smem_find(&fRt->smem, &fRt->smemPart,
                           static_cast<uint16_t>(fRt->core.board.smem_glink_rx_item),
                           &off, &sz) == QcomSmemOk && sz > 0u) {
            qcom_glink_set_rx(&fRt->glink, fRt->smemW.va + off, sz);
            newlyBoundRx = true;
            cdspLog("GLINK RX FIFO item %u bound (%u bytes)",
                    fRt->core.board.smem_glink_rx_item, sz);
        }
    }
    if (fRt->glink.rx.data != nullptr || allowTxVersion) {
        // A message arriving after the poll's final empty read must still
        // look new to the worker's fallback check.
        if (fRt->glink.rx.head) fRt->lastRxHead = *fRt->glink.rx.head;
        (void)qcom_glink_poll(&fRt->glink);
        if (fRt->glink.version_agreed && !fRt->glinkVerLogged) {
            fRt->glinkVerLogged = true;
            cdspLog("GLINK version agreed (features=%#x)", fRt->glink.features);
        }
        if (fRt->glink.unknown_opens != fRt->lastUnkOpens) {
            fRt->lastUnkOpens = fRt->glink.unknown_opens;
            cdspLog("GLINK remote opened non-bound channels (%u): '%s'",
                    fRt->glink.unknown_opens, fRt->glink.unknown_names);
        }
        if (newlyBoundRx && fRt->glink.version_sent && !fRt->glink.version_agreed) {
            needFallbackKick = true;
        }
    }
    IOLockUnlock(fLock);
    if (needFallbackKick) {
        cdspGlinkKick(fRt);
    }
}

// ==================== Async Bring-up Worker ====================

void MuyuCdsp::workerEntry(void *self, wait_result_t)
{
    auto *drv = static_cast<MuyuCdsp *>(self);
    drv->workerMain();
    __atomic_store_n(&drv->fRt->workerRunning, 0u, __ATOMIC_RELEASE);
    thread_wakeup_prim(reinterpret_cast<event_t>(const_cast<uint32_t *>(&drv->fRt->workerRunning)),
                       FALSE, THREAD_AWAKENED);
    drv->release();
}

void MuyuCdsp::bringupPipeline()
{
    // 1. Resolve runtime cmd-db rails + live PAS_IS_SUPPORTED
    if (!resolveRuntimeBoard()) {
        IOLockLock(fLock);
        fRt->core.boot_state = MuyuCdspBootFaulted;
        fRt->core.last_error = MUYU_CDSP_ERR_UNCONFIGURED;
        fRt->core.stats.fault_count++;
        IOLockUnlock(fLock);
        publishDiagnostics();
        return;
    }

    // 2. VPU-Ready Gate (fail-closed on timeout/VPU error unless skip_vpu_gate=1)
    MuyuCdspRailBatch startupRails{};
    if (!waitVpuReadyGate(&startupRails)) {
        publishDiagnostics();
        return;
    }
    publishDiagnostics();

    // 3. Signal AOP QMP load_state=cdsp=on BEFORE RPMh proxy rails & PAS auth_and_reset
    //    (required by remoteproc-cdsp@32300000 qcom,signal-aop / qcom,qmp = <0x23>).
    if (!setQmpLoadState(true, "bringup")) {
        MuyuCdspRailBatch unusedRel{};
        IOLockLock(fLock);
        (void)muyu_cdsp_core_on_pas_result(&fRt->core, false, MUYU_CDSP_ERR_PROTO, &unusedRel);
        IOLockUnlock(fLock);
        publishDiagnostics();
        return;
    }

    // 4. Apply startup RPMh proxy vote (cx, mxc, nsp) + proxy interconnects/clocks (CO0, CE0, xo.lvl, mx.lvl)
    if (applyRailBatch(&startupRails, "startup-vote") != MUYU_CDSP_OK) {
        MuyuCdspRailBatch rel{};
        IOLockLock(fLock);
        (void)muyu_cdsp_core_on_pas_result(&fRt->core, false, MUYU_CDSP_ERR_PROTO, &rel);
        IOLockUnlock(fLock);
        if (rel.count > 0u) (void)applyRailBatch(&rel, "startup-rollback");
        (void)setQmpLoadState(false, "startup-rollback");
        publishDiagnostics();
        return;
    }
    applyProxyInterconnects(true, "startup-vote");

    // 5. Prepare SMP2P + IPCC client 6 BEFORE releasing CDSP out of reset (matching MuyuAdspGlink.cpp).
    //    Compute SMMU (0x0c01..0x0c0e) is intentionally deferred until AFTER GLINK opens so empty
    //    Stage-1 tables never fault early CDSP / Root PD DMA during boot.
    if (!setupSmp2pAndIpcc()) {
        MuyuCdspRailBatch rel{};
        IOLockLock(fLock);
        (void)muyu_cdsp_core_on_pas_result(&fRt->core, false, MUYU_CDSP_ERR_NOMEM, &rel);
        IOLockUnlock(fLock);
        if (rel.count > 0u) (void)applyRailBatch(&rel, "ipc-rollback");
        applyProxyInterconnects(false, "ipc-rollback");
        (void)setQmpLoadState(false, "ipc-rollback");
        publishDiagnostics();
        return;
    }

    // 6. Share global_sync_region@82600000 with QCOM_SCM_VMID_CDSP (0x1e) via QCOM_SCM_MP_ASSIGN
    //    (matching Linux qcom_q6v5_pas.c sm8650_cdsp_resource & fdt.dts global-sync-mem-reg).
    assignGlobalSyncRegion();

    // 7. Load & authenticate cdsp_dtb + cdsp via PAS under Sm8750ScmLock
    int32_t dtbRc = 0, cdspRc = 0;
    const bool pasOk = runPasBringup(&dtbRc, &cdspRc, &startupRails);

    // On pasOk == true, startup proxy rails (cx, mxc, nsp) STAY VOTED until SMP2P HANDOVER
    // (or GLINK open fallback / fault / timeout). On pasOk == false, release nsp immediately
    // while preserving shared cx/mxc.
    MuyuCdspRailBatch relRails{};
    IOLockLock(fLock);
    (void)muyu_cdsp_core_on_pas_result(&fRt->core, pasOk, pasOk ? 0 : (dtbRc ? dtbRc : cdspRc), &relRails);
    IOLockUnlock(fLock);
    if (relRails.count > 0u) {
        (void)applyRailBatch(&relRails, "pas-error-rollback");
    }
    if (!pasOk) {
        applyProxyInterconnects(false, "pas-error-rollback");
        teardownComputeSmmu();
        (void)setQmpLoadState(false, "pas-error-rollback");
        publishDiagnostics();
        return;
    }
    publishDiagnostics();

    // 8. Wait boundedly for SMP2P handover + GLINK "fastrpcglink-apps-dsp" channel open.
    //    Allocate GLINK items 478/479 once CDSP signals SMP2P READY/HANDOVER, creates SMEM 480,
    //    or after 500 ms fallback (matching MuyuAdspGlink.cpp coldStart() -> startGlink() ordering).
    const uint64_t glinkStartMs  = nowMs();
    const uint64_t glinkDeadline = glinkStartMs + 10000ULL;
    uint64_t lastRailRefreshMs   = glinkStartMs;
    while (!stopRequested() && nowMs() < glinkDeadline) {
        (void)__atomic_exchange_n(&fRt->pendingEvents, 0u, __ATOMIC_ACQ_REL);
        serviceSmp2p();
        const uint64_t now = nowMs();
        // Keep startup proxy rails & CO0/CE0 pinned against MuyuBusDcvs idle cx.lvl drops until handover.
        if (!fRt->smp2pHandover && fRt->core.rails_voted && (now - lastRailRefreshMs) >= 50ULL) {
            (void)applyRailBatch(&startupRails, "wait-refresh", true);
            applyProxyInterconnects(true, "wait-refresh", true);
            lastRailRefreshMs = now;
        }
        uint32_t rxOff = 0, rxSz = 0;
        const bool have480 = fRt->haveSmemPart &&
                             (qcom_smem_find(&fRt->smem, &fRt->smemPart,
                                             static_cast<uint16_t>(fRt->core.board.smem_glink_rx_item),
                                             &rxOff, &rxSz) == QcomSmemOk && rxSz > 0u);
        const bool cdspAwake = fRt->smp2pHandover ||
                               ((fRt->smp2pSlave & MUYU_CDSP_SMP2P_READY) != 0u) ||
                               have480 ||
                               (now >= glinkStartMs + 500ULL);
        if (cdspAwake && !fRt->glinkStarted) {
            if (!setupGlinkTransport()) {
                cdspLog("GLINK transport setup failed after PAS; failing closed");
                break;
            }
        }
        if (fRt->glinkStarted) {
            serviceGlink(cdspAwake);
        }
        if (fRt->glinkChannelUp) break;
        if (fRt->core.boot_state == MuyuCdspBootFaulted) {
            publishDiagnostics();
            return;
        }
        sleepWorkerMs(20u);
    }

    if (!fRt->glinkChannelUp) {
        cdspLog("GLINK '%s' did not open within 10 s; failing closed", MUYU_CDSP_GLINK_CHANNEL_NAME);
        logGlinkDiagnostics("glink-timeout");
        teardownComputeSmmu();
        shutdownPasIfOwned();
        MuyuCdspRailBatch rel{};
        IOLockLock(fLock);
        (void)muyu_cdsp_core_on_fault(&fRt->core, MUYU_CDSP_ERR_PROTO, &rel);
        IOLockUnlock(fLock);
        if (rel.count > 0u) (void)applyRailBatch(&rel, "glink-timeout-release");
        applyProxyInterconnects(false, "glink-timeout-release");
        (void)setQmpLoadState(false, "glink-timeout");
        publishDiagnostics();
        return;
    }

    // 9. Program unprivileged compute SMMU CBs AFTER GLINK channel UP (never before PAS boot!).
    if (!setupComputeSmmu()) {
        cdspLog("post-GLINK compute SMMU setup failed; failing closed");
        logGlinkDiagnostics("smmu-fail");
        shutdownPasIfOwned();
        MuyuCdspRailBatch rel{};
        IOLockLock(fLock);
        (void)muyu_cdsp_core_on_fault(&fRt->core, MUYU_CDSP_ERR_NOMEM, &rel);
        IOLockUnlock(fLock);
        if (rel.count > 0u) (void)applyRailBatch(&rel, "smmu-fail-release");
        applyProxyInterconnects(false, "smmu-fail-release");
        (void)setQmpLoadState(false, "smmu-fail");
        publishDiagnostics();
        return;
    }

    MuyuCdspRailBatch handoverRails{};
    IOLockLock(fLock);
    (void)muyu_cdsp_core_on_glink_up(&fRt->core);
    if (fRt->core.rails_voted) {
        (void)muyu_cdsp_core_on_handover(&fRt->core, &handoverRails);
    }
    IOLockUnlock(fLock);
    if (handoverRails.count > 0u) {
        (void)applyRailBatch(&handoverRails, "glink-open-handover");
    }
    applyProxyInterconnects(false, "glink-open-handover");
    probeDspCapabilities();
    logGlinkDiagnostics("ready");
    publishDiagnostics();
    cdspLog("READY (glink=%s, smp2p=%#x, ho=%u, cbs=%u, hmx=%u, arch=%#x, vtcm=%llu)",
            MUYU_CDSP_GLINK_CHANNEL_NAME,
            fRt->smp2pSlave,
            fRt->smp2pHandover ? 1u : 0u,
            fRt->core.board.compute_cb_count,
            fRt->core.board.hexagon.hmx_present,
            fRt->core.board.hexagon.dsp_arch_rev,
            static_cast<unsigned long long>(fRt->core.board.hexagon.vtcm_size_bytes));
}

void MuyuCdsp::workerMain()
{
    thread_set_thread_name(current_thread(), "muyu-cdsp");
    bringupPipeline();

    while (!stopRequested()) {
        const uint32_t ev = __atomic_exchange_n(&fRt->pendingEvents, 0u, __ATOMIC_ACQ_REL);
        if (ev & kEvStop) break;
        if (ev & kEvSmp2p) serviceSmp2p();
        const bool rxPending = fRt->glinkStarted && fRt->glink.rx.data && !fRt->glink.broken &&
                               fRt->glink.rx.head && fRt->glink.rx.tail &&
                               *fRt->glink.rx.head != *fRt->glink.rx.tail &&
                               *fRt->glink.rx.head != fRt->lastRxHead;
        if ((ev & (kEvGlink | kEvSend)) || rxPending) serviceGlink(true);
        if (fRt->core.boot_state == MuyuCdspBootFaulted) break;
        sleepWorkerMs(50u);
    }
}

void MuyuCdsp::wakeAllInvokeWaiters()
{
    if (!fRt || !fRt->invokeLock) return;
    IOLockLock(fRt->invokeLock);
    for (uint32_t i = 0; i < MUYU_CDSP_MAX_INVOKES; ++i) {
        if (fRt->waiters[i].used && !fRt->waiters[i].done) {
            fRt->waiters[i].dspRet = MUYU_CDSP_ERR_BAD_STATE;
            fRt->waiters[i].done   = true;
            IOLockWakeup(fRt->invokeLock, &fRt->waiters[i], false);
        }
    }
    IOLockUnlock(fRt->invokeLock);
}

void MuyuCdsp::waitInvokeBusyDrainLocked(uint32_t timeoutMs)
{
    if (!fRt) return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
    while (fRt->invokeBusy || fRt->listenerBusy) {
        if (IOLockSleepDeadline(fLock, &fRt->invokeBusy, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
            break;
        }
    }
}

void MuyuCdsp::invalidateAllClientsLocked()
{
    if (!fRt) return;
    for (MuyuCdspClientState *cs = fRt->clientsHead; cs != nullptr; cs = cs->next_client) {
        muyu_cdsp_client_invalidate_hw(cs, freeClientDmaBackingOnly, nullptr);
        IOLockWakeup(fLock, &cs->ctrl_in_progress, false);
        IOLockWakeup(fLock, cs, false);
    }
}

void MuyuCdsp::unlinkClientLocked(MuyuCdspClientState *clientState)
{
    if (!fRt || !clientState) return;
    MuyuCdspClientState **pp = &fRt->clientsHead;
    while (*pp) {
        if (*pp == clientState) {
            *pp = clientState->next_client;
            clientState->next_client = nullptr;
            return;
        }
        pp = &(*pp)->next_client;
    }
}

void MuyuCdsp::teardownHardware(bool forSleep)
{
    if (!fRt) return;
    __atomic_store_n(&fRt->stopFlag, 1u, __ATOMIC_RELEASE);
    wakeWorker(kEvStop);

    // Wait boundedly (up to 2 s) for worker exit
    const uint64_t deadline = nowMs() + 2000ULL;
    while (__atomic_load_n(&fRt->workerRunning, __ATOMIC_ACQUIRE) != 0u && nowMs() < deadline) {
        IOSleep(10);
    }

    // Wake any in-flight invoke waiters with error and let active ctrlVa owner unwind
    wakeAllInvokeWaiters();
    if (fLock) {
        IOLockLock(fLock);
        IOLockWakeup(fLock, &fRt->invokeBusy, false);
        waitInvokeBusyDrainLocked(2000u);
        IOLockUnlock(fLock);
    }

    if (fRt->ipccRegistered) {
        const uint32_t sigMask = (1u << fRt->core.board.ipcc_sig_glink) |
                                 (1u << fRt->core.board.ipcc_sig_smp2p);
        (void)muyu_adsp_ipcc_unregister_client(fRt->core.board.ipcc_client_id, sigMask);
        fRt->ipccRegistered = false;
    }

    if (fRt->glinkStarted) {
        qcom_glink_deinit(&fRt->glink);
        fRt->fastrpcChan    = nullptr;
        fRt->glinkStarted   = false;
        fRt->glinkChannelUp = false;
    }

    teardownComputeSmmu();

    // PAS shutdown under Sm8750ScmLock (reverse order: CDSP then DTB)
    shutdownPasIfOwned();

    MuyuCdspRailBatch rel{};
    IOLockLock(fLock);
    fRt->hwGeneration++;
    (void)muyu_cdsp_core_stop(&fRt->core, &rel);
    invalidateAllClientsLocked();
    IOLockUnlock(fLock);
    if (rel.count > 0u) {
        (void)applyRailBatch(&rel, forSleep ? "sleep-release" : "stop-release");
    }
    applyProxyInterconnects(false, forSleep ? "sleep-release" : "stop-release");
    (void)setQmpLoadState(false, forSleep ? "sleep" : "stop");

    unmapMmio(fRt->mutexW);
    unmapMmio(fRt->smemW);
    fRt->haveSmemPart   = false;
    fRt->smp2pHandover  = false;
    fRt->smp2pInLogged  = false;
    fRt->glinkVerLogged = false;
    fRt->smp2pSlave     = 0u;
    fRt->lastRxHead     = 0u;
    fRt->lastUnkOpens   = 0u;
    memset(&fRt->smp2p, 0, sizeof(fRt->smp2p));
    publishDiagnostics();
}

// ==================== UserClient Bridge Operations ====================

IOReturn MuyuCdsp::openUserClient(task_t owningTask, void *securityID, UInt32 type,
                                  OSDictionary *properties, IOUserClient **handler)
{
    if (handler) *handler = nullptr;
    if (!handler || !owningTask || !fRt) return kIOReturnBadArgument;
    if (!securityID ||
        IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
        cdspLog("rejecting unprivileged UserClient open");
        return kIOReturnNotPrivileged;
    }

    MuyuCdspUserClient *client = new MuyuCdspUserClient;
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(owningTask, securityID, type, properties) || !client->attach(this)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    return kIOReturnSuccess;
}

IOReturn MuyuCdsp::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                 OSDictionary *properties, IOUserClient **handler)
{
    return openUserClient(owningTask, securityID, type, properties, handler);
}

IOReturn MuyuCdsp::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                 IOUserClient **handler)
{
    return openUserClient(owningTask, securityID, type, nullptr, handler);
}

void MuyuCdsp::registerUserClient(MuyuCdspClientState *clientState)
{
    if (!fLock || !fRt || !clientState) return;
    IOLockLock(fLock);
    clientState->hw_generation  = fRt->hwGeneration;
    clientState->hw_invalidated = 0u;
    clientState->closing        = 0u;
    clientState->active_ops     = 0u;
    clientState->next_client    = fRt->clientsHead;
    fRt->clientsHead            = clientState;
    IOLockUnlock(fLock);
}

int MuyuCdsp::allocClientDma(task_t clientTask, uint32_t, uint32_t cbReg,
                             uint32_t flags, uint64_t userVa, uint32_t iova32,
                             uint64_t alignedSize, void **outCookie)
{
    if (!outCookie || alignedSize == 0u) return MUYU_CDSP_ERR_INVAL;
    *outCookie = nullptr;

    IOMemoryDescriptor *desc = nullptr;
    bool imported = false;
    if ((flags & MUYU_CDSP_MEM_FLAG_IMPORT_USER) != 0u) {
        if (!clientTask || userVa == 0ULL) return MUYU_CDSP_ERR_INVAL;
        desc = IOMemoryDescriptor::withAddressRange(
            static_cast<mach_vm_address_t>(userVa),
            static_cast<mach_vm_size_t>(alignedSize),
            kIODirectionInOut,
            clientTask);
        imported = true;
    } else {
        desc = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared),
            static_cast<vm_size_t>(alignedSize),
            4096u);
    }
    if (!desc) return MUYU_CDSP_ERR_NOMEM;
    if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        desc->release();
        return MUYU_CDSP_ERR_NOMEM;
    }

    bool coherent = false;
    for (uint32_t i = 0; i < fRt->core.board.compute_cb_count; ++i) {
        if (fRt->core.board.compute_cbs[i].cb_reg == cbReg) {
            coherent = (fRt->core.board.compute_cbs[i].dma_coherent != 0u);
            break;
        }
    }

    const int mapRc = mapPagesOnCb(cbReg, iova32, desc, alignedSize, coherent);
    if (mapRc != MUYU_CDSP_OK) {
        desc->complete(kIODirectionInOut);
        desc->release();
        return mapRc;
    }

    auto *backing = static_cast<MuyuCdspDmaBacking *>(IOMallocData(sizeof(MuyuCdspDmaBacking)));
    if (!backing) {
        unmapPagesOnCb(cbReg, iova32, alignedSize);
        desc->complete(kIODirectionInOut);
        desc->release();
        return MUYU_CDSP_ERR_NOMEM;
    }
    backing->desc          = desc;
    backing->cb_reg        = cbReg;
    backing->iova32        = iova32;
    backing->aligned_size  = alignedSize;
    backing->hw_generation = fRt->hwGeneration;
    backing->prepared      = 1u;
    backing->imported      = imported ? 1u : 0u;
    backing->coherent      = coherent ? 1u : 0u;
    backing->reserved      = 0u;
    *outCookie = backing;
    return MUYU_CDSP_OK;
}

void MuyuCdsp::freeClientDma(uint32_t, uint32_t cbReg, uint32_t iova32,
                             uint64_t alignedSize, void *cookie)
{
    auto *backing = static_cast<MuyuCdspDmaBacking *>(cookie);
    if (!backing) return;
    if (fRt && backing->hw_generation == fRt->hwGeneration) {
        unmapPagesOnCb(cbReg, iova32, alignedSize);
    }
    if (backing->desc) {
        if (backing->prepared) backing->desc->complete(kIODirectionInOut);
        backing->desc->release();
    }
    IOFreeData(backing, sizeof(MuyuCdspDmaBacking));
}

void MuyuCdsp::reserveCtrlIovaForCtxLocked(uint32_t ctxId)
{
    if (!fRt || ctxId == 0u || fRt->ctrlIova32 == 0u) return;
    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_CONTEXTS; ++i) {
        if (fRt->core.contexts[i].used && fRt->core.contexts[i].ctx_id == ctxId) {
            (void)muyu_cdsp_iova_reserve(&fRt->core.contexts[i].smmu_cb.iova,
                                         fRt->ctrlIova32, kCtrlStorageBytes);
            break;
        }
    }
}

int MuyuCdsp::acquireInvokeBusyLocked(MuyuCdspClientState *clientState,
                                      uint32_t timeoutMs,
                                      bool allowClosing)
{
    if (!fRt) return MUYU_CDSP_ERR_BAD_STATE;
    uint64_t waitDeadline = 0;
    clock_interval_to_deadline(timeoutMs, kMillisecondScale, &waitDeadline);
    while (fRt->invokeBusy && !stopRequested() &&
           (!clientState || ((allowClosing || !clientState->closing) && !clientState->hw_invalidated))) {
        const int wrc = IOLockSleepDeadline(fLock, &fRt->invokeBusy, waitDeadline, THREAD_ABORTSAFE);
        if (wrc == THREAD_TIMED_OUT || wrc == THREAD_INTERRUPTED) {
            return MUYU_CDSP_ERR_BUSY;
        }
    }
    if (stopRequested() ||
        (clientState && ((!allowClosing && clientState->closing) || clientState->hw_invalidated)) ||
        !fRt->ctrlVa || !fRt->glinkStarted || !fRt->fastrpcChan || !fRt->glinkChannelUp ||
        fRt->core.boot_state != MuyuCdspBootReady) {
        return MUYU_CDSP_ERR_BAD_STATE;
    }
    fRt->invokeBusy = true;
    return MUYU_CDSP_OK;
}

void MuyuCdsp::releaseInvokeBusyLocked()
{
    if (!fRt) return;
    fRt->invokeBusy = false;
    IOLockWakeup(fLock, &fRt->invokeBusy, false);
}

int MuyuCdsp::sendPackedControlLocked(uint32_t ctxId,
                                      const MuyuCdspMsg &msg,
                                      uint32_t alignedSize,
                                      uint32_t timeoutMs,
                                      bool onWorkerThread,
                                      int32_t *outDspRet)
{
    if (outDspRet) *outDspRet = MUYU_CDSP_ERR_PROTO;
    if (!fRt || !fRt->ctrlVa || !fRt->glinkStarted || !fRt->fastrpcChan || !fRt->glinkChannelUp ||
        !fRt->invokeLock) {
        return MUYU_CDSP_ERR_BAD_STATE;
    }

    bool waiterBooked = false;
    IOLockLock(fRt->invokeLock);
    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_INVOKES; ++i) {
        if (!fRt->waiters[i].used) {
            fRt->waiters[i].used   = true;
            fRt->waiters[i].done   = false;
            fRt->waiters[i].ctxId  = ctxId;
            fRt->waiters[i].txCtx  = msg.ctx;
            fRt->waiters[i].dspRet = 0;
            waiterBooked = true;
            break;
        }
    }
    IOLockUnlock(fRt->invokeLock);
    if (!waiterBooked) return MUYU_CDSP_ERR_BUSY;

    uint8_t wire[40];
    wr32Le(wire + 0, static_cast<uint32_t>(msg.client_id));
    wr32Le(wire + 4, static_cast<uint32_t>(msg.tid));
    wr64Le(wire + 8, msg.ctx);
    wr32Le(wire + 16, msg.handle);
    wr32Le(wire + 20, msg.sc);
    wr64Le(wire + 24, msg.addr);
    wr64Le(wire + 32, msg.size);

    cleanToPoc(fRt->ctrlVa, alignedSize);
    int sendRc = qcom_glink_send(&fRt->glink, fRt->fastrpcChan, wire, sizeof(wire));
    // Channel UP can precede the first remote RX intent. Only retry unsent
    // packets. The boot worker must service the intent request itself.
    if (onWorkerThread && sendRc == QcomGlinkAgain) {
        const uint64_t intentDeadline = nowMs() + timeoutMs;
        while (sendRc == QcomGlinkAgain && !stopRequested() && nowMs() < intentDeadline) {
            IOLockUnlock(fLock);
            IOSleep(2);
            serviceGlink(true);
            IOLockLock(fLock);
            if (stopRequested() || !fRt->glinkChannelUp || !fRt->fastrpcChan) break;
            sendRc = qcom_glink_send(&fRt->glink, fRt->fastrpcChan, wire, sizeof(wire));
        }
    }
    if (sendRc != QcomGlinkOk) {
        IOLockLock(fRt->invokeLock);
        for (uint32_t i = 0u; i < MUYU_CDSP_MAX_INVOKES; ++i) {
            if (fRt->waiters[i].used && fRt->waiters[i].txCtx == msg.ctx) {
                fRt->waiters[i].used  = false;
                fRt->waiters[i].ctxId = 0;
                break;
            }
        }
        IOLockUnlock(fRt->invokeLock);
        return MUYU_CDSP_ERR_BUSY;
    }

    int32_t dspRet = MUYU_CDSP_ERR_PROTO;
    int waitRc = MUYU_CDSP_ERR_PROTO;
    if (!onWorkerThread) {
        wakeWorker(kEvSend);
        IOLockUnlock(fLock);
        waitRc = waitInvokeReply(msg.ctx, timeoutMs, &dspRet);
        IOLockLock(fLock);
    } else {
        // Worker thread itself drives GLINK RX polling (cannot sleep in waitInvokeReply)
        IOLockUnlock(fLock);
        const uint64_t deadline = nowMs() + static_cast<uint64_t>(timeoutMs);
        while (!stopRequested()) {
            serviceGlink(true);
            bool done = false;
            IOLockLock(fRt->invokeLock);
            for (uint32_t i = 0u; i < MUYU_CDSP_MAX_INVOKES; ++i) {
                if (fRt->waiters[i].used && fRt->waiters[i].txCtx == msg.ctx) {
                    if (fRt->waiters[i].done) {
                        dspRet = fRt->waiters[i].dspRet;
                        fRt->waiters[i].used   = false;
                        fRt->waiters[i].done   = false;
                        fRt->waiters[i].ctxId  = 0;
                        fRt->waiters[i].txCtx  = 0;
                        fRt->waiters[i].dspRet = 0;
                        done   = true;
                        waitRc = MUYU_CDSP_OK;
                    }
                    break;
                }
            }
            IOLockUnlock(fRt->invokeLock);
            if (done || nowMs() >= deadline) break;
            sleepWorkerMs(2u);
        }
        if (waitRc != MUYU_CDSP_OK) {
            IOLockLock(fRt->invokeLock);
            for (uint32_t i = 0u; i < MUYU_CDSP_MAX_INVOKES; ++i) {
                if (fRt->waiters[i].used && fRt->waiters[i].txCtx == msg.ctx) {
                    fRt->waiters[i].used   = false;
                    fRt->waiters[i].done   = false;
                    fRt->waiters[i].ctxId  = 0;
                    fRt->waiters[i].txCtx  = 0;
                    fRt->waiters[i].dspRet = 0;
                    break;
                }
            }
            IOLockUnlock(fRt->invokeLock);
        }
        IOLockLock(fLock);
    }

    cleanToPoc(fRt->ctrlVa, alignedSize);
    if (outDspRet) *outDspRet = (waitRc == MUYU_CDSP_OK) ? dspRet : waitRc;
    return waitRc;
}

void MuyuCdsp::probeDspCapabilities()
{
    if (!fLock || !fRt || !fRt->ctrlVa || !fRt->glinkChannelUp) return;

    IOLockLock(fLock);
    if (fRt->core.boot_state != MuyuCdspBootReady) {
        IOLockUnlock(fLock);
        return;
    }

    uint32_t cid = 0u, cbReg = 0u;
    int32_t clid = 0;
    if (muyu_cdsp_ctx_open(&fRt->core, MuyuCdspPdRoot, 0u, &cid, &clid, &cbReg) != MUYU_CDSP_OK) {
        IOLockUnlock(fLock);
        return;
    }
    reserveCtrlIovaForCtxLocked(cid);

    const int busyRc = acquireInvokeBusyLocked(nullptr, 1500u, true);
    if (busyRc != MUYU_CDSP_OK) {
        (void)muyu_cdsp_ctx_close(&fRt->core, cid);
        IOLockUnlock(fLock);
        return;
    }

    const uint64_t ctrlIova = muyu_cdsp_smmu_compose_dsp_iova(cbReg, fRt->ctrlIova32);
    MuyuCdspPackLayout layout{};
    MuyuCdspMsg msg{};
    int32_t attachRet = MUYU_CDSP_ERR_PROTO;
    uint64_t txCtx = muyu_cdsp_next_tx_ctx(&fRt->core, MuyuCdspPdRoot);
    int rc = muyu_cdsp_pack_init_attach(fRt->ctrlVa, ctrlIova, kCtrlBufBytes,
                                        txCtx, clid, &layout, &msg);
    if (rc == MUYU_CDSP_OK) {
        rc = sendPackedControlLocked(cid, msg, layout.aligned_size, 1500u, true, &attachRet);
    }

    if (rc == MUYU_CDSP_OK && attachRet == 0) {
        int32_t infoRet = MUYU_CDSP_ERR_PROTO;
        txCtx = muyu_cdsp_next_tx_ctx(&fRt->core, MuyuCdspPdRoot);
        rc = muyu_cdsp_pack_get_dsp_info(fRt->ctrlVa, ctrlIova, kCtrlBufBytes,
                                         txCtx, clid, MUYU_CDSP_DSP_INFO_QUERY_COUNT,
                                         &layout, &msg);
        if (rc == MUYU_CDSP_OK) {
            rc = sendPackedControlLocked(cid, msg, layout.aligned_size, 1500u, true, &infoRet);
        }
        if (rc == MUYU_CDSP_OK && infoRet == 0) {
            uint32_t attrs[MUYU_CDSP_DSP_INFO_QUERY_COUNT] = {};
            (void)muyu_cdsp_unpack_dsp_info(&fRt->core, fRt->ctrlVa, &layout,
                                            attrs, MUYU_CDSP_DSP_INFO_QUERY_COUNT);
            cdspLog("DSP caps probed: arch=%#x vtcm=%lluB(page=%u cnt=%u) uns_pd=%u hvx64=%u hvx128=%u hmx=%u/%u",
                    fRt->core.board.hexagon.dsp_arch_rev,
                    static_cast<unsigned long long>(fRt->core.board.hexagon.vtcm_size_bytes),
                    fRt->core.dsp_vtcm_page, fRt->core.dsp_vtcm_count,
                    fRt->core.dsp_unsigned_pd_supported,
                    fRt->core.dsp_hvx_64b_units, fRt->core.dsp_hvx_128b_units,
                    fRt->core.dsp_hmx_depth, fRt->core.dsp_hmx_spatial);
        } else {
            cdspLog("boot DSP caps probe (HANDLE_UTILITIES) rc=%d dsp_ret=%d (non-fatal)",
                    rc, infoRet);
        }

        int32_t relRet = 0;
        txCtx = muyu_cdsp_next_tx_ctx(&fRt->core, MuyuCdspPdRoot);
        if (muyu_cdsp_pack_init_release(fRt->ctrlVa, ctrlIova, kCtrlBufBytes,
                                        txCtx, clid, &layout, &msg) == MUYU_CDSP_OK) {
            (void)sendPackedControlLocked(cid, msg, layout.aligned_size, 1000u, true, &relRet);
        }
    } else {
        cdspLog("boot RootPD INIT_ATTACH probe rc=%d dsp_ret=%d (non-fatal)", rc, attachRet);
    }

    releaseInvokeBusyLocked();
    (void)muyu_cdsp_ctx_close(&fRt->core, cid);
    IOLockUnlock(fLock);
}

int MuyuCdsp::dspInitAttach(MuyuCdspClientState *clientState,
                            uint32_t ctxId, uint32_t pdMode,
                            int32_t clientId, uint32_t cbReg,
                            int32_t *outDspRet)
{
    if (outDspRet) *outDspRet = 0;
    if (!fRt || !clientState) return MUYU_CDSP_ERR_BAD_STATE;
    reserveCtrlIovaForCtxLocked(ctxId);

    const int busyRc = acquireInvokeBusyLocked(clientState, MUYU_CDSP_DEFAULT_INVOKE_TIMEOUT_MS, false);
    if (busyRc != MUYU_CDSP_OK) return busyRc;

    const uint64_t ctrlIova = muyu_cdsp_smmu_compose_dsp_iova(cbReg, fRt->ctrlIova32);
    const uint64_t txCtx    = muyu_cdsp_next_tx_ctx(&fRt->core, pdMode);
    MuyuCdspPackLayout layout{};
    MuyuCdspMsg msg{};
    int rc = muyu_cdsp_pack_init_attach(fRt->ctrlVa, ctrlIova, kCtrlBufBytes,
                                        txCtx, clientId, &layout, &msg);
    int32_t dspRet = MUYU_CDSP_ERR_PROTO;
    if (rc == MUYU_CDSP_OK) {
        rc = sendPackedControlLocked(ctxId, msg, layout.aligned_size,
                                     MUYU_CDSP_DEFAULT_INVOKE_TIMEOUT_MS, false, &dspRet);
    }
    releaseInvokeBusyLocked();

    if (outDspRet) *outDspRet = dspRet;
    if (rc != MUYU_CDSP_OK || dspRet != 0) {
        cdspLog("INIT_ATTACH(pd=%u clid=%d cb=%u) failed: rc=%d dsp_ret=%d",
                pdMode, clientId, cbReg, rc, dspRet);
    }
    return rc;
}

int MuyuCdsp::dspInitCreate(MuyuCdspClientState *clientState,
                            task_t clientTask,
                            uint32_t ctxId, int32_t clientId, uint32_t cbReg,
                            const MuyuCdspInitCreateIn *in,
                            void **outShellCookie, uint32_t *outShellIova32,
                            uint64_t *outShellAligned,
                            void **outInitmemCookie, uint32_t *outInitmemIova32,
                            uint64_t *outInitmemAligned,
                            int32_t *outDspRet)
{
    if (outShellCookie)    *outShellCookie    = nullptr;
    if (outShellIova32)    *outShellIova32    = 0u;
    if (outShellAligned)   *outShellAligned   = 0ULL;
    if (outInitmemCookie)  *outInitmemCookie  = nullptr;
    if (outInitmemIova32)  *outInitmemIova32  = 0u;
    if (outInitmemAligned) *outInitmemAligned = 0ULL;
    if (outDspRet)         *outDspRet         = 0;

    if (!fRt || !clientState || !clientTask || !in || in->shell_len == 0u ||
        in->shell_len > MUYU_CDSP_MAX_SHELL_BYTES || in->shell_user_va == 0ULL) {
        return MUYU_CDSP_ERR_INVAL;
    }

    reserveCtrlIovaForCtxLocked(ctxId);

    MuyuCdspContextEntry *ctx = nullptr;
    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_CONTEXTS; ++i) {
        if (fRt->core.contexts[i].used && fRt->core.contexts[i].ctx_id == ctxId) {
            ctx = &fRt->core.contexts[i];
            break;
        }
    }
    if (!ctx) return MUYU_CDSP_ERR_NOENT;

    const bool coherent = (ctx->smmu_cb.coherency == MuyuCdspDmaCoherent);
    const uint32_t shellAligned = muyu_cdsp_iova_align_up(in->shell_len, MUYU_CDSP_PAGE_SIZE);
    const uint32_t initReq = muyu_cdsp_init_mem_bytes(in->shell_len, in->init_mem_bytes);
    const uint32_t initAligned = muyu_cdsp_iova_align_up(initReq, MUYU_CDSP_PAGE_SIZE);
    if (shellAligned == 0u || initAligned == 0u || initAligned > MUYU_CDSP_MAX_INIT_MEM_BYTES) {
        return MUYU_CDSP_ERR_INVAL;
    }

    const uint32_t shellIova32 = muyu_cdsp_iova_alloc(&ctx->smmu_cb.iova, shellAligned, MUYU_CDSP_PAGE_SIZE);
    if (shellIova32 == 0u) return MUYU_CDSP_ERR_NOMEM;

    const uint32_t initAlignReq = (initAligned >= MUYU_CDSP_IOVA_BLOCK_SIZE)
                                ? MUYU_CDSP_IOVA_BLOCK_SIZE : MUYU_CDSP_PAGE_SIZE;
    uint32_t initIova32 = muyu_cdsp_iova_alloc(&ctx->smmu_cb.iova, initAligned, initAlignReq);
    if (initIova32 == 0u && initAlignReq > MUYU_CDSP_PAGE_SIZE) {
        initIova32 = muyu_cdsp_iova_alloc(&ctx->smmu_cb.iova, initAligned, MUYU_CDSP_PAGE_SIZE);
    }
    if (initIova32 == 0u) {
        (void)muyu_cdsp_iova_free(&ctx->smmu_cb.iova, shellIova32);
        return MUYU_CDSP_ERR_NOMEM;
    }

    auto allocZeroKernelDma = [&](uint32_t alignedBytes, uint32_t iova32,
                                  const MuyuCdspInitCreateIn *copyShellFrom,
                                  MuyuCdspDmaBacking **outBacking) -> int {
        *outBacking = nullptr;
        IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            IOOptionBits(kIODirectionInOut),
            static_cast<vm_size_t>(alignedBytes),
            MUYU_CDSP_PAGE_SIZE);
        if (!desc) return MUYU_CDSP_ERR_NOMEM;
        if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            desc->release();
            return MUYU_CDSP_ERR_NOMEM;
        }
        auto *va = static_cast<uint8_t *>(desc->getBytesNoCopy());
        if (!va) {
            desc->complete(kIODirectionInOut);
            desc->release();
            return MUYU_CDSP_ERR_NOMEM;
        }
        memset(va, 0, alignedBytes);
        if (copyShellFrom) {
            IOMemoryDescriptor *um = IOMemoryDescriptor::withAddressRange(
                static_cast<mach_vm_address_t>(copyShellFrom->shell_user_va),
                static_cast<mach_vm_size_t>(copyShellFrom->shell_len),
                kIODirectionOut,
                clientTask);
            if (!um || um->prepare(kIODirectionOut) != kIOReturnSuccess) {
                if (um) um->release();
                desc->complete(kIODirectionInOut);
                desc->release();
                return MUYU_CDSP_ERR_INVAL;
            }
            const IOByteCount got = um->readBytes(0, va, static_cast<IOByteCount>(copyShellFrom->shell_len));
            um->complete(kIODirectionOut);
            um->release();
            if (got != static_cast<IOByteCount>(copyShellFrom->shell_len)) {
                desc->complete(kIODirectionInOut);
                desc->release();
                return MUYU_CDSP_ERR_INVAL;
            }
        }
        cleanToPoc(va, alignedBytes);

        const int mapRc = mapPagesOnCb(cbReg, iova32, desc, alignedBytes, coherent);
        if (mapRc != MUYU_CDSP_OK) {
            desc->complete(kIODirectionInOut);
            desc->release();
            return mapRc;
        }

        auto *backing = static_cast<MuyuCdspDmaBacking *>(IOMallocData(sizeof(MuyuCdspDmaBacking)));
        if (!backing) {
            unmapPagesOnCb(cbReg, iova32, alignedBytes);
            desc->complete(kIODirectionInOut);
            desc->release();
            return MUYU_CDSP_ERR_NOMEM;
        }
        backing->desc          = desc;
        backing->cb_reg        = cbReg;
        backing->iova32        = iova32;
        backing->aligned_size  = alignedBytes;
        backing->hw_generation = fRt->hwGeneration;
        backing->prepared      = 1u;
        backing->imported      = 0u;
        backing->coherent      = coherent ? 1u : 0u;
        backing->reserved      = 0u;
        *outBacking = backing;
        return MUYU_CDSP_OK;
    };

    MuyuCdspDmaBacking *shellBacking = nullptr;
    MuyuCdspDmaBacking *initBacking  = nullptr;
    int rc = allocZeroKernelDma(shellAligned, shellIova32, in, &shellBacking);
    if (rc == MUYU_CDSP_OK) {
        rc = allocZeroKernelDma(initAligned, initIova32, nullptr, &initBacking);
    }
    if (rc != MUYU_CDSP_OK) {
        if (initBacking)  freeClientDma(ctxId, cbReg, initIova32, initAligned, initBacking);
        if (shellBacking) freeClientDma(ctxId, cbReg, shellIova32, shellAligned, shellBacking);
        (void)muyu_cdsp_iova_free(&ctx->smmu_cb.iova, initIova32);
        (void)muyu_cdsp_iova_free(&ctx->smmu_cb.iova, shellIova32);
        return rc;
    }

    const int busyRc = acquireInvokeBusyLocked(clientState, MUYU_CDSP_DEFAULT_INVOKE_TIMEOUT_MS, false);
    if (busyRc != MUYU_CDSP_OK) {
        freeClientDma(ctxId, cbReg, initIova32, initAligned, initBacking);
        freeClientDma(ctxId, cbReg, shellIova32, shellAligned, shellBacking);
        return busyRc;
    }

    const uint64_t ctrlIova   = muyu_cdsp_smmu_compose_dsp_iova(cbReg, fRt->ctrlIova32);
    const uint64_t shellDsp   = muyu_cdsp_smmu_compose_dsp_iova(cbReg, shellIova32);
    const uint64_t initmemDsp = muyu_cdsp_smmu_compose_dsp_iova(cbReg, initIova32);
    const uint64_t txCtx      = muyu_cdsp_next_tx_ctx(&fRt->core, MuyuCdspPdUser);

    MuyuCdspPackLayout layout{};
    MuyuCdspMsg msg{};
    rc = muyu_cdsp_pack_init_create(fRt->ctrlVa, ctrlIova, kCtrlBufBytes,
                                    txCtx, clientId, in->comm,
                                    shellDsp, in->shell_len,
                                    initmemDsp, static_cast<uint64_t>(initAligned),
                                    in->attrs, in->sig_len,
                                    &layout, &msg);
    int32_t dspRet = MUYU_CDSP_ERR_PROTO;
    if (rc == MUYU_CDSP_OK) {
        rc = sendPackedControlLocked(ctxId, msg, layout.aligned_size,
                                     MUYU_CDSP_DEFAULT_INVOKE_TIMEOUT_MS, false, &dspRet);
    }
    releaseInvokeBusyLocked();

    if (outDspRet) *outDspRet = dspRet;
    if (rc != MUYU_CDSP_OK || dspRet != 0 || clientState->hw_invalidated || clientState->closing) {
        cdspLog("INIT_CREATE(clid=%d cb=%u attrs=%#x shell=%uB initmem=%uB) failed: rc=%d dsp_ret=%d inv=%u",
                clientId, cbReg, in->attrs, in->shell_len, initAligned, rc, dspRet,
                clientState->hw_invalidated);
        freeClientDma(ctxId, cbReg, initIova32, initAligned, initBacking);
        freeClientDma(ctxId, cbReg, shellIova32, shellAligned, shellBacking);
        return (clientState->hw_invalidated || clientState->closing) ? MUYU_CDSP_ERR_BAD_STATE : rc;
    }

    if (outShellCookie)    *outShellCookie    = shellBacking;
    if (outShellIova32)    *outShellIova32    = shellIova32;
    if (outShellAligned)   *outShellAligned   = shellAligned;
    if (outInitmemCookie)  *outInitmemCookie  = initBacking;
    if (outInitmemIova32)  *outInitmemIova32  = initIova32;
    if (outInitmemAligned) *outInitmemAligned = initAligned;
    cdspLog("INIT_CREATE ok: clid=%d cb=%u attrs=%#x shell=%uB initmem=%uB",
            clientId, cbReg, in->attrs, in->shell_len, initAligned);
    return MUYU_CDSP_OK;
}

void MuyuCdsp::dspInitRelease(MuyuCdspClientState *clientState,
                              uint32_t ctxId, uint32_t pdMode,
                              int32_t clientId, uint32_t cbReg)
{
    if (!fRt || clientId <= 0 || stopRequested() ||
        !fRt->glinkChannelUp || fRt->core.boot_state != MuyuCdspBootReady) {
        return;
    }
    if (acquireInvokeBusyLocked(clientState, 1000u, true) != MUYU_CDSP_OK) {
        return;
    }
    const uint64_t ctrlIova = muyu_cdsp_smmu_compose_dsp_iova(cbReg, fRt->ctrlIova32);
    const uint64_t txCtx    = muyu_cdsp_next_tx_ctx(&fRt->core, pdMode);
    MuyuCdspPackLayout layout{};
    MuyuCdspMsg msg{};
    int32_t dspRet = 0;
    if (muyu_cdsp_pack_init_release(fRt->ctrlVa, ctrlIova, kCtrlBufBytes,
                                    txCtx, clientId, &layout, &msg) == MUYU_CDSP_OK) {
        (void)sendPackedControlLocked(ctxId, msg, layout.aligned_size, 1000u, false, &dspRet);
    }
    releaseInvokeBusyLocked();
}

int MuyuCdsp::dspMemMap(MuyuCdspClientState *clientState,
                        uint32_t ctxId, uint32_t pdMode,
                        int32_t clientId, uint32_t cbReg, uint32_t bufId,
                        uint32_t flags, uint64_t dspIova, uint64_t alignedSize,
                        uint64_t *outDspVaddr, int32_t *outDspRet)
{
    if (outDspVaddr) *outDspVaddr = 0ULL;
    if (outDspRet)   *outDspRet   = MUYU_CDSP_ERR_PROTO;
    if (!fRt || !clientState || clientId <= 0 || bufId == 0u) return MUYU_CDSP_ERR_INVAL;

    const int busyRc = acquireInvokeBusyLocked(clientState, MUYU_CDSP_DEFAULT_INVOKE_TIMEOUT_MS, false);
    if (busyRc != MUYU_CDSP_OK) return busyRc;

    const uint64_t ctrlIova = muyu_cdsp_smmu_compose_dsp_iova(cbReg, fRt->ctrlIova32);
    const uint64_t txCtx    = muyu_cdsp_next_tx_ctx(&fRt->core, pdMode);
    const uint32_t mapFlags = ((flags & MUYU_CDSP_MEM_FLAG_STATIC_RO) != 0u)
                            ? MUYU_CDSP_FASTRPC_MAP_STATIC
                            : MUYU_CDSP_FASTRPC_MAP_FD;

    MuyuCdspPackLayout layout{};
    MuyuCdspMsg msg{};
    const bool heap = (flags & MUYU_CDSP_MEM_FLAG_HEAP) != 0u;
    int rc;
    if (heap) {
        // INIT_MMAP with ADSP_MMAP_ADD_PAGES supplies UserPD loader memory.
        uint8_t req[24] = {}, page[16] = {};
        wr32Le(req, clientId);
        wr32Le(req + 4, 0x1000u);
        wr32Le(req + 16, sizeof(page));
        wr64Le(page, dspIova);
        wr64Le(page + 8, alignedSize);
        MuyuCdspPackArg args[3] = {};
        args[0].in_ptr = req;
        args[0].len = sizeof(req);
        args[1].in_ptr = page;
        args[1].len = sizeof(page);
        args[2].len = 8u;
        rc = muyu_cdsp_pack_invoke(fRt->ctrlVa, ctrlIova, kCtrlBufBytes, 0, clientId, txCtx,
                                   MUYU_CDSP_HANDLE_INIT, muyu_cdsp_scalars(0, 4, 2, 1, 0, 0),
                                   args, &layout, &msg);
    } else {
        rc = muyu_cdsp_pack_mem_map(fRt->ctrlVa, ctrlIova, kCtrlBufBytes,
                                    txCtx, clientId, static_cast<int32_t>(bufId),
                                    mapFlags, dspIova, alignedSize, &layout, &msg);
    }
    int32_t dspRet = MUYU_CDSP_ERR_PROTO;
    if (rc == MUYU_CDSP_OK) {
        rc = sendPackedControlLocked(ctxId, msg, layout.aligned_size,
                                     MUYU_CDSP_DEFAULT_INVOKE_TIMEOUT_MS, false, &dspRet);
    }
    uint64_t vaddr = 0ULL;
    if (rc == MUYU_CDSP_OK && dspRet == 0) {
        if (heap) {
            memcpy(&vaddr, fRt->ctrlVa + layout.arg_off[2], sizeof(vaddr));
            cdspLog("ADD_PAGES fd=%u size=%llu va=%#llx", bufId,
                    (unsigned long long)alignedSize, (unsigned long long)vaddr);
        } else {
            rc = muyu_cdsp_unpack_mem_map_rsp(fRt->ctrlVa, &layout, &vaddr);
        }
    } else {
        cdspLog("MEM_MAP clid=%d fd=%u flags=%u rc=%d dsp=%#x", clientId, bufId, mapFlags, rc, (unsigned)dspRet);
    }
    releaseInvokeBusyLocked();

    if (outDspVaddr) *outDspVaddr = vaddr;
    if (outDspRet)   *outDspRet   = dspRet;
    return rc;
}

void MuyuCdsp::dspMemUnmap(MuyuCdspClientState *clientState,
                           uint32_t ctxId, uint32_t pdMode,
                           int32_t clientId, uint32_t cbReg, uint32_t bufId,
                           uint64_t dspVaddr, uint64_t alignedSize)
{
    if (!fRt || clientId <= 0 || stopRequested() ||
        !fRt->glinkChannelUp || fRt->core.boot_state != MuyuCdspBootReady) {
        return;
    }
    if (acquireInvokeBusyLocked(clientState, 1000u, true) != MUYU_CDSP_OK) {
        return;
    }
    const uint64_t ctrlIova = muyu_cdsp_smmu_compose_dsp_iova(cbReg, fRt->ctrlIova32);
    const uint64_t txCtx    = muyu_cdsp_next_tx_ctx(&fRt->core, pdMode);
    MuyuCdspPackLayout layout{};
    MuyuCdspMsg msg{};
    int32_t dspRet = 0;
    const auto *slot = muyu_cdsp_client_find_buf(clientState, bufId);
    if (slot && (slot->flags & MUYU_CDSP_MEM_FLAG_HEAP)) {
        uint8_t req[24] = {};
        wr32Le(req, clientId);
        wr64Le(req + 8, dspVaddr);
        wr64Le(req + 16, alignedSize);
        MuyuCdspPackArg arg = {};
        arg.in_ptr = req;
        arg.len = sizeof(req);
        if (muyu_cdsp_pack_invoke(fRt->ctrlVa, ctrlIova, kCtrlBufBytes, 0, clientId, txCtx,
                                  MUYU_CDSP_HANDLE_INIT, muyu_cdsp_scalars(0, 5, 1, 0, 0, 0),
                                  &arg, &layout, &msg) == MUYU_CDSP_OK) {
            (void)sendPackedControlLocked(ctxId, msg, layout.aligned_size, 1000u, false, &dspRet);
        }
    } else if (muyu_cdsp_pack_mem_unmap(fRt->ctrlVa, ctrlIova, kCtrlBufBytes,
                                 txCtx, clientId, static_cast<int32_t>(bufId),
                                 dspVaddr, alignedSize, &layout, &msg) == MUYU_CDSP_OK) {
        (void)sendPackedControlLocked(ctxId, msg, layout.aligned_size, 1000u, false, &dspRet);
    }
    releaseInvokeBusyLocked();
}

int MuyuCdsp::waitInvokeReply(uint64_t txCtx, uint32_t timeoutMs, int32_t *outDspRet)
{
    if (!fRt->invokeLock) return MUYU_CDSP_ERR_BAD_STATE;
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);

    int rc = MUYU_CDSP_ERR_PROTO;
    IOLockLock(fRt->invokeLock);
    InvokeWaiter *slot = nullptr;
    for (uint32_t i = 0; i < MUYU_CDSP_MAX_INVOKES; ++i) {
        if (fRt->waiters[i].used && fRt->waiters[i].txCtx == txCtx) {
            slot = &fRt->waiters[i];
            break;
        }
    }
    if (slot) {
        while (!slot->done && !stopRequested()) {
            const int waitRc = IOLockSleepDeadline(fRt->invokeLock, slot, deadline, THREAD_ABORTSAFE);
            if (waitRc == THREAD_TIMED_OUT || waitRc == THREAD_INTERRUPTED) break;
        }
        if (slot->done) {
            *outDspRet = slot->dspRet;
            rc = MUYU_CDSP_OK;
        }
        slot->used   = false;
        slot->done   = false;
        slot->ctxId  = 0;
        slot->txCtx  = 0;
        slot->dspRet = 0;
    }
    IOLockUnlock(fRt->invokeLock);
    return rc;
}

int MuyuCdsp::executeClientInvoke(MuyuCdspClientState *clientState,
                                  task_t clientTask,
                                  const MuyuCdspInvokeIn *in,
                                  MuyuCdspInvokeOut *out)
{
    if (!fRt || !clientState || !fRt->ctrlVa || !fRt->glinkStarted ||
        !fRt->fastrpcChan || !fRt->glinkChannelUp) {
        out->status = MUYU_CDSP_ERR_BAD_STATE;
        return MUYU_CDSP_ERR_BAD_STATE;
    }

    const uint32_t inBufs  = muyu_cdsp_sc_inbufs(in->sc);
    const uint32_t outBufs = muyu_cdsp_sc_outbufs(in->sc);
    const uint32_t nBufs   = inBufs + outBufs;
    const uint32_t total   = muyu_cdsp_sc_total(in->sc);

    // Heap-allocate scratch storage for inline args + pack layout (keeps stack frame < 2048 B!)
    struct InvokeScratch {
        MuyuCdspPackLayout layout;
        MuyuCdspMsg        msg;
        const void        *inPtrs[MUYU_CDSP_MAX_INVOKE_ARGS];
        void              *outPtrs[MUYU_CDSP_MAX_INVOKE_ARGS];
        uint8_t            inlineBuf[MUYU_CDSP_MAX_INLINE_BYTES];
    };
    auto *sc = static_cast<InvokeScratch *>(IOMallocData(sizeof(InvokeScratch)));
    if (!sc) {
        out->status = MUYU_CDSP_ERR_NOMEM;
        return MUYU_CDSP_ERR_NOMEM;
    }
    memset(sc, 0, sizeof(InvokeScratch));

    uint32_t cursor = 0;
    int rc = MUYU_CDSP_OK;
    for (uint32_t i = 0; i < nBufs && rc == MUYU_CDSP_OK; ++i) {
        const MuyuCdspInvokeArg &a = in->args[i];
        if (a.buf_id != 0u || a.length == 0u) continue;
        if (a.length > MUYU_CDSP_MAX_INLINE_BYTES - cursor) {
            rc = MUYU_CDSP_ERR_INVAL;
            break;
        }
        uint8_t *slotPtr = sc->inlineBuf + cursor;
        cursor += static_cast<uint32_t>(a.length);
        if (i < inBufs) {
            IOMemoryDescriptor *um = IOMemoryDescriptor::withAddressRange(
                static_cast<mach_vm_address_t>(a.ptr_or_offset),
                static_cast<mach_vm_size_t>(a.length),
                kIODirectionOut,
                clientTask);
            if (!um || um->prepare(kIODirectionOut) != kIOReturnSuccess) {
                if (um) um->release();
                rc = MUYU_CDSP_ERR_INVAL;
                break;
            }
            const IOByteCount got = um->readBytes(0, slotPtr, static_cast<IOByteCount>(a.length));
            um->complete(kIODirectionOut);
            um->release();
            if (got != static_cast<IOByteCount>(a.length)) {
                rc = MUYU_CDSP_ERR_INVAL;
                break;
            }
            sc->inPtrs[i] = slotPtr;
        } else {
            sc->outPtrs[i] = slotPtr;
        }
    }

    const uint32_t timeoutMs = muyu_cdsp_clamp_timeout_ms(in->timeout_ms);
    const bool listener = in->handle == MUYU_CDSP_HANDLE_LISTENER;
    bool &busy = listener ? fRt->listenerBusy : fRt->invokeBusy;
    const uint32_t offset = listener ? kCtrlBufBytes : 0u;
    bool holdsInvokeBusy = false;
    if (rc == MUYU_CDSP_OK) {
        // Both slots use the same wake event, including on teardown.
        uint64_t waitDeadline = 0;
        clock_interval_to_deadline(timeoutMs, kMillisecondScale, &waitDeadline);
        while (busy && !stopRequested() &&
               !clientState->closing && !clientState->hw_invalidated) {
            const int wrc = IOLockSleepDeadline(fLock, &fRt->invokeBusy, waitDeadline, THREAD_ABORTSAFE);
            if (wrc == THREAD_TIMED_OUT || wrc == THREAD_INTERRUPTED) {
                rc = MUYU_CDSP_ERR_BUSY;
                break;
            }
        }
        if (rc == MUYU_CDSP_OK) {
            if (stopRequested() || clientState->closing || clientState->hw_invalidated ||
                !fRt->ctrlVa || !fRt->glinkStarted || !fRt->fastrpcChan || !fRt->glinkChannelUp ||
                fRt->core.boot_state != MuyuCdspBootReady || clientState->ctx_id != in->ctx_id) {
                rc = MUYU_CDSP_ERR_BAD_STATE;
            } else {
                busy = true;
                holdsInvokeBusy = true;
            }
        }
    }

    // Munmap/Close can start while this invoke sleeps on the shared buffer.
    if (rc == MUYU_CDSP_OK && clientState->teardown_active) rc = MUYU_CDSP_ERR_BAD_STATE;
    for (uint32_t i = 0; rc == MUYU_CDSP_OK && i < total; ++i) {
        if (!in->args[i].buf_id) continue;
        const auto *slot = muyu_cdsp_client_find_buf(clientState, in->args[i].buf_id);
        if (!slot || slot->unmapping) rc = MUYU_CDSP_ERR_BUSY;
    }

    uint8_t *ctrl = holdsInvokeBusy ? fRt->ctrlVa + offset : nullptr;
    int32_t finalDspRet = MUYU_CDSP_ERR_PROTO;
    bool completedInvoke = false;
    uint64_t txCtx = 0;
    if (rc == MUYU_CDSP_OK) {
        uint32_t cbReg = 0;
        for (uint32_t i = 0; i < MUYU_CDSP_MAX_CONTEXTS; ++i) {
            if (fRt->core.contexts[i].used && fRt->core.contexts[i].ctx_id == in->ctx_id) {
                cbReg = fRt->core.contexts[i].smmu_cb.cb_reg;
                break;
            }
        }
        const uint64_t ctrlIova = muyu_cdsp_smmu_compose_dsp_iova(cbReg, fRt->ctrlIova32 + offset);
        rc = muyu_cdsp_invoke_begin(&fRt->core, in, sc->inPtrs,
                                    ctrl, ctrlIova, kCtrlBufBytes,
                                    &sc->layout, &sc->msg, &txCtx);
    }

    if (rc == MUYU_CDSP_OK) {
        // Clean/invalidate any mapped non-coherent client DMA buffers BEFORE DSP access
        for (uint32_t i = 0u; i < total && i < MUYU_CDSP_MAX_INVOKE_ARGS; ++i) {
            const MuyuCdspInvokeArg &a = in->args[i];
            if (a.buf_id == 0u || a.length == 0u) continue;
            MuyuCdspClientBuf *slot = muyu_cdsp_client_find_buf(clientState, a.buf_id);
            if (!slot || !slot->backing_cookie) continue;
            const auto *backing = static_cast<const MuyuCdspDmaBacking *>(slot->backing_cookie);
            const MuyuCdspDmaCoherency coh = backing->coherent
                                           ? MuyuCdspDmaCoherent
                                           : MuyuCdspDmaNonCoherent;
            const MuyuCdspCacheOps cops = muyu_cdsp_dma_cache_ops(coh, MuyuCdspDmaBidirectional);
            if (cops.clean_before_dsp) {
                cleanClientDmaRange(backing, a.ptr_or_offset, a.length);
            }
        }

        // Reserve reply waiter before transmitting on GLINK
        bool waiterBooked = false;
        IOLockLock(fRt->invokeLock);
        for (uint32_t i = 0; i < MUYU_CDSP_MAX_INVOKES; ++i) {
            if (!fRt->waiters[i].used) {
                fRt->waiters[i].used   = true;
                fRt->waiters[i].done   = false;
                fRt->waiters[i].ctxId  = in->ctx_id;
                fRt->waiters[i].txCtx  = txCtx;
                fRt->waiters[i].dspRet = 0;
                waiterBooked = true;
                break;
            }
        }
        IOLockUnlock(fRt->invokeLock);

        if (!waiterBooked) {
            ++fRt->unsent.waiter;
            rc = MUYU_CDSP_ERR_BUSY;
            (void)muyu_cdsp_invoke_complete(&fRt->core, txCtx, rc, nullptr, nullptr, nullptr, out);
        } else {
            uint8_t wire[40];
            wr32Le(wire + 0, static_cast<uint32_t>(sc->msg.client_id));
            wr32Le(wire + 4, static_cast<uint32_t>(sc->msg.tid));
            wr64Le(wire + 8, sc->msg.ctx);
            wr32Le(wire + 16, sc->msg.handle);
            wr32Le(wire + 20, sc->msg.sc);
            wr64Le(wire + 24, sc->msg.addr);
            wr64Le(wire + 32, sc->msg.size);

            cleanToPoc(ctrl, sc->layout.aligned_size);
            const int sendRc = fRt->unsent.post(fRt->glink, fRt->fastrpcChan, wire, [this] {
                wakeWorker(kEvSend);
            });
            if (sendRc != QcomGlinkOk) {
                IOLockLock(fRt->invokeLock);
                for (uint32_t i = 0; i < MUYU_CDSP_MAX_INVOKES; ++i) {
                    if (fRt->waiters[i].used && fRt->waiters[i].txCtx == txCtx) {
                        fRt->waiters[i].used  = false;
                        fRt->waiters[i].ctxId = 0;
                        break;
                    }
                }
                IOLockUnlock(fRt->invokeLock);
                rc = MUYU_CDSP_ERR_BUSY;
                (void)muyu_cdsp_invoke_complete(&fRt->core, txCtx, rc, nullptr, nullptr, nullptr, out);
            } else {
                wakeWorker(kEvSend);
                // Release fLock while waiting for GLINK reply so worker thread can service RX;
                // busy remains held so no other invoke can overwrite fRt->ctrlVa.
                IOLockUnlock(fLock);
                int32_t dspRet = MUYU_CDSP_ERR_PROTO;
                const int waitRc = waitInvokeReply(txCtx, timeoutMs, &dspRet);
                IOLockLock(fLock);

                finalDspRet = (waitRc == MUYU_CDSP_OK) ? dspRet : waitRc;

                // Invalidate/clean ctrlVa to PoC AFTER DSP reply BEFORE unpacking inline outputs!
                cleanToPoc(ctrl, sc->layout.aligned_size);

                // Invalidate any mapped non-coherent client DMA buffers AFTER DSP writes!
                if (!clientState->hw_invalidated && fRt->core.boot_state == MuyuCdspBootReady) {
                    for (uint32_t i = 0u; i < total && i < MUYU_CDSP_MAX_INVOKE_ARGS; ++i) {
                        const MuyuCdspInvokeArg &a = in->args[i];
                        if (a.buf_id == 0u || a.length == 0u) continue;
                        MuyuCdspClientBuf *slot = muyu_cdsp_client_find_buf(clientState, a.buf_id);
                        if (!slot || !slot->backing_cookie) continue;
                        const auto *backing = static_cast<const MuyuCdspDmaBacking *>(slot->backing_cookie);
                        const MuyuCdspDmaCoherency coh = backing->coherent
                                                       ? MuyuCdspDmaCoherent
                                                       : MuyuCdspDmaNonCoherent;
                        const MuyuCdspCacheOps cops = muyu_cdsp_dma_cache_ops(coh, MuyuCdspDmaBidirectional);
                        if (cops.invalidate_after_dsp) {
                            cleanClientDmaRange(backing, a.ptr_or_offset, a.length);
                        }
                    }
                }

                rc = muyu_cdsp_invoke_complete(&fRt->core, txCtx, finalDspRet,
                                               ctrl, &sc->layout, sc->outPtrs, out);
                completedInvoke = true;
            }
        }
    }

    // Release shared ctrlVa ownership BEFORE copying unpacked inline outputs back to userspace
    if (holdsInvokeBusy) {
        busy = false;
        IOLockWakeup(fLock, &fRt->invokeBusy, false);
    }

    if (completedInvoke && rc == MUYU_CDSP_OK && finalDspRet == 0) {
        for (uint32_t i = inBufs; i < nBufs; ++i) {
            const MuyuCdspInvokeArg &a = in->args[i];
            if (a.buf_id != 0u || a.length == 0u || !sc->outPtrs[i]) continue;
            IOMemoryDescriptor *um = IOMemoryDescriptor::withAddressRange(
                static_cast<mach_vm_address_t>(a.ptr_or_offset),
                static_cast<mach_vm_size_t>(a.length),
                kIODirectionIn,
                clientTask);
            if (!um) {
                rc = MUYU_CDSP_ERR_NOMEM;
                out->status = rc;
                break;
            }
            if (um->prepare(kIODirectionIn) != kIOReturnSuccess) {
                um->release();
                rc = MUYU_CDSP_ERR_INVAL;
                out->status = rc;
                break;
            }
            const IOByteCount wrote = um->writeBytes(0, sc->outPtrs[i], static_cast<IOByteCount>(a.length));
            um->complete(kIODirectionIn);
            um->release();
            if (wrote != static_cast<IOByteCount>(a.length)) {
                rc = MUYU_CDSP_ERR_INVAL;
                out->status = rc;
                break;
            }
        }
    }

    if (rc != MUYU_CDSP_OK && out->status == MUYU_CDSP_OK) {
        out->status = rc;
    }

    IOFreeData(sc, sizeof(InvokeScratch));
    return rc;
}

IOReturn MuyuCdsp::dispatchUserClient(MuyuCdspClientState *clientState,
                                      task_t clientTask,
                                      uint32_t selector,
                                      const void *inBuf, size_t inSize,
                                      void *outBuf, size_t *outSize)
{
    if (!fLock || !fRt || !clientState) return kIOReturnNotReady;

    KernelUcCtx kctx = { this, clientTask, clientState };
    MuyuCdspUcBackend be{};
    be.ctx              = &kctx;
    be.alloc_dma        = ucAllocDma;
    be.free_dma         = ucFreeDma;
    be.execute_invoke   = ucExecuteInvoke;
    be.apply_rails      = ucApplyRails;
    be.dsp_init_attach  = ucDspInitAttach;
    be.dsp_init_create  = ucDspInitCreate;
    be.dsp_init_release = ucDspInitRelease;
    be.dsp_mem_map      = ucDspMemMap;
    be.dsp_mem_unmap    = ucDspMemUnmap;

    const bool isCtrlOp = (selector == MuyuCdspMethodInitAttach ||
                           selector == MuyuCdspMethodInitCreate ||
                           selector == MuyuCdspMethodMmap ||
                           selector == MuyuCdspMethodMunmap ||
                           selector == MuyuCdspMethodClose);

    IOLockLock(fLock);
    if (clientState->closing) {
        IOLockUnlock(fLock);
        return kIOReturnNotReady;
    }
    // Count sleepers too. Teardown must drain them before unlinking the client.
    clientState->active_ops++;
    while (isCtrlOp && clientState->ctrl_in_progress &&
           !clientState->closing && !clientState->hw_invalidated) {
        const int wrc = IOLockSleep(fLock, &clientState->ctrl_in_progress, THREAD_ABORTSAFE);
        if (wrc == THREAD_INTERRUPTED || clientState->closing) {
            if (--clientState->active_ops == 0u && clientState->closing)
                IOLockWakeup(fLock, clientState, false);
            IOLockUnlock(fLock);
            return wrc == THREAD_INTERRUPTED ? kIOReturnAborted : kIOReturnNotReady;
        }
    }
    // The portable dispatcher owns ctrl_in_progress across lock-dropping RPCs.
    const uint32_t prevCtxId = clientState->ctx_id;
    const int rc = muyu_cdsp_uc_dispatch(
        &fRt->core, clientState, &be, selector, inBuf, inSize, outBuf, outSize);
    if (rc == MUYU_CDSP_OK && prevCtxId == 0u && clientState->ctx_id != 0u) {
        reserveCtrlIovaForCtxLocked(clientState->ctx_id);
    }
    if (isCtrlOp) {
        IOLockWakeup(fLock, &clientState->ctrl_in_progress, false);
    }
    if (clientState->active_ops > 0u) clientState->active_ops--;
    if (clientState->closing && clientState->active_ops == 0u &&
        !muyu_cdsp_client_has_in_flight(&fRt->core, clientState)) {
        IOLockWakeup(fLock, clientState, false);
    }
    IOLockUnlock(fLock);

    if (selector == MuyuCdspMethodInvoke || selector == MuyuCdspMethodInitAttach ||
        selector == MuyuCdspMethodInitCreate || selector == MuyuCdspMethodClose) {
        publishDiagnostics();
    }

    switch (rc) {
    case MUYU_CDSP_OK:             return kIOReturnSuccess;
    case MUYU_CDSP_ERR_INVAL:      return kIOReturnBadArgument;
    case MUYU_CDSP_ERR_PERM:       return kIOReturnNotPrivileged;
    case MUYU_CDSP_ERR_NOMEM:      return kIOReturnNoMemory;
    case MUYU_CDSP_ERR_BUSY:       return kIOReturnBusy;
    case MUYU_CDSP_ERR_BAD_STATE:  return kIOReturnNotReady;
    default:                       return kIOReturnError;
    }
}

void MuyuCdsp::teardownUserClient(MuyuCdspClientState *clientState)
{
    if (!fLock || !fRt || !clientState) return;
    KernelUcCtx kctx = { this, nullptr, clientState };
    MuyuCdspUcBackend be{};
    be.ctx              = &kctx;
    be.free_dma         = ucFreeDma;
    be.apply_rails      = ucApplyRails;
    be.dsp_init_release = ucDspInitRelease;
    be.dsp_mem_unmap    = ucDspMemUnmap;

    IOLockLock(fLock);
    clientState->closing = 1u;
    // Wake any queued invoke or control op from this client waiting on shared locks
    IOLockWakeup(fLock, &clientState->ctrl_in_progress, false);
    IOLockWakeup(fLock, &fRt->invokeBusy, false);

    // Wait cleanly for active_ops == 0 and in_flight_invokes == 0 before tearing down
    // DMA buffers, SMMU mappings, context slot, perf vote, and freeing fState.
    uint64_t deadline = 0;
    clock_interval_to_deadline(MUYU_CDSP_MAX_INVOKE_TIMEOUT_MS + 2000u, kMillisecondScale, &deadline);
    bool forcedWake = false;
    while (clientState->active_ops > 0u ||
           muyu_cdsp_client_has_in_flight(&fRt->core, clientState)) {
        const int wrc = IOLockSleepDeadline(fLock, clientState, deadline, THREAD_UNINT);
        if (wrc == THREAD_TIMED_OUT) {
            if (!forcedWake) {
                forcedWake = true;
                if (fRt->invokeLock && clientState->ctx_id != 0u) {
                    IOLockLock(fRt->invokeLock);
                    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_INVOKES; ++i) {
                        if (fRt->waiters[i].used && !fRt->waiters[i].done &&
                            fRt->waiters[i].ctxId == clientState->ctx_id) {
                            fRt->waiters[i].dspRet = MUYU_CDSP_ERR_BAD_STATE;
                            fRt->waiters[i].done   = true;
                            IOLockWakeup(fRt->invokeLock, &fRt->waiters[i], false);
                        }
                    }
                    IOLockUnlock(fRt->invokeLock);
                }
                clock_interval_to_deadline(2000u, kMillisecondScale, &deadline);
                continue;
            }
            cdspLog("teardownUserClient: timed out draining ctx %u (active=%u)",
                    clientState->ctx_id, clientState->active_ops);
            // A timeout cannot transfer ownership of DMA still in use.
            clock_interval_to_deadline(2000u, kMillisecondScale, &deadline);
        }
    }

    const int trc = muyu_cdsp_client_teardown(&fRt->core, clientState, &be);
    if (trc != MUYU_CDSP_OK) {
        cdspLog("teardownUserClient: teardown rc=%d for ctx %u", trc, clientState->ctx_id);
    }
    unlinkClientLocked(clientState);
    IOLockUnlock(fLock);
    publishDiagnostics();
}

IOMemoryDescriptor *MuyuCdsp::copyClientBuffer(MuyuCdspClientState *clientState, uint32_t cpuToken)
{
    if (!fLock || !fRt || !clientState || cpuToken == 0u) return nullptr;
    IOMemoryDescriptor *desc = nullptr;
    IOLockLock(fLock);
    if (!clientState->closing && !clientState->hw_invalidated) {
        MuyuCdspClientBuf *slot = muyu_cdsp_client_find_token(clientState, cpuToken);
        if (slot && (slot->flags & MUYU_CDSP_MEM_FLAG_DSP_ONLY) == 0u && slot->backing_cookie) {
            auto *backing = static_cast<MuyuCdspDmaBacking *>(slot->backing_cookie);
            if (backing->desc) {
                backing->desc->retain();
                desc = backing->desc;
            }
        }
    }
    IOLockUnlock(fLock);
    return desc;
}
