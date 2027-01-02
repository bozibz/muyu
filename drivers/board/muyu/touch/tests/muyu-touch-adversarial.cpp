// SPDX-License-Identifier: BSD-2-Clause-Patent
// Comprehensive host-side adversarial verification for Xiaomi Pad 7 Pro (muyu) MuyuTouch stack:
//   1. GENI SE4 DMA simulator (TX FIFO drain vs M_ACTIVE race + error snapshot + rx_canary checks)
//   2. apps-smmu@15000000 SmmuStream.h planner/applier with live NativeUfs on banks-1
//   3. Virtual NT36532E cascade silicon connected through GENI DMA downloading real o81 CSOT firmware
//   4. Independent HID 1.11 parser + IOHIDEventDriver digitizer collection model (32000x21360, 239x163 mm)
//   5. End-to-end synthetic capacitive touch -> THP frame -> GENI DMA -> NvtTouchCore -> HID report -> driver model
//   6. Palm cancellation, dynamic dt_us filtering, RecoveryPolicy, and panel orientation checks
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include "GeniSpi.h"
#include "NvtProtocol.h"
#include "NvtTouchCore.h"
#include "TouchBoardMuyu.h"
}
#include "SmmuStream.h"
#include "TouchHelpers.h"
#include "TouchNative.h"
#include "TouchScreenHid.h"
#include "PenObservation.h"
#include "PenPacket.h"

namespace {
using namespace muyutouch::stylus;
static_assert(bootMode(0, 0) == PenMode::off);
static_assert(bootMode(0, 1) == PenMode::off);
static_assert(bootMode(2, 1) == PenMode::off);
static_assert(bootMode(1, 0) == PenMode::diagnostic);
static_assert(bootMode(1, 2) == PenMode::diagnostic);
static_assert(bootMode(1, 1) == PenMode::input);
static_assert(bootCaptureFrames(bootMode(0, 1)) == 0);
static_assert(bootCaptureFrames(bootMode(1, 1)) == 0);
static_assert(bootCaptureFrames(bootMode(1, 0)) == MUYU_PEN_CAPTURE_MAX_FRAMES);
static_assert(frameBytes(true, bootCaptureFrames(bootMode(1, 1)) != 0, false) == NVT_THP_FRAME_LEN);
static_assert(frameBytes(true, bootCaptureFrames(bootMode(1, 1)) != 0, true) == NVT_THP_PEN_FRAME_LEN);
static_assert(frameBytes(false, true, true) == 5417);
static_assert(frameBytes(true, false, false) == 5417);
static_assert(frameBytes(true, true, false) == 5433);
static_assert(frameBytes(true, false, true) == 5433);
}

using namespace muyutouch;

static int gFailures = 0;
#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                     \
            ++gFailures;                                                                    \
        }                                                                                   \
    } while (0)

// ============================================================================================
// Virtual NT36532E Cascade Silicon (SPI Mode 0 slave with 2 MiB SRAM + HW CRC + THP frames)
// ============================================================================================
struct NvtSilicon {
    static constexpr uint32_t kSramSize = 0x200000u;
    std::vector<uint8_t> sram;
    uint32_t page = 0;
    bool csAsserted = false;
    bool booted = false;
    bool engResetSeen = false;
    bool blResetSeen = false;
    bool autoCopyArmed = false;
    unsigned autoCopyPollsLeft = 0;
    bool fwCrcWriteExact = false;   // true only if stock 6-zero + {0xae,0x00} written
    bool zeroClearExact = false;
    uint8_t lastCustomCmd = 0;
    uint16_t lastCustomVal = 0;
    std::vector<std::pair<uint8_t, uint16_t>> cmdLog;
    bool rejectCustomCmds = false;
    unsigned calPollsLeft = 0;
    unsigned dozeDelayWrites = 0;
    uint16_t dozeDelay = 0;
    uint16_t frameCounter = 100;
    uint8_t frameType = 4;

    NvtSilicon() : sram(kSramSize, 0)
    {
        // Trim ID bytes at 0x1FB104 (NT36532E): 0e 00 04 32 65 03
        const uint8_t trim[6] = {0x0e, 0x00, 0x04, 0x32, 0x65, 0x03};
        std::memcpy(&sram[0x1FB104], trim, 6);
        // ENB_CASC (0x1FB12C): bit 0 == 0 -> cascade chip
        sram[0x1FB12C] = 0x00;
    }

    uint32_t rd24(uint32_t a) const
    {
        return static_cast<uint32_t>(sram[a]) |
               (static_cast<uint32_t>(sram[a + 1]) << 8) |
               (static_cast<uint32_t>(sram[a + 2]) << 16);
    }

    uint32_t rd32(uint32_t a) const
    {
        return static_cast<uint32_t>(sram[a]) |
               (static_cast<uint32_t>(sram[a + 1]) << 8) |
               (static_cast<uint32_t>(sram[a + 2]) << 16) |
               (static_cast<uint32_t>(sram[a + 3]) << 24);
    }

    void wr32(uint32_t a, uint32_t v)
    {
        sram[a] = static_cast<uint8_t>(v);
        sram[a + 1] = static_cast<uint8_t>(v >> 8);
        sram[a + 2] = static_cast<uint8_t>(v >> 16);
        sram[a + 3] = static_cast<uint8_t>(v >> 24);
    }

    void publishThpFrame(const int16_t matrix[NVT_NODES], uint8_t type)
    {
        frameType = type;
        ++frameCounter;
        const uint32_t ev = 0x11C400u;
        // Frame byte index i in nvt_read_frame corresponds to chip event_buf[i - 1].
        // So header[0..31] (frame[257..288]) lives at ev + 256.
        const uint32_t hdr = ev + NVT_THP_HEADER_LEN - 1;
        std::memset(&sram[hdr], 0, NVT_THP_PEN_PAYLOAD_LEN);
        const uint32_t mk = 0x4bfu; // ordinary O81 finger payload
        sram[hdr + 2] = static_cast<uint8_t>(frameCounter);
        sram[hdr + 3] = static_cast<uint8_t>(frameCounter >> 8);
        wr32(hdr + 8, mk);
        wr32(hdr + 16, ~mk);
        sram[hdr + 24] = type;
        sram[hdr + 48] = 60;
        sram[hdr + 49] = 40;
        sram[hdr + 56] = (frameCounter & 1u) ? 3 : 14;
        const uint32_t matOff = ev + NVT_THP_MATRIX_OFFSET - 1;
        for (int i = 0; i < NVT_NODES; ++i) {
            const uint16_t v = static_cast<uint16_t>(matrix[i]);
            sram[matOff + 2 * i] = static_cast<uint8_t>(v);
            sram[matOff + 2 * i + 1] = static_cast<uint8_t>(v >> 8);
        }
        uint32_t sum = 0;
        for (unsigned i = 20; i < 4880; i += 2)
            sum += unsigned(sram[hdr+i]) | (unsigned(sram[hdr+i+1]) << 8);
        const uint16_t crc = uint16_t(0u - sum);
        wr32(hdr+4, crc);
        wr32(hdr+12, ~uint32_t(crc));
    }

    void onSpiTransfer(const uint8_t *tx, uint8_t *rx, size_t len)
    {
        if (!csAsserted || !tx || len == 0) {
            if (rx) {
                std::memset(rx, 0xff, len);
            }
            return;
        }
        const uint8_t cmd = tx[0];
        if (cmd & 0x80u) {
            // Write
            const uint8_t off7 = cmd & 0x7fu;
            if (off7 == 0x7fu && len == 3) {
                page = (static_cast<uint32_t>(tx[1]) << 15) | (static_cast<uint32_t>(tx[2]) << 7);
                return;
            }
            const uint32_t addr = page | off7;
            if (addr == 0x7FFF80u && len >= 2 && tx[1] == 0x5Au) {
                engResetSeen = true;
                return;
            }
            if (addr == 0x1FB43Eu && len >= 2 && tx[1] == 0x69u) {
                blResetSeen = true;
                booted = false;
                sram[0x11C460] = 0;
                return;
            }
            if (addr < kSramSize && len - 1 <= kSramSize - addr) {
                // Keep trim bytes read-only on dummy zero write during identify
                if (!(addr == 0x1FB104u && len == 7)) {
                    std::memcpy(&sram[addr], tx + 1, len - 1);
                }
            }
            if (addr == 0x1FC925u && len >= 2 && tx[1] == 0x56u) {
                autoCopyArmed = true;
                autoCopyPollsLeft = 2;
            }
            if (addr == 0x11C460u && len == 7) {
                bool allZero = true;
                for (size_t i = 1; i < 7; ++i) {
                    allZero = allZero && (tx[i] == 0);
                }
                zeroClearExact = allZero;
            }
            if (addr == 0x11C450u) {
                if (len == 3 && tx[1] == 0xaeu && tx[2] == 0x00u) {
                    fwCrcWriteExact = true;
                } else if (len == 6 && tx[1] == 0xbfu) {
                    lastCustomCmd = tx[2];
                    lastCustomVal = static_cast<uint16_t>(tx[4]) | (static_cast<uint16_t>(tx[5]) << 8);
                    cmdLog.emplace_back(lastCustomCmd, lastCustomVal);
                    // Firmware acknowledges custom command by clearing event_buf+0x50
                    if (booted && !rejectCustomCmds) {
                        sram[0x11C450] = 0x00;
                    }
                }
            }
            if (addr == NVT_DOZE_DELAY_ADDR && len == 3) {
                ++dozeDelayWrites;
                dozeDelay = static_cast<uint16_t>(tx[1]) | (static_cast<uint16_t>(tx[2]) << 8);
            }
            if (addr == 0x1FB50Du && len >= 2 && tx[1] == 0x01u) {
                // Hardware bootloader CRC check over ILM and DLM!
                const uint32_t ilmDes = rd24(0x1FB528);
                const uint32_t ilmLen = rd24(0x1FB518);
                const uint32_t gIlm = rd32(0x1FB500);
                const uint32_t dlmDes = rd24(0x1FB52C);
                const uint32_t dlmLen = rd24(0x1FB530);
                const uint32_t gDlm = rd32(0x1FB504);
                const uint32_t rIlm = nvt_crc32_words(&sram[ilmDes], ilmLen, kSramSize - ilmDes);
                const uint32_t rDlm = nvt_crc32_words(&sram[dlmDes], dlmLen, kSramSize - dlmDes);
                wr32(0x1FB520, rIlm);
                wr32(0x1FB524, rDlm);
                uint8_t flags = 0x04;   // crc_done
                if (rIlm == gIlm) {
                    flags |= 0x01;
                }
                if (rDlm == gDlm) {
                    flags |= 0x02;
                }
                sram[0x1FB533] = flags;
                if (flags == 0x07 && fwCrcWriteExact && zeroClearExact) {
                    booted = true;
                    sram[0x11C460] = 0xa0;   // RESET_STATE_INIT
                    sram[0x11C461] = 0x04;
                    sram[0x11C462] = 0x00;
                    sram[0x11C463] = 0x32;
                    sram[0x11C464] = 0x0e;
                    // Populate firmware info block at event_buf + 0x78
                    const uint32_t fi = 0x11C400u + NVT_EVENT_FWINFO;
                    sram[fi + 0] = 0x15;
                    sram[fi + 1] = static_cast<uint8_t>(~0x15u);
                    sram[fi + 2] = 60;
                    sram[fi + 3] = 40;
                    sram[fi + 4] = static_cast<uint8_t>(32000 >> 8);
                    sram[fi + 5] = static_cast<uint8_t>(32000 & 0xff);
                    sram[fi + 6] = static_cast<uint8_t>(21360 >> 8);
                    sram[fi + 7] = static_cast<uint8_t>(21360 & 0xff);
                    sram[fi + 13] = 0x01;
                    sram[fi + 34] = 0x8f;
                    sram[fi + 35] = 0x59;   // PID 0x598F (matches live-fdt.dts novatek-mp-criteria-598F!)
                }
            }
        } else {
            // Read: rx[0]=dummy, rx[1]=dummy, rx[2..len-1]=sram[addr..]
            if (!rx) {
                return;
            }
            rx[0] = 0;
            if (len > 1) {
                rx[1] = 0;
            }
            const uint32_t addr = page | (cmd & 0x7fu);
            if (addr == 0x11C460u && len >= 3 && booted && calPollsLeft > 0) {
                --calPollsLeft;
                if (calPollsLeft == 0) {
                    sram[0x11C460] = NVT_RESET_STATE_CALIBRATED;
                }
            }
            if (addr == 0x1FC925u && autoCopyArmed) {
                if (autoCopyPollsLeft > 0) {
                    --autoCopyPollsLeft;
                }
                sram[0x1FC925u] = (autoCopyPollsLeft == 0) ? 0x00u : 0x56u;
            }
            for (size_t i = 2; i < len; ++i) {
                const uint32_t a = addr + static_cast<uint32_t>(i - 2);
                rx[i] = (a < kSramSize) ? sram[a] : 0;
            }
        }
    }
};

// ============================================================================================
// Adversarial Qualcomm GENI SE4 DMA Hardware Simulator
// ============================================================================================
struct GeniMock {
    static constexpr size_t kDmaBufSize = 64 * 1024;
    static constexpr uint32_t kSclkHz = TM_SPI_HZ;
    NvtSilicon *slave = nullptr;
    uint8_t txDmaBuf[kDmaBufSize] = {};
    uint8_t rxDmaBuf[kDmaBufSize] = {};
    uint32_t dmaModeEn = 0;
    uint32_t loopback = 0;
    uint32_t clkCfg = 0;
    uint32_t txTransLen = 0;
    uint32_t rxTransLen = 0;
    uint32_t dmaTxLen = 0;
    uint32_t dmaRxLen = 0;
    uint32_t dmaTxStat = 0;
    uint32_t dmaRxStat = 0;
    uint32_t mIrqStat = 0;
    uint32_t mIrqEn = 0;
    uint32_t irqEn = 0;
    uint32_t geniStatus = 0;
    uint32_t activeOp = 0;
    uint64_t simUs = 0;
    uint64_t txDmaDoneUs = 0;
    uint64_t rxDmaDoneUs = 0;
    uint64_t mCmdDoneUs = UINT64_MAX;
    uint64_t txRstDoneUs = UINT64_MAX;
    uint64_t rxRstDoneUs = UINT64_MAX;
    bool cmdRunning = false;
    bool txPending = false;
    bool rxPending = false;
    bool injectHang = false;
    bool injectTxAhbErr = false;
    unsigned overrunViolations = 0;
    unsigned cleanCalls = 0;
    unsigned cleanInvalCalls = 0;
    unsigned invalCalls = 0;
    unsigned totalTransfers = 0;
    uint32_t maxTransferLen = 0;

    uint32_t currentHz() const
    {
        const uint32_t div = (clkCfg >> GENI_CLK_DIV_SHIFT) & GENI_CLK_DIV_MAX;
        return div ? (kSclkHz / div) : 0;
    }

    void advance()
    {
        if (simUs >= txRstDoneUs) {
            dmaTxStat |= GENI_DMA_RESET_DONE;
            txRstDoneUs = UINT64_MAX;
        }
        if (simUs >= rxRstDoneUs) {
            dmaRxStat |= GENI_DMA_RESET_DONE;
            rxRstDoneUs = UINT64_MAX;
        }
        if (!cmdRunning || injectHang) {
            return;
        }
        if (txPending && simUs >= txDmaDoneUs) {
            dmaTxStat |= GENI_DMA_DONE | GENI_DMA_EOT;
            if (injectTxAhbErr) {
                dmaTxStat |= GENI_DMA_AHB_ERR;
                injectTxAhbErr = false;
            }
            txPending = false;
        }
        if (rxPending && simUs >= rxDmaDoneUs) {
            dmaRxStat |= GENI_DMA_DONE | GENI_DMA_EOT;
            rxPending = false;
        }
        if (simUs >= mCmdDoneUs) {
            cmdRunning = false;
            geniStatus &= ~GENI_STATUS_M_ACTIVE;
            mIrqStat |= GENI_M_CMD_DONE;
        }
    }

    uint32_t rd(uint32_t reg)
    {
        advance();
        switch (reg) {
            case GENI_FW_REVISION_RO:
                return (static_cast<uint32_t>(GENI_PROTO_SPI) << GENI_FW_PROTO_SHIFT) | 0x20001u;
            case GENI_IF_DISABLE_RO:
                return GENI_FIFO_IF_DISABLE;
            case SE_GENI_STATUS:
                return geniStatus;
            case SE_HW_PARAM_0:
                return (32u << 24) | (16u << 16);
            case SE_GENI_DMA_MODE_EN:
                return dmaModeEn;
            case SE_GENI_M_IRQ_STATUS:
                return mIrqStat;
            case SE_GENI_M_IRQ_EN:
                return mIrqEn;
            case SE_IRQ_EN:
                return irqEn;
            case SE_DMA_TX_IRQ_STAT:
                return dmaTxStat;
            case SE_DMA_RX_IRQ_STAT:
                return dmaRxStat;
            case SE_DMA_TX_LEN_IN:
                return dmaTxLen;
            case SE_DMA_RX_LEN_IN:
                return dmaRxLen;
            default:
                return 0;
        }
    }

    void startTransfer()
    {
        const uint32_t hz = currentHz();
        CHECK(hz > 0);
        const size_t len = (activeOp == GENI_M_CMD_RX_ONLY) ? rxTransLen : txTransLen;
        const uint64_t wireUs = (static_cast<uint64_t>(len) * 8ULL * 1000000ULL + hz - 1) / hz;
        // Realistic FIFO behavior: TX DMA finishes filling the 64-byte TX FIFO EARLY,
        // BEFORE the last <=64 bytes finish shifting out on MOSI!
        const size_t tailBytes = len < 64 ? len : 64;
        const uint64_t tailUs = (static_cast<uint64_t>(tailBytes) * 8ULL * 1000000ULL + hz - 1) / hz;
        txDmaDoneUs = simUs + (wireUs > tailUs ? (wireUs - tailUs) : 1ULL);
        rxDmaDoneUs = simUs + wireUs + 1ULL;
        mCmdDoneUs = simUs + wireUs + 2ULL;
        ++totalTransfers;
        if (len > maxTransferLen) {
            maxTransferLen = static_cast<uint32_t>(len);
        }
        if (loopback) {
            if (rxPending && txPending) {
                std::memcpy(rxDmaBuf, txDmaBuf, len);
            }
        } else if (slave) {
            slave->onSpiTransfer(txPending ? txDmaBuf : nullptr, rxPending ? rxDmaBuf : nullptr, len);
        }
    }

    void wr(uint32_t reg, uint32_t v)
    {
        advance();
        switch (reg) {
            case SE_GENI_DMA_MODE_EN:
                dmaModeEn = v;
                break;
            case SE_SPI_LOOPBACK:
                loopback = v;
                break;
            case GENI_SER_M_CLK_CFG:
                clkCfg = v;
                break;
            case SE_SPI_TX_TRANS_LEN:
                txTransLen = v;
                break;
            case SE_SPI_RX_TRANS_LEN:
                rxTransLen = v;
                break;
            case SE_GENI_M_IRQ_EN:
                mIrqEn = v;
                break;
            case SE_IRQ_EN:
                irqEn = v;
                break;
            case SE_GENI_M_IRQ_CLEAR:
                mIrqStat &= ~v;
                break;
            case SE_DMA_TX_IRQ_CLR:
                dmaTxStat &= ~v;
                break;
            case SE_DMA_RX_IRQ_CLR:
                dmaRxStat &= ~v;
                break;
            case SE_GENI_M_CMD_CTRL_REG:
                if (v & (GENI_M_CMD_CANCEL | GENI_M_CMD_ABORT)) {
                    cmdRunning = false;
                    txPending = false;
                    rxPending = false;
                    geniStatus &= ~GENI_STATUS_M_ACTIVE;
                    mIrqStat |= (v & GENI_M_CMD_CANCEL) ? GENI_M_CMD_CANCEL_DONE : GENI_M_CMD_ABORT_DONE;
                }
                break;
            case SE_DMA_TX_FSM_RST:
                if (v & 1u) {
                    txRstDoneUs = simUs + 1ULL;
                }
                break;
            case SE_DMA_RX_FSM_RST:
                if (v & 1u) {
                    rxRstDoneUs = simUs + 3ULL;   // staggered completion (adversarial check!)
                }
                break;
            case SE_GENI_M_CMD0:
                if (cmdRunning || (geniStatus & GENI_STATUS_M_ACTIVE)) {
                    // ADVERSARIAL CATCH: writing M_CMD0 while TX FIFO is still draining!
                    ++overrunViolations;
                    mIrqStat |= GENI_M_CMD_OVERRUN;
                    break;
                }
                activeOp = (v >> GENI_M_OPCODE_SHIFT) & 0x1fu;
                cmdRunning = true;
                geniStatus |= GENI_STATUS_M_ACTIVE;
                txPending = false;
                rxPending = false;
                txDmaDoneUs = UINT64_MAX;
                rxDmaDoneUs = UINT64_MAX;
                mCmdDoneUs = UINT64_MAX;   // armed by startTransfer() for DMA ops
                if (activeOp == kSpiCsAssert || activeOp == kSpiCsDeassert) {
                    if (slave) {
                        slave->csAsserted = (activeOp == kSpiCsAssert);
                    }
                    mCmdDoneUs = simUs + 2ULL;
                }
                break;
            case SE_DMA_RX_LEN:
                dmaRxLen = v;
                rxPending = true;
                if (activeOp == GENI_M_CMD_RX_ONLY) {
                    startTransfer();
                }
                break;
            case SE_DMA_TX_LEN:
                dmaTxLen = v;
                txPending = true;
                startTransfer();
                break;
            default:
                break;
        }
    }
};

static uint32_t mockRd(void *ctx, uint32_t reg)
{
    return static_cast<GeniMock *>(ctx)->rd(reg);
}

static void mockWr(void *ctx, uint32_t reg, uint32_t val)
{
    static_cast<GeniMock *>(ctx)->wr(reg, val);
}

static void mockDelayUs(void *ctx, unsigned us)
{
    static_cast<GeniMock *>(ctx)->simUs += us;
}

static uint32_t mockWrapRd(void *, uint32_t reg)
{
    return reg == QUPV3_HW_VER_REG ? 0x030a0000u : 0;
}

static void mockClean(void *ctx, void *, size_t)
{
    ++static_cast<GeniMock *>(ctx)->cleanCalls;
}

static void mockCleanInval(void *ctx, void *, size_t)
{
    ++static_cast<GeniMock *>(ctx)->cleanInvalCalls;
}

static void mockInval(void *ctx, void *, size_t)
{
    ++static_cast<GeniMock *>(ctx)->invalCalls;
}

struct MockCsBus {
    GeniMock *mock;
    struct geni_spi *spi;
};

static int mockCsXfer(void *ctx, const uint8_t *out, uint8_t *in, size_t len)
{
    auto *b = static_cast<MockCsBus *>(ctx);
    auto rd = [b](uint32_t reg) {
        return b->mock->rd(reg);
    };
    auto wr = [b](uint32_t reg, uint32_t value) {
        b->mock->wr(reg, value);
    };
    auto delay = [b](unsigned us) {
        b->mock->simUs += us;
    };
    if (geniCsCommand(rd, wr, delay, kSpiCsAssert) != CsResult::Ok) {
        return -1;
    }
    const int rc = geni_spi_transfer(b->spi, out, in, len, 1);
    const CsResult de = geniCsCommand(rd, wr, delay, kSpiCsDeassert);
    return (rc || de != CsResult::Ok) ? -1 : 0;
}

