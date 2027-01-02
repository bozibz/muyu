// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room non-encrypting passcode and RFC 3394 keychain keybag engine for AppleKeyStoreState.
//
// Shared single-source-of-truth between the XNU kernel driver (NativeKeyStoreEvents.cpp) and
// host unit tests. Pure-integer freestanding C++17 (no STL, no exceptions, no FP/NEON).
//
// Design properties:
//   - No filesystem encryption: protects per-class keychain keys without locking /private/var.
//   - Dual-slot 4 KiB persistence with monotonic generation and SHA-256 integrity digest;
//     torn single-slot writes roll back to the intact previous slot; dual corruption fails closed.
//   - Lossless passwordless default (sls=3, ss=6 in keybag mode); legacy wrap/unwrap blobs remain
//     readable even after a passcode is enabled.
//   - Lock-free KDF preparation (Argon2id v1.3 primary, PBKDF2-HMAC-SHA-256 fallback) so locks
//     are never held during slow key derivation.
//   - Strict backoff schedule (1-4: 0s, 5: 60s, 6: 300s, 7-8: 900s, 9+: 3600s); never wipes data.
//   - Bag wrap/unwrap never returns 0xe007c008 (reserved strictly for passcode backoff).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "NativeKeyStoreCrypto.h"

namespace unixnu::aks_keybag {

// IOReturn / MobileKeyBag / securityd status contract.
constexpr int32_t kStatusSuccess = 0;
constexpr int32_t kStatusError = static_cast<int32_t>(0xe00002bc);          // decode / integrity failure
constexpr int32_t kStatusNoMemory = static_cast<int32_t>(0xe00002bd);
constexpr int32_t kStatusNoSpace = static_cast<int32_t>(0xe00002bf);
constexpr int32_t kStatusBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kStatusUnsupported = static_cast<int32_t>(0xe00002c7);
constexpr int32_t kStatusWrongPasscode = static_cast<int32_t>(0xe00002ce);  // kIOReturnNotReadable
constexpr int32_t kStatusNotPermitted = static_cast<int32_t>(0xe00002e2);   // locked / dual-slot corrupt
constexpr int32_t kStatusNotFound = static_cast<int32_t>(0xe00002f0);       // missing class / no passcode
constexpr int32_t kStatusBlocked = static_cast<int32_t>(0xe007c008u);       // backoff active (passcode ops only)

// Device state flags ("ss" and selector 7) and lock state ("sls").
constexpr uint32_t kStateLocked = 0x1u;
constexpr uint32_t kStateNoPasscode = 0x2u;
constexpr uint32_t kStateUnlockedSinceBoot = 0x4u;

constexpr uint32_t kLockUnlocked = 0u;
constexpr uint32_t kLockLocked = 1u;
constexpr uint32_t kLockDisabled = 3u;  // no passcode set

// Protection classes (AppleKeyStore numeric class IDs 6..12 mapped onto 5 internal slots).
enum ClassIndex : uint32_t {
    kIdxA = 0,  // Complete (6) - unavailable while locked
    kIdxB = 1,  // CompleteUnlessOpen (7) - unwrap denied while locked
    kIdxC = 2,  // AfterFirstUnlock (8) - unlocked after first unlock since boot
    kIdxD = 3,  // Always (9) - always unlocked once loaded
    kIdxP = 4,  // WhenPasscodeSetThisDeviceOnly (12) - requires passcode, locked when locked
    kNumClasses = 5,
};

constexpr uint32_t kKeyClassA = 6u;
constexpr uint32_t kKeyClassB = 7u;
constexpr uint32_t kKeyClassC = 8u;
constexpr uint32_t kKeyClassD = 9u;
constexpr uint32_t kKeyClassAkpu = 12u;

// Disk slot geometry (2 x 4 KiB = 8 KiB).
constexpr uint32_t kSlotMagic = 0x424b5855u;  // 'UXKB' LE
constexpr uint32_t kSlotVersion = 1u;
constexpr size_t kSlotSize = 4096u;
constexpr size_t kDualSlotBytes = kSlotSize * 2u;
constexpr uint32_t kSlotFlagHasPasscode = 0x1u;
constexpr uint32_t kSlotFlagHasOwnership = 0x2u;

// KDF identifiers stored in on-disk slot.
constexpr uint32_t kKdfNone = 0u;
constexpr uint32_t kKdfArgon2id = 1u;
constexpr uint32_t kKdfPbkdf2Sha256 = 2u;

constexpr uint32_t kDefaultPbkdf2Iterations = 100000u;
constexpr size_t kMaxPasscodeBytes = 1024u;
constexpr size_t kKeyBytes = 32u;
constexpr size_t kWrappedKeyBytes = 40u;  // RFC 3394 over 32-byte key
constexpr size_t kSaltBytes = 32u;
constexpr size_t kVerifierBytes = 32u;

// Wrapped key envelope emitted by wrapKey() when keybag passcode mode is active.
constexpr uint32_t kWrapMagic = 0x574b5855u;  // 'UXKW' LE
constexpr uint8_t kWrapVersion = 1u;
constexpr size_t kWrapHeaderBytes = 8u;       // magic(4) + ver(1) + class(1) + reserved(2)
constexpr size_t kWrapMaxPlainBytes = 256u;
constexpr size_t kWrapMaxBlobBytes = kWrapHeaderBytes + 8u + 8u + kWrapMaxPlainBytes;  // hdr + KW_IV + len_block(8) + max

// Sync policy classification for F_FULLFSYNC fallback.
enum class SyncPolicy {
    FullOk,
    FallbackFsync,
    Error,
};

inline SyncPolicy classifySyncError(int err) {
    if (err == 0) return SyncPolicy::FullOk;
    if (err == 22 /*EINVAL*/ || err == 25 /*ENOTTY*/ || err == 45 /*ENOTSUP*/) {
        return SyncPolicy::FallbackFsync;
    }
    return SyncPolicy::Error;
}

inline uint32_t backoffSecondsForFailures(uint32_t failures) {
    if (failures <= 4u) return 0u;
    if (failures == 5u) return 60u;
    if (failures == 6u) return 300u;
    if (failures <= 8u) return 900u;
    return 3600u;
}

inline bool mapProtectionClass(uint32_t rawClass, ClassIndex &outIdx) {
    switch (rawClass) {
    case 6u:  case 1u:  outIdx = kIdxA; return true;  // Complete (ak / aku)
    case 7u:  case 2u:  outIdx = kIdxB; return true;  // CompleteUnlessOpen (ck / cku)
    case 8u:  case 3u:  outIdx = kIdxC; return true;  // AfterFirstUnlock (dk / dku)
    case 9u:  case 4u:  case 5u: outIdx = kIdxD; return true;  // Always
    case 12u: outIdx = kIdxP; return true;            // WhenPasscodeSetThisDeviceOnly (akpu)
    default:  return false;
    }
}

struct KdfParams {
    uint32_t id = kKdfArgon2id;
    uint32_t passes = aks_crypto::kArgon2DefaultPasses;
    uint32_t memKiB = aks_crypto::kArgon2DefaultMemKiB;
    uint32_t pbkdf2Iters = kDefaultPbkdf2Iterations;
};

struct KeybagCallbacks {
    void *ctx = nullptr;
    bool (*randomBytes)(void *ctx, uint8_t *dst, size_t len) = nullptr;
    bool (*deviceKey)(void *ctx, uint8_t keyOut[32]) = nullptr;
    uint64_t (*nowSeconds)(void *ctx) = nullptr;
    void *(*allocScratch)(void *ctx, size_t bytes) = nullptr;
    void (*freeScratch)(void *ctx, void *ptr, size_t bytes) = nullptr;
    // Persists exactly kSlotSize bytes at byte offset (slotIndex * kSlotSize).
    // Must perform full durability barrier before returning true.
    bool (*writeSlot)(void *ctx, uint32_t slotIndex, const uint8_t slotData[kSlotSize]) = nullptr;
};

// Serialized 4 KiB slot layout (all integers little-endian; SHA-256 covers bytes [0..4063]).
struct SlotOffsets {
    static constexpr size_t kMagic = 0;
    static constexpr size_t kVersion = 4;
    static constexpr size_t kFlags = 8;
    static constexpr size_t kKdfId = 12;
    static constexpr size_t kGeneration = 16;
    static constexpr size_t kKdfPasses = 24;
    static constexpr size_t kKdfMemKiB = 28;
    static constexpr size_t kPbkdf2Iters = 32;
    static constexpr size_t kFailedAttempts = 36;
    static constexpr size_t kBlockedUntilSec = 40;
    static constexpr size_t kSalt = 48;            // 32 B
    static constexpr size_t kWrappedMaster = 80;   // 40 B
    static constexpr size_t kWrappedClass = 120;   // 5 * 40 = 200 B
    static constexpr size_t kOwnershipTag = 320;   // 32 B
    static constexpr size_t kDigestOffset = kSlotSize - 32u;  // 4064..4095
};

struct SlotImage {
    uint32_t flags = 0;
    uint32_t kdfId = kKdfNone;
    uint64_t generation = 0;
    uint32_t kdfPasses = 0;
    uint32_t kdfMemKiB = 0;
    uint32_t pbkdf2Iters = 0;
    uint32_t failedAttempts = 0;
    uint64_t blockedUntilSec = 0;
    uint8_t salt[kSaltBytes] = {};
    uint8_t wrappedMaster[kWrappedKeyBytes] = {};
    uint8_t wrappedClass[kNumClasses][kWrappedKeyBytes] = {};
    uint8_t ownershipTag[kVerifierBytes] = {};

