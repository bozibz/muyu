// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
//
// Software AppleKeyStore service upgraded to UniXNU/AppleKeyStoreState (2051df3,
// BSD-2-Clause-Patent) with MinimalAppleSEP (2662e83) companion bridge support:
//   - Device/system keybag (handles 0, -3, -6) with backward-compatible
//     legacy SHA-256 wrap/unwrap AND opt-in (`aks-keybag=1`) RFC 3394 AES-256 Key Wrap
//     ('UXKW') + Argon2id v1.3 / PBKDF2-SHA-256 dual-slot ('UXKB') keybag persistence via
//     NativeKeyStoreKeybagFile.h (VNODE_LOOKUP_NOFOLLOW_ANY + F_FULLFSYNC).
//   - Optional persistent Data-volume identity safeguard (`aks-data-identity=1|2`) via
//     NativeKeyStoreIdentityFile.h (VNODE_LOOKUP_NOFOLLOW_ANY, root 0600, single link).
//   - Per-UID software keybags (UID >= 500, handles -uid and session alias -2) for secd's
//     Data Protection Keychain and applekeystored's user.kb load/unlock lifecycle.
//   - macOS Lock Screen soft screen-lock (sel 8, sel 32, sel 9; gated by aks-screen-lock=0|1)
//     and NVRAM-backed screen-lock grace period store (sel 30, sel 31, GracePeriodStore +
//     OpenDirectory ShadowHash verification via readShadowHash).
//   - Software FileVault / SecureToken support (kCapFileVault, selectors 74..78, 84, 85):
//     128-byte EFV1 verifier and EFT1 volume access token blobs using PBKDF2-HMAC-SHA512 +
//     HMAC-SHA256 keyed from /chosen/unique-chip-id, plus ACM passphrase (type 1) and
//     FileVault/SecureToken (type 10) credential injection via performCommandV3.
//   - 1024-byte passcodes/secrets (matching macOS loginwindow MKBUnlockDevice) kept strictly
//     off the kernel stack via IOMallocData + wipe + IOFreeData.
//   - Selectors 15, 34, 42 (aks_verify_password -> MinimalAppleSEP when sep>=3 or KeybagEngine
//     when aks-keybag=1), 43 (aks_ref_key_* gated by aks-refkey=0|1), 57, 74..78, 84, 85,
//     88, 94, 105, 107, 139, 142, 150.
//
// Access is governed by a capability whitelist table (kClientPolicy). Unlisted callers receive
// kIOReturnNotReady on open(), and unauthorized -uid device-state queries return
// kIOReturnNotFound so LocalAuthentication stays on OpenDirectory / acm_fastsim=1.
#ifdef MUYU_KEYSTORE_HOST_TEST
#define NATIVE_AKS_HOST_TEST 1
#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/stat.h>
#include <unistd.h>
#include "tests/KeyStoreHostFixture.h"
#include "NativeKeyStoreCrypto.h"
#include "NativeKeyStoreKeybag.h"
#include "NativeKeyStoreKeybagFile.h"
#include "NativeKeyStoreIdentityFile.h"
#include "NativeKeyStorePasscodePolicy.h"
#include "NativeKeyStoreRefKey.h"
#include "MinimalAppleSEPAbi.h"
static inline void *ksAllocData(size_t bytes) { return IOMallocData(bytes); }
static inline void ksFreeData(void *ptr, size_t bytes) { IOFreeData(ptr, bytes); }
#else
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/crypto/sha2.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/codesign.h>
#include <sys/dirent.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/mount.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include "NativeKeyStoreCrypto.h"
#include "NativeKeyStoreKeybag.h"
#include "NativeKeyStoreKeybagFile.h"
#include "NativeKeyStoreIdentityFile.h"
#include "NativeKeyStorePasscodePolicy.h"
#include "NativeKeyStoreRefKey.h"
#include "MinimalAppleSEPAbi.h"
static inline void *ksAllocData(size_t bytes) { return IOMallocData(bytes); }
static inline void ksFreeData(void *ptr, size_t bytes) { IOFreeData(ptr, bytes); }
#endif

#ifndef MUYU_KEYSTORE_HOST_TEST
extern "C" void muyu_fp_publish_platform_properties(void) __attribute__((weak_import));
extern "C" int32_t minimal_sep_verify_aks_password_kernel(int32_t handle,
                                                          uint32_t aksLockState,
                                                          uint32_t isAcm,
                                                          const uint8_t *rawIn,
                                                          size_t rawLen) __attribute__((weak_import));
extern "C" int32_t minimal_sep_query_keybag_state_kernel(int32_t handle,
                                                         MinimalSepKeybagState *outState)
    __attribute__((weak_import));
extern "C" void minimal_sep_aks_audit_kernel(uint32_t aksSelector, int32_t aksRc)
    __attribute__((weak_import));
#endif

// Exported C hooks (AppleKeyStoreState 2051df3 contract).
extern "C" int native_aks_keybag_enabled(void);
extern "C" int native_aks_passcode_reset(void);
extern "C" void native_aks_keybag_lock(void);
extern "C" void native_aks_keybag_unlock(void);
extern "C" int native_aks_keybag_copyin(uint64_t uaddr, void *dst, size_t len);
extern "C" uint64_t native_aks_keybag_now_seconds(void);
extern "C" void *native_aks_keybag_alloc_scratch(size_t bytes);
extern "C" void native_aks_keybag_free_scratch(void *ptr, size_t bytes);
extern "C" bool native_aks_keybag_write_slot(uint32_t slotIndex, const uint8_t slotData[4096]);
extern "C" int32_t native_aks_keybag_load_slots(const uint8_t *slot0, const uint8_t *slot1);
extern "C" int32_t native_aks_verify_passcode_kernel(const uint8_t *passcode, size_t len);
extern "C" int32_t native_aks_set_passcode_kernel(const uint8_t *oldPass, size_t oldLen,
                                                  const uint8_t *newPass, size_t newLen,
                                                  uint32_t kdfId);
extern "C" int32_t native_aks_remove_passcode_kernel(const uint8_t *oldPass, size_t oldLen);
extern "C" int32_t native_aks_enroll_ownership_kernel(const uint8_t tag[32]);
extern "C" void native_aks_query_keybag_state(bool *hasPasscodeOut, bool *lockedOut,
                                              uint32_t *failedOut, uint32_t *blockedSecOut);
#ifndef MUYU_KEYSTORE_HOST_TEST
extern "C" void native_aks_keybag_try_load(void);
#endif

#ifdef MUYU_KEYSTORE_HOST_TEST
struct KeyStoreHostControls {
    int keybagEnabled = 0;
    int passcodeReset = 0;
    int softScreenLock = 1;
    int refKeyEnabled = 0;
    uint32_t lockState = 0;
    uint32_t sepMode = 0;
    uint64_t nowSeconds = 1000;
    const char *usersDir = nullptr;
    uint32_t sessionUid = 0;
    bool hasAuditUid = false;
    uint32_t auditUid = 0;
    bool hasRealUid = false;
    uint32_t realUid = 0;
    bool isPlatformBinary = false;
    int64_t fvPbkdf2Iterations = 100000;
    int (*copyinFn)(uint64_t uaddr, void *dst, size_t len) = nullptr;
    bool (*writeSlotFn)(uint32_t slotIndex, const uint8_t slotData[4096]) = nullptr;
    int32_t (*sepVerifyFn)(int32_t handle, uint32_t aksLockState, uint32_t isAcm,
                           const uint8_t *rawIn, size_t rawLen) = nullptr;
    int32_t (*sepQueryStateFn)(int32_t handle, MinimalSepKeybagState *outState) = nullptr;
};
inline KeyStoreHostControls gHostAks{};
#endif

namespace erhai_aks {

using unixnu::aks_crypto::Sha256;

constexpr uint32_t kSelCreateBag = 2, kSelSaveBag = 3, kSelUnloadBag = 4, kSelSetSystem = 5, kSelLoadBag = 6;
constexpr uint32_t kSelLockState = 7, kSelLockDevice = 8, kSelUnlockDevice = 9;
constexpr uint32_t kSelWrapKey = 10, kSelUnwrapKey = 11, kSelUnlockBag = 12, kSelLockBag = 13;
constexpr uint32_t kSelGetSystem = 14, kSelChangeSecret = 15, kSelDeviceState = 17, kSelBagUuid = 23;
constexpr uint32_t kSelSetConfiguration = 30, kSelGetConfiguration = 31, kSelLockDeviceNow = 32, kSelStashCreate = 34;
constexpr uint32_t kSelExtendedDeviceState = 35, kSelGeneration = 40;
constexpr uint32_t kSelVerifyPassword = 42, kSelRefKey = 43, kSelRemotePeerGetState = 57;
constexpr uint32_t kSelFvNewVek = 74, kSelFvVerify = 75, kSelFvNewKek = 76;
constexpr uint32_t kSelFvRewrap = 77, kSelFvGetSize = 78, kSelFvSetProtection = 84, kSelFvGetBlobState = 85;
constexpr uint32_t kSelChangeSecretEpilogue = 88, kSelSeSupportInRm = 94;
constexpr uint32_t kSelChangeSecretEpilogueIos = 105, kSelSeSupportInRmIsSet = 107;
constexpr uint32_t kSelMementoGetState = 139, kSelGetInternalState = 142, kSelSystemCapability = 150;
constexpr uint32_t kSelCacheFlow = 160;

constexpr uint64_t kFvOpBindAccessToken = 3, kFvOpDeleteVerifier = 11, kFvOpGrantOwnership = 16, kFvOpOwnersExist = 17;
constexpr uint64_t kFvOpLockVolumeBag = 25, kFvOpSidpStatus = 26;
constexpr size_t kMaxPasscodeBytes = unixnu::aks_keybag::kMaxPasscodeBytes;  // 1024 B; loginwindow sends strnlen(password, 1024) bytes to MKBUnlockDevice
constexpr size_t kMaxSecretBytes = unixnu::aks_policy::kMaxSecretBytes;
static_assert(kMaxPasscodeBytes == 1024u, "Keybag passcode limit must be 1024 B");
static_assert(kMaxSecretBytes == kMaxPasscodeBytes, "Keybag and policy secret limits must match");
constexpr size_t kMaxConfigBytes = 1024;    // configuration DER: grace period plus passcode or ACM handle
constexpr size_t kMaxPackedVerifyBytes = 4u + kMaxPasscodeBytes + 16u;
constexpr size_t kMaxFvDerInBytes = 512;
constexpr int64_t kMaxGracePeriod = 0x7fffffff;  // MobileKeyBag reads this value as "screen lock off"

constexpr size_t kMinChipIdBytes = 8, kTagBytes = 8, kMaxKeyBytes = 256, kUserBlobBytes = 24;
constexpr size_t kSha256Bytes = 32;
constexpr uint64_t kSystemHandle = 0, kLockedState = 1, kUnlockedSinceBoot = 4;
constexpr uint32_t kStateFlags = 4, kUnlockedState = 0, kMinUserUid = 500;
constexpr int32_t kStagingHandle = 1, kSessionHandle = -2, kSystemKeychainHandle = -6;
constexpr IOReturn kAksError = static_cast<IOReturn>(0xe00002bc);
constexpr IOReturn kAksUnsupported = static_cast<IOReturn>(0xe00002c7);
constexpr IOReturn kAksAuthError = static_cast<IOReturn>(0xe00002ce);      // kIOReturnNotReadable -> PlistFile invalid credentials
constexpr IOReturn kAksNotPermitted = static_cast<IOReturn>(0xe00002e2);
constexpr IOReturn kAksFvUnsupported = static_cast<IOReturn>(0xe00002e6);  // kIOReturnUnsupportedMode -> ownership not supported
constexpr IOReturn kAksNotFound = static_cast<IOReturn>(0xe00002f0);       // kIOReturnNotFound -> MobileKeyBag -8

// Capabilities granted by kClientPolicy on open().
constexpr uint32_t kCapState        = 1u << 0;  // system keybag handle, UUID, generation and cache flow (14, 23, 40, 160)
constexpr uint32_t kCapKeys         = 1u << 1;  // wrap/unwrap keys, ref-key, own session/user bag crypto
constexpr uint32_t kCapBags         = 1u << 2;  // create/save/load/set_system/unlock/lock/unload user keybags
constexpr uint32_t kCapVerify       = 1u << 3;  // sel 42 verify password (when sep>=3 or aks-keybag=1)
constexpr uint32_t kCapScreenLock   = 1u << 4;  // sel 8/32/9 macOS soft screen-lock
constexpr uint32_t kCapFileVault    = 1u << 5;  // software FileVault / SecureToken operations (74..78, 84, 85)
constexpr uint32_t kCapDomainSelect = 1u << 6;  // console-domain selection in aks_fv_verify_user_opts (opts & 2)
constexpr uint32_t kCapConfig       = 1u << 7;  // change grace-period configuration without a passcode (sel 30)
constexpr uint32_t kCapInfo         = 1u << 8;  // keystore.info internal-state query (sel 142)
constexpr uint32_t kCapBagUuid      = 1u << 9;  // device keybag UUID query (sel 23)

struct ClientRule {
    const char *entitlement;
    const char *requiredAlso;
    bool requireAdmin;
    bool requireAuthMode;  // only active when aks-keybag=1 or sep>=3
    uint32_t caps;
};

// Entitlement-to-capability policy table (evaluated additively in open()).
// Verified against macOS 27.3 (26C5035r) and 27.3.1 (26C91) OS volumes:
//   - access-keychain-keys: secd (UID 501 / root), securityd_system, coreauthd
//   - domain.select + config.set.user_uuid (root): matches only /usr/libexec/applekeystored
//   - BluetoothServices (root): bluetoothd
//   - filevault: opendirectoryd, storagekitd, authd, coreauthd, keybagd, applekeystored, syspolicyd, coreautha, apfs
//   - domain.select (root): opendirectoryd, applekeystored (console domain opts & 2 in aks_fv_verify_user_opts)
//   - config.set: loginwindow (screen-lock grace period sel 30)
//   - info: AppleKeyStore read-only internal-state query (sel 142)
//   - device.uuid: sharingd (device keybag UUID query via sel 23)
//   - Opt-in auth modes (aks-keybag=1 or sep>=3):
//       * device.verify: LocalAuthenticationRemoteService (kCapState | kCapVerify only)
//       * console + domain.console (root): loginwindow (kCapState | kCapScreenLock only)
constexpr ClientRule kClientPolicy[] = {
    {"com.apple.keystore.access-keychain-keys", nullptr, false, false,
     kCapState | kCapKeys | kCapVerify | kCapScreenLock},
    {"com.apple.keystore.domain.select", "com.apple.keystore.config.set.user_uuid", true, false,
     kCapState | kCapBags | kCapScreenLock},
    {"com.apple.BluetoothServices", nullptr, true, false, kCapState},
    {"com.apple.keystore.filevault", nullptr, false, false, kCapFileVault},
    {"com.apple.keystore.domain.select", nullptr, true, false, kCapDomainSelect},
    {"com.apple.keystore.config.set", nullptr, false, false, kCapConfig},
    {"com.apple.keystore.info", nullptr, false, false, kCapInfo},
    {"com.apple.keystore.device.uuid", nullptr, false, false, kCapBagUuid},
    {"com.apple.keystore.device.verify", nullptr, false, true, kCapState | kCapVerify},
    {"com.apple.keystore.console", "com.apple.keystore.domain.console", true, true,
     kCapState | kCapScreenLock},
};

volatile uint32_t gSoftDeviceLocked = 0;
unixnu::aks_keybag::KeybagEngine gKeybag;

struct KeybagLockGuard {
    KeybagLockGuard() { native_aks_keybag_lock(); }
    ~KeybagLockGuard() { native_aks_keybag_unlock(); }
    KeybagLockGuard(const KeybagLockGuard &) = delete;
    KeybagLockGuard &operator=(const KeybagLockGuard &) = delete;
};

struct KeybagSnapshot {
    bool initialized = false;
    bool corrupted = false;
    bool hasPasscode = false;
    uint8_t salt[unixnu::aks_keybag::kSaltBytes] = {};
    unixnu::aks_keybag::KdfParams kdf;
};

KeybagSnapshot snapshotKeybag()
{
    KeybagLockGuard guard;
    KeybagSnapshot s;
    s.initialized = gKeybag.isInitialized();
    s.corrupted = gKeybag.isCorrupted();
    s.hasPasscode = gKeybag.hasPasscode();
    if (s.initialized && s.hasPasscode) {
        memcpy(s.salt, gKeybag.activeSalt(), sizeof(s.salt));
        s.kdf = gKeybag.activeKdfParams();
    }
    return s;
}

bool keybagModeEnabled()
{
    return native_aks_keybag_enabled() > 0;
}

bool passcodeResetRequested()
{
    return native_aks_passcode_reset() > 0;
}

bool softScreenLockEnabled()
{
#ifdef MUYU_KEYSTORE_HOST_TEST
    return gHostAks.softScreenLock != 0;
#else
    static int cached = -2;
    if (cached == -2) {
        int mode = 1;  // enabled by default on macOS
        unsigned value = 1;
        if (PE_parse_boot_argn("aks-screen-lock", &value, sizeof(value)))
            mode = (value != 0) ? 1 : 0;
        cached = mode;
    }
    return cached > 0;
#endif
}

bool refKeyEnabled()
{
#ifdef MUYU_KEYSTORE_HOST_TEST
    return gHostAks.refKeyEnabled != 0;
#else
    static int cached = -2;
    if (cached == -2) {
        int mode = 0;  // disabled by default on macOS, opt-in via aks-refkey=1
        unsigned value = 0;
        if (PE_parse_boot_argn("aks-refkey", &value, sizeof(value)))
            mode = (value != 0) ? 1 : 0;
        cached = mode;
    }
    return cached > 0;
#endif
}

uint32_t aksDefaultLockState()
{
#ifdef MUYU_KEYSTORE_HOST_TEST
    return gHostAks.lockState;
#else
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        if (!PE_parse_boot_argn("aks-sls", &value, sizeof(value)) || value > 7u)
            value = 0;
        cached = static_cast<int>(value);
    }
    return static_cast<uint32_t>(cached);
#endif
}

uint32_t sepModeEnabled()
{
#ifdef MUYU_KEYSTORE_HOST_TEST
    return gHostAks.sepMode;
#else
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        if (!PE_parse_boot_argn("sep", &value, sizeof(value)))
            value = 0;
        cached = static_cast<int>(value);
    }
    return static_cast<uint32_t>(cached);
#endif
}

void wipe(void *buf, size_t n)
{
    unixnu::aks_crypto::wipeMemory(buf, n);
}

void putLe32(uint8_t out[4], uint32_t v)
{
    unixnu::aks_crypto::storeLe32(out, v);
}

uint32_t getLe32(const uint8_t in[4])
{
    return unixnu::aks_crypto::loadLe32(in);
}

bool normHandle(uint64_t raw, int32_t &out)
{
    uint64_t hi = raw >> 32;
    if (hi != 0 && hi != 0xffffffffULL)
        return false;
    out = static_cast<int32_t>(static_cast<uint32_t>(raw));
    return !(hi == 0xffffffffULL && out >= 0);
}

bool isSystemBag(uint64_t raw)
{
    int32_t h = 0;
    return normHandle(raw, h) && (h == 0 || h == -3);
}

// AKSHandle.systemKeychain (-6): device/system keychain bag alias (securityd_system).
bool isSystemKeychainBag(uint64_t raw)
{
    int32_t h = 0;
    return normHandle(raw, h) && h == kSystemKeychainHandle;
}

bool isPerUserBagHandle(int32_t h)
{
    return h < -3 && h != kSystemKeychainHandle;
}

#ifndef MUYU_KEYSTORE_HOST_TEST
extern "C" int muyu_xnu_copyin(uint64_t uaddr, void *kaddr, size_t len) __asm__("_copyin") __attribute__((weak_import));
extern "C" volatile dev_t native_owner_data_device __attribute__((weak_import));
extern "C" volatile int native_owner_data_stage __attribute__((weak_import));
extern "C" volatile int native_owner_data_status __attribute__((weak_import));
extern "C" volatile int native_owner_data_readonly __attribute__((weak_import));

bool muyuDataReady()
{
    return &native_owner_data_device && &native_owner_data_stage && &native_owner_data_status &&
           native_owner_data_stage >= 4 && native_owner_data_status == 0 &&
           native_owner_data_device != NODEV;
}

bool muyuDataReadOnly()
{
    return &native_owner_data_readonly && native_owner_data_readonly != 0;
}
#endif

size_t readUniqueChipId(uint8_t *out, size_t capacity)
{
#ifndef MUYU_KEYSTORE_HOST_TEST
    // Optional persistent /private/var/.unixnu-aks-identity-v1 safeguard via NativeKeyStoreIdentityFile.h:
    //   aks-data-identity=1 : load existing valid 0600 file read-only (VNODE_LOOKUP_NOFOLLOW_ANY)
    //   aks-data-identity=2 : load or create on verified Data device
    static uint8_t cachedFileId[unixnu::aks_identity::kIdentityBytes];
    static volatile uint32_t cachedFileValid = 0;
    unsigned fileMode = 0;
    if (capacity >= unixnu::aks_identity::kIdentityBytes &&
        PE_parse_boot_argn("aks-data-identity", &fileMode, sizeof(fileMode)) && fileMode >= 1u) {
        if (__atomic_load_n(&cachedFileValid, __ATOMIC_ACQUIRE) == 0u && muyuDataReady()) {
            const bool allowCreate = (fileMode >= 2u) && !muyuDataReadOnly();
            uint8_t loaded[unixnu::aks_identity::kIdentityBytes] = {};
            if (unixnu::aks_identity::loadOrCreateDataIdentity(
                    native_owner_data_device, loaded, allowCreate) == 0) {
                memcpy(cachedFileId, loaded, sizeof(cachedFileId));
                __atomic_store_n(&cachedFileValid, 1u, __ATOMIC_RELEASE);
            }
            wipe(loaded, sizeof(loaded));
        }
        if (__atomic_load_n(&cachedFileValid, __ATOMIC_ACQUIRE) != 0u) {
            memcpy(out, cachedFileId, sizeof(cachedFileId));
            return sizeof(cachedFileId);
        }
    }
#endif
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *data = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    size_t len = data ? data->getLength() : 0;
    const uint8_t *bytes = len ? static_cast<const uint8_t *>(data->getBytesNoCopy()) : nullptr;
    uint8_t nonZero = 0;
    if (bytes && len >= kMinChipIdBytes && len <= capacity) {
        for (size_t i = 0; i < len; ++i) {
            out[i] = bytes[i];
            nonZero |= bytes[i];
        }
    } else {
        len = 0;
    }
    if (chosen)
        chosen->release();
    return nonZero ? len : 0;
}

bool deviceKey(uint8_t key[kSha256Bytes])
{
    uint8_t id[32];
    size_t n = readUniqueChipId(id, sizeof(id));
    if (!n)
        return false;
    static const char kDomain[] = "UniXNU AppleKeyStore v1";
    Sha256 ctx;
    ctx.update(kDomain, sizeof(kDomain) - 1);
    ctx.update(id, n);
    ctx.final(key);
    wipe(id, sizeof(id));
    return true;
}