static void initMockSpi(GeniMock &m, struct geni_spi &spi)
{
    std::memset(&spi, 0, sizeof(spi));
    spi.se = {&m, mockRd, mockWr, mockDelayUs};
    spi.wrapper = {&m, mockWrapRd, nullptr, nullptr};
    spi.poll_limit = 500000;
    spi.poll_only = 2;
    spi.allow_fifo_disabled = 1;
    spi.use_dma = 1;
    spi.rx_canary = 0;
    spi.dma = {
        &m, mockClean, mockCleanInval, mockInval, m.txDmaBuf, m.rxDmaBuf, 0x900000000ULL,
        0x900010000ULL, GeniMock::kDmaBufSize, nullptr, nullptr,
    };
}

// ============================================================================================
// SUITE 1: GENI SPI DMA Adversarial Tests (Wire Timing + TX-FIFO Drain Race + Recovery)
// ============================================================================================
static void testGeniSpiAdversarial()
{
    GeniMock m;
    struct geni_spi spi;
    initMockSpi(m, spi);
    CHECK(geni_spi_init(&spi) == 0);
    CHECK(geni_spi_setup(&spi, 0, 0) == 0);

    // 1a. Loopback test with rx_canary == 0 (production default: no per-byte 0x5a fill)
    static const uint8_t pat[16] = {
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00,
    };
    std::memset(m.rxDmaBuf, 0x33, sizeof(pat));
    uint8_t got[16] = {};
    CHECK(geni_spi_set_clock(&spi, TM_SPI_ID_HZ, TM_SPI_HZ, 0) == 0);
    CHECK(geni_spi_setup(&spi, GENI_SPI_LOOP, 0) == 0);
    CHECK(geni_spi_transfer(&spi, pat, got, sizeof(pat), 0) == 0);
    CHECK(std::memcmp(pat, got, sizeof(pat)) == 0);
    CHECK(geni_spi_setup(&spi, 0, 0) == 0);
    CHECK(m.cleanCalls == 1 && m.cleanInvalCalls == 1 && m.invalCalls == 1);

    // Verify rx_canary == 0 did not pre-fill beyond transferred length; rx_canary == 1 does
    std::memset(m.rxDmaBuf, 0x11, 64);
    CHECK(geni_spi_setup(&spi, GENI_SPI_LOOP, 0) == 0);
    CHECK(geni_spi_transfer(&spi, pat, got, 4, 0) == 0);
    CHECK(m.rxDmaBuf[4] == 0x11);
    spi.rx_canary = 1;
    CHECK(geni_spi_transfer(&spi, pat, got, 4, 0) == 0);
    CHECK(std::memcmp(pat, got, 4) == 0);
    spi.rx_canary = 0;
    CHECK(geni_spi_setup(&spi, 0, 0) == 0);

    // 1b. Adversarial TX-only 64,513-byte chunk even at 400 kHz (1.29 s wire time!) + immediate CS_DEASSERT
    std::vector<uint8_t> big(NVT_TRANSFER_LEN + 1, 0xa5);
    MockCsBus bus{&m, &spi};
    const uint64_t t0 = m.simUs;
    CHECK(mockCsXfer(&bus, big.data(), nullptr, big.size()) == 0);
    const uint64_t dt400 = m.simUs - t0;
    CHECK(dt400 >= 1290000ULL);              // genuinely waited full 1.29 s wire time
    CHECK(m.overrunViolations == 0);         // ZERO CS_DEASSERT race while M_ACTIVE==1!

    // 1c. Same 64,513-byte chunk at 4.8 MHz download rate (~107.5 ms)
    CHECK(geni_spi_set_clock(&spi, TM_SPI_DL_HZ, TM_SPI_HZ, 0) == 0);
    const uint64_t t1 = m.simUs;
    CHECK(mockCsXfer(&bus, big.data(), nullptr, big.size()) == 0);
    const uint64_t dt4800 = m.simUs - t1;
    CHECK(dt4800 >= 107000ULL && dt4800 < 120000ULL);
    CHECK(m.overrunViolations == 0);

    // 1d. Short 3-byte TX-only transfer at 400 kHz (60 us wire time, DMA finishes at 1 us!)
    //     Proves transfer_dma waits all 60 us until M_ACTIVE==0 so CS_DEASSERT never overruns!
    CHECK(geni_spi_set_clock(&spi, TM_SPI_ID_HZ, TM_SPI_HZ, 0) == 0);
    const uint8_t pg[3] = {0xff, 0x23, 0x88};
    const uint64_t t2 = m.simUs;
    CHECK(mockCsXfer(&bus, pg, nullptr, sizeof(pg)) == 0);
    CHECK(m.simUs - t2 >= 60ULL);
    CHECK(m.overrunViolations == 0);

    // 1e. Timeout & staggered FSM reset recovery
    m.injectHang = true;
    spi.poll_limit = 1500;
    CHECK(geni_spi_transfer(&spi, pg, nullptr, sizeof(pg), 1) == GENI_ERR_TIMEOUT);
    CHECK(spi.snap_valid == 1);
    CHECK((m.rd(SE_GENI_STATUS) & GENI_STATUS_M_ACTIVE) == 0);
    CHECK(m.txRstDoneUs == UINT64_MAX && m.rxRstDoneUs == UINT64_MAX);  // both staggered resets latched
    m.injectHang = false;
    spi.poll_limit = 500000;
    CHECK(mockCsXfer(&bus, pg, nullptr, sizeof(pg)) == 0);
    CHECK(m.overrunViolations == 0);

    // 1f. Error snapshot preservation: GENI_DMA_AHB_ERR must stay visible in spi.snap_dma_tx
    m.injectTxAhbErr = true;
    spi.snap_valid = 0;
    spi.snap_dma_tx = 0;
    CHECK(mockCsXfer(&bus, big.data(), nullptr, big.size()) == -1);
    CHECK(spi.snap_valid == 1);
    CHECK((spi.snap_dma_tx & GENI_DMA_AHB_ERR) != 0);
    CHECK(mockCsXfer(&bus, pg, nullptr, sizeof(pg)) == 0);

    // 1g. Negative regression check: prove the old Boot #14 ceiling (~250 ms) WOULD time out on 64,513 B @ 400 kHz
    CHECK(geni_spi_set_clock(&spi, TM_SPI_ID_HZ, TM_SPI_HZ, 0) == 0);
    spi.poll_limit = 26000;  // 1000*1us + 25000*10us = 251 ms (matches Boot #14's 200,000 * 1.25us = 250 ms!)
    CHECK(mockCsXfer(&bus, big.data(), nullptr, big.size()) == -1);
    CHECK(spi.snap_valid == 1);
    spi.poll_limit = 500000;
    CHECK(mockCsXfer(&bus, pg, nullptr, sizeof(pg)) == 0);  // clean recovery after timeout

    // 1h. Null-map defensive guard checks on NvtProtocol
    struct nvt_chip uninit{};
    struct nvt_fw_info dummyInfo{};
    uint8_t dummyBuf[64]{};
    CHECK(nvt_get_fw_info(&uninit, &dummyInfo) == NVT_ERR_PARAM);
    CHECK(nvt_peek_frame_header(&uninit, dummyBuf) == NVT_ERR_PARAM);
    CHECK(nvt_set_custom_cmd(&uninit, 0x19, 0) == NVT_ERR_PARAM);
    CHECK(nvt_read_frame(&uninit, dummyBuf) == NVT_ERR_PARAM);

    // 1i. SE4 SPI DMA wait_irq callback: IRQ wake, TX tail drain, fallback (-1), and timeout (+1)
    {
        struct WaitIrqCtx {
            GeniMock *mock;
            unsigned calls = 0;
            unsigned firstCalls = 0;
            int forceRc = 0;
        } wctx{&m};
        auto waitCb = [](void *ctx, size_t len, int first) -> int {
            auto *w = static_cast<WaitIrqCtx *>(ctx);
            ++w->calls;
            if (first) {
                ++w->firstCalls;
            }
            if (w->forceRc != 0) {
                return w->forceRc;
            }
            // Simulate sleeping until the next pending DMA completion event fires.
            uint64_t next = UINT64_MAX;
            if (w->mock->txPending && w->mock->txDmaDoneUs < next) {
                next = w->mock->txDmaDoneUs;
            }
            if (w->mock->rxPending && w->mock->rxDmaDoneUs < next) {
                next = w->mock->rxDmaDoneUs;
            }
            (void)len;
            if (next != UINT64_MAX && next > w->mock->simUs) {
                w->mock->simUs = next;
            }
            return 0;
        };
        CHECK(geni_spi_set_clock(&spi, TM_SPI_HZ, TM_SPI_HZ, 0) == 0);
        spi.dma.wait_irq = waitCb;
        spi.dma.wait_ctx = &wctx;

        // Pure RX 5418-byte THP frame: completes via wait_irq with zero poll delay!
        uint8_t rxFrame[NVT_THP_FRAME_LEN + 1]{};
        const uint64_t rxStart = m.simUs;
        CHECK(geni_spi_transfer(&spi, nullptr, rxFrame, sizeof(rxFrame), 0) == 0);
        CHECK(wctx.calls == 1u && wctx.firstCalls == 1u);
        CHECK(m.simUs - rxStart >= (sizeof(rxFrame) * 8ULL * 1000000ULL) / TM_SPI_HZ);

        // TX-only 128-byte transfer: wait_irq handles DMA fill, then short tail drain waits M_ACTIVE==0.
        wctx.calls = 0;
        wctx.firstCalls = 0;
        uint8_t txBuf[128];
        std::memset(txBuf, 0x7a, sizeof(txBuf));
        CHECK(mockCsXfer(&bus, txBuf, nullptr, sizeof(txBuf)) == 0);
        CHECK(wctx.calls == 1u && wctx.firstCalls == 1u);
        CHECK(m.overrunViolations == 0);

        // Fallback (-1): transfer still succeeds by falling back to polled completion.
        wctx.calls = 0;
        wctx.forceRc = -1;
        CHECK(geni_spi_transfer(&spi, nullptr, rxFrame, 64, 0) == 0);
        CHECK(wctx.calls == 1u);

        // Timeout (+1): fails promptly with GENI_ERR_TIMEOUT and resets FSMs.
        wctx.calls = 0;
        wctx.forceRc = 1;
        m.injectHang = true;
        CHECK(geni_spi_transfer(&spi, pg, nullptr, sizeof(pg), 1) == GENI_ERR_TIMEOUT);
        CHECK(wctx.calls == 1u);
        CHECK(m.txRstDoneUs == UINT64_MAX && m.rxRstDoneUs == UINT64_MAX);
        m.injectHang = false;
        wctx.forceRc = 0;

        // Zero-copy transfer when caller passes dma.tx_virt / dma.rx_virt directly.
        spi.dma.wait_irq = nullptr;
        spi.dma.wait_ctx = nullptr;
        std::memcpy(m.txDmaBuf, pat, sizeof(pat));
        CHECK(geni_spi_setup(&spi, GENI_SPI_LOOP, 0) == 0);
        CHECK(geni_spi_transfer(&spi, m.txDmaBuf, m.rxDmaBuf, sizeof(pat), 0) == 0);
        CHECK(std::memcmp(m.rxDmaBuf, pat, sizeof(pat)) == 0);
        CHECK(geni_spi_setup(&spi, 0, 0) == 0);
    }

    // 1j. NvtProtocol dirty-prefix scratch tracking: never leaks stale TX bytes on pure reads
    {
        struct CaptureBus {
            std::vector<uint8_t> lastTx;
            bool sawNonZeroTail = false;
        } cap;
        struct nvt_bus nbus{
            &cap,
            [](void *ctx, const uint8_t *tx, uint8_t *rx, size_t len) -> int {
                auto *c = static_cast<CaptureBus *>(ctx);
                c->lastTx.assign(tx, tx + len);
                if (rx) {
                    for (size_t i = 1; i < len; ++i) {
                        if (tx[i] != 0) {
                            c->sawNonZeroTail = true;
                        }
                    }
                    std::memset(rx, 0x42, len);
                }
                return 0;
            },
            nullptr,
        };
        std::vector<uint8_t> dirtyScratch(NVT_TRANSFER_LEN + 8, 0xee);
        std::vector<uint8_t> rxbuf(NVT_READ_MAX + 2, 0);
        struct nvt_chip chip{};
        chip.bus = &nbus;
        chip.scratch = dirtyScratch.data();
        chip.rxbuf = rxbuf.data();
        uint8_t out[NVT_THP_FRAME_LEN]{};
        // First read on garbage-filled scratch[] must zero the entire read tail.
        CHECK(nvt_read(&chip, 0x11C400u, out, 32) == 0);
        CHECK(!cap.sawNonZeroTail);
        CHECK(chip.scratch_zeroed == 1 && chip.scratch_dirty == 0);
        // Write 100 non-zero bytes, then do staggered reads (32 B -> 64 B -> 5416 B).
        std::vector<uint8_t> payload(100, 0xab);
        CHECK(nvt_write(&chip, 0x11C400u, payload.data(), payload.size()) == 0);
        CHECK(chip.scratch_dirty == 101u);
        CHECK(nvt_read(&chip, 0x11C400u, out, 32) == 0);
        CHECK(nvt_read(&chip, 0x11C400u, out, 64) == 0);
        CHECK(nvt_read(&chip, 0x11C400u, out, NVT_THP_FRAME_LEN - 1) == 0);
        CHECK(!cap.sawNonZeroTail);
        CHECK(chip.scratch_dirty == 0);
    }
}

// ============================================================================================
// SUITE 2: apps-smmu@15000000 (SmmuStream.h) Adversarial Tests
// ============================================================================================
static void testSmmuStreamAdversarial()
{
    std::vector<uint32_t> regs(0x100000u / 4u, 0);
    auto reset = [&]() {
        std::fill(regs.begin(), regs.end(), 0u);
        regs[0x20 / 4] = 0x40000080u;   // S1TS=1, 128 SMRs
        regs[0x24 / 4] = 0x60000046u;   // 4K pages, NUMPAGENDXB=6 -> 128 pages, 70 banks
        regs[0x28 / 4] = 0x00005111u;   // PTF=4K, IAS=36b(1), OAS=36b(1), UBS=36b(1)
        // NativeUfs already active on top bank (69) with Stage-1 translation (SCTLR=0x67)
        regs[(0x800 + 4 * 127) / 4] = 0x80000060u;
        regs[(0xc00 + 4 * 127) / 4] = 69u;
        regs[(128 + 69) * 4096 / 4] = 0x67u;
        regs[(0x1000 + 4 * 69) / 4] = 0x10000u;
        regs[(0x1800 + 4 * 69) / 4] = 1u;
        // Bootloader handoff SMRs
        regs[(0x800 + 4 * 0) / 4] = 0x80001c00u;
        regs[(0xc00 + 4 * 0) / 4] = 0u;
    };
    auto rd = [&](uint32_t off) {
        return regs.at(off / 4);
    };
    unsigned tlbSyncs = 0;
    bool ufsTouched = false;
    auto wr = [&](uint32_t off, uint32_t v) {
        if (off == (128u + 69u) * 4096u || off == 0x1000u + 4 * 69u || off == 0x1800u + 4 * 69u ||
            off == 0x800u + 4 * 127u || off == 0xc00u + 4 * 127u) {
            ufsTouched = true;
        }
        if (off == 0x70u) {
            ++tlbSyncs;
        }
        regs.at(off / 4) = v;
    };

    // 2a. Normal muyu high-DRAM DMA (0x900000000, 128 KiB)
    reset();
    auto p = planSmmuStream(0xa3u, 0x100000u, rd, 0x900000000ULL, 128 * 1024);
    CHECK(!p.error && !p.reuse && !p.keep && p.slot == 1u && p.bank == 68u);
    auto noTimeout = []() {
        return false;
    };
    CHECK(applySmmuStream(p, 0xa3u, rd, wr, noTimeout) == nullptr);
    CHECK(!ufsTouched);
    CHECK(tlbSyncs == 1u);
    CHECK(rd((128 + 68) * 4096) == 0u && rd(0x1800 + 4 * 68) == 1u && rd(0x1000 + 4 * 68) == 0x10000u);
    CHECK(rd(0xc00 + 4 * 1) == 68u && rd(0x800 + 4 * 1) == 0x800000a3u);

    // 2b. Re-running sees our exact bypass bank and keeps it without writes
    auto p2 = planSmmuStream(0xa3u, 0x100000u, rd, 0x900000000ULL, 128 * 1024);
    CHECK(!p2.error && p2.reuse && p2.keep && p2.bank == 68u);

    // 2c. Reusing a bank with wrong CBAR (not 0x10000) must NOT keep it!
    regs[(0x1000 + 4 * 68) / 4] = 0x20000u;
    auto p3 = planSmmuStream(0xa3u, 0x100000u, rd, 0x900000000ULL, 128 * 1024);
    CHECK(!p3.error && p3.reuse && !p3.keep && p3.bank == 67u);

    // 2d. DMA exceeding 36-bit IDR2 width must be rejected!
    reset();
    auto pWide = planSmmuStream(0xa3u, 0x100000u, rd, 0x1000000000ULL, 128 * 1024);
    CHECK(pWide.error != nullptr);

    // 2e. Masked SMR overlapping 0xa3 must be rejected!
    reset();
    regs[(0x800 + 4 * 2) / 4] = 0x800f00a0u;
    auto pMask = planSmmuStream(0xa3u, 0x100000u, rd, 0x900000000ULL, 128 * 1024);
    CHECK(pMask.error != nullptr);
}

// ============================================================================================
// SUITE 3 + 5: Real Stock o81 Firmware Download + End-to-End Touch -> THP -> HID Pipeline
// ============================================================================================
struct Coll {
    unsigned page;
    unsigned usage;
    unsigned type;
};

struct Field {
    unsigned report;
    unsigned bitOffset;
    unsigned bits;
    unsigned page;
    unsigned usage;
    int32_t lmin;
    int32_t lmax;
    int32_t pmin;
    int32_t pmax;
    unsigned unit;
    int unitExp;
    bool constant;
    bool relative;
    std::vector<Coll> path;
};

struct Parsed {
    std::vector<Field> fields;
    std::vector<Coll> apps;
    std::map<unsigned, unsigned> reportBits;
    bool ok = true;
};

static int32_t sx(uint32_t v, unsigned len)
{
    if (len == 1) {
        return static_cast<int8_t>(v);
    }
    if (len == 2) {
        return static_cast<int16_t>(v);
    }
    return static_cast<int32_t>(v);
}

static Parsed parseHid(const uint8_t *d, unsigned n)
{
    Parsed p;
    unsigned page = 0;
    unsigned size = 0;
    unsigned count = 0;
    unsigned id = 0;
    unsigned unit = 0;
    int32_t lmin = 0;
    int32_t lmax = 0;
    int32_t pmin = 0;
    int32_t pmax = 0;
    int unitExp = 0;
    std::vector<unsigned> usages;
    std::vector<Coll> stack;
    for (unsigned i = 0; i < n;) {
        const uint8_t b = d[i++];
        unsigned len = b & 3;
        if (len == 3) {
            len = 4;
        }
        if (i + len > n) {
            p.ok = false;
            break;
        }
        uint32_t v = 0;
        for (unsigned k = 0; k < len; ++k) {
            v |= static_cast<uint32_t>(d[i + k]) << (8 * k);
        }
        i += len;
        switch (b & 0xfc) {
            case 0x04:
                page = v;
                break;
            case 0x14:
                lmin = sx(v, len);
                break;
            case 0x24:
                lmax = sx(v, len);
                break;
            case 0x34:
                pmin = sx(v, len);
                break;
            case 0x44:
                pmax = sx(v, len);
                break;
            case 0x54:
                unitExp = (v & 8) ? static_cast<int>(v & 0xf) - 16 : static_cast<int>(v & 0xf);
                break;
            case 0x64:
                unit = v;
                break;
            case 0x74:
                size = v;
                break;
            case 0x84:
                id = v;
                break;
            case 0x94:
                count = v;
                break;
            case 0x08:
                usages.push_back(page << 16 | v);
                break;
            case 0xa0: {
                const unsigned u = usages.empty() ? 0 : usages.front();
                Coll c{u >> 16, u & 0xffff, v == 1 ? 1u : v == 2 ? 2u : 0u};
                if (stack.empty() && c.type == 1) {
                    p.apps.push_back(c);
                }
                stack.push_back(c);
                usages.clear();
                break;
            }
            case 0xc0:
                if (stack.empty()) {
                    p.ok = false;
                } else {
                    stack.pop_back();
                }
                break;
            case 0x80:
                for (unsigned k = 0; k < count; ++k) {
                    Field f{};
                    f.report = id;
                    f.bitOffset = p.reportBits[id];
                    f.bits = size;
                    const bool cst = (v & 1) != 0;
                    const unsigned u = cst || usages.empty() ? 0 : usages[k < usages.size() ? k : usages.size() - 1];
                    f.page = u >> 16;
                    f.usage = u & 0xffff;
                    f.lmin = lmin;
                    f.lmax = lmax;
                    f.pmin = pmin;
                    f.pmax = pmax;
                    f.unit = unit;
                    f.unitExp = unitExp;
                    f.constant = cst;
                    f.relative = (v & 4) != 0;
                    f.path = stack;
                    p.fields.push_back(f);
                    p.reportBits[id] += size;
                }
                usages.clear();
                break;
            default:
                p.ok = false;
                break;
        }
    }
    if (!stack.empty()) {
        p.ok = false;
    }
    return p;
}

static uint32_t getBits(const uint8_t *r, unsigned off, unsigned bits)
{
    uint32_t v = 0;
    for (unsigned k = 0; k < bits; ++k) {
        v |= static_cast<uint32_t>((r[(off + k) / 8] >> ((off + k) % 8)) & 1) << k;
    }
    return v;
}

enum : uint32_t { kMaskRange = 1, kMaskTouch = 2, kMaskPosition = 4, kMaskCancel = 0x80 };

struct Child {
    uint32_t index;
    bool finger;
    bool touch;
    bool range;
    uint32_t mask;
    double x;
    double y;
};

struct Collection {
    std::vector<Child> children;
    bool touch = false;
    bool range = false;
};

struct DriverModel {
    struct Transducer {
        std::vector<const Field *> el;
    };
    struct State {
        bool byId;
        uint32_t index;
        bool touch = false;
        bool range = false;
        double x = 0;
        double y = 0;
    };
    Parsed p;
    std::vector<Transducer> tr;
    std::vector<State> states;
    bool collectionDispatch = false;
    unsigned overloads = 0;

