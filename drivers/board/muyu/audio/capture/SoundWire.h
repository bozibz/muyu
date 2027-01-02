// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#ifndef MUYU_CAPTURE_HOST_TEST
#include <IOKit/IOLib.h>
#include "Hardware.h"
#endif

namespace muyucapture {

using Mmio = muyupcm::Mmio;
using muyupcm::nowMs;

struct SoundWire {
    Mmio master;
    unsigned slave = 0, writeDepth = 0, readId = 0, writeId = 0, version = 0, lastRegister = 0, lastIrq = 0;
    uint64_t identifier = 0;
    uint8_t lastResponse = 0;
    unsigned verifiedBank = 0, verifiedMask = 0;
    unsigned faultRegister = 0, faultActual = 0, faultExpected = 0;

    bool start(unsigned expectedUid);
    bool read(unsigned reg, uint8_t &value);
    bool write(unsigned reg, uint8_t value);
    bool update(unsigned reg, unsigned mask, unsigned value);
    bool verify(unsigned reg, unsigned mask, unsigned value);
    bool stream(bool enable);

private:
    bool fifoRoom();
    bool command(unsigned target, unsigned id, unsigned reg, unsigned data, bool isRead);
    bool switchBank(unsigned bank);
    bool dataBank(unsigned bank, unsigned mask);
    bool verifyBank(unsigned bank, unsigned mask);
    bool commitBank(unsigned bank, unsigned mask);
};

} // namespace muyucapture