bool userBagUuid(uint32_t uid, uint8_t uuid[16])
{
    uint8_t dev[kSha256Bytes], digest[kSha256Bytes], ule[4];
    if (!deviceKey(dev))
        return false;
    const uint8_t label = 'V';
    putLe32(ule, uid);
    Sha256 ctx;
    ctx.update(dev, sizeof(dev));
    ctx.update(&label, 1);
    ctx.update(ule, sizeof(ule));
    ctx.final(digest);
    memcpy(uuid, digest, 16);
    wipe(dev, sizeof(dev));
    wipe(digest, sizeof(digest));
    return true;
}

bool userClassKey(uint32_t uid, uint32_t keyclass, uint8_t key[kSha256Bytes])
{
    uint8_t dev[kSha256Bytes], uuid[16], ule[4], cle[4];
    if (!deviceKey(dev) || !userBagUuid(uid, uuid)) {
        wipe(dev, sizeof(dev));
        return false;
    }
    const uint8_t label = 'K';
    putLe32(ule, uid);
    putLe32(cle, keyclass);
    Sha256 ctx;
    ctx.update(dev, sizeof(dev));
    ctx.update(&label, 1);
    ctx.update(ule, sizeof(ule));
    ctx.update(uuid, sizeof(uuid));
    ctx.update(cle, sizeof(cle));
    ctx.final(key);
    wipe(dev, sizeof(dev));
    wipe(uuid, sizeof(uuid));
    return true;
}

bool encodeUserBlob(uint32_t uid, uint8_t blob[kUserBlobBytes])
{
    uint8_t dev[kSha256Bytes], digest[kSha256Bytes];
    if (!deviceKey(dev))
        return false;
    memcpy(blob, "UKB2", 4);
    putLe32(blob + 4, 1);
    putLe32(blob + 8, uid);
    putLe32(blob + 12, 0);
    const uint8_t label = 'B';
    Sha256 ctx;
    ctx.update(dev, sizeof(dev));
    ctx.update(&label, 1);
    ctx.update(blob, 16);
    ctx.final(digest);
    memcpy(blob + 16, digest, kTagBytes);
    wipe(dev, sizeof(dev));
    wipe(digest, sizeof(digest));
    return true;
}

bool decodeUserBlob(const uint8_t *blob, size_t len, uint32_t &uidOut)
{
    if (!blob || len != kUserBlobBytes || memcmp(blob, "UKB2", 4) != 0 ||
        getLe32(blob + 4) != 1 || getLe32(blob + 12) != 0)
        return false;
    uint32_t uid = getLe32(blob + 8);
    if (uid != 0 && uid < kMinUserUid)
        return false;
    uint8_t expected[kUserBlobBytes];
    if (!encodeUserBlob(uid, expected))
        return false;
    const bool eq = unixnu::aks_crypto::ctEqual(expected + 16, blob + 16, kTagBytes);
    wipe(expected, sizeof(expected));
    if (!eq)
        return false;
    uidOut = uid;
    return true;
}

void wrapTag(const uint8_t key[kSha256Bytes], const uint8_t *plain, size_t n, uint8_t tag[kTagBytes])
{
    uint8_t digest[kSha256Bytes];
    const uint8_t label = 'T';
    Sha256 ctx;
    ctx.update(key, kSha256Bytes);
    ctx.update(&label, 1);
    if (plain && n)
        ctx.update(plain, n);
    ctx.final(digest);
    memcpy(tag, digest, kTagBytes);
    wipe(digest, sizeof(digest));
}

void wrapStream(const uint8_t key[kSha256Bytes], const uint8_t tag[kTagBytes],
                const uint8_t *in, uint8_t *out, size_t n)
{
    const uint8_t label = 'S';
    uint8_t digest[kSha256Bytes];
    for (size_t at = 0; at < n; at += kSha256Bytes) {
        uint8_t counter[4] = {
            static_cast<uint8_t>(at >> 5), static_cast<uint8_t>(at >> 13),
            static_cast<uint8_t>(at >> 21), static_cast<uint8_t>(at >> 29),
        };
        Sha256 ctx;
        ctx.update(key, kSha256Bytes);
        ctx.update(&label, 1);
        ctx.update(tag, kTagBytes);
        ctx.update(counter, sizeof(counter));
        ctx.final(digest);
        for (size_t i = 0; i < kSha256Bytes && at + i < n; ++i)
            out[at + i] = static_cast<uint8_t>(in[at + i] ^ digest[i]);
    }
    wipe(digest, sizeof(digest));
}

void sha256Parts(const uint8_t *p0, size_t n0, const uint8_t *p1, size_t n1,
                 const uint8_t *p2, size_t n2, const uint8_t *p3, size_t n3,
                 uint8_t digestOut[32])
{
    Sha256 hash;
    if (p0 && n0) hash.update(p0, n0);
    if (p1 && n1) hash.update(p1, n1);
    if (p2 && n2) hash.update(p2, n2);
    if (p3 && n3) hash.update(p3, n3);
    hash.final(digestOut);
}

bool aksRandomBytes(uint8_t *dst, size_t len)
{
    if (!dst && len > 0)
        return false;
#ifndef MUYU_KEYSTORE_HOST_TEST
    if (len > 0)
        read_random(dst, static_cast<unsigned int>(len));
    return true;
#else
    static volatile uint64_t counter = 1;
    uint8_t key[32];
    if (!deviceKey(key))
        return false;
    static const char kDomain[] = "UXRK-RNG";
    for (size_t off = 0; off < len; off += 32) {
        uint64_t seq = __atomic_fetch_add(&counter, 1u, __ATOMIC_RELAXED);
        uint8_t seqLe[8];
        unixnu::aks_crypto::storeLe64(seqLe, seq);
        uint8_t digest[32];
        Sha256 hash;
        hash.update(key, sizeof(key));
        hash.update(kDomain, sizeof(kDomain) - 1);
        hash.update(seqLe, sizeof(seqLe));
        hash.final(digest);
        size_t take = (len - off < 32) ? (len - off) : 32;
        memcpy(dst + off, digest, take);
    }
    wipe(key, sizeof(key));
    return true;
#endif
}

bool kbRandomBytes(void *, uint8_t *dst, size_t len) { return aksRandomBytes(dst, len); }
bool kbDeviceKey(void *, uint8_t out[32]) { return deviceKey(out); }
uint64_t kbNowSeconds(void *) { return native_aks_keybag_now_seconds(); }
void *kbAllocScratch(void *, size_t bytes) { return native_aks_keybag_alloc_scratch(bytes); }
void kbFreeScratch(void *, void *ptr, size_t bytes) { native_aks_keybag_free_scratch(ptr, bytes); }
bool kbWriteSlot(void *, uint32_t slotIndex, const uint8_t slotData[4096])
{
    return native_aks_keybag_write_slot(slotIndex, slotData);
}

unixnu::aks_keybag::KeybagCallbacks makeKeybagCallbacks()
{
    unixnu::aks_keybag::KeybagCallbacks cb;
    cb.ctx = nullptr;
    cb.randomBytes = kbRandomBytes;
    cb.deviceKey = kbDeviceKey;
    cb.nowSeconds = kbNowSeconds;
    cb.allocScratch = kbAllocScratch;
    cb.freeScratch = kbFreeScratch;
    cb.writeSlot = kbWriteSlot;
    return cb;
}

void querySepLiveState(int32_t handle, uint32_t &failedOut, uint32_t &backoffOut)
{
    if (sepModeEnabled() < 3u)
        return;
    MinimalSepKeybagState st{};
    int32_t rc = kMinimalSepStatusUnsupported;
#ifdef MUYU_KEYSTORE_HOST_TEST
    if (gHostAks.sepQueryStateFn) {
        rc = gHostAks.sepQueryStateFn(handle, &st);
        if (rc != 0 || (handle == 0 && st.configured == 0)) {
            MinimalSepKeybagState st3{};
            if (gHostAks.sepQueryStateFn(kMinimalSepKeybagSession, &st3) == 0 && st3.configured != 0) {
                st = st3;
                rc = 0;
            }
        }
    }
#else
    if (&minimal_sep_query_keybag_state_kernel) {
        rc = minimal_sep_query_keybag_state_kernel(handle, &st);
        if (rc != 0 || (handle == 0 && st.configured == 0)) {
            MinimalSepKeybagState st3{};
            if (minimal_sep_query_keybag_state_kernel(kMinimalSepKeybagSession, &st3) == 0 &&
                st3.configured != 0) {
                st = st3;
                rc = 0;
            }
        }
    }
#endif
    if (rc == 0 && st.configured != 0) {
        failedOut = st.failedCount;
        backoffOut = st.backoffSec;
    }
}

// Per-UID software keybag table: one node per UID (no fixed bag cap, no dynamic handle pool), plus one fixed
// staging slot (handle 1) for applekeystored's two-step create/load -> set_system -> unload handshake.
class UserBagStore {
    struct Node {
        uint32_t uid;
        bool registered;
        bool unlocked;
        Node *next;
    };
    struct Staging {
        bool active;
        bool unlocked;
        uint32_t uid;
    };
    IOLock *fLock = nullptr;
    Node *fHead = nullptr;
    Staging fStaging{false, false, 0};
    uint32_t fActiveClients = 0;
    bool fStopping = false;

    Node *findLocked(uint32_t uid) const
    {
        for (Node *n = fHead; n; n = n->next) {
            if (n->uid == uid)
                return n;
        }
        return nullptr;
    }

    Node *ensureLocked(uint32_t uid, bool defaultUnlocked)
    {
        if (Node *n = findLocked(uid))
            return n;
        Node *n = static_cast<Node *>(IOMallocZero(sizeof(Node)));
        if (!n)
            return nullptr;
        n->uid = uid;
        n->registered = false;
        n->unlocked = defaultUnlocked;
        n->next = fHead;
        fHead = n;
        return n;
    }

public:
    bool init()
    {
        __atomic_store_n(&fStopping, false, __ATOMIC_RELAXED);
        fActiveClients = 0;
        fLock = IOLockAlloc();
        return fLock != nullptr;
    }

    void destroy()
    {
        // Never call IOLockFree() here: concurrent callers may have loaded fLock.
        // Only AppleKeyStore::free() calls freeLock() once IOKit guarantees zero callers.
        IOLock *lk = fLock;
        if (!lk)
            return;
        IOLockLock(lk);
        __atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
        if (fActiveClients != 0) {
            IOLockUnlock(lk);
            return;
        }
        Node *n = fHead;
        fHead = nullptr;
        fStaging = Staging{false, false, 0};
        IOLockUnlock(lk);
        while (n) {
            Node *next = n->next;
            IOFree(n, sizeof(Node));
            n = next;
        }
    }

    void freeLock()
    {
        IOLock *lk = fLock;
        if (!lk)
            return;
        IOLockLock(lk);
        __atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
        if (fActiveClients != 0) {
            IOLockUnlock(lk);
            return;
        }
        Node *n = fHead;
        fHead = nullptr;
        fStaging = Staging{false, false, 0};
        fLock = nullptr;
        IOLockUnlock(lk);
        while (n) {
            Node *next = n->next;
            IOFree(n, sizeof(Node));
            n = next;
        }
        IOLockFree(lk);
    }

    bool acquireClient()
    {
        IOLock *lk = fLock;
        if (!lk)
            return false;
        IOLockLock(lk);
        if (__atomic_load_n(&fStopping, __ATOMIC_RELAXED)) {
            IOLockUnlock(lk);
            return false;
        }
        ++fActiveClients;
        IOLockUnlock(lk);
        return true;
    }

    void releaseClient()
    {
        IOLock *lk = fLock;
        if (!lk)
            return;
        Node *toFree = nullptr;
        IOLockLock(lk);
        if (fActiveClients > 0)
            --fActiveClients;
        if (__atomic_load_n(&fStopping, __ATOMIC_RELAXED) && fActiveClients == 0) {
            toFree = fHead;
            fHead = nullptr;
            fStaging = Staging{false, false, 0};
        }
        IOLockUnlock(lk);
        while (toFree) {
            Node *next = toFree->next;
            IOFree(toFree, sizeof(Node));
            toFree = next;
        }
    }

    bool ready() const
    {
        return fLock != nullptr && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE);
    }

    IOReturn createBag(int32_t &handleOut)
    {
        if (!fLock)
            return kAksError;
        uint8_t dev[kSha256Bytes];
        if (!deviceKey(dev))
            return kAksError;
        wipe(dev, sizeof(dev));
        IOLockLock(fLock);
        fStaging = Staging{true, true, 0};
        IOLockUnlock(fLock);
        handleOut = kStagingHandle;
        return kIOReturnSuccess;
    }

    IOReturn loadBag(const uint8_t *blob, size_t len, int32_t &handleOut)
    {
        if (!fLock)
            return kAksError;
        uint32_t uid = 0;
        if (!decodeUserBlob(blob, len, uid))
            return kAksError;
        IOLockLock(fLock);
        fStaging = Staging{true, false, uid};
        IOLockUnlock(fLock);
        handleOut = kStagingHandle;
        return kIOReturnSuccess;
    }

    IOReturn saveBag(uint64_t rawHandle, uint8_t blob[kUserBlobBytes])
    {
        int32_t h = 0;
        if (!fLock || !normHandle(rawHandle, h))
            return kAksError;
        uint32_t uid = 0;
        bool ok = false;
        IOLockLock(fLock);
        if (h == kStagingHandle) {
            ok = fStaging.active;
            uid = fStaging.uid;
        } else if (h < -3) {
            int64_t neg = -static_cast<int64_t>(h);
            if (neg >= kMinUserUid && neg <= 0x7fffffffLL) {
                Node *n = findLocked(static_cast<uint32_t>(neg));
                if (n && n->registered) {
                    ok = true;
                    uid = n->uid;
                }
            }
        }
        IOLockUnlock(fLock);
        if (!ok)
            return kAksError;
        return encodeUserBlob(uid, blob) ? kIOReturnSuccess : kAksError;
    }

    IOReturn setSystem(uint64_t rawHandle, uint64_t rawTarget, uint32_t callerUid)
    {
        int32_t h = 0, t = 0;
        if (!fLock || !normHandle(rawHandle, h) || !normHandle(rawTarget, t) || h != kStagingHandle)
            return kAksError;
        uint32_t uid = 0;
        if (t == 0 || t == kSystemKeychainHandle)
            uid = 0;
        else if (t == -3)
            uid = callerUid;
        else if (t >= static_cast<int32_t>(kMinUserUid))
            uid = static_cast<uint32_t>(t);
        else
            return kAksError;
        IOLockLock(fLock);
        if (!fStaging.active || (uid != 0 && fStaging.uid != 0 && fStaging.uid != uid)) {
            IOLockUnlock(fLock);
            return kAksError;
        }
        IOReturn rc = kIOReturnSuccess;
        if (uid >= kMinUserUid) {
            Node *n = ensureLocked(uid, fStaging.unlocked);
            if (!n) {
                rc = kIOReturnNoMemory;
            } else {
                n->registered = true;
                n->unlocked = fStaging.unlocked;
                fStaging.uid = uid;
            }
        }
        IOLockUnlock(fLock);
        return rc;
    }

    IOReturn unloadBag(uint64_t rawHandle)
    {
        int32_t h = 0;
        if (!fLock || !normHandle(rawHandle, h))
            return kAksError;
        bool ok = false;
        IOLockLock(fLock);
        if (h == kStagingHandle) {
            ok = fStaging.active;
            fStaging = Staging{false, false, 0};
        } else if (h < -3) {
            int64_t neg = -static_cast<int64_t>(h);
            if (neg >= kMinUserUid && neg <= 0x7fffffffLL) {
                if (Node *n = findLocked(static_cast<uint32_t>(neg)); n && n->registered) {
                    n->registered = false;
                    n->unlocked = false;
                    ok = true;
                }
            }
        }
        IOLockUnlock(fLock);
        return ok ? kIOReturnSuccess : kAksError;
    }

    IOReturn setUnlocked(uint64_t rawHandle, bool unlocked)
    {
        int32_t h = 0;
        if (!fLock || !normHandle(rawHandle, h))
            return kAksError;
        IOReturn rc = kAksError;
        IOLockLock(fLock);
        if (h == kStagingHandle) {
            if (fStaging.active) {
                if (fStaging.uid >= kMinUserUid) {
                    Node *n = ensureLocked(fStaging.uid, unlocked);
                    if (!n) {
                        IOLockUnlock(fLock);
                        return kIOReturnNoMemory;
                    }
                    n->unlocked = unlocked;
                }
                fStaging.unlocked = unlocked;
                rc = kIOReturnSuccess;
            }
        } else if (h < -3) {
            int64_t neg = -static_cast<int64_t>(h);
            if (neg >= kMinUserUid && neg <= 0x7fffffffLL) {
                Node *n = ensureLocked(static_cast<uint32_t>(neg), unlocked);
                if (!n) {
                    rc = kIOReturnNoMemory;
                } else {
                    n->unlocked = unlocked;
                    rc = kIOReturnSuccess;
                }
            }
        }
        IOLockUnlock(fLock);
        return rc;
    }

    bool queryStaging(uint32_t &uidOut, bool &unlockedOut) const
    {
        if (!fLock)
            return false;
        IOLockLock(fLock);
        const bool ok = fStaging.active;
        if (ok) {
            uidOut = fStaging.uid;
            unlockedOut = fStaging.unlocked;
        }
        IOLockUnlock(fLock);
        return ok;
    }

    bool queryUser(uint32_t uid, bool requireRegistered, bool &unlockedOut) const
    {
        if (!fLock || uid < kMinUserUid)
            return false;
        IOLockLock(fLock);
        const Node *n = findLocked(uid);
        bool ok = false;
        if (requireRegistered) {
            if (n && n->registered) {
                unlockedOut = n->unlocked;
                ok = true;
            }
        } else {
            unlockedOut = n && n->unlocked;
            ok = true;
        }
        IOLockUnlock(fLock);
        return ok;
    }
};

IOReturn readInput(IOExternalMethodArguments *args, uint8_t *buf, size_t cap, size_t &outLen)
{
    if (args->structureInputDescriptor) {
        size_t n = args->structureInputDescriptor->getLength();
        if (!n || n > cap)
            return kIOReturnBadArgument;
        IOReturn rc = args->structureInputDescriptor->prepare();
        if (rc != kIOReturnSuccess)
            return rc;
        IOByteCount got = args->structureInputDescriptor->readBytes(0, buf, n);
        args->structureInputDescriptor->complete();
        if (got != n)
            return kIOReturnVMError;
        outLen = n;
        return kIOReturnSuccess;
    }
    size_t n = args->structureInputSize;
    if (!args->structureInput || !n || n > cap)
        return kIOReturnBadArgument;
    memcpy(buf, args->structureInput, n);
    outLen = n;
    return kIOReturnSuccess;
}

IOReturn writeOutput(IOExternalMethodArguments *args, const uint8_t *data, size_t n)
{
    if (args->structureOutputDescriptor) {
        if (n > args->structureOutputDescriptor->getLength())
            return kIOReturnNoSpace;
        IOReturn rc = args->structureOutputDescriptor->prepare();
        if (rc != kIOReturnSuccess)
            return rc;
        IOByteCount written = args->structureOutputDescriptor->writeBytes(0, data, n);
        args->structureOutputDescriptor->complete();
        if (written != n)
            return kIOReturnVMError;
        args->structureOutputDescriptorSize = static_cast<uint32_t>(n);
        return kIOReturnSuccess;
    }
    if (!args->structureOutput || n > args->structureOutputSize)
        return kIOReturnNoSpace;
    memcpy(args->structureOutput, data, n);
    args->structureOutputSize = static_cast<uint32_t>(n);
    return kIOReturnSuccess;
}

struct DerWriter {
    uint8_t *p;
    size_t cap, n = 0;
    bool ok = true;
    void put(uint8_t b) { if (n < cap) p[n++] = b; else ok = false; }
    void putBytes(const uint8_t *s, size_t l) { for (size_t i = 0; i < l; ++i) put(s[i]); }
    static size_t lenWidth(size_t l) { return l < 0x80 ? 1 : l < 0x100 ? 2 : 3; }
    void len(size_t l)
    {
        if (l < 0x80) {
            put(static_cast<uint8_t>(l));
        } else if (l < 0x100) {
            put(0x81);
            put(static_cast<uint8_t>(l));
        } else if (l < 0x10000) {
            put(0x82);
            put(static_cast<uint8_t>(l >> 8));
            put(static_cast<uint8_t>(l));
        } else {
            ok = false;
        }
    }
};

constexpr unsigned kDerMaxDepth = 8u;

bool parseDerLength(const uint8_t *buf, size_t len, size_t &pos, size_t &outLen)
{
    if (!buf || pos >= len)
        return false;
    const uint8_t first = buf[pos++];
    if (first < 0x80) {
        outLen = first;
        return outLen <= len - pos;
    }
    if (first == 0x80 || first == 0xff)
        return false;
    const size_t octets = static_cast<size_t>(first & 0x7fu);
    if (octets > 4u || octets > len - pos)
        return false;
    if (buf[pos] == 0u)
        return false;
    size_t value = 0;
    for (size_t i = 0; i < octets; ++i)
        value = (value << 8) | buf[pos++];
    if (value < 0x80u || value > len - pos)
        return false;
    outLen = value;
    return true;
}

bool validateDerTlv(const uint8_t *buf, size_t len, size_t &pos, unsigned depth)
{
    if (!buf || depth > kDerMaxDepth || pos >= len)
        return false;
    const uint8_t tag = buf[pos++];
    if ((tag & 0x1fu) == 0x1fu)
        return false;
    size_t contentLen = 0;
    if (!parseDerLength(buf, len, pos, contentLen))
        return false;
    const size_t end = pos + contentLen;
    if (tag & 0x20u) {
        if (depth == kDerMaxDepth)
            return false;
        while (pos < end) {
            if (!validateDerTlv(buf, end, pos, depth + 1u))
                return false;
        }
        return pos == end;
    }
    pos = end;
    return true;
}

bool validateDerSequence(const uint8_t *buf, size_t len)
{
    if (!buf || len < 2u || buf[0] != 0x30u)
        return false;
    size_t pos = 0;
    if (!validateDerTlv(buf, len, pos, 0u))
        return false;
    return pos == len;
}

size_t derIntegerContent(int64_t v, uint8_t out[9])
{
    uint64_t u = static_cast<uint64_t>(v);
    uint8_t raw[8];
    for (int i = 0; i < 8; ++i)
        raw[i] = static_cast<uint8_t>(u >> (56 - 8 * i));
    size_t start = 0;
    if (v >= 0) {
        while (start < 7 && raw[start] == 0)
            ++start;
        size_t n = 0;
        if (raw[start] & 0x80)
            out[n++] = 0;
        while (start < 8)
            out[n++] = raw[start++];
        return n;
    }
    while (start < 7 && raw[start] == 0xff && (raw[start + 1] & 0x80))
        ++start;
    size_t n = 0;
    while (start < 8)
        out[n++] = raw[start++];
    return n;
}

size_t intEntrySize(const char *key, int64_t value)
{
    uint8_t c[9];
    return 2 + (2 + strlen(key)) + (2 + derIntegerContent(value, c));
}

size_t octetEntrySize(const char *key, size_t valLen)
{
    return 2 + (2 + strlen(key)) + (2 + valLen);
}

void putIntEntry(DerWriter &w, const char *key, int64_t value)
{
    uint8_t c[9];
    size_t kl = strlen(key), il = derIntegerContent(value, c);
    w.put(0x30);
    w.len((2 + kl) + (2 + il));
    w.put(0x0c);
    w.put(static_cast<uint8_t>(kl));
    for (size_t i = 0; i < kl; ++i)
        w.put(static_cast<uint8_t>(key[i]));
    w.put(0x02);
    w.put(static_cast<uint8_t>(il));
    for (size_t i = 0; i < il; ++i)
        w.put(c[i]);
}

