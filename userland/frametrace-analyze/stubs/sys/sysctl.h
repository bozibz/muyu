// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host stub for FrameTrace.h unit testing only.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sys/errno.h>

#define OID_AUTO (-1)
#define CTLTYPE_INT 2
#define CTLTYPE_OPAQUE 3
#define CTLFLAG_RW 0x1
#define CTLFLAG_RD 0x2
#define CTLFLAG_LOCKED 0x4
#define CTLFLAG_OID2 0x8
#define SYSCTL_OID_VERSION 1

struct sysctl_req {
    const void *newptr = nullptr;
    size_t newlen = 0;
    void *oldptr = nullptr;
    size_t oldlen = 0;
    size_t oldidx = 0;
};

struct sysctl_oid {
    void *oid_parent = nullptr;
    int oid_number = 0;
    int oid_kind = 0;
    const char *oid_name = nullptr;
    int (*oid_handler)(struct sysctl_oid *, void *, int, struct sysctl_req *) = nullptr;
    const char *oid_fmt = nullptr;
    const char *oid_descr = nullptr;
    int oid_version = 0;
};

inline int sysctl__machdep_children = 0;
inline int gMockRegisteredOids = 0;

inline void sysctl_register_oid(struct sysctl_oid *) { ++gMockRegisteredOids; }

inline int sysctl_handle_int(struct sysctl_oid *, int *val, int, struct sysctl_req *req) {
    if (req->oldptr && req->oldlen >= sizeof(int)) {
        std::memcpy(req->oldptr, val, sizeof(int));
        req->oldidx = sizeof(int);
    }
    if (req->newptr) {
        if (req->newlen != sizeof(int)) return EINVAL;
        std::memcpy(val, req->newptr, sizeof(int));
    }
    return 0;
}

inline int SYSCTL_OUT(struct sysctl_req *req, const void *src, size_t len) {
    if (!req->oldptr) {
        req->oldidx += len;
        return 0;
    }
    if (req->oldidx + len > req->oldlen) return ENOMEM;
    std::memcpy(static_cast<uint8_t *>(req->oldptr) + req->oldidx, src, len);
    req->oldidx += len;
    return 0;
}