    void clear() {
        aks_crypto::wipeMemory(this, sizeof *this);
    }

    void encode(uint8_t out[kSlotSize]) const {
        memset(out, 0, kSlotSize);
        aks_crypto::storeLe32(out + SlotOffsets::kMagic, kSlotMagic);
        aks_crypto::storeLe32(out + SlotOffsets::kVersion, kSlotVersion);
        aks_crypto::storeLe32(out + SlotOffsets::kFlags, flags);
        aks_crypto::storeLe32(out + SlotOffsets::kKdfId, kdfId);
        aks_crypto::storeLe64(out + SlotOffsets::kGeneration, generation);
        aks_crypto::storeLe32(out + SlotOffsets::kKdfPasses, kdfPasses);
        aks_crypto::storeLe32(out + SlotOffsets::kKdfMemKiB, kdfMemKiB);
        aks_crypto::storeLe32(out + SlotOffsets::kPbkdf2Iters, pbkdf2Iters);
        aks_crypto::storeLe32(out + SlotOffsets::kFailedAttempts, failedAttempts);
        aks_crypto::storeLe64(out + SlotOffsets::kBlockedUntilSec, blockedUntilSec);
        memcpy(out + SlotOffsets::kSalt, salt, kSaltBytes);
        memcpy(out + SlotOffsets::kWrappedMaster, wrappedMaster, kWrappedKeyBytes);
        memcpy(out + SlotOffsets::kWrappedClass, wrappedClass, sizeof wrappedClass);
        memcpy(out + SlotOffsets::kOwnershipTag, ownershipTag, kVerifierBytes);
        uint8_t digest[32];
        aks_crypto::sha256(out, SlotOffsets::kDigestOffset, digest);
        memcpy(out + SlotOffsets::kDigestOffset, digest, 32);
        aks_crypto::wipeMemory(digest, sizeof digest);
    }

