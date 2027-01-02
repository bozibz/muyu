// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room passcode-only credential context and policy evaluation engine for AppleKeyStoreState.
//
// Designed for boards without Apple Secure Enclave hardware:
//   - Manages bounded credential contexts identified by 16-byte random handles.
//   - Accepts only passcode/passphrase credential types (1..4); biometry, companion, and SEP
//     operations are strictly rejected with kErrNotSupported (-14) so callers map cleanly to
//     unavailable errors rather than unknown failures.
//   - Zeroizes all secret buffers on removal, replacement, context deletion, or expiry.
//   - Pure-integer freestanding C++17 (no STL, no exceptions, no dynamic allocation, no FP/NEON).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "NativeKeyStoreCrypto.h"

namespace unixnu::aks_policy {

// Policy / credential manager error codes.
constexpr int32_t kErrSuccess = 0;
constexpr int32_t kErrInvalidParam = -3;
constexpr int32_t kErrNoMemory = -4;
constexpr int32_t kErrInternal = -5;
constexpr int32_t kErrCredNotFound = -7;
constexpr int32_t kErrInvalidContext = -8;
constexpr int32_t kErrAuthFailed = -10;
constexpr int32_t kErrNotSupported = -14;

// Credential types accepted by this passcode-only engine.
constexpr uint32_t kCredPassphrase = 1u;
constexpr uint32_t kCredPassphraseEntered = 2u;
constexpr uint32_t kCredPassphrasePurpose = 3u;
constexpr uint32_t kCredCustomPassphrase = 4u;

constexpr uint32_t kScopeContext = 1u;
constexpr uint32_t kScopeGlobal = 2u;

// Policy requirement kinds emitted to callers.
enum class RequirementKind : uint32_t {
    Passcode = 1u,
    Passphrase = 2u,
    Biometry = 3u,
    Companion = 15u,
};

enum class RequirementState : uint32_t {
    NotSatisfied = 1u,
    Satisfied = 2u,
};

// Privileged / hardware-only command opcodes that must always fail closed (-14).
enum class CommandOp : uint32_t {
    Create = 0x01u,
    Delete = 0x02u,
    VerifyPolicy = 0x03u,
    ContainsCred = 0x04u,
    AddCred = 0x05u,
    RemoveCredType = 0x09u,
    GetEnv = 0x19u,
    KernelControl = 0x1au,
    TrmLoad = 0x26u,
    TrmSave = 0x27u,
    SetData = 0x28u,
    GetData = 0x29u,
    TrmSaveAlt = 0x2bu,
    SetEnv = 0x2cu,
    GetUnlockSecret = 0x32u,
    SepControl = 0x33u,
};

constexpr size_t kHandleBytes = 16u;
constexpr size_t kMaxContexts = 32u;
constexpr size_t kMaxSecretBytes = 1024u;
constexpr size_t kMaxDataBytes = 256u;
constexpr size_t kMaxEnvEntries = 16u;
constexpr size_t kMaxEnvKeyBytes = 32u;
constexpr size_t kMaxEnvValBytes = 64u;
constexpr uint64_t kDefaultContextTtlSec = 600u;

struct PolicyStats {
    uint32_t activeContexts = 0;
    uint64_t policiesPassed = 0;
    uint64_t policiesFailed = 0;
    uint64_t biometryRejected = 0;
    uint64_t sepRejected = 0;
};

struct PolicyCallbacks {
    void *ctx = nullptr;
    bool (*randomBytes)(void *ctx, uint8_t *dst, size_t len) = nullptr;
    uint64_t (*nowSeconds)(void *ctx) = nullptr;
    // Returns 0 on valid passcode, else negative error or AKS error (non-zero = denied).
    int32_t (*verifyPasscode)(void *ctx, const uint8_t *secret, size_t secretLen) = nullptr;
    bool (*hasPasscode)(void *ctx) = nullptr;
};

struct RequirementResult {
    RequirementKind kind = RequirementKind::Passcode;
    RequirementState state = RequirementState::NotSatisfied;
    int32_t status = kErrAuthFailed;
};

inline bool isPasscodeCredentialType(uint32_t credType) {
    return credType >= kCredPassphrase && credType <= kCredCustomPassphrase;
}

inline bool isRestrictedEnvKey(const char *key) {
    if (!key) return true;
    static const char *const kBlocked[] = {
        "sep", "bio", "biometry", "dto", "ratchet", "stockholm", "trm",
    };
    for (const char *prefix : kBlocked) {
        size_t i = 0;
        while (prefix[i] && key[i]) {
            char c = key[i];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c != prefix[i]) break;
            ++i;
        }
        if (prefix[i] == '\0') return true;
    }
    return false;
}

