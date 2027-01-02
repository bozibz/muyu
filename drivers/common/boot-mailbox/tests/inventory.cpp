// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: erhai @ 190aa67, drivers/common/boot-mailbox/tests/inventory.cpp
// Host unit tests for ErhaiBootMailbox installed-OS decoding, property
// derivation (have-android, have-linux) and request-next gating.
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "../BootInventory.h"
#include "../../../../boot/guard/boot_guard.h"
#include "../../../../boot/guard/nvram_layout.h"

namespace {

struct FakeNvram {
    boot_guard_u8 slots[BOOT_GUARD_SLOTS][BOOT_GUARD_RECORD_BYTES];
    unsigned      writes;
    int           fail_write;
};

int fakeNvramRead(void *ctx, unsigned slot, boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
    auto *nv = static_cast<FakeNvram *>(ctx);
    if (slot >= BOOT_GUARD_SLOTS) return -1;
    memcpy(record, nv->slots[slot], BOOT_GUARD_RECORD_BYTES);
    return 0;
}

int fakeNvramWrite(void *ctx, unsigned slot, const boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
    auto *nv = static_cast<FakeNvram *>(ctx);
    if (slot >= BOOT_GUARD_SLOTS || nv->fail_write) return -1;
    memcpy(nv->slots[slot], record, BOOT_GUARD_RECORD_BYTES);
    nv->writes++;
    return 0;
}

void testSdamParamsValidation()
{
    /* Valid muyu parameters (PMK8550 SDAM2 PPID 0x071, offset 0x4a). */
    assert(erhai_boot_sdam_params_valid(0x071ULL, 0x4aULL));
    assert(erhai_boot_sdam_params_valid(0x001ULL, STAGE0_SDAM_MIN_OFFSET));
    assert(erhai_boot_sdam_params_valid(0xFFFULL, STAGE0_SDAM_MAX_END - STAGE0_SDAM_BYTES));

    /* Out-of-range PPID or offset, including u64 wrap-around edge cases. */
    assert(!erhai_boot_sdam_params_valid(0ULL, 0x4aULL));
    assert(!erhai_boot_sdam_params_valid(0x1000ULL, 0x4aULL));
    assert(!erhai_boot_sdam_params_valid(0x071ULL, STAGE0_SDAM_MIN_OFFSET - 1ULL));
    assert(!erhai_boot_sdam_params_valid(0x071ULL, STAGE0_SDAM_MAX_END - STAGE0_SDAM_BYTES + 1ULL));
    assert(!erhai_boot_sdam_params_valid(0x071ULL, UINT64_MAX));
    assert(!erhai_boot_sdam_params_valid(0x071ULL, UINT64_MAX - 1ULL));
}

void testClearAttemptsGuardFlow()
{
    FakeNvram nv {};
    const struct boot_guard_io io = { fakeNvramRead, fakeNvramWrite, &nv };

    /* Simulate DarwinLoader recording 1 unconfirmed BOOT.BIN attempt in LBAs 0..1. */
    struct boot_guard dirty = { 0u, 1u, 1u, 0u };
    assert(boot_guard_write(&io, &dirty) == 0);
    assert(nv.writes == 1u);

    /* clear-attempts zeroes all 4 counters via alternating FUA slot write. */
    assert(boot_guard_clear(&io) == 0);
    assert(nv.writes == 2u);
    struct boot_guard after {};
    boot_guard_read(&io, &after);
    assert(after.launcher == 0u && after.boot_bin == 0u && after.macos == 0u && after.linux_os == 0u);

    /* Second clear-attempts is an idempotent no-op (zero extra UFS writes). */
    assert(boot_guard_clear(&io) == 0);
    assert(nv.writes == 2u);

    /* Read-only UFS write failure propagates non-zero error. */
    assert(boot_guard_write(&io, &dirty) == 0);
    nv.fail_write = 1;
    assert(boot_guard_clear(&io) != 0);
}

}  // namespace

