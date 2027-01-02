// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone v73 companion. Keep both it and the existing vector
// module within their own two-page listener lease.
#include "../include/muyu_dense3_abi.h"
typedef unsigned int u32;
typedef unsigned long long u64;
#ifdef MUYU_DENSE3_HOST_TEST
#include <stdint.h>
#include <string.h>
#include "matrix_power.h"
#else
typedef u32 vec __attribute__((vector_size(128), aligned(1), may_alias));
#endif
typedef union {
    struct {
        void *data;
        u32 size;
    } b;
    u64 handle;
} Arg;
extern int qurt_hvx_lock(int);
extern int qurt_hvx_unlock(void);
#ifndef MUYU_DENSE3_HOST_TEST
#include "matrix_resource.h"
#endif
#include "dense3.h"

// One arithmetic contract per ELF. Reject the other contract at dispatch
// and again in the shared request and reply, even on identical inputs.
#if defined(MUYU_DENSE3_COMPACT)
#define DENSE3_URI MUYU_DENSE3_COMPACT_URI
enum { DenseMethod = MuyuDense3CompactMethod, DenseVersion = MuyuDense3CompactVersion };
#elif defined(MUYU_DENSE3_ORDERED)
#define DENSE3_URI MUYU_DENSE3_STEP_URI
enum { DenseMethod = MuyuDense3StepMethod, DenseVersion = MuyuDense3StepVersion };
#else
#define DENSE3_URI MUYU_DENSE3_URI
enum { DenseMethod = MuyuDense3Method, DenseVersion = MuyuDense3Version };
#endif

#ifndef MUYU_DENSE3_HOST_TEST
static int product(u8 *mem) {
    u32 *scale = (u32 *)(mem + 6144);
    ((tilevec *)scale)[1] = (tilevec){0};
    register u32 a asm("r0") = (u32)mem, b asm("r1") = (u32)mem + 2048;
    register u32 range asm("r2") = 2047, wt asm("r3") = 1023;
    asm volatile(".word 0xa6e0c011\n.word 0x920042e0\n.word 0x9201e3e0" ::"r"(a), "r"(b), "r"(range), "r"(wt)
                 : "memory");
#pragma clang loop unroll(disable)
    for (unsigned p = 0; p < 2; ++p) {
        ((tilevec *)scale)[0] = (tilevec){0} + ((24u - 8u * p) << 10);
        register u32 bias asm("r0") = (u32)scale;
        asm volatile(".word 0x9200c3fe" ::"r"(bias) : "memory");
        register u32 dst asm("r0") = (u32)mem + (p ? 4096 : 8192);
        register u32 ctrl asm("r1") = 0x8002u | (p == 0);
        register u32 span asm("r2") = 2047;
        asm volatile(".word 0xa6e1d710\n.word 0xa6e0c218" ::"r"(dst), "r"(ctrl), "r"(span) : "memory");
    }
    return 0;
}
#endif
static __attribute__((noinline)) int project(Arg *a) {
    u64 attributes[16] = {0};
    if (!a[0].b.data || !a[1].b.data || !a[2].b.data || a[0].b.size != sizeof(MuyuDense3Request) ||
#ifdef MUYU_DENSE3_COMPACT
        (a[1].b.size != MuyuDense3Coefficients/2 && a[1].b.size != MuyuDense3Coefficients/4) ||
#else
        a[1].b.size != MuyuDense3Coefficients ||
#endif
        a[2].b.size != sizeof(MuyuDense3Reply) ||
        (((__UINTPTR_TYPE__)a[0].b.data | (__UINTPTR_TYPE__)a[1].b.data | (__UINTPTR_TYPE__)a[2].b.data) & 127))
        return -10;
    const MuyuDense3Request *request = a[0].b.data;
    if (request->magic != MuyuDense3Magic || request->version != DenseVersion || !request->sequence)
        return -10;
    const u32 sequence = request->sequence;
    for (unsigned i = 0; i < 29; ++i)
        if (request->reserved[i]) return -10;
    if (compute_resource_attr_init(attributes) ||
        compute_resource_attr_set_vtcm_param(attributes, MuyuDense3Vtcm, 1) ||
        compute_resource_attr_set_hmx_param(attributes, 1))
        return -11;
    if (matrix_power(1)) return -14;
    u32 id = compute_resource_acquire(attributes, 500000);
    int rc = -15;
    if (id) {
        u8 *mem = compute_resource_attr_get_vtcm_ptr(attributes);
        rc = -16;
        if (mem && !((__UINTPTR_TYPE__)mem & 2047) && !qurt_hvx_lock(1)) {
            rc = -17;
            if (!compute_resource_hmx_lock2(id, 1)) {
                u32 calls[3];
#ifdef MUYU_DENSE3_COMPACT
                rc = dense3(mem, request->x, a[1].b.data, calls, a[1].b.size);
#else
                rc = dense3(mem, request->x, a[1].b.data, calls);
#endif
                if (!rc) {
                    MuyuDense3Reply *reply = a[2].b.data;
#ifdef MUYU_DENSE3_HOST_TEST
                    memcpy(reply->y, mem + 65536, sizeof(reply->y));
#else
                    for (unsigned i = 0; i < sizeof(reply->y) / 128; ++i)
                        ((vec *)reply->y)[i] = ((tilevec *)(mem + 65536))[i];
#endif
                    reply->magic = MuyuDense3Magic;
                    reply->version = DenseVersion;
                    reply->sequence = sequence;
                    for (unsigned i = 0; i < 3; ++i)
                        reply->products[i] = calls[i];
                    for (unsigned i = 0; i < 26; ++i)
                        reply->reserved[i] = 0;
                }
                if (compute_resource_hmx_unlock2(id, 1)) rc = -18;
            }
            if (qurt_hvx_unlock()) rc = -19;
        }
        if (compute_resource_release(id)) rc = -20;
    }
    // A successful call retains only the bounded batch power request.
    // Method 9 releases it. Module close retries a failed release.
    return rc && matrix_power(0) ? -14 : rc;
}

u32 muyu_dense3_handle_invoke_qaic_version = 10047;
const char muyu_dense3_handle_invoke_uri[] = DENSE3_URI;
int muyu_dense3_handle_invoke(u64 handle, u32 sc, Arg *a) {
    (void)handle;
    if (sc == 0x01000010u || sc == 0x09000000u) return matrix_power(0);
    if (!a) return -1;
    if (sc == 0x00020001u) {
        a[2].handle = 0x4d594003u;
        return 0;
    }
    if (sc != ((DenseMethod << 24) | 0x020100u)) return -2;
    return project(a);
}