    bool decode(const uint8_t in[kSlotSize]) {
        clear();
        if (!in) return false;
        uint8_t digest[32];
        aks_crypto::sha256(in, SlotOffsets::kDigestOffset, digest);
        const bool digestOk = aks_crypto::ctEqual(digest, in + SlotOffsets::kDigestOffset, 32);
        aks_crypto::wipeMemory(digest, sizeof digest);
        if (!digestOk) return false;
        if (aks_crypto::loadLe32(in + SlotOffsets::kMagic) != kSlotMagic) return false;
        if (aks_crypto::loadLe32(in + SlotOffsets::kVersion) != kSlotVersion) return false;
        flags = aks_crypto::loadLe32(in + SlotOffsets::kFlags);
        kdfId = aks_crypto::loadLe32(in + SlotOffsets::kKdfId);
        generation = aks_crypto::loadLe64(in + SlotOffsets::kGeneration);
        kdfPasses = aks_crypto::loadLe32(in + SlotOffsets::kKdfPasses);
        kdfMemKiB = aks_crypto::loadLe32(in + SlotOffsets::kKdfMemKiB);
        pbkdf2Iters = aks_crypto::loadLe32(in + SlotOffsets::kPbkdf2Iters);
        failedAttempts = aks_crypto::loadLe32(in + SlotOffsets::kFailedAttempts);
        blockedUntilSec = aks_crypto::loadLe64(in + SlotOffsets::kBlockedUntilSec);
        if (generation == 0u) return false;
        memcpy(salt, in + SlotOffsets::kSalt, kSaltBytes);
        memcpy(wrappedMaster, in + SlotOffsets::kWrappedMaster, kWrappedKeyBytes);
        memcpy(wrappedClass, in + SlotOffsets::kWrappedClass, sizeof wrappedClass);
        memcpy(ownershipTag, in + SlotOffsets::kOwnershipTag, kVerifierBytes);
        return true;
    }
};

// Staged lock-free passcode derivation bundle for two-phase change/set/unlock.
struct PreparedKey {
    bool valid = false;
    uint32_t kdfId = kKdfNone;
    uint32_t passes = 0;
    uint32_t memKiB = 0;
    uint32_t pbkdf2Iters = 0;
    uint8_t salt[kSaltBytes] = {};
    uint8_t kek[kKeyBytes] = {};

    void clear() {
        aks_crypto::wipeMemory(this, sizeof *this);
    }
    ~PreparedKey() { clear(); }
};

class KeybagEngine {
    bool initialized_ = false;
    bool corrupted_ = false;
    bool hasPasscode_ = false;
    bool hasOwnership_ = false;
    bool locked_ = false;
    bool unlockedSinceBoot_ = true;
    bool classLoaded_[kNumClasses] = {};
    uint32_t activeSlot_ = 0;
    uint64_t generation_ = 0;
    uint32_t failedAttempts_ = 0;
    uint64_t blockedUntilSec_ = 0;
    SlotImage slot_ = {};
    uint8_t masterKey_[kKeyBytes] = {};
    uint8_t classKey_[kNumClasses][kKeyBytes] = {};

    static bool isAllZero(const uint8_t *p, size_t n) {
        uint8_t acc = 0;
        for (size_t i = 0; i < n; ++i) acc |= p[i];
        return acc == 0;
    }

    static void deriveKekFromDevice(const KeybagCallbacks &cb, uint8_t out[kKeyBytes]) {
        uint8_t dk[kKeyBytes] = {};
        if (cb.deviceKey && cb.deviceKey(cb.ctx, dk)) {
            static const char domain[] = "UniXNU Keybag Device KEK v1";
            aks_crypto::Sha256 h;
            h.update(domain, sizeof domain - 1);
            h.update(dk, sizeof dk);
            h.final(out);
            aks_crypto::wipeMemory(dk, sizeof dk);
        } else {
            memset(out, 0, kKeyBytes);
        }
    }

    static bool deriveCompositeKek(const KeybagCallbacks &cb, const uint8_t passKek[kKeyBytes],
                                   uint8_t out[kKeyBytes]) {
        uint8_t dk[kKeyBytes] = {};
        if (!cb.deviceKey || !cb.deviceKey(cb.ctx, dk)) return false;
        static const char domain[] = "UniXNU Keybag Passcode KEK v1";
        aks_crypto::Sha256 h;
        h.update(domain, sizeof domain - 1);
        h.update(dk, sizeof dk);
        h.update(passKek, kKeyBytes);
        h.final(out);
        aks_crypto::wipeMemory(dk, sizeof dk);
        return true;
    }

    bool unwrapAllClassesLocked() {
        for (uint32_t i = 0; i < kNumClasses; ++i) {
            if (!aks_crypto::aes256KeyUnwrap(masterKey_, slot_.wrappedClass[i], kWrappedKeyBytes, classKey_[i])) {
                clearSecretsLocked();
                return false;
            }
            classLoaded_[i] = true;
        }
        return true;
    }

    void clearSecretsLocked() {
        aks_crypto::wipeMemory(masterKey_, sizeof masterKey_);
        aks_crypto::wipeMemory(classKey_, sizeof classKey_);
        for (uint32_t i = 0; i < kNumClasses; ++i) classLoaded_[i] = false;
    }

    void lockVolatileClassesLocked() {
        // Class A, B, and P keys are wiped from RAM while locked; C and D remain available after first unlock.
        aks_crypto::wipeMemory(classKey_[kIdxA], kKeyBytes);
        aks_crypto::wipeMemory(classKey_[kIdxB], kKeyBytes);
        aks_crypto::wipeMemory(classKey_[kIdxP], kKeyBytes);
        classLoaded_[kIdxA] = false;
        classLoaded_[kIdxB] = false;
        classLoaded_[kIdxP] = false;
        aks_crypto::wipeMemory(masterKey_, sizeof masterKey_);
    }

