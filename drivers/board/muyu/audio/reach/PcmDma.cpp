// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8635 apps SMMU stage-1 bank programming follows PianoWifi/WifiSmmuWindow.h.
// Stream identity comes from the audio IOMMU groups in the board device tree.
#include "Hardware.h"
#include "MuyuReachBoard.h"
#include "StreamMap.h"
#include <Sm8750SmmuLock.h>
#include <IOKit/IOBufferMemoryDescriptor.h>

namespace muyupcm {

using namespace pianowifi::iova;

namespace {

Mmio mmu;
IOBufferMemoryDescriptor *pcm, *tables;
constexpr unsigned page = 4096;
Match matches[count];
unsigned nMatches, nWritten, bank, cb;
bool bankTouched;
bool windowPrepared;

bool sync() {
    mmu.write(kTlbiAllNsNh, ~0u);
    mmu.write(kTlbGSync, ~0u);
    const uint64_t deadline = nowMs() + 100;
    while (mmu.read(kTlbGStatus) & 1) {
        if (nowMs() >= deadline) return false;
    }
    return true;
}

IOBufferMemoryDescriptor *allocate(unsigned bytes) {
    auto *b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
        bytes, 0x0000000ffffff000ULL);
    if (b && b->prepare() != kIOReturnSuccess) {
        b->release();
        return nullptr;
    }
    return b;
}

void drop(IOBufferMemoryDescriptor *&buffer) {
    if (!buffer) return;
    buffer->complete();
    buffer->release();
    buffer = nullptr;
}

bool bind(uint64_t tablePa, unsigned oas) {
    Match verify[count];
    unsigned found = 0, b = 0, context = 0, size = 0;
    if (!findAudioBank(mmu, verify, found, b, context, size) || b != bank || context != cb ||
        size != oas || found != nMatches || memcmp(verify, matches, found * sizeof(Match))) {
        return false;
    }
    bankTouched = true;
    mmu.write(cba2rOffset(bank), 1);
    mmu.write(cbarOffset(bank), kCbarStage1);
    mmu.write(cb + kCbTcr2, tcr2Window(oas));
    mmu.write(cb + kCbTcr, kTcrWindow);
    mmu.write(cb + kCbTtbr0Lo, uint32_t(tablePa));
    mmu.write(cb + kCbTtbr0Hi, ttbr0Hi(tablePa, bank));
    mmu.write(cb + kCbTtbr1Lo, 0);
    mmu.write(cb + kCbTtbr1Lo + 4, 0);
    mmu.write(cb + kCbContextIdr, 0);
    mmu.write(cb + kCbMair0, kMair0Wb);
    mmu.write(cb + kCbMair1, 0);
    mmu.write(cb + kCbTlbiAll, ~0u);
    mmu.write(cb + kCbTlbSync, ~0u);
    const uint64_t deadline = nowMs() + 100;
    while (mmu.read(cb + kCbTlbStatus) & 1) {
        if (nowMs() >= deadline) return false;
    }
    if (unsigned fsr = mmu.read(cb + kCbFsr) & kFsrFaults) mmu.write(cb + kCbFsr, fsr);
    mmu.write(cb + kCbSctlr, kSctlrWindow);
    if ((mmu.read(cb + kCbSctlr) & kSctlrRequired) != kSctlrRequired ||
        mmu.read(cba2rOffset(bank)) != 1 || mmu.read(cbarOffset(bank)) != kCbarStage1 ||
        mmu.read(cb + kCbTtbr0Lo) != uint32_t(tablePa) ||
        mmu.read(cb + kCbTtbr0Hi) != ttbr0Hi(tablePa, bank) || mmu.read(cb + kCbTcr) != kTcrWindow) {
        return false;
    }
    for (unsigned i = 0; i < nMatches; ++i) {
        const Match &m = matches[i];
        if (mmu.read(smrOffset(m.slot)) != m.oldSmr || mmu.read(s2crOffset(m.slot)) != m.oldS2cr) return false;
        ++nWritten;
        mmu.write(s2crOffset(m.slot), bank);
        if (m.oldSmr != m.desired) mmu.write(smrOffset(m.slot), m.desired);
        if ((mmu.read(s2crOffset(m.slot)) & 0x300ffu) != bank ||
            mmu.read(smrOffset(m.slot)) != m.desired) {
            return false;
        }
    }
    return sync();
}

}  // namespace