void putOctetEntry(DerWriter &w, const char *key, const uint8_t *val, size_t valLen)
{
    size_t kl = strlen(key);
    w.put(0x30);
    w.len((2 + kl) + (2 + valLen));
    w.put(0x0c);
    w.put(static_cast<uint8_t>(kl));
    for (size_t i = 0; i < kl; ++i)
        w.put(static_cast<uint8_t>(key[i]));
    w.put(0x04);
    w.put(static_cast<uint8_t>(valLen));
    for (size_t i = 0; i < valLen; ++i)
        w.put(val[i]);
}

size_t encodeDeviceState(uint8_t *out, size_t capacity, int64_t ss, int64_t sls,
                         int64_t sb, int64_t sfa, int64_t bh)
{
    struct Entry { const char *key; int64_t value; };
    const Entry entries[] = {{"ss", ss}, {"sls", sls}, {"sb", sb}, {"sfa", sfa}, {"sgs", 0},
                             {"sas", 0}, {"sgpe", 0}, {"srcd", 0}, {"sms", 0}, {"bh", bh}};
    size_t total = 0;
    for (const Entry &e : entries)
        total += intEntrySize(e.key, e.value);
    DerWriter w{out, capacity};
    w.put(0x31);
    w.len(total);
    for (const Entry &e : entries)
        putIntEntry(w, e.key, e.value);
    return w.ok ? w.n : 0;
}

size_t encodeInternalState(uint8_t *out, size_t capacity, int64_t ss, int64_t sls,
                           int64_t sb, int64_t sfa, const uint8_t *userUuid16)
{
    struct Entry { const char *key; int64_t value; };
    const Entry entries[] = {
        {"ss", ss}, {"sls", sls}, {"sb", sb}, {"sfa", sfa}, {"sgs", 0},
        {"sas", 0}, {"sgpe", 0}, {"srcd", 0}, {"sms", 0}, {"bh", 0},
        {"lt", 0}, {"cxw", 0}, {"sllt", 0}, {"slpu", 0}, {"slpa", 0},
        {"slmu", 0}, {"slma", 0},
    };
    size_t total = 0;
    for (const Entry &e : entries)
        total += intEntrySize(e.key, e.value);
    if (userUuid16)
        total += octetEntrySize("uuuid", 16);
    DerWriter w{out, capacity};
    w.put(0x31);
    w.len(total);
    for (const Entry &e : entries)
        putIntEntry(w, e.key, e.value);
    if (userUuid16)
        putOctetEntry(w, "uuuid", userUuid16, 16);
    return w.ok ? w.n : 0;
}

size_t encodeConfig(uint8_t *out, size_t capacity, const uint8_t *groupUuid, const uint8_t *userUuid,
                    int64_t gracePeriod = 0)
{
    size_t total = intEntrySize("etp", 172800) + intEntrySize("epp", 604800) +
                   intEntrySize("mua", 10) + intEntrySize("cf", 1) + intEntrySize("bd", 5) +
                   intEntrySize("gp", gracePeriod) + intEntrySize("cpg", 0);
    if (groupUuid)
        total += octetEntrySize("guuid", 16);
    if (userUuid)
        total += octetEntrySize("uuuid", 16);
    DerWriter w{out, capacity};
    w.put(0x31);
    w.len(total);
    putIntEntry(w, "etp", 172800);
    putIntEntry(w, "epp", 604800);
    if (groupUuid)
        putOctetEntry(w, "guuid", groupUuid, 16);
    putIntEntry(w, "mua", 10);
    putIntEntry(w, "cf", 1);
    putIntEntry(w, "bd", 5);
    if (userUuid)
        putOctetEntry(w, "uuuid", userUuid, 16);
    putIntEntry(w, "gp", gracePeriod);
    putIntEntry(w, "cpg", 0);
    return w.ok ? w.n : 0;
}

// ---- ShadowHash / bplist00 / PBKDF2-HMAC-SHA512 / GracePeriodStore / FileVault (BSD-2-Clause-Patent) ----

constexpr char kUsersDirectory[] = "/private/var/db/dslocal/nodes/Default/users";
constexpr size_t kMaxRecordBytes = 1u << 20;
constexpr size_t kMaxShadowBytes = 4096;
constexpr size_t kShadowEntropyBytes = 128, kShadowSaltBytes = 32;
constexpr int64_t kMinPbkdf2Iterations = 1, kMaxPbkdf2Iterations = 10000000;
constexpr size_t kDirectoryChunk = 8192;

struct ShadowHash {
    uint8_t entropy[kShadowEntropyBytes], salt[kShadowSaltBytes];
    int64_t iterations;
};

// bplist00 reader: every offset, length and reference is bounds-checked; an unexpected object fails the lookup.
class PropertyList {
    const uint8_t *fBytes = nullptr;
    size_t fTable = 0;  // offset table; objects lie in [8, fTable)
    uint64_t fCount = 0, fTop = 0;
    uint8_t fOffsetSize = 0, fRefSize = 0;

    static uint64_t bigEndian(const uint8_t *p, size_t n)
    {
        uint64_t v = 0;
        for (size_t i = 0; i < n; ++i)
            v = (v << 8) | p[i];
        return v;
    }

    static bool validWidth(uint8_t width) { return width == 1 || width == 2 || width == 4 || width == 8; }

    uint64_t refAt(size_t at) const { return bigEndian(fBytes + at, fRefSize); }

    bool object(uint64_t ref, uint8_t &type, uint64_t &count, size_t &body) const
    {
        if (ref >= fCount)
            return false;
        const uint64_t at = bigEndian(fBytes + fTable + ref * fOffsetSize, fOffsetSize);
        if (at < 8 || at >= fTable)
            return false;
        type = fBytes[at] >> 4;
        count = fBytes[at] & 0xf;
        body = static_cast<size_t>(at) + 1;
        if (type == 0x1) {
            if (count > 3 || (size_t(1) << count) > fTable - body)
                return false;
            count = size_t(1) << count;
            return true;
        }
        if (count == 0xf) {
            if (body >= fTable || (fBytes[body] >> 4) != 0x1 || (fBytes[body] & 0xf) > 3)
                return false;
            const size_t width = size_t(1) << (fBytes[body] & 0xf);
            if (width > fTable - body - 1)
                return false;
            count = bigEndian(fBytes + body + 1, width);
            body += 1 + width;
        }
        return true;
    }

    bool fits(size_t body, uint64_t count, size_t unit) const { return count <= (fTable - body) / unit; }

    bool typed(uint64_t ref, uint8_t want, size_t unit, uint64_t &count, size_t &body) const
    {
        uint8_t type = 0;
        return object(ref, type, count, body) && type == want && fits(body, count, unit);
    }

public:
    bool open(const uint8_t *bytes, size_t n)
    {
        if (!bytes || n < 8 + 1 + 32 || memcmp(bytes, "bplist00", 8) != 0)
            return false;
        const uint8_t *trailer = bytes + n - 32;
        const uint64_t table = bigEndian(trailer + 24, 8);
        fOffsetSize = trailer[6];
        fRefSize = trailer[7];
        fCount = bigEndian(trailer + 8, 8);
        fTop = bigEndian(trailer + 16, 8);
        if (!validWidth(fOffsetSize) || !validWidth(fRefSize) || !fCount || fTop >= fCount || table < 9 ||
            table > n - 32 || fCount > (n - 32 - table) / fOffsetSize)
            return false;
        fBytes = bytes;
        fTable = static_cast<size_t>(table);
        return true;
    }

    uint64_t top() const { return fTop; }

    bool lookup(uint64_t dict, const char *key, uint64_t &value) const
    {
        uint64_t count = 0;
        size_t body = 0, found = 0;
        if (!typed(dict, 0xd, 2u * fRefSize, count, body))
            return false;
        const size_t keyLen = strlen(key);
        for (uint64_t i = 0; i < count; ++i) {
            uint8_t type = 0;
            uint64_t chars = 0;
            size_t at = 0;
            if (!object(refAt(body + i * fRefSize), type, chars, at) || (type != 0x5 && type != 0x6) ||
                !fits(at, chars, type == 0x5 ? 1 : 2))
                return false;
            if (type == 0x5 && chars == keyLen && memcmp(fBytes + at, key, keyLen) == 0) {
                value = refAt(body + (count + i) * fRefSize);
                ++found;
            }
        }
        return found == 1;
    }

    bool only(uint64_t array, uint64_t &element) const
    {
        uint64_t count = 0;
        size_t body = 0;
        if (!typed(array, 0xa, fRefSize, count, body) || count != 1)
            return false;
        element = refAt(body);
        return true;
    }

    bool data(uint64_t ref, const uint8_t *&bytes, size_t &len) const
    {
        uint64_t count = 0;
        size_t body = 0;
        if (!typed(ref, 0x4, 1, count, body))
            return false;
        bytes = fBytes + body;
        len = static_cast<size_t>(count);
        return true;
    }

    bool ascii(uint64_t ref, const uint8_t *&chars, size_t &len) const
    {
        uint64_t count = 0;
        size_t body = 0;
        if (!typed(ref, 0x5, 1, count, body))
            return false;
        chars = fBytes + body;
        len = static_cast<size_t>(count);
        return true;
    }

    bool integer(uint64_t ref, int64_t &value) const
    {
        uint64_t width = 0;
        size_t body = 0;
        if (!typed(ref, 0x1, 1, width, body))
            return false;
        value = static_cast<int64_t>(bigEndian(fBytes + body, static_cast<size_t>(width)));
        return true;
    }
};

bool recordUid(const PropertyList &record, uint32_t &uid)
{
    uint64_t array = 0, element = 0;
    const uint8_t *chars = nullptr;
    size_t len = 0;
    if (!record.lookup(record.top(), "uid", array) || !record.only(array, element) ||
        !record.ascii(element, chars, len) || !len || len > 10)
        return false;
    uint64_t value = 0;
    for (size_t i = 0; i < len; ++i) {
        if (chars[i] < '0' || chars[i] > '9')
            return false;
        value = value * 10 + (chars[i] - '0');
    }
    if (value > 0x7fffffff)
        return false;
    uid = static_cast<uint32_t>(value);
    return true;
}

bool recordShadowHash(const PropertyList &record, ShadowHash &hash)
{
    uint64_t array = 0, element = 0, entry = 0, field = 0;
    const uint8_t *bytes = nullptr;
    size_t len = 0;
    PropertyList shadow;
    if (!record.lookup(record.top(), "ShadowHashData", array) || !record.only(array, element) ||
        !record.data(element, bytes, len) || len > kMaxShadowBytes || !shadow.open(bytes, len) ||
        !shadow.lookup(shadow.top(), "SALTED-SHA512-PBKDF2", entry))
        return false;
    if (!shadow.lookup(entry, "entropy", field) || !shadow.data(field, bytes, len) || len != kShadowEntropyBytes)
        return false;
    memcpy(hash.entropy, bytes, kShadowEntropyBytes);
    if (!shadow.lookup(entry, "salt", field) || !shadow.data(field, bytes, len) || len != kShadowSaltBytes)
        return false;
    memcpy(hash.salt, bytes, kShadowSaltBytes);
    return shadow.lookup(entry, "iterations", field) && shadow.integer(field, hash.iterations) &&
           hash.iterations >= kMinPbkdf2Iterations && hash.iterations <= kMaxPbkdf2Iterations;
}

#ifndef MUYU_KEYSTORE_HOST_TEST
bool rootFileSize(vnode_t vp, uint32_t denied, uint64_t &size, vfs_context_t ctx)
{
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_data_size);
    if (vnode_getattr(vp, &va, ctx) || !VATTR_IS_SUPPORTED(&va, va_uid) || !VATTR_IS_SUPPORTED(&va, va_mode) ||
        !VATTR_IS_SUPPORTED(&va, va_data_size) || !vnode_isreg(vp) || va.va_uid != 0 || (va.va_mode & denied))
        return false;
    size = va.va_data_size;
    return true;
}

bool transferFile(enum uio_rw direction, vnode_t vp, uint8_t *bytes, size_t len, vfs_context_t ctx)
{
    int resid = 0;
    return !vn_rdwr(direction, vp, reinterpret_cast<caddr_t>(bytes), static_cast<int>(len), 0, UIO_SYSSPACE, IO_NOAUTH,
                    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx)) && !resid;
}

uint8_t *readRootFile(const char *path, size_t cap, size_t &len)
{
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    if (vnode_open(path, FREAD, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx))
        return nullptr;
    uint64_t size = 0;
    uint8_t *buffer = nullptr;
    if (rootFileSize(vp, 022, size, ctx) && size > 0 && size <= cap) {
        len = static_cast<size_t>(size);
        buffer = static_cast<uint8_t *>(ksAllocData(len));
        if (buffer && !transferFile(UIO_READ, vp, buffer, len, ctx)) {
            wipe(buffer, len);
            ksFreeData(buffer, len);
            buffer = nullptr;
        }
    }
    vnode_close(vp, FREAD, ctx);
    return buffer;
}
#endif

// Underscore-named service accounts are skipped; a uid on two records fails.
__attribute__((noinline)) bool readShadowHash(uint32_t uid, ShadowHash &hash)
{
#ifdef MUYU_KEYSTORE_HOST_TEST
    if (!gHostAks.usersDir)
        return false;
    DIR *dir = opendir(gHostAks.usersDir);
    if (!dir)
        return false;
    bool ok = true;
    unsigned matches = 0;
    for (struct dirent *entry = readdir(dir); ok && entry; entry = readdir(dir)) {
        const size_t nameLen = strlen(entry->d_name);
        if (nameLen <= 6 || entry->d_name[0] == '_' || entry->d_name[0] == '.' ||
            memcmp(entry->d_name + nameLen - 6, ".plist", 6) != 0)
            continue;
        std::string fullPath = std::string(gHostAks.usersDir) + "/" + entry->d_name;
        int fd = open(fullPath.c_str(), O_RDONLY | O_NOFOLLOW);
        if (fd < 0)
            continue;
        struct stat st{};
        uint8_t *bytes = nullptr;
        size_t len = 0;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
            static_cast<size_t>(st.st_size) <= kMaxRecordBytes) {
            len = static_cast<size_t>(st.st_size);
            bytes = static_cast<uint8_t *>(ksAllocData(len));
            if (bytes) {
                size_t got = 0;
                while (got < len) {
                    ssize_t r = read(fd, bytes + got, len - got);
                    if (r <= 0)
                        break;
                    got += static_cast<size_t>(r);
                }
                if (got != len) {
                    wipe(bytes, len);
                    ksFreeData(bytes, len);
                    bytes = nullptr;
                }
            }
        }
        close(fd);
        PropertyList record;
        uint32_t recordUidValue = 0;
        if (bytes && record.open(bytes, len) && recordUid(record, recordUidValue) && recordUidValue == uid) {
            ++matches;
            ok = recordShadowHash(record, hash);
        }
        if (bytes) {
            wipe(bytes, len);
            ksFreeData(bytes, len);
        }
    }
    closedir(dir);
    return ok && matches == 1;
#else
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t dir = NULLVP;
    if (vnode_open(kUsersDirectory, FREAD, 0, VNODE_LOOKUP_NOFOLLOW, &dir, ctx))
        return false;
    char *entries = static_cast<char *>(ksAllocData(kDirectoryChunk));
    bool ok = entries && vnode_isdir(dir);
    unsigned matches = 0;
    off_t offset = 0;
    for (int eof = 0; ok && !eof;) {
        uio_t uio = uio_create(1, offset, UIO_SYSSPACE, UIO_READ);
        int count = 0;
        ok = uio && !uio_addiov(uio, CAST_USER_ADDR_T(entries), kDirectoryChunk) &&
             !VNOP_READDIR(dir, uio, 0, &eof, &count, ctx);
        const size_t got = ok ? kDirectoryChunk - static_cast<size_t>(uio_resid(uio)) : 0;
        ok = ok && (got || eof) && (eof || uio_offset(uio) != offset);
        offset = uio ? uio_offset(uio) : offset;
        if (uio)
            uio_free(uio);
        constexpr size_t kNameAt = offsetof(struct dirent, d_name);
        for (size_t at = 0; ok && at < got;) {
            const auto *entry = reinterpret_cast<const struct dirent *>(entries + at);
            ok = got - at > kNameAt && entry->d_reclen > kNameAt && entry->d_reclen <= got - at;
            if (!ok)
                break;
            const size_t reclen = entry->d_reclen, nameLen = strnlen(entry->d_name, reclen - kNameAt);
            ok = nameLen < reclen - kNameAt && nameLen <= 255;
            if (ok && nameLen > 6 && entry->d_name[0] != '_' && entry->d_name[0] != '.' &&
                memcmp(entry->d_name + nameLen - 6, ".plist", 6) == 0) {
                char path[sizeof(kUsersDirectory) + 1 + 256];
                memcpy(path, kUsersDirectory, sizeof(kUsersDirectory) - 1);
                path[sizeof(kUsersDirectory) - 1] = '/';
                memcpy(path + sizeof(kUsersDirectory), entry->d_name, nameLen + 1);
                size_t len = 0;
                uint8_t *bytes = readRootFile(path, kMaxRecordBytes, len);
                PropertyList record;
                uint32_t recordUidValue = 0;
                if (bytes && record.open(bytes, len) && recordUid(record, recordUidValue) && recordUidValue == uid) {
                    ++matches;
                    ok = recordShadowHash(record, hash);
                }
                if (bytes) {
                    wipe(bytes, len);
                    ksFreeData(bytes, len);
                }
            }
            at += reclen;
        }
    }
    if (entries)
        ksFreeData(entries, kDirectoryChunk);
    vnode_close(dir, FREAD, ctx);
    return ok && matches == 1;
#endif
}

void hmacBlock(const SHA512_CTX &inner, const SHA512_CTX &outer, uint8_t block[SHA512_DIGEST_LENGTH])
{
    SHA512_CTX ctx = inner;
    SHA512_Update(&ctx, block, SHA512_DIGEST_LENGTH);
    SHA512_Final(block, &ctx);
    ctx = outer;
    SHA512_Update(&ctx, block, SHA512_DIGEST_LENGTH);
    SHA512_Final(block, &ctx);
    wipe(&ctx, sizeof(ctx));
}

// PBKDF2-HMAC-SHA512 (RFC 8018 5.2). Isolated with noinline to keep caller stack frames well under 2 KiB.
__attribute__((noinline)) void pbkdf2Sha512(const uint8_t *password, size_t len, const uint8_t *salt, size_t saltLen,
                                            int64_t iterations, uint8_t *out, size_t outLen)
{
    uint8_t key[SHA512_BLOCK_LENGTH] = {}, pad[SHA512_BLOCK_LENGTH], u[SHA512_DIGEST_LENGTH];
    uint8_t t[SHA512_DIGEST_LENGTH];
    SHA512_CTX inner, outer, ctx;
    if (len > SHA512_BLOCK_LENGTH) {
        SHA512_Init(&ctx);
        SHA512_Update(&ctx, password, len);
        SHA512_Final(key, &ctx);
    } else if (len) {
        memcpy(key, password, len);
    }
    for (size_t i = 0; i < sizeof(pad); ++i)
        pad[i] = static_cast<uint8_t>(key[i] ^ 0x36);
    SHA512_Init(&inner);
    SHA512_Update(&inner, pad, sizeof(pad));
    for (size_t i = 0; i < sizeof(pad); ++i)
        pad[i] = static_cast<uint8_t>(key[i] ^ 0x5c);
    SHA512_Init(&outer);
    SHA512_Update(&outer, pad, sizeof(pad));
    uint32_t block = 1;
    for (size_t off = 0; off < outLen; off += SHA512_DIGEST_LENGTH, ++block) {
        const uint8_t index[4] = {
            static_cast<uint8_t>(block >> 24), static_cast<uint8_t>(block >> 16),
            static_cast<uint8_t>(block >> 8), static_cast<uint8_t>(block),
        };
        ctx = inner;
        if (saltLen)
            SHA512_Update(&ctx, salt, saltLen);
        SHA512_Update(&ctx, index, sizeof(index));
        SHA512_Final(u, &ctx);
        ctx = outer;
        SHA512_Update(&ctx, u, sizeof(u));
        SHA512_Final(u, &ctx);
        memcpy(t, u, sizeof(t));
        for (int64_t round = 1; round < iterations; ++round) {
            hmacBlock(inner, outer, u);
            for (size_t i = 0; i < sizeof(t); ++i)
                t[i] ^= u[i];
        }
        const size_t take = outLen - off < SHA512_DIGEST_LENGTH ? outLen - off : SHA512_DIGEST_LENGTH;
        memcpy(out + off, t, take);
    }
    wipe(key, sizeof(key));
    wipe(pad, sizeof(pad));
    wipe(u, sizeof(u));
    wipe(t, sizeof(t));
    wipe(&inner, sizeof(inner));
    wipe(&outer, sizeof(outer));
    wipe(&ctx, sizeof(ctx));
}

bool passwordMatches(const uint8_t *password, size_t len, const ShadowHash &hash)
{
    uint8_t derived[kShadowEntropyBytes];
    pbkdf2Sha512(password, len, hash.salt, kShadowSaltBytes, hash.iterations, derived, sizeof(derived));
    const bool ok = unixnu::aks_crypto::ctEqual(derived, hash.entropy, sizeof(derived));
    wipe(derived, sizeof(derived));
    return ok;
}

struct ByteSpan {
    const uint8_t *data;
    size_t len;
};

void hmacSha256Spans(const uint8_t *key, size_t keyLen, const ByteSpan *chunks, size_t count,
                     uint8_t out[kSha256Bytes])
{
    constexpr size_t kBlockBytes = 64;
    uint8_t k[kBlockBytes] = {}, pad[kBlockBytes], inner[kSha256Bytes];
    if (keyLen > sizeof(k)) {
        Sha256 ctx;
        ctx.update(key, keyLen);
        ctx.final(k);
    } else if (keyLen) {
        memcpy(k, key, keyLen);
    }
    for (size_t i = 0; i < sizeof(pad); ++i)
        pad[i] = static_cast<uint8_t>(k[i] ^ 0x36);
    {
        Sha256 ctx;
        ctx.update(pad, sizeof(pad));
        for (size_t i = 0; i < count; ++i) {
            if (chunks[i].len)
                ctx.update(chunks[i].data, chunks[i].len);
        }
        ctx.final(inner);
    }
    for (size_t i = 0; i < sizeof(pad); ++i)
        pad[i] = static_cast<uint8_t>(k[i] ^ 0x5c);
    {
        Sha256 ctx;
        ctx.update(pad, sizeof(pad));
        ctx.update(inner, sizeof(inner));
        ctx.final(out);
    }
    wipe(k, sizeof(k));
    wipe(pad, sizeof(pad));
    wipe(inner, sizeof(inner));
}

// NVRAM-backed screen-lock grace period store (IODTNVRAM requires kernel task context -> thread_call).
constexpr char kGracePeriodVariable[] = "sm8750-keystore-grace-period";
constexpr size_t kMaxGracePeriodDigits = 10;  // kMaxGracePeriod in decimal

class GracePeriodStore {
    IOLock *fLock = nullptr;
    thread_call_t fCall = nullptr;
    bool fBusy = false, fDone = false, fWrite = false, fOk = false;
    int64_t fValue = 0;