int main(void)
{
    uint32_t mask = 0xFFFFFFFFu;

    /* Invalid lengths and null pointers decode to 0 and return false. */
    assert(!erhai_boot_decode_installed_os(nullptr, 4, &mask) && mask == 0u);
    const uint8_t short_buf[3] = { 0x0e, 0, 0 };
    assert(!erhai_boot_decode_installed_os(short_buf, 3, &mask) && mask == 0u);
    const uint8_t long_buf[8] = { 0x0e, 0, 0, 0, 0, 0, 0, 0 };
    assert(!erhai_boot_decode_installed_os(long_buf, 8, &mask) && mask == 0u);

    /* Little-endian u32 decoding strips unknown bits outside STAGE0_OS_ALL_MASK. */
    const uint8_t all_plus_junk[4] = { 0xFFu, 0x12u, 0x34u, 0x56u };
    assert(erhai_boot_decode_installed_os(all_plus_junk, 4, &mask));
    assert(mask == STAGE0_OS_ALL_MASK);
    assert(erhai_boot_have_android(mask));
    assert(erhai_boot_have_linux(mask));

    /* macOS + Android only (03:43 case: linux_rootfs empty): have-linux is false,
     * have-android is true, request-next rejects linux and accepts android/macos/menu. */
    const uint8_t mac_and[4] = { static_cast<uint8_t>(STAGE0_OS_MACOS | STAGE0_OS_ANDROID), 0, 0, 0 };
    assert(erhai_boot_decode_installed_os(mac_and, 4, &mask));
    assert(mask == (STAGE0_OS_MACOS | STAGE0_OS_ANDROID));
    assert(erhai_boot_have_android(mask));
    assert(!erhai_boot_have_linux(mask));
    assert(erhai_boot_request_allowed(mask, STAGE0_ID_MACOS));
    assert(erhai_boot_request_allowed(mask, STAGE0_ID_ANDROID));
    assert(!erhai_boot_request_allowed(mask, STAGE0_ID_LINUX));
    assert(erhai_boot_request_allowed(mask, STAGE0_ID_MENU));
    assert(erhai_boot_request_allowed(mask, STAGE0_ID_FASTBOOT));
    assert(!erhai_boot_request_allowed(mask, STAGE0_ID_NONE));
    assert(!erhai_boot_request_allowed(mask, 6u));

    /* macOS + Linux only (temp boot / no Android): have-android false, have-linux true. */
    const uint8_t mac_lnx[4] = { static_cast<uint8_t>(STAGE0_OS_MACOS | STAGE0_OS_LINUX), 0, 0, 0 };
    assert(erhai_boot_decode_installed_os(mac_lnx, 4, &mask));
    assert(!erhai_boot_have_android(mask));
    assert(erhai_boot_have_linux(mask));
    assert(erhai_boot_request_allowed(mask, STAGE0_ID_MACOS));
    assert(erhai_boot_request_allowed(mask, STAGE0_ID_LINUX));
    assert(!erhai_boot_request_allowed(mask, STAGE0_ID_ANDROID));
    assert(erhai_boot_request_allowed(mask, STAGE0_ID_MENU));

    /* Empty inventory: no OS target allowed, menu and fastboot still allowed. */
    const uint8_t empty[4] = { 0, 0, 0, 0 };
    assert(erhai_boot_decode_installed_os(empty, 4, &mask) && mask == 0u);
    assert(!erhai_boot_have_android(mask) && !erhai_boot_have_linux(mask));
    assert(!erhai_boot_request_allowed(mask, STAGE0_ID_MACOS));
    assert(!erhai_boot_request_allowed(mask, STAGE0_ID_LINUX));
    assert(!erhai_boot_request_allowed(mask, STAGE0_ID_ANDROID));
    assert(erhai_boot_request_allowed(mask, STAGE0_ID_MENU));
    assert(erhai_boot_request_allowed(mask, STAGE0_ID_FASTBOOT));

    /* Power-off clears only pending fastboot requests. */
    assert(erhai_boot_clear_on_poweroff(STAGE0_ID_FASTBOOT));
    assert(!erhai_boot_clear_on_poweroff(STAGE0_ID_NONE));
    assert(!erhai_boot_clear_on_poweroff(STAGE0_ID_ANDROID));
    assert(!erhai_boot_clear_on_poweroff(STAGE0_ID_MACOS));
    assert(!erhai_boot_clear_on_poweroff(STAGE0_ID_LINUX));
    assert(!erhai_boot_clear_on_poweroff(STAGE0_ID_MENU));

    testSdamParamsValidation();
    testClearAttemptsGuardFlow();

    return 0;
}