    __attribute__((noinline))
    bool persistLocked(const KeybagCallbacks &cb, const SlotImage &next, uint32_t &targetSlot) const {
        if (!cb.writeSlot || !cb.allocScratch || !cb.freeScratch) return false;
        targetSlot = (generation_ == 0u) ? 0u : (1u - activeSlot_);
        uint8_t *raw = static_cast<uint8_t *>(cb.allocScratch(cb.ctx, kSlotSize));
        if (!raw) return false;
        next.encode(raw);
        const bool ok = cb.writeSlot(cb.ctx, targetSlot, raw);
        aks_crypto::wipeMemory(raw, kSlotSize);
        cb.freeScratch(cb.ctx, raw, kSlotSize);
        return ok;
    }

public:
    ~KeybagEngine() {
        clearSecretsLocked();
        slot_.clear();
    }

    // Pure lock-free KDF derivation (call outside any mutex).
    static bool derivePasscodeKey(const KeybagCallbacks &cb, const uint8_t *passcode, size_t passLen,
                                  const uint8_t salt[kSaltBytes], const KdfParams &params,
                                  PreparedKey &out) {
        out.clear();
        if (!passcode || passLen == 0u || passLen > kMaxPasscodeBytes || !salt) return false;
        if (params.id == kKdfArgon2id) {
            const size_t need = aks_crypto::argon2idScratchBytes(params.memKiB);
            if (!cb.allocScratch || !cb.freeScratch) return false;
            void *scratch = cb.allocScratch(cb.ctx, need);
            if (!scratch) return false;
            const bool ok = aks_crypto::argon2id(
                passcode, passLen, salt, kSaltBytes,
                params.passes ? params.passes : 1u,
                params.memKiB,
                static_cast<uint8_t *>(scratch), need,
                out.kek, kKeyBytes);
            cb.freeScratch(cb.ctx, scratch, need);
            if (!ok) {
                out.clear();
                return false;
            }
            out.valid = true;
            out.kdfId = kKdfArgon2id;
            out.passes = params.passes ? params.passes : 1u;
            out.memKiB = params.memKiB;
            memcpy(out.salt, salt, kSaltBytes);
            return true;
        }
        if (params.id == kKdfPbkdf2Sha256) {
            const uint32_t iters = params.pbkdf2Iters ? params.pbkdf2Iters : kDefaultPbkdf2Iterations;
            if (!aks_crypto::pbkdf2HmacSha256(passcode, passLen, salt, kSaltBytes, iters, out.kek, kKeyBytes)) {
                out.clear();
                return false;
            }
            out.valid = true;
            out.kdfId = kKdfPbkdf2Sha256;
            out.pbkdf2Iters = iters;
            memcpy(out.salt, salt, kSaltBytes);
            return true;
        }
        return false;
    }

    // Loads from dual 4 KiB slot images; handles absent (fresh passwordless), single-slot torn write,
    // and dual-slot corruption (fail-closed).
    int32_t loadFromSlots(const uint8_t *slot0Raw, const uint8_t *slot1Raw, const KeybagCallbacks &cb) {
        clearSecretsLocked();
        slot_.clear();
        initialized_ = false;
        corrupted_ = false;
        hasPasscode_ = false;
        hasOwnership_ = false;
        locked_ = false;
        unlockedSinceBoot_ = true;
        activeSlot_ = 0u;
        generation_ = 0u;
        failedAttempts_ = 0u;
        blockedUntilSec_ = 0u;

        const bool empty0 = (!slot0Raw || isAllZero(slot0Raw, kSlotSize));
        const bool empty1 = (!slot1Raw || isAllZero(slot1Raw, kSlotSize));
        if (empty0 && empty1) {
            initialized_ = true;
            return kStatusSuccess;  // fresh passwordless state
        }

        SlotImage s0, s1;
        const bool ok0 = !empty0 && s0.decode(slot0Raw);
        const bool ok1 = !empty1 && s1.decode(slot1Raw);
        if (!ok0 && !ok1) {
            corrupted_ = true;
            locked_ = true;
            unlockedSinceBoot_ = false;
            initialized_ = true;
            return kStatusNotPermitted;  // fail closed on dual-slot corruption
        }

        if (ok0 && (!ok1 || s0.generation >= s1.generation)) {
            slot_ = s0;
            activeSlot_ = 0u;
        } else {
            slot_ = s1;
            activeSlot_ = 1u;
        }
        s0.clear();
        s1.clear();

        generation_ = slot_.generation;
        hasPasscode_ = (slot_.flags & kSlotFlagHasPasscode) != 0u;
        hasOwnership_ = (slot_.flags & kSlotFlagHasOwnership) != 0u;
        failedAttempts_ = slot_.failedAttempts;
        blockedUntilSec_ = slot_.blockedUntilSec;
        initialized_ = true;

        if (!hasPasscode_) {
            // Passwordless keybag: unwrap with device key.
            uint8_t kek[kKeyBytes];
            deriveKekFromDevice(cb, kek);
            if (!aks_crypto::aes256KeyUnwrap(kek, slot_.wrappedMaster, kWrappedKeyBytes, masterKey_) ||
                !unwrapAllClassesLocked()) {
                aks_crypto::wipeMemory(kek, sizeof kek);
                corrupted_ = true;
                locked_ = true;
                unlockedSinceBoot_ = false;
                return kStatusNotPermitted;
            }
            aks_crypto::wipeMemory(kek, sizeof kek);
            locked_ = false;
            unlockedSinceBoot_ = true;
            return kStatusSuccess;
        }

        // Passcode is set: start locked until unlock() verifies the passcode.
        locked_ = true;
        unlockedSinceBoot_ = false;
        return kStatusSuccess;
    }

