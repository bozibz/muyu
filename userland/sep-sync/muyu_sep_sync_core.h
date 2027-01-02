/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * muyu_sep_sync_core.h — Pure-C OpenDirectory PBKDF2-SHA512 request parsing and
 * validation helpers shared between userland/sep-sync/muyu-sep-tool.c and host tests.
 * Adapted from TongHuaQWQ/macOS-ForUke tools/sep/uke_sep_tool.c (BSD-2-Clause-Patent).
 */
#ifndef MUYU_SEP_SYNC_CORE_H
#define MUYU_SEP_SYNC_CORE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "MinimalAppleSEPAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

static inline int muyu_sep_parse_hex(const char *hex, uint8_t *out, size_t maxOut, size_t *outLen) {
    if (!hex || !out || !outLen) return -1;
    size_t slen = strlen(hex);
    if (slen == 0u || (slen & 1u) != 0u || (slen / 2u) > maxOut) return -1;
    for (size_t i = 0; i < slen / 2u; ++i) {
        unsigned hi = 0u, lo = 0u;
        char c0 = hex[i * 2u], c1 = hex[i * 2u + 1u];
        if (c0 >= '0' && c0 <= '9') hi = (unsigned)(c0 - '0');
        else if (c0 >= 'a' && c0 <= 'f') hi = (unsigned)(c0 - 'a' + 10);
        else if (c0 >= 'A' && c0 <= 'F') hi = (unsigned)(c0 - 'A' + 10);
        else return -1;
        if (c1 >= '0' && c1 <= '9') lo = (unsigned)(c1 - '0');
        else if (c1 >= 'a' && c1 <= 'f') lo = (unsigned)(c1 - 'a' + 10);
        else if (c1 >= 'A' && c1 <= 'F') lo = (unsigned)(c1 - 'A' + 10);
        else return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    *outLen = slen / 2u;
    return 0;
}

static inline int muyu_sep_is_local_user_plist_name(const char *name) {
    if (!name) return 0;
    size_t nl = strlen(name);
    if (nl < 7u || name[0] == '.' || name[0] == '_') return 0;
    if (strcmp(name + nl - 6u, ".plist") != 0) return 0;
    if (strcmp(name, "root.plist") == 0 ||
        strcmp(name, "daemon.plist") == 0 ||
        strcmp(name, "nobody.plist") == 0) {
        return 0;
    }
    return 1;
}

static inline int muyu_sep_build_pbkdf2_req(int32_t handle,
                                            uint32_t uid,
                                            uint64_t iterations,
                                            const uint8_t *salt,
                                            size_t saltLen,
                                            const uint8_t *entropy,
                                            size_t entropyLen,
                                            MinimalSepPbkdf2VerifierReq *outReq) {
    if (!salt || !entropy || !outReq) return -1;
    if (uid < 500u) return -1;
    if (iterations < MINIMAL_SEP_PBKDF2_MIN_ITER || iterations > MINIMAL_SEP_PBKDF2_MAX_ITER) {
        return -1;
    }
    if (saltLen == 0u || saltLen > MINIMAL_SEP_PBKDF2_SALT_LEN) return -1;
    if (entropyLen < MINIMAL_SEP_PBKDF2_HASH_LEN) return -1;
    memset(outReq, 0, sizeof(*outReq));
    outReq->handle = handle;
    outReq->iterations = (uint32_t)iterations;
    outReq->saltLen = (uint32_t)saltLen;
    outReq->hashLen = MINIMAL_SEP_PBKDF2_HASH_LEN;
    memcpy(outReq->salt, salt, saltLen);
    memcpy(outReq->expectedHash, entropy, MINIMAL_SEP_PBKDF2_HASH_LEN);
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif  /* MUYU_SEP_SYNC_CORE_H */
