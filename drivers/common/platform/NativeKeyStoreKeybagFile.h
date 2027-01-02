// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dual-slot 4 KiB persistent keybag file safeguard for /private/var/.unixnu-aks-keybag-v1.
//
// Validates that the keybag file resides on the expected Data block device, is a regular
// root-owned 0600 single-link file opened with VNODE_LOOKUP_NOFOLLOW_ANY, and commits each
// slot write with F_FULLFSYNC (falling back to VNOP_FSYNC only on EINVAL/ENOTTY/ENOTSUP).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "NativeKeyStoreKeybag.h"

#if defined(KERNEL) && !defined(NATIVE_AKS_HOST_TEST)
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#endif

namespace unixnu::aks_keybag_file {

constexpr char kDefaultKeybagPath[] = "/private/var/.unixnu-aks-keybag-v1";
constexpr char kDefaultKeybagDir[] = "/private/var";
constexpr uint64_t kExpectedKeybagBytes = unixnu::aks_keybag::kDualSlotBytes;

struct FileAttrs {
    bool onExpectedDevice = false;
    bool isRegularFile = false;
    bool hasUid = false;
    bool hasMode = false;
    bool hasNlink = false;
    bool hasSize = false;
    uint32_t uid = 0;
    uint32_t mode = 0;
    uint32_t nlink = 0;
    uint64_t size = 0;
};

// Returns 0 if safe to use, else POSIX errno (EXDEV=18, EAUTH=80, ENODATA=96).
inline int validateKeybagAttrs(const FileAttrs &a, bool allowEmpty) {
    constexpr int kExdev = 18;
    constexpr int kEauth = 80;
    constexpr int kEnodata = 96;
    if (!a.onExpectedDevice || !a.isRegularFile) return kExdev;
    if (!a.hasUid || !a.hasMode || !a.hasNlink || !a.hasSize) return kEauth;
    if (a.uid != 0u || (a.mode & 07777u) != 0600u || a.nlink != 1u) return kEauth;
    if (a.size == 0u) return allowEmpty ? 0 : kEnodata;
    if (a.size != kExpectedKeybagBytes) return kEauth;
    return 0;
}

#if defined(KERNEL) && !defined(NATIVE_AKS_HOST_TEST)

inline int checkVnode(vnode_t vp, vfs_context_t ctx, dev_t expectedDev, bool allowEmpty, uint64_t &sizeOut) {
    vnode_t dev = vfs_devvp(vnode_mount(vp));
    const bool devMatch = dev && vnode_specrdev(dev) == expectedDev;
    if (dev) vnode_put(dev);

    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_nlink);
    VATTR_WANTED(&va, va_data_size);
    int err = vnode_getattr(vp, &va, ctx);
    if (err) return err;

    FileAttrs a;
    a.onExpectedDevice = devMatch;
    a.isRegularFile = (vnode_vtype(vp) == VREG);
    a.hasUid = VATTR_IS_SUPPORTED(&va, va_uid);
    a.hasMode = VATTR_IS_SUPPORTED(&va, va_mode);
    a.hasNlink = VATTR_IS_SUPPORTED(&va, va_nlink);
    a.hasSize = VATTR_IS_SUPPORTED(&va, va_data_size);
    a.uid = va.va_uid;
    a.mode = va.va_mode;
    a.nlink = va.va_nlink;
    a.size = va.va_data_size;
    sizeOut = va.va_data_size;
    return validateKeybagAttrs(a, allowEmpty);
}

inline int syncVnodeDurable(vnode_t vp, vfs_context_t ctx) {
    int err = VNOP_IOCTL(vp, F_FULLFSYNC, nullptr, 0, ctx);
    const auto policy = unixnu::aks_keybag::classifySyncError(err);
    if (policy == unixnu::aks_keybag::SyncPolicy::FullOk) return 0;
    if (policy == unixnu::aks_keybag::SyncPolicy::FallbackFsync) {
        return VNOP_FSYNC(vp, MNT_WAIT, ctx);
    }
    return err;
}

inline int loadDualSlots(dev_t expectedDev, uint8_t out[kExpectedKeybagBytes],
                         const char *path = kDefaultKeybagPath) {
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = nullptr;
    int err = vnode_open(path, FREAD | O_NONBLOCK, 0, VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx);
    if (err) return err;
    uint64_t sz = 0;
    err = checkVnode(vp, ctx, expectedDev, false, sz);
    if (!err) {
        int resid = 0;
        err = vn_rdwr(UIO_READ, vp, reinterpret_cast<char *>(out),
                      static_cast<int>(kExpectedKeybagBytes), 0,
                      UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (!err && resid != 0) err = EIO;
    }
    int closeErr = vnode_close(vp, FREAD, ctx);
    return err ? err : closeErr;
}

inline int writeSlot(dev_t expectedDev, uint32_t slotIndex,
                     const uint8_t slotData[unixnu::aks_keybag::kSlotSize],
                     const char *path = kDefaultKeybagPath,
                     const char *parentDir = kDefaultKeybagDir) {
    if (slotIndex > 1u || !slotData) return EINVAL;
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = nullptr;
    bool created = false;
    int err = vnode_open(path, FWRITE | FREAD | O_NONBLOCK, 0, VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx);
    if (err == ENOENT) {
        err = vnode_open(path, FWRITE | FREAD | O_CREAT | O_EXCL | O_NONBLOCK, 0600,
                         VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx);
        created = (err == 0);
        if (err == EEXIST) {
            err = vnode_open(path, FWRITE | FREAD | O_NONBLOCK, 0, VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx);
        }
    }
    if (err) return err;
    uint64_t sz = 0;
    err = checkVnode(vp, ctx, expectedDev, true, sz);
    if (!err && sz == 0u) {
        constexpr size_t kZeroChunkBytes = 512u;
        uint8_t zeros[kZeroChunkBytes];
        memset(zeros, 0, sizeof zeros);
        int resid = 0;
        for (size_t off = 0u; off < kExpectedKeybagBytes && !err; off += kZeroChunkBytes) {
            err = vn_rdwr(UIO_WRITE, vp, reinterpret_cast<char *>(zeros),
                          static_cast<int>(kZeroChunkBytes),
                          static_cast<off_t>(off),
                          UIO_SYSSPACE, IO_UNIT, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
            if (!err && resid != 0) err = EIO;
        }
    }
    if (!err) {
        int resid = 0;
        err = vn_rdwr(UIO_WRITE, vp, const_cast<char *>(reinterpret_cast<const char *>(slotData)),
                      static_cast<int>(unixnu::aks_keybag::kSlotSize),
                      static_cast<off_t>(slotIndex) * static_cast<off_t>(unixnu::aks_keybag::kSlotSize),
                      UIO_SYSSPACE, IO_UNIT, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (!err && resid != 0) err = EIO;
    }
    if (!err) err = syncVnodeDurable(vp, ctx);
    int closeErr = vnode_close(vp, FWRITE | FREAD, ctx);
    if (!err) err = closeErr;
    if (!err && created && parentDir) {
        vnode_t dir = nullptr;
        if (vnode_open(parentDir, FREAD | O_DIRECTORY | O_NONBLOCK, 0,
                       VNODE_LOOKUP_NOFOLLOW_ANY, &dir, ctx) == 0) {
            (void)syncVnodeDurable(dir, ctx);
            (void)vnode_close(dir, FREAD, ctx);
        }
    }
    return err;
}

#endif  // KERNEL && !NATIVE_AKS_HOST_TEST

}  // namespace unixnu::aks_keybag_file