    // Initializes a fresh passwordless keybag with random master + class keys and persists it.
    int32_t initPasswordless(const KeybagCallbacks &cb) {
        if (!cb.randomBytes || !cb.deviceKey || !cb.writeSlot) return kStatusUnsupported;
        uint8_t newMaster[kKeyBytes];
        uint8_t newClass[kNumClasses][kKeyBytes];
        if (!cb.randomBytes(cb.ctx, newMaster, kKeyBytes)) return kStatusError;
        for (uint32_t i = 0; i < kNumClasses; ++i) {
            if (!cb.randomBytes(cb.ctx, newClass[i], kKeyBytes)) {
                aks_crypto::wipeMemory(newMaster, sizeof newMaster);
                aks_crypto::wipeMemory(newClass, sizeof newClass);
                return kStatusError;
            }
        }
        SlotImage next;
        next.flags = 0u;
        next.kdfId = kKdfNone;
        next.generation = generation_ + 1u;
        uint8_t kek[kKeyBytes];
        deriveKekFromDevice(cb, kek);
        bool ok = aks_crypto::aes256KeyWrap(kek, newMaster, kKeyBytes, next.wrappedMaster);
        for (uint32_t i = 0; ok && i < kNumClasses; ++i) {
            ok = aks_crypto::aes256KeyWrap(newMaster, newClass[i], kKeyBytes, next.wrappedClass[i]);
        }
        aks_crypto::wipeMemory(kek, sizeof kek);
        uint32_t target = 0;
        if (!ok || !persistLocked(cb, next, target)) {
            aks_crypto::wipeMemory(newMaster, sizeof newMaster);
            aks_crypto::wipeMemory(newClass, sizeof newClass);
            next.clear();
            return kStatusError;
        }
        slot_ = next;
        activeSlot_ = target;
        generation_ = next.generation;
        memcpy(masterKey_, newMaster, kKeyBytes);
        memcpy(classKey_, newClass, sizeof newClass);
        for (uint32_t i = 0; i < kNumClasses; ++i) classLoaded_[i] = true;
        hasPasscode_ = false;
        hasOwnership_ = false;
        corrupted_ = false;
        locked_ = false;
        unlockedSinceBoot_ = true;
        failedAttempts_ = 0u;
        blockedUntilSec_ = 0u;
        initialized_ = true;
        aks_crypto::wipeMemory(newMaster, sizeof newMaster);
        aks_crypto::wipeMemory(newClass, sizeof newClass);
        next.clear();
        return kStatusSuccess;
    }

    // Wipes both slots and returns to clean passwordless state (passcode_reset=1 recovery).
    __attribute__((noinline))
    int32_t reset(const KeybagCallbacks &cb) {
        clearSecretsLocked();
        slot_.clear();
        if (cb.writeSlot) {
            if (!cb.allocScratch || !cb.freeScratch) return kStatusNoMemory;
            uint8_t *zeros = static_cast<uint8_t *>(cb.allocScratch(cb.ctx, kSlotSize));
            if (!zeros) return kStatusNoMemory;
            memset(zeros, 0, kSlotSize);
            const bool ok = cb.writeSlot(cb.ctx, 0u, zeros) && cb.writeSlot(cb.ctx, 1u, zeros);
            aks_crypto::wipeMemory(zeros, kSlotSize);
            cb.freeScratch(cb.ctx, zeros, kSlotSize);
            if (!ok) return kStatusError;
        }
        initialized_ = true;
        corrupted_ = false;
        hasPasscode_ = false;
        hasOwnership_ = false;
        locked_ = false;
        unlockedSinceBoot_ = true;
        activeSlot_ = 0u;
        generation_ = 0u;
        failedAttempts_ = 0u;
        blockedUntilSec_ = 0u;
        return kStatusSuccess;
    }

    bool isInitialized() const { return initialized_; }
    bool isCorrupted() const { return corrupted_; }
    bool hasPasscode() const { return hasPasscode_; }
    bool hasOwnership() const { return hasOwnership_; }
    bool isLocked() const { return locked_; }
    bool unlockedSinceBoot() const { return unlockedSinceBoot_; }
    uint32_t failedAttempts() const { return failedAttempts_; }
    uint64_t generation() const { return generation_; }

    uint32_t blockedRemainingSec(const KeybagCallbacks &cb) const {
        if (!cb.nowSeconds || blockedUntilSec_ == 0u) return 0u;
        const uint64_t now = cb.nowSeconds(cb.ctx);
        if (now >= blockedUntilSec_) return 0u;
        const uint64_t diff = blockedUntilSec_ - now;
        return diff > 0xffffffffULL ? 0xffffffffu : static_cast<uint32_t>(diff);
    }

    uint32_t stateFlags() const {
        uint32_t f = 0u;
        if (locked_ || corrupted_) f |= kStateLocked;
        if (!hasPasscode_) f |= kStateNoPasscode;
        if (unlockedSinceBoot_) f |= kStateUnlockedSinceBoot;
        return f;
    }

    uint32_t lockState() const {
        if (corrupted_ || locked_) return kLockLocked;
        if (!hasPasscode_) return kLockDisabled;
        return kLockUnlocked;
    }

    KdfParams activeKdfParams() const {
        KdfParams p;
        if (hasPasscode_ && slot_.kdfId != kKdfNone) {
            p.id = slot_.kdfId;
            p.passes = slot_.kdfPasses;
            p.memKiB = slot_.kdfMemKiB;
            p.pbkdf2Iters = slot_.pbkdf2Iters;
        }
        return p;
    }

    const uint8_t *activeSalt() const { return slot_.salt; }

    int32_t lock() {
        if (!initialized_) return kStatusNotPermitted;
        if (corrupted_) return kStatusNotPermitted;
        if (!hasPasscode_) return kStatusSuccess;
        locked_ = true;
        lockVolatileClassesLocked();
        return kStatusSuccess;
    }