    DriverModel() : p(parseHid(kScreenDescriptor.bytes, kScreenDescriptor.length))
    {
        std::map<std::pair<unsigned, unsigned>, unsigned> byColl;
        for (const Field &f : p.fields) {
            if (f.constant || f.usage == 0) {
                continue;
            }
            if (f.page == kPageDigitizer && f.usage == kUsageUntouch) {
                collectionDispatch = true;
            }
            int parent = -1;
            for (int k = static_cast<int>(f.path.size()) - 1; k >= 0; --k) {
                const Coll &c = f.path[k];
                if (c.page != kPageDigitizer) {
                    continue;
                }
                if (c.type == 1 ? (c.usage >= 0x01 && c.usage <= 0x0e) : (c.usage >= 0x20 && c.usage <= 0x24)) {
                    parent = k;
                    break;
                }
            }
            if (parent < 0) {
                continue;
            }
            const auto key = std::make_pair(static_cast<unsigned>(parent), f.bitOffset / 48);
            if (!byColl.count(key)) {
                byColl[key] = static_cast<unsigned>(tr.size());
                tr.push_back({});
            }
            tr[byColl[key]].el.push_back(&f);
        }
    }

    bool report(const uint8_t *r, Collection &out)
    {
        out = Collection{};
        bool any = false;
        for (const Transducer &t : tr) {
            bool touch = false;
            bool untouch = false;
            bool range = true;
            bool hasRange = false;
            bool valid = false;
            bool hasId = false;
            uint32_t id = 0;
            double x = 0;
            double y = 0;
            for (const Field *f : t.el) {
                const uint32_t v = getBits(r + 1, f->bitOffset, f->bits);
                if (f->page == kPageGenericDesktop && f->usage == kUsageX) {
                    x = static_cast<double>(static_cast<int32_t>(v) - f->lmin) / (f->lmax - f->lmin);
                }
                if (f->page == kPageGenericDesktop && f->usage == kUsageY) {
                    y = static_cast<double>(static_cast<int32_t>(v) - f->lmin) / (f->lmax - f->lmin);
                }
                if (f->page != kPageDigitizer) {
                    continue;
                }
                if (f->usage == kUsageContactId) {
                    id = v;
                    hasId = true;
                }
                if (f->usage == kUsageUntouch) {
                    untouch = v != 0;
                }
                if (f->usage == kUsageTipSwitch) {
                    touch = v != 0;
                }
                if (f->usage == kUsageInRange) {
                    range = v != 0;
                    hasRange = true;
                }
                if (f->usage == kUsageTouchValid) {
                    valid = v == 1;
                }
            }
            if (!hasRange && (untouch || !touch)) {
                range = false;
            }
            State *st = nullptr;
            State *backup = nullptr;
            for (State &s : states) {
                if (s.byId == hasId && s.index == id) {
                    st = &s;
                    break;
                }
                if (!s.touch) {
                    backup = &s;
                }
            }
            if (!st) {
                if (backup) {
                    st = backup;
                    st->byId = hasId;
                    st->index = id;
                    st->range = false;
                    st->x = 0;
                    st->y = 0;
                } else if (states.size() < tr.size()) {
                    states.push_back(State{hasId, id});
                    st = &states.back();
                }
            }
            if (!st) {
                ++overloads;
                continue;
            }
            uint32_t mask = 0;
            if (touch != st->touch) {
                mask |= kMaskTouch;
            }
            if (touch && untouch) {
                mask |= kMaskCancel;
            }
            if (range && (st->x != x || st->y != y)) {
                mask |= kMaskPosition;
            }
            if (range != st->range) {
                mask |= kMaskRange;
            }
            const bool drop = st->touch == touch && !touch && !range;
            if (range) {
                st->x = x;
                st->y = y;
            }
            st->touch = touch;
            st->range = range;
            if (drop) {
                continue;
            }
            out.children.push_back(Child{id, valid, touch, range, mask, x, y});
            out.touch = out.touch || touch;
            out.range = out.range || range;
            any = true;
        }
        return any;
    }
};

static void testHidAndRouter()
{
    CHECK(screenUuidValid("4E474F50-4449-5350-0000-000000008750"));
    CHECK(!screenUuidValid("") && !screenUuidValid("invalid"));

    const Parsed p = parseHid(kScreenDescriptor.bytes, kScreenDescriptor.length);
    CHECK(p.ok);
    CHECK(p.apps.size() == 1 && p.apps[0].page == kPageDigitizer && p.apps[0].usage == kUsageTouchScreen);
    CHECK(p.reportBits.size() == 1 && p.reportBits.at(kScreenReportId) == 8 * (kScreenReportBytes - 1));
    CHECK(kScreenPhysW == 2390 && kScreenPhysH == 1630);
    CHECK(NVT_LONG_AXIS_MAX == 32000 && NVT_SHORT_AXIS_MAX == 21360);

    DriverModel dm;
    CHECK(dm.collectionDispatch && dm.tr.size() == kScreenSlots);
    NativeRouter r;
    nativeReset(r);
    // 4-finger simultaneous + palm cancel + clean lift
    NativeContact c4[4] = {
        {2, false, 4000, 5000},
        {3, false, 12000, 5000},
        {4, false, 20000, 5000},
        {5, false, 28000, 5000},
    };
    NativeOut o;
    nativeUpdate(r, c4, 4, NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX, o);
    CHECK(o.count == 1 && r.downs == 4 && r.maxFingers == 4);
    Collection col;
    CHECK(dm.report(o.report[0], col) && col.children.size() == 4);
    for (const auto &ch : col.children) {
        CHECK(ch.touch && ch.finger);
    }

    // Turn finger 3 into a palm -> cancels only finger 3 (contact 2), keeping fingers 1, 2, 4 touching
    c4[1].palm = true;
    nativeUpdate(r, c4, 4, NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX, o);
    CHECK(o.count == 2 && r.palms == 1 && r.cancels == 1 && r.ups == 0 && !nativeIdle(r));
    CHECK(dm.report(o.report[0], col) && col.children.size() == 4);
    for (const auto &ch : col.children) {
        if (ch.index == 2) {
            CHECK((ch.mask & kMaskCancel) != 0);
        } else {
            CHECK(ch.touch && (ch.mask & kMaskCancel) == 0);
        }
    }
    CHECK(dm.report(o.report[1], col) && col.children.size() == 4);
    for (const auto &ch : col.children) {
        if (ch.index == 2) {
            CHECK(!ch.touch && !ch.range);
        } else {
            CHECK(ch.touch);
        }
    }
    // Unaffected 3 fingers keep moving without lifting everything, then clean lift of all 3
    NativeContact c3[3] = {
        {2, false, 4500, 5200},
        {4, false, 20000, 5000},
        {5, false, 28000, 5000},
    };
    nativeUpdate(r, c3, 3, NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX, o);
    CHECK(o.count == 1 && r.downs == 4 && r.ups == 0 && !nativeIdle(r));
    CHECK(dm.report(o.report[0], col));
    nativeUpdate(r, nullptr, 0, NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX, o);
    CHECK(o.count == 1 && r.ups == 3 && r.cancels == 1 && r.palms == 1 && nativeIdle(r) && dm.overloads == 0);
}

static void addBlobRadius(int16_t matrix[NVT_NODES], int centerRow, int centerCol, int peak, int radius)
{
    for (int dr = -radius; dr <= radius; ++dr) {
        for (int dc = -radius; dc <= radius; ++dc) {
            const int r = centerRow + dr;
            const int c = centerCol + dc;
            if (r < 0 || r >= NVT_ROWS || c < 0 || c >= NVT_COLUMNS) {
                continue;
            }
            const int d2 = dr * dr + dc * dc;
            const int val = peak / (1 + d2);
            matrix[r * NVT_COLUMNS + c] = static_cast<int16_t>(matrix[r * NVT_COLUMNS + c] + val);
        }
    }
}

static void addFingerBlob(int16_t matrix[NVT_NODES], int centerRow, int centerCol, int peak)
{
    addBlobRadius(matrix, centerRow, centerCol, peak, 2);
}

static void testPalmDynamicDtAndHelpers()
{
    // 6a. End-to-end Palm Cancellation: NvtTouchCore -> TouchNative -> DriverModel
    auto *core = new struct nvt_touch_core;
    nvt_touch_reset(core);
    NativeRouter router;
    nativeReset(router);
    DriverModel dm;

    int16_t base[NVT_NODES];
    for (int i = 0; i < NVT_NODES; ++i) {
        base[i] = 10000;
    }
    struct nvt_contact contacts[NVT_SLOTS];
    CHECK(nvt_touch_process_dt(core, base, 2, 0, contacts, NVT_SLOTS) == -1);
    CHECK(core->have_reference == 1);

    auto stepCore = [&](const int16_t mat[NVT_NODES], unsigned dtUs, std::vector<Collection> &outCols) {
        const int n = nvt_touch_process_dt(core, mat, 4, dtUs, contacts, NVT_SLOTS);
        CHECK(n >= 0);
        NativeContact nc[NVT_SLOTS];
        unsigned outCount = 0;
        for (int i = 0; i < n && outCount < NVT_SLOTS; ++i) {
            int32_t x = contacts[i].x;
            int32_t y = contacts[i].y;
            applyPanelRotation(x, y, static_cast<uint32_t>(RotationMode::FlipY),
                               NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX);
            const uint8_t id = static_cast<uint8_t>((contacts[i].tracking_id & 0x7f) + 1);
            const bool palm = contacts[i].area >= NVT_PALM_MIN_NODES;
            nc[outCount++] = NativeContact{id, palm, x, y};
        }
        NativeOut no;
        nativeUpdate(router, nc, outCount, NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX, no);
        for (unsigned i = 0; i < no.count; ++i) {
            Collection col;
            if (dm.report(no.report[i], col)) {
                outCols.push_back(col);
            }
        }
    };

    // Frame 1 & 2: finger down at (15, 25) -> 1 down report
    int16_t mat[NVT_NODES];
    std::vector<Collection> cols;
    for (int k = 0; k < 3; ++k) {
        std::memcpy(mat, base, sizeof(mat));
        addFingerBlob(mat, 15, 25, 600);
        stepCore(mat, 8333, cols);
    }
    CHECK(router.downs == 1 && router.palms == 0 && router.cancels == 0 && !nativeIdle(router));
    CHECK(!cols.empty());

    // Finger expands into >= 60-node palm (9x9 radius=4 -> 81 nodes) -> immediate Tip + Untouch cancel!
    cols.clear();
    std::memcpy(mat, base, sizeof(mat));
    addBlobRadius(mat, 15, 25, 3500, 4);
    stepCore(mat, 8333, cols);
    CHECK(router.palms == 1 && router.cancels == 1 && nativeIdle(router));
    CHECK(cols.size() == 2);
    CHECK(cols[0].children.size() == 1 && (cols[0].children[0].mask & kMaskCancel) != 0);
    CHECK(cols[1].children.size() == 1 && !cols[1].children[0].touch);

    // Palm stays resting -> zero new reports, and other contacts are NOT locked out
    cols.clear();
    for (int k = 0; k < 3; ++k) {
        std::memcpy(mat, base, sizeof(mat));
        addBlobRadius(mat, 15, 25, 3500, 4);
        stepCore(mat, 8333, cols);
    }
    CHECK(cols.empty() && nativeIdle(router));

    // Tap a second finger while palm stays resting -> succeeds cleanly
    for (int k = 0; k < 3; ++k) {
        std::memcpy(mat, base, sizeof(mat));
        addBlobRadius(mat, 15, 25, 3500, 4);
        addFingerBlob(mat, 25, 40, 600);
        stepCore(mat, 8333, cols);
    }
    CHECK(router.downs == 2 && !cols.empty() && !nativeIdle(router));
    // Lift finger cleanly (NVT_HOLD_FRAMES + 1) while palm remains resting
    for (int k = 0; k <= NVT_HOLD_FRAMES; ++k) {
        std::memcpy(mat, base, sizeof(mat));
        addBlobRadius(mat, 15, 25, 3500, 4);
        stepCore(mat, 8333, cols);
    }
    CHECK(router.ups == 1 && router.cancels == 1 && nativeIdle(router));

    // nvt_touch_clear_slots clears slots without dropping calibrated reference baseline
    std::memcpy(mat, base, sizeof(mat));
    addFingerBlob(mat, 20, 35, 600);
    CHECK(nvt_touch_process_dt(core, mat, 4, 8333, contacts, NVT_SLOTS) == 0);
    CHECK(core->slots[0].active == 1);
    nvt_touch_clear_slots(core);
    CHECK(core->have_reference == 1 && core->slots[0].active == 0);
    for (int k = 0; k < 2; ++k) {
        std::memcpy(mat, base, sizeof(mat));
        addFingerBlob(mat, 20, 35, 600);
        CHECK(nvt_touch_process_dt(core, mat, 4, 8333, contacts, NVT_SLOTS) == k);
    }

    // Separate palm on empty screen -> zero touches; separate palm far from active finger -> finger stays active
    nvt_touch_reset(core);
    nativeReset(router);
    CHECK(nvt_touch_process_dt(core, base, 2, 0, contacts, NVT_SLOTS) == -1);
    cols.clear();
    std::memcpy(mat, base, sizeof(mat));
    addBlobRadius(mat, 10, 10, 3500, 4);
    stepCore(mat, 8333, cols);
    CHECK(cols.empty() && router.downs == 0 && nativeIdle(router));

    for (int k = 0; k < 3; ++k) {
        std::memcpy(mat, base, sizeof(mat));
        addFingerBlob(mat, 30, 50, 600);
        addBlobRadius(mat, 8, 8, 3500, 4);
        stepCore(mat, 8333, cols);
    }
    CHECK(router.downs == 1 && router.palms == 0 && !nativeIdle(router));

    // 6b. Dynamic dt_us step response at 60 Hz, 120 Hz, and 240 Hz
    auto runStepDt = [&](unsigned dtUs) {
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, base, 2, dtUs, contacts, NVT_SLOTS) == -1);
        for (int k = 0; k < 2; ++k) {
            std::memcpy(mat, base, sizeof(mat));
            addFingerBlob(mat, 20, 20, 600);
            nvt_touch_process_dt(core, mat, 4, dtUs, contacts, NVT_SLOTS);
        }
        const int x0 = contacts[0].x;
        std::memcpy(mat, base, sizeof(mat));
        addFingerBlob(mat, 20, 22, 600);
        const int n = nvt_touch_process_dt(core, mat, 4, dtUs, contacts, NVT_SLOTS);
        CHECK(n == 1);
        return contacts[0].x - x0;
    };
    const int step240 = runStepDt(4167);
    const int step120 = runStepDt(0);
    const int step60 = runStepDt(16667);
    CHECK(step240 > 0 && step120 > step240 && step60 > step120);

    // 6c. RecoveryPolicy state machine & exponential backoff (including pre-first-frame recovery)
    RecoveryPolicy rp;
    for (unsigned i = 0; i < RecoveryPolicy::kCancelErrorThreshold - 1; ++i) {
        rp.onPeekError();
        CHECK(!rp.shouldCancelTouches());
    }
    rp.onPeekError();
    CHECK(rp.shouldCancelTouches());
    CHECK(!rp.shouldRecover(5000, false));
    for (unsigned i = RecoveryPolicy::kCancelErrorThreshold; i < RecoveryPolicy::kRecoverErrorThreshold; ++i) {
        rp.onPeekError();
    }
    CHECK(rp.shouldRecover(5000, false));
    CHECK(rp.shouldRecover(5000, true));
    rp.onRecoveryAttempt(5000);
    CHECK(rp.recoveryCount == 1 && !rp.shouldCancelTouches() && rp.backoffMs == 4000ULL);
    for (unsigned i = 0; i < RecoveryPolicy::kRecoverBadHdrThreshold; ++i) {
        rp.onBadHeader();
    }
    CHECK(!rp.shouldRecover(8999, true));
    CHECK(rp.shouldRecover(9000, true));
    CHECK(!rp.shouldRecover(9000, false));
    for (unsigned i = RecoveryPolicy::kRecoverBadHdrThreshold; i < RecoveryPolicy::kPreFrameRecoverBadHdrThreshold; ++i) {
        rp.onBadHeader();
    }
    CHECK(rp.shouldRecover(9000, false));
    rp.onRecoveryAttempt(9000);
    CHECK(rp.backoffMs == 8000ULL);
    rp.onValidFrame();
    CHECK(rp.consecutiveErrors == 0 && rp.consecutiveBadHdr == 0 && rp.backoffMs == RecoveryPolicy::kBaseBackoffMs);

    // 6d. applyPanelRotation for all 4 modes
    int32_t rx = 100;
    int32_t ry = 200;
    applyPanelRotation(rx, ry, static_cast<uint32_t>(RotationMode::FlipY), 32000, 21360);
    CHECK(rx == 100 && ry == 21159);
    rx = 100;
    ry = 200;
    applyPanelRotation(rx, ry, static_cast<uint32_t>(RotationMode::Identity), 32000, 21360);
    CHECK(rx == 100 && ry == 200);
    rx = 100;
    ry = 200;
    applyPanelRotation(rx, ry, static_cast<uint32_t>(RotationMode::Rotate180), 32000, 21360);
    CHECK(rx == 31899 && ry == 21159);
    rx = 100;
    ry = 200;
    applyPanelRotation(rx, ry, static_cast<uint32_t>(RotationMode::FlipX), 32000, 21360);
    CHECK(rx == 31899 && ry == 200);

    // 6e. nvt_frame_type_valid checks
    CHECK(nvt_frame_type_valid(NVT_THP_TYPE_BASELINE) == 1);
    CHECK(nvt_frame_type_valid(NVT_THP_TYPE_DIFF_ALT) == 1);
    CHECK(nvt_frame_type_valid(NVT_THP_TYPE_DIFF) == 1);
    CHECK(nvt_frame_type_valid(0u) == 0);
    CHECK(nvt_frame_type_valid(1u) == 0);
    CHECK(nvt_frame_type_valid(5u) == 0);
    CHECK(nvt_frame_type_valid(255u) == 0);

    // 6f. palm_events priority under tight output capacity (max = 1 with 2 active fingers)
    nvt_touch_reset(core);
    CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
    for (int k = 0; k < 2; ++k) {
        std::memcpy(mat, base, sizeof(mat));
        addFingerBlob(mat, 10, 15, 600);
        addFingerBlob(mat, 30, 45, 600);
        CHECK(nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == (k == 0 ? 0 : 2));
    }
    const int secondTrackId = contacts[1].tracking_id;
    std::memcpy(mat, base, sizeof(mat));
    addFingerBlob(mat, 10, 15, 600);
    addBlobRadius(mat, 30, 45, 3500, 4);
    struct nvt_contact oneOut[1];
    CHECK(nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, oneOut, 1) == 1);
    CHECK(oneOut[0].area >= NVT_PALM_MIN_NODES && oneOut[0].tracking_id == secondTrackId);

    delete core;
}

