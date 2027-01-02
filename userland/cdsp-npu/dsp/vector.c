// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hexagon v73 FastRPC module. Method 2 adds two 128-byte vectors.
typedef unsigned int u32;
typedef unsigned long long u64;
typedef u32 vec __attribute__((vector_size(128), aligned(1), may_alias));
typedef union {
    struct {
        void *data;
        u32 size;
    } b;
    u64 handle;
} Arg;
extern int qurt_hvx_lock(int);
extern int qurt_hvx_unlock(void);
#include <hexagon_types.h>
#include <hexagon_protos.h>
#include "matrix.h"

// Method 7: dense row-major 32x32 by 32x64. Each HVX multiply widens
// half inputs into two QFloat accumulators for even and odd columns.
static int hvx_half(Arg *a) {
    for (int i = 0; i < 3; ++i)
        if (!a[i].b.data || a[i].b.size != (i ? 4096u : 2048u))
            return -3;
    if (qurt_hvx_lock(1))
        return -4;
    const unsigned short *left = a[0].b.data;
    const vec *right = a[1].b.data;
    vec *out = a[2].b.data;
    for (int i = 0; i < 32; ++i) {
        HVX_Vector even = Q6_V_vzero(), odd = Q6_V_vzero();
        for (int k = 0; k < 32; ++k) {
            HVX_Vector scalar = Q6_Vh_vsplat_R(left[i * 32 + k]);
            HVX_VectorPair prod = Q6_Wqf32_vmpy_VhfVhf(scalar, (HVX_Vector)right[k]);
            even = Q6_Vqf32_vadd_Vqf32Vqf32(even, Q6_V_lo_W(prod));
            odd = Q6_Vqf32_vadd_Vqf32Vqf32(odd, Q6_V_hi_W(prod));
        }
        out[i] = (vec)Q6_Vhf_equals_Wqf32(Q6_W_vcombine_VV(odd, even));
    }
    return qurt_hvx_unlock();
}

u32 muyu_vector_handle_invoke_qaic_version = 10047;
const char muyu_vector_handle_invoke_uri[] =
    "file:///libmuyu_vector.so?muyu_vector_handle_invoke&_modver=1.0";
int muyu_vector_handle_invoke(u64 handle, u32 sc, Arg *a) {
    (void)handle;
    // Explicit batch release. Close also retries any outstanding vote.
    if (sc == 0x09000000u || sc == 0x01000010u)
        return matrix_power(0);
    if (!a)
        return -1;
    if (sc == 0x00020001u) {
        a[2].handle = 0x4d590001u;
        return 0;
    }
    if (sc == 0x03020100u)
        return matrix(a, 0, 0);
    if (sc == 0x05020100u)
        return matrix(a, 1, 0);
    if (sc == 0x06020100u)
        return matrix(a, 3, 0);
    if (sc == 0x07020100u)
        return hvx_half(a);
    // Method 8 keeps only the power request across serialized tiles.
    if (sc == 0x08020100u)
        return matrix(a, 3, 1);
    // Method 10 carries 1..6 independent products under one resource lock.
    if (sc == 0x0a020100u)
        return matrix(a, 3, 2);
    // Method 11 uses session-owned mapped buffers for up to 224 products.
    if (sc == 0x0b020100u)
        return matrix(a, 3, 3);
    // Method 4 computes one row per HVX vector, modulo 2^32.
    if (sc == 0x04020100u) {
        for (int i = 0; i < 3; i++)
            if (!a[i].b.data || a[i].b.size != 4096)
                return -3;
        if (qurt_hvx_lock(1))
            return -4;
        const u32 *left = a[0].b.data;
        const vec *right = a[1].b.data;
        vec *out = a[2].b.data;
        for (int row = 0; row < 32; row++) {
            vec sum = {0};
            for (int k = 0; k < 32; k++)
                sum += right[k] * left[row * 32 + k];
            out[row] = sum;
        }
        return qurt_hvx_unlock();
    }
    if (sc != 0x02020100u)
        return -2;
    for (int i = 0; i < 3; ++i)
        if (!a[i].b.data || a[i].b.size != 128)
            return -3;
    if (qurt_hvx_lock(1))
        return -4;
    *(vec *)a[2].b.data = *(const vec *)a[0].b.data + *(const vec *)a[1].b.data;
    return qurt_hvx_unlock();
}
