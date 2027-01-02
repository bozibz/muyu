// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for system sleep/wake Bluetooth behavior:
//   - Sm8750BtTtyState.h: blocking write waits across pending bring-up (boot < 0) instead of
//     failing with EAGAIN, select(FWRITE) reports not-ready while boot < 0, and parked sleep
//     (boot == 0) keeps select(FREAD) and blocking read waiting without EIO.
//   - BtBringup.h sleepMode / uartSuspend / uartResume: keeps BT_EN high, shared rails held,
//     TLMM default pins, buffered RX bytes, and ErhaiBtHciShim state across sleep while parking
//     QUP2 SE6 and recovering cleanly even from full CX collapse without HCI_Reset/fw reload.
#include "BtBringup.h"
#include "ErhaiBtHciShim.h"
#include "QcaSim.h"
#include "Sm8750BtTtyState.h"
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

using namespace sm8750bt;
using namespace sm8750bt::sim;

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

struct SleepBoard {
  uint64_t us = 0;
  std::map<uint32_t, uint32_t> gcc;
  bool stuckBranch = false, rcgPending = false;
  std::map<uint32_t, uint32_t> tlmm;
  std::map<uint32_t, uint32_t> se;
  uint32_t fwRevision = 0x0206, qupVersion = 0x40000000, hwParam = 0x20300000;
  bool mActive = false, sActive = false;
  uint32_t txRemaining = 0, mIrq = 0, sIrq = 0;
  std::deque<uint32_t> txFifo;
  std::deque<uint8_t> rxFifo, chipTx;
  static constexpr size_t kRxBytes = 64;
  Sim chip;
  bool powered = false, railsOn = false;
  uint64_t poweredAt = 0;
  unsigned unclocked = 0, railsGets = 0, railsPuts = 0;
  std::vector<std::pair<uint32_t, uint32_t>> btEnWrites;
  std::vector<std::string> writeOrder;

  SleepBoard()
  {
    stock(chip);
    tlmm[kPins[kPinBtEn].gpio * kTlmmStride] = pinConfig(-1, 0, kUartDriveMa, true);
    tlmm[kPins[kPinBtEn].gpio * kTlmmStride + 4] = 0;
    gcc[kGccS6Rcg + kRcgCfg] = 1;
  }