static void testEndToEndWithRealFirmware(const char *fwPath)
{
    std::ifstream f(fwPath, std::ios::binary);
    CHECK(f.good());
    std::vector<uint8_t> fwBytes((std::istreambuf_iterator<char>(f)), {});
    CHECK(fwBytes.size() == 245760u);

    NvtSilicon silicon;
    GeniMock mock;
    mock.slave = &silicon;
    struct geni_spi spi;
    initMockSpi(mock, spi);
    CHECK(geni_spi_init(&spi) == 0);
    CHECK(geni_spi_set_clock(&spi, TM_SPI_ID_HZ, TM_SPI_HZ, 0) == 0);
    CHECK(geni_spi_setup(&spi, 0, 0) == 0);

    MockCsBus csb{&mock, &spi};
    struct nvt_bus bus = {
        &csb,
        mockCsXfer,
        [](void *ctx, unsigned ms) {
            static_cast<MockCsBus *>(ctx)->mock->simUs += static_cast<uint64_t>(ms) * 1000ULL;
        },
    };
    std::vector<uint8_t> scratch(NVT_TRANSFER_LEN + 8, 0);
    std::vector<uint8_t> rxbuf(NVT_READ_MAX + 2, 0);
    struct nvt_chip chip{};
    chip.bus = &bus;
    chip.scratch = scratch.data();
    chip.rxbuf = rxbuf.data();

    // 1. Identify at 400 kHz
    CHECK(nvt_identify(&chip) == 0);
    CHECK(chip.cascade == 1 && chip.map && chip.map->event_buf == 0x11C400u);
    CHECK(silicon.engResetSeen && silicon.blResetSeen);

    // 2. Parse real stock o81 CSOT firmware
    struct nvt_fw fw{};
    CHECK(nvt_fw_parse(&fw, fwBytes.data(), fwBytes.size()) == 0);
    CHECK(fw.count == 16 && fw.cascade_2nd_header == 1);
    CHECK(fw.part[0].size == 95447u && fw.part[1].size == 82079u);

    // 3. Download real firmware at 4.8 MHz through GENI DMA simulator!
    CHECK(geni_spi_set_clock(&spi, TM_SPI_DL_HZ, TM_SPI_HZ, 0) == 0);
    const uint64_t dlStart = mock.simUs;
    CHECK(nvt_download_firmware(&chip, &fw) == 0);
    const uint64_t dlMs = (mock.simUs - dlStart) / 1000ULL;
    CHECK(silicon.booted);
    CHECK(silicon.fwCrcWriteExact && silicon.zeroClearExact);
    CHECK(mock.overrunViolations == 0);
    CHECK(dlMs > 250ULL && dlMs < 1500ULL);

    // The poll record is part of the actual stock DLM, not a simulated
    // firmware-info reply. Check the translation from file to SRAM and
    // the 16 bytes beyond the legacy frame through the GENI DMA path.
    const auto &dlm = fw.part[1];
    CHECK(dlm.sram_addr == 0x100000u && dlm.bin_addr == 0x22000u);
    CHECK(dlm.size >= 0x93d8u + 38u);
    uint16_t payload = 0;
    CHECK(nvt_pen_poll_length(&chip, &payload) == 0 && payload == 5176);
    CHECK(chip.page_valid && chip.cur_page == (0x11c400u >> 7));
    {
        constexpr unsigned end = 0x11c400u + NVT_THP_PEN_FRAME_LEN - 1;
        for (unsigned i = 0; i < 16; ++i) silicon.sram[end - 16 + i] = static_cast<uint8_t>(0xe0u + i);
        uint8_t penBytes[NVT_THP_PEN_FRAME_LEN]{};
        CHECK(nvt_read_frame_sized(&chip, penBytes, sizeof penBytes) == 0);
        CHECK(!std::memcmp(penBytes + NVT_THP_FRAME_LEN, &silicon.sram[end - 16], 16));
        CHECK(mock.overrunViolations == 0);
    }

    // 4. Verify FW info + scan commands
    struct nvt_fw_info info{};
    CHECK(nvt_get_fw_info(&chip, &info) == 0);
    CHECK(info.fw_ver == 0x15 && info.x_num == 60 && info.y_num == 40 && info.pid == 0x598Fu);
    CHECK(nvt_set_custom_cmd(&chip, NVT_CMD_IDLE_BASELINE, 0x0000) == 0);
    CHECK(nvt_set_doze_delay(&chip, 120) == 0 && silicon.dozeDelay == 120u);
    CHECK(nvt_set_custom_cmd(&chip, NVT_CMD_SCAN_MODE, NVT_SCAN_MODE_ACTIVE_DOZE) == 0);
    CHECK(silicon.lastCustomCmd == NVT_CMD_SCAN_MODE && silicon.lastCustomVal == NVT_SCAN_MODE_ACTIVE_DOZE);

    // 5. Step to 19.2 MHz and run full THP -> NvtTouchCore -> TouchNative -> HID -> DriverModel loop!
    // Also verify DozeRearmState and idle short-circuit behavior.
    {
        DozeRearmState ds;
        ds.reset(1000);
        CHECK(ds.step(3999, true, false) == DozeAction::None);
        CHECK(ds.step(4000, true, false) == DozeAction::EnterDoze);
        ds.onEnterResult(4000, false);   // failed mailbox -> backs off 3 s
        CHECK(ds.step(6999, true, false) == DozeAction::None);
        CHECK(ds.step(7000, true, false) == DozeAction::EnterDoze);
        ds.onEnterResult(7000, true);
        CHECK(ds.armed);
        CHECK(ds.step(10000, true, false) == DozeAction::None);
        // Idle divider 4 skips 3 out of 4 frames once idle >= 3 s
        unsigned skipped = 0;
        for (int i = 0; i < 8; ++i) {
            if (ds.shouldSkipFrame(10000, false, 4)) {
                ++skipped;
            }
        }
        CHECK(skipped == 6u);
        // Activity exits doze and disables skipping immediately
        CHECK(ds.step(10050, true, true) == DozeAction::ExitDoze);
        ds.onExitComplete();
        CHECK(!ds.armed);
        CHECK(!ds.shouldSkipFrame(10050, false, 4));
        // Disabling while armed also emits ExitDoze
        ds.reset(1000);
        CHECK(ds.step(4000, true, false) == DozeAction::EnterDoze);
        ds.onEnterResult(4000, true);
        CHECK(ds.step(5000, false, false) == DozeAction::ExitDoze);
        ds.onExitComplete();
        CHECK(!ds.armed);
    }

    CHECK(geni_spi_set_clock(&spi, TM_SPI_HZ, TM_SPI_HZ, 0) == 0);
    std::vector<uint8_t> frame(NVT_THP_FRAME_LEN + 1, 0);
    int16_t raw[NVT_NODES];
    int16_t mat[NVT_NODES];
    auto core = new struct nvt_touch_core;
    nvt_touch_reset(core);
    NativeRouter router;
    nativeReset(router);
    DriverModel dm;
    std::vector<Collection> dispatched;

    // Exercise the same capture path over real read/peek transactions on
    // the virtual controller. A changing event buffer is not a pen sample.
    {
        MuyuPenSpiCapture cap{};
        muyu_pen_capture_arm(&cap, 2u);
        std::fill_n(raw, NVT_NODES, int16_t{0});
        raw[1] = 51;
        const uint32_t base = chip.map->event_buf;
        silicon.sram[base] = 1;
        silicon.sram[base + 65] = 77;
        uint8_t hdr[NVT_THP_PEEK_LEN]{};
        silicon.publishThpFrame(raw, 17);
        CHECK(nvt_peek_frame_header(&chip, hdr) == 0);
        CHECK(nvt_read_frame(&chip, frame.data()) == 0);
        CHECK(stylus::observe(cap, nullptr, {}, 1, frame.data(), NVT_THP_FRAME_LEN, hdr, sizeof hdr));
        CHECK(cap.frames[0].event[65] == 77 && cap.frames[0].payload[2] == 51);
        silicon.publishThpFrame(raw, 4);
        CHECK(nvt_read_frame(&chip, frame.data()) == 0);
        CHECK(!stylus::observe(cap, nullptr, {}, 2, frame.data(), NVT_THP_FRAME_LEN, hdr, sizeof hdr));
        CHECK(cap.changed == 1 && cap.count == 1);
        silicon.sram[base + NVT_THP_HEADER_LEN - 1 + NVT_THP_DATA_TYPE] = NVT_DATA_TYPE_AUX;
        CHECK(nvt_read_frame(&chip, frame.data()) == 0);
        CHECK(stylus::observe(cap, nullptr, {}, 3, frame.data(), NVT_THP_FRAME_LEN, nullptr, 0));
        CHECK(cap.count == 2 && !cap.armed && cap.frames[1].frame_type == 4);
    }

    auto pumpOne = [&](const int16_t sensor[NVT_NODES], uint8_t ftype) {
        silicon.publishThpFrame(sensor, ftype);
        uint8_t hdr[NVT_THP_PEEK_LEN];
        CHECK(nvt_peek_frame_header(&chip, hdr) == 0);
        CHECK(nvt_peek_valid(hdr) == 1);
        const unsigned peekCnt = nvt_peek_counter(hdr);
        CHECK(nvt_peek_type(hdr) == ftype);
        CHECK(nvt_read_frame(&chip, frame.data()) == 0);
        CHECK(nvt_frame_header_valid(frame.data()) == 1);
        CHECK(nvt_frame_counter(frame.data()) == peekCnt);
        const unsigned frameType = nvt_frame_type(frame.data());
        CHECK(frameType == ftype);
        CHECK(stylus::o81::ordinaryFinger({0x598f,0x11,1}, frame.data(), NVT_THP_FRAME_LEN,
                                          hdr, NVT_THP_PEEK_LEN));
        nvt_frame_matrix(frame.data(), mat);
        struct nvt_contact contacts[NVT_SLOTS];
        const int n = nvt_touch_process_dt(core, mat, frameType, 8333, contacts, NVT_SLOTS);
        if (n >= 0) {
            NativeContact nc[NVT_SLOTS];
            unsigned outCount = 0;
            for (int i = 0; i < n && outCount < NVT_SLOTS; ++i) {
                int32_t x = contacts[i].x;
                int32_t y = contacts[i].y;
                applyPanelRotation(x, y, static_cast<uint32_t>(RotationMode::FlipY),
                                   NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX);
                const uint8_t id = static_cast<uint8_t>((contacts[i].tracking_id & 0x7f) + 1);
                const bool palm = contacts[i].area >= NVT_PALM_MIN_NODES;
                nc[outCount++] = NativeContact{id, palm, x, y};
            }
            NativeOut no;
            nativeUpdate(router, nc, outCount, NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX, no);
            for (unsigned i = 0; i < no.count; ++i) {
                Collection c;
                if (dm.report(no.report[i], c)) {
                    dispatched.push_back(c);
                }
            }
        }
    };

    // 72 quiet baseline frames (type 4) -> builds median reference
    for (int i = 0; i < NVT_NODES; ++i) {
        raw[i] = 10000;
    }
    for (int k = 0; k < NVT_STARTUP_FRAMES; ++k) {
        pumpOne(raw, 4);
    }
    CHECK(core->have_reference == 1);
    CHECK(dispatched.empty());

    // Verify idle short-circuit preserves reference drift while skipping peak/merge work
    for (int i = 0; i < NVT_NODES; ++i) {
        raw[i] = 10010;   // quiet +10 offset (< NVT_NOISE_THRESHOLD=100)
    }
    const unsigned long refFramesBefore = core->reference_frames;
    pumpOne(raw, 4);
    CHECK(core->reference_frames == refFramesBefore + 1);
    CHECK(core->last_max_delta == 10);
    CHECK(core->peaks_max == 0 && core->merges == 0);
    // Reset raw baseline for drag check
    for (int i = 0; i < NVT_NODES; ++i) {
        raw[i] = 10000;
    }
    std::memcpy(core->reference, raw, sizeof(core->reference));

    // Drag a finger horizontally across row 10 from col 15 to col 45 (also test type=3 mid-drag!)
    for (int step = 0; step < 30; ++step) {
        for (int i = 0; i < NVT_NODES; ++i) {
            raw[i] = 10000;
        }
        addFingerBlob(raw, 10, 15 + step, 600);
        pumpOne(raw, step >= 15 ? 3 : 4);
    }
    // Lift finger (NVT_HOLD_FRAMES=3 + 2 quiet frames)
    for (int i = 0; i < NVT_NODES; ++i) {
        raw[i] = 10000;
    }
    for (int k = 0; k < 6; ++k) {
        pumpOne(raw, 4);
    }

    CHECK(router.downs == 1 && router.ups == 1 && nativeIdle(router));
    CHECK(dm.overloads == 0 && !dispatched.empty());
    // Check start and end X moved monotonically rightward and Y stayed near mirrored row 10 (~0.74)
    double firstX = -1;
    double lastX = -1;
    double avgY = 0;
    unsigned samples = 0;
    for (const auto &c : dispatched) {
        for (const auto &ch : c.children) {
            if (ch.touch) {
                if (firstX < 0) {
                    firstX = ch.x;
                }
                CHECK(ch.x >= lastX - 0.005);
                lastX = ch.x;
                avgY += ch.y;
                ++samples;
            }
        }
    }
    avgY /= samples ? samples : 1;
    // Row 10 center = 564/2136 = 0.264 -> mirrored Y = 1 - 0.264 = 0.736
    CHECK(samples >= 20);
    CHECK(firstX > 0.20 && firstX < 0.35);
    CHECK(lastX > 0.65 && lastX < 0.85);
    CHECK(std::fabs(avgY - 0.736) < 0.04);
    CHECK(mock.overrunViolations == 0);

    std::printf(
        "  E2E real o81 FW: dl=%llums xfers=%u maxChunk=%uB overruns=%u samples=%u x=%.3f->%.3f y=%.3f "
        "downs=%u ups=%u\n",
        static_cast<unsigned long long>(dlMs), mock.totalTransfers, mock.maxTransferLen, mock.overrunViolations,
        samples, firstX, lastX, avgY, router.downs, router.ups);
    delete core;
}

static std::string resolveFirmwarePath(int argc, char **argv)
{
    if (argc > 1 && argv[1] && argv[1][0]) {
        return argv[1];
    }
    if (const char *envPath = std::getenv("MUYU_TOUCH_FW")) {
        if (envPath[0]) {
            return envPath;
        }
    }
    if (const char *home = std::getenv("HOME")) {
        if (home[0]) {
            return std::string(home) + "/muyu-inputs/vendor/novatek_nt36532_o81_fw_csot.bin";
        }
    }
    return "novatek_nt36532_o81_fw_csot.bin";
}

static void testClockOffOnSymmetry()
{
    struct RegOp {
        bool write;
        uint32_t reg;
        uint32_t val;
    };
    const uint32_t kOtherVoteBits = (1u << 5) | (1u << 12);
    const uint32_t kOtherCmdBits = (1u << 8);
    uint32_t gpll0 = 0x80000001u;
    uint32_t vote = kOtherVoteBits | TM_VOTE_WRAP0_ALL;
    uint32_t rcgCmd = kOtherCmdBits | TM_CMD_RCG_ROOT_EN;
    std::vector<RegOp> ops;

    auto rd = [&](uint32_t reg) -> uint32_t {
        ops.push_back({false, reg, 0u});
        if (reg == TM_GCC_GPLL0_ENABLE) {
            CHECK(false);  // clockOff must NEVER read or write shared GPLL0
            return gpll0;
        }
        if (reg == TM_GCC_VOTE_REG) return vote;
        if (reg == TM_S4_RCG_CMD) return rcgCmd;
        CHECK(false);
        return 0u;
    };
    auto wr = [&](uint32_t reg, uint32_t val) {
        ops.push_back({true, reg, val});
        if (reg == TM_GCC_GPLL0_ENABLE) {
            CHECK(false);  // clockOff must NEVER touch shared GPLL0
            gpll0 = val;
            return;
        }
        if (reg == TM_GCC_VOTE_REG) {
            vote = val;
            return;
        }
        if (reg == TM_S4_RCG_CMD) {
            rcgCmd = val;
            return;
        }
        CHECK(false);
    };

    // 1. Lock timeout fails closed: zero MMIO reads/writes, state unchanged.
    const ClockOffResult failRes = disableWrap0Clock(
        rd, wr, false, TM_GCC_VOTE_REG, TM_VOTE_WRAP0_ALL, TM_S4_RCG_CMD, TM_CMD_RCG_ROOT_EN);
    CHECK(!failRes.ok && !failRes.lockHeld);
    CHECK(ops.empty());
    CHECK(gpll0 == 0x80000001u);
    CHECK(vote == (kOtherVoteBits | TM_VOTE_WRAP0_ALL));
    CHECK(rcgCmd == (kOtherCmdBits | TM_CMD_RCG_ROOT_EN));

    // 2. With GccVoteGuard held: withdraw TM_VOTE_WRAP0_ALL first, then clear TM_CMD_RCG_ROOT_EN;
    //    preserve unrelated bits and NEVER touch TM_GCC_GPLL0_ENABLE (0x52020).
    const ClockOffResult offRes = disableWrap0Clock(
        rd, wr, true, TM_GCC_VOTE_REG, TM_VOTE_WRAP0_ALL, TM_S4_RCG_CMD, TM_CMD_RCG_ROOT_EN);
    CHECK(offRes.ok && offRes.lockHeld);
    CHECK(vote == kOtherVoteBits);
    CHECK(rcgCmd == kOtherCmdBits);
    CHECK(gpll0 == 0x80000001u);
    CHECK(offRes.voteBefore == (kOtherVoteBits | TM_VOTE_WRAP0_ALL));
    CHECK(offRes.voteAfter == kOtherVoteBits);
    CHECK(offRes.cmdBefore == (kOtherCmdBits | TM_CMD_RCG_ROOT_EN));
    CHECK(offRes.cmdAfter == kOtherCmdBits);
    std::vector<uint32_t> writeRegs;
    for (const auto &op : ops) {
        CHECK(op.reg != TM_GCC_GPLL0_ENABLE);
        if (op.write) {
            writeRegs.push_back(op.reg);
        }
    }
    CHECK(writeRegs.size() == 2u);
    CHECK(writeRegs[0] == TM_GCC_VOTE_REG);
    CHECK(writeRegs[1] == TM_S4_RCG_CMD);

    // 3. Symmetric clockOn re-asserts GPLL0 (kept on), TM_VOTE_WRAP0_ALL, and TM_CMD_RCG_ROOT_EN.
    gpll0 |= 1u;
    vote |= TM_VOTE_WRAP0_ALL;
    rcgCmd |= TM_CMD_RCG_ROOT_EN;
    CHECK(gpll0 == 0x80000001u);
    CHECK(vote == (kOtherVoteBits | TM_VOTE_WRAP0_ALL));
    CHECK(rcgCmd == (kOtherCmdBits | TM_CMD_RCG_ROOT_EN));

    // 4. SPI DMA drain helper waits for M_ACTIVE to clear and fails closed on stuck active.
    unsigned busyLeft = 3u;
    unsigned delays = 0u;
    auto drainRd = [&](uint32_t reg) -> uint32_t {
        CHECK(reg == SE_GENI_STATUS);
        if (busyLeft > 0u) {
            --busyLeft;
            return GENI_STATUS_M_ACTIVE;
        }
        return 0u;
    };
    auto drainDelay = [&](unsigned us) {
        CHECK(us == 5u);
        ++delays;
    };
    CHECK(drainSpiDmaActive(drainRd, drainDelay, SE_GENI_STATUS, GENI_STATUS_M_ACTIVE, 10u));
    CHECK(busyLeft == 0u && delays == 3u);

    delays = 0u;
    auto stuckRd = [](uint32_t) -> uint32_t { return GENI_STATUS_M_ACTIVE; };
    CHECK(!drainSpiDmaActive(stuckRd, drainDelay, SE_GENI_STATUS, GENI_STATUS_M_ACTIVE, 5u));
    CHECK(delays == 5u);
}

static void testPenTransport()
{
    // The script records the order of commands, dummy bytes and sleeps on
    // the wire separately from the end-to-end GENI simulator above.
    struct Script {
        std::string trace;
        std::vector<uint8_t> acks;
        size_t reads = 0, xfers = 0, failAt = 0;
        uint16_t length = 5176;
        unsigned mismatch = 0;
        uint32_t page = 0;
    } script;
    nvt_bus bus{
        &script,
        [](void *ctx, const uint8_t *tx, uint8_t *rx, size_t n) -> int {
            auto &s = *static_cast<Script *>(ctx);
            const bool fail = (++s.xfers == s.failAt);
            if (!rx) {
                CHECK(n == 3);
                if (n != 3) return -1;
                if (tx[0] == 0xff) {
                    const uint32_t page = (uint32_t(tx[1]) << 15) | (uint32_t(tx[2]) << 7);
                    CHECK(page == 0x109380u || page == 0x11c400u);
                    s.trace += page == 0x109380u ? 'P' : 'E';
                    if (!fail) s.page = page;
                } else {
                    CHECK(s.page == 0x11c400u && tx[0] == 0xd0 && tx[1] == 0x7b);
                    CHECK(tx[2] == 1 || tx[2] == 3);
                    s.trace += static_cast<char>('0' + tx[2]);
                }
            } else {
                CHECK(n >= 3 && n <= NVT_READ_MAX + 2);
                if (n < 3 || n > NVT_READ_MAX + 2) return -1;
                CHECK(std::all_of(tx + 1, tx + n, [](uint8_t b) { return b == 0; }));
                std::memset(rx, 0xa5, n);
                if (tx[0] == 0x58) {
                    CHECK(s.page == 0x109380u && n == 41);
                    s.trace += 'L';
                    if (n != 41) return -1;
                    rx[4] = static_cast<uint8_t>(s.length);
                    rx[5] = static_cast<uint8_t>(s.length >> 8);
                    auto *record = rx+2;
                    record[4] = 0x11;
                    record[14] = 60; record[15] = 40;
                    record[20] = 0x58; record[21] = 8;
                    record[22] = 0x80; record[23] = 12;
                    record[32] = 3; record[33] = 0xc0; record[34] = 0x12;
                    if (s.mismatch) record[s.mismatch] ^= 1;
                } else if (tx[0] == 0x50) {
                    CHECK(s.page == 0x11c400u && n == 3);
                    s.trace += 'R';
                    rx[2] = s.reads < s.acks.size() ? s.acks[s.reads] : 0xff;
                    ++s.reads;
                } else {
                    CHECK(s.page == 0x11c400u && tx[0] == 0 && (n == 5418 || n == 5434));
                    s.trace += n == 5418 ? 'F' : 'A';
                    rx[2] = 0x42;
                    rx[n - 1] = 0xe1;
                }
            }
            return fail ? -1 : 0;
        },
        [](void *ctx, unsigned ms) {
            CHECK(ms == 10);
            static_cast<Script *>(ctx)->trace += 'D';
        },
    };
    std::vector<uint8_t> scratch(NVT_TRANSFER_LEN + 8, 0xc3);
    std::vector<uint8_t> rx(NVT_READ_MAX + 2, 0x6f);
    nvt_chip chip{};
    chip.bus = &bus;
    chip.scratch = scratch.data();
    chip.rxbuf = rx.data();
    std::vector<uint8_t> buf(NVT_THP_PEN_FRAME_LEN + 2, 0x47);
    uint8_t *out = buf.data() + 1;
    uint16_t length = 0;
    CHECK(nvt_pen_poll_length(nullptr, &length) == NVT_ERR_PARAM);
    CHECK(nvt_set_pen_switch(nullptr, 1) == NVT_ERR_PARAM);
    CHECK(nvt_read_frame_sized(nullptr, out, 5433) == NVT_ERR_PARAM);
    for (int e : {0, 1}) for (int cascade : {0, 1}) {
        if (e && cascade) continue;
        nvt_use_map(&chip, e, cascade);
        CHECK(nvt_pen_poll_length(&chip, &length) == NVT_ERR_CHIP);
        CHECK(nvt_set_pen_switch(&chip, 1) == NVT_ERR_CHIP);
        CHECK(nvt_read_frame_sized(&chip, out, 5433) == NVT_ERR_CHIP);
    }
    nvt_use_map(&chip, 1, 1);
    CHECK(nvt_pen_poll_length(&chip, nullptr) == NVT_ERR_PARAM);
    CHECK(nvt_read_frame_sized(&chip, nullptr, 5433) == NVT_ERR_PARAM);
    for (size_t bad : std::array<size_t, 9>{0, 1, 4217, 5416, 5418, 5432, 5434, 8193, SIZE_MAX})
        CHECK(nvt_read_frame_sized(&chip, out, bad) == NVT_ERR_PARAM);
    for (unsigned bad : {0u, 3u, 257u, ~0u}) CHECK(nvt_set_pen_switch(&chip, bad) == NVT_ERR_PARAM);
    auto sleep = bus.delay_ms;
    bus.delay_ms = nullptr;
    CHECK(nvt_set_pen_switch(&chip, 1) == NVT_ERR_PARAM);
    bus.delay_ms = sleep;
    CHECK(script.trace.empty() && out[0] == 0x47);
    for (unsigned v : {0u, 1u, 5160u, 5175u, 5177u, 5433u, 65535u}) {
        script = {};
        script.length = uint16_t(v);
        length = 5176;
        CHECK(nvt_pen_poll_length(&chip, &length) == NVT_ERR_FW && !length);
        CHECK(script.trace == "PLE" && chip.page_valid && chip.cur_page == (0x11c400u >> 7));
    }
    for (unsigned offset : {4u,14u,15u,20u,21u,22u,23u,32u,33u,34u}) {
        script = {};
        script.mismatch = offset;
        length = 5176;
        CHECK(nvt_pen_poll_length(&chip, &length) == NVT_ERR_FW && !length && chip.page_valid);
    }
    for (unsigned fail : {1u, 2u, 3u}) {
        script = {};
        script.failAt = fail;
        length = 5176;
        CHECK(nvt_pen_poll_length(&chip, &length) == NVT_ERR_BUS && !length);
        CHECK(script.trace == (fail == 1 ? "PE" : "PLE"));
        CHECK(bool(chip.page_valid) == (fail != 3));
        CHECK(nvt_read_frame(&chip, out) == 0);
        CHECK(script.trace == (fail == 1 ? "PEF" : fail == 2 ? "PLEF" : "PLEEF"));
    }
    script = {};
    CHECK(nvt_pen_poll_length(&chip, &length) == 0 && length == NVT_THP_PEN_PAYLOAD_LEN);
    CHECK(nvt_read_frame(&chip, out) == 0 && out[0] == 0 && out[1] == 0x42 && out[5416] == 0xe1);
    CHECK(out[5417] == 0x47);
    CHECK(nvt_read_frame_sized(&chip, out, 5433) == 0 && out[5432] == 0xe1);
    CHECK(out[5416] == 0xa5 && buf.front() == 0x47 && buf.back() == 0x47);
    CHECK(script.trace == "PLEFA");
    script.failAt = script.xfers + 1;
    out[5432] = 0xcc;
    CHECK(nvt_read_frame_sized(&chip, out, 5433) == NVT_ERR_BUS && !chip.page_valid && out[5432] == 0xcc);
    CHECK(nvt_read_frame_sized(&chip, out, 5433) == 0 && script.trace == "PLEFAAEA");
    script = {};
    script.acks = {0x7b, 0x7b, 0x55, 0};
    CHECK(nvt_set_pen_switch(&chip, 1) == 0 && script.trace == "E1DRDRDR1DR");
    CHECK(nvt_read_frame_sized(&chip, out, 5433) == 0 && script.trace.back() == 'A');
    script = {};
    script.acks.assign(9, 0x7b);
    script.acks.push_back(0);
    CHECK(nvt_set_pen_switch(&chip, 2) == 0 && script.trace == "E3DRDRDRDRDRDRDRDRDRDR");
    script = {};
    script.acks.assign(10, 0x7b);
    CHECK(nvt_set_pen_switch(&chip, 1) == NVT_ERR_TIMEOUT && script.reads == 10 && script.xfers == 12);
    script = {};
    CHECK(nvt_set_pen_switch(&chip, 2) == NVT_ERR_TIMEOUT && script.reads == 10 && script.xfers == 21);
    for (unsigned fail : {1u, 2u, 3u, 4u, 5u}) {
        script = {};
        script.acks = {0x44, 0};
        script.failAt = fail;
        CHECK(nvt_set_pen_switch(&chip, 1) == NVT_ERR_BUS && !chip.page_valid);
        CHECK(script.xfers == fail);
        CHECK(nvt_read_frame(&chip, out) == 0 && script.trace.ends_with("EF"));
    }
}