    static bool parse(const OSData *data, int64_t &value)
    {
        const size_t n = data ? data->getLength() : 0;
        const uint8_t *text = n ? static_cast<const uint8_t *>(data->getBytesNoCopy()) : nullptr;
        value = 0;
        if (!text || n > kMaxGracePeriodDigits)
            return false;
        int64_t parsed = 0;
        for (size_t i = 0; i < n; ++i) {
            if (text[i] < '0' || text[i] > '9')
                return false;
            parsed = parsed * 10 + (text[i] - '0');
        }
        if (parsed > kMaxGracePeriod)
            return false;
        value = parsed;
        return true;
    }

    static void run(thread_call_param_t owner, thread_call_param_t)
    {
        auto *self = static_cast<GracePeriodStore *>(owner);
        IOLockLock(self->fLock);
        const bool write = self->fWrite;
        int64_t value = self->fValue;
        IOLockUnlock(self->fLock);
        bool ok = false;
        IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);
        if (options && write) {
            char text[kMaxGracePeriodDigits];
            size_t n = 0;
            for (int64_t v = value; n == 0 || v; v /= 10)
                text[n++] = static_cast<char>('0' + v % 10);
            for (size_t i = 0; i < n / 2; ++i) {
                const char c = text[i];
                text[i] = text[n - 1 - i];
                text[n - 1 - i] = c;
            }
            OSData *data = OSData::withBytes(text, static_cast<unsigned>(n));
            ok = data && options->setProperty(kGracePeriodVariable, data);
            if (data)
                data->release();
        } else if (options) {
            OSObject *object = options->copyProperty(kGracePeriodVariable);
            ok = parse(OSDynamicCast(OSData, object), value);
            if (object)
                object->release();
        }
        if (options)
            options->release();
        IOLockLock(self->fLock);
        self->fValue = value;
        self->fOk = ok;
        self->fDone = true;
        IOLockWakeup(self->fLock, &self->fDone, false);
        IOLockUnlock(self->fLock);
    }

    bool access(bool write, int64_t &value)
    {
        if (!fLock || !fCall)
            return false;
        IOLockLock(fLock);
        while (fBusy)
            IOLockSleep(fLock, &fBusy, THREAD_UNINT);
        fBusy = true;
        fDone = false;
        fWrite = write;
        fValue = value;
        IOLockUnlock(fLock);
        thread_call_enter(fCall);
        IOLockLock(fLock);
        while (!fDone)
            IOLockSleep(fLock, &fDone, THREAD_UNINT);
        value = fValue;
        const bool ok = fOk;
        fBusy = false;
        IOLockWakeup(fLock, &fBusy, false);
        IOLockUnlock(fLock);
        return ok;
    }

public:
    bool init()
    {
        if (fLock && fCall)
            return true;
        fLock = IOLockAlloc();
        fCall = fLock ? thread_call_allocate(run, this) : nullptr;
        if (!fCall) {
            if (fLock) {
                IOLockFree(fLock);
                fLock = nullptr;
            }
            return false;
        }
        return true;
    }

    void destroy()
    {
        if (fCall) {
            thread_call_cancel_wait(fCall);
            thread_call_free(fCall);
            fCall = nullptr;
        }
        if (fLock) {
            IOLockFree(fLock);
            fLock = nullptr;
        }
    }

    int64_t read()
    {
        int64_t value = 0;
        access(false, value);
        return value;
    }

    bool write(int64_t value) { return access(true, value); }
};

struct DerEntry {
    const char *key;
    int64_t value = 0;
    const uint8_t *bytes = nullptr;
    size_t len = 0;
};

template <size_t N>
size_t encodeDerDict(const DerEntry (&entries)[N], uint8_t *out, size_t capacity)
{
    size_t total = 0;
    for (const DerEntry &e : entries) {
        uint8_t c[9];
        const size_t kl = strlen(e.key);
        const size_t vl = e.bytes ? e.len : derIntegerContent(e.value, c);
        const size_t body = (1 + DerWriter::lenWidth(kl) + kl) + (1 + DerWriter::lenWidth(vl) + vl);
        total += 1 + DerWriter::lenWidth(body) + body;
    }
    DerWriter w{out, capacity};
    w.put(0x31);
    w.len(total);
    for (const DerEntry &e : entries) {
        uint8_t c[9];
        const size_t kl = strlen(e.key);
        const size_t vl = e.bytes ? e.len : derIntegerContent(e.value, c);
        const size_t body = (1 + DerWriter::lenWidth(kl) + kl) + (1 + DerWriter::lenWidth(vl) + vl);
        w.put(0x30);
        w.len(body);
        w.put(0x0c);
        w.len(kl);
        w.putBytes(reinterpret_cast<const uint8_t *>(e.key), kl);
        w.put(e.bytes ? 0x04 : 0x02);
        w.len(vl);
        w.putBytes(e.bytes ? e.bytes : c, vl);
    }
    return w.ok ? w.n : 0;
}

bool derHeader(const uint8_t *p, size_t end, size_t &at, uint8_t &tag, size_t &len)
{
    if (end - at < 2)
        return false;
    tag = p[at++];
    const uint8_t first = p[at++];
    if (first < 0x80) {
        len = first;
    } else if (first == 0x81 && end - at >= 1) {
        len = p[at++];
        if (len < 0x80)
            return false;
    } else if (first == 0x82 && end - at >= 2) {
        len = (static_cast<size_t>(p[at]) << 8) | p[at + 1];
        at += 2;
        if (len < 0x100)
            return false;
    } else {
        return false;
    }
    return len <= end - at;
}

bool derKeyIs(const uint8_t *key, size_t len, const char *name)
{
    return len == strlen(name) && memcmp(key, name, len) == 0;
}

struct ConfigChange {
    bool hasGracePeriod = false, hasCredential = false, hasOther = false;
    int64_t gracePeriod = 0;
    const uint8_t *passcode = nullptr;
    size_t passcodeLen = 0;
};

bool parseConfigChange(const uint8_t *p, size_t n, ConfigChange &change)
{
    size_t at = 0, len = 0;
    uint8_t tag = 0;
    if (!p || !derHeader(p, n, at, tag, len) || tag != 0x31 || at + len != n)
        return false;
    while (at < n) {
        if (!derHeader(p, n, at, tag, len) || tag != 0x30)
            return false;
        const size_t end = at + len;
        size_t keyLen = 0, valueLen = 0;
        uint8_t valueTag = 0;
        if (!derHeader(p, end, at, tag, keyLen) || tag != 0x0c)
            return false;
        const uint8_t *key = p + at;
        at += keyLen;
        if (!derHeader(p, end, at, valueTag, valueLen) || at + valueLen != end)
            return false;
        const uint8_t *value = p + at;
        at = end;
        if (derKeyIs(key, keyLen, "gp")) {
            if (valueTag != 0x02 || valueLen == 0 || valueLen > 8)
                return false;
            uint64_t v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(value[0])));
            for (size_t i = 1; i < valueLen; ++i)
                v = (v << 8) | value[i];
            change.gracePeriod = static_cast<int64_t>(v);
            change.hasGracePeriod = true;
        } else if (derKeyIs(key, keyLen, "p") || derKeyIs(key, keyLen, "acmh")) {
            if (valueTag == 0x04 && valueLen != 0)
                change.hasCredential = true;
            if (derKeyIs(key, keyLen, "p") && valueTag == 0x04 && valueLen != 0) {
                if (change.passcode)
                    return false;
                change.passcode = value;
                change.passcodeLen = valueLen;
            }
        } else {
            change.hasOther = true;
        }
    }
    return true;
}

// Software FileVault / SecureToken verifier (EFV1, KEK) and volume access token (EFT1, VEK) blobs, 128 bytes fixed.
constexpr uint32_t kFvTypeAccessToken = 1, kFvTypeVerifier = 2;
constexpr uint32_t kFvFlagUnbound = 1u << 27;
constexpr uint32_t kFvStateOwner = 1u << 12;
constexpr uint32_t kFvVerifyOptConsoleDomain = 1u << 1;
constexpr uint32_t kFvBlobVersion = 1;
constexpr size_t kFvUuidBytes = 16, kFvSaltBytes = 16, kFvSrBytes = 8, kFvKeyBytes = 32, kFvMacBytes = 16;
constexpr size_t kFvIdOff = 16, kFvKidOff = 32, kFvSaltOff = 48, kFvWrappedOff = 64;
constexpr size_t kFvInnerTagOff = 96, kFvDevTagOff = 112, kFvBlobBytes = 128;
constexpr size_t kFvParamsBytes = 24;
constexpr size_t kMaxFvDerBytes = 4096;
constexpr int64_t kFvPbkdf2IterationsDefault = 100000;

// Legacy 68-byte FileVault verifier ('UXFV') and access token ('UXAT') blobs created on
// pre-EFV1 persistent disks: magic(4) || random(32) || HMAC-SHA256(devKey, blob[0..35])(32).
constexpr size_t kLegacyFvBlobBytes = 68;
constexpr size_t kLegacyFvIdOff = 4;
constexpr size_t kLegacyFvKidOff = 20;
constexpr size_t kLegacyFvSrOff = 28;
constexpr size_t kLegacyFvMacOff = 36;
constexpr size_t kLegacyFvMacBytes = 32;

constexpr size_t kAcmHandleBytes = 16;
constexpr uint32_t kAcmMagicDrcs = 0x53435244u;  // "DRCS" LE
constexpr uint8_t kAcmCmdAddCredential = 5;
constexpr uint8_t kAcmProtoVersion = 2;
constexpr uint32_t kAcmCredTypePassphrase = 1;
constexpr uint32_t kAcmCredTypeFileVault = 10;
constexpr uint32_t kAcmCredVersion = 1;
constexpr uint32_t kAcmCredDefaultTag = 0xffffffffu;
constexpr uint32_t kAcmPasscodeDataBytes = 28;
constexpr uint32_t kAcmPasscodeFlagValidated = 1u << 1;
constexpr size_t kAcmPasscodeUuidOff = 12;
constexpr uint32_t kAcmFvDataBytes = 52;
constexpr size_t kAcmFvUserUuidOff = 4, kAcmFvTokenUuidOff = 20, kAcmFvKekGroupUuidOff = 36;
constexpr uint32_t kAcmFvFlags = (1u << 4) | (1u << 3);  // BootPolicy (0x10) + SecureToken (0x08)
constexpr uint32_t kAcmScopeContext = 1;
constexpr int32_t kAcmPrivilegedKernelPid = -2;

int64_t fvPbkdf2Iterations()
{
#ifdef MUYU_KEYSTORE_HOST_TEST
    return gHostAks.fvPbkdf2Iterations > 0 ? gHostAks.fvPbkdf2Iterations : kFvPbkdf2IterationsDefault;
#else
    return kFvPbkdf2IterationsDefault;
#endif
}

struct __attribute__((packed)) AcmCommandContextV3 {
    int32_t callerPid;
    uint64_t task;
    uint8_t cmdId;
    uint8_t reserved[19];
};
static_assert(sizeof(AcmCommandContextV3) == 32, "AcmCommandContextV3 size");

constexpr size_t kAcmCredFrameBytes = 60;
uint8_t *acmCredentialFrame(uint8_t *cmd, const uint8_t handle[kAcmHandleBytes], uint32_t type, uint32_t dataBytes)
{
    putLe32(cmd, kAcmMagicDrcs);
    cmd[4] = kAcmCmdAddCredential;
    cmd[7] = kAcmProtoVersion;
    memcpy(cmd + 8, handle, kAcmHandleBytes);
    putLe32(cmd + 24, type);
    putLe32(cmd + 28, kAcmCredVersion);
    putLe32(cmd + 36, kAcmCredDefaultTag);
    putLe32(cmd + 52, dataBytes);
    putLe32(cmd + 56 + dataBytes, kAcmScopeContext);
    return cmd + 56;
}

IOReturn acmSendAddCredential(IOService *acm, uint8_t *cmd, size_t cmdLen)
{
    IOMemoryDescriptor *inDesc = IOMemoryDescriptor::withAddress(cmd, cmdLen, kIODirectionOut);
    if (!inDesc)
        return kIOReturnNoMemory;
    if (inDesc->prepare() != kIOReturnSuccess) {
        inDesc->release();
        return kAksError;
    }
    uint32_t outLen = 0;
    AcmCommandContextV3 ctx{};
    ctx.callerPid = kAcmPrivilegedKernelPid;
    ctx.task = 0;
    ctx.cmdId = kAcmCmdAddCredential;
    // Never wait for a platform function that may not exist on 26C5035r / MinimalAppleACM.
    const IOReturn rc = acm->callPlatformFunction("performCommandV3", false, inDesc, nullptr, &outLen, &ctx);
    inDesc->complete();
    inDesc->release();
    if (rc == kIOReturnSuccess || rc == kIOReturnUnsupported)
        return rc;
    return kAksError;
}

__attribute__((noinline)) IOReturn acmAddVerifiedCredentials(const uint8_t handle[kAcmHandleBytes],
                                                             const uint8_t userUuid[kFvUuidBytes],
                                                             const uint8_t tokenUuid[kFvUuidBytes],
                                                             const uint8_t *volumeUuid, size_t volumeUuidLen)
{
    OSDictionary *matching = IOService::serviceMatching("AppleCredentialManager");
    if (!matching)
        return kIOReturnNoMemory;
    OSIterator *it = IOService::getMatchingServices(matching);
    matching->release();
    if (!it)
        return kAksError;
    IOService *acm = OSDynamicCast(IOService, it->getNextObject());
    if (acm)
        acm->retain();
    it->release();
    if (!acm)
        return kAksError;

    uint8_t cmd[kAcmCredFrameBytes + kAcmFvDataBytes]{};
    uint8_t *data = acmCredentialFrame(cmd, handle, kAcmCredTypePassphrase, kAcmPasscodeDataBytes);
    putLe32(data, kAcmPasscodeFlagValidated);
    memcpy(data + kAcmPasscodeUuidOff, userUuid, kFvUuidBytes);
    IOReturn rc = acmSendAddCredential(acm, cmd, kAcmCredFrameBytes + kAcmPasscodeDataBytes);

    if (rc == kIOReturnSuccess) {
        wipe(cmd, sizeof(cmd));
        data = acmCredentialFrame(cmd, handle, kAcmCredTypeFileVault, kAcmFvDataBytes);
        putLe32(data, kAcmFvFlags);
        memcpy(data + kAcmFvUserUuidOff, userUuid, kFvUuidBytes);
        memcpy(data + kAcmFvTokenUuidOff, tokenUuid, kFvUuidBytes);
        if (volumeUuid && volumeUuidLen)
            memcpy(data + kAcmFvKekGroupUuidOff, volumeUuid, volumeUuidLen < kFvUuidBytes ? volumeUuidLen : kFvUuidBytes);
        rc = acmSendAddCredential(acm, cmd, kAcmCredFrameBytes + kAcmFvDataBytes);
    }

    if (rc == kIOReturnUnsupported) {
#ifndef MUYU_KEYSTORE_HOST_TEST
        static volatile uint32_t sLoggedUnsupported = 0;
        if (__atomic_exchange_n(&sLoggedUnsupported, 1u, __ATOMIC_RELAXED) == 0u)
            IOLog("AppleKeyStore: ACM performCommandV3 unsupported; continuing after verified FileVault check\n");
#endif
        rc = kIOReturnSuccess;
    }

    acm->release();
    wipe(cmd, sizeof(cmd));
    return rc;
}

struct DerSlice {
    const uint8_t *data = nullptr;
    size_t len = 0;
};

bool parseDerOctetSeq(const uint8_t *p, size_t n, DerSlice *items, size_t count)
{
    size_t at = 0, seqLen = 0;
    uint8_t tag = 0;
    if (!p || !derHeader(p, n, at, tag, seqLen) || tag != 0x30 || at + seqLen != n)
        return false;
    for (size_t i = 0; i < count; ++i) {
        size_t len = 0;
        if (!derHeader(p, n, at, tag, len) || tag != 0x04)
            return false;
        items[i] = DerSlice{p + at, len};
        at += len;
    }
    return at == n;
}

bool validFvParams(const DerSlice &params)
{
    return params.len <= kFvParamsBytes;
}

size_t encodeDerOctetSeq1(const uint8_t *item, size_t itemLen, uint8_t *out, size_t cap)
{
    const size_t inner = 1 + DerWriter::lenWidth(itemLen) + itemLen;
    DerWriter w{out, cap};
    w.put(0x30);
    w.len(inner);
    w.put(0x04);
    w.len(itemLen);
    w.putBytes(item, itemLen);
    return w.ok ? w.n : 0;
}

void fvXorKey(const uint8_t key[kSha256Bytes], const uint8_t salt[kFvSaltBytes],
              const uint8_t in[kFvKeyBytes], uint8_t out[kFvKeyBytes])
{
    static const uint8_t kDomain[] = "FV-XOR";
    const ByteSpan chunks[] = {{kDomain, sizeof(kDomain) - 1}, {salt, kFvSaltBytes}};
    uint8_t mask[kSha256Bytes];
    hmacSha256Spans(key, kSha256Bytes, chunks, 2, mask);
    for (size_t i = 0; i < kFvKeyBytes; ++i)
        out[i] = static_cast<uint8_t>(in[i] ^ mask[i]);
    wipe(mask, sizeof(mask));
}

void fvDeviceMac(const uint8_t devKey[kSha256Bytes], const uint8_t blob[kFvDevTagOff],
                 uint8_t tagOut[kFvMacBytes])
{
    static const uint8_t kDomain[] = "FV-DMAC";
    const ByteSpan chunks[] = {{kDomain, sizeof(kDomain) - 1}, {blob, kFvDevTagOff}};
    uint8_t digest[kSha256Bytes];
    hmacSha256Spans(devKey, kSha256Bytes, chunks, 2, digest);
    memcpy(tagOut, digest, kFvMacBytes);
    wipe(digest, sizeof(digest));
}

void fvDerivePasswordKey(const uint8_t devKey[kSha256Bytes], const uint8_t uuid[kFvUuidBytes],
                         const uint8_t salt[kFvSaltBytes], const uint8_t *passcode, size_t pwLen,
                         uint8_t outKey[kSha256Bytes])
{
    static const uint8_t kDomain[] = "FV-SALT";
    const ByteSpan chunks[] = {{kDomain, sizeof(kDomain) - 1}, {uuid, kFvUuidBytes}, {salt, kFvSaltBytes}};
    uint8_t salted[kSha256Bytes];
    hmacSha256Spans(devKey, kSha256Bytes, chunks, 3, salted);
    pbkdf2Sha512(passcode, pwLen, salted, sizeof(salted), fvPbkdf2Iterations(), outKey, kSha256Bytes);
    wipe(salted, sizeof(salted));
}

void fvDeriveTokenKey(const uint8_t devKey[kSha256Bytes], const uint8_t *kek,
                      const uint8_t uuid[kFvUuidBytes], const uint8_t kid[kFvUuidBytes],
                      uint8_t outKey[kSha256Bytes])
{
    if (kek) {
        static const uint8_t kDomain[] = "FV-BIND";
        const ByteSpan chunks[] = {{kDomain, sizeof(kDomain) - 1}, {kek, kFvKeyBytes},
                                   {uuid, kFvUuidBytes}, {kid, kFvUuidBytes}};
        hmacSha256Spans(devKey, kSha256Bytes, chunks, 4, outKey);
    } else {
        static const uint8_t kDomain[] = "FV-UNBD";
        const ByteSpan chunks[] = {{kDomain, sizeof(kDomain) - 1}, {uuid, kFvUuidBytes}, {kid, kFvUuidBytes}};
        hmacSha256Spans(devKey, kSha256Bytes, chunks, 3, outKey);
    }
}

void fvInnerMac(const uint8_t key[kSha256Bytes], const char *domain, const uint8_t blob[kFvInnerTagOff],
                uint8_t tagOut[kFvMacBytes])
{
    const ByteSpan chunks[] = {{reinterpret_cast<const uint8_t *>(domain), strlen(domain)}, {blob, kFvInnerTagOff}};
    uint8_t digest[kSha256Bytes];
    hmacSha256Spans(key, kSha256Bytes, chunks, 2, digest);
    memcpy(tagOut, digest, kFvMacBytes);
    wipe(digest, sizeof(digest));
}

bool fvValidateLegacyBlob(const uint8_t devKey[kSha256Bytes], const uint8_t *blob, size_t len,
                          uint32_t expectedType, uint32_t *typeOut = nullptr)
{
    if (!blob || len != kLegacyFvBlobBytes)
        return false;
    uint32_t type = 0;
    if (memcmp(blob, "UXFV", 4) == 0)
        type = kFvTypeVerifier;
    else if (memcmp(blob, "UXAT", 4) == 0)
        type = kFvTypeAccessToken;
    else
        return false;
    if (expectedType && type != expectedType)
        return false;
    uint8_t expected[kLegacyFvMacBytes];
    unixnu::aks_crypto::hmacSha256(devKey, kSha256Bytes, blob, kLegacyFvMacOff, expected);
    const bool ok = unixnu::aks_crypto::ctEqual(expected, blob + kLegacyFvMacOff, kLegacyFvMacBytes);
    wipe(expected, sizeof(expected));
    if (ok && typeOut)
        *typeOut = type;
    return ok;
}

void fvLegacyDeriveKey(const uint8_t devKey[kSha256Bytes], const char *domain,
                       const uint8_t blob[kLegacyFvBlobBytes], uint8_t outKey[kFvKeyBytes])
{
    const ByteSpan chunks[] = {{reinterpret_cast<const uint8_t *>(domain), strlen(domain)},
                               {blob, kLegacyFvBlobBytes}};
    hmacSha256Spans(devKey, kSha256Bytes, chunks, 2, outKey);
}

const uint8_t *fvBlobId(const uint8_t *blob, size_t len)
{
    return (len == kLegacyFvBlobBytes) ? (blob + kLegacyFvIdOff) : (blob + kFvIdOff);
}

const uint8_t *fvBlobKid(const uint8_t *blob, size_t len)
{
    return (len == kLegacyFvBlobBytes) ? (blob + kLegacyFvKidOff) : (blob + kFvKidOff);
}

bool fvValidateBlob(const uint8_t devKey[kSha256Bytes], const uint8_t *blob, size_t len, uint32_t expectedType)
{
    if (!blob)
        return false;
    if (len == kLegacyFvBlobBytes)
        return fvValidateLegacyBlob(devKey, blob, len, expectedType);
    if (len != kFvBlobBytes)
        return false;
    const uint32_t type = getLe32(blob + 4);
    const uint32_t flags = getLe32(blob + 8);
    const uint32_t version = getLe32(blob + 12);
    if (version != kFvBlobVersion || (expectedType && type != expectedType))
        return false;
    if (type == kFvTypeVerifier) {
        if (memcmp(blob, "EFV1", 4) != 0 || flags != 0)
            return false;
    } else if (type == kFvTypeAccessToken) {
        if (memcmp(blob, "EFT1", 4) != 0 || (flags != 0 && flags != kFvFlagUnbound))
            return false;
    } else {
        return false;
    }
    uint8_t expected[kFvMacBytes];
    fvDeviceMac(devKey, blob, expected);
    const bool ok = unixnu::aks_crypto::ctEqual(expected, blob + kFvDevTagOff, kFvMacBytes);
    wipe(expected, sizeof(expected));
    return ok;
}

