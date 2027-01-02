// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding AppleSMC protocol engine for Xiaomi Pad 7 Pro (muyu).
//
// Clean-room BSD/MIT synthesis combining:
//   - yzddmr6/onepluspad-2pro-macos (SmcChargeLimit.h / AppleSMCBridge.cpp, BSD-2-Clause-Patent)
//   - sqlsec/Snapdragon-Hackintosh (X1EAppleSmcProto.h / X1EAppleSmc.h, MIT)
//   - limingerf/UniXNU-tb710fu (Tb710fuSmc.cpp, BSD-2-Clause-Patent)
//   - mccding/UniXNU-xiaomipad6spro (03-smc-standin.patch, BSD-2-Clause-Patent)
//
// Supports:
//   - Type 0 (libSMC / PerfPowerServices) and type 1 (powerd) AppleSMCClient connections
//   - 0x50-byte (v1) and 0xa8-byte (v2) selector-2 SMCKeyData calls
//   - Finite key table (#KEY, B0AV, CHCE, BSEC, CHLS, MSHP) with cmd 8 -> 0xb8 termination
//     fixing PerfPowerServices (PLSMCMetricsAgent::getAllKeys) 100% CPU spin
//   - Privilege-checked CHLS writes hooked cleanly to MuyuChargePolicy via exported extern "C" hooks
//   - MSHP=1 read-only key for macOS High Power Mode support
//   - Backward-compatible handleSmcKeyCall() + shouldSkipSmcStandIn() helpers.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "SmcChargeLimit.h"

