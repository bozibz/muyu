// SPDX-License-Identifier: BSD-2-Clause-Patent
// Qualcomm SoundWire v2 transactions and WCD9395 TX port setup.
#include "SoundWire.h"
#include "DualMic.h"

namespace muyucapture {
namespace {

static_assert(sizeof(muyu::micboard::tx_port_mapping) / sizeof(unsigned) >= 1u, "tx_port_mapping must have DP1 entry");
static_assert(muyu::micboard::tx_port_mapping[0] >= 1u &&
                  muyu::micboard::tx_port_mapping[0] <= sizeof(muyu::micboard::tx_sample_interval) / sizeof(unsigned),
              "tx_port_mapping[0] out of tx_sample_interval bounds");
static_assert(sizeof(muyu::micboard::tx_lane) / sizeof(unsigned) ==
                      sizeof(muyu::micboard::tx_sample_interval) / sizeof(unsigned) &&
                  sizeof(muyu::micboard::tx_offset1) / sizeof(unsigned) ==
                      sizeof(muyu::micboard::tx_sample_interval) / sizeof(unsigned) &&
                  sizeof(muyu::micboard::tx_offset2) / sizeof(unsigned) ==
                      sizeof(muyu::micboard::tx_sample_interval) / sizeof(unsigned),
              "SoundWire TX array sizes mismatch");
static_assert(muyu::micboard::tx_lane[muyu::micboard::tx_port_mapping[0] - 1u] < 8u,
              "SoundWire TX lane sentinel/out of range");

constexpr unsigned kFifoStatus = 0x5050, kIrqStatus = 0x5000, kIrqClear = 0x5008;
constexpr unsigned kTransactionErrors = (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7) | (1u << 9) | (1u << 19);
constexpr unsigned kBroadcastDone = 1u << 10;
constexpr unsigned kFrameControl = 0x0f; // 50 rows, 16 columns

unsigned nextCommand(unsigned &last)
{
    if (++last == 15u) last = 0u;
    return last;
}

bool waitBits(const Mmio &io, unsigned off, unsigned mask, unsigned value, unsigned timeoutMs)
{
    unsigned spins = 0;
    const uint64_t until = nowMs() + timeoutMs;
    do {
        if ((io.read(off) & mask) == value) return true;
        if (++spins <= 8) IODelay(20);
        else IOSleep(1);
    } while (nowMs() < until);
    return false;
}

uint64_t deviceId(const Mmio &m, unsigned i)
{
    const uint32_t a = m.read(0x530u + 8u * i), b = m.read(0x534u + 8u * i);
    return (uint64_t(__builtin_bswap32(a)) << 16) | __builtin_bswap16(uint16_t(b));
}

} // namespace

bool SoundWire::start(unsigned expectedUid)
{
    slave = readId = writeId = 0;
    verifiedBank = verifiedMask = faultRegister = faultActual = faultExpected = 0;
    identifier = 0;
    version = master.read(0);
    if ((version >> 24) != 2u) return false;
    master.write(8, 1); // COMP_SW_RESET, self-clearing
    IOSleep(1);
    master.write(0x101c, kFrameControl);
    master.write(0x500, 1);
    master.write(0x1048, (master.read(0x1048) & ~(31u << 17)) | (31u << 17));
    master.write(0x018, 1); // CPU execution environment
    master.write(0x5060, 1);
    master.write(0x314, 7u | (1u << 31));
    master.write(4, 1);
    master.write(4, 2);
    master.write(kIrqClear, ~0u);
    master.write(0x5004, kBroadcastDone | kTransactionErrors);
    master.write(4, 3);
    if (!waitBits(master, 0x5064, 1u, 1u, 100u)) return false;
    writeDepth = (master.read(0x100) >> 10) & 31u;
    if (!writeDepth) return false;
    const uint64_t until = nowMs() + 2000u;
    do {
        const unsigned devices = master.read(0x1090);
        for (unsigned n = 1; n <= 11u; ++n) {
            const unsigned state = (devices >> (2u * n)) & 3u;
            if (state != 1u && state != 2u) continue;
            identifier = deviceId(master, n);
            if (((identifier >> 40) & 15u) == expectedUid &&
                uint16_t(identifier >> 24) == muyu::micboard::manufacturer &&
                uint16_t(identifier >> 8) == muyu::micboard::part) {
                slave = n;
                return true;
            }
        }
        IOSleep(1);
    } while (nowMs() < until);
    return false;
}

bool SoundWire::fifoRoom()
{
    unsigned spins = 0;
    const uint64_t until = nowMs() + 100u;
    do {
        lastIrq = master.read(kIrqStatus);
        if (lastIrq & kTransactionErrors) return false;
        if (((master.read(kFifoStatus) >> 8) & 31u) < writeDepth) return true;
        if (++spins <= 8) IODelay(20);
        else IOSleep(1);
    } while (nowMs() < until);
    return false;
}

bool SoundWire::command(unsigned target, unsigned id, unsigned reg, unsigned data, bool isRead)
{
    lastRegister = reg;
    if (!fifoRoom()) return false;
    const uint32_t packet = (data << 24) | (target << 20) | (id << 16) | reg;
    master.write(isRead ? 0x5024u : 0x5020u, packet);
    return true;
}

bool SoundWire::write(unsigned reg, uint8_t value)
{
    return command(slave, nextCommand(writeId), reg, value, false);
}

bool SoundWire::read(unsigned reg, uint8_t &value)
{
    const unsigned id = nextCommand(readId);
    if (!command(slave, id, reg, 1u, true)) return false;
    unsigned spins = 0;
    const uint64_t until = nowMs() + 100u;
    do {
        lastIrq = master.read(kIrqStatus);
        if (lastIrq & kTransactionErrors) return false;
        if ((master.read(kFifoStatus) >> 16) & 31u) {
            const unsigned answer = master.read(0x5040);
            if (((answer >> 8) & 15u) != id) return false;
            lastResponse = value = uint8_t(answer);
            return true;
        }
        if (++spins <= 8) IODelay(20);
        else IOSleep(1);
    } while (nowMs() < until);
    return false;
}

bool SoundWire::verify(unsigned reg, unsigned mask, unsigned value)
{
    uint8_t actual = 0;
    const bool ok = read(reg, actual);
    if (ok && (actual & mask) == (value & mask)) return true;
    // Preserve the first failed field before the normal rollback overwrites
    // lastRegister and lastResponse with the final bias or clock access.
    if (!faultRegister) {
        faultRegister = reg;
        faultActual = ok ? actual & mask : ~0u;
        faultExpected = value & mask;
    }
    return false;
}

bool SoundWire::update(unsigned reg, unsigned mask, unsigned value)
{
    uint8_t current = 0;
    if (!read(reg, current)) return false;
    const uint8_t desired = uint8_t((current & ~mask) | (value & mask));
    return current == desired || write(reg, desired);
}

bool SoundWire::switchBank(unsigned bank)
{
    const unsigned bit = kBroadcastDone;
    master.write(0x101c + 0x40 * bank, kFrameControl);
    master.write(kIrqClear, bit);
    if (!command(15u, 15u, 0x60u + 0x10u * bank, kFrameControl, false)) return false;
    if (!waitBits(master, kIrqStatus, bit, bit, 100u)) return false;
    master.write(kIrqClear, bit);
    return waitBits(master, 0x104c, 1u, bank, 100u);
}

bool SoundWire::dataBank(unsigned bank, unsigned mask)
{
    // WCD9395's four analog ADCs share slave DP1; the board maps DP1 to a master DIN.
    constexpr unsigned slavePort = 1u;
    const unsigned port = muyu::micboard::tx_port_mapping[slavePort - 1u], i = port - 1u;
    const unsigned slaveBase = 0x100u * slavePort, b = 0x10u * bank;
    const unsigned masterBase = 0x1124u + 0x100u * i, mb = 0x40u * bank;
    const unsigned interval = muyu::micboard::tx_sample_interval[i], lane = muyu::micboard::tx_lane[i];
    if (!write(0xe0u + b, 1) || !write(slaveBase + 0x22u + b, uint8_t(interval)) ||
        !write(slaveBase + 0x24u + b, uint8_t(muyu::micboard::tx_offset1[i])) ||
        !write(slaveBase + 0x28u + b, uint8_t(lane)) || !write(slaveBase + 0x20u + b, uint8_t(mask)))
        return false;
    const unsigned config =
        (mask << 24) | (muyu::micboard::tx_offset2[i] << 16) | (muyu::micboard::tx_offset1[i] << 8) | interval;
    master.write(masterBase + mb, config);
    master.write(masterBase + 4u + mb, lane);
    master.write(masterBase + 16u + mb, 0xf0u);
    return mask ? verifyBank(bank, mask) :
           master.read(masterBase + mb) == config && verify(slaveBase + 0x20u + b, 255u, mask);
}

bool SoundWire::verifyBank(unsigned bank, unsigned mask)
{
    // Verify the slot timing as well as the channel mask. The WCD shares
    // DP1 between ADC1 and ADC4. A correct mask alone can still give silence.
    constexpr unsigned i = muyu::micboard::tx_port_mapping[0] - 1u;
    constexpr unsigned interval = muyu::micboard::tx_sample_interval[i];
    constexpr unsigned lane = muyu::micboard::tx_lane[i];
    constexpr unsigned offset = muyu::micboard::tx_offset1[i];
    const unsigned port = 0x1124u + 0x100u * i + 0x40u * bank;
    const unsigned config = (mask << 24) | (muyu::micboard::tx_offset2[i] << 16) | (offset << 8) | interval;
    const unsigned b = bank * 0x10u;
    auto check = [&](unsigned reg, unsigned bits, unsigned expected, bool host = false) {
        uint8_t v = 0;
        const bool ok = host || read(reg, v);
        const unsigned actual = host ? master.read(reg) : v;
        if (ok && (actual & bits) == expected) return true;
        if (!faultRegister) {
            faultRegister = reg;
            faultActual = ok ? actual & bits : ~0u;
            faultExpected = expected;
        }
        return false;
    };
    return check(port, ~0u, config, true) && check(port + 4u, 7u, lane, true) &&
           check(0x102u, 15u, 0u) && check(0x103u, 63u, 0u) && check(0xe0u + b, 255u, 1u) &&
           check(0x122u + b, 255u, interval) && check(0x124u + b, 255u, offset) &&
           check(0x128u + b, 7u, lane) && check(0x120u + b, 255u, mask);
}

bool SoundWire::commitBank(unsigned bank, unsigned mask)
{
    if (!dataBank(bank, mask) || !switchBank(bank) || !verifyBank(bank, mask)) return false;
    if ((master.read(0x104cu) & 1u) != bank || (master.read(kIrqStatus) & kTransactionErrors)) return false;
    verifiedBank = bank;
    verifiedMask = mask;
    return true;
}

bool SoundWire::stream(bool enable)
{
    constexpr unsigned sp = 0x100u;
    const unsigned port = muyu::micboard::tx_port_mapping[0];
    unsigned bank = 1u ^ (master.read(0x104c) & 1u);
    if (enable) {
        master.write(0x112c + 0x100u * (port - 1u), 0u);
        if (!update(sp + 2u, 15u, 0u) || !write(sp + 3u, 0u) || !commitBank(bank, 0u)) return false;
        bank ^= 1u;
    }
    return commitBank(bank, enable ? dualmic::kSlotMask : 0u);
}

} // namespace muyucapture