bool fvEncodeVerifier(const uint8_t devKey[kSha256Bytes], const uint8_t uuid[kFvUuidBytes],
                      const uint8_t kid[kFvUuidBytes], const uint8_t *passcode, size_t pwLen,
                      const uint8_t kek[kFvKeyBytes], uint8_t out[kFvBlobBytes])
{
    memcpy(out, "EFV1", 4);
    putLe32(out + 4, kFvTypeVerifier);
    putLe32(out + 8, 0);
    putLe32(out + 12, kFvBlobVersion);
    memcpy(out + kFvIdOff, uuid, kFvUuidBytes);
    memcpy(out + kFvKidOff, kid, kFvUuidBytes);
    if (!aksRandomBytes(out + kFvSaltOff, kFvSaltBytes))
        return false;
    uint8_t pwKey[kSha256Bytes];
    fvDerivePasswordKey(devKey, uuid, out + kFvSaltOff, passcode, pwLen, pwKey);
    fvXorKey(pwKey, out + kFvSaltOff, kek, out + kFvWrappedOff);
    fvInnerMac(pwKey, "FV-VTAG", out, out + kFvInnerTagOff);
    wipe(pwKey, sizeof(pwKey));
    fvDeviceMac(devKey, out, out + kFvDevTagOff);
    return true;
}

IOReturn fvUnwrapVerifier(const uint8_t devKey[kSha256Bytes], const uint8_t *blob, size_t len,
                          const uint8_t *passcode, size_t pwLen, uint8_t kekOut[kFvKeyBytes])
{
    if (len == kLegacyFvBlobBytes) {
        if (!fvValidateLegacyBlob(devKey, blob, len, kFvTypeVerifier))
            return kAksError;
        fvLegacyDeriveKey(devKey, "FV-LKEK", blob, kekOut);
        return kIOReturnSuccess;
    }
    if (!fvValidateBlob(devKey, blob, len, kFvTypeVerifier))
        return kAksError;
    uint8_t pwKey[kSha256Bytes], tag[kFvMacBytes];
    fvDerivePasswordKey(devKey, blob + kFvIdOff, blob + kFvSaltOff, passcode, pwLen, pwKey);
    fvInnerMac(pwKey, "FV-VTAG", blob, tag);
    const bool ok = unixnu::aks_crypto::ctEqual(tag, blob + kFvInnerTagOff, kFvMacBytes);
    if (ok)
        fvXorKey(pwKey, blob + kFvSaltOff, blob + kFvWrappedOff, kekOut);
    wipe(pwKey, sizeof(pwKey));
    wipe(tag, sizeof(tag));
    return ok ? kIOReturnSuccess : kAksAuthError;
}

bool fvEncodeAccessToken(const uint8_t devKey[kSha256Bytes], const uint8_t uuid[kFvUuidBytes],
                         const uint8_t kid[kFvUuidBytes], const uint8_t *kek, const uint8_t vek[kFvKeyBytes],
                         uint8_t out[kFvBlobBytes])
{
    memcpy(out, "EFT1", 4);
    putLe32(out + 4, kFvTypeAccessToken);
    putLe32(out + 8, kek ? 0 : kFvFlagUnbound);
    putLe32(out + 12, kFvBlobVersion);
    memcpy(out + kFvIdOff, uuid, kFvUuidBytes);
    memcpy(out + kFvKidOff, kid, kFvUuidBytes);
    if (!aksRandomBytes(out + kFvSaltOff, kFvSaltBytes))
        return false;
    uint8_t bindKey[kSha256Bytes];
    fvDeriveTokenKey(devKey, kek, uuid, kid, bindKey);
    fvXorKey(bindKey, out + kFvSaltOff, vek, out + kFvWrappedOff);
    fvInnerMac(bindKey, kek ? "FV-BTAG" : "FV-UTAG", out, out + kFvInnerTagOff);
    wipe(bindKey, sizeof(bindKey));
    fvDeviceMac(devKey, out, out + kFvDevTagOff);
    return true;
}

IOReturn fvUnwrapAccessToken(const uint8_t devKey[kSha256Bytes], const uint8_t *blob, size_t len,
                             const uint8_t *kek, uint8_t *vekOut)
{
    if (len == kLegacyFvBlobBytes) {
        if (!fvValidateLegacyBlob(devKey, blob, len, kFvTypeAccessToken))
            return kAksError;
        if (vekOut)
            fvLegacyDeriveKey(devKey, "FV-LVEK", blob, vekOut);
        return kIOReturnSuccess;
    }
    if (!fvValidateBlob(devKey, blob, len, kFvTypeAccessToken))
        return kAksError;
    const uint32_t wantFlags = kek ? 0 : kFvFlagUnbound;
    const IOReturn mismatchErr = kek ? kAksAuthError : kAksError;
    if (getLe32(blob + 8) != wantFlags)
        return mismatchErr;
    uint8_t tokKey[kSha256Bytes], tag[kFvMacBytes];
    fvDeriveTokenKey(devKey, kek, blob + kFvIdOff, blob + kFvKidOff, tokKey);
    fvInnerMac(tokKey, kek ? "FV-BTAG" : "FV-UTAG", blob, tag);
    const bool ok = unixnu::aks_crypto::ctEqual(tag, blob + kFvInnerTagOff, kFvMacBytes);
    if (ok && vekOut)
        fvXorKey(tokKey, blob + kFvSaltOff, blob + kFvWrappedOff, vekOut);
    wipe(tokKey, sizeof(tokKey));
    wipe(tag, sizeof(tag));
    return ok ? kIOReturnSuccess : mismatchErr;
}

IOReturn fvBindAccessToken(const uint8_t devKey[kSha256Bytes], const uint8_t *unboundBlob, size_t len,
                           const uint8_t kek[kFvKeyBytes], uint8_t boundOut[kFvBlobBytes])
{
    uint8_t vek[kFvKeyBytes];
    IOReturn rc = fvUnwrapAccessToken(devKey, unboundBlob, len, nullptr, vek);
    if (rc == kIOReturnSuccess &&
        !fvEncodeAccessToken(devKey, fvBlobId(unboundBlob, len), fvBlobKid(unboundBlob, len), kek, vek, boundOut))
        rc = kAksError;
    wipe(vek, sizeof(vek));
    return rc;
}

size_t encodeFvBlobStateDict(const uint8_t *blob, size_t blobLen, uint32_t sfa, uint32_t sb,
                             uint8_t *out, size_t cap)
{
    uint32_t type = 0, flags = 0, version = kFvBlobVersion;
    const uint8_t *kid = nullptr, *id = nullptr, *sr = nullptr;
    if (blobLen == kLegacyFvBlobBytes) {
        type = (memcmp(blob, "UXFV", 4) == 0) ? kFvTypeVerifier : kFvTypeAccessToken;
        flags = (type == kFvTypeVerifier) ? kFvStateOwner : 0;
        kid = blob + kLegacyFvKidOff;
        id = blob + kLegacyFvIdOff;
        sr = blob + kLegacyFvSrOff;
    } else {
        type = getLe32(blob + 4);
        flags = getLe32(blob + 8) | (type == kFvTypeVerifier ? kFvStateOwner : 0);
        version = getLe32(blob + 12);
        kid = blob + kFvKidOff;
        id = blob + kFvIdOff;
        sr = blob + kFvSaltOff;
    }
    const DerEntry entries[] = {
        {"kt", static_cast<int64_t>(type)},
        {"kid", 0, kid, kFvUuidBytes},
        {"id", 0, id, kFvUuidBytes},
        {"f", static_cast<int64_t>(flags)},
        {"kv", static_cast<int64_t>(version)},
        {"sr", 0, sr, kFvSrBytes},
        {"sfa", static_cast<int64_t>(sfa)}, {"sfao", 0}, {"mua", 0},
        {"sb", static_cast<int64_t>(sb)}, {"sbo", 0}, {"vgsg", 0},
    };
    return encodeDerDict(entries, out, cap);
}

// Heap-backed RAII secret/DER buffer (always wiped before free; keeps 1 KiB+ secrets off the kernel stack).
struct FvDerBuf {
    uint8_t *data = nullptr;
    size_t len = 0;

    FvDerBuf() = default;
    FvDerBuf(const FvDerBuf &) = delete;
    FvDerBuf &operator=(const FvDerBuf &) = delete;
    ~FvDerBuf()
    {
        if (data) {
            wipe(data, len);
            ksFreeData(data, len);
        }
    }

    IOReturn alloc(size_t n)
    {
        if (!n)
            return kIOReturnBadArgument;
        if (data) {
            wipe(data, len);
            ksFreeData(data, len);
            data = nullptr;
            len = 0;
        }
        data = static_cast<uint8_t *>(ksAllocData(n));
        if (!data)
            return kIOReturnNoMemory;
        memset(data, 0, n);
        len = n;
        return kIOReturnSuccess;
    }

    IOReturn copyinFrom(uint64_t addr, uint64_t ulen, size_t maxBytes = kMaxFvDerBytes)
    {
        if (!addr || !ulen || ulen > maxBytes)
            return kIOReturnBadArgument;
        const IOReturn arc = alloc(static_cast<size_t>(ulen));
        if (arc != kIOReturnSuccess)
            return arc;
        if (native_aks_keybag_copyin(addr, data, len) != 0)
            return kIOReturnBadArgument;
        return kIOReturnSuccess;
    }

    IOReturn readFromArgs(IOExternalMethodArguments *args, size_t maxBytes = kMaxFvDerBytes)
    {
        const size_t n = args->structureInputDescriptor ? args->structureInputDescriptor->getLength()
                                                        : args->structureInputSize;
        if (!n || n > maxBytes)
            return kIOReturnBadArgument;
        const IOReturn arc = alloc(n);
        if (arc != kIOReturnSuccess)
            return arc;
        size_t got = 0;
        const IOReturn rc = readInput(args, data, len, got);
        if (rc != kIOReturnSuccess || got != len)
            return rc != kIOReturnSuccess ? rc : kIOReturnBadArgument;
        return kIOReturnSuccess;
    }
};

bool hasEntitlement(task_t task, const char *name)
{
    if (!task)
        return false;
    OSObject *value = IOUserClient::copyClientEntitlement(task, name);
    const bool ok = value == kOSBooleanTrue;
    if (value)
        value->release();
    return ok;
}

}  // namespace erhai_aks
using namespace erhai_aks;

// ---- Exported AppleKeyStoreState C entry points (2051df3 contract) ----

extern "C" int32_t native_aks_keybag_load_slots(const uint8_t *slot0, const uint8_t *slot1)
{
    auto cb = makeKeybagCallbacks();
    KeybagLockGuard guard;
    if (passcodeResetRequested())
        return gKeybag.reset(cb);
    return gKeybag.loadFromSlots(slot0, slot1, cb);
}

extern "C" int32_t native_aks_verify_passcode_kernel(const uint8_t *passcode, size_t len)
{
    if (!keybagModeEnabled())
        return static_cast<int32_t>(kAksUnsupported);
    KeybagSnapshot snap = snapshotKeybag();
    if (!snap.initialized)
        return static_cast<int32_t>(kAksUnsupported);
    if (snap.corrupted)
        return unixnu::aks_keybag::kStatusNotPermitted;
    if (!snap.hasPasscode)
        return static_cast<int32_t>(kAksNotFound);
    auto cb = makeKeybagCallbacks();
    unixnu::aks_keybag::PreparedKey prep;
    // Slow KDF runs strictly outside KeybagLockGuard so concurrent wrap/unwrap stays non-blocking.
    if (!unixnu::aks_keybag::KeybagEngine::derivePasscodeKey(cb, passcode, len, snap.salt, snap.kdf, prep))
        return static_cast<int32_t>(kIOReturnBadArgument);
    KeybagLockGuard guard;
    return gKeybag.verifyWithPrepared(prep, cb);
}

extern "C" int32_t native_aks_set_passcode_kernel(const uint8_t *oldPass, size_t oldLen,
                                                  const uint8_t *newPass, size_t newLen,
                                                  uint32_t kdfId)
{
    if (!keybagModeEnabled())
        return static_cast<int32_t>(kAksUnsupported);
    KeybagSnapshot snap = snapshotKeybag();
    if (!snap.initialized)
        return static_cast<int32_t>(kAksUnsupported);
    if (snap.corrupted)
        return unixnu::aks_keybag::kStatusNotPermitted;
    auto cb = makeKeybagCallbacks();
    unixnu::aks_keybag::PreparedKey oldPrep;
    const unixnu::aks_keybag::PreparedKey *oldPtr = nullptr;
    if (snap.hasPasscode) {
        if (!unixnu::aks_keybag::KeybagEngine::derivePasscodeKey(
                cb, oldPass, oldLen, snap.salt, snap.kdf, oldPrep)) {
            return unixnu::aks_keybag::kStatusWrongPasscode;
        }
        oldPtr = &oldPrep;
    }
    uint8_t newSalt[unixnu::aks_keybag::kSaltBytes];
    if (!cb.randomBytes(cb.ctx, newSalt, sizeof(newSalt)))
        return static_cast<int32_t>(kAksError);
    unixnu::aks_keybag::KdfParams kp;
    kp.id = (kdfId == unixnu::aks_keybag::kKdfArgon2id)
                ? unixnu::aks_keybag::kKdfArgon2id
                : unixnu::aks_keybag::kKdfPbkdf2Sha256;
    unixnu::aks_keybag::PreparedKey newPrep;
    if (!unixnu::aks_keybag::KeybagEngine::derivePasscodeKey(cb, newPass, newLen, newSalt, kp, newPrep)) {
        wipe(newSalt, sizeof(newSalt));
        return static_cast<int32_t>(kIOReturnBadArgument);
    }
    wipe(newSalt, sizeof(newSalt));
    KeybagLockGuard guard;
    return gKeybag.commitPasscodeChange(oldPtr, newPrep, cb);
}

extern "C" int32_t native_aks_remove_passcode_kernel(const uint8_t *oldPass, size_t oldLen)
{
    if (!keybagModeEnabled())
        return static_cast<int32_t>(kAksUnsupported);
    KeybagSnapshot snap = snapshotKeybag();
    if (!snap.initialized)
        return static_cast<int32_t>(kAksUnsupported);
    if (snap.corrupted)
        return unixnu::aks_keybag::kStatusNotPermitted;
    if (!snap.hasPasscode)
        return unixnu::aks_keybag::kStatusSuccess;
    auto cb = makeKeybagCallbacks();
    unixnu::aks_keybag::PreparedKey oldPrep;
    if (!unixnu::aks_keybag::KeybagEngine::derivePasscodeKey(cb, oldPass, oldLen, snap.salt, snap.kdf, oldPrep))
        return unixnu::aks_keybag::kStatusWrongPasscode;
    KeybagLockGuard guard;
    return gKeybag.removePasscode(oldPrep, cb);
}

extern "C" int32_t native_aks_enroll_ownership_kernel(const uint8_t tag[32])
{
    if (!keybagModeEnabled())
        return static_cast<int32_t>(kAksUnsupported);
    auto cb = makeKeybagCallbacks();
    KeybagLockGuard guard;
    return gKeybag.enrollOwnershipTag(tag, cb);
}

extern "C" void native_aks_query_keybag_state(bool *hasPasscodeOut, bool *lockedOut,
                                              uint32_t *failedOut, uint32_t *blockedSecOut)
{
    auto cb = makeKeybagCallbacks();
    KeybagLockGuard guard;
    if (hasPasscodeOut)
        *hasPasscodeOut = gKeybag.isInitialized() && gKeybag.hasPasscode();
    if (lockedOut)
        *lockedOut = gKeybag.isInitialized() && gKeybag.isLocked();
    if (failedOut)
        *failedOut = gKeybag.isInitialized() ? gKeybag.failedAttempts() : 0u;
    if (blockedSecOut)
        *blockedSecOut = gKeybag.isInitialized() ? gKeybag.blockedRemainingSec(cb) : 0u;
}

class AppleKeyStoreUserClient final : public IOUserClient {
    OSDeclareDefaultStructors(AppleKeyStoreUserClient)
    UserBagStore *fStore = nullptr;
    GracePeriodStore *fGrace = nullptr;
    uint32_t fCaps = 0;
    uint32_t fUid = 0;
    bool fStoreHeld = false;
    static constexpr uint32_t kCallClosing = 1u;
    uint32_t fCallState = 0;

    void waitClosingDrain()
    {
        __atomic_fetch_or(&fCallState, kCallClosing, __ATOMIC_ACQ_REL);
        while ((__atomic_load_n(&fCallState, __ATOMIC_ACQUIRE) >> 1) != 0) {
#ifdef MUYU_KEYSTORE_HOST_TEST
            sched_yield();
#else
            IOSleep(1);
#endif
        }
    }

    void releaseStoreClient()
    {
        waitClosingDrain();
        if (__atomic_exchange_n(&fStoreHeld, false, __ATOMIC_ACQ_REL)) {
            UserBagStore *store = __atomic_exchange_n(&fStore, nullptr, __ATOMIC_ACQ_REL);
            if (store)
                store->releaseClient();
        }
    }

    bool hasCap(uint32_t cap) const { return (fCaps & cap) != 0; }

    IOReturn resolveUser(uint64_t raw, bool forCrypto, uint32_t &uidOut, int32_t &canonOut, bool &unlockedOut) const
    {
        int32_t h = 0;
        if (!fStore || !normHandle(raw, h))
            return kAksError;
        if (h == kStagingHandle) {
            if (!hasCap(kCapBags) || forCrypto)
                return kAksError;
            uint32_t uid = 0;
            bool unlocked = false;
            if (!fStore->queryStaging(uid, unlocked))
                return kAksError;
            uidOut = uid;
            canonOut = kStagingHandle;
            unlockedOut = unlocked;
            return kIOReturnSuccess;
        }
        if (h == kSessionHandle) {
            if (!hasCap(kCapKeys) || fUid < kMinUserUid)
                return kAksError;
            bool unlocked = false;
            if (!fStore->queryUser(fUid, false, unlocked))
                return kAksError;
            uidOut = fUid;
            canonOut = -static_cast<int32_t>(fUid);
            unlockedOut = unlocked;
            return kIOReturnSuccess;
        }
        if (h < -3) {
            int64_t neg = -static_cast<int64_t>(h);
            if (neg < kMinUserUid || neg > 0x7fffffffLL)
                return kAksNotFound;
            uint32_t uid = static_cast<uint32_t>(neg);
            if (hasCap(kCapBags) && !forCrypto) {
                bool unlocked = false;
                if (!fStore->queryUser(uid, true, unlocked))
                    return kAksNotFound;
                uidOut = uid;
                canonOut = h;
                unlockedOut = unlocked;
                return kIOReturnSuccess;
            }
            if (hasCap(kCapKeys) && fUid >= kMinUserUid && uid == fUid) {
                bool unlocked = false;
                if (!fStore->queryUser(uid, false, unlocked))
                    return kAksError;
                uidOut = uid;
                canonOut = h;
                unlockedOut = unlocked;
                return kIOReturnSuccess;
            }
            return kAksNotFound;
        }
        return kAksError;
    }

    bool resolveCryptoKey(uint64_t handle, uint64_t keyclass, uint8_t key[kSha256Bytes]) const
    {
        if (isSystemBag(handle) || isSystemKeychainBag(handle))
            return deviceKey(key);
        uint32_t uid = 0;
        int32_t canon = 0;
        bool unlocked = false;
        return resolveUser(handle, true, uid, canon, unlocked) == kIOReturnSuccess && unlocked &&
               userClassKey(uid, static_cast<uint32_t>(keyclass), key);
    }

    __attribute__((noinline)) IOReturn wrapKey(IOExternalMethodArguments *args) const
    {
        if (args->scalarInputCount != 2 || !args->scalarInput || !args->scalarOutput || args->scalarOutputCount != 1)
            return kIOReturnBadArgument;
        uint8_t plain[kMaxKeyBytes];
        size_t n = 0;
        IOReturn rc = readInput(args, plain, sizeof(plain), n);
        if (rc != kIOReturnSuccess)
            return rc;

        // When aks-keybag=1 is initialized with a passcode, system bag wraps use RFC 3394 'UXKW'.
        if ((isSystemBag(args->scalarInput[0]) || isSystemKeychainBag(args->scalarInput[0])) &&
            keybagModeEnabled()) {
            KeybagLockGuard guard;
            if (gKeybag.isInitialized() && gKeybag.hasPasscode()) {
                uint8_t kbBlob[unixnu::aks_keybag::kWrapMaxBlobBytes];
                size_t outLen = 0;
                const uint32_t pclass = static_cast<uint32_t>(args->scalarInput[1]);
                const int32_t krc = gKeybag.wrapKey(pclass, plain, n, kbBlob, sizeof(kbBlob), outLen);
                wipe(plain, sizeof(plain));
                if (krc != unixnu::aks_keybag::kStatusSuccess) {
                    wipe(kbBlob, sizeof(kbBlob));
                    return static_cast<IOReturn>(krc);
                }
                rc = writeOutput(args, kbBlob, outLen);
                wipe(kbBlob, sizeof(kbBlob));
                if (rc == kIOReturnSuccess)
                    args->scalarOutput[0] = args->scalarInput[1];
                return rc;
            }
        }

        uint8_t key[kSha256Bytes], blob[kTagBytes + kMaxKeyBytes];
        if (!resolveCryptoKey(args->scalarInput[0], args->scalarInput[1], key)) {
            wipe(plain, sizeof(plain));
            return kAksError;
        }
        wrapTag(key, plain, n, blob);
        wrapStream(key, blob, plain, blob + kTagBytes, n);
        wipe(key, sizeof(key));
        wipe(plain, sizeof(plain));
        rc = writeOutput(args, blob, kTagBytes + n);
        wipe(blob, sizeof(blob));
        if (rc == kIOReturnSuccess)
            args->scalarOutput[0] = args->scalarInput[1];
        return rc;
    }

