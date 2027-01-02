/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Origin: erhai @ 190aa67, drivers/common/boot-mailbox/BootInventory.h */
/*
 * Pure installed-OS inventory decoding and request validation for ErhaiBootMailbox.
 * Compiles identically in XNU C++17 and host unit tests.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../../../boot/stage0/handoff.h"

static inline bool erhai_boot_decode_installed_os(const uint8_t *bytes, size_t len, uint32_t *out)
{
    if (!out) {
        return false;
    }
    *out = 0;
    if (!bytes || len != 4) {
        return false;
    }
    uint32_t raw = static_cast<uint32_t>(bytes[0]) |
                   (static_cast<uint32_t>(bytes[1]) << 8) |
                   (static_cast<uint32_t>(bytes[2]) << 16) |
                   (static_cast<uint32_t>(bytes[3]) << 24);
    *out = raw & STAGE0_OS_ALL_MASK;
    return true;
}

static inline bool erhai_boot_have_android(uint32_t installed_os)
{
    return stage0_os_installed(installed_os, STAGE0_ID_ANDROID) != 0;
}

static inline bool erhai_boot_have_linux(uint32_t installed_os)
{
    return stage0_os_installed(installed_os, STAGE0_ID_LINUX) != 0;
}

static inline bool erhai_boot_request_allowed(uint32_t installed_os, unsigned target)
{
    if (!stage0_id_is_request_target(target)) {
        return false;
    }
    if (!stage0_id_is_os(target)) {
        return true; /* STAGE0_ID_MENU and STAGE0_ID_FASTBOOT are always allowed */
    }
    return stage0_os_installed(installed_os, target) != 0;
}

static inline bool erhai_boot_sdam_params_valid(uint64_t ppid, uint64_t offset)
{
    return ppid != 0ULL && ppid <= 0xFFFULL &&
           offset >= STAGE0_SDAM_MIN_OFFSET &&
           offset <= STAGE0_SDAM_MAX_END - STAGE0_SDAM_BYTES;
}

static inline bool erhai_boot_clear_on_poweroff(unsigned pending_target)
{
    return pending_target == STAGE0_ID_FASTBOOT;
}
