// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Trusted shader source owned by the graph executor. Use integer limbs
// so neither GPU contraction nor flush-to-zero changes a half boundary.
static constexpr char kMuyuProjectionShader[] = R"msl(
#include <metal_stdlib>
using namespace metal;

inline ushort roundQ29(int lo, int hi, bool relu) {
    hi += lo >> 20;
    uint low = uint(lo) & 0xfffffu;
    bool neg = hi < 0;
    if (neg && relu) return 0;
    uint high = neg ? uint(-hi) - uint(low != 0) : uint(hi);
    if (neg) low = (0u-low) & 0xfffffu;
    uint sign = neg ? 0x8000u : 0u;
    if (high >= (1u<<25)) return ushort(sign | 0x7c00u);
    uint bits = high ? 52u - clz(high) : (low ? 32u - clz(low) : 0u);
    uint shift = max(bits,16u)-11u;
    uint q, rem, mid;
    bool sticky = false;
    if (shift <= 20) {
        q = (high << (20u-shift)) | (low >> shift);
        mid = 1u << (shift-1);
        rem = low & (2u*mid-1u);
    } else {
        uint n = shift-20u;
        q = high >> n;
        mid = 1u << (n-1);
        rem = high & (2u*mid-1u);
        sticky = low != 0;
    }
    q += uint(rem > mid || (rem == mid && (sticky || (q & 1u))));
    return ushort(sign | (((shift-5u)<<10) + q));
}

// Each invocation computes four adjacent output channels. Transposed
// signed weights have magnitude <=3 in units of 1/32. Each input is
// expressed in units of 2^-24. Even a full row cannot overflow an int
// in either limb (256 * 3 * (2^20 - 1) < 2^30).
kernel void muyu_dense3_q29(device const ushort *input [[buffer(0)]],
                            device const char4 *weight [[buffer(1)]],
                            device ushort4 *output [[buffer(2)]],
                            constant uint &cols [[buffer(3)]],
                            uint2 pos [[thread_position_in_grid]]) {
    int4 lo=0, hi=0;
    uint stride=cols/4;
    for (uint k=0;k<256;k++) {
        uint v=input[pos.y*256+k];
        uint e=(v>>10)&31u;
        uint m=(v&1023u) | (e ? 1024u : 0u);
        uint s=e ? e-1u : 0u;
        uint a=(m<<s)&0xfffffu;
        uint b=s>=20u ? m<<(s-20u) : m>>(20u-s);
        int4 w=int4(weight[k*stride+pos.x]);
        if (v&0x8000u) w=-w;
        lo+=w*int(a);
        hi+=w*int(b);
    }
    bool relu=cols==256;
    output[pos.y*stride+pos.x]=ushort4(roundQ29(lo.x,hi.x,relu),roundQ29(lo.y,hi.y,relu),
                                      roundQ29(lo.z,hi.z,relu),roundQ29(lo.w,hi.w,relu));
}
)msl";