    __attribute__((noinline)) IOReturn unwrapKey(IOExternalMethodArguments *args) const
    {
        if (args->scalarInputCount != 2 || !args->scalarInput || args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        constexpr size_t kMaxInBlob = unixnu::aks_keybag::kWrapMaxBlobBytes > (kTagBytes + kMaxKeyBytes)
                                          ? unixnu::aks_keybag::kWrapMaxBlobBytes
                                          : (kTagBytes + kMaxKeyBytes);
        uint8_t blob[kMaxInBlob];
        size_t n = 0;
        IOReturn rc = readInput(args, blob, sizeof(blob), n);
        if (rc != kIOReturnSuccess)
            return rc;

        if ((isSystemBag(args->scalarInput[0]) || isSystemKeychainBag(args->scalarInput[0])) &&
            unixnu::aks_keybag::KeybagEngine::isKeybagBlob(blob, n)) {
            if (!keybagModeEnabled()) {
                wipe(blob, sizeof(blob));
                return kAksError;
            }
            uint8_t plain[unixnu::aks_keybag::kWrapMaxPlainBytes];
            size_t outLen = 0;
            int32_t krc = unixnu::aks_keybag::kStatusError;
            {
                KeybagLockGuard guard;
                if (!gKeybag.isInitialized()) {
                    wipe(blob, sizeof(blob));
                    return kAksError;
                }
                const uint32_t pclass = static_cast<uint32_t>(args->scalarInput[1]);
                krc = gKeybag.unwrapKey(pclass, blob, n, plain, sizeof(plain), outLen);
            }
            wipe(blob, sizeof(blob));
            if (krc != unixnu::aks_keybag::kStatusSuccess) {
                wipe(plain, sizeof(plain));
                return static_cast<IOReturn>(krc);
            }
            rc = writeOutput(args, plain, outLen);
            wipe(plain, sizeof(plain));
            return rc;
        }

        if (n <= kTagBytes || n > kTagBytes + kMaxKeyBytes) {
            wipe(blob, sizeof(blob));
            return kIOReturnBadArgument;
        }
        uint8_t plain[kMaxKeyBytes], key[kSha256Bytes], tag[kTagBytes];
        if (!resolveCryptoKey(args->scalarInput[0], args->scalarInput[1], key)) {
            wipe(blob, sizeof(blob));
            return kAksError;
        }
        n -= kTagBytes;
        wrapStream(key, blob, blob + kTagBytes, plain, n);
        wrapTag(key, plain, n, tag);
        const bool ok = unixnu::aks_crypto::ctEqual(tag, blob, kTagBytes);
        rc = ok ? writeOutput(args, plain, n) : kAksError;
        wipe(key, sizeof(key));
        wipe(plain, sizeof(plain));
        wipe(blob, sizeof(blob));
        return rc;
    }

    IOReturn bagUuid(IOExternalMethodArguments *args) const
    {
        if (args->scalarInputCount != 1 || !args->scalarInput)
            return kIOReturnBadArgument;
        if (!isSystemBag(args->scalarInput[0]) && !isSystemKeychainBag(args->scalarInput[0])) {
            uint32_t uid = 0;
            int32_t canon = 0;
            bool unlocked = false;
            if (resolveUser(args->scalarInput[0], false, uid, canon, unlocked) != kIOReturnSuccess)
                return kAksError;
            uint8_t uuid[16];
            if (!userBagUuid(uid, uuid))
                return kAksError;
            args->scalarOutputCount = 0;
            IOReturn rc = writeOutput(args, uuid, sizeof(uuid));
            wipe(uuid, sizeof(uuid));
            return rc;
        }
        uint8_t key[kSha256Bytes], digest[kSha256Bytes];
        if (!deviceKey(key))
            return kAksError;
        const uint8_t label = 'U';
        Sha256 ctx;
        ctx.update(key, kSha256Bytes);
        ctx.update(&label, 1);
        ctx.final(digest);
        wipe(key, sizeof(key));
        args->scalarOutputCount = 0;
        IOReturn rc = writeOutput(args, digest, 16);
        wipe(digest, sizeof(digest));
        return rc;
    }

    IOReturn refKeyCall(IOExternalMethodArguments *args) const
    {
        if (!hasCap(kCapKeys))
            return kIOReturnNotPermitted;
        if (!refKeyEnabled())
            return kAksUnsupported;
        if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        constexpr size_t kRefBufBytes = 3584u;
        uint8_t *inBuf = static_cast<uint8_t *>(native_aks_keybag_alloc_scratch(kRefBufBytes));
        uint8_t *outRaw = static_cast<uint8_t *>(native_aks_keybag_alloc_scratch(kRefBufBytes));
        if (!inBuf || !outRaw) {
            native_aks_keybag_free_scratch(inBuf, kRefBufBytes);
            native_aks_keybag_free_scratch(outRaw, kRefBufBytes);
            return kIOReturnNoMemory;
        }
        size_t inLen = 0;
        IOReturn rc = readInput(args, inBuf, kRefBufBytes, inLen);
        if (rc != kIOReturnSuccess) {
            native_aks_keybag_free_scratch(inBuf, kRefBufBytes);
            native_aks_keybag_free_scratch(outRaw, kRefBufBytes);
            return rc;
        }
        const unixnu::aks_refkey::CryptoOps crypto = {
            deviceKey,
            sha256Parts,
            wrapTag,
            wrapStream,
            aksRandomBytes,
            native_aks_keybag_alloc_scratch,
            native_aks_keybag_free_scratch,
        };
        unixnu::aks_refkey::DerBuf outBuf{outRaw, kRefBufBytes};
        const int32_t bag = static_cast<int32_t>(static_cast<uint32_t>(args->scalarInput[0]));
        const int32_t rrc = unixnu::aks_refkey::handleRefKeyMethod(crypto, bag, inBuf, inLen, outBuf);
        native_aks_keybag_free_scratch(inBuf, kRefBufBytes);
        if (rrc != unixnu::aks_refkey::kReturnSuccess) {
            native_aks_keybag_free_scratch(outRaw, kRefBufBytes);
            return static_cast<IOReturn>(rrc);
        }
        IOReturn writeRc = kIOReturnSuccess;
        if (outBuf.len > 0) {
            writeRc = writeOutput(args, outBuf.data, outBuf.len);
        } else if (args->structureOutputDescriptor) {
            args->structureOutputDescriptorSize = 0;
        } else {
            args->structureOutputSize = 0;
        }
        native_aks_keybag_free_scratch(outRaw, kRefBufBytes);
        return writeRc;
    }

    __attribute__((noinline)) IOReturn verifyPasswordCall(IOExternalMethodArguments *args) const
    {
        if (!hasCap(kCapVerify))
            return kIOReturnNotPermitted;

        // Path 1: MinimalAppleSEP + MinimalAppleACM bridge (opt-in via sep>=3).
        // Invoked strictly outside any AKS lock to preserve acyclic order AKS -> ACM -> SEP.
        if (sepModeEnabled() >= 3u) {
            if (!args->scalarInput || args->scalarInputCount < 1u)
                return kIOReturnBadArgument;
            int32_t h = 0;
            if (!normHandle(args->scalarInput[0], h))
                return kAksError;
            const uint64_t s2 = (args->scalarInputCount > 2u) ? args->scalarInput[2] : 0u;
            const uint64_t s3 = (args->scalarInputCount > 3u) ? args->scalarInput[3] : 0u;
            const uint32_t isAcm = (args->scalarInputCount > 4u && args->scalarInput[4] != 0u) ? 1u : 0u;

            FvDerBuf buf;
            size_t len = 0;
            if (args->structureInput && args->structureInputSize > 0u) {
                if (args->structureInputSize > kMaxPackedVerifyBytes)
                    return kIOReturnBadArgument;
                IOReturn arc = buf.alloc(args->structureInputSize);
                if (arc != kIOReturnSuccess)
                    return arc;
                memcpy(buf.data, args->structureInput, args->structureInputSize);
                len = args->structureInputSize;
            } else if (args->structureInputDescriptor) {
                IOReturn rrc = buf.readFromArgs(args, kMaxPackedVerifyBytes);
                if (rrc != kIOReturnSuccess)
                    return rrc;
                len = buf.len;
            } else if (args->scalarInputCount >= 4u && s2 != 0u && s3 > 0u) {
                IOReturn crc = buf.copyinFrom(s2, s3, kMaxPackedVerifyBytes);
                if (crc != kIOReturnSuccess)
                    return crc;
                len = buf.len;
            }

            int32_t vrc = kMinimalSepStatusUnsupported;
#ifdef MUYU_KEYSTORE_HOST_TEST
            if (gHostAks.sepVerifyFn) {
                vrc = gHostAks.sepVerifyFn(h, aksDefaultLockState(), isAcm,
                                           len > 0u ? buf.data : nullptr, len);
            }
#else
            if (&minimal_sep_verify_aks_password_kernel) {
                vrc = minimal_sep_verify_aks_password_kernel(h, aksDefaultLockState(), isAcm,
                                                             len > 0u ? buf.data : nullptr, len);
            }
#endif
            return static_cast<IOReturn>(vrc);
        }

        // Path 2: AppleKeyStoreState KeybagEngine device passcode verification (opt-in via aks-keybag=1).
        if (!keybagModeEnabled())
            return kAksUnsupported;
        if (args->scalarInputCount != 5u || !args->scalarInput)
            return kIOReturnBadArgument;
        int32_t h = 0;
        if (!normHandle(args->scalarInput[0], h))
            return kAksError;
        if (isPerUserBagHandle(h))
            return kAksNotFound;

        KeybagSnapshot snap = snapshotKeybag();
        if (!snap.initialized)
            return kAksUnsupported;
        if (snap.corrupted)
            return kAksNotPermitted;
        if (!snap.hasPasscode)
            return kAksNotFound;

        const uint64_t packedAddr = args->scalarInput[2];
        const uint64_t packedLen = args->scalarInput[3];
        if (packedAddr == 0u || packedLen < 4u || packedLen > kMaxPackedVerifyBytes)
            return kIOReturnBadArgument;
        FvDerBuf packed;
        IOReturn crc = packed.copyinFrom(packedAddr, packedLen, kMaxPackedVerifyBytes);
        if (crc != kIOReturnSuccess)
            return crc;
        const uint32_t passLen = getLe32(packed.data);
        if (passLen == 0u || passLen > kMaxPasscodeBytes || static_cast<uint64_t>(4u) + passLen > packedLen)
            return kIOReturnBadArgument;
        auto cb = makeKeybagCallbacks();
        unixnu::aks_keybag::PreparedKey prep;
        const bool derived = unixnu::aks_keybag::KeybagEngine::derivePasscodeKey(
            cb, packed.data + 4, passLen, snap.salt, snap.kdf, prep);
        if (!derived)
            return kIOReturnBadArgument;
        KeybagLockGuard guard;
        return static_cast<IOReturn>(gKeybag.verifyWithPrepared(prep, cb));
    }

    static constexpr uint32_t kAuditUidUnset = 0xffffffffu;  // AU_DEFAUDITID

    static bool isValidUserUid(uint32_t uid)
    {
        return uid >= kMinUserUid && uid <= 0x7fffffffu;
    }

    static bool resolveSessionUid(uint32_t auid, uint32_t euid, uint32_t ruid, uint32_t &uid)
    {
        uid = 0;
        if (auid != kAuditUidUnset) {
            if (!isValidUserUid(auid))
                return false;
            uid = auid;
            return true;
        }
        // When auid == AU_DEFAUDITID (0xffffffffu), fall back cleanly to ruid then euid.
        if (isValidUserUid(ruid)) {
            uid = ruid;
            return true;
        }
        if (isValidUserUid(euid)) {
            uid = euid;
            return true;
        }
        return false;
    }

    static bool sessionUser(uint32_t &uid)
    {
#ifdef MUYU_KEYSTORE_HOST_TEST
        const uint32_t auid = gHostAks.hasAuditUid ? gHostAks.auditUid
                            : (gHostAks.sessionUid ? gHostAks.sessionUid : kAuditUidUnset);
        const uint32_t euid = gCurrentUid;
        const uint32_t ruid = gHostAks.hasRealUid ? gHostAks.realUid : gCurrentUid;
        return resolveSessionUid(auid, euid, ruid, uid);
#else
        audit_token_t token;
        vfs_context_t ctx = vfs_context_create(nullptr);
        const bool ok = ctx && !vfs_context_copy_audit_token(ctx, &token);
        if (ctx)
            vfs_context_rele(ctx);
        if (!ok) {
            uid = 0;
            return false;
        }
        return resolveSessionUid(token.val[0], token.val[1], token.val[3], uid);
#endif
    }

    __attribute__((noinline)) static IOReturn checkSessionPassword(const uint8_t *password, size_t len, const char *what)
    {
        uint32_t uid = 0;
        ShadowHash hash{};
        const bool hasUser = sessionUser(uid);
        const bool found = hasUser && readShadowHash(uid, hash);
        const bool matched = found && passwordMatches(password, len, hash);
        wipe(&hash, sizeof(hash));
#ifndef MUYU_KEYSTORE_HOST_TEST
        if (!matched)
            IOLog("AppleKeyStore: %s for uid %u refused: %s\n", what, uid,
                  !hasUser ? "no valid session user"
                           : (found ? "the password does not match" : "no usable password record"));
#else
        (void)what;
#endif
        return matched ? kIOReturnSuccess : kIOReturnNotPermitted;
    }

    static bool callerIsPlatformBinary()
    {
#ifdef MUYU_KEYSTORE_HOST_TEST
        return gHostAks.isPlatformBinary;
#else
        proc_t process = current_proc();
        return process && csproc_get_platform_binary(process);
#endif
    }

    IOReturn configBag(uint64_t handle) const
    {
        if (!fStore)
            return kAksError;
        if (isSystemBag(handle) || isSystemKeychainBag(handle))
            return kIOReturnSuccess;
        uint32_t uid = 0;
        int32_t canon = 0;
        bool unlocked = false;
        return resolveUser(handle, false, uid, canon, unlocked);
    }

    // aks_set_configuration (30): scalars (bag, address and length of the DER in the caller's memory).
    __attribute__((noinline)) IOReturn setConfiguration(IOExternalMethodArguments *args) const
    {
        if (args->scalarInputCount != 3 || !args->scalarInput || args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        IOReturn rc = configBag(args->scalarInput[0]);
        if (rc != kIOReturnSuccess)
            return rc;
        FvDerBuf der;
        rc = der.copyinFrom(args->scalarInput[1], args->scalarInput[2], kMaxConfigBytes);
        if (rc != kIOReturnSuccess)
            return rc;
        ConfigChange change;
        const bool parsed = parseConfigChange(der.data, der.len, change);
        if (!parsed || !change.hasGracePeriod || change.gracePeriod < 0 || change.gracePeriod > kMaxGracePeriod)
            return kIOReturnBadArgument;
        if (change.hasOther || (!change.hasCredential && !hasCap(kCapConfig)))
            return kIOReturnNotPermitted;
        if (change.passcode) {
            if (change.passcodeLen > kMaxSecretBytes)
                return kIOReturnBadArgument;
            rc = checkSessionPassword(change.passcode, change.passcodeLen, "grace period change");
            if (rc != kIOReturnSuccess)
                return rc;
        } else if (change.hasCredential && !hasCap(kCapConfig) && !callerIsPlatformBinary()) {
            return kIOReturnNotPermitted;
        }
        return (fGrace && fGrace->write(change.gracePeriod)) ? kIOReturnSuccess : kAksError;
    }

    static IOReturn writeFvBlobOut(IOExternalMethodArguments *args, const uint8_t blob[kFvBlobBytes])
    {
        uint8_t der[kFvBlobBytes + 16];
        const size_t n = encodeDerOctetSeq1(blob, kFvBlobBytes, der, sizeof(der));
        const IOReturn rc = n ? writeOutput(args, der, n) : kIOReturnNoSpace;
        wipe(der, sizeof(der));
        return rc;
    }

    // aks_fv_get_size (78): scalar type (1 = access token, 2 = verifier); struct in: SEQUENCE { params }; scalar out: size.
    __attribute__((noinline)) IOReturn fvGetSize(IOExternalMethodArguments *args) const
    {
        if (!hasCap(kCapFileVault))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 1 || !args->scalarOutput)
            return kIOReturnBadArgument;
        uint8_t inBuf[64];
        size_t inLen = 0;
        IOReturn rc = readInput(args, inBuf, sizeof(inBuf), inLen);
        if (rc != kIOReturnSuccess)
            return rc;
        DerSlice items[1];
        if (!parseDerOctetSeq(inBuf, inLen, items, 1) || !validFvParams(items[0]))
            return kIOReturnBadArgument;
        const uint64_t type = args->scalarInput[0];
        if (type != kFvTypeAccessToken && type != kFvTypeVerifier)
            return kIOReturnBadArgument;
        args->scalarOutput[0] = kFvBlobBytes;
        return kIOReturnSuccess;
    }

    // aks_fv_new_kek / aks_fv_new_verifier (76): scalars (opts, der_addr, der_len);
    // DER: SEQUENCE { params, passcode, uuid(16) }; struct out: SEQUENCE { verifier_blob }.
    __attribute__((noinline)) IOReturn fvNewKek(IOExternalMethodArguments *args) const
    {
        if (!hasCap(kCapFileVault))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount != 3 || !args->scalarInput || args->scalarOutputCount != 0 ||
            (args->scalarInput[0] >> 32) != 0)
            return kIOReturnBadArgument;
        FvDerBuf der;
        IOReturn rc = der.copyinFrom(args->scalarInput[1], args->scalarInput[2]);
        if (rc != kIOReturnSuccess)
            return rc;
        DerSlice items[3];
        uint8_t dev[kSha256Bytes]{}, kek[kFvKeyBytes]{}, kid[kFvUuidBytes]{}, blob[kFvBlobBytes]{};
        if (!parseDerOctetSeq(der.data, der.len, items, 3) || !validFvParams(items[0]) ||
            items[1].len > kMaxSecretBytes || items[2].len != kFvUuidBytes) {
            rc = kIOReturnBadArgument;
        } else if (!deviceKey(dev) || !aksRandomBytes(kek, sizeof(kek)) || !aksRandomBytes(kid, sizeof(kid)) ||
                   !fvEncodeVerifier(dev, items[2].data, kid, items[1].data, items[1].len, kek, blob)) {
            rc = kAksError;
        } else {
            rc = writeFvBlobOut(args, blob);
        }
        wipe(dev, sizeof(dev));
        wipe(kek, sizeof(kek));
        wipe(kid, sizeof(kid));
        wipe(blob, sizeof(blob));
        return rc;
    }

    // aks_fv_new_vek / aks_fv_new_access_token (74): scalars (der_addr, der_len);
    // DER: SEQUENCE { params, passcode, verifier_or_empty, token_uuid(16) }; struct out: SEQUENCE { token_blob }.
    __attribute__((noinline)) IOReturn fvNewVek(IOExternalMethodArguments *args) const
    {
        if (!hasCap(kCapFileVault))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount != 2 || !args->scalarInput || args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        FvDerBuf der;
        IOReturn rc = der.copyinFrom(args->scalarInput[0], args->scalarInput[1]);
        if (rc != kIOReturnSuccess)
            return rc;
        DerSlice items[4];
        uint8_t dev[kSha256Bytes]{}, kek[kFvKeyBytes]{}, vek[kFvKeyBytes]{}, kid[kFvUuidBytes]{}, blob[kFvBlobBytes]{};
        if (!parseDerOctetSeq(der.data, der.len, items, 4) || !validFvParams(items[0]) ||
            items[1].len > kMaxSecretBytes || items[3].len != kFvUuidBytes ||
            (items[2].len == 0 && items[1].len != 0)) {
            rc = kIOReturnBadArgument;
        } else if (!deviceKey(dev)) {
            rc = kAksError;
        } else {
            const uint8_t *bindKek = nullptr;
            rc = kIOReturnSuccess;
            if (items[2].len != 0) {
                rc = fvUnwrapVerifier(dev, items[2].data, items[2].len, items[1].data, items[1].len, kek);
                bindKek = kek;
            }
            if (rc == kIOReturnSuccess) {
                if (!aksRandomBytes(vek, sizeof(vek)) || !aksRandomBytes(kid, sizeof(kid)) ||
                    !fvEncodeAccessToken(dev, items[3].data, kid, bindKek, vek, blob))
                    rc = kAksError;
                else
                    rc = writeFvBlobOut(args, blob);
            }
        }
        wipe(dev, sizeof(dev));
        wipe(kek, sizeof(kek));
        wipe(vek, sizeof(vek));
        wipe(kid, sizeof(kid));
        wipe(blob, sizeof(blob));
        return rc;
    }

    // aks_fv_rewrap_verifier (77): scalars (der_addr, der_len);
    // DER: SEQUENCE { params, old_passcode, old_verifier, new_uuid(16), new_passcode }; struct out: SEQUENCE { new_verifier }.
    __attribute__((noinline)) IOReturn fvRewrap(IOExternalMethodArguments *args) const
    {
        if (!hasCap(kCapFileVault))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount != 2 || !args->scalarInput || args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        FvDerBuf der;
        IOReturn rc = der.copyinFrom(args->scalarInput[0], args->scalarInput[1]);
        if (rc != kIOReturnSuccess)
            return rc;
        DerSlice items[5];
        uint8_t dev[kSha256Bytes]{}, kek[kFvKeyBytes]{}, kid[kFvUuidBytes]{}, blob[kFvBlobBytes]{};
        if (!parseDerOctetSeq(der.data, der.len, items, 5) || !validFvParams(items[0]) ||
            items[1].len > kMaxSecretBytes || items[3].len != kFvUuidBytes || items[4].len > kMaxSecretBytes) {
            rc = kIOReturnBadArgument;
        } else if (!deviceKey(dev)) {
            rc = kAksError;
        } else {
            rc = fvUnwrapVerifier(dev, items[2].data, items[2].len, items[1].data, items[1].len, kek);
            if (rc == kIOReturnSuccess) {
                if (!aksRandomBytes(kid, sizeof(kid)) ||
                    !fvEncodeVerifier(dev, items[3].data, kid, items[4].data, items[4].len, kek, blob))
                    rc = kAksError;
                else
                    rc = writeFvBlobOut(args, blob);
            }
        }
        wipe(dev, sizeof(dev));
        wipe(kek, sizeof(kek));
        wipe(kid, sizeof(kid));
        wipe(blob, sizeof(blob));
        return rc;
    }