class PasscodePolicyEngine {
    struct ContextSlot {
        bool active = false;
        uint8_t handle[kHandleBytes] = {};
        uint64_t expiresAtSec = 0;
        bool hasSecret = false;
        uint32_t secretType = 0;
        uint8_t secret[kMaxSecretBytes] = {};
        size_t secretLen = 0;
        bool hasData = false;
        uint8_t data[kMaxDataBytes] = {};
        size_t dataLen = 0;

        void wipe() {
            aks_crypto::wipeMemory(this, sizeof *this);
        }
    };

    struct EnvSlot {
        bool active = false;
        char key[kMaxEnvKeyBytes] = {};
        uint8_t val[kMaxEnvValBytes] = {};
        size_t valLen = 0;

        void wipe() {
            aks_crypto::wipeMemory(this, sizeof *this);
        }
    };

    ContextSlot contexts_[kMaxContexts] = {};
    EnvSlot env_[kMaxEnvEntries] = {};
    PolicyStats stats_ = {};

    ContextSlot *findSlot(const uint8_t handle[kHandleBytes], const PolicyCallbacks &cb) {
        if (!handle) return nullptr;
        const uint64_t now = cb.nowSeconds ? cb.nowSeconds(cb.ctx) : 0u;
        for (size_t i = 0; i < kMaxContexts; ++i) {
            if (!contexts_[i].active) continue;
            if (cb.nowSeconds && contexts_[i].expiresAtSec > 0u && now >= contexts_[i].expiresAtSec) {
                contexts_[i].wipe();
                if (stats_.activeContexts > 0u) --stats_.activeContexts;
                continue;
            }
            if (aks_crypto::ctEqual(contexts_[i].handle, handle, kHandleBytes)) {
                return &contexts_[i];
            }
        }
        return nullptr;
    }

    static bool copyCString(char *dst, size_t cap, const char *src, size_t &lenOut) {
        lenOut = 0;
        if (!dst || !src || cap == 0u) return false;
        size_t n = 0;
        while (n < cap && src[n] != '\0') ++n;
        if (n == 0u || n >= cap) return false;
        memcpy(dst, src, n);
        dst[n] = '\0';
        lenOut = n;
        return true;
    }

public:
    ~PasscodePolicyEngine() {
        clearAll();
    }

    void clearAll() {
        for (size_t i = 0; i < kMaxContexts; ++i) contexts_[i].wipe();
        for (size_t i = 0; i < kMaxEnvEntries; ++i) env_[i].wipe();
        stats_ = {};
    }

    PolicyStats stats() const { return stats_; }

    int32_t rejectIfHardwareOnly(CommandOp op) {
        switch (op) {
        case CommandOp::KernelControl:
        case CommandOp::TrmLoad:
        case CommandOp::TrmSave:
        case CommandOp::TrmSaveAlt:
        case CommandOp::GetUnlockSecret:
        case CommandOp::SepControl:
            ++stats_.sepRejected;
            return kErrNotSupported;
        default:
            return kErrSuccess;
        }
    }

