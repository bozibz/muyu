// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hexagon v73 HMX FP16 and U8 x S8 single-tile diagnostic. Instruction encodings and tile
// conventions cross-checked against sqlsec/Snapdragon-Hackintosh, tools/cdsp-npu/
// npu_hmx.h and npu_hmx_ops.h (287888cab4aa6b9285dd2ace34a462cb0f1e3ffe).
#include "matrix_resource.h"

// Method 3 uses FP16. Methods 5 and 6 return one or three U8 planes.
static __attribute__((noinline)) int matrix(Arg *args, unsigned planes, int batch) {
    unsigned count = batch >= 2 ? args[0].b.size / 2048 : 1;
    if (!count || count > (batch == 3 ? 224u : 6u))
        return -10;
    const int integer = planes != 0;
    const u32 sizes[3] = {2048, integer ? 1024 : 2048, integer ? planes * 2048 : 2048};
    for (int i = 0; i < 3; i++)
        if (!args[i].b.data || args[i].b.size != count * sizes[i])
            return -10;
    u64 resource[16] = {0};
    if (compute_resource_attr_init(resource))
        return -11;
    if (compute_resource_attr_set_vtcm_param(resource, 65536, 1))
        return -12;
    if (compute_resource_attr_set_hmx_param(resource, 1))
        return -13;
    if (matrix_power(1))
        return -14;
    int rc = -15;
    u32 id = compute_resource_acquire(resource, 500000);
    if (id) {
        unsigned char *mem = compute_resource_attr_get_vtcm_ptr(resource);
        rc = -16;
        if (mem && ((u32)mem & 2047) == 0 && !qurt_hvx_lock(1)) {
            rc = -17;
            if (!compute_resource_hmx_lock2(id, 1)) {
                for (unsigned tile = 0; tile < count; ++tile) {
                    for (int i = 0; i < 16; i++) {
                        ((tilevec *)mem)[i] = ((vec *)args[0].b.data)[16 * tile + i];
                        if (!integer || i < 8)
                            ((tilevec *)mem)[16 + i] = ((vec *)args[1].b.data)[8 * tile + i];
                    }
                    u32 *scale = (u32 *)(mem + 6144);
                    ((tilevec *)scale)[1] = (tilevec){0};
                    register u32 a asm("r0") = (u32)mem;
                    register u32 b asm("r1") = (u32)mem + 2048;
                    register u32 range asm("r2") = 2047;
                    if (integer) {
                        // 64x32 unsigned activations, 32x32 signed weights.
                        // Clear, issue both loads in one packet, convert and store 2048 bytes.
                        register u32 wt asm("r3") = 1023;
                        asm volatile(".word 0xa6e0c011\n.word 0x920042e0\n.word 0x9201e3e0" ::"r"(a), "r"(b),
                                     "r"(range), "r"(wt)
                                     : "memory");
                        // Signed dot products fit in three bytes. Convert one
                        // byte per pass, retaining the accumulator until the last.
                        // Keep text in the first 4 KiB of the loader lease.
#pragma clang loop unroll(disable)
                        for (unsigned plane = 0; plane < planes; ++plane) {
                            ((tilevec *)scale)[0] = (tilevec){0} + ((24u - 8u * plane) << 10);
                            register u32 bias asm("r0") = (u32)scale;
                            asm volatile(".word 0x9200c3fe" ::"r"(bias) : "memory");
                            register u32 dst asm("r0") = (u32)mem + 4096;
                            register u32 ctrl asm("r1") = 0x8002u | (plane + 1 < planes);
                            register u32 span asm("r2") = 2047;
                            asm volatile(".word 0xa6e1d710\n.word 0xa6e0c218" ::"r"(dst), "r"(ctrl),
                                         "r"(span)
                                         : "memory");
                            for (int i = 0; i < 16; i++)
                                ((vec *)args[2].b.data)[48 * tile + 16 * plane + i] = ((tilevec *)mem)[32 + i];
                        }
                    } else {
                        ((tilevec *)scale)[0] = (tilevec){0} + 0x3c00u;
                        register u32 bias asm("r3") = (u32)scale;
                        asm volatile(".word 0x9203c3fe" ::"r"(bias) : "memory");
                        asm volatile(".word 0xa6e0c013\n.word 0x920042e2\n.word 0x9201e2ef" ::"r"(a), "r"(b),
                                     "r"(range)
                                     : "memory");
                        a = (u32)mem + 4096;
                        b = 0;
                        asm volatile(".word 0xa6e0e104" ::"r"(a), "r"(b) : "memory");
                        for (int i = 0; i < 16; i++)
                            ((vec *)args[2].b.data)[i] = ((tilevec *)mem)[32 + i];
                    }
                }
                rc = compute_resource_hmx_unlock2(id, 1);
            }
            qurt_hvx_unlock();
        }
        compute_resource_release(id);
    }
    if ((rc || !batch) && matrix_power(0))
        return -14;
    return rc;
}