    // Unlocks keybag using a pre-derived passcode key (lock-free KDF path).
    int32_t unlockWithPrepared(const PreparedKey &key, const KeybagCallbacks &cb) {
        if (!initialized_ || corrupted_) return kStatusNotPermitted;
        if (!hasPasscode_) {
            locked_ = false;
            unlockedSinceBoot_ = true;
            return kStatusSuccess;
        }
        if (blockedRemainingSec(cb) > 0u) return kStatusBlocked;
        if (!key.valid || key.kdfId != slot_.kdfId ||
            !aks_crypto::ctEqual(key.salt, slot_.salt, kSaltBytes)) {
            return kStatusWrongPasscode;
        }
        uint8_t compositeKek[kKeyBytes];
        if (!deriveCompositeKek(cb, key.kek, compositeKek)) return kStatusError;

        uint8_t candidateMaster[kKeyBytes];
        const bool ok = aks_crypto::aes256KeyUnwrap(compositeKek, slot_.wrappedMaster,
                                                    kWrappedKeyBytes, candidateMaster);
        aks_crypto::wipeMemory(compositeKek, sizeof compositeKek);
        if (!ok) {
            aks_crypto::wipeMemory(candidateMaster, sizeof candidateMaster);
            recordFailureLocked(cb);
            return blockedRemainingSec(cb) > 0u ? kStatusBlocked : kStatusWrongPasscode;
        }

        // Unwrap all class keys using the verified master key.
        uint8_t candidateClass[kNumClasses][kKeyBytes];
        for (uint32_t i = 0; i < kNumClasses; ++i) {
            if (!aks_crypto::aes256KeyUnwrap(candidateMaster, slot_.wrappedClass[i],
                                             kWrappedKeyBytes, candidateClass[i])) {
                aks_crypto::wipeMemory(candidateMaster, sizeof candidateMaster);
                aks_crypto::wipeMemory(candidateClass, sizeof candidateClass);
                return kStatusError;
            }
        }
        memcpy(masterKey_, candidateMaster, kKeyBytes);
        memcpy(classKey_, candidateClass, sizeof candidateClass);
        for (uint32_t i = 0; i < kNumClasses; ++i) classLoaded_[i] = true;
        aks_crypto::wipeMemory(candidateMaster, sizeof candidateMaster);
        aks_crypto::wipeMemory(candidateClass, sizeof candidateClass);

        locked_ = false;
        unlockedSinceBoot_ = true;
        if (failedAttempts_ != 0u || blockedUntilSec_ != 0u) {
            SlotImage next = slot_;
            next.generation = generation_ + 1u;
            next.failedAttempts = 0u;
            next.blockedUntilSec = 0u;
            uint32_t target = 0;
            if (persistLocked(cb, next, target)) {
                slot_ = next;
                activeSlot_ = target;
                generation_ = next.generation;
            }
            next.clear();
            failedAttempts_ = 0u;
            blockedUntilSec_ = 0u;
        }
        return kStatusSuccess;
    }

    // Verifies a passcode without altering the locked/unlocked state (supports ACM / OpenDirectory).
    int32_t verifyWithPrepared(const PreparedKey &key, const KeybagCallbacks &cb) {
        if (!initialized_ || corrupted_) return kStatusNotPermitted;
        if (!hasPasscode_) return kStatusNotFound;
        if (blockedRemainingSec(cb) > 0u) return kStatusBlocked;
        if (!key.valid || key.kdfId != slot_.kdfId ||
            !aks_crypto::ctEqual(key.salt, slot_.salt, kSaltBytes)) {
            return kStatusWrongPasscode;
        }
        uint8_t compositeKek[kKeyBytes];
        if (!deriveCompositeKek(cb, key.kek, compositeKek)) return kStatusError;
        uint8_t tmp[kKeyBytes];
        const bool ok = aks_crypto::aes256KeyUnwrap(compositeKek, slot_.wrappedMaster,
                                                    kWrappedKeyBytes, tmp);
        aks_crypto::wipeMemory(compositeKek, sizeof compositeKek);
        aks_crypto::wipeMemory(tmp, sizeof tmp);
        if (!ok) {
            recordFailureLocked(cb);
            return blockedRemainingSec(cb) > 0u ? kStatusBlocked : kStatusWrongPasscode;
        }
        if (failedAttempts_ != 0u || blockedUntilSec_ != 0u) {
            SlotImage next = slot_;
            next.generation = generation_ + 1u;
            next.failedAttempts = 0u;
            next.blockedUntilSec = 0u;
            uint32_t target = 0;
            if (persistLocked(cb, next, target)) {
                slot_ = next;
                activeSlot_ = target;
                generation_ = next.generation;
            }
            next.clear();
            failedAttempts_ = 0u;
            blockedUntilSec_ = 0u;
        }
        return kStatusSuccess;
    }