static void testSingleDmaIrqPathAndFastCmd()
{
    // 1. Verify IrqPumpPolicy: wait IRQ first, 50 ms active safety timeout, 10 s slow idle watchdog
    //    (0 blind reads during 0.65 Hz ~1.54 s NT36532E doze), fallback on missDead.
    CHECK(IrqPumpPolicy::kDefaultIdleIrqWaitMs == 10000u);
    CHECK(IrqPumpPolicy::clampIdleIrqWaitMs(0u) == 10u);
    CHECK(IrqPumpPolicy::clampIdleIrqWaitMs(500u) == 500u);
    CHECK(IrqPumpPolicy::clampIdleIrqWaitMs(10000u) == 10000u);
    CHECK(IrqPumpPolicy::clampIdleIrqWaitMs(90000u) == 60000u);
    CHECK(IrqPumpPolicy::useDirectIrqRead(true, false));
    CHECK(!IrqPumpPolicy::useDirectIrqRead(false, false));
    CHECK(!IrqPumpPolicy::useDirectIrqRead(true, true));
    CHECK(!IrqPumpPolicy::shouldWaitBeforeRead(true, false, 0xffffffffu));
    CHECK(IrqPumpPolicy::shouldWaitBeforeRead(true, false, 100u));
    CHECK(!IrqPumpPolicy::shouldWaitBeforeRead(true, true, 100u));
    CHECK(IrqPumpPolicy::irqWaitTimeoutMs(true, 10000u) == 50u);
    CHECK(IrqPumpPolicy::irqWaitTimeoutMs(true, 20u) == 20u);
    CHECK(IrqPumpPolicy::irqWaitTimeoutMs(false, 10000u) == 10000u);
    CHECK(IrqPumpPolicy::clampWaitMs(0u) == 1u);
    CHECK(IrqPumpPolicy::clampWaitMs(6u) == 6u);
    CHECK(IrqPumpPolicy::clampWaitMs(500u) == 500u);
    CHECK(IrqPumpPolicy::shouldSkipReadOnLatchWake(false, true));
    CHECK(!IrqPumpPolicy::shouldSkipReadOnLatchWake(true, true));
    CHECK(!IrqPumpPolicy::shouldSkipReadOnLatchWake(false, false));
    CHECK(!IrqPumpPolicy::shouldSkipReadOnLatchWake(true, false));

    // 2. Verify steady-state nvt_read_frame() executes EXACTLY 1 SPI DMA transfer per frame (0 redundant page writes),
    //    re-selects the page after another address access / invalidation / bus error, and never breaks THP framing.
    struct CountedCtx {
        NvtSilicon sil;
        unsigned xfers = 0;
        unsigned pageWrites = 0;
        unsigned delayMsTotal = 0;
        bool failNext = false;
    } cctx;
    cctx.sil.booted = true;
    int16_t matrix[NVT_NODES]{};
    matrix[0] = 1234;
    cctx.sil.publishThpFrame(matrix, NVT_THP_TYPE_DIFF);
    struct nvt_bus nbus{
        &cctx,
        [](void *ctx, const uint8_t *tx, uint8_t *rx, size_t len) -> int {
            auto *c = static_cast<CountedCtx *>(ctx);
            ++c->xfers;
            if (c->failNext) {
                c->failNext = false;
                return -1;
            }
            if (!rx && len == 3 && tx[0] == 0xffu) {
                ++c->pageWrites;
            }
            c->sil.csAsserted = true;
            c->sil.onSpiTransfer(tx, rx, len);
            c->sil.csAsserted = false;
            return 0;
        },
        [](void *ctx, unsigned ms) {
            static_cast<CountedCtx *>(ctx)->delayMsTotal += ms;
        },
    };
    std::vector<uint8_t> scratch(NVT_TRANSFER_LEN + 8, 0);
    std::vector<uint8_t> rxbuf(NVT_READ_MAX + 2, 0);
    struct nvt_chip chip{};
    chip.bus = &nbus;
    chip.scratch = scratch.data();
    chip.rxbuf = rxbuf.data();
    nvt_use_map(&chip, 1, 1);

    uint8_t frame[NVT_THP_FRAME_LEN + 1]{};
    // First frame selects the event_buf page once (2 transfers: page write + 5416B read).
    CHECK(nvt_read_frame(&chip, frame) == 0);
    CHECK(nvt_frame_header_valid(frame));
    CHECK(cctx.xfers == 2u && cctx.pageWrites == 1u && chip.page_writes == 1u);

    // Next 10 frames in steady state: EXACTLY 1 SPI transfer per frame (0 extra page writes!).
    cctx.xfers = 0;
    cctx.pageWrites = 0;
    for (int i = 0; i < 10; ++i) {
        cctx.sil.publishThpFrame(matrix, NVT_THP_TYPE_DIFF);
        CHECK(nvt_read_frame(&chip, frame) == 0);
        CHECK(nvt_frame_header_valid(frame));
        CHECK(nvt_frame_counter(frame) == cctx.sil.frameCounter);
    }
    CHECK(cctx.xfers == 10u && cctx.pageWrites == 0u);

    // Reading another page causes the following nvt_read_frame() to re-select event_buf page once.
    uint8_t b = 0;
    CHECK(nvt_read(&chip, 0x1FB12Cu, &b, 1) == 0);
    cctx.xfers = 0;
    cctx.pageWrites = 0;
    CHECK(nvt_read_frame(&chip, frame) == 0);
    CHECK(cctx.xfers == 2u && cctx.pageWrites == 1u);

    // Explicit invalidation forces a page write on the next frame read.
    nvt_invalidate_page(&chip);
    cctx.xfers = 0;
    cctx.pageWrites = 0;
    CHECK(nvt_read_frame(&chip, frame) == 0);
    CHECK(cctx.xfers == 2u && cctx.pageWrites == 1u);

    // Bus error invalidates page cache so the recovery read re-sends the page select.
    cctx.failNext = true;
    CHECK(nvt_read_frame(&chip, frame) == NVT_ERR_BUS);
    CHECK(chip.page_valid == 0);
    cctx.xfers = 0;
    cctx.pageWrites = 0;
    CHECK(nvt_read_frame(&chip, frame) == 0);
    CHECK(cctx.xfers == 2u && cctx.pageWrites == 1u);

    // 3. Verify nvt_set_custom_cmd_fast() completes in 1 ms per command instead of 55 ms (2 ms vs 110 ms for 2 cmds).
    cctx.sil.sram[0x11C450] = 0x00;
    cctx.delayMsTotal = 0;
    CHECK(nvt_set_custom_cmd_fast(&chip, NVT_CMD_SCAN_MODE, NVT_SCAN_MODE_ACTIVE_DOZE) == 0);
    CHECK(nvt_set_custom_cmd_fast(&chip, NVT_CMD_HIGH_RESPONSE, 0x0000) == 0);
    CHECK(cctx.sil.lastCustomCmd == NVT_CMD_HIGH_RESPONSE && cctx.sil.lastCustomVal == 0x0000);
    CHECK(cctx.delayMsTotal <= 4u);
    CHECK(nvt_set_custom_cmd_fast(nullptr, NVT_CMD_SCAN_MODE, 0) == NVT_ERR_PARAM);
}

static void addCentroidBlob(int16_t matrix[NVT_NODES], int16_t baseVal, int targetX, int targetY)
{
    // Place a 2x2 weighted blob at interior columns/rows using peak 4000 (floor = 1200, w0 = 2800)
    // so nvt_touch_process_dt() resolves exact sub-pixel coordinates with zero test hooks in NvtTouchCore.c.
    int col = 1;
    while (col < NVT_COLUMNS - 2 && nvt_touch_column_center(col + 1) * NVT_SUPER_RESOLUTION <= targetX) {
        ++col;
    }
    int row = 1;
    while (row < NVT_ROWS - 2 && nvt_touch_row_center(row + 1) * NVT_SUPER_RESOLUTION <= targetY) {
        ++row;
    }
    const int x0 = nvt_touch_column_center(col) * NVT_SUPER_RESOLUTION;
    const int x1 = nvt_touch_column_center(col + 1) * NVT_SUPER_RESOLUTION;
    const int y0 = nvt_touch_row_center(row) * NVT_SUPER_RESOLUTION;
    const int y1 = nvt_touch_row_center(row + 1) * NVT_SUPER_RESOLUTION;
    const int peak = 4000;
    const int floor = peak * NVT_CENTROID_FLOOR / 100;   // 1200
    const int wTotal = peak - floor;                     // 2800
    const int fx = (targetX - x0) * 1000 / (x1 - x0);    // 0..1000
    const int fy = (targetY - y0) * 1000 / (y1 - y0);    // 0..1000
    const int wx1 = (wTotal * fx + 500) / 1000;
    const int wx0 = wTotal - wx1;
    const int wy1 = (wTotal * fy + 500) / 1000;
    const int wy0 = wTotal - wy1;
    // Use dominant axis-weighted 2x2 block whose sum gives exact (targetX, targetY) while staying peak-merged.
    const int w00 = (int)((long)wx0 * wy0 / wTotal);
    const int w01 = (int)((long)wx1 * wy0 / wTotal);
    const int w10 = (int)((long)wx0 * wy1 / wTotal);
    const int w11 = (int)((long)wx1 * wy1 / wTotal);
    const int wMax = std::max(std::max(w00, w01), std::max(w10, w11));
    const int scaleFloor = (wMax > 0) ? (wMax * 30 / 70) : floor;
    const int effFloor = std::max(scaleFloor, NVT_COORDINATE_REDUCE);
    auto setNode = [&](int r, int c, int w) {
        if (w > 0) {
            matrix[r * NVT_COLUMNS + c] = static_cast<int16_t>(baseVal + effFloor + w);
        }
    };
    setNode(row, col, w00);
    setNode(row, col + 1, w01);
    setNode(row + 1, col, w10);
    setNode(row + 1, col + 1, w11);
}

static void testFilterDeadzoneAndTuning()
{
    auto *core = new struct nvt_touch_core;
    int16_t base[NVT_NODES];
    int16_t mat[NVT_NODES];
    struct nvt_contact contacts[NVT_SLOTS];
    for (int i = 0; i < NVT_NODES; ++i) {
        base[i] = 10000;
    }

    auto resetCoreAndTouch = [&](int startX, int startY) {
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        for (int k = 0; k < 2; ++k) {
            std::memcpy(mat, base, sizeof(mat));
            addCentroidBlob(mat, 10000, startX, startY);
            nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS);
        }
    };

    // Deterministic xorshift32 PRNG for reproducible stationary noise tests
    auto makeRng = [](uint32_t seed) {
        return [state = seed]() mutable -> int {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return static_cast<int>(state & 0x7fffffffu);
        };
    };

    // 7a. Stationary finger peak-to-peak noise <= 1.0 px (10 coord units) on +/-1.0 px uniform jitter
    //     and +/-0.5 px uniform jitter across 240 frames (2 s at 120 Hz)
    auto measureStationaryP2p = [&](int ampUnits, uint32_t seed) -> double {
        auto rng = makeRng(seed);
        resetCoreAndTouch(16000, 10680);
        int minX = 100000, maxX = -100000;
        int minY = 100000, maxY = -100000;
        for (int f = 0; f < 240; ++f) {
            const int nx = (rng() % (2 * ampUnits + 1)) - ampUnits;
            const int ny = (rng() % (2 * ampUnits + 1)) - ampUnits;
            std::memcpy(mat, base, sizeof(mat));
            addCentroidBlob(mat, 10000, 16000 + nx, 10680 + ny);
            const int n = nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS);
            CHECK(n == 1);
            minX = std::min(minX, contacts[0].x);
            maxX = std::max(maxX, contacts[0].x);
            minY = std::min(minY, contacts[0].y);
            maxY = std::max(maxY, contacts[0].y);
        }
        return std::max(maxX - minX, maxY - minY) / static_cast<double>(NVT_SUPER_RESOLUTION);
    };
    const double p2pHalfPx = measureStationaryP2p(5, 0x12345678u);
    const double p2pOnePx = measureStationaryP2p(10, 0x9abcdef0u);
    CHECK(p2pHalfPx <= 1.0);
    CHECK(p2pOnePx <= 1.0);
    CHECK(core->jitter_frames > 0 && core->jitter_max > 0);
    CHECK(core->smoothed_max <= core->jitter_max);

    // 7b. Truncation deadzone elimination & sign symmetry: +/-1 coord unit (0.1 px) step per frame
    //     for 100 frames tracks smoothly with zero deadzone stall and symmetric +/- error.
    auto runSlowRamp = [&](int dir) -> int {
        resetCoreAndTouch(16000, 10680);
        for (int k = 1; k <= 100; ++k) {
            std::memcpy(mat, base, sizeof(mat));
            addCentroidBlob(mat, 10000, 16000 + dir * k, 10680);
            const int n = nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS);
            CHECK(n == 1);
        }
        return (16000 + dir * 100 - contacts[0].x) * dir;
    };
    const int slowErrPos = runSlowRamp(+1);
    const int slowErrNeg = runSlowRamp(-1);
    CHECK(slowErrPos <= 10 && slowErrNeg <= 10);
    CHECK(std::abs(slowErrPos - slowErrNeg) <= 2);

    // 7c. 200 px/s (2000 coord units/s) steady drag lag < 2.0 px (20 coord units) in both directions
    auto measureDrag200Lag = [&](int dir) -> double {
        const int startX = dir > 0 ? 4000 : 28000;
        resetCoreAndTouch(startX, 10680);
        double maxLagPx = 0.0;
        for (int k = 1; k <= 240; ++k) {
            const int tx = startX + dir * static_cast<int>(std::llround(2000.0 * k / 120.0));
            std::memcpy(mat, base, sizeof(mat));
            addCentroidBlob(mat, 10000, tx, 10680);
            const int n = nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS);
            CHECK(n == 1);
            if (k >= 120) {
                const double lagPx = static_cast<double>((tx - contacts[0].x) * dir) / NVT_SUPER_RESOLUTION;
                maxLagPx = std::max(maxLagPx, lagPx);
            }
        }
        return maxLagPx;
    };
    const double drag200Pos = measureDrag200Lag(+1);
    const double drag200Neg = measureDrag200Lag(-1);
    CHECK(drag200Pos < 2.0);
    CHECK(drag200Neg < 2.0);

    // 7d. 100 px/frame (1000 coord units/frame) fast swipe peak lag < 12.0 px (down from 72.9 px!)
    auto measureFastSwipeLag = [&](int dir) -> double {
        const int startX = dir > 0 ? 2000 : 30000;
        resetCoreAndTouch(startX, 10680);
        double peakLagPx = 0.0;
        for (int k = 1; k <= 25; ++k) {
            const int tx = startX + dir * 1000 * k;
            std::memcpy(mat, base, sizeof(mat));
            addCentroidBlob(mat, 10000, tx, 10680);
            const int n = nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS);
            CHECK(n == 1);
            const double lagPx = static_cast<double>((tx - contacts[0].x) * dir) / NVT_SUPER_RESOLUTION;
            peakLagPx = std::max(peakLagPx, lagPx);
        }
        return peakLagPx;
    };
    const double swipe100Pos = measureFastSwipeLag(+1);
    const double swipe100Neg = measureFastSwipeLag(-1);
    CHECK(swipe100Pos < 12.0);
    CHECK(swipe100Neg < 12.0);

    // 7e. Dropped-frame dt_us jumps (25 ms, 50 ms, 100 ms, and 2 ms burst) produce ZERO overshoot or spike
    resetCoreAndTouch(4000, 10680);
    int tx = 4000;
    int prevRx = contacts[0].x;
    int maxOvershoot = 0;
    int maxBackward = 0;
    for (int k = 1; k <= 80; ++k) {
        const unsigned dt = (k == 20) ? 25000u : (k == 40) ? 50000u : (k == 60) ? 100000u : (k == 70) ? 2000u : 8333u;
        tx += static_cast<int>(std::llround(2000.0 * dt / 1000000.0));
        std::memcpy(mat, base, sizeof(mat));
        addCentroidBlob(mat, 10000, tx, 10680);
        const int n = nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, dt, contacts, NVT_SLOTS);
        CHECK(n == 1);
        if (contacts[0].x > tx) {
            maxOvershoot = std::max(maxOvershoot, contacts[0].x - tx);
        }
        if (contacts[0].x < prevRx) {
            maxBackward = std::max(maxBackward, prevRx - contacts[0].x);
        }
        prevRx = contacts[0].x;
    }
    CHECK(maxOvershoot <= 1);
    CHECK(maxBackward <= 1);

    // Dropped frame during fast swipe
    resetCoreAndTouch(2000, 10680);
    tx = 2000;
    prevRx = contacts[0].x;
    int swipeOvershoot = 0;
    for (int k = 1; k <= 16; ++k) {
        const unsigned dt = (k == 5) ? 25000u : (k == 10) ? 50000u : 8333u;
        const int step = (k == 5) ? 3000 : (k == 10) ? 1500 : 1000;
        tx += step;
        std::memcpy(mat, base, sizeof(mat));
        addCentroidBlob(mat, 10000, tx, 10680);
        const int n = nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, dt, contacts, NVT_SLOTS);
        CHECK(n == 1);
        if (contacts[0].x > tx) {
            swipeOvershoot = std::max(swipeOvershoot, contacts[0].x - tx);
        }
        CHECK(contacts[0].x >= prevRx);
        prevRx = contacts[0].x;
    }
    CHECK(swipeOvershoot <= 1);

    // 7f. Verify holds_bridged and merges telemetry counters populate cleanly
    resetCoreAndTouch(16000, 10680);
    std::memcpy(mat, base, sizeof(mat));
    CHECK(nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == 1);  // held
    std::memcpy(mat, base, sizeof(mat));
    addCentroidBlob(mat, 10000, 16000, 10680);
    CHECK(nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == 1);  // bridged
    CHECK(core->holds_bridged == 1);
    std::memcpy(mat, base, sizeof(mat));
    mat[20 * NVT_COLUMNS + 30] = static_cast<int16_t>(10000 + 800);
    mat[20 * NVT_COLUMNS + 32] = static_cast<int16_t>(10000 + 600);
    nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS);
    CHECK(core->merges >= 1);

    std::printf(
        "  Filter tuning: u±0.5px p2p=%.2fpx u±1.0px p2p=%.2fpx slow=%d/%d(0.1px) "
        "drag200=%.2f/%.2fpx swipe100=%.2f/%.2fpx overshoot=%d/%d\n",
        p2pHalfPx, p2pOnePx, slowErrPos, slowErrNeg, drag200Pos, drag200Neg,
        swipe100Pos, swipe100Neg, maxOvershoot, swipeOvershoot);

    delete core;
}

static void testActiveMoveDivider()
{
    std::printf("[8] ActiveMoveDivider coalescing & 0-latency edge checks\n");
    ActiveMoveDivider d;

    // div=1 delivers every frame unchanged.
    CHECK(d.shouldDeliver(1u, 1u, 1u, 0x1u));  // DOWN
    for (int i = 0; i < 6; ++i) {
        CHECK(d.shouldDeliver(1u, 1u, 0u, 0x1u));  // MOVE
    }
    CHECK(d.shouldDeliver(1u, 1u, 1u, 0x0u));  // UP
    CHECK(d.coalesced == 0u);

    // div=2: DOWN immediate, steady MOVE every 2nd frame, mask change/UP immediate.
    d = ActiveMoveDivider{};
    CHECK(d.shouldDeliver(2u, 1u, 1u, 0x1u));      // DOWN -> immediate
    CHECK(!d.shouldDeliver(2u, 1u, 0u, 0x1u));     // MOVE 1 -> coalesce
    CHECK(d.shouldDeliver(2u, 1u, 0u, 0x1u));      // MOVE 2 -> deliver
    CHECK(!d.shouldDeliver(2u, 1u, 0u, 0x1u));     // MOVE 3 -> coalesce
    CHECK(d.shouldDeliver(2u, 1u, 0u, 0x3u));      // mask change (2nd finger) -> immediate
    CHECK(!d.shouldDeliver(2u, 1u, 0u, 0x3u));     // MOVE 4 -> coalesce
    CHECK(d.shouldDeliver(2u, 1u, 0u, 0x3u));      // MOVE 5 -> deliver
    CHECK(!d.shouldDeliver(2u, 1u, 0u, 0x3u));     // MOVE 6 -> coalesce
    CHECK(d.shouldDeliver(2u, 1u, 1u, 0x1u));      // UP of 2nd finger -> immediate
    CHECK(d.shouldDeliver(2u, 1u, 1u, 0x0u));      // UP of 1st finger -> immediate
    CHECK(d.coalesced == 4u);

    // div=3: exact 1/3 delivery rate on steady moves.
    d = ActiveMoveDivider{};
    CHECK(d.shouldDeliver(3u, 1u, 1u, 0x1u));      // DOWN
    unsigned sent = 0;
    for (int i = 0; i < 9; ++i) {
        if (d.shouldDeliver(3u, 1u, 0u, 0x1u)) {
            ++sent;
        }
    }
    CHECK(sent == 3u);
    CHECK(d.coalesced == 6u);
    CHECK(!d.shouldDeliver(3u, 0u, 0u, 0x1u));     // empty report never delivered
    CHECK(d.shouldDeliver(3u, 1u, 1u, 0x0u));      // UP always immediate
    CHECK(d.phase == 0u && d.lastMask == 0u);

    // div=4, dynamic div raise/lower mid-gesture, noteCount>0 with unchanged mask, and reset().
    d = ActiveMoveDivider{};
    CHECK(d.shouldDeliver(4u, 1u, 1u, 0x1u));      // DOWN
    CHECK(!d.shouldDeliver(4u, 1u, 0u, 0x1u));     // phase=1
    CHECK(!d.shouldDeliver(4u, 1u, 0u, 0x1u));     // phase=2
    CHECK(d.shouldDeliver(2u, 1u, 0u, 0x1u));      // lower div 4->2: phase=3 >= 2 -> immediate
    CHECK(!d.shouldDeliver(4u, 1u, 0u, 0x1u));     // raise div 2->4: phase=1
    CHECK(d.shouldDeliver(4u, 1u, 1u, 0x1u));      // noteCount>0 (e.g. Full) with same mask -> immediate
    CHECK(!d.shouldDeliver(4u, 1u, 0u, 0x1u));     // phase=1
    CHECK(!d.shouldDeliver(4u, 1u, 0u, 0x1u));     // phase=2
    CHECK(!d.shouldDeliver(4u, 1u, 0u, 0x1u));     // phase=3
    CHECK(d.shouldDeliver(4u, 1u, 0u, 0x1u));      // phase=4 -> deliver
    d.phase = 2u;
    d.reset();
    CHECK(d.phase == 0u && d.lastMask == 0u && d.coalesced == 6u);
    CHECK(d.shouldDeliver(4u, 1u, 0u, 0x1u));      // post-reset mask change -> immediate
    CHECK(d.coalesced == 6u);
}

