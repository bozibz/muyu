// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reusable persistent Data-volume identity file safeguard for board keystore providers.
//
// Validates that /private/var/.unixnu-aks-identity-v1 resides on the expected Data block
// device, is a regular root-owned 0600 file with a single hard link, and is opened without
// following symlinks (VNODE_LOOKUP_NOFOLLOW_ANY). By default (allowCreate = false), an
// existing valid identity is loaded read-only without creating new files on disk.
#pragma once

#include <stddef.h>
#include <stdint.h>

#if defined(KERNEL) && !defined(NATIVE_AKS_HOST_TEST)
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/random.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#endif

namespace unixnu::aks_identity {

constexpr char kDefaultIdentityPath[] = "/private/var/.unixnu-aks-identity-v1";
constexpr char kDefaultIdentityDir[] = "/private/var";
constexpr size_t kIdentityBytes = 32;

struct IdentityFileAttrs {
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

// Pure attribute safeguard check (0 = valid, else POSIX errno values: EXDEV=18, EAUTH=80, ENODATA=96).
inline int validateIdentityAttrs(const IdentityFileAttrs &a, bool create) {
    constexpr int kExdev = 18;
    constexpr int kEauth = 80;
    constexpr int kEnodata = 96;
    if (!a.onExpectedDevice || !a.isRegularFile) return kExdev;
    if (!a.hasUid || !a.hasMode || !a.hasNlink || !a.hasSize) return kEauth;
    if (a.uid != 0 || (a.mode & 07777u) != 0600u || a.nlink != 1) return kEauth;
    if (!create && a.size == 0) return kEnodata;
    if (a.size != (create ? 0u : static_cast<uint64_t>(kIdentityBytes))) return kEauth;
    return 0;
}

#if defined(KERNEL) && !defined(NATIVE_AKS_HOST_TEST)

inline int transferIdentityVnode(vnode_t file, vfs_context_t context, dev_t expectedDataDevice,
                                 uint8_t identityOut[kIdentityBytes], bool create) {
    vnode_t device = vfs_devvp(vnode_mount(file));
    const bool selected = device && vnode_specrdev(device) == expectedDataDevice;
    if (device) vnode_put(device);

    struct vnode_attr attributes;
    VATTR_INIT(&attributes);
    VATTR_WANTED(&attributes, va_uid);
    VATTR_WANTED(&attributes, va_mode);
    VATTR_WANTED(&attributes, va_nlink);
    VATTR_WANTED(&attributes, va_data_size);
    int error = vnode_getattr(file, &attributes, context);
    if (error) return error;

    IdentityFileAttrs attrs;
    attrs.onExpectedDevice = selected;
    attrs.isRegularFile = (vnode_vtype(file) == VREG);
    attrs.hasUid = VATTR_IS_SUPPORTED(&attributes, va_uid);
    attrs.hasMode = VATTR_IS_SUPPORTED(&attributes, va_mode);
    attrs.hasNlink = VATTR_IS_SUPPORTED(&attributes, va_nlink);
    attrs.hasSize = VATTR_IS_SUPPORTED(&attributes, va_data_size);
    attrs.uid = attributes.va_uid;
    attrs.mode = attributes.va_mode;
    attrs.nlink = attributes.va_nlink;
    attrs.size = attributes.va_data_size;
    error = validateIdentityAttrs(attrs, create);
    if (error) return error;

    if (create) read_random(identityOut, kIdentityBytes);
    int residual = 0;
    error = vn_rdwr(create ? UIO_WRITE : UIO_READ, file,
                    reinterpret_cast<char *>(identityOut), kIdentityBytes, 0,
                    UIO_SYSSPACE, create ? IO_UNIT : 0,
                    vfs_context_ucred(context), &residual, vfs_context_proc(context));
    if (!error && residual) error = EIO;
    if (!error && create) error = VNOP_FSYNC(file, MNT_WAIT, context);
    return error;
}

// Loads /private/var/.unixnu-aks-identity-v1 read-only by default. When allowCreate is true,
// creates the 0600 file exclusively if absent, recovers a zero-byte interrupted creation, and
// fsyncs both the file and /private/var.
inline int loadOrCreateDataIdentity(dev_t expectedDataDevice, uint8_t identityOut[kIdentityBytes],
                                    bool allowCreate = false,
                                    const char *path = kDefaultIdentityPath,
                                    const char *parentDir = kDefaultIdentityDir) {
    vfs_context_t context = vfs_context_kernel();
    vnode_t file = nullptr;
    int mode = FREAD;
    int error = vnode_open(path, mode | O_NONBLOCK, 0, VNODE_LOOKUP_NOFOLLOW_ANY, &file, context);
    if (error == ENOENT && allowCreate) {
        mode = FWRITE;
        error = vnode_open(path, mode | O_CREAT | O_EXCL | O_NONBLOCK, 0600,
                           VNODE_LOOKUP_NOFOLLOW_ANY, &file, context);
        if (error == EEXIST) {
            mode = FREAD;
            error = vnode_open(path, mode | O_NONBLOCK, 0, VNODE_LOOKUP_NOFOLLOW_ANY, &file, context);
        }
    }
    if (error) return error;

    error = transferIdentityVnode(file, context, expectedDataDevice, identityOut, mode == FWRITE);
    int closeError = vnode_close(file, mode, context);
    if (error == ENODATA && mode == FREAD && !closeError && allowCreate) {
        mode = FWRITE;
        error = vnode_open(path, mode | O_NONBLOCK, 0, VNODE_LOOKUP_NOFOLLOW_ANY, &file, context);
        if (error) return error;
        error = transferIdentityVnode(file, context, expectedDataDevice, identityOut, true);
        closeError = vnode_close(file, mode, context);
    }
    if (!error) error = closeError;
    if (!error && mode == FWRITE && parentDir) {
        vnode_t directory = nullptr;
        error = vnode_lookup(parentDir, VNODE_LOOKUP_NOFOLLOW_ANY, &directory, context);
        if (!error) {
            error = VNOP_FSYNC(directory, MNT_WAIT, context);
            vnode_put(directory);
        }
    }
    return error;
}
#endif

}  // namespace unixnu::aks_identity
