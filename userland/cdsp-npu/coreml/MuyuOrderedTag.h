// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>
#include "../src/muyu_dense3_reference.h"

// Test-only correlation, never an authorization token or an input to
// scheduling. Hash only the validated logical coefficients of the fixed
// zero-bias row operation. Bind to the current worker epoch and submitter.
static inline BOOL MuyuOrderedTag(const MuyuDense3Plan *plan, uint64_t epoch, uint32_t pid, char tag[65]) {
    if (!plan || !epoch || !pid || pid > INT32_MAX || !tag) return NO;
    const uint64_t fields[] = {MuyuDense3StepVersion, epoch, pid};
    const char domain[] = "muyu.ordered.fp16.rows.v1";
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_CTX context;
    if (!CC_SHA256_Init(&context) || !CC_SHA256_Update(&context, domain, sizeof(domain)) ||
        !CC_SHA256_Update(&context, fields, sizeof(fields)) ||
        !CC_SHA256_Update(&context, plan->logical, sizeof(plan->logical)) || !CC_SHA256_Final(digest, &context))
        return NO;
    static const char hex[] = "0123456789abcdef";
    for (unsigned j = 0; j < sizeof(digest); ++j) {
        tag[2 * j] = hex[digest[j] >> 4];
        tag[2 * j + 1] = hex[digest[j] & 15];
    }
    tag[64] = 0;
    return YES;
}