  bool voted(uint32_t bit) const
  {
    auto it = gcc.find(kGccQup2Vote);
    return it != gcc.end() && (it->second & bit);
  }
  bool clocked() const
  {
    for (const Branch &b : kBranches)
      if (!voted(b.vote) || stuckBranch) return false;
    return true;
  }
  bool pinIsEngine(unsigned gpio) const
  {
    auto it = tlmm.find(gpio * kTlmmStride);
    return it != tlmm.end() && ((it->second >> 2) & 0xfu) == 1;
  }
  bool loopback() const
  {
    auto it = se.find(kUartLoopback);
    return it != se.end() && (it->second & kLoopRxTx);
  }
  uint32_t reg(uint32_t off) const
  {
    auto it = se.find(off);
    return it == se.end() ? 0 : it->second;
  }
  uint32_t g(uint32_t off) const
  {
    auto it = gcc.find(off);
    return it == gcc.end() ? 0 : it->second;
  }
  uint32_t sourceHz() const
  {
    const uint32_t r = kGccS6Rcg;
    if (g(r + kRcgDfsCmd) & 1) {
      const unsigned l = reg(kClkSel) & 7u;
      return rcgRate(g(r + kRcgDfsPerf + 4 * l), g(r + kRcgDfsM + 4 * l), g(r + kRcgDfsN + 4 * l));
    }
    return rcgRate(g(r + kRcgCfg), g(r + kRcgM), g(r + kRcgN));
  }
  uint32_t hostBaud() const
  {
    const SerClk k = decodeSerClk(reg(kSerMClkCfg));
    return k.enabled && k.divider ? sourceHz() / k.divider / 16 : 0;
  }
  bool chipReady() const { return powered && us >= poweredAt + 50000; }
  bool rfrReady() const
  {
    const uint32_t m = reg(kUartManualRfr);
    if (m & kRfrManual) return !(m & kRfrNotReady);
    return rxFifo.size() + 8 <= kRxBytes;
  }
  bool ctsOk() const
  {
    if (reg(kUartTxTransCfg) & kUartCtsMask) return true;
    if (loopback()) return rfrReady();
    return chipReady() && pinIsEngine(kPins[kPinCts].gpio);
  }
  void power()
  {
    const auto cfgIt = tlmm.find(kPins[kPinBtEn].gpio * kTlmmStride);
    const auto ioIt = tlmm.find(kPins[kPinBtEn].gpio * kTlmmStride + 4);
    const uint32_t cfg = cfgIt == tlmm.end() ? 0 : cfgIt->second;
    const uint32_t io = ioIt == tlmm.end() ? 0 : ioIt->second;
    const PinDecode d = decodePin(cfg, io);
    const bool on = railsOn && d.function == 0 && d.outputEnable && d.out;
    if (on && !powered) poweredAt = us;
    if (!on && powered) {
      Sim fresh;
      fresh.files = chip.files;
      fresh.expect[0] = chip.expect[0];
      fresh.expect[1] = chip.expect[1];
      std::memcpy(fresh.address, chip.nvmDefault, 6);
      std::memcpy(fresh.nvmDefault, chip.nvmDefault, 6);
      chip = fresh;
      chipTx.clear();
    }
    powered = on;
  }
  void wireOut(uint8_t b)
  {
    if (loopback()) {
      rxFifo.push_back(b);
      return;
    }
    if (!pinIsEngine(kPins[kPinTx].gpio) || !chipReady() || hostBaud() != chip.chipBaud) return;
    chip.flow = !(reg(kUartTxTransCfg) & kUartCtsMask);
    chip.rxByte(b);
  }
  void tick()
  {
    power();
    while (mActive && !txFifo.empty() && ctsOk()) {
      const uint32_t w = txFifo.front();
      txFifo.pop_front();
      const unsigned n = txRemaining < 4 ? txRemaining : 4;
      for (unsigned i = 0; i < n; ++i) wireOut(uint8_t(w >> (8 * i)));
      txRemaining -= n;
      if (!txRemaining) {
        mActive = false;
        mIrq |= kMCmdDone;
      }
    }
    if (!sActive || !pinIsEngine(kPins[kPinRx].gpio) || loopback()) return;
    for (;;) {
      if (chipTx.empty()) {
        if (chip.events.empty()) break;
        auto e = chip.events.front();
        chip.events.pop_front();
        if (e.first != hostBaud()) continue;
        chipTx.insert(chipTx.end(), e.second.begin(), e.second.end());
        chipTx.push_front(kH4Event);
      }
      if (!rfrReady()) break;
      rxFifo.push_back(chipTx.front());
      chipTx.pop_front();
    }
  }
  uint32_t read(unsigned win, uint32_t off)
  {
    tick();
    if (win == kWinGcc) {
      for (const Branch &b : kBranches)
        if (off == b.cbcr) return clocked() || (voted(b.vote) && !stuckBranch) ? (b.hwcg ? kCbcrClkOff | kCbcrHwCtl : 0u) : kCbcrClkOff;
      if (off == kGccS6Rcg) {
        const uint32_t v = g(off) | (rcgPending ? kRcgCmdUpdate : 0u);
        rcgPending = false;
        return v;
      }
      return g(off);
    }
    if (win == kWinTlmm) {
      if (off == kPins[kPinSwCtrl].gpio * kTlmmStride + 4) return powered ? 1u : 0u;
      auto it = tlmm.find(off);
      return it == tlmm.end() ? 0 : it->second;
    }
    if (!clocked()) {
      ++unclocked;
      return 0xffffffffu;
    }
    if (win == kWinQup) return off == kQupHwVersion ? qupVersion : 0;
    switch (off) {
    case kFwRevision: return fwRevision;
    case kHwParam0:
    case kHwParam1: return hwParam;
    case kGeniStatus: return (mActive ? kMCmdActive : 0u) | (sActive ? kSCmdActive : 0u);
    case kMIrqStatus: return mIrq;
    case kSIrqStatus: return sIrq | (rxFifo.empty() ? 0u : kSRxFifoLast);
    case kTxFifoStatus: return uint32_t(txFifo.size());
    case kRxFifoStatus: {
      const size_t n = rxFifo.size();
      return uint32_t((n + 3) / 4) | (n % 4 ? kRxLast | uint32_t(n % 4) << kRxLastValidShift : 0u);
    }
    case kRxFifo: {
      uint32_t w = 0;
      for (unsigned i = 0; i < 4 && !rxFifo.empty(); ++i) {
        w |= uint32_t(rxFifo.front()) << (8 * i);
        rxFifo.pop_front();
      }
      return w;
    }
    case kGeniIos: return (powered && pinIsEngine(kPins[kPinRx].gpio) ? kIosRx : 0u) | (ctsOk() ? 0u : kIosCts);
    case kMCmdCtrl:
    case kSCmdCtrl: return 0;
    default: return reg(off);
    }
  }
  void write(unsigned win, uint32_t off, uint32_t v, const char *what)
  {
    writeOrder.push_back(what);
    if (win == kWinGcc) {
      if (off == kGccS6Rcg) {
        if (v & kRcgCmdUpdate) rcgPending = true;
        gcc[off] = v & ~kRcgCmdUpdate;
      } else {
        gcc[off] = v;
      }
      tick();
      return;
    }
    if (win == kWinTlmm) {
      const uint32_t btCfg = kPins[kPinBtEn].gpio * kTlmmStride;
      if (off == btCfg || off == btCfg + 4) btEnWrites.push_back({off, v});
      tlmm[off] = v;
      tick();
      return;
    }
    if (!clocked()) {
      ++unclocked;
      return;
    }
    if (win == kWinQup) return;
    switch (off) {
    case kMCmd0:
      if ((v >> kOpcodeShift) == kUartStartTx) {
        mActive = true;
        txRemaining = reg(kUartTxTransLen);
      }
      break;
    case kTxFifo:
      if (mActive) txFifo.push_back(v);
      break;
    case kSCmd0:
      if ((v >> kOpcodeShift) == kUartStartRead) sActive = true;
      break;
    case kMCmdCtrl:
      if (v & (kCmdCancel | kCmdAbort)) {
        mActive = false;
        txFifo.clear();
        mIrq |= (v & kCmdCancel) ? kIrqCmdCancel : kIrqCmdAbort;
      }
      break;
    case kSCmdCtrl:
      if (v & (kCmdCancel | kCmdAbort)) {
        sActive = false;
        sIrq |= (v & kCmdCancel) ? kIrqCmdCancel : kIrqCmdAbort;
      }
      break;
    case kMIrqClear: mIrq &= ~v; break;
    case kSIrqClear: sIrq &= ~v; break;
    default: se[off] = v; break;
    }
    tick();
  }
};