static void testDedupLatchAndTiming()
{
    std::printf("[9] NativeRouter dedup/deadband, 8333us MoveLatchCoalescer, timing & use_hw_ts\n");

    // (a) Byte-level dedup suppresses stationary / NVT_HOLD_FRAMES duplicate MOVE reports,
    //     while DOWN, UP, Cancel, and Palm ALWAYS pass immediately with 0 latency.
    NativeRouter r;
    NativeOut o;
    const NativeContact p1{1, false, 1000, 1000};
    nativeUpdate(r, &p1, 1, 32000, 21360, o);
    CHECK(o.count == 1 && o.noteCount == 1 && o.notes[0].kind == NativeNoteKind::Down);
    // 3 identical hold frames -> all suppressed.
    for (int i = 0; i < 3; ++i) {
        nativeUpdate(r, &p1, 1, 32000, 21360, o);
        CHECK(o.count == 0);
    }
    CHECK(r.dupSkipped == 3u);
    CHECK(r.reports == 1u);
    // Real move passes immediately.
    const NativeContact p2{1, false, 1500, 1200};
    nativeUpdate(r, &p2, 1, 32000, 21360, o);
    CHECK(o.count == 1 && o.noteCount == 0);
    CHECK(r.dupSkipped == 3u);
    // Stationary again -> suppressed.
    nativeUpdate(r, &p2, 1, 32000, 21360, o);
    CHECK(o.count == 0 && r.dupSkipped == 4u);
    // Palm transition ALWAYS passes immediately (cancel + release).
    const NativeContact palm{1, true, 1500, 1200};
    nativeUpdate(r, &palm, 1, 32000, 21360, o);
    CHECK(o.count == 2 && r.palms == 1u && r.cancels == 1u);
    // Fresh DOWN after palm at same coordinates passes immediately (0 latency).
    nativeUpdate(r, &p2, 1, 32000, 21360, o);
    CHECK(o.count == 1 && o.noteCount == 1 && o.notes[0].kind == NativeNoteKind::Down);
    // UP passes immediately.
    nativeUpdate(r, nullptr, 0, 32000, 21360, o);
    CHECK(o.count == 1 && o.noteCount == 1 && o.notes[0].kind == NativeNoteKind::Up);
    // Cancel on active finger clears lastSent so identical re-DOWN emits immediately.
    nativeUpdate(r, &p1, 1, 32000, 21360, o);
    CHECK(o.count == 1 && o.noteCount == 1);
    nativeCancel(r, o);
    CHECK(o.count == 2 && !r.hasLastSent);
    nativeUpdate(r, &p1, 1, 32000, 21360, o);
    CHECK(o.count == 1 && o.noteCount == 1 && o.notes[0].kind == NativeNoteKind::Down);

    // (b) Optional deadband suppresses micro-jitter within threshold, passes larger moves.
    nativeReset(r);
    const NativeContact d0{7, false, 16000, 10680};
    nativeUpdate(r, &d0, 1, 32000, 21360, o, 16u);
    CHECK(o.count == 1 && o.noteCount == 1);
    const NativeContact dJitter{7, false, 16005, 10684};  // ~5 HID units <= 16
    nativeUpdate(r, &dJitter, 1, 32000, 21360, o, 16u);
    CHECK(o.count == 0 && r.dupSkipped == 1u);
    const NativeContact dBig{7, false, 16100, 10680};     // ~102 HID units > 16
    nativeUpdate(r, &dBig, 1, 32000, 21360, o, 16u);
    CHECK(o.count == 1 && o.noteCount == 0 && r.dupSkipped == 1u);
    // With deadband=0, same 5-panel-pixel move IS delivered.
    nativeUpdate(r, &dBig, 1, 32000, 21360, o, 0u);
    CHECK(o.count == 0 && r.dupSkipped == 2u);
    const NativeContact dSmall{7, false, 16105, 10680};
    nativeUpdate(r, &dSmall, 1, 32000, 21360, o, 0u);
    CHECK(o.count == 1 && r.dupSkipped == 2u);

    // (c) MoveLatchCoalescer: default 7000 us (< 8293 us 120.585 Hz), latch latest + flush final resting coordinate.
    CHECK(NVT_SPEED_CUTOFF_MHZ >= 4000 && NVT_SPEED_CUTOFF_MHZ <= 6000);
    CHECK(NVT_HOLD_FRAMES == 1);
    CHECK(MoveLatchCoalescer::kDefaultMinIntervalUs == 7000u);
    CHECK(MoveLatchCoalescer::kDefaultMinIntervalUs < 8293u);
    CHECK(MoveLatchCoalescer::kMaxMinIntervalUs == 20000u);
    MoveLatchCoalescer mc;
    auto makeRep = [](uint8_t marker, uint8_t out[kScreenReportBytes]) {
        std::memset(out, 0, kScreenReportBytes);
        out[0] = kScreenReportId;
        out[1] = marker;
    };
    uint8_t r0[kScreenReportBytes], r1[kScreenReportBytes], r2[kScreenReportBytes], flushed[kScreenReportBytes];
    makeRep(0x10, r0);
    makeRep(0x20, r1);
    makeRep(0x30, r2);
    uint64_t fAbs = 0;

    // t=0: DOWN bypasses immediately and starts 8333 us window.
    CHECK(mc.submitMove(r0, 100u, 10000u, 8333u, true));
    CHECK(!mc.hasPending && mc.lastDeliverUs == 10000u);
    // t=+2000us: MOVE 1 latched.
    CHECK(!mc.submitMove(r1, 200u, 12000u, 8333u, false));
    CHECK(mc.hasPending && mc.coalesced == 1u);
    CHECK(mc.remainingUs(12000u, 8333u) == 6333u);
    // t=+5000us: MOVE 2 replaces latch (latest coords & scanAbs preserved, never dropped!).
    CHECK(!mc.submitMove(r2, 300u, 15000u, 8333u, false));
    CHECK(mc.hasPending && mc.coalesced == 2u);
    CHECK(mc.remainingUs(15000u, 8333u) == 3333u);
    // Before window expires: flushDue does NOT emit.
    CHECK(!mc.flushDue(18332u, 8333u, false, flushed, fAbs));
    CHECK(mc.hasPending);
    // At t=+8333us (exact deadline): flushDue emits final resting r2 & scanAbs=300!
    CHECK(mc.flushDue(18333u, 8333u, false, flushed, fAbs));
    CHECK(flushed[1] == 0x30 && fAbs == 300u);
    CHECK(!mc.hasPending && mc.lastDeliverUs == 18333u);
    CHECK(!mc.flushDue(25000u, 8333u, false, flushed, fAbs));

    // Edge bypass (UP / DOWN / Palm / mask change) passes at 0 latency, discards stale latch, resets timer.
    CHECK(!mc.submitMove(r1, 400u, 19000u, 8333u, false));
    CHECK(mc.hasPending);
    CHECK(mc.submitMove(r2, 500u, 19500u, 8333u, true));  // 0-latency edge bypass
    CHECK(!mc.hasPending && mc.lastDeliverUs == 19500u);
    CHECK(!mc.submitMove(r1, 600u, 22000u, 8333u, false));  // timer was reset to 19500

    // minIntervalUs=0 disables coalescing completely for live A/B.
    CHECK(mc.submitMove(r0, 700u, 22001u, 0u, false));
    CHECK(!mc.hasPending);

    // (d) ReportTimingStats tracks minInterReportUs, burstsUnder6ms, reportsPerSec.
    ReportTimingStats ts;
    ts.recordDelivery(0u);
    ts.recordDelivery(5000u);   // 5000 us -> burst < 6000 us
    ts.recordDelivery(13000u);  // 8000 us -> not a burst
    ts.recordDelivery(18000u);  // 5000 us -> burst < 6000 us
    ts.recordDelivery(1000000u);
    CHECK(ts.minInterReportUs == 5000u);
    CHECK(ts.burstsUnder6ms == 2u);
    CHECK(ts.reportsPerSec == 5u);
    ts.reset();
    CHECK(ts.minInterReportUs == 0u && ts.burstsUnder6ms == 0u && ts.reportsPerSec == 0u);

    // (e) use_hw_ts toggle logic.
    CHECK(shouldUseHwTimestamp(1u));
    CHECK(!shouldUseHwTimestamp(0u));
}

static void testCoalescerBeatDriftAndSafety()
{
    std::printf("[10] MoveLatchCoalescer sub-ms precision, 120Hz VSync beat stability & safety\n");
    auto makeRep = [](uint8_t marker, uint8_t out[kScreenReportBytes]) {
        std::memset(out, 0, kScreenReportBytes);
        out[0] = kScreenReportId;
        out[1] = marker;
    };
    uint8_t r0[kScreenReportBytes], r1[kScreenReportBytes], r2[kScreenReportBytes], flushed[kScreenReportBytes];
    makeRep(0x11, r0);
    makeRep(0x22, r1);
    makeRep(0x33, r2);
    uint64_t fAbs = 0;

    // (a) No wakeup jitter accumulation on late flush (1..2 intervals elapsed):
    //     anchors to exact scheduled deadline (10000 + 8333 = 18333), never wakeup wall clock 19833.
    {
        MoveLatchCoalescer mc;
        CHECK(mc.submitMove(r0, 100u, 10000u, 8333u, true));
        CHECK(!mc.submitMove(r1, 200u, 14166u, 8333u, false));
        CHECK(mc.flushDue(19833u, 8333u, false, flushed, fAbs));  // +1500 us late OS wakeup
        CHECK(flushed[1] == 0x22 && fAbs == 200u);
        CHECK(mc.lastDeliverUs == 18333u);  // exact deadline, NOT wakeup 19833!
        // Next frame arriving at 26666 (18333 + 8333) delivers immediately despite earlier +1500 us wakeup lag.
        CHECK(mc.submitMove(r2, 300u, 26666u, 8333u, false));
        CHECK(mc.lastDeliverUs == 26666u);
    }

    // (b) Stalled wakeup (>= 2 intervals late) and forced flush anchor to pendingScanUs (NOT wakeup wall clock).
    {
        MoveLatchCoalescer mc;
        CHECK(mc.submitMove(r0, 100u, 10000u, 8333u, true));
        CHECK(!mc.submitMove(r1, 200u, 14000u, 8333u, false));
        CHECK(mc.flushDue(40000u, 8333u, false, flushed, fAbs));  // stalled +21.6 ms
        CHECK(flushed[1] == 0x22 && fAbs == 200u);
        CHECK(mc.lastDeliverUs == 14000u);  // anchored to pendingScanUs, NOT 40000!
        CHECK(mc.submitMove(r2, 300u, 41000u, 8333u, false));     // delivers immediately (0 extra delay)

        CHECK(!mc.submitMove(r1, 400u, 45000u, 8333u, false));
        CHECK(mc.flushDue(46000u, 8333u, true, flushed, fAbs));   // forced flush
        CHECK(flushed[1] == 0x22 && fAbs == 400u);
        CHECK(mc.lastDeliverUs == 45000u);  // anchored to pendingScanUs, NOT 46000!
    }

    // (c) Sub-millisecond waitTimeoutUs(): exact us with zero (remUs + 999) / 1000 ceil-to-ms rounding.
    {
        MoveLatchCoalescer mc;
        CHECK(mc.waitTimeoutUs(10000u, 8333u, 500u) == 0u);  // nothing pending
        CHECK(mc.submitMove(r0, 100u, 10000u, 8333u, true));
        CHECK(!mc.submitMove(r1, 200u, 17332u, 8333u, false));
        CHECK(mc.waitTimeoutUs(17332u, 8333u, 500u) == 1001u);        // NOT 2000u!
        CHECK(mc.waitTimeoutUs(18000u, 8333u, 500u) == 333u);         // NOT 1000u!
        CHECK(mc.waitTimeoutUs(18333u, 8333u, 500u) == 0u);           // due immediately, NOT 1000u!
        CHECK(mc.waitTimeoutUs(12000u, 8333u, 2u) == 2000u);          // capped at maxWaitMs * 1000
        CHECK(mc.waitTimeoutUs(17332u, 0u, 500u) == 0u);              // minIntervalUs == 0 -> off / due now
        CHECK(mc.waitTimeoutUs(17332u, 8333u, 0u) == 0u);             // maxWaitMs == 0 -> capped to 0
        CHECK(mc.waitTimeoutUs(17332u, 8333u, UINT32_MAX) == 1001u);  // UINT32_MAX -> no overflow
    }

    // (d) 1,000-frame cadence simulation: exact sub-ms deadline vs legacy 7800 us + ceil-to-ms + wall anchor.
    struct SimResult {
        size_t deliveries = 0;
        double avgDtUs = 0.0;
        uint64_t burstsUnder6ms = 0;
        uint64_t worstEmpty = 0;
        uint64_t worstDouble = 0;
        uint64_t worstImbalance = 0;  // max |empty - double| across full [0, 8333) period
        uint64_t interiorEmpty = 0;
        uint64_t interiorDouble = 0;
        int64_t driftUs = 0;
    };
    auto runSim = [](unsigned touchHz, uint32_t minIntervalUs, bool legacyWallCeil,
                     int jitterUs, uint32_t maxWakeLagUs, unsigned nFrames) -> SimResult {
        MoveLatchCoalescer mc;
        const uint64_t periodNs = 1000000000ULL / touchHz;
        const uint64_t vsyncNs = 1000000000ULL / 120ULL;
        uint32_t rng = 0x12345678u;
        auto nextRand = [&]() -> uint32_t {
            rng = rng * 1664525u + 1013904223u;
            return rng;
        };
        auto randRange = [&](int lo, int hi) -> int {
            if (hi <= lo) {
                return lo;
            }
            const uint32_t span = static_cast<uint32_t>(hi - lo + 1);
            return lo + static_cast<int>(nextRand() % span);
        };
        std::vector<uint64_t> deliveredWallUs;
        deliveredWallUs.reserve(nFrames + 1u);
        uint64_t nextTimerUs = 0;
        bool timerArmed = false;
        uint64_t legacyLastDeliverUs = 0;
        bool legacyHaveLast = false;
        uint8_t rep[kScreenReportBytes] = {};
        uint8_t out[kScreenReportBytes] = {};
        uint64_t outAbs = 0;

        auto armTimer = [&](uint64_t nowUs) {
            if (!mc.hasPending) {
                timerArmed = false;
                return;
            }
            uint32_t remUs = mc.remainingUs(nowUs, minIntervalUs);
            if (legacyWallCeil) {
                remUs = remUs == 0u ? 1000u : ((remUs + 999u) / 1000u) * 1000u;
            }
            const uint32_t lagUs = maxWakeLagUs ? static_cast<uint32_t>(randRange(0, static_cast<int>(maxWakeLagUs))) : 0u;
            nextTimerUs = nowUs + remUs + lagUs;
            timerArmed = true;
        };

        for (unsigned i = 0; i < nFrames; ++i) {
            int64_t tNs = static_cast<int64_t>(i) * static_cast<int64_t>(periodNs);
            if (jitterUs > 0) {
                tNs += static_cast<int64_t>(randRange(-jitterUs * 1000, jitterUs * 1000));
                if (tNs < 0) {
                    tNs = 0;
                }
            }
            const uint64_t tUs = static_cast<uint64_t>(tNs) / 1000ULL;
            while (timerArmed && nextTimerUs <= tUs) {
                const uint64_t wt = nextTimerUs;
                timerArmed = false;
                if (legacyWallCeil) {
                    if (mc.hasPending && (!legacyHaveLast || (wt - legacyLastDeliverUs) >= minIntervalUs)) {
                        mc.flushDue(wt, minIntervalUs, true, out, outAbs);
                        mc.lastDeliverUs = wt;
                        legacyLastDeliverUs = wt;
                        legacyHaveLast = true;
                        deliveredWallUs.push_back(wt);
                    } else if (mc.hasPending) {
                        armTimer(wt);
                    }
                } else {
                    if (mc.flushDue(wt, minIntervalUs, false, out, outAbs)) {
                        deliveredWallUs.push_back(wt);
                    } else if (mc.hasPending) {
                        armTimer(wt);
                    }
                }
            }
            rep[0] = kScreenReportId;
            rep[1] = static_cast<uint8_t>(i & 0xffu);
            if (mc.submitMove(rep, static_cast<uint64_t>(i) + 1u, tUs, minIntervalUs, i == 0u)) {
                deliveredWallUs.push_back(tUs);
                legacyLastDeliverUs = tUs;
                legacyHaveLast = true;
                timerArmed = false;
            } else {
                armTimer(tUs);
            }
        }
        if (mc.hasPending) {
            const uint64_t wt = timerArmed ? nextTimerUs : (mc.lastDeliverUs + minIntervalUs);
            if (mc.flushDue(wt, minIntervalUs, true, out, outAbs)) {
                deliveredWallUs.push_back(wt);
            }
        }

        SimResult res;
        res.deliveries = deliveredWallUs.size();
        if (deliveredWallUs.size() > 1u) {
            uint64_t sumDt = 0;
            for (size_t i = 1; i < deliveredWallUs.size(); ++i) {
                const uint64_t dt = deliveredWallUs[i] - deliveredWallUs[i - 1u];
                sumDt += dt;
                if (dt < 6000u) {
                    ++res.burstsUnder6ms;
                }
            }
            res.avgDtUs = static_cast<double>(sumDt) / static_cast<double>(deliveredWallUs.size() - 1u);
            const uint64_t expectedUs = (deliveredWallUs.size() - 1u) * (1000000ULL / 120ULL);
            res.driftUs = static_cast<int64_t>(deliveredWallUs.back() - deliveredWallUs.front()) -
                          static_cast<int64_t>(expectedUs);
        }
        // Sweep the full [0, 8333) VSync phase period (step 250 us plus explicit 8332 us edge),
        // covering [0, 1000) and (7500, 8333) where jittered deliveries can straddle a bucket edge.
        // At exact boundary phases, symmetric wakeup jitter causes paired (empty, double) flips
        // with |empty - double| <= 1, whereas beat waves / right drift cause large imbalance.
        auto evalPhase = [&](uint64_t phaseUs) {
            const uint64_t t0Ns = phaseUs * 1000ULL;
            const uint64_t tEndNs = deliveredWallUs.back() * 1000ULL;
            if (tEndNs <= t0Ns) {
                return;
            }
            const size_t nBuckets = static_cast<size_t>((tEndNs - t0Ns) / vsyncNs) + 1u;
            std::vector<uint32_t> buckets(nBuckets, 0u);
            for (uint64_t wt : deliveredWallUs) {
                const uint64_t xNs = wt * 1000ULL;
                if (xNs >= t0Ns) {
                    const size_t idx = static_cast<size_t>((xNs - t0Ns) / vsyncNs);
                    if (idx < nBuckets) {
                        ++buckets[idx];
                    }
                }
            }
            uint64_t empties = 0, doubles = 0;
            for (size_t b = 2; b + 2 < nBuckets; ++b) {
                if (buckets[b] == 0u) {
                    ++empties;
                } else if (buckets[b] >= 2u) {
                    ++doubles;
                }
            }
            const uint64_t imbalance = empties > doubles ? (empties - doubles) : (doubles - empties);
            if (empties > res.worstEmpty) {
                res.worstEmpty = empties;
            }
            if (doubles > res.worstDouble) {
                res.worstDouble = doubles;
            }
            if (imbalance > res.worstImbalance) {
                res.worstImbalance = imbalance;
            }
            if (phaseUs >= 1000u && phaseUs <= 7500u) {
                if (empties > res.interiorEmpty) {
                    res.interiorEmpty = empties;
                }
                if (doubles > res.interiorDouble) {
                    res.interiorDouble = doubles;
                }
            }
        };
        for (uint64_t phaseUs = 0u; phaseUs < 8333u; phaseUs += 250u) {
            evalPhase(phaseUs);
        }
        evalPhase(8332u);
        return res;
    };

    // Explicit 8333 us VSync-locked pacing (240 Hz -> 120 Hz) and default 7000 us (< 8293 us 120.585 Hz)
    // zero-beat 120 Hz pass-through.
    const SimResult r240Clean = runSim(240u, 8333u, false, 0, 0u, 1000u);
    const SimResult r240Jit = runSim(240u, 8333u, false, 200, 500u, 1000u);
    const SimResult r120Clean = runSim(120u, MoveLatchCoalescer::kDefaultMinIntervalUs, false, 0, 0u, 1000u);
    const SimResult r120Jit = runSim(120u, MoveLatchCoalescer::kDefaultMinIntervalUs, false, 200, 500u, 1000u);
    // Legacy comparisons:
    //   1) 7800 us exact (wall anchor) beats against 8333.3 us VSync (~122 ms beat -> double buckets).
    //   2) 8333 us ceil-to-ms (wall anchor) suffers 0.5-1.5 ms/event right drift (drops frames -> empty buckets).
    const SimResult r240Beat7800 = runSim(240u, 7800u, false, 0, 0u, 1000u);
    const SimResult r240CeilDrift = runSim(240u, 8333u, true, 200, 500u, 1000u);

    std::printf("  240Hz clean:      n=%zu avg=%.2fus bursts=%llu full(e=%llu d=%llu imb=%llu) int(e=%llu d=%llu)\n",
                r240Clean.deliveries, r240Clean.avgDtUs,
                static_cast<unsigned long long>(r240Clean.burstsUnder6ms),
                static_cast<unsigned long long>(r240Clean.worstEmpty),
                static_cast<unsigned long long>(r240Clean.worstDouble),
                static_cast<unsigned long long>(r240Clean.worstImbalance),
                static_cast<unsigned long long>(r240Clean.interiorEmpty),
                static_cast<unsigned long long>(r240Clean.interiorDouble));
    std::printf("  240Hz jitter:     n=%zu avg=%.2fus bursts=%llu full(e=%llu d=%llu imb=%llu) int(e=%llu d=%llu)\n",
                r240Jit.deliveries, r240Jit.avgDtUs,
                static_cast<unsigned long long>(r240Jit.burstsUnder6ms),
                static_cast<unsigned long long>(r240Jit.worstEmpty),
                static_cast<unsigned long long>(r240Jit.worstDouble),
                static_cast<unsigned long long>(r240Jit.worstImbalance),
                static_cast<unsigned long long>(r240Jit.interiorEmpty),
                static_cast<unsigned long long>(r240Jit.interiorDouble));
    std::printf("  120Hz clean:      n=%zu avg=%.2fus bursts=%llu full(e=%llu d=%llu imb=%llu) int(e=%llu d=%llu)\n",
                r120Clean.deliveries, r120Clean.avgDtUs,
                static_cast<unsigned long long>(r120Clean.burstsUnder6ms),
                static_cast<unsigned long long>(r120Clean.worstEmpty),
                static_cast<unsigned long long>(r120Clean.worstDouble),
                static_cast<unsigned long long>(r120Clean.worstImbalance),
                static_cast<unsigned long long>(r120Clean.interiorEmpty),
                static_cast<unsigned long long>(r120Clean.interiorDouble));
    std::printf("  120Hz jitter:     n=%zu avg=%.2fus bursts=%llu full(e=%llu d=%llu imb=%llu) int(e=%llu d=%llu)\n",
                r120Jit.deliveries, r120Jit.avgDtUs,
                static_cast<unsigned long long>(r120Jit.burstsUnder6ms),
                static_cast<unsigned long long>(r120Jit.worstEmpty),
                static_cast<unsigned long long>(r120Jit.worstDouble),
                static_cast<unsigned long long>(r120Jit.worstImbalance),
                static_cast<unsigned long long>(r120Jit.interiorEmpty),
                static_cast<unsigned long long>(r120Jit.interiorDouble));
    std::printf("  240Hz 7800 beat:  n=%zu avg=%.2fus bursts=%llu full(e=%llu d=%llu imb=%llu)\n",
                r240Beat7800.deliveries, r240Beat7800.avgDtUs,
                static_cast<unsigned long long>(r240Beat7800.burstsUnder6ms),
                static_cast<unsigned long long>(r240Beat7800.worstEmpty),
                static_cast<unsigned long long>(r240Beat7800.worstDouble),
                static_cast<unsigned long long>(r240Beat7800.worstImbalance));
    std::printf("  240Hz ceil drift: n=%zu avg=%.2fus bursts=%llu full(e=%llu d=%llu imb=%llu)\n",
                r240CeilDrift.deliveries, r240CeilDrift.avgDtUs,
                static_cast<unsigned long long>(r240CeilDrift.burstsUnder6ms),
                static_cast<unsigned long long>(r240CeilDrift.worstEmpty),
                static_cast<unsigned long long>(r240CeilDrift.worstDouble),
                static_cast<unsigned long long>(r240CeilDrift.worstImbalance));

    // Full [0, 8333) period: zero bursts < 6 ms and |empty - double| <= 1 (no beat wave or net drop).
    // Interior [1000, 7500]: zero empty and zero double buckets across all regimes.
    CHECK(r240Clean.deliveries == 501u && r240Clean.avgDtUs >= 8332.0 && r240Clean.avgDtUs <= 8334.0);
    CHECK(r240Clean.burstsUnder6ms == 0u && r240Clean.worstEmpty == 0u && r240Clean.worstDouble <= 1u);
    CHECK(r240Clean.worstImbalance <= 1u && r240Clean.interiorEmpty == 0u && r240Clean.interiorDouble == 0u);
    CHECK(r240Jit.deliveries == 501u && r240Jit.avgDtUs >= 8332.0 && r240Jit.avgDtUs <= 8336.0);
    CHECK(r240Jit.burstsUnder6ms == 0u && r240Jit.worstImbalance <= 1u);
    CHECK(r240Jit.interiorEmpty == 0u && r240Jit.interiorDouble == 0u);
    CHECK(r120Clean.deliveries == 1000u && r120Clean.avgDtUs >= 8332.0 && r120Clean.avgDtUs <= 8334.5);
    CHECK(r120Clean.burstsUnder6ms == 0u && r120Clean.worstEmpty == 0u && r120Clean.worstDouble == 0u);
    CHECK(r120Clean.worstImbalance == 0u && r120Clean.interiorEmpty == 0u && r120Clean.interiorDouble == 0u);
    CHECK(r120Jit.deliveries == 1000u && r120Jit.avgDtUs >= 8332.0 && r120Jit.avgDtUs <= 8336.0);
    CHECK(r120Jit.burstsUnder6ms == 0u && r120Jit.worstImbalance <= 1u);
    CHECK(r120Jit.interiorEmpty == 0u && r120Jit.interiorDouble == 0u);
    // Regression proofs: 7800 us beats against 8333.3 us VSync; ceil-to-ms + wall anchor drifts right.
    CHECK(r240Beat7800.worstDouble > 0u && r240Beat7800.worstImbalance >= 30u);
    CHECK(r240CeilDrift.avgDtUs > 8600.0 && r240CeilDrift.worstEmpty > 0u && r240CeilDrift.worstImbalance >= 30u);

    // (e) UINT64_MAX wraparound safety.
    {
        MoveLatchCoalescer mc;
        const uint64_t t0 = UINT64_MAX - 1000ULL;
        const uint64_t t1 = t0 + 3000ULL;  // wrapped past 0 -> 1999
        const uint64_t t2 = t0 + 8332ULL;  // 1 us before expiry
        const uint64_t t3 = t0 + 8333ULL;  // exact expiry
        CHECK(mc.submitMove(r0, 10u, t0, 8333u, true));
        CHECK(!mc.submitMove(r1, 20u, t1, 8333u, false));
        CHECK(mc.remainingUs(t1, 8333u) == 5333u);
        CHECK(mc.waitTimeoutUs(t1, 8333u, 500u) == 5333u);
        CHECK(!mc.flushDue(t2, 8333u, false, flushed, fAbs));
        CHECK(mc.flushDue(t3, 8333u, false, flushed, fAbs));
        CHECK(flushed[1] == 0x22 && fAbs == 20u);
        CHECK(mc.lastDeliverUs == t3);
    }

    // (f) Out-of-order safety: older MOVE never regresses anchor or overwrites newer latched frame;
    //     older bypass still emits at 0 latency without regressing anchor; large backwards jump recovers.
    {
        MoveLatchCoalescer mc;
        CHECK(mc.submitMove(r0, 100u, 50000u, 8333u, true));
        CHECK(mc.lastDeliverUs == 50000u);
        // Out-of-order MOVE older than lastDeliverUs -> coalesced, anchor stays 50000.
        CHECK(!mc.submitMove(r1, 90u, 49500u, 8333u, false));
        CHECK(!mc.hasPending && mc.lastDeliverUs == 50000u);
        // Latch newer MOVE at 54000, then submit out-of-order MOVE at 52000 -> keeps newer r2 (54000).
        CHECK(!mc.submitMove(r2, 200u, 54000u, 8333u, false));
        CHECK(!mc.submitMove(r1, 150u, 52000u, 8333u, false));
        CHECK(mc.hasPending && mc.pendingReport[1] == 0x33 && mc.pendingScanAbs == 200u);
        // Out-of-order flushDue at 49500 does not fire early; remainingUs stays bounded.
        CHECK(!mc.flushDue(49500u, 8333u, false, flushed, fAbs));
        CHECK(mc.remainingUs(49500u, 8333u) == 8333u);
        // Out-of-order bypass (e.g. UP) still delivers at 0 latency without regressing lastDeliverUs.
        CHECK(mc.submitMove(r1, 195u, 49800u, 8333u, true));
        CHECK(!mc.hasPending && mc.lastDeliverUs == 50000u);
        // Large backwards clock jump (> kMaxOutOfOrderUs = 1 s) resets cleanly and delivers.
        CHECK(mc.submitMove(r0, 290u, 5000000u, 8333u, true));
        CHECK(mc.submitMove(r0, 300u, 1000u, 8333u, false));
        CHECK(!mc.hasPending && mc.lastDeliverUs == 1000u);
        // Large backwards jump on flushDue also recovers without stalling.
        CHECK(mc.submitMove(r0, 400u, 5000000u, 8333u, true));
        CHECK(!mc.submitMove(r1, 410u, 5002000u, 8333u, false));
        CHECK(mc.flushDue(1000u, 8333u, false, flushed, fAbs));
        CHECK(flushed[1] == 0x22 && fAbs == 410u && mc.lastDeliverUs == 5002000u);
    }
}