template <bool invalidate>
static void syncCache(void *p, unsigned bytes) {
    if (!bytes) return;
    uint64_t ctr;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = 4ULL << ((ctr >> 16) & 15);
    for (uintptr_t at = uintptr_t(p) & ~(line - 1); at < uintptr_t(p) + bytes; at += line) {
        if constexpr (invalidate) asm volatile("dc ivac, %0" :: "r"(at) : "memory");
        else asm volatile("dc cvac, %0" :: "r"(at) : "memory");
    }
    asm volatile("dsb sy" ::: "memory");
}

void dmaClean(void *p, unsigned bytes) { syncCache<false>(p, bytes); }
void dmaInvalidate(void *p, unsigned bytes) { syncCache<true>(p, bytes); }
void *pcmAt(unsigned offset) { return static_cast<uint8_t *>(pcm->getBytesNoCopy()) + offset; }

// This rollback runs with the Apps SMMU lock held before a DSP graph has received the IOVA.
static bool rollbackSmmu() {
    if (bankTouched) {
        for (unsigned i = nWritten; i > 0; --i) {
            const Match &m = matches[i - 1];
            mmu.write(smrOffset(m.slot), m.oldSmr);
            mmu.write(s2crOffset(m.slot), m.oldS2cr);
            if (mmu.read(smrOffset(m.slot)) != m.oldSmr || mmu.read(s2crOffset(m.slot)) != m.oldS2cr) return false;
        }
        if (!sync()) return false;
        mmu.write(cb + kCbSctlr, 0);
        if (mmu.read(cb + kCbSctlr) & kSctlrM) return false;
        mmu.write(cb + kCbTtbr0Lo, 0);
        mmu.write(cb + kCbTtbr0Hi, 0);
        bankTouched = false;
    }
    nWritten = 0;
    return true;
}

bool preparePcmWindow() {
    if (windowPrepared) return true;
    if (pcm || tables || mmu.map) return false;
    unsigned oas = 0;
    bool ok = mmu.open(MUYU_AUDIO_SMMU, MUYU_AUDIO_SMMU_SIZE);
    if (ok) {
        tables = allocate(3 * page);
        pcm = allocate(pcmBytes);
        ok = tables && pcm;
    }
    bool rolledBack = true;
    uint64_t data = 0;
    if (ok) {
        IOByteCount ptBytes = 0, span = 0;
        const uint64_t pa = tables->getPhysicalSegment(0, &ptBytes, kIOMemoryMapperNone);
        data = pcm->getPhysicalSegment(0, &span, kIOMemoryMapperNone);
        auto *t = static_cast<uint64_t *>(tables->getBytesNoCopy());
        ok = t && pcm->getBytesNoCopy() && pa && data && !(pa % page) && !(data % page) &&
             ptBytes >= 3 * page && span >= pcmBytes &&
             (pa + 3 * page) <= (1ULL << 36) && (data + pcmBytes) <= (1ULL << 36);
        if (ok) {
            bzero(t, 3 * page);
            bzero(pcmAt(0), pcmBytes);
            t[pcmIova >> 30] = (pa + page) | kDescTable;
            t[512 + ((pcmIova >> 21) & 511)] = (pa + 2 * page) | kDescTable;
            for (unsigned i = 0; i < pcmBytes / page; ++i) t[1024 + i] = (data + i * page) | kLeafRw | 3;
            dmaClean(t, 3 * page);
            dmaClean(pcmAt(0), pcmBytes);
            {
                Sm8750AppsSmmuGuard smmuGuard(0x41554430u);
                ok = smmuGuard.held && findAudioBank(mmu, matches, nMatches, bank, cb, oas) && bind(pa, oas);
                if (!ok) rolledBack = rollbackSmmu();
            }
            IOLog("MuyuAudio: PCM SMMU bank %u matches %u IOVA %#x PA %#llx bytes %u ok %d\n",
                  bank, nMatches, pcmIova, (unsigned long long)data, pcmBytes, ok);
        }
    }
    if (!ok) {
        if (!rolledBack) {
            IOLog("MuyuAudio: SMMU restore failed, keeping PCM and tables pinned\n");
        } else {
            mmu.close();
            drop(tables);
            drop(pcm);
        }
        return false;
    }
    windowPrepared = true;
    return true;
}

}  // namespace muyupcm
