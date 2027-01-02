// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Arithmetic checks are independent of the board HMX-present flag.
// Counts cover two patterns per engine. A successful query can report a
// failed engine. A failed RPC or teardown invalidates the entire result.
typedef struct {
    uint32_t hmx_int_matches;  // out of 4096
    uint32_t hvx_qf_matches;   // out of 4096
    uint32_t hmx_half_matches; // out of 2048
    uint32_t hmx_half_zeros;
} muyu_compute_caps_t;
int muyu_compute_probe(const char *module, muyu_compute_caps_t *caps);

// Dense row-major C[M,N] = A[M,K] * B[K,N]. Each array holds binary16 bits
// in host byte order. Capacities are in elements. Inputs must be finite.
// Pass a trusted path to the matching libmuyu_vector.so. This synchronous
// call owns an exclusive UserPD session. HMX executes integer products,
// with exact host recombination and a single nearest-even rounding.
// Returns zero on success, negative errno on failure. C is unchanged on
// failure. Optional calls reports the number of HMX RPCs attempted.
int muyu_hmx_gemm_f16_split(const char *module, uint32_t m, uint32_t n, uint32_t k, const uint16_t *a,
                            size_t a_count, const uint16_t *b, size_t b_count, uint16_t *c,
                            size_t c_count, uint64_t *calls);

// Dense signed INT8 matrices with INT32 output, same dimensions, capacities
// and session rules as above. An out-of-range dot returns -ERANGE.
int muyu_hmx_gemm_i8(const char *module, uint32_t m, uint32_t n, uint32_t k, const int8_t *a,
                     size_t a_count, const int8_t *b, size_t b_count, int32_t *c, size_t c_count,
                     uint64_t *calls);

#ifdef __cplusplus
}
#endif