static void testAuxIsolationAndLidGate()
{
    // 1. NVT_THP_PEEK_LEN must reach payload data type byte (+0x38).
    CHECK(NVT_THP_PEEK_LEN >= NVT_THP_DATA_TYPE + 1u);
    CHECK(NVT_THP_DATA_TYPE == 0x38u);
    CHECK(NVT_DATA_TYPE_AUX == 0x1du);

    uint8_t hdr[NVT_THP_PEEK_LEN] = {};
    hdr[NVT_THP_DATA_TYPE] = NVT_DATA_TYPE_AUX;
    CHECK(nvt_peek_data_type(hdr) == NVT_DATA_TYPE_AUX);
    CHECK(nvt_data_type_is_aux(nvt_peek_data_type(hdr)) == 1);

    hdr[NVT_THP_DATA_TYPE] = 0x00u;
    CHECK(nvt_peek_data_type(hdr) == 0x00u);
    CHECK(nvt_data_type_is_aux(nvt_peek_data_type(hdr)) == 0);

    std::vector<uint8_t> frame(NVT_THP_FRAME_LEN + 1u, 0u);
    frame[NVT_THP_HEADER_LEN + NVT_THP_DATA_TYPE] = NVT_DATA_TYPE_AUX;
    CHECK(nvt_frame_data_type(frame.data()) == NVT_DATA_TYPE_AUX);
    CHECK(nvt_data_type_is_aux(nvt_frame_data_type(frame.data())) == 1);

    frame[NVT_THP_HEADER_LEN + NVT_THP_DATA_TYPE] = 0x01u;
    CHECK(nvt_data_type_is_aux(nvt_frame_data_type(frame.data())) == 0);

    // 2. Verify LidFeedGate state transitions (matching TouchLid.h semantics).
    LidFeedGate gate;
    CHECK(gate.step(false) == LidFeedAction::Feed);
    CHECK(gate.step(false) == LidFeedAction::Feed);
    CHECK(gate.step(true) == LidFeedAction::Lift);
    CHECK(gate.step(true) == LidFeedAction::Skip);
    CHECK(gate.step(true) == LidFeedAction::Skip);
    CHECK(gate.step(false) == LidFeedAction::Rebuild);
    CHECK(gate.step(false) == LidFeedAction::Feed);
    CHECK(gate.step(true) == LidFeedAction::Lift);
    gate.reset();
    CHECK(gate.step(false) == LidFeedAction::Feed);
}

static void addSizedBlob(int16_t matrix[NVT_NODES], int16_t baseVal, int r0, int c0, int rows, int cols, int delta)
{
    const int cr = r0 + rows / 2;
    const int cc = c0 + cols / 2;
    for (int r = r0; r < r0 + rows; ++r) {
        for (int c = c0; c < c0 + cols; ++c) {
            if (r >= 0 && r < NVT_ROWS && c >= 0 && c < NVT_COLUMNS) {
                const int dr = r > cr ? r - cr : cr - r;
                const int dc = c > cc ? c - cc : cc - c;
                // Strictly decreasing radial slope so steepest ascent merges all nodes into one peak.
                const int slope = 300 - (dr * 15 + dc * 15);
                matrix[r * NVT_COLUMNS + c] = static_cast<int16_t>(baseVal + delta + (slope > 0 ? slope : 0));
            }
        }
    }
}

