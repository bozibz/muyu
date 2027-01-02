// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MUYU_ADSP_FIRMWARE_H
#define MUYU_ADSP_FIRMWARE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

int muyu_adsp_fw_open(const char *path, void **handle, uint64_t *size);
int muyu_adsp_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void muyu_adsp_fw_close(void *handle);

#ifdef __cplusplus
}
#endif
#endif
