// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "adreno.h"
#include "kernel.h"

namespace adreno {

bool findWindow(Device *, uint32_t id, Window *out) {
    GpuWindow window = {.id = id};
    if (kernel::call(GpuMethodWindow, window, &window) != KERN_SUCCESS)
        return false;
    *out = {window.id, window.mode, window.width, window.height};
    return true;
}

bool windowImage(Device *, const Window &window, uint32_t index, uint32_t surfaceID, uint32_t *held) {
    GpuWindowImage image = {.id = window.id, .index = index, .width = window.width, .height = window.height, .surface = surfaceID};
    if (kernel::call(GpuMethodWindowImage, image, &image) != KERN_SUCCESS)
        return false;
    *held = image.surface;
    return true;
}

}  // namespace adreno
