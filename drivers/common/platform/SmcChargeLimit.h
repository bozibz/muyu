// SPDX-License-Identifier: BSD-2-Clause-Patent
// AppleSMC wire ABI, charge-limit (CHLS) validation, gauge snapshot packing,
// and privilege policy for Xiaomi Pad 7 Pro (muyu).
//
// Clean-room BSD/MIT synthesis from:
//   - yzddmr6/onepluspad-2pro-macos (drivers/soc/power/SmcChargeLimit.h, AppleSMCBridge.cpp, BSD-2-Clause-Patent)
//   - sqlsec/Snapdragon-Hackintosh (tools/stage1-kc/native-display/X1EAppleSmcProto.h, MIT)
//   - limingerf/UniXNU-tb710fu (package/Tb710fuPower/Tb710fuSmc.cpp, BSD-2-Clause-Patent)
//   - mccding/UniXNU-xiaomipad6spro (patches/board/03-smc-standin.patch, BSD-2-Clause-Patent)
//
// Pure freestanding C++20 header (zero IOKit dependencies) so host ASan/UBSan
// tests directly exercise every wire path and privilege check.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace muyu_smc {

constexpr uint32_t smcFourCC(char a, char b, char c, char d)
{
    return (uint32_t(uint8_t(a)) << 24) |
           (uint32_t(uint8_t(b)) << 16) |
           (uint32_t(uint8_t(c)) << 8) |
           uint32_t(uint8_t(d));
}

// Well-known AppleSMC keys exposed by MuyuAppleSmc (finite table).
constexpr uint32_t kSmcKeyCount = smcFourCC('#', 'K', 'E', 'Y');  // Total key count (big-endian ui32)
constexpr uint32_t kSmcKeyB0av  = smcFourCC('B', '0', 'A', 'V');  // Battery average voltage mV (le ui16)
constexpr uint32_t kSmcKeyChce  = smcFourCC('C', 'H', 'C', 'E');  // External charger present (flag)
constexpr uint32_t kSmcKeyBsec  = smcFourCC('B', 'S', 'E', 'C');  // Battery shipping/charge capability (ui8)
constexpr uint32_t kSmcKeyChls  = smcFourCC('C', 'H', 'L', 'S');  // Charge limit SoC + flags (hex_, 2B, R/W)
constexpr uint32_t kSmcKeyMshp  = smcFourCC('M', 'S', 'H', 'P');  // HighPowerMode supported (ui8, 1B)

// AppleSMC data type FourCCs.
constexpr uint32_t kSmcTypeUi8  = smcFourCC('u', 'i', '8', ' ');
constexpr uint32_t kSmcTypeUi16 = smcFourCC('u', 'i', '1', '6');
constexpr uint32_t kSmcTypeUi32 = smcFourCC('u', 'i', '3', '2');
constexpr uint32_t kSmcTypeFlag = smcFourCC('f', 'l', 'a', 'g');
constexpr uint32_t kSmcTypeHex  = smcFourCC('h', 'e', 'x', '_');

// AppleSMC key attributes.
constexpr uint8_t kSmcAttrRead      = 0x80u;
constexpr uint8_t kSmcAttrReadGauge = 0x84u;
constexpr uint8_t kSmcAttrReadWrite = 0xc0u;

// macOS 27.3 libSMC.dylib (type 0, 0xa8) and powerd (type 1, 0x50 / 0xa8) ABI.
constexpr uint32_t kSmcKeyDataBytes   = 0x50u;  // 80 bytes (v1 SMCKeyData)
constexpr uint32_t kSmcKeyDataV2Bytes = 0xa8u;  // 168 bytes (v2 SMCKeyData / libSMC)
constexpr uint32_t kSmcClientTypeLibSmc = 0u;
constexpr uint32_t kSmcClientTypePowerd = 1u;

constexpr uint32_t kSmcSelOpen  = 0u;
constexpr uint32_t kSmcSelClose = 1u;
constexpr uint32_t kSmcSelCall  = 2u;

constexpr uint8_t kSmcCmdReadBytes       = 5u;
constexpr uint8_t kSmcCmdWriteBytes      = 6u;
constexpr uint8_t kSmcCmdGetKeyFromIndex = 8u;
constexpr uint8_t kSmcCmdReadKeyInfo     = 9u;