static Hw hwFor(SleepBoard &b)
{
  Hw hw;
  hw.ctx = &b;
  hw.read = [](void *c, unsigned w, uint32_t off) { return static_cast<SleepBoard *>(c)->read(w, off); };
  hw.write = [](void *c, unsigned w, uint32_t off, uint32_t v, const char *what) { static_cast<SleepBoard *>(c)->write(w, off, v, what); };
  hw.udelay = [](void *c, unsigned us) {
    static_cast<SleepBoard *>(c)->us += us;
    static_cast<SleepBoard *>(c)->tick();
  };
  hw.msleep = [](void *c, unsigned ms) {
    static_cast<SleepBoard *>(c)->us += uint64_t(ms) * 1000;
    static_cast<SleepBoard *>(c)->tick();
  };
  hw.nowUs = [](void *c) { return static_cast<SleepBoard *>(c)->us; };
  hw.voteLock = [](void *, int) { return 0; };
  hw.pmuLock = [](void *, int) { return 0; };
  hw.railsGet = [](void *c) {
    SleepBoard *b = static_cast<SleepBoard *>(c);
    ++b->railsGets;
    b->railsOn = true;
    b->tick();
    return 0;
  };
  hw.railsPut = [](void *c, bool release) {
    SleepBoard *b = static_cast<SleepBoard *>(c);
    ++b->railsPuts;
    if (release) b->railsOn = false;
    b->tick();
    return 0u;
  };
  return hw;
}

static FwIo fwFor(SleepBoard &b)
{
  FwIo f;
  f.ctx = &b;
  f.size = [](void *c, const char *name, uint32_t *bytes) {
    auto &files = static_cast<SleepBoard *>(c)->chip.files;
    auto it = files.find(name);
    if (it == files.end()) return -4;
    *bytes = uint32_t(it->second.size());
    return 0;
  };
  f.read = [](void *c, const char *name, uint32_t off, uint8_t *to, uint32_t n) {
    auto &files = static_cast<SleepBoard *>(c)->chip.files;
    auto it = files.find(name);
    if (it == files.end() || size_t(off) + n > it->second.size()) return -5;
    std::memcpy(to, it->second.data() + off, n);
    return 0;
  };
  return f;
}