    int32_t createContext(const PolicyCallbacks &cb, uint8_t handleOut[kHandleBytes],
                          uint64_t ttlSec = kDefaultContextTtlSec) {
        if (!handleOut || !cb.randomBytes) return kErrInvalidParam;
        const uint64_t now = cb.nowSeconds ? cb.nowSeconds(cb.ctx) : 0u;
        // Reclaim expired slots first.
        for (size_t i = 0; i < kMaxContexts; ++i) {
            if (contexts_[i].active && cb.nowSeconds && contexts_[i].expiresAtSec > 0u &&
                now >= contexts_[i].expiresAtSec) {
                contexts_[i].wipe();
                if (stats_.activeContexts > 0u) --stats_.activeContexts;
            }
        }
        for (size_t i = 0; i < kMaxContexts; ++i) {
            if (contexts_[i].active) continue;
            if (!cb.randomBytes(cb.ctx, contexts_[i].handle, kHandleBytes)) return kErrInternal;
            contexts_[i].active = true;
            contexts_[i].expiresAtSec = (cb.nowSeconds && ttlSec > 0u) ? (now + ttlSec) : 0u;
            memcpy(handleOut, contexts_[i].handle, kHandleBytes);
            ++stats_.activeContexts;
            return kErrSuccess;
        }
        return kErrNoMemory;
    }

    int32_t deleteContext(const uint8_t handle[kHandleBytes], const PolicyCallbacks &cb) {
        ContextSlot *slot = findSlot(handle, cb);
        if (!slot) return kErrInvalidContext;
        slot->wipe();
        if (stats_.activeContexts > 0u) --stats_.activeContexts;
        return kErrSuccess;
    }

    int32_t addCredential(const uint8_t handle[kHandleBytes], uint32_t credType,
                          const uint8_t *secret, size_t secretLen, const PolicyCallbacks &cb) {
        if (!isPasscodeCredentialType(credType)) {
            ++stats_.biometryRejected;
            return kErrNotSupported;
        }
        if (!secret || secretLen == 0u || secretLen > kMaxSecretBytes) return kErrInvalidParam;
        ContextSlot *slot = findSlot(handle, cb);
        if (!slot) return kErrInvalidContext;
        aks_crypto::wipeMemory(slot->secret, sizeof slot->secret);
        memcpy(slot->secret, secret, secretLen);
        slot->secretLen = secretLen;
        slot->secretType = credType;
        slot->hasSecret = true;
        return kErrSuccess;
    }

    bool containsCredential(const uint8_t handle[kHandleBytes], uint32_t credType,
                            const PolicyCallbacks &cb) {
        if (!isPasscodeCredentialType(credType)) return false;
        ContextSlot *slot = findSlot(handle, cb);
        return slot && slot->hasSecret && slot->secretType == credType;
    }

    int32_t removeCredentialType(const uint8_t handle[kHandleBytes], uint32_t credType,
                                 const PolicyCallbacks &cb) {
        if (!isPasscodeCredentialType(credType)) return kErrNotSupported;
        ContextSlot *slot = findSlot(handle, cb);
        if (!slot) return kErrInvalidContext;
        if (!slot->hasSecret || slot->secretType != credType) return kErrCredNotFound;
        aks_crypto::wipeMemory(slot->secret, sizeof slot->secret);
        slot->secretLen = 0u;
        slot->secretType = 0u;
        slot->hasSecret = false;
        return kErrSuccess;
    }

    bool copyPassphrase(const uint8_t handle[kHandleBytes], uint8_t *out, size_t outCap,
                        size_t &outLen, const PolicyCallbacks &cb) {
        outLen = 0u;
        ContextSlot *slot = findSlot(handle, cb);
        if (!slot || !slot->hasSecret || !out || outCap < slot->secretLen) return false;
        memcpy(out, slot->secret, slot->secretLen);
        outLen = slot->secretLen;
        return true;
    }

    int32_t setData(const uint8_t handle[kHandleBytes], const uint8_t *data, size_t dataLen,
                    const PolicyCallbacks &cb) {
        if ((dataLen > 0u && !data) || dataLen > kMaxDataBytes) return kErrInvalidParam;
        ContextSlot *slot = findSlot(handle, cb);
        if (!slot) return kErrInvalidContext;
        aks_crypto::wipeMemory(slot->data, sizeof slot->data);
        if (dataLen) memcpy(slot->data, data, dataLen);
        slot->dataLen = dataLen;
        slot->hasData = dataLen > 0u;
        return kErrSuccess;
    }

