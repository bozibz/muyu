/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Runs the deterministic 32x32 split-FP16 service probe through MuyuAneGate.
 * Returns 0 when the output is valid. `used_npu` distinguishes a promoted or
 * probing NPU result from an automatic CPU fallback. */
int muyu_aned_gate_selftest(const char *module, const char *status_path,
                            char *decision, size_t decision_size,
                            int *used_npu, unsigned long long *hmx_calls);

#ifdef __cplusplus
}
#endif