static const uint8_t kAddr[6] = {0x02, 0x00, 0x00, 0x5e, 0x10, 0x01};
static Bringup gB;
static uint8_t gNvm[kNvmMaxBytes];
static uint8_t gStream[4096];

static Options level4Options()
{
  Options o;
  o.level = 4;
  o.setup.address = kAddr;
  return o;
}

static void testTtyBlockingWriteAndSelect()
{
  int err = -1;
  // Blocking write while bring-up is pending (boot = -1) must WAIT instead of failing with EAGAIN.
  CHECK(sm8750_bt_tty_write_step(true, false, -1, false, 16, 0, 4096, &err) == SM8750_BT_TTY_BLOCK && err == 0);
  CHECK(sm8750_bt_tty_write_step(true, false, -1, true, 16, 0, 4096, &err) == SM8750_BT_TTY_ERR && err == EAGAIN);
  // select(FWRITE) must NOT report writable while boot = -1, preventing bluetoothd from issuing a failing write.
  CHECK(!sm8750_bt_tty_select_ready(true, false, -1, true, 0, 0, 4096));
  CHECK(!sm8750_bt_tty_select_ready(true, false, -1, false, 0, 0, 4096));

  // Ready state (boot == 0): FWRITE ready when FIFO has space, blocks when full; FREAD waits quietly across sleep.
  CHECK(sm8750_bt_tty_write_step(true, false, 0, false, 16, 0, 4096, &err) == SM8750_BT_TTY_READY && err == 0);
  CHECK(sm8750_bt_tty_select_ready(true, false, 0, true, 0, 0, 4096));
  CHECK(!sm8750_bt_tty_select_ready(true, false, 0, true, 0, 4096, 4096));
  CHECK(sm8750_bt_tty_write_step(true, false, 0, false, 16, 4090, 4096, &err) == SM8750_BT_TTY_BLOCK);
  CHECK(sm8750_bt_tty_read_step(true, false, 0, false, 0, &err) == SM8750_BT_TTY_BLOCK && err == 0);
  CHECK(!sm8750_bt_tty_select_ready(true, false, 0, false, 0, 0, 4096));
  CHECK(sm8750_bt_tty_read_step(true, false, 0, false, 3, &err) == SM8750_BT_TTY_READY && err == 0);
  CHECK(sm8750_bt_tty_select_ready(true, false, 0, false, 3, 0, 4096));

  // Down / closed errors.
  CHECK(sm8750_bt_tty_io_status(true, false, ENETDOWN) == EIO);
  CHECK(sm8750_bt_tty_read_step(true, false, ENETDOWN, false, 0, &err) == SM8750_BT_TTY_ERR && err == EIO);
  CHECK(sm8750_bt_tty_write_step(true, false, ENETDOWN, false, 4, 0, 4096, &err) == SM8750_BT_TTY_ERR && err == EIO);
  CHECK(sm8750_bt_tty_select_ready(true, false, ENETDOWN, false, 0, 0, 4096));
  CHECK(sm8750_bt_tty_select_ready(true, false, ENETDOWN, true, 0, 0, 4096));
  CHECK(sm8750_bt_tty_io_status(false, false, 0) == ENXIO);
  CHECK(sm8750_bt_tty_io_status(true, true, 0) == ENXIO);
}

static void testSleepModeSelection()
{
  CHECK(sleepMode(true, true, true, true, 3200000) == SleepMode::kParkUart);
  CHECK(sleepMode(false, true, true, true, 3200000) == SleepMode::kQuiesce);
  CHECK(sleepMode(true, false, true, true, 3200000) == SleepMode::kQuiesce);
  CHECK(sleepMode(true, true, false, true, 3200000) == SleepMode::kQuiesce);
  CHECK(sleepMode(true, true, true, false, 3200000) == SleepMode::kQuiesce);
  CHECK(sleepMode(true, true, true, true, 0) == SleepMode::kQuiesce);
}

