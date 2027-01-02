/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119 */
/* Sm8750Bluetooth level 4: the controller's rampatch and NVM read in place from the tablet's own firmware partition, never from this
 * repository. `bluetooth_a` (else `bluetooth_b`) is a populated FAT prefix read through NativeUfs, read only; the files are under `image/`
 * (hmtbtfw20.tlv, hmtnv20.bin on muyu). The firmware is proprietary and must not be redistributed
 * (drivers/soc/bluetooth/README.md); nothing of it is logged but names and sizes. */
#ifndef SM8750_BT_FIRMWARE_H
#define SM8750_BT_FIRMWARE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum {
    Sm8750BtFwOk = 0,
    Sm8750BtFwNotReady = -1,   /* NativeUfs has not published the partition yet */
    Sm8750BtFwNoPartition = -2,
    Sm8750BtFwNotFat = -3,
    Sm8750BtFwNotFound = -4,
    Sm8750BtFwReadError = -5,
    Sm8750BtFwNoMemory = -6,
    Sm8750BtFwRange = -7,
};

static inline const char *sm8750_bt_firmware_error(int rc)
{
    switch (rc) {
    case Sm8750BtFwOk: return "ok";
    case Sm8750BtFwNotReady: return "NativeUfs has not published bluetooth_a/bluetooth_b";
    case Sm8750BtFwNoPartition: return "no mounted firmware partition";
    case Sm8750BtFwNotFat: return "invalid FAT metadata or missing physical prefix";
    case Sm8750BtFwNotFound: return "file not found";
    case Sm8750BtFwReadError: return "firmware partition read failed";
    case Sm8750BtFwNoMemory: return "firmware reader allocation failed";
    case Sm8750BtFwRange: return "firmware range outside file";
    default: return "unknown firmware error";
    }
}

/* Mounts the firmware partition (idempotent). `partition` gets the name that worked (a static string). */
int sm8750_bt_firmware_open(const char **partition);
/* The size of a firmware file. */
int sm8750_bt_firmware_stat(const char *name, uint32_t *bytes);
/* `length` bytes of it at `offset`, straight into `to`. */
int sm8750_bt_firmware_read(const char *name, uint64_t offset, void *to, size_t length);
/* Drops the mount and its one-block cache (level 4 is over). */
void sm8750_bt_firmware_close(void);

#ifdef __cplusplus
}
#endif
#endif
