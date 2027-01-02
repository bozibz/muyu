// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "MuyuReachBoard.h"
#include "../../../../soc/wifi/PianoWifi/WifiSmmuWindow.h"

namespace muyupcm {

using namespace pianowifi::iova;
constexpr unsigned count = sizeof(muyu_audio_sids) / sizeof(*muyu_audio_sids);

struct Match {
    unsigned slot;
    uint32_t oldSmr, oldS2cr, desired;
};

template <class Registers>
bool findAudioBank(Registers &mmu, Match (&matches)[count], unsigned &nMatches, unsigned &bank, unsigned &cb,
                   unsigned &oas) {
    const unsigned id0 = mmu.read(kIdr0), id1 = mmu.read(kIdr1), id2 = mmu.read(kIdr2);
    unsigned groups = id0 & 255, banks = id1 & 255, pages = 2u << ((id1 >> 28) & 7);
    if (groups > 128) groups = 128;
    oas = idr2Oas(id2);
    if (!(id0 & kIdr0S1ts) || !(id2 & kIdr2Ptfs4k) || (id1 >> 31) || !groups || banks < 2 ||
        banks > 128 || (pages + banks) * 4096 > MUYU_AUDIO_SMMU_SIZE || !oas || oas > 5) {
        return false;
    }
    bool used[128] = {}, covered[count] = {};
    unsigned freeSlots[count], nFree = 0;
    nMatches = 0;
    for (unsigned i = 0; i < groups; ++i) {
        const unsigned smr = mmu.read(smrOffset(i)), s2cr = mmu.read(s2crOffset(i));
        if (!(smr >> 31)) {
            if (nFree < count) freeSlots[nFree++] = i;
            continue;
        }
        const unsigned type = (s2cr >> 16) & 3, assigned = s2cr & 255, mask = (smr >> 16) & 0x7fff;
        if (type == 0 && assigned < banks) used[assigned] = true;
        unsigned hit = 0;
        for (unsigned j = 0; j < count; ++j) {
            if ((muyu_audio_sids[j] ^ smr) & 0x7fff & ~mask) continue;
            if (covered[j]) return false;
            covered[j] = true;
            ++hit;
        }
        if (!hit) continue;
        // A masked firmware entry can be redirected only if ALL its IDs belong to audio.
        if (hit != (1u << __builtin_popcount(mask)) || nMatches == count ||
            (type == 0 && (assigned >= banks || (mmu.read((pages + assigned) * 4096) & kSctlrM)))) {
            return false;
        }
        matches[nMatches++] = {i, smr, s2cr, smr};
    }
    for (unsigned i = 0; i < count; ++i) {
        if (covered[i]) continue;
        if (!nFree) return false;
        const unsigned slot = freeSlots[--nFree];
        matches[nMatches++] = {
            slot, mmu.read(smrOffset(slot)), mmu.read(s2crOffset(slot)), 0x80000000u | muyu_audio_sids[i]};
    }
    // Stage-2-only banks precede the stage-1 banks. Allocate from the high end like PianoWifi and PianoSensors.
    const unsigned firstS1 = (id1 >> 16) & 255;
    for (unsigned b = banks - 1; b-- > firstS1;) {
        if (used[b] || (mmu.read((pages + b) * 4096) & kSctlrM)) continue;
        bank = b;
        cb = (pages + b) * 4096;
        return true;
    }
    return false;
}

}  // namespace muyupcm