static void testUartSuspendResumePreservesControllerAndState()
{
  SleepBoard b;
  const Hw hw = hwFor(b);
  const Options o = level4Options();
  gB = Bringup{};
  CHECK(bringUp(gB, hw, o, fwFor(b), gNvm, sizeof gNvm) == kBtOk && gB.up);
  CHECK(b.powered && gB.port.baud == 3200000);

  // Attach runtime raw stream and populate shim controller state (as after bluetoothd init + LE connect).
  gB.port.raw = gStream;
  gB.port.rawCap = sizeof gStream;
  gB.port.rawHave = 0;
  ErhaiBtHciShim shim;
  shim.resetController();
  const uint8_t leFeatCmd[] = {0x01, 0x03, 0x20, 0x00};
  (void)leFeatCmd;
  const uint8_t leFeatReply[] = {0x04, 0x0e, 0x0c, 0x01, 0x03, 0x20, 0x00, 0xff, 0x09, 0, 0, 0, 0x65, 0, 0};
  const uint8_t leConnEv[] = {0x04, 0x3e, 0x13, 0x01, 0x00, 0x01, 0x00, 0, 0, 1, 2, 3, 4, 5, 6, 0x18, 0, 0, 0, 0x2a, 0, 0};
  size_t fwd = shim.forwardRealRx(leFeatReply, sizeof leFeatReply, [](const uint8_t *, size_t n) { return n; });
  CHECK(fwd == sizeof leFeatReply && shim.hasLeFeatures);
  fwd = shim.forwardRealRx(leConnEv, sizeof leConnEv, [](const uint8_t *, size_t n) { return n; });
  CHECK(fwd == sizeof leConnEv && shim.isLeHandle(0x0001));
  const uint8_t setRand[6] = {1, 2, 3, 4, 5, 0xc0};
  uint8_t randCopy[6];
  std::memcpy(randCopy, setRand, 6);
  shim.sanitizeStandardCmd(0x2005u, randCopy, 6u);
  CHECK(shim.hasRandomAddress);

  // Buffer 3 RX bytes in SE2 FIFO before suspend.
  b.rxFifo.push_back(0x04);
  b.rxFifo.push_back(0x0e);
  b.rxFifo.push_back(0x04);
  const size_t btEnBefore = b.btEnWrites.size();
  const unsigned resetsBefore = b.chip.resets;
  const unsigned railsPutsBefore = b.railsPuts;
  b.writeOrder.clear();

  CHECK(uartSuspend(gB, hw) == kBtOk);
  // Idempotent second suspend must do nothing and touch no unclocked SE2.
  CHECK(uartSuspend(gB, hw) == kBtOk);
  CHECK(b.unclocked == 0);
  CHECK(!gB.uart.clocked && !gB.uart.engineUp && gB.uart.added == 0);
  CHECK(b.g(kGccQup2Vote) == 0);
  CHECK(b.powered && gB.power.high && gB.power.railsHeld);
  CHECK(b.btEnWrites.size() == btEnBefore);
  CHECK(b.railsPuts == railsPutsBefore);
  CHECK(gB.up && gB.port.baud == 3200000);
  CHECK(gB.port.rawHave == 3 && gStream[0] == 0x04 && gStream[1] == 0x0e && gStream[2] == 0x04);
  for (unsigned i = kPinCts; i <= kPinRx; ++i)
    CHECK(pinAsDt(kPins[i], decodePin(b.tlmm[kPins[i].gpio * kTlmmStride], 0)));
  // Verify RFR was held not-ready before RX cancel.
  size_t rfrIdx = SIZE_MAX, rxCancelIdx = SIZE_MAX;
  for (size_t i = 0; i < b.writeOrder.size(); ++i) {
    if (b.writeOrder[i] == "RFR held not ready" && rfrIdx == SIZE_MAX) rfrIdx = i;
    if (b.writeOrder[i] == "secondary sequencer: cancel" && rxCancelIdx == SIZE_MAX) rxCancelIdx = i;
  }
  CHECK(rfrIdx < rxCancelIdx && rxCancelIdx != SIZE_MAX);

  // Simulate full CX collapse during sleep: wipe SE6 registers, reset RCG to 19.2 MHz, and disturb one pin.
  b.se.clear();
  b.gcc[kGccS6Rcg + kRcgCfg] = 1;
  b.gcc[kGccS6Rcg + kRcgM] = 0;
  b.gcc[kGccS6Rcg + kRcgN] = 0;
  b.tlmm[kPins[kPinTx].gpio * kTlmmStride] = pinConfig(-1, 0, kUartDriveMa, false);
  b.writeOrder.clear();

  CHECK(uartResume(gB, hw, o) == kBtOk);
  CHECK(b.unclocked == 0);
  CHECK(gB.uart.clocked && gB.uart.engineUp);
  CHECK(b.hostBaud() == 3200000);
  CHECK(!b.loopback());
  CHECK(b.sActive);
  CHECK(b.reg(kUartManualRfr) == 0);
  CHECK(b.btEnWrites.size() == btEnBefore);
  CHECK(b.chip.resets == resetsBefore);
  CHECK(b.powered && gB.power.high && gB.power.railsHeld);
  CHECK(gB.port.rawHave == 3);
  CHECK(shim.hasLeFeatures && shim.hasRandomAddress && shim.isLeHandle(0x0001));
  for (unsigned i = kPinCts; i <= kPinRx; ++i)
    CHECK(pinAsDt(kPins[i], decodePin(b.tlmm[kPins[i].gpio * kTlmmStride], 0)));
  // RFR must be released AFTER START_READ.
  size_t startRxIdx = SIZE_MAX, rfrClearIdx = SIZE_MAX;
  for (size_t i = 0; i < b.writeOrder.size(); ++i) {
    if (b.writeOrder[i] == "secondary sequencer: START_READ") startRxIdx = i;
    if (b.writeOrder[i] == "RFR by the engine") rfrClearIdx = i;
  }
  CHECK(startRxIdx < rfrClearIdx && rfrClearIdx != SIZE_MAX);

  // Send an HCI Read Local Version command at 3.2 Mbps right after wake; controller must reply cleanly.
  uint8_t cmd[4];
  const size_t cmdLen = cmdPlain(cmd, sizeof cmd, kOpReadLocalVersion);
  CHECK(cmdLen == 4 && portSend(gB.port, cmd, cmdLen, 500) == kBtOk);
  CHECK(b.chip.junk == 0);
  (void)portPoll(gB.port);
  CHECK(gB.port.rawHave > 3);
  // 3 pre-sleep bytes + [0x04, 0x0e, 0x0c, 0x01, 0x01, 0x10, 0x00, ...]
  CHECK(gStream[3] == kH4Event && gStream[4] == kEvCommandComplete && gStream[6] == 0x01 && gStream[7] == 0x01 && gStream[8] == 0x10);

  // Branch failure during uartResume must withdraw votes cleanly and report kBtBranch.
  CHECK(uartSuspend(gB, hw) == kBtOk);
  b.stuckBranch = true;
  CHECK(uartResume(gB, hw, o) == kBtBranch);
  CHECK(!gB.uart.clocked && gB.uart.added == 0 && b.g(kGccQup2Vote) == 0);
  b.stuckBranch = false;

  // safeOff after uartSuspend must power off cleanly with zero unclocked SE6 accesses.
  safeOff(gB, hw, o);
  CHECK(b.unclocked == 0 && !b.powered && !gB.up && !b.railsOn);

  // DFS-enabled resume at 3.2 Mbps, plus eGPIO bit 12 preserved across suspend/resume.
  SleepBoard dfsBoard;
  const uint32_t btCfgOff = kPins[kPinBtEn].gpio * kTlmmStride;
  dfsBoard.tlmm[btCfgOff] = 0x00000801u;
  dfsBoard.tlmm[btCfgOff + 4] = 0u;
  const uint32_t r = kGccS6Rcg;
  dfsBoard.gcc[r + kRcgDfsCmd] = 1;
  dfsBoard.gcc[r + kRcgDfsPerf + 0] = (6u << 8) | (2u << 12) | 1u;
  dfsBoard.gcc[r + kRcgDfsM + 0] = 384;
  dfsBoard.gcc[r + kRcgDfsN + 0] = ~(15625u - 384u) & 0xffffu;
  dfsBoard.gcc[r + kRcgDfsPerf + 3 * 4] = (6u << 8) | (2u << 12) | 1u;
  dfsBoard.gcc[r + kRcgDfsM + 3 * 4] = 64;
  dfsBoard.gcc[r + kRcgDfsN + 3 * 4] = ~(375u - 64u) & 0xffffu;
  Bringup db;
  const Hw dhw = hwFor(dfsBoard);
  CHECK(bringUp(db, dhw, o, fwFor(dfsBoard), gNvm, sizeof gNvm) == kBtOk);
  CHECK((dfsBoard.tlmm[btCfgOff] & (1u << 12)) != 0);
  CHECK(uartSuspend(db, dhw) == kBtOk);
  dfsBoard.se.clear();
  CHECK(uartResume(db, dhw, o) == kBtOk);
  CHECK(dfsBoard.hostBaud() == 3200000 && dfsBoard.unclocked == 0);
  CHECK(portSend(db.port, cmd, cmdLen, 500) == kBtOk && dfsBoard.chip.junk == 0);
  safeOff(db, dhw, o);
  CHECK((dfsBoard.tlmm[btCfgOff] & (1u << 12)) != 0 && !dfsBoard.powered);
  CHECK(powerOn(db, dhw, o) == kBtOk);
  CHECK((dfsBoard.tlmm[btCfgOff] & (1u << 12)) != 0 && dfsBoard.powered);
}