    // Two-phase secret change: verifies oldPrepared (required when hasPasscode_), wraps the existing
    // master key under newPrepared (preserving all class keys & wrapped keychain blobs!), persists
    // atomically to the alternate slot, and commits in memory only after durable write succeeds.
    int32_t commitPasscodeChange(const PreparedKey *oldPrepared,
                                 const PreparedKey &newPrepared,
                                 const KeybagCallbacks &cb) {
        if (!initialized_ || corrupted_) return kStatusNotPermitted;
        if (!newPrepared.valid || !cb.deviceKey || !cb.writeSlot) return kStatusBadArgument;
        if (hasPasscode_) {
            if (blockedRemainingSec(cb) > 0u) return kStatusBlocked;
            if (!oldPrepared || !oldPrepared->valid || oldPrepared->kdfId != slot_.kdfId ||
                !aks_crypto::ctEqual(oldPrepared->salt, slot_.salt, kSaltBytes)) {
                recordFailureLocked(cb);
                return blockedRemainingSec(cb) > 0u ? kStatusBlocked : kStatusWrongPasscode;
            }
            uint8_t oldComposite[kKeyBytes];
            if (!deriveCompositeKek(cb, oldPrepared->kek, oldComposite)) return kStatusError;
            uint8_t verifiedMaster[kKeyBytes];
            const bool ok = aks_crypto::aes256KeyUnwrap(oldComposite, slot_.wrappedMaster,
                                                        kWrappedKeyBytes, verifiedMaster);
            aks_crypto::wipeMemory(oldComposite, sizeof oldComposite);
            if (!ok) {
                aks_crypto::wipeMemory(verifiedMaster, sizeof verifiedMaster);
                recordFailureLocked(cb);
                return blockedRemainingSec(cb) > 0u ? kStatusBlocked : kStatusWrongPasscode;
            }
            memcpy(masterKey_, verifiedMaster, kKeyBytes);
            aks_crypto::wipeMemory(verifiedMaster, sizeof verifiedMaster);
        } else if (!classLoaded_[kIdxD]) {
            // Ensure initial passwordless keys exist before enabling a passcode.
            int32_t initRc = initPasswordless(cb);
            if (initRc != kStatusSuccess) return initRc;
        }

        uint8_t newComposite[kKeyBytes];
        if (!deriveCompositeKek(cb, newPrepared.kek, newComposite)) return kStatusError;
        SlotImage next = slot_;
        next.flags |= kSlotFlagHasPasscode;
        next.kdfId = newPrepared.kdfId;
        next.kdfPasses = newPrepared.passes;
        next.kdfMemKiB = newPrepared.memKiB;
        next.pbkdf2Iters = newPrepared.pbkdf2Iters;
        next.generation = generation_ + 1u;
        next.failedAttempts = 0u;
        next.blockedUntilSec = 0u;
        memcpy(next.salt, newPrepared.salt, kSaltBytes);
        const bool wrapOk = aks_crypto::aes256KeyWrap(newComposite, masterKey_, kKeyBytes, next.wrappedMaster);
        aks_crypto::wipeMemory(newComposite, sizeof newComposite);
        if (!wrapOk) {
            next.clear();
            return kStatusError;
        }
        uint32_t target = 0;
        if (!persistLocked(cb, next, target)) {
            next.clear();
            return kStatusError;
        }
        slot_ = next;
        activeSlot_ = target;
        generation_ = next.generation;
        hasPasscode_ = true;
        failedAttempts_ = 0u;
        blockedUntilSec_ = 0u;
        locked_ = false;
        unlockedSinceBoot_ = true;
        unwrapAllClassesLocked();
        next.clear();
        return kStatusSuccess;
    }

    // Removes passcode (returns to passwordless keybag while keeping existing class keys intact).
    int32_t removePasscode(const PreparedKey &oldPrepared, const KeybagCallbacks &cb) {
        if (!initialized_ || corrupted_) return kStatusNotPermitted;
        if (!hasPasscode_) return kStatusSuccess;
        if (blockedRemainingSec(cb) > 0u) return kStatusBlocked;
        uint8_t oldComposite[kKeyBytes];
        if (!deriveCompositeKek(cb, oldPrepared.kek, oldComposite)) return kStatusError;
        uint8_t verifiedMaster[kKeyBytes];
        const bool ok = aks_crypto::aes256KeyUnwrap(oldComposite, slot_.wrappedMaster,
                                                    kWrappedKeyBytes, verifiedMaster);
        aks_crypto::wipeMemory(oldComposite, sizeof oldComposite);
        if (!ok) {
            aks_crypto::wipeMemory(verifiedMaster, sizeof verifiedMaster);
            recordFailureLocked(cb);
            return blockedRemainingSec(cb) > 0u ? kStatusBlocked : kStatusWrongPasscode;
        }
        uint8_t devKek[kKeyBytes];
        deriveKekFromDevice(cb, devKek);
        SlotImage next = slot_;
        next.flags &= ~kSlotFlagHasPasscode;
        next.kdfId = kKdfNone;
        next.kdfPasses = 0u;
        next.kdfMemKiB = 0u;
        next.pbkdf2Iters = 0u;
        next.generation = generation_ + 1u;
        next.failedAttempts = 0u;
        next.blockedUntilSec = 0u;
        memset(next.salt, 0, kSaltBytes);
        const bool wrapOk = aks_crypto::aes256KeyWrap(devKek, verifiedMaster, kKeyBytes, next.wrappedMaster);
        aks_crypto::wipeMemory(devKek, sizeof devKek);
        if (!wrapOk) {
            aks_crypto::wipeMemory(verifiedMaster, sizeof verifiedMaster);
            next.clear();
            return kStatusError;
        }
        uint32_t target = 0;
        if (!persistLocked(cb, next, target)) {
            aks_crypto::wipeMemory(verifiedMaster, sizeof verifiedMaster);
            next.clear();
            return kStatusError;
        }
        slot_ = next;
        activeSlot_ = target;
        generation_ = next.generation;
        memcpy(masterKey_, verifiedMaster, kKeyBytes);
        aks_crypto::wipeMemory(verifiedMaster, sizeof verifiedMaster);
        hasPasscode_ = false;
        failedAttempts_ = 0u;
        blockedUntilSec_ = 0u;
        locked_ = false;
        unlockedSinceBoot_ = true;
        unwrapAllClassesLocked();
        next.clear();
        return kStatusSuccess;
    }

    // Registers an ownership verifier tag (macOS aks_fv_new_verifier / aks_fv_owners_exist).
    int32_t enrollOwnershipTag(const uint8_t tag[kVerifierBytes], const KeybagCallbacks &cb) {
        if (!initialized_ || corrupted_) return kStatusNotPermitted;
        if (!tag || !cb.writeSlot) return kStatusBadArgument;
        SlotImage next = slot_;
        next.flags |= kSlotFlagHasOwnership;
        next.generation = generation_ + 1u;
        memcpy(next.ownershipTag, tag, kVerifierBytes);
        uint32_t target = 0;
        if (!persistLocked(cb, next, target)) {
            next.clear();
            return kStatusError;
        }
        slot_ = next;
        activeSlot_ = target;
        generation_ = next.generation;
        hasOwnership_ = true;
        next.clear();
        return kStatusSuccess;
    }