constexpr uint8_t kSmcResultOk                  = 0x00u;
constexpr uint8_t kSmcResultNotFound            = 0x84u;
constexpr uint8_t kSmcResultKeyIndexOutOfBounds = 0xb8u;

// Aligned with MuyuChargePolicy (0 = disabled, 20..99 = active cap) plus macOS powerd
// convention (100 = full charge / clear limit).
constexpr uint32_t kSmcChargeLimitMinPct = 20u;
constexpr uint32_t kSmcChargeLimitMaxPct = 100u;

constexpr const char *kSmcEntitlementAccess   = "com.apple.private.applesmc.user-access";
constexpr const char *kSmcEntitlementSocLimit = "com.apple.private.iokit.soc-limit";

struct SmcKeyData {
    uint32_t key;             // 0x00: FourCC in host byte order
    uint8_t  vers[6];         // 0x04
    uint8_t  reserved0[2];    // 0x0a
    uint8_t  pLimit[16];      // 0x0c
    uint32_t dataSize;        // 0x1c
    uint32_t dataType;        // 0x20
    uint8_t  dataAttributes;  // 0x24
    uint8_t  reserved1[3];    // 0x25
    uint8_t  result;          // 0x28
    uint8_t  status;          // 0x29
    uint8_t  data8;           // 0x2a: SMC command selector
    uint8_t  reserved2;       // 0x2b
    uint32_t data32;          // 0x2c: key index for cmd 8
    uint8_t  bytes[32];       // 0x30: payload (first 32B; v2 extends to 120B)
};

static_assert(sizeof(SmcKeyData) == kSmcKeyDataBytes, "AppleSMC SMCKeyData size");
static_assert(offsetof(SmcKeyData, key) == 0x00u &&
              offsetof(SmcKeyData, dataSize) == 0x1cu &&
              offsetof(SmcKeyData, dataType) == 0x20u &&
              offsetof(SmcKeyData, dataAttributes) == 0x24u &&
              offsetof(SmcKeyData, result) == 0x28u &&
              offsetof(SmcKeyData, status) == 0x29u &&
              offsetof(SmcKeyData, data8) == 0x2au &&
              offsetof(SmcKeyData, data32) == 0x2cu &&
              offsetof(SmcKeyData, bytes) == 0x30u,
              "AppleSMC SMCKeyData layout mismatch");
static_assert(offsetof(SmcKeyData, bytes) + 120u == kSmcKeyDataV2Bytes,
              "AppleSMC 0xa8 SMCKeyData v2 size");

struct SmcChargeLimit {
    bool     valid = false;
    uint32_t limit = 0u;  // 0 or 20..100
    uint8_t  flags = 0u;  // CHLS byte 1, echoed by READ_BYTES
};

struct SmcChargeState {
    uint32_t limit = 0u;
    uint8_t  flags = 0u;
    bool     valid = false;
};

struct SmcGaugeSnapshot {
    uint16_t voltageMv = 0u;
    bool     externalCharger = false;
    bool     valid = false;
};

struct SmcClientAccess {
    bool hasSmcEntitlement = false;
    bool hasSocLimitEntitlement = false;
    bool isAdmin = false;
};

enum class SmcOpenStatus : uint8_t {
    Allowed = 0,
    Unsupported,
    NotPrivileged,
};

constexpr bool validSmcClientType(uint32_t type)
{
    return type == kSmcClientTypeLibSmc || type == kSmcClientTypePowerd;
}

constexpr bool validSmcStructSize(size_t inBytes, size_t outBytes)
{
    return inBytes == outBytes &&
           (inBytes == kSmcKeyDataBytes || inBytes == kSmcKeyDataV2Bytes);
}

constexpr bool validSmcChargeLimit(uint32_t percent)
{
    return percent == 0u || (percent >= kSmcChargeLimitMinPct && percent <= kSmcChargeLimitMaxPct);
}