static void testSleepOffReleaseAndWakeRetry()
{
  // Opt-in sm8750-bt-sleep-off=1 forces SleepMode::kQuiesce even when the stack is fully up.
  CHECK(sleepMode(true, true, true, true, 3200000, false) == SleepMode::kParkUart);
  CHECK(sleepMode(true, true, true, true, 3200000, true) == SleepMode::kQuiesce);

  // Full sleep-off safeOff(release=true): pulls BT_EN low, withdraws QUP/UART clock votes, releases rails.
  SleepBoard b;
  const Hw hw = hwFor(b);
  Options o = level4Options();
  o.release = true;
  CHECK(bringUp(gB, hw, o, fwFor(b), gNvm, sizeof gNvm) == kBtOk);
  CHECK(gB.up && b.powered && b.railsOn && gB.uart.added != 0);
  const unsigned putsBefore = b.railsPuts;
  safeOff(gB, hw, o);
  CHECK(!gB.up && !b.powered && !b.railsOn);
  CHECK(!gB.uart.clocked && gB.uart.added == 0 && b.g(kGccQup2Vote) == 0);
  CHECK(b.railsPuts == putsBefore + 1);

  // Wake retry policy: transient failures retry with bounded exponential backoff; permanent/cancel do not.
  CHECK(kWakeRetryMax == 3u);
  CHECK(isTransientWakeError(kBtRails));
  CHECK(isTransientWakeError(kBtPmuLock));
  CHECK(isTransientWakeError(kBtVoteLock));
  CHECK(isTransientWakeError(kBtBranch));
  CHECK(isTransientWakeError(kBtRcg));
  CHECK(isTransientWakeError(kBtLoopback));
  CHECK(isTransientWakeError(kBtTx));
  CHECK(isTransientWakeError(kBtSetup));
  CHECK(isTransientWakeError(kBtBtEnWrite));
  CHECK(!isTransientWakeError(kBtOk));
  CHECK(!isTransientWakeError(kBtArgument));
  CHECK(!isTransientWakeError(kBtNoBtEn));
  CHECK(!isTransientWakeError(kBtBtEnOwner));
  CHECK(!isTransientWakeError(kBtProtocol));
  CHECK(!isTransientWakeError(kBtCancelled));
  CHECK(!isTransientWakeError(kBtStopped));
  CHECK(wakeRetryBackoffMs(1u) == 100u);
  CHECK(wakeRetryBackoffMs(2u) == 200u);
  CHECK(wakeRetryBackoffMs(3u) == 400u);
  CHECK(wakeRetryBackoffMs(4u) == 400u);

  // Simulated wake re-init after sleep-off succeeds cleanly.
  CHECK(bringUp(gB, hw, o, fwFor(b), gNvm, sizeof gNvm) == kBtOk);
  CHECK(gB.up && b.powered && b.railsOn && b.railsGets == 2);
  safeOff(gB, hw, o);
  CHECK(!b.powered && !b.railsOn);
}

