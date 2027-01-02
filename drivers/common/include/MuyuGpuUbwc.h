// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MUYU_GPU_UBWC_H
#define MUYU_GPU_UBWC_H

#include <IOKit/IOReturn.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct MuyuGpuUbwcQuery {
    uint64_t anchorPa;
    void *companion; /* retained IOMemoryDescriptor * when non-null; caller must release */
    uint32_t pixelOffset;
    uint32_t pixelPitch;
    uint32_t flagPitch;
    uint32_t totalBytes;
    bool found;
};

IOReturn native_adreno_ubwc_register_companion(uint64_t anchor_pa, void *companion_md, uint64_t companion_pa,
                                               uint32_t pixel_offset, uint32_t pixel_pitch,
                                               uint32_t flag_pitch, uint32_t total_bytes);
IOReturn native_adreno_ubwc_register_inplace(uint64_t anchor_pa,
                                             uint32_t pixel_offset, uint32_t pixel_pitch,
                                             uint32_t flag_pitch, uint32_t total_bytes);
void native_adreno_ubwc_forget_pa(uint64_t pa);
bool native_adreno_ubwc_lookup(uint64_t anchor_pa, struct MuyuGpuUbwcQuery *out);
void native_adreno_dpu_note_pa(uint64_t anchor_pa);
bool native_adreno_dpu_pa_seen(uint64_t anchor_pa);

#ifdef __cplusplus
}
#endif

#endif /* MUYU_GPU_UBWC_H */