// MuyuChargePolicy uses 0 for disabled and 20..99 for active caps; map macOS powerd's
// 100 ("charge to full") to 0 when forwarding to MuyuChargePolicy.
constexpr uint32_t normalizeChargeLimitForPolicy(uint32_t percent)
{
    return (percent >= kSmcChargeLimitMaxPct) ? 0u : percent;
}

inline SmcChargeLimit decodeSmcChargeLimit(uint8_t percent, uint8_t flags)
{
    SmcChargeLimit out;
    out.flags = flags;
    if (!validSmcChargeLimit(percent)) return out;
    out.valid = true;
    out.limit = percent;
    return out;
}

// Open gate: both type 0 (libSMC / PerfPowerServices) and type 1 (powerd) are accepted,
// requiring either com.apple.private.applesmc.user-access or administrator privilege.
inline SmcOpenStatus smcOpenStatus(uint32_t type, const SmcClientAccess &access)
{
    if (!validSmcClientType(type)) return SmcOpenStatus::Unsupported;
    if (access.hasSmcEntitlement || access.isAdmin) return SmcOpenStatus::Allowed;
    return SmcOpenStatus::NotPrivileged;
}

// CHLS write gate: requires either both AppleSMC + soc-limit private entitlements
// (macOS powerd) or administrator privilege (root CLI / MuyuControl helper).
inline bool smcCanWriteChls(const SmcClientAccess &access)
{
    return (access.hasSmcEntitlement && access.hasSocLimitEntitlement) || access.isAdmin;
}

// Atomic packing for charge state: [31:0]=limit, [39:32]=flags, [63]=valid.
constexpr uint64_t packSmcChargeState(uint32_t limit, uint8_t flags, bool valid = true)
{
    return uint64_t(limit) | (uint64_t(flags) << 32) | (valid ? (1ull << 63) : 0ull);
}

constexpr SmcChargeState unpackSmcChargeState(uint64_t packed)
{
    SmcChargeState st;
    st.limit = uint32_t(packed & 0xffffffffull);
    st.flags = uint8_t((packed >> 32) & 0xffull);
    st.valid = ((packed >> 63) & 1ull) != 0ull;
    return st;
}

// Atomic packing for PMIC gauge snapshot (matching Tb710fuSmc layout):
// [15:0]=voltage_mv, [16]=external_charger, [17]=valid.
constexpr uint32_t packSmcGaugeSnapshot(bool valid, bool externalCharger, int32_t voltageMv)
{
    if (!valid) return 0u;
    const uint32_t mv = (voltageMv > 0 && voltageMv <= 65535) ? uint32_t(voltageMv) : 0u;
    return (1u << 17) | ((externalCharger ? 1u : 0u) << 16) | mv;
}

constexpr SmcGaugeSnapshot unpackSmcGaugeSnapshot(uint32_t packed)
{
    SmcGaugeSnapshot snap;
    snap.valid = ((packed >> 17) & 1u) != 0u;
    snap.externalCharger = ((packed >> 16) & 1u) != 0u;
    snap.voltageMv = uint16_t(packed & 0xffffu);
    return snap;
}

inline void formatSmcFourCC(uint32_t fourcc, char out[5])
{
    if (!out) return;
    for (int i = 0; i < 4; ++i) {
        const uint8_t ch = static_cast<uint8_t>((fourcc >> ((3 - i) * 8)) & 0xffu);
        out[i] = (ch >= 0x20u && ch <= 0x7eu) ? static_cast<char>(ch) : '?';
    }
    out[4] = '\0';
}

}  // namespace muyu_smc

// Clean extern "C" bridge exported by ARMPlatformStandIn (which links first in
// collection.py MODULES), allowing MuyuPower (MuyuChargePolicy + Battmgr gauge) to
// register hooks or push gauge updates without any circular or unresolved weak symbols.
struct MuyuSmcPowerHooks {
    uint64_t (*read_charge_state)(void);
    bool     (*set_charge_limit)(uint32_t policy_percent, uint8_t flags);
    uint32_t (*read_gauge_snapshot)(void);
};

extern "C" {
void muyu_smc_register_power_hooks(const MuyuSmcPowerHooks *hooks);
void muyu_smc_update_gauge(bool present, bool external, int32_t voltage_mv);
}