    int32_t getData(const uint8_t handle[kHandleBytes], uint8_t *out, size_t outCap,
                    size_t &outLen, const PolicyCallbacks &cb) {
        outLen = 0u;
        ContextSlot *slot = findSlot(handle, cb);
        if (!slot) return kErrInvalidContext;
        if (!slot->hasData) return kErrCredNotFound;
        if (!out || outCap < slot->dataLen) return kErrInvalidParam;
        memcpy(out, slot->data, slot->dataLen);
        outLen = slot->dataLen;
        return kErrSuccess;
    }

    int32_t setEnv(const char *key, const uint8_t *val, size_t valLen) {
        if (!key || isRestrictedEnvKey(key)) {
            ++stats_.sepRejected;
            return kErrNotSupported;
        }
        if ((valLen > 0u && !val) || valLen > kMaxEnvValBytes) return kErrInvalidParam;
        char kbuf[kMaxEnvKeyBytes];
        size_t klen = 0;
        if (!copyCString(kbuf, sizeof kbuf, key, klen)) return kErrInvalidParam;
        EnvSlot *freeSlot = nullptr;
        for (size_t i = 0; i < kMaxEnvEntries; ++i) {
            if (env_[i].active && strcmp(env_[i].key, kbuf) == 0) {
                aks_crypto::wipeMemory(env_[i].val, sizeof env_[i].val);
                if (valLen) memcpy(env_[i].val, val, valLen);
                env_[i].valLen = valLen;
                return kErrSuccess;
            }
            if (!env_[i].active && !freeSlot) freeSlot = &env_[i];
        }
        if (!freeSlot) return kErrNoMemory;
        memcpy(freeSlot->key, kbuf, klen + 1u);
        if (valLen) memcpy(freeSlot->val, val, valLen);
        freeSlot->valLen = valLen;
        freeSlot->active = true;
        return kErrSuccess;
    }

    int32_t getEnv(const char *key, uint8_t *out, size_t outCap, size_t &outLen) const {
        outLen = 0u;
        if (!key) return kErrInvalidParam;
        for (size_t i = 0; i < kMaxEnvEntries; ++i) {
            if (env_[i].active && strcmp(env_[i].key, key) == 0) {
                if (!out || outCap < env_[i].valLen) return kErrInvalidParam;
                if (env_[i].valLen) memcpy(out, env_[i].val, env_[i].valLen);
                outLen = env_[i].valLen;
                return kErrSuccess;
            }
        }
        return kErrCredNotFound;
    }

    // Evaluates a policy requirement for the given context handle.
    // Biometry and companion requirements honestly report NotSatisfied + kErrNotSupported.
    RequirementResult verifyPolicy(const uint8_t handle[kHandleBytes], RequirementKind kind,
                                   const PolicyCallbacks &cb) {
        RequirementResult res;
        res.kind = kind;
        res.state = RequirementState::NotSatisfied;
        if (kind == RequirementKind::Biometry || kind == RequirementKind::Companion) {
            ++stats_.biometryRejected;
            ++stats_.policiesFailed;
            res.status = kErrNotSupported;
            return res;
        }
        ContextSlot *slot = findSlot(handle, cb);
        if (!slot) {
            ++stats_.policiesFailed;
            res.status = kErrInvalidContext;
            return res;
        }
        if (cb.hasPasscode && !cb.hasPasscode(cb.ctx)) {
            ++stats_.policiesFailed;
            res.status = kErrCredNotFound;
            return res;
        }
        if (!slot->hasSecret || !cb.verifyPasscode) {
            ++stats_.policiesFailed;
            res.status = kErrAuthFailed;
            return res;
        }
        const int32_t rc = cb.verifyPasscode(cb.ctx, slot->secret, slot->secretLen);
        if (rc == 0) {
            ++stats_.policiesPassed;
            res.state = RequirementState::Satisfied;
            res.status = kErrSuccess;
        } else {
            ++stats_.policiesFailed;
            res.status = kErrAuthFailed;
        }
        return res;
    }
};

}  // namespace unixnu::aks_policy