    // aks_fv_verify_user_opts (75): scalars (der_addr, der_len, opts);
    // DER: SEQUENCE { params, passcode, verifier, access_token, acm_data }; struct out: empty SEQUENCE {}.
    __attribute__((noinline)) IOReturn fvVerify(IOExternalMethodArguments *args) const
    {
        if (!hasCap(kCapFileVault))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount != 3 || !args->scalarInput || args->scalarOutputCount != 0 ||
            (args->scalarInput[2] >> 32) != 0)
            return kIOReturnBadArgument;
        if ((args->scalarInput[2] & kFvVerifyOptConsoleDomain) != 0 && !hasCap(kCapDomainSelect))
            return kIOReturnNotPermitted;
        FvDerBuf der;
        IOReturn rc = der.copyinFrom(args->scalarInput[0], args->scalarInput[1]);
        if (rc != kIOReturnSuccess)
            return rc;
        DerSlice items[5];
        uint8_t dev[kSha256Bytes]{}, kek[kFvKeyBytes]{};
        static const uint8_t kEmptySeq[2] = {0x30, 0x00};
        const size_t outCap = args->structureOutputDescriptor ? args->structureOutputDescriptor->getLength()
                                                              : (args->structureOutput ? args->structureOutputSize : 0);
        if (!parseDerOctetSeq(der.data, der.len, items, 5) || !validFvParams(items[0]) ||
            items[1].len > kMaxSecretBytes || (items[4].len != 0 && items[4].len != kAcmHandleBytes)) {
            rc = kIOReturnBadArgument;
        } else if (outCap < sizeof(kEmptySeq)) {
            rc = kIOReturnNoSpace;
        } else if (!deviceKey(dev)) {
            rc = kAksError;
        } else {
            rc = fvUnwrapVerifier(dev, items[2].data, items[2].len, items[1].data, items[1].len, kek);
            if (rc == kIOReturnSuccess)
                rc = fvUnwrapAccessToken(dev, items[3].data, items[3].len, kek, nullptr);
            if (rc == kIOReturnSuccess && items[4].len == kAcmHandleBytes) {
                rc = acmAddVerifiedCredentials(items[4].data, fvBlobId(items[2].data, items[2].len),
                                               fvBlobId(items[3].data, items[3].len),
                                               items[0].data, items[0].len);
            }
            if (rc == kIOReturnSuccess)
                rc = writeOutput(args, kEmptySeq, sizeof(kEmptySeq));
        }
        wipe(dev, sizeof(dev));
        wipe(kek, sizeof(kek));
        return rc;
    }

    // aks_fv_set_protection (84): scalars (op, flags, der_addr, der_len);
    // op 3 (aks_fv_bind_access_token): DER SEQUENCE { params, passcode, verifier, unbound_token } -> bound EFT1.
    // op 16/17 (grant_ownership / owners_exist): uses NativeKeyStoreKeybag when aks-keybag=1, else kAksFvUnsupported.
    __attribute__((noinline)) IOReturn fvSetProtection(IOExternalMethodArguments *args) const
    {
        if (!hasCap(kCapFileVault))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount != 4 || !args->scalarInput || args->scalarOutputCount != 0 ||
            (args->scalarInput[0] >> 32) != 0 || (args->scalarInput[1] >> 32) != 0)
            return kIOReturnBadArgument;
        const uint64_t op = args->scalarInput[0], flags = args->scalarInput[1];

        if (op == kFvOpBindAccessToken) {
            FvDerBuf der;
            IOReturn rc = der.copyinFrom(args->scalarInput[2], args->scalarInput[3]);
            if (rc != kIOReturnSuccess)
                return rc;
            DerSlice items[4];
            uint8_t dev[kSha256Bytes]{}, kek[kFvKeyBytes]{}, bound[kFvBlobBytes]{};
            if (!parseDerOctetSeq(der.data, der.len, items, 4) || !validFvParams(items[0]) ||
                flags != 0 || items[1].len > kMaxSecretBytes) {
                rc = kIOReturnBadArgument;
            } else if (!deviceKey(dev)) {
                rc = kAksError;
            } else {
                rc = fvUnwrapVerifier(dev, items[2].data, items[2].len, items[1].data, items[1].len, kek);
                if (rc == kIOReturnSuccess)
                    rc = fvBindAccessToken(dev, items[3].data, items[3].len, kek, bound);
                if (rc == kIOReturnSuccess)
                    rc = writeFvBlobOut(args, bound);
            }
            wipe(dev, sizeof(dev));
            wipe(kek, sizeof(kek));
            wipe(bound, sizeof(bound));
            return rc;
        }

        if (keybagModeEnabled()) {
            if (op == kFvOpOwnersExist) {
                bool hasOwner = false;
                {
                    KeybagLockGuard guard;
                    if (!gKeybag.isInitialized())
                        return kAksUnsupported;
                    hasOwner = gKeybag.hasOwnership();
                }
                uint8_t derOut[5] = {0x30, 0x03, 0x04, 0x01, static_cast<uint8_t>(hasOwner ? 1u : 0u)};
                if ((args->structureOutput && args->structureOutputSize >= sizeof(derOut)) ||
                    args->structureOutputDescriptor) {
                    IOReturn wrc = writeOutput(args, derOut, sizeof(derOut));
                    if (wrc != kIOReturnSuccess)
                        return wrc;
                }
                return hasOwner ? kIOReturnSuccess : kAksNotFound;
            }
            if (op == kFvOpDeleteVerifier) {
                KeybagLockGuard guard;
                if (!gKeybag.isInitialized())
                    return kAksUnsupported;
                return gKeybag.isCorrupted() ? kAksNotPermitted : kIOReturnSuccess;
            }
            if (op == kFvOpGrantOwnership) {
                const uint64_t inAddr = args->scalarInput[2];
                const uint64_t inLen = args->scalarInput[3];
                if (inLen > kMaxFvDerInBytes)
                    return kIOReturnBadArgument;
                FvDerBuf derIn;
                if (inLen > 0u) {
                    IOReturn crc = derIn.copyinFrom(inAddr, inLen, kMaxFvDerInBytes);
                    if (crc != kIOReturnSuccess)
                        return crc;
                }
                uint8_t ownerTag[32]{};
                unixnu::aks_crypto::sha256(derIn.data, derIn.len, ownerTag);
                auto cb = makeKeybagCallbacks();
                IOReturn rc = kAksError;
                {
                    KeybagLockGuard guard;
                    rc = static_cast<IOReturn>(gKeybag.enrollOwnershipTag(ownerTag, cb));
                }
                wipe(ownerTag, sizeof(ownerTag));
                uint8_t derOut[5] = {0x30, 0x03, 0x04, 0x01, 0x01};
                if (rc == kIOReturnSuccess &&
                    ((args->structureOutput && args->structureOutputSize >= sizeof(derOut)) ||
                     args->structureOutputDescriptor)) {
                    rc = writeOutput(args, derOut, sizeof(derOut));
                }
                return rc;
            }
            if (op == kFvOpLockVolumeBag) {
                KeybagLockGuard guard;
                if (!gKeybag.isInitialized())
                    return kAksUnsupported;
                return gKeybag.hasPasscode() ? static_cast<IOReturn>(gKeybag.lock()) : kIOReturnSuccess;
            }
            if (op == kFvOpSidpStatus) {
                uint8_t derOut[9] = {0x30, 0x07, 0x04, 0x05, 0x30, 0x03, 0x04, 0x01, 0x00};
                if ((args->structureOutput && args->structureOutputSize >= sizeof(derOut)) ||
                    args->structureOutputDescriptor) {
                    IOReturn wrc = writeOutput(args, derOut, sizeof(derOut));
                    if (wrc != kIOReturnSuccess)
                        return wrc;
                }
                return kIOReturnSuccess;
            }
        }

        if (op == kFvOpGrantOwnership || op == kFvOpOwnersExist) {
            FvDerBuf der;
            IOReturn rc = der.copyinFrom(args->scalarInput[2], args->scalarInput[3]);
            if (rc != kIOReturnSuccess)
                return rc;
            DerSlice items[4];
            if (!parseDerOctetSeq(der.data, der.len, items, 4) || !validFvParams(items[0]))
                return kIOReturnBadArgument;
            return kAksFvUnsupported;
        }
        return kAksError;
    }

    // aks_fv_get_blob_state (85): no scalars; struct in: SEQUENCE { params, blob }; struct out: libaks DER SET dict.
    __attribute__((noinline)) IOReturn fvGetBlobState(IOExternalMethodArguments *args) const
    {
        if (!hasCap(kCapFileVault))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount != 0 || args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        FvDerBuf inDer;
        IOReturn rc = inDer.readFromArgs(args);
        if (rc != kIOReturnSuccess)
            return rc;
        DerSlice items[2];
        uint8_t dev[kSha256Bytes]{}, outDer[256]{};
        if (!parseDerOctetSeq(inDer.data, inDer.len, items, 2) || !validFvParams(items[0])) {
            rc = kIOReturnBadArgument;
        } else if (!deviceKey(dev) || !fvValidateBlob(dev, items[1].data, items[1].len, 0)) {
            rc = kAksError;
        } else {
            uint32_t sfa = 0, sb = 0;
            if (keybagModeEnabled()) {
                auto cb = makeKeybagCallbacks();
                KeybagLockGuard guard;
                if (gKeybag.isInitialized()) {
                    sfa = gKeybag.failedAttempts();
                    sb = gKeybag.blockedRemainingSec(cb);
                }
            }
            const size_t n = encodeFvBlobStateDict(items[1].data, items[1].len, sfa, sb, outDer, sizeof(outDer));
            rc = n ? writeOutput(args, outDer, n) : kIOReturnNoSpace;
        }
        wipe(dev, sizeof(dev));
        wipe(outDer, sizeof(outDer));
        return rc;
    }

public:
    void free() override
    {
        releaseStoreClient();
        IOUserClient::free();
    }

    void configure(UserBagStore *store, GracePeriodStore *grace, uint32_t caps, uint32_t uid)
    {
        fStore = store;
        fGrace = grace;
        fCaps = caps;
        fUid = uid;
        fStoreHeld = (store != nullptr);
    }

    IOReturn clientClose() override
    {
        releaseStoreClient();
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                            OSObject *, void *) override
    {
        if (!args)
            return kAksError;
        uint32_t callState = __atomic_load_n(&fCallState, __ATOMIC_ACQUIRE);
        for (;;) {
            if (callState & kCallClosing)
                return kIOReturnNotReady;
            if (__atomic_compare_exchange_n(&fCallState, &callState, callState + 2u, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                break;
            }
        }
        struct CallGuard {
            uint32_t *state;
            ~CallGuard() { __atomic_fetch_sub(state, 2u, __ATOMIC_RELEASE); }
        } callGuard{&fCallState};
        UserBagStore *const activeStore = __atomic_load_n(&this->fStore, __ATOMIC_ACQUIRE);
        if (!activeStore)
            return kIOReturnNotReady;

        IOReturn rc = kAksError;
        switch (selector) {
        case 0: case 26: case 27: case 55: case 101: case 102:
            args->scalarOutputCount = 0;
            rc = kIOReturnSuccess;
            break;
        case kSelLockDevice:
        case kSelLockDeviceNow: {
            if (!hasCap(kCapScreenLock)) {
                rc = kIOReturnNotPermitted;
                break;
            }
            const bool kbActive = keybagModeEnabled();
            KeybagSnapshot snap = kbActive ? snapshotKeybag() : KeybagSnapshot{};
            const bool useKb = kbActive && snap.initialized && snap.hasPasscode;
            if (!softScreenLockEnabled() && !useKb) {
                rc = kAksUnsupported;
                break;
            }
            if (args->scalarInputCount != 1u || !args->scalarInput || args->scalarOutputCount != 0u) {
                rc = kIOReturnBadArgument;
                break;
            }
            int32_t h = 0;
            if (!normHandle(args->scalarInput[0], h)) {
                rc = kAksError;
                break;
            }
            if (isPerUserBagHandle(h)) {
                rc = kAksNotFound;
                break;
            }
            if (h != 0 && h != -3 && h != kSystemKeychainHandle) {
                rc = kAksError;
                break;
            }
            if (useKb) {
                KeybagLockGuard guard;
                rc = static_cast<IOReturn>(gKeybag.lock());
                if (rc == kIOReturnSuccess)
                    __atomic_store_n(&gSoftDeviceLocked, 1u, __ATOMIC_RELEASE);
                break;
            }
            __atomic_store_n(&gSoftDeviceLocked, 1u, __ATOMIC_RELEASE);
            rc = kIOReturnSuccess;
            break;
        }
        case kSelUnlockDevice: {
            args->scalarOutputCount = 0;
            auto unlockAccountBag = [&]() {
                if (!hasCap(kCapScreenLock))
                    return;
                uint32_t targetUid = 0;
                if (args->scalarInputCount >= 1u && args->scalarInput) {
                    int32_t h = 0;
                    if (!normHandle(args->scalarInput[0], h))
                        return;
                    if (isPerUserBagHandle(h)) {
                        const int64_t neg = -static_cast<int64_t>(h);
                        if (neg < kMinUserUid || neg > 0x7fffffffLL)
                            return;
                        targetUid = static_cast<uint32_t>(neg);
                    } else if (h == -3 && fUid >= kMinUserUid) {
                        targetUid = fUid;
                    }
                } else if (fUid >= kMinUserUid) {
                    targetUid = fUid;
                }
                if (targetUid < kMinUserUid)
                    return;
                if (!hasCap(kCapBags) && fUid >= kMinUserUid && targetUid != fUid)
                    return;
                activeStore->setUnlocked(
                    static_cast<uint64_t>(static_cast<int64_t>(-static_cast<int32_t>(targetUid))), true);
            };
            if (keybagModeEnabled()) {
                KeybagSnapshot snap = snapshotKeybag();
                if (snap.initialized && snap.hasPasscode) {
                    FvDerBuf passBuf;
                    if (args->structureInput && args->structureInputSize > 0u) {
                        if (args->structureInputSize > kMaxPasscodeBytes) {
                            rc = kIOReturnBadArgument;
                            break;
                        }
                        rc = passBuf.alloc(args->structureInputSize);
                        if (rc != kIOReturnSuccess)
                            break;
                        memcpy(passBuf.data, args->structureInput, args->structureInputSize);
                    } else if (args->structureInputDescriptor &&
                               args->structureInputDescriptor->getLength() > 0u) {
                        rc = passBuf.readFromArgs(args, kMaxPasscodeBytes);
                        if (rc != kIOReturnSuccess)
                            break;
                    } else if (args->scalarInputCount >= 3u && args->scalarInput &&
                               args->scalarInput[1] != 0u && args->scalarInput[2] > 0u) {
                        rc = passBuf.copyinFrom(args->scalarInput[1], args->scalarInput[2], kMaxPasscodeBytes);
                        if (rc != kIOReturnSuccess)
                            break;
                    }
                    if (passBuf.len == 0u) {
                        KeybagLockGuard guard;
                        rc = gKeybag.isLocked() ? kAksNotPermitted : kIOReturnSuccess;
                        break;
                    }
                    auto cb = makeKeybagCallbacks();
                    unixnu::aks_keybag::PreparedKey prep;
                    const bool derived = unixnu::aks_keybag::KeybagEngine::derivePasscodeKey(
                        cb, passBuf.data, passBuf.len, snap.salt, snap.kdf, prep);
                    if (!derived) {
                        rc = kIOReturnBadArgument;
                        break;
                    }
                    {
                        KeybagLockGuard guard;
                        rc = static_cast<IOReturn>(gKeybag.unlockWithPrepared(prep, cb));
                    }
                    if (rc == kIOReturnSuccess) {
                        __atomic_store_n(&gSoftDeviceLocked, 0u, __ATOMIC_RELEASE);
                        // applekeystored loads the account's keybag locked; at login selector 9 alone carries the password.
                        unlockAccountBag();
                    }
                    break;
                }
            }
            if (!softScreenLockEnabled()) {
                rc = kIOReturnSuccess;
                break;
            }
            if ((args->scalarInputCount >= 3u && args->scalarInput && args->scalarInput[2] > kMaxSecretBytes) ||
                (args->structureInput && args->structureInputSize > kMaxSecretBytes) ||
                (args->structureInputDescriptor && args->structureInputDescriptor->getLength() > kMaxSecretBytes)) {
                rc = kIOReturnBadArgument;
                break;
            }
            const bool hasPasscode =
                (args->scalarInputCount >= 3u && args->scalarInput &&
                 args->scalarInput[1] != 0u && args->scalarInput[2] != 0u) ||
                (args->structureInput && args->structureInputSize > 0u) ||
                (args->structureInputDescriptor && args->structureInputDescriptor->getLength() > 0u);
            if (__atomic_load_n(&gSoftDeviceLocked, __ATOMIC_ACQUIRE) != 0u && !hasPasscode) {
                rc = kAksNotPermitted;
                break;
            }
            if (hasPasscode) {
                __atomic_store_n(&gSoftDeviceLocked, 0u, __ATOMIC_RELEASE);
                unlockAccountBag();
            }
            rc = kIOReturnSuccess;
            break;
        }
        case kSelCreateBag: {
            if (!hasCap(kCapBags)) {
                rc = kIOReturnNotPermitted;
                break;
            }
            if (args->scalarInputCount > 7u || !args->scalarOutput || args->scalarOutputCount != 1u) {
                rc = kIOReturnBadArgument;
                break;
            }
            int32_t handle = 0;
            rc = activeStore->createBag(handle);
            if (rc == kIOReturnSuccess)
                args->scalarOutput[0] = static_cast<uint64_t>(static_cast<int64_t>(handle));
            break;
        }
        case kSelSaveBag: {
            if (!hasCap(kCapBags) && !(keybagModeEnabled() && hasCap(kCapKeys))) {
                rc = kIOReturnNotPermitted;
                break;
            }
            if (args->scalarInputCount != 1u || !args->scalarInput || args->scalarOutputCount != 0u) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (keybagModeEnabled() && (isSystemBag(args->scalarInput[0]) || isSystemKeychainBag(args->scalarInput[0]))) {
                constexpr size_t kSz = unixnu::aks_keybag::kSlotSize;
                uint8_t *slotBuf = static_cast<uint8_t *>(native_aks_keybag_alloc_scratch(kSz));
                if (!slotBuf) {
                    rc = kIOReturnNoMemory;
                    break;
                }
                bool exported = false;
                {
                    KeybagLockGuard guard;
                    exported = gKeybag.exportActiveSlot(slotBuf);
                }
                rc = exported ? writeOutput(args, slotBuf, kSz) : kAksNotPermitted;
                native_aks_keybag_free_scratch(slotBuf, kSz);
                break;
            }
            if (!hasCap(kCapBags)) {
                rc = kIOReturnNotPermitted;
                break;
            }
            uint8_t blob[kUserBlobBytes];
            rc = activeStore->saveBag(args->scalarInput[0], blob);
            if (rc == kIOReturnSuccess)
                rc = writeOutput(args, blob, sizeof(blob));
            wipe(blob, sizeof(blob));
            break;
        }
        case kSelUnloadBag:
            if (!hasCap(kCapBags)) {
                rc = kIOReturnNotPermitted;
                break;
            }
            if (args->scalarInputCount != 1u || !args->scalarInput || args->scalarOutputCount != 0u) {
                rc = kIOReturnBadArgument;
                break;
            }
            rc = activeStore->unloadBag(args->scalarInput[0]);
            break;
        case kSelSetSystem:
            if (!hasCap(kCapBags)) {
                rc = kIOReturnNotPermitted;
                break;
            }
            if (args->scalarInputCount < 2u || args->scalarInputCount > 5u || !args->scalarInput ||
                args->scalarOutputCount != 0u) {
                rc = kIOReturnBadArgument;
                break;
            }
            rc = activeStore->setSystem(args->scalarInput[0], args->scalarInput[1], fUid);
            break;
        case kSelLoadBag: {
            if (!hasCap(kCapBags) && !(keybagModeEnabled() && hasCap(kCapKeys))) {
                rc = kIOReturnNotPermitted;
                break;
            }
            if (args->scalarInputCount != 0u || !args->scalarOutput || args->scalarOutputCount < 1u) {
                rc = kIOReturnBadArgument;
                break;
            }
            const size_t inSize = args->structureInputDescriptor
                                      ? args->structureInputDescriptor->getLength()
                                      : static_cast<size_t>(args->structureInputSize);
            if (keybagModeEnabled() && inSize == unixnu::aks_keybag::kSlotSize) {
                constexpr size_t kSz = unixnu::aks_keybag::kSlotSize;
                uint8_t *slotBuf = static_cast<uint8_t *>(native_aks_keybag_alloc_scratch(kSz));
                if (!slotBuf) {
                    rc = kIOReturnNoMemory;
                    break;
                }
                size_t got = 0;
                rc = readInput(args, slotBuf, kSz, got);
                if (rc == kIOReturnSuccess) {
                    if (!unixnu::aks_keybag::KeybagEngine::validateSlotBlob(slotBuf, got)) {
                        args->scalarOutputCount = 0;
                        rc = kAksNotPermitted;
                    } else {
                        args->scalarOutput[0] = kSystemHandle;
                        args->scalarOutputCount = 1;
                    }
                }
                native_aks_keybag_free_scratch(slotBuf, kSz);
                break;
            }
            if (!hasCap(kCapBags)) {
                rc = kIOReturnNotPermitted;
                break;
            }
            if (args->scalarOutputCount != 1u) {
                rc = kIOReturnBadArgument;
                break;
            }
            uint8_t blob[kUserBlobBytes];
            size_t n = 0;
            rc = readInput(args, blob, sizeof(blob), n);
            if (rc != kIOReturnSuccess)
                break;
            int32_t handle = 0;
            rc = activeStore->loadBag(blob, n, handle);
            wipe(blob, sizeof(blob));
            if (rc == kIOReturnSuccess)
                args->scalarOutput[0] = static_cast<uint64_t>(static_cast<int64_t>(handle));
            break;
        }
        case kSelUnlockBag:
            if (!hasCap(kCapBags)) {
                rc = kIOReturnNotPermitted;
                break;
            }
            if (args->scalarInputCount < 1u || args->scalarInputCount > 5u || !args->scalarInput ||
                args->scalarOutputCount != 0u) {
                rc = kIOReturnBadArgument;
                break;
            }
            rc = activeStore->setUnlocked(args->scalarInput[0], true);
            break;
        case kSelLockBag:
            if (!hasCap(kCapBags)) {
                rc = kIOReturnNotPermitted;
                break;
            }
            if (args->scalarInputCount != 1u || !args->scalarInput || args->scalarOutputCount != 0u) {
                rc = kIOReturnBadArgument;
                break;
            }
            rc = activeStore->setUnlocked(args->scalarInput[0], false);
            break;
        case kSelCacheFlow: {
            if (!hasCap(kCapState)) {
                rc = kIOReturnNotPermitted;
                break;
            }
            if (args->scalarInputCount > 0u) {
                if (!args->scalarInput) {
                    rc = kAksError;
                    break;
                }
                uint32_t uid = 0;
                int32_t canon = 0;
                bool unlocked = false;
                if (!isSystemBag(args->scalarInput[0]) &&
                    !isSystemKeychainBag(args->scalarInput[0]) &&
                    resolveUser(args->scalarInput[0], false, uid, canon, unlocked) != kIOReturnSuccess) {
                    rc = kAksError;
                    break;
                }
            }
            args->scalarOutputCount = 0;
            rc = kIOReturnSuccess;
            break;
        }
        case kSelGetSystem: {
            if (!hasCap(kCapState)) {
                rc = kIOReturnNotPermitted;
                break;
            }
            if (args->scalarOutputCount < 1u || !args->scalarOutput) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (args->scalarInputCount == 0u) {
                args->scalarOutput[0] = kSystemHandle;
                args->scalarOutputCount = 1;
                rc = kIOReturnSuccess;
                break;
            }
            if (args->scalarInputCount != 1u || !args->scalarInput) {
                rc = kIOReturnBadArgument;
                break;
            }
            int32_t req = 0;
            if (!normHandle(args->scalarInput[0], req)) {
                rc = kAksError;
                break;
            }
            if (req == 0 || (req == -3 && fUid == 0)) {
                args->scalarOutput[0] = kSystemHandle;
                args->scalarOutputCount = 1;
                rc = kIOReturnSuccess;
                break;
            }
            uint32_t targetUid = 0;
            if (req == -3 && fUid >= kMinUserUid)
                targetUid = fUid;
            else if (req >= static_cast<int32_t>(kMinUserUid))
                targetUid = static_cast<uint32_t>(req);
            else {
                rc = kAksError;
                break;
            }
            bool unlocked = false;
            bool ok = false;
            if (hasCap(kCapBags))
                ok = activeStore->queryUser(targetUid, true, unlocked);
            else if (hasCap(kCapKeys) && fUid >= kMinUserUid && targetUid == fUid)
                ok = activeStore->queryUser(targetUid, false, unlocked);
            if (!ok) {
                rc = kAksNotFound;
                break;
            }
            args->scalarOutput[0] = static_cast<uint64_t>(static_cast<int64_t>(-static_cast<int32_t>(targetUid)));
            args->scalarOutputCount = 1;
            rc = kIOReturnSuccess;
            break;
        }
        case kSelLockState: {
            if (args->scalarInputCount != 1u || !args->scalarInput || args->scalarOutputCount != 1u || !args->scalarOutput) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (isSystemBag(args->scalarInput[0]) || isSystemKeychainBag(args->scalarInput[0])) {
                uint64_t outFlags = kUnlockedSinceBoot;
                if (keybagModeEnabled()) {
                    KeybagLockGuard guard;
                    if (gKeybag.isInitialized())
                        outFlags = static_cast<uint64_t>(gKeybag.stateFlags());
                }
                args->scalarOutput[0] = outFlags;
                rc = kIOReturnSuccess;
                break;
            }
            uint32_t uid = 0;
            int32_t canon = 0;
            bool unlocked = false;
            if (resolveUser(args->scalarInput[0], false, uid, canon, unlocked) != kIOReturnSuccess) {
                rc = kAksError;
                break;
            }
            args->scalarOutput[0] = unlocked ? kUnlockedSinceBoot : kLockedState;
            rc = kIOReturnSuccess;
            break;
        }
        case kSelDeviceState:
        case kSelExtendedDeviceState: {
            if (args->scalarInputCount > 1u || args->scalarOutputCount != 0u) {
                rc = kIOReturnBadArgument;
                break;
            }
            int64_t ss = kStateFlags;
            int64_t sls = static_cast<int64_t>(aksDefaultLockState());
            int64_t sb = 0, sfa = 0, bh = 0;
            bool isSysQuery = true;
            int32_t queryHandle = 0;
            if (args->scalarInputCount == 1u) {
                if (!args->scalarInput) {
                    rc = kAksError;
                    break;
                }
                if (!isSystemBag(args->scalarInput[0]) && !isSystemKeychainBag(args->scalarInput[0])) {
                    isSysQuery = false;
                    uint32_t uid = 0;
                    int32_t canon = 0;
                    bool unlocked = false;
                    rc = resolveUser(args->scalarInput[0], false, uid, canon, unlocked);
                    if (rc != kIOReturnSuccess)
                        break;
                    sls = unlocked ? kUnlockedState : kLockedState;
                    bh = canon;
                } else {
                    (void)normHandle(args->scalarInput[0], queryHandle);
                }
            }
            if (isSysQuery) {
                if (keybagModeEnabled()) {
                    auto cb = makeKeybagCallbacks();
                    KeybagLockGuard guard;
                    if (gKeybag.isInitialized()) {
                        ss = static_cast<int64_t>(gKeybag.stateFlags());
                        sls = static_cast<int64_t>(gKeybag.lockState());
                        sfa = static_cast<int64_t>(gKeybag.failedAttempts());
                        sb = static_cast<int64_t>(gKeybag.blockedRemainingSec(cb));
                    }
                }
                uint32_t sepFailed = static_cast<uint32_t>(sfa);
                uint32_t sepBackoff = static_cast<uint32_t>(sb);
                querySepLiveState(queryHandle, sepFailed, sepBackoff);
                sfa = static_cast<int64_t>(sepFailed);
                sb = static_cast<int64_t>(sepBackoff);
            }
            uint8_t der[160];
            size_t n = encodeDeviceState(der, sizeof(der), ss, sls, sb, sfa, bh);
            rc = n ? writeOutput(args, der, n) : kIOReturnNoSpace;
            break;
        }
        case kSelWrapKey:
            rc = hasCap(kCapKeys) ? wrapKey(args) : kIOReturnNotPermitted;
            break;
        case kSelUnwrapKey:
            rc = hasCap(kCapKeys) ? unwrapKey(args) : kIOReturnNotPermitted;
            break;
        case kSelBagUuid:
            rc = (hasCap(kCapState) || hasCap(kCapBagUuid)) ? bagUuid(args) : kIOReturnNotPermitted;
            break;
        case kSelSetConfiguration:
            rc = setConfiguration(args);
            break;
        case kSelGetConfiguration: {
            if (args->scalarInputCount > 1u || args->scalarOutputCount != 0u ||
                (args->scalarInputCount == 1u && !args->scalarInput)) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (args->scalarInputCount == 1u &&
                !isSystemBag(args->scalarInput[0]) &&
                !isSystemKeychainBag(args->scalarInput[0])) {
                int32_t h = 0;
                if (!normHandle(args->scalarInput[0], h)) {
                    rc = kAksError;
                    break;
                }
                rc = h < -3 ? kAksNotFound : kAksError;
                break;
            }
            uint8_t key[kSha256Bytes], guuid[kSha256Bytes]{}, uuuid[kSha256Bytes]{};
            const uint8_t *gp = nullptr, *up = nullptr;
            if (deviceKey(key)) {
                const uint8_t gl = 'G', ul = 'U';
                Sha256 hg, hu;
                hg.update(key, sizeof(key));
                hg.update(&gl, 1);
                hg.final(guuid);
                hu.update(key, sizeof(key));
                hu.update(&ul, 1);
                hu.final(uuuid);
                wipe(key, sizeof(key));
                gp = guuid;
                up = uuuid;
            }
            const int64_t gracePeriod = fGrace ? fGrace->read() : 0;
            uint8_t der[192];
            size_t n = encodeConfig(der, sizeof(der), gp, up, gracePeriod);
            if (gp) {
                wipe(guuid, sizeof(guuid));
                wipe(uuuid, sizeof(uuuid));
            }
            rc = n ? writeOutput(args, der, n) : kIOReturnNoSpace;
            break;
        }
        case kSelGeneration: {
            if (!hasCap(kCapState)) {
                rc = kIOReturnNotPermitted;
                break;
            }
            if (args->scalarInputCount != 2u || !args->scalarInput || !args->scalarOutput || args->scalarOutputCount != 1u) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (!isSystemBag(args->scalarInput[0])) {
                uint32_t uid = 0;
                int32_t canon = 0;
                bool unlocked = false;
                if (resolveUser(args->scalarInput[0], false, uid, canon, unlocked) != kIOReturnSuccess) {
                    rc = kAksError;
                    break;
                }
            }
            args->scalarOutput[0] = 0;
            rc = kIOReturnSuccess;
            break;
        }
        case kSelChangeSecret: {
            if (!keybagModeEnabled()) {
                rc = kAksUnsupported;
                break;
            }
            if (!hasCap(kCapKeys) && !hasCap(kCapBags)) {
                rc = kIOReturnNotPermitted;
                break;
            }
            if (args->scalarInputCount != 12u || !args->scalarInput ||
                args->scalarOutputCount < 1u || !args->scalarOutput) {
                rc = kIOReturnBadArgument;
                break;
            }
            int32_t h = 0;
            if (!normHandle(args->scalarInput[0], h)) {
                rc = kAksError;
                break;
            }
            if (isPerUserBagHandle(h)) {
                rc = kAksNotFound;
                break;
            }
            if (args->scalarInput[8] != 0u) {
                rc = kAksUnsupported;
                break;
            }
            const int64_t oldLenSigned = static_cast<int64_t>(args->scalarInput[4]);
            const int64_t newLenSigned = static_cast<int64_t>(args->scalarInput[6]);
            if (oldLenSigned < 0 || oldLenSigned > static_cast<int64_t>(kMaxPasscodeBytes) ||
                newLenSigned < 0 || newLenSigned > static_cast<int64_t>(kMaxPasscodeBytes)) {
                rc = kIOReturnBadArgument;
                break;
            }
            const size_t oldLen = static_cast<size_t>(oldLenSigned);
            const size_t newLen = static_cast<size_t>(newLenSigned);
            // Keep passcode buffers off the 16 KiB kernel stack (passcode update goes down into VFS).
            constexpr size_t kBufBytes = kMaxPasscodeBytes * 2u;
            uint8_t *passBuf = static_cast<uint8_t *>(ksAllocData(kBufBytes));
            if (!passBuf) {
                args->scalarOutputCount = 0;
                rc = kIOReturnNoMemory;
                break;
            }
            memset(passBuf, 0, kBufBytes);
            uint8_t *oldBuf = passBuf;
            uint8_t *newBuf = passBuf + kMaxPasscodeBytes;
            bool copyOk = true;
            if (oldLen > 0u) {
                if (args->scalarInput[3] == 0u ||
                    native_aks_keybag_copyin(args->scalarInput[3], oldBuf, oldLen) != 0)
                    copyOk = false;
            }
            if (copyOk && newLen > 0u) {
                if (args->scalarInput[5] == 0u ||
                    native_aks_keybag_copyin(args->scalarInput[5], newBuf, newLen) != 0)
                    copyOk = false;
            }
            if (!copyOk) {
                wipe(passBuf, kBufBytes);
                ksFreeData(passBuf, kBufBytes);
                args->scalarOutputCount = 0;
                rc = kIOReturnBadArgument;
                break;
            }
            if (newLen == 0u) {
                rc = static_cast<IOReturn>(native_aks_remove_passcode_kernel(oldBuf, oldLen));
            } else {
                rc = static_cast<IOReturn>(native_aks_set_passcode_kernel(
                    oldBuf, oldLen, newBuf, newLen, unixnu::aks_keybag::kKdfArgon2id));
            }
            wipe(passBuf, kBufBytes);
            ksFreeData(passBuf, kBufBytes);
            if (rc == kIOReturnSuccess) {
                args->scalarOutput[0] = 0;
                args->scalarOutputCount = 1;
            } else {
                args->scalarOutputCount = 0;
            }
            break;
        }
        case kSelVerifyPassword:
            rc = verifyPasswordCall(args);
            break;
        case kSelStashCreate: {
            if (!keybagModeEnabled()) {
                rc = kAksUnsupported;
                break;
            }
            if (args->scalarInputCount != 2u || !args->scalarInput ||
                args->scalarOutputCount < 1u || !args->scalarOutput) {
                rc = kIOReturnBadArgument;
                break;
            }
            int32_t h = 0;
            if (!normHandle(args->scalarInput[0], h)) {
                args->scalarOutputCount = 0;
                rc = kAksError;
                break;
            }
            if (isPerUserBagHandle(h)) {
                args->scalarOutputCount = 0;
                rc = kAksNotFound;
                break;
            }
            KeybagLockGuard guard;
            if (!gKeybag.isInitialized() || gKeybag.isCorrupted()) {
                args->scalarOutputCount = 0;
                rc = kAksNotPermitted;
                break;
            }
            args->scalarOutput[0] = gKeybag.isLocked() ? 0u : 1u;
            args->scalarOutputCount = 1;
            rc = kIOReturnSuccess;
            break;
        }
        case kSelRefKey:
            rc = refKeyCall(args);
            break;
        case kSelRemotePeerGetState:
            args->scalarOutputCount = 0;
            rc = kIOReturnNotReady;
            break;
        case kSelFvNewVek:
            rc = fvNewVek(args);
            break;
        case kSelFvVerify:
            rc = fvVerify(args);
            break;
        case kSelFvNewKek:
            rc = fvNewKek(args);
            break;
        case kSelFvRewrap:
            rc = fvRewrap(args);
            break;
        case kSelFvGetSize:
            rc = fvGetSize(args);
            break;
        case kSelFvSetProtection:
            rc = fvSetProtection(args);
            break;
        case kSelFvGetBlobState:
            rc = fvGetBlobState(args);
            break;
        case kSelChangeSecretEpilogue:
        case kSelChangeSecretEpilogueIos:
            if (!keybagModeEnabled()) {
                rc = kAksUnsupported;
                break;
            }
            args->scalarOutputCount = 0;
            {
                KeybagLockGuard guard;
                rc = (gKeybag.isInitialized() && !gKeybag.isCorrupted()) ? kIOReturnSuccess : kAksNotPermitted;
            }
            break;
        case kSelSeSupportInRm:
            if (!keybagModeEnabled()) {
                rc = kAksUnsupported;
                break;
            }
            args->scalarOutputCount = 0;
            rc = kIOReturnSuccess;
            break;
        case kSelSeSupportInRmIsSet:
            if (!keybagModeEnabled()) {
                rc = kAksUnsupported;
                break;
            }
            if (!args->scalarOutput || args->scalarOutputCount < 1u) {
                rc = kIOReturnBadArgument;
                break;
            }
            args->scalarOutput[0] = 0;
            args->scalarOutputCount = 1;
            rc = kIOReturnSuccess;
            break;
        case kSelMementoGetState:
        case kSelGetInternalState: {
            const bool allowed = (selector == kSelGetInternalState && hasCap(kCapInfo)) ||
                                 keybagModeEnabled() || sepModeEnabled() >= 3u;
            if (!allowed) {
                rc = kAksUnsupported;
                break;
            }
            if (args->scalarInputCount > 1u || args->scalarOutputCount != 0u ||
                (args->scalarInputCount == 1u && !args->scalarInput)) {
                rc = kIOReturnBadArgument;
                break;
            }
            int32_t queryHandle = 0;
            if (args->scalarInputCount == 1u) {
                if (!normHandle(args->scalarInput[0], queryHandle)) {
                    rc = kAksError;
                    break;
                }
                if (isPerUserBagHandle(queryHandle)) {
                    rc = kAksNotFound;
                    break;
                }
            }
            int64_t ss = kStateFlags;
            int64_t sls = static_cast<int64_t>(aksDefaultLockState());
            uint32_t sfa = 0, sb = 0;
            if (keybagModeEnabled()) {
                auto cb = makeKeybagCallbacks();
                KeybagLockGuard guard;
                if (gKeybag.isInitialized()) {
                    ss = static_cast<int64_t>(gKeybag.stateFlags());
                    sls = static_cast<int64_t>(gKeybag.lockState());
                    sfa = gKeybag.failedAttempts();
                    sb = gKeybag.blockedRemainingSec(cb);
                }
            }
            querySepLiveState(queryHandle, sfa, sb);
            uint8_t key[32], uuuid[32]{};
            const uint8_t *up = nullptr;
            if (deviceKey(key)) {
                const uint8_t ul = 'U';
                Sha256 hu;
                hu.update(key, 32);
                hu.update(&ul, 1);
                hu.final(uuuid);
                wipe(key, sizeof(key));
                up = uuuid;
            }
            uint8_t der[384];
            size_t n = encodeInternalState(der, sizeof(der), ss, sls, sb, sfa, up);
            if (up)
                wipe(uuuid, sizeof(uuuid));
            rc = n ? writeOutput(args, der, n) : kIOReturnNoSpace;
            break;
        }
        case kSelSystemCapability:
            if (args->scalarInputCount != 0 || args->structureInputSize != 0 || args->structureInputDescriptor) {
                rc = kIOReturnBadArgument;
                break;
            }
            args->scalarOutputCount = 0;
            args->structureOutputSize = 0;
            args->structureOutputDescriptorSize = 0;
            rc = kIOReturnSuccess;
            break;
        default:
            rc = kAksError;
            break;
        }
#ifndef MUYU_KEYSTORE_HOST_TEST
        if (rc != kIOReturnSuccess && &minimal_sep_aks_audit_kernel)
            minimal_sep_aks_audit_kernel(selector, static_cast<int32_t>(rc));
#endif
        return rc;
    }
};
OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient)