static void testVoteLockTimeoutNoLocklessMutation()
{
  SleepBoard b;
  gB = {};
  Options o = level4Options();
  struct VoteCtx {
    SleepBoard *b;
    bool failLock;
    int unlocks;
  } vctx{&b, false, 0};
  Hw hw;
  hw.ctx = &vctx;
  hw.read = [](void *c, unsigned w, uint32_t off) { return static_cast<VoteCtx *>(c)->b->read(w, off); };
  hw.write = [](void *c, unsigned w, uint32_t off, uint32_t val, const char *what) {
    static_cast<VoteCtx *>(c)->b->write(w, off, val, what);
  };
  hw.udelay = [](void *c, unsigned us) {
    SleepBoard *sb = static_cast<VoteCtx *>(c)->b;
    sb->us += us;
    sb->tick();
  };
  hw.msleep = [](void *c, unsigned ms) {
    SleepBoard *sb = static_cast<VoteCtx *>(c)->b;
    sb->us += uint64_t(ms) * 1000;
    sb->tick();
  };
  hw.nowUs = [](void *c) { return static_cast<VoteCtx *>(c)->b->us; };
  hw.voteLock = [](void *c, int take) -> int {
    auto *vc = static_cast<VoteCtx *>(c);
    if (!take) { ++vc->unlocks; return 0; }
    return vc->failLock ? -16 : 0;
  };
  hw.pmuLock = [](void *, int) { return 0; };
  hw.railsGet = [](void *c) {
    SleepBoard *sb = static_cast<VoteCtx *>(c)->b;
    ++sb->railsGets;
    sb->railsOn = true;
    sb->tick();
    return 0;
  };
  hw.railsPut = [](void *c, bool release) {
    SleepBoard *sb = static_cast<VoteCtx *>(c)->b;
    ++sb->railsPuts;
    if (release) sb->railsOn = false;
    sb->tick();
    return 0u;
  };

  // 1. uartUp() refuses to write GCC 0x52010 when voteLock times out.
  b.gcc[kGccQup2Vote] = 0u;
  vctx.failLock = true;
  vctx.unlocks = 0;
  CHECK(powerOn(gB, hw, o) == kBtOk);
  CHECK(uartUp(gB, hw, o) == kBtVoteLock);
  CHECK(b.g(kGccQup2Vote) == 0u && gB.uart.added == 0u && vctx.unlocks == 0);

  // 2. Normal bringup acquires lock and adds votes; uartSuspend/withdrawClockVotes refuses lockless clear.
  vctx.failLock = false;
  CHECK(bringUp(gB, hw, o, fwFor(b), gNvm, sizeof gNvm) == kBtOk);
  const uint32_t votesWhenUp = b.g(kGccQup2Vote);
  const uint32_t addedWhenUp = gB.uart.added;
  CHECK(votesWhenUp != 0u && addedWhenUp != 0u);
  vctx.failLock = true;
  vctx.unlocks = 0;
  CHECK(uartSuspend(gB, hw) == kBtOk);
  CHECK(b.g(kGccQup2Vote) == votesWhenUp && gB.uart.added == addedWhenUp && vctx.unlocks == 0);

  // 3. uartResume() with votes missing refuses lockless mutation and returns kBtVoteLock.
  b.gcc[kGccQup2Vote] = 0u;
  gB.uart.added = 0u;
  gB.uart.clocked = false;
  CHECK(uartResume(gB, hw, o) == kBtVoteLock);
  CHECK(b.g(kGccQup2Vote) == 0u && gB.uart.added == 0u && vctx.unlocks == 0);

  // 4. safeOff() refuses lockless withdrawal when voteLock times out.
  b.gcc[kGccQup2Vote] = votesWhenUp;
  gB.uart.added = addedWhenUp;
  safeOff(gB, hw, o);
  CHECK(b.g(kGccQup2Vote) == votesWhenUp && gB.uart.added == addedWhenUp && vctx.unlocks == 0);

  // 5. Once voteLock succeeds, safeOff() withdraws cleanly and releases lock.
  vctx.failLock = false;
  safeOff(gB, hw, o);
  CHECK(b.g(kGccQup2Vote) == 0u && gB.uart.added == 0u && vctx.unlocks == 1);
}