    // Wraps a keychain item key under the requested protection class using RFC 3394 AES-256 Key Wrap.
    // NEVER returns kStatusBlocked (0xe007c008).
    int32_t wrapKey(uint32_t rawClass, const uint8_t *plain, size_t plainLen,
                    uint8_t *out, size_t outCap, size_t &outLen) const {
        outLen = 0;
        if (!initialized_ || corrupted_) return kStatusNotPermitted;
        if (!plain || !plainLen || plainLen > kWrapMaxPlainBytes || !out) return kStatusBadArgument;
        ClassIndex idx;
        if (!mapProtectionClass(rawClass, idx)) return kStatusNotFound;
        if (idx == kIdxP && !hasPasscode_) return kStatusNotFound;
        if (!classLoaded_[idx]) return kStatusNotPermitted;

        // Plaintext payload: [len_le16, reserved(6)] + plain + zero pad to 8-byte boundary.
        uint8_t buf[8u + kWrapMaxPlainBytes];
        memset(buf, 0, sizeof buf);
        buf[0] = static_cast<uint8_t>(plainLen & 0xffu);
        buf[1] = static_cast<uint8_t>((plainLen >> 8) & 0xffu);
        buf[2] = static_cast<uint8_t>(rawClass & 0xffu);
        memcpy(buf + 8u, plain, plainLen);
        const size_t paddedLen = 8u + ((plainLen + 7u) & ~7u);
        const size_t needed = kWrapHeaderBytes + paddedLen + 8u;
        if (outCap < needed) {
            aks_crypto::wipeMemory(buf, paddedLen);
            return kStatusNoSpace;
        }
        aks_crypto::storeLe32(out, kWrapMagic);
        out[4] = kWrapVersion;
        out[5] = static_cast<uint8_t>(rawClass & 0xffu);
        out[6] = 0u;
        out[7] = 0u;
        const bool ok = aks_crypto::aes256KeyWrap(classKey_[idx], buf, paddedLen, out + kWrapHeaderBytes);
        aks_crypto::wipeMemory(buf, paddedLen);
        if (!ok) return kStatusError;
        outLen = needed;
        return kStatusSuccess;
    }

    // Unwraps a 'UXKW' RFC 3394 keychain blob under the requested protection class.
    // NEVER returns kStatusBlocked (0xe007c008).
    int32_t unwrapKey(uint32_t rawClass, const uint8_t *blob, size_t blobLen,
                      uint8_t *out, size_t outCap, size_t &outLen) const {
        outLen = 0;
        if (!initialized_ || corrupted_) return kStatusNotPermitted;
        if (!blob || blobLen < kWrapHeaderBytes + 24u || !out) return kStatusBadArgument;
        if (aks_crypto::loadLe32(blob) != kWrapMagic || blob[4] != kWrapVersion) return kStatusError;
        ClassIndex idx;
        if (!mapProtectionClass(rawClass, idx)) return kStatusNotFound;
        if (blob[5] != static_cast<uint8_t>(rawClass & 0xffu)) return kStatusError;
        if (idx == kIdxP && !hasPasscode_) return kStatusNotFound;
        if (!classLoaded_[idx]) return kStatusNotPermitted;

        const size_t wrappedLen = blobLen - kWrapHeaderBytes;
        if ((wrappedLen % 8u) != 0u || wrappedLen > 8u + 8u + kWrapMaxPlainBytes) return kStatusError;
        uint8_t buf[8u + kWrapMaxPlainBytes];
        if (!aks_crypto::aes256KeyUnwrap(classKey_[idx], blob + kWrapHeaderBytes, wrappedLen, buf)) {
            aks_crypto::wipeMemory(buf, sizeof buf);
            return kStatusError;
        }
        const size_t plainLen = static_cast<size_t>(buf[0]) | (static_cast<size_t>(buf[1]) << 8);
        const size_t avail = (wrappedLen - 8u) - 8u;
        if (plainLen == 0u || plainLen > avail || plainLen > kWrapMaxPlainBytes ||
            buf[2] != static_cast<uint8_t>(rawClass & 0xffu)) {
            aks_crypto::wipeMemory(buf, sizeof buf);
            return kStatusError;
        }
        if (outCap < plainLen) {
            aks_crypto::wipeMemory(buf, sizeof buf);
            return kStatusNoSpace;
        }
        memcpy(out, buf + 8u, plainLen);
        outLen = plainLen;
        aks_crypto::wipeMemory(buf, sizeof buf);
        return kStatusSuccess;
    }

    static bool isKeybagBlob(const uint8_t *blob, size_t blobLen) {
        return blob && blobLen >= kWrapHeaderBytes &&
               aks_crypto::loadLe32(blob) == kWrapMagic && blob[4] == kWrapVersion;
    }

    // Serializes the active 4 KiB slot image (no plaintext keys exposed) for aks_save_bag.
    bool exportActiveSlot(uint8_t out[kSlotSize]) const {
        if (!out || !initialized_ || corrupted_) return false;
        slot_.encode(out);
        return true;
    }

    // Validates a serialized 4 KiB slot image (magic, version, SHA-256) for aks_load_bag.
    static bool validateSlotBlob(const uint8_t *blob, size_t blobLen) {
        if (!blob || blobLen != kSlotSize) return false;
        SlotImage img;
        const bool ok = img.decode(blob);
        img.clear();
        return ok;
    }

private:
    void recordFailureLocked(const KeybagCallbacks &cb) {
        ++failedAttempts_;
        const uint32_t wait = backoffSecondsForFailures(failedAttempts_);
        if (wait > 0u && cb.nowSeconds) {
            blockedUntilSec_ = cb.nowSeconds(cb.ctx) + wait;
        }
        SlotImage next = slot_;
        next.generation = generation_ + 1u;
        next.failedAttempts = failedAttempts_;
        next.blockedUntilSec = blockedUntilSec_;
        uint32_t target = 0;
        if (persistLocked(cb, next, target)) {
            slot_ = next;
            activeSlot_ = target;
            generation_ = next.generation;
        }
        next.clear();
    }
};

}  // namespace unixnu::aks_keybag