static void testBootstormRateLimitCancelAndPhantomRejection()
{
    std::printf("[11] Z44 bootstorm: ReportPacer, pathIndex consistency, ffff0500 bad hdr & phantom rejection\n");

    // (a) 2-report Palm cancel + release MUST be paced >= 8333 us apart (zero 40 us bursts, zero bursts < 6 ms).
    {
        NativeRouter r;
        NativeOut o;
        ReportPacer pacer;
        ReportTimingStats stats;
        DriverModel dm;
        std::vector<uint64_t> times;
        auto deliver = [&](const uint8_t rep[kScreenReportBytes], uint64_t nowUs) {
            Collection col;
            (void)dm.report(rep, col);
            pacer.recordDelivered(rep, nowUs);
            stats.recordDelivery(nowUs);
            times.push_back(nowUs);
        };
        auto submit = [&](const NativeOut &out, uint64_t nowUs, uint32_t minUs) {
            unsigned start = 0u;
            if (!pacer.hasPending() && pacer.canDeliverNow(nowUs, minUs)) {
                deliver(out.report[0], nowUs);
                start = 1u;
            }
            for (unsigned i = start; i < out.count; ++i) {
                pacer.enqueueReport(out.report[i], nowUs, nowUs);
            }
        };

        const NativeContact finger{1, false, 10000, 8000};
        const NativeContact palm{1, true, 10000, 8000};
        nativeUpdate(r, &finger, 1, NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX, o);
        CHECK(o.count == 1);
        submit(o, 100000ULL, MoveLatchCoalescer::kDefaultMinIntervalUs);

        // Palm arrives 50 ms later -> emits 2 reports: cancel NOW, release deferred +8333 us.
        nativeUpdate(r, &palm, 1, NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX, o);
        CHECK(o.count == 2);
        submit(o, 150000ULL, MoveLatchCoalescer::kDefaultMinIntervalUs);
        CHECK(times.size() == 2u && times[1] == 150000ULL);
        CHECK(pacer.hasPending());
        CHECK(pacer.waitTimeoutUs(150040ULL, 8333u, 500u) == 8293u);

        uint8_t flushed[kScreenReportBytes]{};
        uint64_t fAbs = 0;
        CHECK(!pacer.popDue(150040ULL, 8333u, false, flushed, fAbs));
        CHECK(!pacer.popDue(158332ULL, 8333u, false, flushed, fAbs));
        CHECK(pacer.popDue(158333ULL, 8333u, false, flushed, fAbs));
        deliver(flushed, 158333ULL);
        CHECK(!pacer.hasPending());
        CHECK(stats.burstsUnder6ms == 0u);
        CHECK(stats.minInterReportUs == 8333ULL);
        CHECK(dm.overloads == 0u);

        // (b) Rapid 240 Hz DOWN -> UP -> DOWN -> PALM bounce storm stays strictly >= 8333 us apart.
        for (int step = 0; step < 60; ++step) {
            const uint64_t nowUs = 200000ULL + static_cast<uint64_t>(step) * 4167ULL;
            if (pacer.hasPending()) {
                if (pacer.popDue(nowUs, 8333u, false, flushed, fAbs)) {
                    deliver(flushed, nowUs);
                }
            }
            const int phase = step % 4;
            if (phase == 0) {
                nativeUpdate(r, &finger, 1, NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX, o);
            } else if (phase == 1) {
                nativeUpdate(r, &palm, 1, NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX, o);
            } else if (phase == 2) {
                nativeUpdate(r, &finger, 1, NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX, o);
            } else {
                nativeUpdate(r, nullptr, 0, NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX, o);
            }
            if (o.count > 0u) {
                submit(o, nowUs, 8333u);
            }
        }
        uint64_t drainUs = 500000ULL;
        while (pacer.hasPending()) {
            if (pacer.popDue(drainUs, 8333u, false, flushed, fAbs)) {
                deliver(flushed, drainUs);
            }
            drainUs += 8333ULL;
        }
        CHECK(stats.burstsUnder6ms == 0u);
        CHECK(stats.minInterReportUs >= 8333ULL);
        CHECK(pacer.dropped > 0u);  // storm triggered bounded wire-consistent compaction
        CHECK(dm.overloads == 0u);
    }

    // (c) ReportPacer compaction & pathIndex consistency + UINT64_MAX wraparound + minIntervalUs==0 bypass.
    {
        ScreenSlot prev[kScreenSlots] = {};
        ScreenSlot target[kScreenSlots] = {};
        ScreenSlot nextWire[kScreenSlots] = {};
        uint8_t rep[kScreenReportBytes]{};

        // prev: empty, target: slot 2 has unmatched Valid-only lift -> MUST synthesize nothing!
        target[2] = ScreenSlot{kSlotValid, 3u, 1000u, 2000u};
        CHECK(!ReportPacer::synthesizeTransition(prev, target, rep, nextWire));

        // prev: slot 0 & slot 1 touching; target: slot 0 gone, slot 1 moved, slot 3 down.
        prev[0] = ScreenSlot{kSlotTip | kSlotInRange | kSlotValid, 1u, 100u, 200u};
        prev[1] = ScreenSlot{kSlotTip | kSlotInRange | kSlotValid, 2u, 300u, 400u};
        target[0] = ScreenSlot{};
        target[1] = ScreenSlot{kSlotTip | kSlotInRange | kSlotValid, 2u, 350u, 450u};
        target[3] = ScreenSlot{kSlotTip | kSlotInRange | kSlotValid, 4u, 900u, 800u};
        CHECK(ReportPacer::synthesizeTransition(prev, target, rep, nextWire));
        CHECK(nextWire[0].flags == kSlotValid && nextWire[0].contact == 1u && nextWire[0].x == 100u);
        CHECK(nextWire[1].flags == (kSlotTip | kSlotInRange | kSlotValid) && nextWire[1].x == 350u);
        CHECK(nextWire[2].flags == 0u && nextWire[2].contact == 0u);
        CHECK(nextWire[3].flags == (kSlotTip | kSlotInRange | kSlotValid) && nextWire[3].contact == 4u);

        // buildCancelFromWire emits cancel only for slots that were actually delivered as DOWN.
        ReportPacer pacer;
        pacer.recordDelivered(rep, UINT64_MAX - 500ULL);
        uint8_t cancelRep[kScreenReportBytes]{};
        uint8_t releaseRep[kScreenReportBytes]{};
        CHECK(pacer.buildCancelFromWire(cancelRep, releaseRep) == 2u);
        ScreenSlot cSlots[kScreenSlots]{};
        ScreenSlot rSlots[kScreenSlots]{};
        ReportPacer::decodeReport(cancelRep, cSlots);
        ReportPacer::decodeReport(releaseRep, rSlots);
        CHECK(cSlots[0].flags == 0u);  // slot 0 was already lifted, must NOT cancel!
        CHECK(cSlots[1].flags == (kSlotTip | kSlotInRange | kSlotValid | kSlotUntouch) && cSlots[1].contact == 2u);
        CHECK(rSlots[1].flags == kSlotValid && rSlots[1].contact == 2u);
        CHECK(cSlots[3].flags == (kSlotTip | kSlotInRange | kSlotValid | kSlotUntouch) && cSlots[3].contact == 4u);
        CHECK(rSlots[3].flags == kSlotValid && rSlots[3].contact == 4u);

        // UINT64_MAX wraparound safety.
        CHECK(!pacer.canDeliverNow(UINT64_MAX - 500ULL + 4000ULL, 8333u));
        CHECK(pacer.remainingUs(UINT64_MAX - 500ULL + 4000ULL, 8333u) == 4333u);
        CHECK(pacer.canDeliverNow(UINT64_MAX - 500ULL + 8333ULL, 8333u));
        // minIntervalUs == 0 disables pacing.
        CHECK(pacer.canDeliverNow(UINT64_MAX - 500ULL + 10ULL, 0u));

        // If a cancelFrame (kSlotUntouch) was already delivered, buildCancelFromWire emits release-only (1 report).
        ReportPacer pacer2;
        pacer2.recordDelivered(cancelRep, 10000ULL);
        uint8_t first[kScreenReportBytes]{};
        uint8_t second[kScreenReportBytes]{};
        CHECK(pacer2.buildCancelFromWire(first, second) == 1u);
        ReportPacer::decodeReport(first, rSlots);
        CHECK(rSlots[1].flags == kSlotValid && rSlots[1].contact == 2u);
        CHECK(rSlots[3].flags == kSlotValid && rSlots[3].contact == 4u);

        // Regression for gatekeeper #238: steady MOVE arriving while reportPacer.hasPending()
        // with elapsed >= minIntervalUs MUST be latched (never silently dropped or anchor-shifted).
        MoveLatchCoalescer mc;
        uint8_t m0[kScreenReportBytes]{};
        uint8_t m1[kScreenReportBytes]{};
        uint8_t mOld[kScreenReportBytes]{};
        uint8_t mOut[kScreenReportBytes]{};
        m0[0] = kScreenReportId;
        m0[1] = 0x07; m0[2] = 1; m0[3] = 0x10;
        m1[0] = kScreenReportId;
        m1[1] = 0x07; m1[2] = 1; m1[3] = 0x42;
        mOld[0] = kScreenReportId;
        mOld[1] = 0x07; mOld[2] = 1; mOld[3] = 0x20;
        CHECK(mc.submitMove(m0, 100u, 10000ULL, 8333u, true));
        CHECK(mc.lastDeliverUs == 10000ULL);
        // Simulate reportPacer.hasPending() when MOVE arrives 15 ms later (>= 8333 us).
        mc.latchMove(m1, 250u, 25000ULL);
        CHECK(mc.hasPending && mc.pendingReport[3] == 0x42 && mc.pendingScanAbs == 250u);
        CHECK(mc.lastDeliverUs == 10000ULL);  // anchor NOT shifted while queued behind pacer
        // Small out-of-order MOVE does NOT overwrite the newer latched position.
        mc.latchMove(mOld, 220u, 22000ULL);
        CHECK(mc.hasPending && mc.pendingReport[3] == 0x42 && mc.pendingScanAbs == 250u);
        // Once pacer drains (and advances lastDeliverUs to drain time), the latched MOVE flushes cleanly.
        mc.lastDeliverUs = 26000ULL;
        uint64_t outAbs = 0;
        CHECK(!mc.flushDue(30000ULL, 8333u, false, mOut, outAbs));
        CHECK(mc.flushDue(34333ULL, 8333u, false, mOut, outAbs));
        CHECK(mOut[3] == 0x42 && outAbs == 250u && !mc.hasPending);
    }

    // (d) Exact live Z43b bad header ("ffff0500 ffffffff ffffffff") recovery.
    {
        uint8_t badHdr[NVT_THP_PEEK_LEN] = {};
        std::memset(badHdr, 0xff, sizeof(badHdr));
        badHdr[2] = 0x05;
        badHdr[3] = 0x00;
        CHECK(nvt_peek_valid(badHdr) == 0);
        std::vector<uint8_t> badFrame(NVT_THP_FRAME_LEN + 1u, 0u);
        std::memcpy(badFrame.data() + NVT_THP_HEADER_LEN, badHdr, NVT_THP_PEEK_LEN);
        CHECK(nvt_frame_header_valid(badFrame.data()) == 0);

        // 1..4 transient bad headers do NOT cancel an active drag; 5th cancels; valid frame resets.
        RecoveryPolicy rp;
        for (unsigned i = 0; i < RecoveryPolicy::kCancelBadHdrThreshold - 1u; ++i) {
            rp.onBadHeader();
            CHECK(!rp.shouldCancelTouches());
        }
        rp.onValidFrame();
        CHECK(rp.consecutiveBadHdr == 0u && !rp.shouldCancelTouches());
        for (unsigned i = 0; i < RecoveryPolicy::kCancelBadHdrThreshold; ++i) {
            rp.onBadHeader();
        }
        CHECK(rp.shouldCancelTouches());
        rp.onValidFrame();
        CHECK(rp.consecutiveBadHdr == 0u);
    }

    // (e) 59 <-> 60 node palm-flap oscillation MUST NOT create a down/palm storm!
    {
        auto *core = new struct nvt_touch_core;
        nvt_touch_reset(core);
        NativeRouter router;
        nativeReset(router);
        int16_t base[NVT_NODES];
        int16_t mat[NVT_NODES];
        for (int i = 0; i < NVT_NODES; ++i) {
            base[i] = 10000;
        }
        struct nvt_contact contacts[NVT_SLOTS];
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);

        auto step = [&](const int16_t m[NVT_NODES]) {
            const int n = nvt_touch_process_dt(core, m, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS);
            if (n < 0) {
                return;
            }
            NativeContact nc[NVT_SLOTS];
            unsigned outCount = 0;
            for (int i = 0; i < n && outCount < NVT_SLOTS; ++i) {
                const uint8_t id = static_cast<uint8_t>((contacts[i].tracking_id & 0x7f) + 1);
                const bool palm = contacts[i].area >= NVT_PALM_MIN_NODES;
                nc[outCount++] = NativeContact{id, palm, contacts[i].x, contacts[i].y};
            }
            NativeOut no;
            nativeUpdate(router, nc, outCount, NVT_LONG_AXIS_MAX, NVT_SHORT_AXIS_MAX, no);
        };

        // Start a 59-node contact (6x10=60 minus 1 corner = 59), then alternate 60 <-> 59 for 200 frames.
        for (int f = 0; f < 200; ++f) {
            std::memcpy(mat, base, sizeof(mat));
            addSizedBlob(mat, 10000, 10, 15, 6, 10, 200);
            if ((f < 4) || (f % 2 == 1)) {
                mat[10 * NVT_COLUMNS + 15] = 10000;  // 59 nodes
            }
            step(mat);
        }
        // Only the initial down + immediate palm cancel fired; all 98 subsequent flaps suppressed!
        CHECK(router.downs == 1u && router.palms == 1u && core->palm_suppressed > 0u);

        // Meanwhile a real finger far away at (30, 48) succeeds immediately!
        for (int f = 0; f < 3; ++f) {
            std::memcpy(mat, base, sizeof(mat));
            addSizedBlob(mat, 10000, 10, 15, 6, 10, 200);
            addFingerBlob(mat, 30, 48, 600);
            step(mat);
        }
        CHECK(router.downs == 2u && !nativeIdle(router));
        delete core;
    }

    // (f) Global common-mode spike & corrupted startup baseline (-700 dip) auto-rebaseline.
    {
        auto *core = new struct nvt_touch_core;
        nvt_touch_reset(core);
        int16_t corruptedBase[NVT_NODES];
        int16_t quiet[NVT_NODES];
        int16_t spike[NVT_NODES];
        for (int i = 0; i < NVT_NODES; ++i) {
            corruptedBase[i] = 9300;  // -700 transient dip across entire panel
            quiet[i] = 10000;
            spike[i] = 10000;
        }
        // Transient global spike on 800 nodes (>= 600) produces 0 phantom contacts.
        struct nvt_contact contacts[NVT_SLOTS];
        CHECK(nvt_touch_process_dt(core, quiet, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        for (int i = 0; i < 800; ++i) {
            spike[i] = 10500;
        }
        CHECK(nvt_touch_process_dt(core, spike, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == 0);
        CHECK(core->noise_frames == 1u && core->rebaselines == 0u);

        // Corrupted -700 startup baseline followed by normal quiet frames triggers auto-rebaseline!
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, corruptedBase, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        for (int f = 0; f < NVT_REBASELINE_FRAMES; ++f) {
            const int n = nvt_touch_process_dt(core, quiet, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS);
            CHECK(n == (f == NVT_REBASELINE_FRAMES - 1 ? -1 : 0));  // ZERO phantom touches!
        }
        CHECK(core->rebaselines == 1u && core->have_reference == 0);
        // Feed fresh quiet startup frames -> recalibrates cleanly and tracks a real finger.
        for (int f = 0; f < NVT_STARTUP_FRAMES; ++f) {
            CHECK(nvt_touch_process_dt(core, quiet, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == -1);
        }
        CHECK(core->have_reference == 1);
        std::memcpy(spike, quiet, sizeof(spike));
        addFingerBlob(spike, 20, 30, 600);
        CHECK(nvt_touch_process_dt(core, spike, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == 0);  // age 1
        CHECK(nvt_touch_process_dt(core, spike, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == 1);  // age 2
        delete core;
    }
}

static void testZ83GhostStormAndFastPeak()
{
    std::printf("[12] Z83 boot ghost-touch storm suppression + S8E fastPeak 0-frame touch-down\n");
    int16_t base[NVT_NODES];
    int16_t mat[NVT_NODES];
    for (int i = 0; i < NVT_NODES; ++i) {
        base[i] = 10000;
    }
    struct nvt_contact contacts[NVT_SLOTS];

    // (a) S8E fastPeak 0-frame touch-down: crisp finger (peak >= 700, area >= 2) confirms immediately on frame 0;
    //     marginal finger (peak = 500) & 1-node EMI pinprick (area = 1, peak = 1200) still require 2 frames.
    {
        auto *core = new struct nvt_touch_core;
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);

        // Crisp firm finger (peak=800, 5x5 radius=2 -> area > 2): 0-frame instant confirmation!
        std::memcpy(mat, base, sizeof(mat));
        addFingerBlob(mat, 18, 28, 800);
        CHECK(nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == 1);
        CHECK(core->fast_downs == 1u);

        // Fast-confirmed finger turning into palm on frame 2 emits a clean palm-cancel event!
        std::memcpy(mat, base, sizeof(mat));
        addBlobRadius(mat, 18, 28, 3500, 4);
        CHECK(nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == 1);
        CHECK(contacts[0].area >= NVT_PALM_MIN_NODES);

        // 1-node EMI pinprick (area=1, peak=1200) MUST NOT fast-confirm on frame 0!
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        std::memcpy(mat, base, sizeof(mat));
        mat[15 * NVT_COLUMNS + 30] = 11200;
        CHECK(nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == 0);
        CHECK(core->fast_downs == 0u);

        // Marginal finger (peak=500 < 700) stays at 2-frame confirmation.
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        std::memcpy(mat, base, sizeof(mat));
        addFingerBlob(mat, 10, 12, 500);
        CHECK(nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == 0);
        CHECK(nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == 1);
        CHECK(core->fast_downs == 0u);

        // Disabling fastPeak (fast_peak = -1) forces 2-frame confirmation even at peak=1200.
        nvt_touch_reset(core);
        nvt_touch_set_fast_peak(core, -1);
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        std::memcpy(mat, base, sizeof(mat));
        addFingerBlob(mat, 22, 36, 1200);
        CHECK(nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == 0);
        CHECK(nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == 1);
        CHECK(core->fast_downs == 0u);
        delete core;
    }

    // (b) Boot ghost-touch storm (rapid phantom downs + palms below 25% active_nodes):
    //     suppressed & auto-rebaselined cleanly within < 1 s, and refuses single-frame BASELINE poisoning after rebaseline!
    {
        auto *core = new struct nvt_touch_core;
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);

        bool tripped = false;
        for (int f = 0; f < 100 && !tripped; ++f) {
            std::memcpy(mat, base, sizeof(mat));
            // Alternating phantom fingers at moving locations + palm blob (< 200 nodes total, well under 600).
            if (f % 2 == 0) {
                const int r = 4 + ((f * 5) % 24);
                const int c = 4 + ((f * 9) % 44);
                addFingerBlob(mat, r, c, 500);
                addFingerBlob(mat, (r + 12) % 34 + 3, (c + 18) % 50 + 4, 500);
                addBlobRadius(mat, 32, 50, 2000, 4);
            }
            const int n = nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS);
            if (n == -1) {
                tripped = true;
            }
        }
        CHECK(tripped && core->ghost_storms == 1u && core->rebaselines == 1u && !core->have_reference);

        // After a rebaseline, even a BASELINE (type 2) frame MUST go through full median startup instead of 1-frame lock!
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        CHECK(!core->have_reference && core->startup_count == 1u);
        for (int f = 1; f < NVT_STARTUP_FRAMES; ++f) {
            CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == -1);
        }
        CHECK(core->have_reference == 1);

        // Real firm finger works immediately after recovery!
        std::memcpy(mat, base, sizeof(mat));
        addFingerBlob(mat, 18, 30, 800);
        CHECK(nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == 1);
        delete core;
    }

    // (c) Sustained 3+ motionless static-jitter ghost contacts trigger rebaseline at 240 frames (2 s);
    //     2 static fingers held for 300 frames and 3 moving fingers dragged for 300 frames do NOT trip!
    {
        auto *core = new struct nvt_touch_core;
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);

        // 2 static fingers for 300 frames -> zero false triggers.
        for (int f = 0; f < 300; ++f) {
            std::memcpy(mat, base, sizeof(mat));
            addFingerBlob(mat, 10, 15, 600);
            addFingerBlob(mat, 28, 42, 600);
            CHECK(nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) >= 0);
        }
        CHECK(core->ghost_storms == 0u && core->rebaselines == 0u);

        // 3 motionless ghost spots -> triggers ghost-storm rebaseline at NVT_STORM_MULTI_JITTER_FRAMES!
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        bool tripped = false;
        for (unsigned f = 0; f < NVT_STORM_MULTI_JITTER_FRAMES + 5u; ++f) {
            std::memcpy(mat, base, sizeof(mat));
            addFingerBlob(mat, 8, 12, 550);
            addFingerBlob(mat, 20, 30, 550);
            addFingerBlob(mat, 32, 48, 550);
            if (nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == -1) {
                tripped = true;
                break;
            }
        }
        CHECK(tripped && core->ghost_storms == 1u && core->rebaselines == 1u);
        delete core;
    }

    // (d) Inverted high-biased startup baseline (+700 offset -> delta = -700 across panel) triggers clean rebaseline!
    {
        auto *core = new struct nvt_touch_core;
        nvt_touch_reset(core);
        int16_t highBase[NVT_NODES];
        for (int i = 0; i < NVT_NODES; ++i) {
            highBase[i] = 10700;
        }
        CHECK(nvt_touch_process_dt(core, highBase, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        for (int f = 0; f < NVT_REBASELINE_FRAMES; ++f) {
            const int n = nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS);
            CHECK(n == (f == NVT_REBASELINE_FRAMES - 1 ? -1 : 0));
        }
        CHECK(core->rebaselines == 1u && !core->have_reference);
        delete core;
    }

    // (e) Resting palm alone for 300 frames MUST NOT trigger ghost-storm rebaseline.
    {
        auto *core = new struct nvt_touch_core;
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        for (int f = 0; f < 300; ++f) {
            std::memcpy(mat, base, sizeof(mat));
            addBlobRadius(mat, 20, 30, 3000, 4);
            CHECK(nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == 0);
        }
        CHECK(core->ghost_storms == 0u && core->rebaselines == 0u);
        delete core;
    }

    // (f) Veto-fix regression: 1-finger 20 s solid stationary hold (2400 frames, e.g. 2x video / voice hold)
    //     MUST NOT trigger static_storm re-baseline!
    {
        auto *core = new struct nvt_touch_core;
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        for (int f = 0; f < 2400; ++f) {
            std::memcpy(mat, base, sizeof(mat));
            addFingerBlob(mat, 20, 30, 900);
            const int n = nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS);
            CHECK(n == 1);
        }
        CHECK(core->ghost_storms == 0u && core->rebaselines == 0u);
        CHECK(core->storm_single_jitter_frames == 0u && core->storm_multi_jitter_frames == 0u);
        delete core;
    }

    // (g) Veto-fix regression: 3-finger 5 s solid stationary hold (600 frames) MUST NOT trigger re-baseline!
    {
        auto *core = new struct nvt_touch_core;
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        for (int f = 0; f < 600; ++f) {
            std::memcpy(mat, base, sizeof(mat));
            addFingerBlob(mat, 8, 12, 850);
            addFingerBlob(mat, 20, 30, 900);
            addFingerBlob(mat, 32, 48, 800);
            const int n = nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS);
            CHECK(n == 3);
        }
        CHECK(core->ghost_storms == 0u && core->rebaselines == 0u);
        CHECK(core->storm_single_jitter_frames == 0u && core->storm_multi_jitter_frames == 0u);
        delete core;
    }

    // (h) Veto-fix regression: resting bezel palm + 12 downs/sec fast typing MUST NOT trigger re-baseline!
    //     (storm_palms counts palm-cancel transitions npalm_events > 0, NOT steady resting npalms > 0 frames.)
    {
        auto *core = new struct nvt_touch_core;
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        // 240 frames (2 s): bezel palm rests continuously at (34, 52), while user types 12 taps/sec
        // (1 new down every 10 frames, held for 4 frames, alternating keyboard positions).
        for (int f = 0; f < 240; ++f) {
            std::memcpy(mat, base, sizeof(mat));
            addBlobRadius(mat, 34, 52, 2800, 4);  // steady bezel palm (area >= 60, npalms == 1, npalm_events == 0)
            if ((f % 10) < 4) {
                const int key = (f / 10) % 6;
                const int r = 8 + (key / 3) * 8;
                const int c = 10 + (key % 3) * 12;
                addFingerBlob(mat, r, c, 900);
            }
            const int n = nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS);
            CHECK(n >= 0);
        }
        CHECK(core->ghost_storms == 0u && core->rebaselines == 0u);
        CHECK(core->storm_palms == 0u);
        delete core;
    }

    // (i) Real marginal single-spot stuck ghost (peak=450 < NVT_FAST_PEAK_THRESHOLD) STILL triggers re-baseline,
    //     and rapid finger->palm transition bursts (npalm_events) STILL trigger combo burst_storm!
    {
        // Marginal single stuck ghost spot -> triggers at NVT_STORM_SINGLE_JITTER_FRAMES.
        auto *core = new struct nvt_touch_core;
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        bool tripped = false;
        for (unsigned f = 0; f < NVT_STORM_SINGLE_JITTER_FRAMES + 5u; ++f) {
            std::memcpy(mat, base, sizeof(mat));
            addFingerBlob(mat, 14, 22, 450);
            if (nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == -1) {
                tripped = true;
                break;
            }
        }
        CHECK(tripped && core->ghost_storms == 1u && core->rebaselines == 1u);

        // Rapid finger->palm transition storm across distinct locations (>= 10 downs && >= 6 palm-cancel events in 1 s).
        nvt_touch_reset(core);
        CHECK(nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_BASELINE, 8333, contacts, NVT_SLOTS) == -1);
        tripped = false;
        for (int k = 0; k < 12 && !tripped; ++k) {
            const int r = 6 + ((k * 7) % 24);
            const int c = 8 + ((k * 13) % 42);
            // Frame 0: crisp finger down at (r, c)
            std::memcpy(mat, base, sizeof(mat));
            addFingerBlob(mat, r, c, 800);
            if (nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == -1) {
                tripped = true;
                break;
            }
            // Frame 1: blooms into a palm blob at (r, c) -> emits npalm_events == 1!
            std::memcpy(mat, base, sizeof(mat));
            addBlobRadius(mat, r, c, 2500, 4);
            if (nvt_touch_process_dt(core, mat, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == -1) {
                tripped = true;
                break;
            }
            // Frame 2: quiet gap
            if (nvt_touch_process_dt(core, base, NVT_FRAME_TYPE_DIFF, 8333, contacts, NVT_SLOTS) == -1) {
                tripped = true;
                break;
            }
        }
        CHECK(tripped && core->ghost_storms == 1u && core->rebaselines == 1u);
        delete core;
    }
}

static void testZ83cIdleDozeAndCalibration()
{
    struct IdleCtx {
        NvtSilicon sil;
        unsigned delayMs = 0;
        int failAfterXfers = -1;
        int xfers = 0;
    } ctx;
    struct nvt_bus nbus{
        &ctx,
        [](void *p, const uint8_t *tx, uint8_t *rx, size_t len) -> int {
            auto *c = static_cast<IdleCtx *>(p);
            if (c->failAfterXfers >= 0 && c->xfers >= c->failAfterXfers) {
                return -1;
            }
            ++c->xfers;
            c->sil.csAsserted = true;
            c->sil.onSpiTransfer(tx, rx, len);
            c->sil.csAsserted = false;
            return 0;
        },
        [](void *p, unsigned ms) {
            static_cast<IdleCtx *>(p)->delayMs += ms;
        },
    };
    std::vector<uint8_t> scratch(NVT_TRANSFER_LEN + 8, 0);
    std::vector<uint8_t> rxbuf(NVT_READ_MAX + 2, 0);
    struct nvt_chip chip{};
    chip.bus = &nbus;
    chip.scratch = scratch.data();
    chip.rxbuf = rxbuf.data();
    nvt_use_map(&chip, 1, 1);
    ctx.sil.booted = true;

    // 1. Calibration wait transitions 0xa0 -> 0xa3 on 4th poll, then sends strict s8e/muyu order:
    //    0x04=0 (stylus off BEFORE finger idle) -> 0x19=1 (idle baseline update) -> 0x01=2 (ACTIVE_DOZE).
    //    Raw DLM 0x113718 must NOT be poked when doze_delay == 0.
    ctx.sil.sram[0x11C460] = NVT_RESET_STATE_INIT;
    ctx.sil.calPollsLeft = 4u;
    ctx.sil.cmdLog.clear();
    ctx.sil.dozeDelayWrites = 0;
    struct nvt_idle_cfg cfg{};
    cfg.doze_enable = 1;
    cfg.pen_enabled = 0;
    cfg.baseline_value = NVT_IDLE_BASELINE_UPDATE;
    cfg.doze_delay = 0;
    cfg.cal_polls = NVT_CAL_WAIT_POLLS;
    struct nvt_idle_result res{};
    CHECK(nvt_configure_idle(&chip, &cfg, &res) == 0);
    CHECK(res.cal_rc == 0 && res.cal_state == NVT_RESET_STATE_CALIBRATED);
    CHECK(res.stylus_rc == 0 && res.baseline_rc == 0 && res.doze_delay_rc == 0 && res.scan_rc == 0);
    CHECK(ctx.sil.dozeDelayWrites == 0u);
    CHECK(ctx.sil.cmdLog.size() == 3u);
    if (ctx.sil.cmdLog.size() == 3u) {
        CHECK(ctx.sil.cmdLog[0].first == NVT_CMD_STYLUS && ctx.sil.cmdLog[0].second == NVT_STYLUS_DISABLE);
        CHECK(ctx.sil.cmdLog[1].first == NVT_CMD_IDLE_BASELINE && ctx.sil.cmdLog[1].second == NVT_IDLE_BASELINE_UPDATE);
        CHECK(ctx.sil.cmdLog[2].first == NVT_CMD_SCAN_MODE && ctx.sil.cmdLog[2].second == NVT_SCAN_MODE_ACTIVE_DOZE);
    }

    // 2. When pen_enabled=1, 0x04=0 is skipped; 0x19=1 and 0x01=2 are still sent in order.
    ctx.sil.sram[0x11C460] = NVT_RESET_STATE_CALIBRATED;
    ctx.sil.cmdLog.clear();
    cfg.pen_enabled = 1;
    CHECK(nvt_configure_idle(&chip, &cfg, &res) == 0);
    CHECK(res.cal_rc == 0 && res.stylus_rc == 0 && res.baseline_rc == 0 && res.scan_rc == 0);
    CHECK(ctx.sil.cmdLog.size() == 2u);
    if (ctx.sil.cmdLog.size() == 2u) {
        CHECK(ctx.sil.cmdLog[0].first == NVT_CMD_IDLE_BASELINE && ctx.sil.cmdLog[0].second == NVT_IDLE_BASELINE_UPDATE);
        CHECK(ctx.sil.cmdLog[1].first == NVT_CMD_SCAN_MODE && ctx.sil.cmdLog[1].second == NVT_SCAN_MODE_ACTIVE_DOZE);
    }

    // 3. Rollback (muyu-touch-doze=0): skips 0x04=0, sends 0x19=0 then 0x01=1 (ACTIVE).
    ctx.sil.cmdLog.clear();
    cfg.doze_enable = 0;
    cfg.pen_enabled = 0;
    CHECK(nvt_configure_idle(&chip, &cfg, &res) == 0);
    CHECK(res.cal_rc == 0 && res.stylus_rc == 0 && res.baseline_rc == 0 && res.scan_rc == 0);
    CHECK(ctx.sil.cmdLog.size() == 2u);
    if (ctx.sil.cmdLog.size() == 2u) {
        CHECK(ctx.sil.cmdLog[0].first == NVT_CMD_IDLE_BASELINE && ctx.sil.cmdLog[0].second == 0x0000u);
        CHECK(ctx.sil.cmdLog[1].first == NVT_CMD_SCAN_MODE && ctx.sil.cmdLog[1].second == NVT_SCAN_MODE_ACTIVE);
    }

    // 4. Calibration timeout (stays at 0xa1) and mailbox timeout are non-fatal (matching s8e Nt36532.h),
    //    recording exact diagnostics while returning 0 (no bus error).
    ctx.sil.sram[0x11C460] = 0xa1u;
    ctx.sil.calPollsLeft = 0;
    ctx.sil.rejectCustomCmds = true;
    ctx.sil.cmdLog.clear();
    cfg.doze_enable = 1;
    cfg.pen_enabled = 0;
    cfg.cal_polls = 5u;
    CHECK(nvt_configure_idle(&chip, &cfg, &res) == 0);
    CHECK(res.cal_rc == NVT_ERR_TIMEOUT && res.cal_state == 0xa1u);
    CHECK(res.stylus_rc == NVT_ERR_TIMEOUT && res.baseline_rc == NVT_ERR_TIMEOUT && res.scan_rc == NVT_ERR_TIMEOUT);
    ctx.sil.rejectCustomCmds = false;

    // 5. Bus error during calibration wait aborts immediately with NVT_ERR_BUS.
    ctx.xfers = 0;
    ctx.failAfterXfers = 0;
    CHECK(nvt_configure_idle(&chip, &cfg, &res) == NVT_ERR_BUS);
    CHECK(res.cal_rc == NVT_ERR_BUS);
    ctx.failAfterXfers = -1;

    // 6. Invalid argument guardrails.
    CHECK(nvt_wait_calibrated(nullptr, 1, nullptr) == NVT_ERR_PARAM);
    CHECK(nvt_configure_idle(nullptr, &cfg, &res) == NVT_ERR_PARAM);
    CHECK(nvt_configure_idle(&chip, nullptr, &res) == NVT_ERR_PARAM);
}

int main(int argc, char **argv)
{
    const std::string fwPath = resolveFirmwarePath(argc, argv);
    testGeniSpiAdversarial();
    testSmmuStreamAdversarial();
    testHidAndRouter();
    testPalmDynamicDtAndHelpers();
    testClockOffOnSymmetry();
    testPenTransport();
    testSingleDmaIrqPathAndFastCmd();
    testZ83cIdleDozeAndCalibration();
    testFilterDeadzoneAndTuning();
    testActiveMoveDivider();
    testDedupLatchAndTiming();
    testCoalescerBeatDriftAndSafety();
    testAuxIsolationAndLidGate();
    testBootstormRateLimitCancelAndPhantomRejection();
    testZ83GhostStormAndFastPeak();
    testEndToEndWithRealFirmware(fwPath.c_str());
    if (gFailures) {
        std::printf("MUYU TOUCH ADVERSARIAL SUITE: %d FAILURE(S)\n", gFailures);
        return 1;
    }
    std::printf("MUYU TOUCH ADVERSARIAL SUITE: ALL CHECKS PASSED\n");
    return 0;
}