static void testFrameBegunBeforeSleepIsSentWhole()
{
  SleepBoard b;
  Hw hw = hwFor(b);
  gB = Bringup{};
  CHECK(bringUp(gB, hw, level4Options(), fwFor(b), gNvm, sizeof gNvm) == kBtOk);
  static unsigned polls;
  polls = 0;
  hw.cancelled = [](void *) { return polls++ != 0; };   // sleep arrives after the first FIFO check
  const uint8_t frame[4 + 250] = {0x01, 0x00, 0xfc, 250};
  const uint64_t before = gB.port.txBytes;
  CHECK(portSend(gB.port, frame, sizeof frame, 1000) == kBtOk && gB.port.txBytes == before + sizeof frame);
  // When sleep is already pending before the frame begins, nothing is sent.
  CHECK(portSend(gB.port, frame, sizeof frame, 1000) == kBtCancelled && gB.port.txBytes == before + sizeof frame);
}

int main()
{
  testTtyBlockingWriteAndSelect();
  testSleepModeSelection();
  testFrameBegunBeforeSleepIsSentWhole();
  testUartSuspendResumePreservesControllerAndState();
  testSleepOffReleaseAndWakeRetry();
  testVoteLockTimeoutNoLocklessMutation();
  if (failures) {
    std::printf("sleep_resume_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("sleep_resume_host: all tests passed\n");
  return 0;
}