namespace muyu_smc {

// Legacy byte-offset constants retained for compatibility with platform_helpers_host.
constexpr size_t kSmcKeyAt      = 0x00u;
constexpr size_t kSmcDataSizeAt = 0x1cu;
constexpr size_t kSmcDataTypeAt = 0x20u;
constexpr size_t kSmcDataAttrAt = 0x24u;
constexpr size_t kSmcResultAt   = 0x28u;
constexpr size_t kSmcStatusAt   = 0x29u;
constexpr size_t kSmcCommandAt  = 0x2au;
constexpr size_t kSmcBytesAt    = 0x30u;
constexpr size_t kSmcMinBytes   = kSmcBytesAt + 1u;
constexpr size_t kSmcMaxBytes   = 0x200u;

constexpr uint8_t kSmcCmdRead     = kSmcCmdReadBytes;
constexpr uint8_t kSmcCmdKeyInfo  = kSmcCmdReadKeyInfo;
constexpr uint8_t kSmcSuccess     = kSmcResultOk;
constexpr uint8_t kSmcKeyNotFound = kSmcResultNotFound;

struct SmcKeyDesc {
    uint32_t key;
    uint32_t type;
    uint8_t  size;
    uint8_t  attributes;
};

// Finite SMC key table. MSHP is last so toggling mshpEnabled adjusts count cleanly
// without shifting lower indices.
constexpr SmcKeyDesc kSmcKeyTable[] = {
    {kSmcKeyCount, kSmcTypeUi32, 4u, kSmcAttrRead},
    {kSmcKeyB0av,  kSmcTypeUi16, 2u, kSmcAttrReadGauge},
    {kSmcKeyChce,  kSmcTypeFlag, 1u, kSmcAttrRead},
    {kSmcKeyBsec,  kSmcTypeUi8,  1u, kSmcAttrRead},
    {kSmcKeyChls,  kSmcTypeHex,  2u, kSmcAttrReadWrite},
    {kSmcKeyMshp,  kSmcTypeUi8,  1u, kSmcAttrRead},
};

constexpr uint32_t kSmcKeyTableFullCount = sizeof(kSmcKeyTable) / sizeof(kSmcKeyTable[0]);
static_assert(kSmcKeyTableFullCount == 6u, "expected 6 finite SMC keys");

constexpr uint32_t smcKeyCount(bool mshpEnabled)
{
    return mshpEnabled ? kSmcKeyTableFullCount : (kSmcKeyTableFullCount - 1u);
}

inline const SmcKeyDesc *smcKeyAt(uint32_t index, bool mshpEnabled)
{
    const uint32_t count = smcKeyCount(mshpEnabled);
    return index < count ? &kSmcKeyTable[index] : nullptr;
}

inline const SmcKeyDesc *smcFindKey(uint32_t key, bool mshpEnabled)
{
    const uint32_t count = smcKeyCount(mshpEnabled);
    for (uint32_t i = 0; i < count; ++i) {
        if (kSmcKeyTable[i].key == key) return &kSmcKeyTable[i];
    }
    return nullptr;
}

struct SmcRuntimeState {
    uint32_t chargeLimit = 0u;      // 0 or 20..100
    uint8_t  chargeFlags = 0u;      // CHLS byte 1
    bool     gaugeValid = false;    // true once PMIC gauge snapshot is available
    bool     externalCharger = false;
    uint16_t voltageMv = 0u;        // battery average voltage in mV
    bool     mshpEnabled = true;    // expose MSHP=1
};

enum class SmcCallStatus : uint8_t {
    Ok = 0,
    BadArgument,
    NotPrivileged,
    NotWritable,
    NotReady,
    Unsupported,
};

struct SmcCallResult {
    SmcCallStatus  status = SmcCallStatus::Ok;
    bool           knownKey = false;
    bool           isKeyEnum = false;
    bool           applyChls = false;
    SmcChargeLimit chls{};
};

struct SmcEndpointArgs {
    uint32_t    selector = 0u;
    const void *input = nullptr;
    uint32_t    inputSize = 0u;
    void       *output = nullptr;
    uint32_t    outputSize = 0u;
    uint32_t    scalarInputCount = 0u;
    uint32_t    scalarOutputCount = 0u;
    bool        hasInputDescriptor = false;
    bool        hasOutputDescriptor = false;
    bool        active = true;
};

struct SmcEndpointResult {
    SmcCallStatus  status = SmcCallStatus::Ok;
    uint32_t       key = 0u;
    uint8_t        cmd = 0u;
    uint8_t        smcResult = kSmcResultOk;
    bool           knownKey = false;
    bool           isKeyEnum = false;
    bool           applyChls = false;
    SmcChargeLimit chls{};
    uint32_t       outputSize = 0u;
    SmcKeyData     out{};
};

inline uint32_t getLe32(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline void putLe32(uint8_t *p, uint32_t v)
{
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
    p[2] = uint8_t(v >> 16);
    p[3] = uint8_t(v >> 24);
}

// Evaluates a selector-2 SMCKeyData call against the finite key table and privilege state.
inline SmcCallResult smcCall(const SmcKeyData &in, const SmcRuntimeState &state,
                             const SmcClientAccess &access, SmcKeyData &out)
{
    SmcCallResult res;
    out = {};
    out.data8 = in.data8;

    // Handle GET_KEY_FROM_INDEX (cmd 8) before key lookup so PerfPowerServices / libSMC
    // enumerates our exact finite key table and terminates cleanly with 0xb8.
    if (in.data8 == kSmcCmdGetKeyFromIndex) {
        res.isKeyEnum = true;
        if (const SmcKeyDesc *desc = smcKeyAt(in.data32, state.mshpEnabled)) {
            out.key = desc->key;
            out.result = kSmcResultOk;
            res.knownKey = true;
        } else {
            out.key = 0u;
            out.result = kSmcResultKeyIndexOutOfBounds;
        }
        return res;
    }

    out.key = in.key;
    const SmcKeyDesc *desc = smcFindKey(in.key, state.mshpEnabled);
    if (!desc) {
        out.dataSize = 0u;
        out.dataType = 0u;
        out.dataAttributes = 0u;
        out.result = kSmcResultNotFound;
        return res;
    }

    res.knownKey = true;
    out.dataSize = desc->size;
    out.dataType = desc->type;
    out.dataAttributes = desc->attributes;
    out.result = kSmcResultOk;

    if (in.data8 == kSmcCmdReadKeyInfo) {
        return res;
    }

    if (in.data8 == kSmcCmdReadBytes) {
        if (in.dataSize != 0u && in.dataSize != desc->size) {
            res.status = SmcCallStatus::BadArgument;
            return res;
        }
        switch (desc->key) {
            case kSmcKeyCount: {
                // #KEY is big-endian ui32 per Apple SMC wire convention.
                const uint32_t cnt = smcKeyCount(state.mshpEnabled);
                out.bytes[0] = uint8_t((cnt >> 24) & 0xffu);
                out.bytes[1] = uint8_t((cnt >> 16) & 0xffu);
                out.bytes[2] = uint8_t((cnt >> 8) & 0xffu);
                out.bytes[3] = uint8_t(cnt & 0xffu);
                return res;
            }
            case kSmcKeyB0av:
                if (!state.gaugeValid) {
                    res.status = SmcCallStatus::NotReady;
                    return res;
                }
                if (state.voltageMv == 0u) {
                    out.result = kSmcResultNotFound;
                    return res;
                }
                out.bytes[0] = uint8_t(state.voltageMv & 0xffu);
                out.bytes[1] = uint8_t((state.voltageMv >> 8) & 0xffu);
                return res;
            case kSmcKeyChce:
                if (!state.gaugeValid) {
                    res.status = SmcCallStatus::NotReady;
                    return res;
                }
                out.bytes[0] = state.externalCharger ? 1u : 0u;
                return res;
            case kSmcKeyBsec:
                out.bytes[0] = 1u;
                return res;
            case kSmcKeyMshp:
                out.bytes[0] = state.mshpEnabled ? 1u : 0u;
                return res;
            case kSmcKeyChls:
                out.bytes[0] = validSmcChargeLimit(state.chargeLimit) ? uint8_t(state.chargeLimit) : 0u;
                out.bytes[1] = state.chargeFlags;
                return res;
            default:
                out.result = kSmcResultNotFound;
                return res;
        }
    }

    if (in.data8 == kSmcCmdWriteBytes) {
        if (desc->key != kSmcKeyChls) {
            res.status = SmcCallStatus::NotWritable;
            return res;
        }
        if (!smcCanWriteChls(access)) {
            res.status = SmcCallStatus::NotPrivileged;
            return res;
        }
        if (in.dataSize != desc->size) {
            res.status = SmcCallStatus::BadArgument;
            return res;
        }
        const SmcChargeLimit next = decodeSmcChargeLimit(in.bytes[0], in.bytes[1]);
        if (!next.valid) {
            res.status = SmcCallStatus::BadArgument;
            return res;
        }
        res.applyChls = true;
        res.chls = next;
        return res;
    }

    res.status = SmcCallStatus::Unsupported;
    return res;
}

// Complete selector 0/1/2 endpoint validator & dispatcher (0x50 and 0xa8 struct ABI).
// Note: when result.applyChls is true, the caller commits to MuyuChargePolicy first and
// then copies result.out into args.output (sized to result.outputSize) only if commit succeeds.
inline SmcEndpointResult smcEndpointCall(const SmcEndpointArgs &args,
                                         const SmcRuntimeState &state,
                                         const SmcClientAccess &access)
{
    SmcEndpointResult res;
    if (!args.active || args.scalarInputCount || args.scalarOutputCount ||
        args.hasInputDescriptor || args.hasOutputDescriptor) {
        res.status = SmcCallStatus::BadArgument;
        return res;
    }
    if (args.selector == kSmcSelOpen || args.selector == kSmcSelClose) {
        if (args.inputSize || args.outputSize) res.status = SmcCallStatus::BadArgument;
        return res;
    }
    if (args.selector != kSmcSelCall) {
        res.status = SmcCallStatus::Unsupported;
        return res;
    }
    if (!args.input || !args.output || !validSmcStructSize(args.inputSize, args.outputSize)) {
        res.status = SmcCallStatus::BadArgument;
        return res;
    }

    SmcKeyData in{};
    memcpy(&in, args.input, sizeof(in));
    res.key = in.key;
    res.cmd = in.data8;

    const SmcCallResult call = smcCall(in, state, access, res.out);
    res.status = call.status;
    res.knownKey = call.knownKey;
    res.isKeyEnum = call.isKeyEnum;
    res.applyChls = call.applyChls;
    res.chls = call.chls;
    res.smcResult = res.out.result;
    if (call.status != SmcCallStatus::Ok) return res;

    res.outputSize = args.outputSize;
    if (!call.applyChls) {
        memset(args.output, 0, args.outputSize);
        memcpy(args.output, &res.out, sizeof(res.out));
    }
    return res;
}

// Legacy minimal MSHP=1 codec retained for compatibility with platform_helpers_host.
inline bool handleSmcKeyCall(const uint8_t *inBuf, size_t inBytes, uint8_t *outBuf, size_t outBytes,
                             bool mshpEnabled = true)
{
    if (!inBuf || !outBuf || inBytes < kSmcMinBytes || inBytes > kSmcMaxBytes ||
        outBytes < kSmcMinBytes || outBytes > kSmcMaxBytes) {
        return false;
    }
    const size_t copyLen = inBytes < outBytes ? inBytes : outBytes;
    for (size_t i = 0; i < copyLen; ++i) outBuf[i] = inBuf[i];
    for (size_t i = copyLen; i < outBytes; ++i) outBuf[i] = 0;
    const uint32_t key = getLe32(outBuf + kSmcKeyAt);
    const uint8_t cmd = outBuf[kSmcCommandAt];
    for (size_t i = kSmcBytesAt; i < outBytes; ++i) outBuf[i] = 0;
    outBuf[kSmcStatusAt] = 0;
    if (mshpEnabled && key == kSmcKeyMshp && (cmd == kSmcCmdKeyInfo || cmd == kSmcCmdRead)) {
        putLe32(outBuf + kSmcDataTypeAt, kSmcTypeUi8);
        outBuf[kSmcDataAttrAt] = kSmcAttrRead;
        putLe32(outBuf + kSmcDataSizeAt, 1u);
        if (cmd == kSmcCmdRead) outBuf[kSmcBytesAt] = 1u;
        outBuf[kSmcResultAt] = kSmcSuccess;
    } else {
        putLe32(outBuf + kSmcDataSizeAt, 0u);
        putLe32(outBuf + kSmcDataTypeAt, 0u);
        outBuf[kSmcDataAttrAt] = 0u;
        outBuf[kSmcResultAt] = kSmcKeyNotFound;
    }
    return true;
}

// Refuse AppleSMC stand-in when ADT /product already declares usb-c-smc-pwr.
inline bool shouldSkipSmcStandIn(bool hasUsbCSmcPwrProp)
{
    return hasUsbCSmcPwrProp;
}

}  // namespace muyu_smc
