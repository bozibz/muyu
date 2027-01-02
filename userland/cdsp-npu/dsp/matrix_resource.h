// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
extern int compute_resource_attr_init(void *);
extern int compute_resource_attr_set_vtcm_param(void *, u32, unsigned char);
extern int compute_resource_attr_set_hmx_param(void *, unsigned char);
extern u32 compute_resource_acquire(void *, u32);
extern int compute_resource_release(u32);
extern void *compute_resource_attr_get_vtcm_ptr(void *);
extern int compute_resource_hmx_lock2(u32, u32);
extern int compute_resource_hmx_unlock2(u32, u32);
#include "matrix_power.h"
typedef u32 tilevec __attribute__((vector_size(128), aligned(128), may_alias));
