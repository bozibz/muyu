// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "muyu_cdsprpc.h"
#define MODULE "libmuyu_vector.so"
typedef struct {
    muyu_cdsp_session_t *session;
    uint32_t handle;
} MatrixContext;
typedef int (*module_action)(MatrixContext *, void *);
__attribute__((visibility("hidden"))) int muyu_with_module(const char *path, module_action action,
                                                           void *opaque, int verbose);
__attribute__((visibility("hidden"))) int hmx_dot(void *, uint8_t *, int8_t *, uint8_t *);