class AppleKeyStore final : public IOService {
    OSDeclareDefaultStructors(AppleKeyStore)
    UserBagStore fStore;
    GracePeriodStore fGrace;

    IOReturn open(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out)
    {
        if (out)
            *out = nullptr;
        if (!out || !task || !fStore.ready())
            return kIOReturnNotReady;
        const bool isAdmin =
            IOUserClient::clientHasPrivilege(security, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
        const bool authModeActive = keybagModeEnabled() || (sepModeEnabled() >= 3u);
        uint32_t caps = 0;
        for (const ClientRule &rule : kClientPolicy) {
            if (rule.requireAuthMode && !authModeActive)
                continue;
            if (rule.requireAdmin && !isAdmin)
                continue;
            if (!hasEntitlement(task, rule.entitlement))
                continue;
            if (rule.requiredAlso && !hasEntitlement(task, rule.requiredAlso))
                continue;
            caps |= rule.caps;
        }
        if (!caps)
            return kIOReturnNotReady;
#ifndef MUYU_KEYSTORE_HOST_TEST
        // Safe outside UserBagStore::fLock and KeybagLockGuard; no-op unless aks-keybag=1 and Data is mounted.
        native_aks_keybag_try_load();
#endif
        if (!fStore.acquireClient())
            return kIOReturnNotReady;
        AppleKeyStoreUserClient *client = new AppleKeyStoreUserClient;
        if (!client) {
            fStore.releaseClient();
            return kIOReturnNoMemory;
        }
        client->configure(&fStore, &fGrace, caps, static_cast<uint32_t>(kauth_getuid()));
        if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
            client->release();
            return kIOReturnError;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        *out = client;
        return kIOReturnSuccess;
    }

public:
    bool start(IOService *provider) override
    {
        if (!IOService::start(provider) || !fStore.init())
            return false;
        if (!fGrace.init()) {
            fStore.destroy();
            fStore.freeLock();
            IOService::stop(provider);
            return false;
        }
#ifndef MUYU_KEYSTORE_HOST_TEST
        if (&muyu_fp_publish_platform_properties)
            muyu_fp_publish_platform_properties();
#endif
        setName("Native keystore state service");
        if (!setProperty("NativeKeyStoreEvents", true) || !setProperty("KeyOperationsAvailable", true)) {
            fStore.destroy();
            fStore.freeLock();
            fGrace.destroy();
            IOService::stop(provider);
            return false;
        }
        registerService();
        return true;
    }

    void stop(IOService *provider) override
    {
        fStore.destroy();
        IOService::stop(provider);
    }

    void free() override
    {
        fStore.destroy();
        fStore.freeLock();
        fGrace.destroy();
        IOService::free();
    }

    IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
    {
        return open(t, s, type, p, out);
    }

    IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override
    {
        return open(t, s, type, nullptr, out);
    }
};
OSDefineMetaClassAndStructors(AppleKeyStore, IOService)

#ifdef MUYU_KEYSTORE_HOST_TEST
namespace {
std::mutex gHostKeybagMutex;
}

extern "C" int native_aks_keybag_enabled(void) { return gHostAks.keybagEnabled; }
extern "C" int native_aks_passcode_reset(void) { return gHostAks.passcodeReset; }
extern "C" void native_aks_keybag_lock(void) { gHostKeybagMutex.lock(); }
extern "C" void native_aks_keybag_unlock(void) { gHostKeybagMutex.unlock(); }
extern "C" int native_aks_keybag_copyin(uint64_t uaddr, void *dst, size_t len)
{
    if (len == 0)
        return 0;
    if (!dst || !gHostAks.copyinFn)
        return 14;
    return gHostAks.copyinFn(uaddr, dst, len);
}
extern "C" uint64_t native_aks_keybag_now_seconds(void) { return gHostAks.nowSeconds; }
extern "C" void *native_aks_keybag_alloc_scratch(size_t bytes)
{
    if (!bytes || bytes > (32u * 1024u * 1024u))
        return nullptr;
    return std::calloc(1, bytes);
}
extern "C" void native_aks_keybag_free_scratch(void *ptr, size_t bytes)
{
    if (!ptr)
        return;
    if (bytes)
        erhai_aks::wipe(ptr, bytes);
    std::free(ptr);
}
extern "C" bool native_aks_keybag_write_slot(uint32_t slotIndex, const uint8_t slotData[4096])
{
    if (!gHostAks.writeSlotFn || !slotData || slotIndex > 1u)
        return false;
    return gHostAks.writeSlotFn(slotIndex, slotData);
}
#else
namespace {
IOLock *volatile gMuyuKeybagLock = nullptr;
volatile uint32_t gMuyuKeybagLoadState = 0;  // 0=unloaded, 1=loading, 2=loaded, 3=failed

IOLock *muyuKeybagLockGet()
{
    IOLock *lk = __atomic_load_n(&gMuyuKeybagLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        IOLock *created = IOLockAlloc();
        if (!created)
            return nullptr;
        IOLock *expected = nullptr;
        if (__atomic_compare_exchange_n(&gMuyuKeybagLock, &expected, created, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            lk = created;
        } else {
            IOLockFree(created);
            lk = expected;
        }
    }
    return lk;
}
}  // namespace

extern "C" int native_aks_keybag_enabled(void)
{
    static int cached = -2;
    if (cached == -2) {
        int mode = 0;
        unsigned value = 0;
        if (PE_parse_boot_argn("aks-keybag", &value, sizeof(value)))
            mode = (value != 0) ? 1 : 0;
        cached = mode;
    }
    return cached;
}

extern "C" int native_aks_passcode_reset(void)
{
    static int cached = -2;
    if (cached == -2) {
        int mode = 0;
        unsigned value = 0;
        if (PE_parse_boot_argn("passcode-reset", &value, sizeof(value)))
            mode = (value != 0) ? 1 : 0;
        cached = mode;
    }
    return cached;
}

extern "C" void native_aks_keybag_lock(void)
{
    if (IOLock *lk = muyuKeybagLockGet())
        IOLockLock(lk);
}

extern "C" void native_aks_keybag_unlock(void)
{
    if (IOLock *lk = __atomic_load_n(&gMuyuKeybagLock, __ATOMIC_ACQUIRE))
        IOLockUnlock(lk);
}

extern "C" int native_aks_keybag_copyin(uint64_t uaddr, void *dst, size_t len)
{
    if (len == 0)
        return 0;
    if (!dst || !&muyu_xnu_copyin)
        return 14;  // EFAULT
    return muyu_xnu_copyin(uaddr, dst, len);
}

extern "C" uint64_t native_aks_keybag_now_seconds(void)
{
    clock_sec_t sec = 0;
    clock_nsec_t nsec = 0;
    clock_get_system_nanotime(&sec, &nsec);
    return static_cast<uint64_t>(sec);
}

extern "C" void *native_aks_keybag_alloc_scratch(size_t bytes)
{
    if (!bytes || bytes > (32u * 1024u * 1024u))
        return nullptr;
    return IOMallocZero(bytes);
}

extern "C" void native_aks_keybag_free_scratch(void *ptr, size_t bytes)
{
    if (!ptr)
        return;
    if (bytes)
        erhai_aks::wipe(ptr, bytes);
    IOFree(ptr, bytes);
}

// Durable dual-slot write via NativeKeyStoreKeybagFile.h (VNODE_LOOKUP_NOFOLLOW_ANY + F_FULLFSYNC).
extern "C" bool native_aks_keybag_write_slot(uint32_t slotIndex, const uint8_t slotData[4096])
{
    if (native_aks_keybag_enabled() <= 0 || !muyuDataReady() || muyuDataReadOnly() ||
        !slotData || slotIndex > 1u)
        return false;
    return unixnu::aks_keybag_file::writeSlot(native_owner_data_device, slotIndex, slotData) == 0;
}

extern "C" void native_aks_keybag_try_load(void)
{
    if (__atomic_load_n(&gMuyuKeybagLoadState, __ATOMIC_ACQUIRE) != 0u)
        return;
    if (native_aks_keybag_enabled() <= 0 || !muyuDataReady())
        return;
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gMuyuKeybagLoadState, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    // Heap-allocate the 8 KiB dual-slot image (never put 8 KiB on kernel stack).
    constexpr size_t kDual = unixnu::aks_keybag::kDualSlotBytes;
    uint8_t *buf = static_cast<uint8_t *>(native_aks_keybag_alloc_scratch(kDual));
    if (!buf) {
        __atomic_store_n(&gMuyuKeybagLoadState, 0u, __ATOMIC_RELEASE);
        return;
    }
    const int err = unixnu::aks_keybag_file::loadDualSlots(native_owner_data_device, buf);
    if (err == 0 || err == ENOENT) {
        (void)native_aks_keybag_load_slots(buf, buf + unixnu::aks_keybag::kSlotSize);
        __atomic_store_n(&gMuyuKeybagLoadState, 2u, __ATOMIC_RELEASE);
    } else {
        // Any non-ENOENT error (symlink/hardlink/bad perms/device/truncation) fails closed.
        __atomic_store_n(&gMuyuKeybagLoadState, 3u, __ATOMIC_RELEASE);
    }
    native_aks_keybag_free_scratch(buf, kDual);
}
#endif
