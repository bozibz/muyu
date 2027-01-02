// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "ErhaiBtHciShim.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <new>
#include <vector>

namespace {

using sm8750bt::ErhaiBtHciShim;

struct Fifo {
  std::vector<uint8_t> bytes;
  size_t pos = 0;

  void push(const uint8_t *p, size_t n) { bytes.insert(bytes.end(), p, p + n); }
  void push(std::initializer_list<uint8_t> il) { bytes.insert(bytes.end(), il.begin(), il.end()); }
  bool empty() const { return pos >= bytes.size(); }

  uint32_t take(uint8_t *out, uint32_t max)
  {
    const size_t avail = bytes.size() - pos;
    const size_t n = avail < max ? avail : max;
    if (n) {
      std::memcpy(out, bytes.data() + pos, n);
      pos += n;
    }
    return uint32_t(n);
  }
};

static void drainAllTx(ErhaiBtHciShim &shim, Fifo &txIn, std::vector<std::vector<uint8_t>> &forwarded,
                       std::vector<uint8_t> &shimRx)
{
  for (;;) {
    const int action = shim.pullFrame([&](uint8_t *dst, uint32_t max) { return txIn.take(dst, max); });
    if (action == 0) break;
    if (action == 2) {
      shim.drainRx([&](const uint8_t *p, size_t n) {
        shimRx.insert(shimRx.end(), p, p + n);
        return n;
      });
      continue;
    }
    assert(action == 1);
    forwarded.emplace_back(shim.txBuf, shim.txBuf + shim.txHave);
    shim.consumeForwarded();
  }
}

static void testVscAndRxFramerAcrossSessions()
{
  ErhaiBtHciShim shim;
  shim.resetController();

  Fifo txIn;
  txIn.push({0x01, 0x03, 0x0c, 0x00});              // HCI_Reset -> forwarded
  txIn.push({0x01, 0x79, 0xfc, 0x00});              // Broadcom verbose config -> 0xb8 (BCM4388C2)
  txIn.push({0x01, 0x5a, 0x0c, 0x00});              // Read_Default_Erroneous_Data_Reporting -> 0x00 (disabled)
  txIn.push({0x01, 0x5b, 0x0c, 0x01, 0x01});        // Write_Default_Erroneous_Data_Reporting -> 0x00
  txIn.push({0x01, 0x5a, 0xfc, 0x00});              // Broadcom extended config -> 0xb8 (BCM4388C2)
  txIn.push({0x01, 0x01, 0xfc, 0x06, 1, 2, 3, 4, 5, 6});  // Broadcom Write_BD_ADDR -> 0x00
  txIn.push({0x01, 0xd0, 0xfd, 0x02, 0x01, 0x17});        // SRS ReadVerboseConfigVersionInfo -> 0x79b8 rev 1
  txIn.push({0x01, 0xd0, 0xfd, 0x04, 0x02, 0x99, 0xaa, 0xbb});  // Other SRS 0xfdd0 -> 0x01 echoing [sub1, sub2]
  txIn.push({0x01, 0xd0, 0xfd, 0x01, 0x05});              // Short SRS 0xfdd0 (<2 B) -> 0x01 padded
  txIn.push({0x01, 0x2e, 0xfc, 0x00});              // Broadcom Download_Minidriver -> 0x01 Unknown Command + [0, 0]
  txIn.push({0x01, 0x01, 0x10, 0x00});              // Read_Local_Version_Information -> forwarded

  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;
  drainAllTx(shim, txIn, toCtrl, toHost);

  assert(toCtrl.size() == 2);
  assert((toCtrl[0] == std::vector<uint8_t>{0x01, 0x03, 0x0c, 0x00}));
  assert((toCtrl[1] == std::vector<uint8_t>{0x01, 0x01, 0x10, 0x00}));
  assert(shim.vscCount == 9);

  const std::vector<uint8_t> expectedVsc = {
      0x04, 0x0e, 0x0a, 0x01, 0x79, 0xfc, 0x00, 0xb8, 0x01, 0x00, 0x01, 0x01, 0x00,
      0x04, 0x0e, 0x05, 0x01, 0x5a, 0x0c, 0x00, 0x00,
      0x04, 0x0e, 0x04, 0x01, 0x5b, 0x0c, 0x00,
      0x04, 0x0e, 0x0c, 0x01, 0x5a, 0xfc, 0x00, 0xb8, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x04, 0x0e, 0x04, 0x01, 0x01, 0xfc, 0x00,
      0x04, 0x0e, 0x09, 0x01, 0xd0, 0xfd, 0x00, 0x01, 0x17, 0xb8, 0x79, 0x01,
      0x04, 0x0e, 0x06, 0x01, 0xd0, 0xfd, 0x01, 0x02, 0x99,
      0x04, 0x0e, 0x06, 0x01, 0xd0, 0xfd, 0x01, 0x05, 0x00,
      0x04, 0x0e, 0x06, 0x01, 0x2e, 0xfc, 0x01, 0x00, 0x00,
  };
  assert(toHost == expectedVsc);

  // Read_Local_Version_Information (0x1001) passes the controller's real 0x7fab LMP_Subversion unchanged.
  const uint8_t wcnVersionReply[15] = {
      0x04, 0x0e, 0x0c, 0x01, 0x01, 0x10, 0x00,
      0x0e, 0x00, 0x00, 0x0e, 0x1d, 0x00, 0xab, 0x7f,
  };
  std::vector<uint8_t> verOut;
  shim.forwardRealRx(wcnVersionReply, sizeof(wcnVersionReply), [&](const uint8_t *p, size_t n) {
    verOut.insert(verOut.end(), p, p + n);
    return n;
  });
  assert(verOut.size() == sizeof(wcnVersionReply));
  assert(std::memcmp(verOut.data(), wcnVersionReply, sizeof(wcnVersionReply)) == 0);

  // Read_Local_Supported_Commands (0x1002) split across resetSession() (BlueTool close -> bluetoothd open),
  // followed by an ACL packet embedding a look-alike 0x1002 Command Complete that must stay untouched.
  std::vector<uint8_t> rxStream(71, 0x00);
  rxStream[0] = 0x04;
  rxStream[1] = 0x0e;
  rxStream[2] = 0x44;
  rxStream[3] = 0x01;
  rxStream[4] = 0x02;
  rxStream[5] = 0x10;
  rxStream[6] = 0x00;
  rxStream[25] = 0x83;
  std::vector<uint8_t> fakeAcl(5 + 71, 0x00);
  fakeAcl[0] = 0x02;
  fakeAcl[1] = 0x40;
  fakeAcl[2] = 0x20;
  fakeAcl[3] = 71;
  std::memcpy(fakeAcl.data() + 5, rxStream.data(), 71);
  rxStream.insert(rxStream.end(), fakeAcl.begin(), fakeAcl.end());

  std::vector<uint8_t> out;
  shim.forwardRealRx(rxStream.data(), 5, [&](const uint8_t *p, size_t n) {
    out.insert(out.end(), p, p + n);
    return n;
  });
  shim.resetSession();  // Consume the remainder without exposing its suffix to the new client.
  out.clear();
  for (size_t i = 5; i < rxStream.size(); ++i) {
    shim.forwardRealRx(rxStream.data() + i, 1, [&](const uint8_t *p, size_t n) {
      out.insert(out.end(), p, p + n);
      return n;
    });
  }
  assert(out == fakeAcl);
  out.clear();
  assert(shim.forwardRealRx(rxStream.data(), 71, [&](const uint8_t *p, size_t n) {
    out.insert(out.end(), p, p + n);
    return n;
  }) == 71);
  assert(out[25] == 0x8fu);
}

static void testLeOwnAddressSanitization()
{
  ErhaiBtHciShim shim;
  shim.resetController();

  Fifo txIn;
  std::vector<uint8_t> adv2006 = {0x01, 0x06, 0x20, 0x0f};
  adv2006.resize(4 + 15, 0x00);
  adv2006[4 + 5] = 0x01;

  std::vector<uint8_t> conn200d = {0x01, 0x0d, 0x20, 0x19};
  conn200d.resize(4 + 25, 0x00);
  conn200d[4 + 12] = 0x03;

  std::vector<uint8_t> extConn2043 = {0x01, 0x43, 0x20, 0x0a};
  extConn2043.resize(4 + 10, 0x00);
  extConn2043[4 + 1] = 0x01;

  // Without a prior 0x2005, random-address LE scan/adv/conn commands auto-inject 0x2005 and hold
  // the original command in deferredTxCmd. If the controller rejects 0x2005, sanitizeStandardCmd falls
  // back to Public (oat 1->0, 3->2). Verify fallback across all 5 opcodes + 0x200c clamp.
  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;
  const uint8_t cc2005Err[7] = {0x04, 0x0e, 0x04, 0x01, 0x05, 0x20, 0x0c};
  auto feedAndFail2005 = [&](const std::vector<uint8_t> &cmd) {
    txIn.push(cmd.data(), cmd.size());
    std::vector<std::vector<uint8_t>> stepCtrl;
    drainAllTx(shim, txIn, stepCtrl, toHost);
    assert(stepCtrl.size() == 1u && stepCtrl[0].size() == 10u);
    assert(stepCtrl[0][0] == 0x01u && stepCtrl[0][1] == 0x05u && stepCtrl[0][2] == 0x20u && stepCtrl[0][3] == 0x06u);
    assert(shim.suppressNext2005Cc && !shim.hasRandomAddress);
    assert(shim.forwardRealRx(cc2005Err, sizeof(cc2005Err), [&](const uint8_t *p, size_t n) {
      toHost.insert(toHost.end(), p, p + n);
      return n;
    }) == sizeof(cc2005Err));
    assert(toHost.empty() && !shim.suppressNext2005Cc && !shim.hasRandomAddress && shim.deferredTxReady);
    stepCtrl.clear();
    drainAllTx(shim, txIn, stepCtrl, toHost);
    assert(stepCtrl.size() == 1u);
    toCtrl.push_back(stepCtrl[0]);
  };
  feedAndFail2005({0x01, 0x0b, 0x20, 0x07, 0x01, 0x10, 0x00, 0x10, 0x00, 0x01, 0x00});
  {
    Fifo clampIn;
    clampIn.push({0x01, 0x0c, 0x20, 0x02, 0x02, 0x03});
    drainAllTx(shim, clampIn, toCtrl, toHost);
  }
  feedAndFail2005({0x01, 0x41, 0x20, 0x03, 0x03, 0x00, 0x01});
  feedAndFail2005(adv2006);
  feedAndFail2005(conn200d);
  feedAndFail2005(extConn2043);
  assert(toHost.empty());
  assert(toCtrl.size() == 6);
  assert(toCtrl[0][4 + 5] == 0x00);
  assert(toCtrl[1][4 + 0] == 0x01 && toCtrl[1][4 + 1] == 0x01);
  assert(toCtrl[2][4 + 0] == 0x02);
  assert(toCtrl[3][4 + 5] == 0x00);
  assert(toCtrl[4][4 + 12] == 0x02);
  assert(toCtrl[5][4 + 1] == 0x00);
  assert(shim.randAddrInjected == 5u && shim.randAddrInjectFallback == 5u);
  toCtrl.clear();

  // Pre-set 0x2035 before set creation is cached locally with synthetic CC, then replayed after 0x2036 succeeds.
  txIn.push({0x01, 0x35, 0x20, 0x07, 0x02, 0xc1, 0x11, 0x22, 0x33, 0x44, 0xc5});
  std::vector<uint8_t> extAdvSet2 = {0x01, 0x36, 0x20, 0x19};
  extAdvSet2.resize(4 + 25, 0x00);
  extAdvSet2[4 + 0] = 0x02;
  extAdvSet2[4 + 10] = 0x01;  // own_addr_type = random
  extAdvSet2[4 + 19] = 0x03;  // tx_power = +3 dBm (odd bit 0 must stay untouched!)
  txIn.push(extAdvSet2.data(), extAdvSet2.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert((toHost == std::vector<uint8_t>{0x04, 0x0e, 0x04, 0x01, 0x35, 0x20, 0x00}));
  assert(toCtrl.size() == 1);
  assert(toCtrl[0][4 + 10] == 0x01 && toCtrl[0][4 + 19] == 0x03);
  toHost.clear();
  toCtrl.clear();

  // Complete 0x2036 and replayed 0x2035.
  const uint8_t cc2036Ok[8] = {0x04, 0x0e, 0x05, 0x01, 0x36, 0x20, 0x00, 0x05};
  const uint8_t cc2035Ok[7] = {0x04, 0x0e, 0x04, 0x02, 0x35, 0x20, 0x00};
  assert(shim.forwardRealRx(cc2036Ok, sizeof(cc2036Ok), [](const uint8_t *, size_t n) { return n; }) == 8u);
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1);
  assert((toCtrl[0] == std::vector<uint8_t>{0x01, 0x35, 0x20, 0x07, 0x02, 0xc1, 0x11, 0x22, 0x33, 0x44, 0xc5}));
  toCtrl.clear();
  assert(shim.forwardRealRx(cc2035Ok, sizeof(cc2035Ok), [&](const uint8_t *p, size_t n) {
    toHost.insert(toHost.end(), p, p + n);
    return n;
  }) == 7u);
  assert((toHost == std::vector<uint8_t>{0x04, 0x0e, 0x05, 0x02, 0x36, 0x20, 0x00, 0x05}));
  toHost.clear();

  std::vector<uint8_t> extAdvSet1 = extAdvSet2;
  extAdvSet1[4 + 0] = 0x01;   // set 1 has no random address yet
  txIn.push(extAdvSet1.data(), extAdvSet1.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1);
  assert(toCtrl[0][4 + 10] == 0x00 && toCtrl[0][4 + 19] == 0x03);
  toCtrl.clear();
  assert(shim.forwardRealRx(cc2036Ok, sizeof(cc2036Ok), [&](const uint8_t *p, size_t n) {
    toHost.insert(toHost.end(), p, p + n);
    return n;
  }) == 8u);
  assert(toHost.size() == 8u);
  toHost.clear();

  // Remove set 2 (0x203c) and confirm Command Complete status=0x00: set 2 now strips
  // params[10] 1 -> 0 while keeping params[19] == 0x03.
  txIn.push({0x01, 0x3c, 0x20, 0x01, 0x02});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1);
  toCtrl.clear();
  const uint8_t cc203cOk[7] = {0x04, 0x0e, 0x04, 0x01, 0x3c, 0x20, 0x00};
  assert(shim.forwardRealRx(cc203cOk, sizeof(cc203cOk), [](const uint8_t *, size_t n) { return n; }) == 7u);
  txIn.push(extAdvSet2.data(), extAdvSet2.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1);
  assert(toCtrl[0][4 + 10] == 0x00 && toCtrl[0][4 + 19] == 0x03);
  toCtrl.clear();
  assert(shim.forwardRealRx(cc2036Ok, sizeof(cc2036Ok), [](const uint8_t *, size_t n) { return n; }) == 8u);

  // Global random address (0x2005) enables random oat; HCI_Reset (0x0c03) clears it so the next
  // random-oat command triggers 0x2005 auto-injection instead of silently downgrading.
  txIn.push({0x01, 0x05, 0x20, 0x06, 0xd0, 0x01, 0x02, 0x03, 0x04, 0xd5});
  txIn.push({0x01, 0x0b, 0x20, 0x07, 0x01, 0x10, 0x00, 0x10, 0x00, 0x01, 0x00});
  txIn.push({0x01, 0x03, 0x0c, 0x00});
  txIn.push({0x01, 0x0b, 0x20, 0x07, 0x01, 0x10, 0x00, 0x10, 0x00, 0x01, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toHost.empty());
  assert(toCtrl.size() == 4);
  assert(toCtrl[1][4 + 5] == 0x01);
  // After HCI_Reset cleared hasRandomAddress, 0x200b triggered auto-injected 0x2005!
  assert(toCtrl[3].size() == 10u && toCtrl[3][1] == 0x05u && toCtrl[3][2] == 0x20u);
  assert(shim.suppressNext2005Cc);
  const uint8_t cc2005Ok[7] = {0x04, 0x0e, 0x04, 0x01, 0x05, 0x20, 0x00};
  assert(shim.forwardRealRx(cc2005Ok, sizeof(cc2005Ok), [&](const uint8_t *p, size_t n) {
    toHost.insert(toHost.end(), p, p + n);
    return n;
  }) == sizeof(cc2005Ok));
  assert(toHost.empty() && shim.hasRandomAddress && shim.deferredTxReady);
  toCtrl.clear();
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][1] == 0x0bu && toCtrl[0][2] == 0x20u && toCtrl[0][4 + 5] == 0x01u);
}

static void testOversizedUnknownDropAndA2dpReassembly()
{
  ErhaiBtHciShim shim;
  shim.resetController();

  // 1. Unknown H4 indicator bytes (0x00, 0x04, 0xff) must be dropped, never forwarded.
  Fifo txIn;
  txIn.push({0x00, 0x04, 0xff, 0x01, 0x03, 0x0c, 0x00});
  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1);
  assert((toCtrl[0] == std::vector<uint8_t>{0x01, 0x03, 0x0c, 0x00}));
  assert(toHost.empty());

  // 2. Oversized 4000-byte ISO packet (0x05) embedding fake HCI_Reset and fake 0xfc79 commands in its payload,
  // followed by an oversized 3000-byte ACL packet (0x02), followed by a real 1029-byte A2DP ACL packet.
  std::vector<uint8_t> bigIso(5 + 4000, 0xaa);
  bigIso[0] = 0x05;
  bigIso[1] = 0x10;
  bigIso[2] = 0x00;
  bigIso[3] = 0xa0;
  bigIso[4] = 0x0f;  // 4000 bytes LE
  const uint8_t embeddedCmds[] = {0x01, 0x03, 0x0c, 0x00, 0x01, 0x79, 0xfc, 0x00};
  std::memcpy(bigIso.data() + 17, embeddedCmds, sizeof(embeddedCmds));

  std::vector<uint8_t> bigAcl(5 + 3000, 0x55);
  bigAcl[0] = 0x02;
  bigAcl[1] = 0x0b;
  bigAcl[2] = 0x20;
  bigAcl[3] = 0xb8;
  bigAcl[4] = 0x0b;  // 3000 bytes LE
  std::memcpy(bigAcl.data() + 9, embeddedCmds, sizeof(embeddedCmds));

  std::vector<uint8_t> a2dp(5 + 1024);
  a2dp[0] = 0x02;
  a2dp[1] = 0x0b;
  a2dp[2] = 0x20;
  a2dp[3] = 0x00;
  a2dp[4] = 0x04;  // 1024 bytes LE
  for (size_t i = 0; i < 1024; ++i) a2dp[5 + i] = uint8_t((i * 37u + 11u) & 0xffu);

  std::vector<uint8_t> stream;
  stream.insert(stream.end(), bigIso.begin(), bigIso.end());
  stream.insert(stream.end(), bigAcl.begin(), bigAcl.end());
  stream.insert(stream.end(), a2dp.begin(), a2dp.end());

  toCtrl.clear();
  for (size_t off = 0; off < stream.size();) {
    const size_t step = (stream.size() - off) < 23 ? (stream.size() - off) : 23;
    txIn.push(stream.data() + off, step);
    off += step;
    drainAllTx(shim, txIn, toCtrl, toHost);
  }
  assert(toHost.empty());
  assert(shim.vscCount == 0);
  assert(toCtrl.size() == 1);
  assert(toCtrl[0] == a2dp);

  // 3. Partial write before client close is discarded cleanly by resetSession().
  txIn.push({0x01, 0x03});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(shim.txPending());
  shim.resetSession();
  assert(!shim.txPending());
  txIn.push({0x01, 0x03, 0x0c, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 2);
  assert((toCtrl[1] == std::vector<uint8_t>{0x01, 0x03, 0x0c, 0x00}));
}

static void testHfpScoVscRoutingAndFraming()
{
  ErhaiBtHciShim shim;
  shim.resetController();

  // 1. Unimplemented Apple/Broadcom VSCs captured on device must stay Unknown HCI Command (0x01),
  // never blindly ACKed as 0x00 (PatchRAM 0xfc2e/0xfc4c/0xfc4e, HW filters 0xfce9/0xfd47, etc.).
  struct LiveVsc { uint16_t op; uint8_t plen; };
  const LiveVsc liveUnknowns[] = {
      {0xfc2eu, 0}, {0xfc4cu, 36}, {0xfc4eu, 4}, {0xff5eu, 4},
      {0xfd3cu, 8}, {0xfce9u, 14}, {0xfce2u, 8}, {0xfd47u, 3},
  };
  Fifo txIn;
  for (const auto &v : liveUnknowns) {
    std::vector<uint8_t> cmd(4 + v.plen, 0x11);
    cmd[0] = 0x01;
    cmd[1] = uint8_t(v.op & 0xffu);
    cmd[2] = uint8_t(v.op >> 8);
    cmd[3] = v.plen;
    txIn.push(cmd.data(), cmd.size());
  }
  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.empty());
  assert(toHost.size() == 8u * 9u);
  for (size_t i = 0; i < 8u; ++i) {
    const uint8_t *ev = toHost.data() + i * 9u;
    assert(ev[0] == 0x04 && ev[1] == 0x0e && ev[2] == 0x06 && ev[3] == 0x01);
    assert(ev[4] == uint8_t(liveUnknowns[i].op & 0xffu) && ev[5] == uint8_t(liveUnknowns[i].op >> 8));
    assert(ev[6] == 0x01u);  // Unknown HCI Command
    assert(ev[7] == (liveUnknowns[i].plen ? 0x11u : 0u) && ev[8] == ev[7]);
  }

  // 2. Documented Broadcom SCO/WBS VSCs (0xfc1c/0xfc1e/0xfc7e): valid lengths return 0x00, bad lengths return 0x12.
  toHost.clear();
  txIn.push({0x01, 0x1c, 0xfc, 0x05, 0x01, 0x02, 0x00, 0x00, 0x00});  // valid Write_SCO_PCM_INT_Param
  txIn.push({0x01, 0x1c, 0xfc, 0x03, 0x01, 0x02, 0x00});              // bad len -> 0x12
  txIn.push({0x01, 0x1e, 0xfc, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00});  // valid Write_PCM_Data_Format
  txIn.push({0x01, 0x1e, 0xfc, 0x04, 0x00, 0x00, 0x00, 0x00});        // bad len -> 0x12
  txIn.push({0x01, 0x7e, 0xfc, 0x03, 0x01, 0x02, 0x00});              // valid Enable_WBS (mSBC on)
  txIn.push({0x01, 0x7e, 0xfc, 0x00});                                // bad len -> 0x12
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.empty() && toHost.size() == 6u * 7u);
  const uint8_t expSt[6] = {0x00, 0x12, 0x00, 0x12, 0x00, 0x12};
  for (size_t i = 0; i < 6u; ++i) assert(toHost[i * 7u + 6u] == expSt[i]);

  // 3. Enhanced_Setup_Synchronous_Connection (0x043d, 59 B) and Enhanced_Accept (0x043e, 63 B):
  // rewrite Broadcom PCM data path (0x01) -> 0x00 (HCI) and zero PCM/transport-unit bytes while preserving mSBC coding.
  std::vector<uint8_t> setup(4 + 59, 0x00);
  setup[0] = 0x01; setup[1] = 0x3d; setup[2] = 0x04; setup[3] = 59;
  setup[4 + 10] = 0x03;  // tx_coding_format.id = Transparent (mSBC)
  setup[4 + 15] = 0x03;  // rx_coding_format.id = Transparent (mSBC)
  setup[4 + 32] = 0x03;  // in_coding_format.id = Transparent
  setup[4 + 37] = 0x03;  // out_coding_format.id = Transparent
  setup[4 + 46] = 0x02; setup[4 + 47] = 0x02;  // PCM data format
  setup[4 + 48] = 0x03; setup[4 + 49] = 0x03;  // PCM MSB pos
  setup[4 + 50] = 0x01; setup[4 + 51] = 0x01;  // in/out_data_path = PCM -> must become 0x00
  setup[4 + 52] = 0x10; setup[4 + 53] = 0x10;  // transport unit size -> must become 0x00
  setup[4 + 54] = 0x0d; setup[4 + 58] = 0x02;  // max_latency=13 ms, retrans_effort=2 (preserved)

  std::vector<uint8_t> accept(4 + 63, 0x00);
  accept[0] = 0x01; accept[1] = 0x3e; accept[2] = 0x04; accept[3] = 63;
  accept[4 + 14] = 0x02;  // CVSD
  accept[4 + 54] = 0x02; accept[4 + 55] = 0xff;  // in=vendor(->0x00), out=0xff Audio Test (preserved)
  accept[4 + 56] = 0x08; accept[4 + 57] = 0x08;

  txIn.push(setup.data(), setup.size());
  txIn.push(accept.data(), accept.size());

  // Linear PCM (0x04) over HCI must preserve Input/Output_PCM_Data_Format and MSB position.
  std::vector<uint8_t> setupPcm(4 + 59, 0x00);
  setupPcm[0] = 0x01; setupPcm[1] = 0x3d; setupPcm[2] = 0x04; setupPcm[3] = 59;
  setupPcm[4 + 10] = 0x02; setupPcm[4 + 15] = 0x02;  // air = CVSD
  setupPcm[4 + 32] = 0x04; setupPcm[4 + 37] = 0x04;  // host = Linear PCM
  setupPcm[4 + 46] = 0x02; setupPcm[4 + 47] = 0x02;  // 2's complement (must stay 0x02)
  setupPcm[4 + 48] = 0x01; setupPcm[4 + 49] = 0x01;  // MSB position (must stay 0x01)
  setupPcm[4 + 50] = 0x01; setupPcm[4 + 51] = 0x01;  // PCM -> 0x00 (HCI)
  setupPcm[4 + 52] = 0x10; setupPcm[4 + 53] = 0x10;  // transport unit -> 0x00
  txIn.push(setupPcm.data(), setupPcm.size());

  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 3);
  assert(toCtrl[0][4 + 10] == 0x03 && toCtrl[0][4 + 15] == 0x03 && toCtrl[0][4 + 32] == 0x03 && toCtrl[0][4 + 37] == 0x03);
  assert(toCtrl[0][4 + 46] == 0x00 && toCtrl[0][4 + 47] == 0x00 && toCtrl[0][4 + 48] == 0x00 && toCtrl[0][4 + 49] == 0x00);
  assert(toCtrl[0][4 + 50] == 0x00 && toCtrl[0][4 + 51] == 0x00 && toCtrl[0][4 + 52] == 0x00 && toCtrl[0][4 + 53] == 0x00);
  assert(toCtrl[0][4 + 54] == 0x0d && toCtrl[0][4 + 58] == 0x02);
  assert(toCtrl[1][4 + 14] == 0x02 && toCtrl[1][4 + 54] == 0x00 && toCtrl[1][4 + 56] == 0x00);
  assert(toCtrl[1][4 + 55] == 0xff && toCtrl[1][4 + 57] == 0x08);
  assert(toCtrl[2][4 + 50] == 0x00 && toCtrl[2][4 + 51] == 0x00);
  assert(toCtrl[2][4 + 52] == 0x00 && toCtrl[2][4 + 53] == 0x00);
  assert(toCtrl[2][4 + 46] == 0x02 && toCtrl[2][4 + 47] == 0x02);
  assert(toCtrl[2][4 + 48] == 0x01 && toCtrl[2][4 + 49] == 0x01);

  // 4. Read_Buffer_Size (0x1005) RX learns SCO MTU (60 B); H4 0x03 TX drops empty/oversized frames cleanly,
  // forwards valid 60 B eSCO frames intact, and RX 0x03 passes through RxFramer without corruption.
  const uint8_t bufSizeEv[14] = {
      0x04, 0x0e, 0x0b, 0x01, 0x05, 0x10, 0x00,
      0xfd, 0x03,  // ACL len = 1021
      60u,         // SCO MTU = 60 bytes
      0x08, 0x00,  // ACL pkts = 8
      0x08, 0x00,  // SCO pkts = 8
  };
  std::vector<uint8_t> rxOut;
  shim.forwardRealRx(bufSizeEv, sizeof(bufSizeEv), [&](const uint8_t *p, size_t n) {
    rxOut.insert(rxOut.end(), p, p + n);
    return n;
  });
  assert(shim.scoMtu == 60u && rxOut.size() == sizeof(bufSizeEv));

  std::vector<uint8_t> scoEmpty = {0x03, 0x01, 0x00, 0x00};
  std::vector<uint8_t> scoTooBig(4 + 61, 0xee);
  scoTooBig[0] = 0x03; scoTooBig[1] = 0x01; scoTooBig[2] = 0x00; scoTooBig[3] = 61;
  std::vector<uint8_t> scoValid(4 + 60, 0x5a);
  scoValid[0] = 0x03; scoValid[1] = 0x01; scoValid[2] = 0x00; scoValid[3] = 60;
  toCtrl.clear();
  toHost.clear();
  txIn.push(scoEmpty.data(), scoEmpty.size());
  txIn.push(scoTooBig.data(), scoTooBig.size());
  txIn.push(scoValid.data(), scoValid.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0] == scoValid && shim.scoTxDropped == 2u);
  // Each dropped SCO TX frame must return 1 credit via Number_Of_Completed_Packets (0x13) for handle 0x0001.
  assert(shim.scoCreditsReturned == 2u);
  const std::vector<uint8_t> expectedNocp2 = {
      0x04, 0x13, 0x05, 0x01, 0x01, 0x00, 0x01, 0x00,
      0x04, 0x13, 0x05, 0x01, 0x01, 0x00, 0x01, 0x00,
  };
  assert(toHost == expectedNocp2);
  // When rxBuf cannot hold the synthetic 0x13 event, pullFrame() defers the drop instead of leaking credit.
  std::vector<uint8_t> filler(ErhaiBtHciShim::kRxBufBytes - 4u, 0x00);
  assert(shim.enqueueRx(filler.data(), filler.size()));
  txIn.push(scoEmpty.data(), scoEmpty.size());
  assert(shim.pullFrame([&](uint8_t *dst, uint32_t max) { return txIn.take(dst, max); }) == 0);
  assert(shim.scoTxDropped == 2u && shim.scoCreditsReturned == 2u && shim.txPending());
  // Once rxBuf drains, pullFrame() completes the drop and emits the credit event.
  shim.drainRx([](const uint8_t *, size_t n) { return n; });
  assert(shim.pullFrame([&](uint8_t *dst, uint32_t max) { return txIn.take(dst, max); }) == 2);
  assert(shim.scoTxDropped == 3u && shim.scoCreditsReturned == 3u);
  std::vector<uint8_t> nocpDeferred;
  shim.drainRx([&](const uint8_t *p, size_t n) { nocpDeferred.insert(nocpDeferred.end(), p, p + n); return n; });
  assert((nocpDeferred == std::vector<uint8_t>{0x04, 0x13, 0x05, 0x01, 0x01, 0x00, 0x01, 0x00}));

  // RX H4 SCO 0x03 frame passes cleanly byte-by-byte through RxFramer.
  rxOut.clear();
  for (uint8_t b : scoValid) {
    shim.forwardRealRx(&b, 1, [&](const uint8_t *p, size_t n) { rxOut.push_back(*p); return n; });
  }
  assert(rxOut == scoValid);

  // Only a successful HCI_Reset completion clears the learned SCO MTU.
  txIn.push({0x01, 0x03, 0x0c, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(shim.scoMtu == 60u);
  const uint8_t resetDone[] = {0x04,0x0e,0x04,1,0x03,0x0c,0x00};
  shim.forwardRealRx(resetDone, sizeof(resetDone), [](const uint8_t *, size_t n) { return n; });
  assert(shim.scoMtu == 0u);

  // The controller advertises Enhanced Setup and Enhanced Accept separately.
  auto advertiseVoice = [&]() {
    uint8_t caps[71] = {4, 0x0e, 68, 1, 2, 0x10, 0};
    caps[7 + 29] = 0x18;
    assert(shim.forwardRealRx(caps, sizeof(caps), [](const uint8_t *, size_t n) { return n; }) == sizeof(caps));
  };
  auto connectAcl2 = [&]() {
    const uint8_t conn[] = {4, 3, 11, 0, 2, 0, 1, 2, 3, 4, 5, 6, 1, 0};
    assert(shim.forwardRealRx(conn, sizeof(conn), [](const uint8_t *, size_t n) { return n; }) == sizeof(conn));
  };
  advertiseVoice();
  connectAcl2();
  // 5. Legacy Setup/Accept_Synchronous_Connection (0x0428 / 0x0429) translation to Enhanced (0x043d / 0x043e)
  // forcing HCI data path (0x00) and rewriting the matching Command Status back to 0x0428 / 0x0429.
  toCtrl.clear();
  const std::vector<uint8_t> legacyMsbc = {
      0x01, 0x28, 0x04, 17,
      0x02, 0x00,              // ACL handle 0x0002
      0x40, 0x1f, 0x00, 0x00,  // txBw = 8000
      0x40, 0x1f, 0x00, 0x00,  // rxBw = 8000
      0x0d, 0x00,              // maxLat = 13
      0x03, 0x00,              // voice = 0x0003 (Transparent / mSBC)
      0x02,                    // retrans_effort = 2
      0xc0, 0x03,              // pkt_type = 0x03c0
  };
  const std::vector<uint8_t> legacyCvsd = {
      0x01, 0x28, 0x04, 17,
      0x03, 0x00,              // ACL handle 0x0003
      0x40, 0x1f, 0x00, 0x00,  // txBw = 8000
      0x40, 0x1f, 0x00, 0x00,  // rxBw = 8000
      0x0a, 0x00,              // maxLat = 10
      0x60, 0x00,              // voice = 0x0060 (CVSD + 16-bit 2's comp Linear PCM)
      0x01,                    // retrans_effort = 1
      0xcf, 0x03,              // pkt_type = 0x03cf
  };
  const std::vector<uint8_t> legacyAccept = {
      0x01, 0x29, 0x04, 21,
      1, 2, 3, 4, 5, 6,        // BD_ADDR
      0x40, 0x1f, 0x00, 0x00,  // txBw = 8000
      0x40, 0x1f, 0x00, 0x00,  // rxBw = 8000
      0x0d, 0x00,              // maxLat = 13
      0x03, 0x00,              // voice = 0x0003
      0x02,                    // retrans = 2
      0xc0, 0x03,              // pkt_type = 0x03c0
  };
  txIn.push(legacyMsbc.data(), legacyMsbc.size());
  txIn.push(legacyCvsd.data(), legacyCvsd.size());
  txIn.push(legacyAccept.data(), legacyAccept.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 3u);

  const auto &m = toCtrl[0];
  assert(m.size() == 4u + 59u && m[0] == 0x01 && m[1] == 0x3d && m[2] == 0x04 && m[3] == 59);
  assert(m[4 + 0] == 0x02 && m[4 + 1] == 0x00);
  assert(m[4 + 10] == 0x03 && m[4 + 15] == 0x03 && m[4 + 20] == 60 && m[4 + 22] == 60);
  assert(m[4 + 24] == 0x40 && m[4 + 25] == 0x1f && m[4 + 28] == 0x40 && m[4 + 29] == 0x1f);
  assert(m[4 + 32] == 0x03 && m[4 + 37] == 0x03 && m[4 + 42] == 8 && m[4 + 44] == 8);
  assert(m[4 + 46] == 0x00 && m[4 + 47] == 0x00 && m[4 + 50] == 0x00 && m[4 + 51] == 0x00);
  assert(m[4 + 52] == 0x00 && m[4 + 53] == 0x00 && m[4 + 54] == 13 && m[4 + 56] == 0xc0 && m[4 + 57] == 0x03 && m[4 + 58] == 2);

  const auto &c = toCtrl[1];
  assert(c.size() == 4u + 59u && c[0] == 0x01 && c[1] == 0x3d && c[2] == 0x04 && c[3] == 59);
  assert(c[4 + 10] == 0x02 && c[4 + 15] == 0x02);
  assert(c[4 + 20] == 0u && c[4 + 22] == 0u);
  assert(c[4 + 32] == 0x04 && c[4 + 37] == 0x04);
  assert(c[4 + 24] == 0x80 && c[4 + 25] == 0x3e && c[4 + 28] == 0x80 && c[4 + 29] == 0x3e);  // 16000
  assert(c[4 + 42] == 16 && c[4 + 44] == 16 && c[4 + 46] == 0x02 && c[4 + 47] == 0x02);
  assert(c[4 + 48] == 0x00 && c[4 + 49] == 0x00 && c[4 + 50] == 0x00 && c[4 + 51] == 0x00);
  assert(c[4 + 54] == 10 && c[4 + 56] == 0xcf && c[4 + 57] == 0x03 && c[4 + 58] == 1);

  const auto &a = toCtrl[2];
  assert(a.size() == 4u + 63u && a[0] == 0x01 && a[1] == 0x3e && a[2] == 0x04 && a[3] == 63);
  assert(a[4 + 0] == 1 && a[4 + 5] == 6 && a[4 + 14] == 0x03 && a[4 + 54] == 0x00 && a[4 + 55] == 0x00);

  // Command Status events rewrite back to 0x0428 (twice) and 0x0429 (once), even under 1-byte stall backpressure,
  // while a subsequent unmapped 0x043d status passes through unmodified.
  const uint8_t csSeq[] = {
      0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d, 0x04,
      0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d, 0x04,
      0x04, 0x0f, 0x04, 0x00, 0x01, 0x3e, 0x04,
      0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d, 0x04,
  };
  rxOut.clear();
  size_t off = 0;
  bool stall = true;
  while (off < sizeof(csSeq)) {
    const size_t took = shim.forwardRealRx(csSeq + off, sizeof(csSeq) - off, [&](const uint8_t *p, size_t n) {
      if (stall) {
        stall = false;
        return size_t(0);
      }
      const size_t take = n > 0 ? 1u : 0u;
      rxOut.insert(rxOut.end(), p, p + take);
      return take;
    });
    off += took;
  }
  const std::vector<uint8_t> expectedCs = {
      0x04, 0x0f, 0x04, 0x00, 0x01, 0x28, 0x04,
      0x04, 0x0f, 0x04, 0x00, 0x01, 0x28, 0x04,
      0x04, 0x0f, 0x04, 0x00, 0x01, 0x29, 0x04,
      0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d, 0x04,
  };
  assert(rxOut == expectedCs);

  // voice=0x0063 (transparent air + 16-bit Linear PCM host):
  //   - without WBS enabled on this handle: stays Transparent (0x03) for host codecs (AAC-ELD, LC3).
  //   - with WBS enabled on handle 0x0002 (0xfdd0 07 04 or 0xfd02) and hwMsbcOverHci=true: maps to mSBC (0x05) <-> PCM (0x04) at 32000 B/s.
  //   - on another handle (0x0004) or in accept (0x0429): stays Transparent (0x03).
  //   - with hwMsbcOverHci=false even on WBS handle: stays Transparent (0x03).
  //   - Disconnect (0x05) on handle 0x0002 clears the ACL and its WBS state.
  std::vector<uint8_t> legacyWbsPcm = legacyMsbc;
  legacyWbsPcm[4 + 12] = 0x63;
  legacyWbsPcm[4 + 13] = 0x00;

  std::vector<uint8_t> legacyWbsPcmOther = legacyWbsPcm;
  legacyWbsPcmOther[4 + 0] = 0x04;

  std::vector<uint8_t> legacyCvsdH2 = legacyCvsd;
  legacyCvsdH2[4 + 0] = 0x02;

  std::vector<uint8_t> legacyAcceptWbsPcm = legacyAccept;
  legacyAcceptWbsPcm[4 + 16] = 0x63;
  legacyAcceptWbsPcm[4 + 17] = 0x00;

  // Before WBS enable: 0x0063 stays Transparent.
  toCtrl.clear();
  toHost.clear();
  shim.hwMsbcOverHci = true;
  txIn.push(legacyWbsPcm.data(), legacyWbsPcm.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][4 + 10] == 0x03 && toCtrl[0][4 + 32] == 0x03);
  assert(toCtrl[0][4 + 24] == 0x40 && toCtrl[0][4 + 25] == 0x1f && toCtrl[0][4 + 42] == 8);

  // Enable WBS on handle 0x0002 via SRS 0xfdd0 sub 0x07 0x04.
  toCtrl.clear();
  toHost.clear();
  txIn.push({0x01, 0xd0, 0xfd, 0x05, 0x07, 0x04, 0x01, 0x02, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.empty());
  assert((toHost == std::vector<uint8_t>{0x04, 0x0e, 0x06, 0x01, 0xd0, 0xfd, 0x00, 0x07, 0x04}));
  assert(shim.voice.byHandle(2) && shim.voice.byHandle(2)->wide);

  // Now 0x0063 and 0x0060 on handle 0x0002 map to mSBC <-> 16-bit Linear PCM at 32000 B/s.
  toCtrl.clear();
  txIn.push(legacyWbsPcm.data(), legacyWbsPcm.size());
  txIn.push(legacyCvsdH2.data(), legacyCvsdH2.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 2u);
  for (const auto &w : toCtrl) {
    assert(w[4 + 10] == 0x05 && w[4 + 15] == 0x05 && w[4 + 20] == 60 && w[4 + 22] == 60);
    assert(w[4 + 24] == 0x00 && w[4 + 25] == 0x7d && w[4 + 28] == 0x00 && w[4 + 29] == 0x7d);  // 32000 B/s
    assert(w[4 + 32] == 0x04 && w[4 + 37] == 0x04 && w[4 + 42] == 16 && w[4 + 44] == 16);
    assert(w[4 + 46] == 0x02 && w[4 + 47] == 0x02 && w[4 + 48] == 0x00 && w[4 + 49] == 0x00);
    assert(w[4 + 50] == 0x00 && w[4 + 51] == 0x00 && w[4 + 52] == 0x00 && w[4 + 53] == 0x00);
  }

  // On another handle (0x0004) or on accept (0x0429), 0x0063 stays Transparent (AAC-ELD / LC3 safe).
  toCtrl.clear();
  txIn.push(legacyWbsPcmOther.data(), legacyWbsPcmOther.size());
  txIn.push(legacyAcceptWbsPcm.data(), legacyAcceptWbsPcm.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 2u);
  assert(toCtrl[0][4 + 10] == 0x03 && toCtrl[0][4 + 15] == 0x03 && toCtrl[0][4 + 32] == 0x03 && toCtrl[0][4 + 37] == 0x03);
  assert(toCtrl[1][4 + 14] == 0x03 && toCtrl[1][4 + 19] == 0x03 && toCtrl[1][4 + 36] == 0x03 && toCtrl[1][4 + 41] == 0x03);

  // hwMsbcOverHci=false falls back to Transparent even on WBS handle.
  toCtrl.clear();
  shim.hwMsbcOverHci = false;
  txIn.push(legacyWbsPcm.data(), legacyWbsPcm.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u);
  const auto &wt = toCtrl[0];
  assert(wt[4 + 10] == 0x03 && wt[4 + 15] == 0x03 && wt[4 + 32] == 0x03 && wt[4 + 37] == 0x03);
  assert(wt[4 + 24] == 0x40 && wt[4 + 25] == 0x1f && wt[4 + 42] == 8 && wt[4 + 50] == 0x00);

  // Disconnect on handle 0x0002 clears the ACL and its WBS state.
  const uint8_t disc02[] = {0x04, 0x05, 0x04, 0x00, 0x02, 0x00, 0x13};
  shim.forwardRealRx(disc02, sizeof(disc02), [](const uint8_t *, size_t n) { return n; });
  assert(!shim.voice.byHandle(2));

  // A fresh connection reusing the handle needs a new WBS command.
  connectAcl2();
  // Broadcom 0xfd02 also enables WBS on handle 0x0002.
  shim.hwMsbcOverHci = true;
  toCtrl.clear();
  toHost.clear();
  txIn.push({0x01, 0x02, 0xfd, 0x05, 0x01, 0x02, 0x00, 0x02, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.empty() && (toHost == std::vector<uint8_t>{0x04, 0x0e, 0x04, 0x01, 0x02, 0xfd, 0x00}));
  assert(shim.voice.byHandle(2) && shim.voice.byHandle(2)->wide);
  txIn.push(legacyWbsPcm.data(), legacyWbsPcm.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][4 + 10] == 0x05 && toCtrl[0][4 + 32] == 0x04);

  // Non-Linear voice setting (voice=0x0163: mu-law input) stays Transparent (0x03) even when WBS enabled + hwMsbcOverHci=true,
  // and CVSD 16-bit Linear PCM with txBw=0xffffffff avoids 32-bit multiplication overflow.
  shim.resetController();
  advertiseVoice();
  connectAcl2();
  txIn.push({0x01, 0x02, 0xfd, 0x05, 0x01, 0x02, 0x00, 0x02, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  std::vector<uint8_t> nonLinearWbs = legacyWbsPcm;
  nonLinearWbs[4 + 13] = 0x01;
  std::vector<uint8_t> maxBwCvsd = legacyCvsd;
  maxBwCvsd[4 + 2] = 0xff; maxBwCvsd[4 + 3] = 0xff; maxBwCvsd[4 + 4] = 0xff; maxBwCvsd[4 + 5] = 0xff;
  toCtrl.clear();
  shim.hwMsbcOverHci = true;
  txIn.push(nonLinearWbs.data(), nonLinearWbs.size());
  txIn.push(maxBwCvsd.data(), maxBwCvsd.size());
  txIn.push(legacyAccept.data(), legacyAccept.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 3u);
  assert(toCtrl[0][4 + 10] == 0x03 && toCtrl[0][4 + 32] == 0x03);
  assert(toCtrl[1][4 + 24] == 0xff && toCtrl[1][4 + 25] == 0xff &&
         toCtrl[1][4 + 26] == 0xff && toCtrl[1][4 + 27] == 0xff);
  assert(shim.rxFramer.setup.count == 2u && shim.rxFramer.accept.count == 1u);

  // Unrelated Command Status for 0x203d / 0x203e must pass through intact and leave SCO counters unchanged,
  // including when split right between opcode low byte (pos 5) and high byte (pos 6).
  const uint8_t splitUnrelatedPrefix[] = {0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d};
  const uint8_t unrelated203e[] = {0x04, 0x0f, 0x04, 0x00, 0x01, 0x3e, 0x20};
  const uint8_t splitScoPrefix[] = {0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d};
  const uint8_t matchedAccept[] = {0x04, 0x0f, 0x04, 0x00, 0x01, 0x3e, 0x04};
  const uint8_t matchedSetup2[] = {0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d, 0x04};
  rxOut.clear();
  assert(shim.forwardRealRx(splitUnrelatedPrefix, sizeof(splitUnrelatedPrefix),
                            [&](const uint8_t *p, size_t n) { rxOut.insert(rxOut.end(), p, p + n); return n; }) == 5u);
  const uint8_t splitUnrelatedTail[] = {0x3d, 0x20};
  assert(shim.forwardRealRx(splitUnrelatedTail, sizeof(splitUnrelatedTail),
                            [&](const uint8_t *p, size_t n) { rxOut.insert(rxOut.end(), p, p + n); return n; }) == 2u);
  assert(shim.forwardRealRx(unrelated203e, sizeof(unrelated203e),
                            [&](const uint8_t *p, size_t n) { rxOut.insert(rxOut.end(), p, p + n); return n; }) ==
         sizeof(unrelated203e));
  assert(shim.rxFramer.setup.count == 2u && shim.rxFramer.accept.count == 1u);
  assert(shim.forwardRealRx(splitScoPrefix, sizeof(splitScoPrefix),
                            [&](const uint8_t *p, size_t n) { rxOut.insert(rxOut.end(), p, p + n); return n; }) == 5u);
  const uint8_t splitScoTail[] = {0x3d, 0x04};
  assert(shim.forwardRealRx(splitScoTail, sizeof(splitScoTail),
                            [&](const uint8_t *p, size_t n) { rxOut.insert(rxOut.end(), p, p + n); return n; }) == 2u);
  assert(shim.forwardRealRx(matchedAccept, sizeof(matchedAccept),
                            [&](const uint8_t *p, size_t n) { rxOut.insert(rxOut.end(), p, p + n); return n; }) ==
         sizeof(matchedAccept));
  assert(shim.forwardRealRx(matchedSetup2, sizeof(matchedSetup2),
                            [&](const uint8_t *p, size_t n) { rxOut.insert(rxOut.end(), p, p + n); return n; }) ==
         sizeof(matchedSetup2));
  assert(shim.rxFramer.setup.count == 0u && shim.rxFramer.accept.count == 0u);
  const std::vector<uint8_t> expectedSplit = {
      0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d, 0x20,
      0x04, 0x0f, 0x04, 0x00, 0x01, 0x3e, 0x20,
      0x04, 0x0f, 0x04, 0x00, 0x01, 0x28, 0x04,
      0x04, 0x0f, 0x04, 0x00, 0x01, 0x29, 0x04,
      0x04, 0x0f, 0x04, 0x00, 0x01, 0x28, 0x04,
  };
  assert(rxOut == expectedSplit);
}

static void testLeAclPacketBoundarySanitization()
{
  ErhaiBtHciShim shim;
  shim.resetController();

  // 1. Register LE handle 0x0040 via LE Connection Complete (0x3e/0x01) delivered 1 byte at a time
  //    with backpressure (deliver returns 0 first, then 1) to ensure trial pass never corrupts tracking.
  const uint8_t leConnEv[] = {
      0x04, 0x3e, 0x13, 0x01, 0x00, 0x40, 0x00, 0x00,
      0x00, 1, 2, 3, 4, 5, 6, 0x18, 0x00, 0x00, 0x00, 0xc8, 0x00, 0x00,
  };
  std::vector<uint8_t> rxOut;
  size_t off = 0;
  bool stallOnce = true;
  while (off < sizeof(leConnEv)) {
    const size_t took = shim.forwardRealRx(leConnEv + off, sizeof(leConnEv) - off, [&](const uint8_t *p, size_t n) {
      if (stallOnce) {
        stallOnce = false;
        return size_t(0);
      }
      const size_t take = n > 0 ? 1u : 0u;
      rxOut.insert(rxOut.end(), p, p + take);
      return take;
    });
    off += took;
  }
  assert(rxOut.size() == sizeof(leConnEv));
  assert(shim.isLeHandle(0x0040u));

  // Also register LE handle 0x0142 via LE Enhanced Connection Complete v1 (0x3e/0x0a)
  // and verify failed LE Connection Complete (status 0x02) does NOT register handle 0x0099.
  const uint8_t leEnhConnEv[] = {
      0x04, 0x3e, 0x1f, 0x0a, 0x00, 0x42, 0x01, 0x00,
      0x00, 1, 2, 3, 4, 5, 6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x18, 0x00, 0x00, 0x00, 0xc8, 0x00, 0x00,
  };
  const uint8_t leFailEv[] = {
      0x04, 0x3e, 0x13, 0x01, 0x02, 0x99, 0x00, 0x00,
      0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
  };
  const uint8_t brConnEv[] = {
      0x04, 0x03, 0x0b, 0x00, 0x0c, 0x00, 1, 2, 3, 4, 5, 6, 0x01, 0x00,
  };
  auto feedRx = [&](const uint8_t *ev, size_t len) {
    shim.forwardRealRx(ev, len, [&](const uint8_t *, size_t n) { return n; });
  };
  feedRx(leEnhConnEv, sizeof(leEnhConnEv));
  feedRx(leFailEv, sizeof(leFailEv));
  feedRx(brConnEv, sizeof(brConnEv));
  assert(shim.isLeHandle(0x0142u));
  assert(!shim.isLeHandle(0x0099u));
  assert(!shim.isLeHandle(0x000cu));

  // 2. ATT Exchange MTU Request (MTU 185 and MTU 293) on LE handles with PB=0b10 (0x20) must be rewritten to PB=0b00 (0x00).
  //    Continuation PB=0b01 (0x10) on LE and PB=0b10 on Classic BR/EDR 0x000c must stay untouched.
  Fifo txIn;
  txIn.push({0x02, 0x40, 0x20, 0x07, 0x00, 0x03, 0x00, 0x04, 0x00, 0x02, 0xb9, 0x00});  // LE 0x0040 PB=0b10 -> 0b00
  txIn.push({0x02, 0x42, 0x21, 0x07, 0x00, 0x03, 0x00, 0x04, 0x00, 0x02, 0x25, 0x01});  // LE 0x0142 PB=0b10 -> 0b00
  txIn.push({0x02, 0x40, 0x10, 0x02, 0x00, 0xaa, 0xbb});                                // LE 0x0040 PB=0b01 kept
  txIn.push({0x02, 0x0c, 0x20, 0x04, 0x00, 0x00, 0x00, 0x01, 0x00});                    // BR/EDR 0x000c PB=0b10 kept

  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 4u && toHost.empty());
  assert(shim.leAclPbFixed == 2u);
  assert(toCtrl[0][2] == 0x00u);
  assert(toCtrl[1][2] == 0x01u);
  assert(toCtrl[2][2] == 0x10u);
  assert(toCtrl[3][2] == 0x20u);

  // 3. Full 2064-byte ACL RX frame (2069 wire bytes == kMaxRxFrameBytes) stays framed, while an oversized
  //    RX 0x02 payload must drain before the next LE Connection Complete (0x3e/0x29).
  std::vector<uint8_t> maxAcl(5u + ErhaiBtHciShim::kTxBufBytes, 0x77u);
  maxAcl[0] = 0x02u;
  maxAcl[1] = 0x40u;
  maxAcl[2] = 0x20u;
  maxAcl[3] = uint8_t(ErhaiBtHciShim::kTxBufBytes & 0xffu);
  maxAcl[4] = uint8_t(ErhaiBtHciShim::kTxBufBytes >> 8);
  feedRx(maxAcl.data(), maxAcl.size());
  assert(shim.rxFramer.pos == 0u);

  const uint8_t badAcl[] = {0x02, 0x40, 0x20, 0xff, 0xff};
  const uint8_t leEnhV2Ev[] = {
      0x04, 0x3e, 0x1f, 0x29, 0x00, 0x55, 0x00, 0x00,
      0x00, 1, 2, 3, 4, 5, 6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x18, 0x00, 0x00, 0x00, 0xc8, 0x00, 0x00,
  };
  feedRx(badAcl, sizeof(badAcl));
  feedRx(leEnhV2Ev, sizeof(leEnhV2Ev));
  assert(!shim.isLeHandle(0x0055u));
  std::vector<uint8_t> rest(65535u - sizeof(leEnhV2Ev), 0x04);
  feedRx(rest.data(), rest.size());
  feedRx(leEnhV2Ev, sizeof(leEnhV2Ev));
  assert(shim.isLeHandle(0x0055u) && shim.rxOversizedResets == 1u);

  // Synchronous_Connection_Complete (0x2c) clears an LE handle if the numeric handle ID is reused by eSCO.
  const uint8_t syncConnEv[] = {
      0x04, 0x2c, 0x11, 0x00, 0x55, 0x00, 1, 2, 3, 4, 5, 6, 0x02, 0x01, 0x00, 0x3c, 0x00, 0x3c, 0x00, 0x00,
  };
  feedRx(syncConnEv, sizeof(syncConnEv));
  assert(!shim.isLeHandle(0x0055u));

  // 4. Disconnection Complete (0x05) removes LE handle 0x0040; HCI_Reset (0x0c03) clears remaining handles.
  const uint8_t discEv[] = {0x04, 0x05, 0x04, 0x00, 0x40, 0x00, 0x16};
  feedRx(discEv, sizeof(discEv));
  assert(!shim.isLeHandle(0x0040u));
  assert(shim.isLeHandle(0x0142u));
  txIn.push({0x02, 0x40, 0x20, 0x04, 0x00, 0x00, 0x00, 0x01, 0x00});  // disconnected handle untouched
  txIn.push({0x01, 0x03, 0x0c, 0x00});                                // HCI_Reset clears all LE handles
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 6u);
  assert(toCtrl[4][2] == 0x20u);
  assert(shim.leHandleCount == 0u);
}

static void testLeEventMaskAndLinkReadySynthesis()
{
  ErhaiBtHciShim shim;
  shim.resetController();

  // 1. WCN7850 0x2003 features: DLE (feat0 & 0x20), 2M PHY (feat1 & 0x01), leFeatures[5] = 0x65 (PAwR bits 43..44 = 0).
  const uint8_t wcnLeFeatEv[15] = {
      0x04, 0x0e, 0x0c, 0x01, 0x03, 0x20, 0x00,
      0x3f, 0x01, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00,
  };
  shim.forwardRealRx(wcnLeFeatEv, sizeof(wcnLeFeatEv), [](const uint8_t *, size_t n) { return n; });
  assert(shim.hasLeFeatures && shim.leFeatures[5] == 0x65u);

  // macOS bluetoothd LE_Set_Event_Mask with bit 40 (params[5] & 0x01 = 0x01): bit 40 stripped, ready bits 0x40/0x08 added.
  Fifo txIn;
  txIn.push({0x01, 0x01, 0x20, 0x08, 0x1f, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00});
  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u);
  assert((toCtrl[0][4 + 5] & 0x01u) == 0u);
  assert((toCtrl[0][4 + 0] & 0x40u) != 0u);
  assert((toCtrl[0][4 + 1] & 0x08u) != 0u);
  assert(shim.leMaskPatched == 1u);

  // Controller with PAwR support (leFeatures[5] = 0x6d, bit 43 set) keeps bit 40 intact.
  const uint8_t pawrLeFeatEv[15] = {
      0x04, 0x0e, 0x0c, 0x01, 0x03, 0x20, 0x00,
      0x3f, 0x01, 0x00, 0x00, 0x00, 0x6d, 0x00, 0x00,
  };
  shim.forwardRealRx(pawrLeFeatEv, sizeof(pawrLeFeatEv), [](const uint8_t *, size_t n) { return n; });
  txIn.push({0x01, 0x01, 0x20, 0x08, 0x5f, 0x08, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 2u && (toCtrl[1][4 + 5] & 0x01u) == 0x01u);

  // HCI_Reset clears learned local LE features; restore WCN7850 0x2003 features afterward.
  txIn.push({0x01, 0x03, 0x0c, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(!shim.hasLeFeatures);
  shim.forwardRealRx(wcnLeFeatEv, sizeof(wcnLeFeatEv), [](const uint8_t *, size_t n) { return n; });

  // 2. Passive BLE 5.0 peer (0x3e/0x04 with feat0=0x20, feat1=0x01) followed back-to-back by 0x02 ACL RX:
  //    forwardRealRx must break at the 0x3e/0x04 boundary so synthetic 0x3e/0x07 & 0x3e/0x0c drain FIRST.
  const uint8_t conn40[] = {
      0x04, 0x3e, 0x13, 0x01, 0x00, 0x40, 0x00, 0x00,
      0x00, 1, 2, 3, 4, 5, 6, 0x18, 0x00, 0x00, 0x00, 0xc8, 0x00, 0x00,
  };
  shim.forwardRealRx(conn40, sizeof(conn40), [](const uint8_t *, size_t n) { return n; });

  std::vector<uint8_t> combined = {
      0x04, 0x3e, 0x0c, 0x04, 0x00, 0x40, 0x00,
      0x20, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // remote DLE + 2M PHY
      0x02, 0x40, 0x20, 0x07, 0x00, 0x03, 0x00, 0x04, 0x00, 0x02, 0x17, 0x00,
  };
  std::vector<uint8_t> streamOut;
  size_t off = 0;
  auto pushOut = [&](const uint8_t *p, size_t n) {
    streamOut.insert(streamOut.end(), p, p + n);
    return n;
  };
  off += shim.forwardRealRx(combined.data() + off, combined.size() - off, pushOut);
  assert(off == 15u);              // stopped cleanly right after 0x3e/0x04
  assert(shim.rxAvailable() == 23u);  // 14 B (0x3e/0x07) + 9 B (0x3e/0x0c) queued
  shim.drainRx(pushOut);
  assert(shim.rxAvailable() == 0u);
  off += shim.forwardRealRx(combined.data() + off, combined.size() - off, pushOut);
  assert(off == combined.size());
  // Order in streamOut: [0..15) 0x3e/0x04, [15..29) 0x3e/0x07, [29..38) 0x3e/0x0c, [38..50) 0x02 ACL RX.
  assert(streamOut.size() == 15u + 14u + 9u + 12u);
  assert(streamOut[15] == 0x04u && streamOut[16] == 0x3eu && streamOut[18] == 0x07u);
  assert(streamOut[29] == 0x04u && streamOut[30] == 0x3eu && streamOut[32] == 0x0cu);
  assert(streamOut[38] == 0x02u);

  // No duplicates when a second 0x3e/0x04 arrives for 0x0040, or when controller already sent 0x3e/0x07+0x0c before 0x3e/0x04.
  const uint8_t remFeat40[] = {
      0x04, 0x3e, 0x0c, 0x04, 0x00, 0x40, 0x00, 0x20, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  };
  shim.forwardRealRx(remFeat40, sizeof(remFeat40), pushOut);
  assert(shim.rxAvailable() == 0u);

  const uint8_t conn41[] = {
      0x04, 0x3e, 0x13, 0x01, 0x00, 0x41, 0x00, 0x00,
      0x00, 3, 2, 3, 4, 5, 6, 0x18, 0x00, 0x00, 0x00, 0xc8, 0x00, 0x00,
  };
  const uint8_t realLen41[14] = {0x04, 0x3e, 0x0b, 0x07, 0x41, 0x00, 0xfb, 0x00, 0x48, 0x08, 0xfb, 0x00, 0x48, 0x08};
  const uint8_t realPhy41[9] = {0x04, 0x3e, 0x06, 0x0c, 0x00, 0x41, 0x00, 0x02, 0x02};
  const uint8_t remFeat41[] = {
      0x04, 0x3e, 0x0c, 0x04, 0x00, 0x41, 0x00, 0x20, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  };
  shim.forwardRealRx(conn41, sizeof(conn41), pushOut);
  shim.forwardRealRx(realLen41, sizeof(realLen41), pushOut);
  shim.forwardRealRx(realPhy41, sizeof(realPhy41), pushOut);
  shim.forwardRealRx(remFeat41, sizeof(remFeat41), pushOut);
  assert(shim.rxAvailable() == 0u);

  // BLE 4.0 peer (remote feat0=0x01, feat1=0x00) produces zero synthesized ready events.
  const uint8_t conn42[] = {
      0x04, 0x3e, 0x13, 0x01, 0x00, 0x42, 0x00, 0x00,
      0x00, 2, 2, 3, 4, 5, 6, 0x18, 0x00, 0x00, 0x00, 0xc8, 0x00, 0x00,
  };
  const uint8_t ble40Combined[] = {
      0x04, 0x3e, 0x0c, 0x04, 0x00, 0x42, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x02, 0x42, 0x20, 0x02, 0x00, 0xaa, 0xbb,
  };
  shim.forwardRealRx(conn42, sizeof(conn42), pushOut);
  size_t off42 = shim.forwardRealRx(ble40Combined, sizeof(ble40Combined), pushOut);
  assert(off42 == sizeof(ble40Combined) && shim.rxAvailable() == 0u);

  // VSC queued while a real RX frame is mid-flight stops forwardRealRx at the frame boundary.
  const uint8_t part1[] = {0x04, 0x0e, 0x04, 0x01};
  const uint8_t restAndNext[] = {0x03, 0x0c, 0x00, 0x04, 0x0f, 0x04, 0x00, 0x01, 0x01, 0x04};
  const uint8_t vscEv[] = {0x04, 0x0e, 0x04, 0x01, 0x01, 0xfc, 0x00};
  streamOut.clear();
  assert(shim.forwardRealRx(part1, sizeof(part1), pushOut) == sizeof(part1));
  assert(shim.rxFramer.pos == sizeof(part1));
  assert(shim.enqueueRx(vscEv, sizeof(vscEv)));
  const size_t stoppedAt = shim.forwardRealRx(restAndNext, sizeof(restAndNext), pushOut);
  assert(stoppedAt == 3u && shim.rxFramer.pos == 0u);
  shim.drainRx(pushOut);
  assert(shim.rxAvailable() == 0u);
  assert(shim.forwardRealRx(restAndNext + stoppedAt, sizeof(restAndNext) - stoppedAt, pushOut) ==
         sizeof(restAndNext) - stoppedAt);
  assert(streamOut.size() == 7u + sizeof(vscEv) + 7u);
  assert(streamOut[7] == 0x04u && streamOut[11] == 0x01u && streamOut[12] == 0xfcu);
}

void testShimCountersAndLeEviction()
{
  ErhaiBtHciShim shim;
  Fifo txIn;
  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;

  // 1. synthesizeLeReadyEvents = false suppresses injected 0x3e/0x07 & 0x3e/0x0c while keeping 0x2001 mask patching.
  shim.enableLeReadyEvents = true;
  shim.synthesizeLeReadyEvents = false;
  txIn.push({0x01, 0x01, 0x20, 0x08, 0x5f, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && (toCtrl[0][4 + 0] & 0x40u) == 0x40u && (toCtrl[0][4 + 1] & 0x08u) == 0x08u);

  const uint8_t connEv[] = {
      0x04, 0x3e, 0x13, 0x01, 0x00, 0x40, 0x00, 0x00,
      0x00, 1, 2, 3, 4, 5, 6, 0x18, 0x00, 0x00, 0x00, 0xc8, 0x00, 0x00,
  };
  const uint8_t remFeatEv[] = {
      0x04, 0x3e, 0x0c, 0x04, 0x00, 0x40, 0x00, 0x20, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  };
  shim.forwardRealRx(connEv, sizeof(connEv), [](const uint8_t *, size_t n) { return n; });
  shim.forwardRealRx(remFeatEv, sizeof(remFeatEv), [](const uint8_t *, size_t n) { return n; });
  assert(shim.rxAvailable() == 0u);

  // 2. Adding 65 LE handles evicts the oldest handle cleanly and increments leHandleEvictions.
  shim.resetController();
  for (uint16_t i = 0; i <= ErhaiBtHciShim::kMaxLeHandles; ++i) {
    shim.addLeHandle(uint16_t(0x0100u + i));
  }
  assert(shim.leHandleCount == ErhaiBtHciShim::kMaxLeHandles && shim.leHandleEvictions == 1u);
  assert(!shim.isLeHandle(0x0100u) && shim.isLeHandle(0x0101u) && shim.isLeHandle(0x0140u));

  // 3. Oversized TX frame (> kTxBufBytes) increments txOversizedDropped and drains cleanly.
  std::vector<uint8_t> bigTx(5u + ErhaiBtHciShim::kTxBufBytes, 0x33u);
  bigTx[0] = 0x02u;
  bigTx[1] = 0x40u;
  bigTx[2] = 0x00u;
  bigTx[3] = uint8_t(ErhaiBtHciShim::kTxBufBytes & 0xffu);
  bigTx[4] = uint8_t(ErhaiBtHciShim::kTxBufBytes >> 8);
  toCtrl.clear();
  txIn.push(bigTx.data(), bigTx.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.empty() && shim.txOversizedDropped == 1u && txIn.empty());
}

static void testLeScanDedupOverride()
{
  ErhaiBtHciShim shim;
  shim.resetController();
  shim.forceLeScanDedup = false;

  Fifo txIn;
  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;

  // With override OFF (default):
  // 0x200c enable, dup=0 stays 0; enable, dup=1 stays 1; disable, dup=0 stays 0; out-of-range clamped to 1.
  txIn.push({0x01, 0x0c, 0x20, 0x02, 0x01, 0x00});
  txIn.push({0x01, 0x0c, 0x20, 0x02, 0x01, 0x01});
  txIn.push({0x01, 0x0c, 0x20, 0x02, 0x00, 0x00});
  txIn.push({0x01, 0x0c, 0x20, 0x02, 0x02, 0x03});
  // 0x2042 enable dup=0, enable dup=2, enable dup=1, disable dup=0, disable dup=2 all untouched when OFF.
  txIn.push({0x01, 0x42, 0x20, 0x06, 0x01, 0x00, 0x10, 0x00, 0x20, 0x00});
  txIn.push({0x01, 0x42, 0x20, 0x06, 0x01, 0x02, 0x34, 0x12, 0x78, 0x56});
  txIn.push({0x01, 0x42, 0x20, 0x06, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00});
  txIn.push({0x01, 0x42, 0x20, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
  txIn.push({0x01, 0x42, 0x20, 0x06, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00});

  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toHost.empty() && toCtrl.size() == 9u);
  assert(shim.leScanDedupForced == 0u);
  assert(toCtrl[0][4] == 0x01u && toCtrl[0][5] == 0x00u);
  assert(toCtrl[1][4] == 0x01u && toCtrl[1][5] == 0x01u);
  assert(toCtrl[2][4] == 0x00u && toCtrl[2][5] == 0x00u);
  assert(toCtrl[3][4] == 0x01u && toCtrl[3][5] == 0x01u);
  assert(toCtrl[4][4] == 0x01u && toCtrl[4][5] == 0x00u);
  assert(toCtrl[5][4] == 0x01u && toCtrl[5][5] == 0x02u);
  assert(toCtrl[6][4] == 0x01u && toCtrl[6][5] == 0x01u);
  assert(toCtrl[7][4] == 0x00u && toCtrl[7][5] == 0x00u);
  assert(toCtrl[8][4] == 0x00u && toCtrl[8][5] == 0x02u);

  // With override ON:
  shim.forceLeScanDedup = true;
  toCtrl.clear();
  txIn.push({0x01, 0x0c, 0x20, 0x02, 0x01, 0x00});  // 0: forced 0 -> 1 (+1)
  txIn.push({0x01, 0x0c, 0x20, 0x02, 0x01, 0x01});  // 1: already 1 (+0)
  txIn.push({0x01, 0x0c, 0x20, 0x02, 0x00, 0x00});  // 2: disable untouched (+0)
  txIn.push({0x01, 0x0c, 0x20, 0x02, 0x02, 0x00});  // 3: clamped to 1, forced 0 -> 1 (+1)
  txIn.push({0x01, 0x0c, 0x20, 0x01, 0x01});        // 4: invalid plen=1 untouched (+0)
  txIn.push({0x01, 0x0c, 0x20, 0x03, 0x01, 0x00, 0xaa});  // 5: invalid plen=3 untouched (+0)
  txIn.push({0x01, 0x42, 0x20, 0x06, 0x01, 0x00, 0x10, 0x00, 0x20, 0x00});  // 6: forced 0 -> 1 (+1)
  txIn.push({0x01, 0x42, 0x20, 0x06, 0x01, 0x02, 0x34, 0x12, 0x78, 0x56});  // 7: forced 2 -> 1 (+1)
  txIn.push({0x01, 0x42, 0x20, 0x06, 0x01, 0x01, 0x01, 0x02, 0x03, 0x04});  // 8: already 1 (+0)
  txIn.push({0x01, 0x42, 0x20, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});  // 9: disable dup=0 untouched (+0)
  txIn.push({0x01, 0x42, 0x20, 0x06, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00});  // 10: disable dup=2 untouched (+0)
  txIn.push({0x01, 0x42, 0x20, 0x05, 0x01, 0x00, 0x00, 0x00, 0x00});        // 11: invalid plen=5 untouched (+0)
  txIn.push({0x01, 0x42, 0x20, 0x07, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0xbb});  // 12: invalid plen=7 untouched (+0)

  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toHost.empty() && toCtrl.size() == 13u);
  assert(shim.leScanDedupForced == 4u);
  assert(toCtrl[0][4] == 0x01u && toCtrl[0][5] == 0x01u);
  assert(toCtrl[1][4] == 0x01u && toCtrl[1][5] == 0x01u);
  assert(toCtrl[2][4] == 0x00u && toCtrl[2][5] == 0x00u);
  assert(toCtrl[3][4] == 0x01u && toCtrl[3][5] == 0x01u);
  assert(toCtrl[4].size() == 5u && toCtrl[4][4] == 0x01u);
  assert(toCtrl[5].size() == 7u && toCtrl[5][4] == 0x01u && toCtrl[5][5] == 0x00u && toCtrl[5][6] == 0xaau);
  assert(toCtrl[6][4] == 0x01u && toCtrl[6][5] == 0x01u && toCtrl[6][6] == 0x10u && toCtrl[6][8] == 0x20u);
  assert(toCtrl[7][4] == 0x01u && toCtrl[7][5] == 0x01u &&
         toCtrl[7][6] == 0x34u && toCtrl[7][7] == 0x12u && toCtrl[7][8] == 0x78u && toCtrl[7][9] == 0x56u);
  assert(toCtrl[8][4] == 0x01u && toCtrl[8][5] == 0x01u &&
         toCtrl[8][6] == 0x01u && toCtrl[8][7] == 0x02u && toCtrl[8][8] == 0x03u && toCtrl[8][9] == 0x04u);
  assert(toCtrl[9][4] == 0x00u && toCtrl[9][5] == 0x00u);
  assert(toCtrl[10][4] == 0x00u && toCtrl[10][5] == 0x02u);
  assert(toCtrl[11].size() == 9u && toCtrl[11][4] == 0x01u && toCtrl[11][5] == 0x00u);
  assert(toCtrl[12].size() == 11u && toCtrl[12][4] == 0x01u && toCtrl[12][5] == 0x00u && toCtrl[12][10] == 0xbbu);
}

static void testCoexClampCacheAndEventSwallow()
{
  ErhaiBtHciShim shim;
  shim.resetController();
  shim.coex.setWifiCoex(false);

  // 1. Send 0x200b with random own_address_type=1 while coex=false:
  //    auto-injects 0x2005 first; on CC status=0x00, 0x200b forwards with oat=1 intact and unclamped (48, 48).
  Fifo txIn;
  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;
  txIn.push({0x01, 0x0b, 0x20, 0x07, 0x01, 0x30, 0x00, 0x30, 0x00, 0x01, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0].size() == 10u && toCtrl[0][1] == 0x05u && toCtrl[0][2] == 0x20u);
  const uint8_t cc2005Ok[7] = {0x04, 0x0e, 0x04, 0x01, 0x05, 0x20, 0x00};
  assert(shim.forwardRealRx(cc2005Ok, sizeof(cc2005Ok), [&](const uint8_t *p, size_t n) {
    toHost.insert(toHost.end(), p, p + n);
    return n;
  }) == sizeof(cc2005Ok));
  assert(toHost.empty() && shim.hasRandomAddress && shim.deferredTxReady);
  toCtrl.clear();
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u);
  assert(toCtrl[0][4 + 5] == 0x01u);
  assert(toCtrl[0][4 + 1] == 0x30u && toCtrl[0][4 + 3] == 0x30u);
  assert(shim.coex.clamps == 0u && shim.coex.savedLen == 11u);

  // 2. Toggle coex ON -> buildPendingUpdate emits clamped 0x200b (interval=80, window=16) preserving own_addr_type=1.
  shim.coex.setWifiCoex(true);
  uint8_t pending[sm8750bt::kCoexSavedCmdMax] = {};
  const size_t pendingLen = shim.coex.buildPendingUpdate(pending, sizeof(pending));
  assert(pendingLen == 11u);
  assert(pending[4 + 1] == 80u && pending[4 + 3] == 16u && pending[4 + 5] == 0x01u);
  assert(shim.coex.clamps == 1u && shim.coex.swallowOpcode == 0x200bu);

  // 3. While swallowOpcode == 0x200b, non-matching 0x1002 Command Complete (with byte 25 patch)
  //    must pass through intact under 1-byte fragmentation and 1-byte short-write backpressure.
  std::vector<uint8_t> cmdMaskEv(3u + 0x44u, 0x00u);
  cmdMaskEv[0] = 0x04u; cmdMaskEv[1] = 0x0eu; cmdMaskEv[2] = 0x44u;
  cmdMaskEv[3] = 0x01u; cmdMaskEv[4] = 0x02u; cmdMaskEv[5] = 0x10u; cmdMaskEv[6] = 0x00u;
  cmdMaskEv[25] = 0x02u;
  std::vector<uint8_t> out;
  for (size_t i = 0; i < cmdMaskEv.size(); ++i) {
    assert(shim.forwardRealRx(&cmdMaskEv[i], 1u, [&](const uint8_t *d, size_t n) {
      out.insert(out.end(), d, d + n);
      return n;
    }) == 1u);
  }
  assert(out.size() == cmdMaskEv.size() && out[25] == 0x0eu);
  assert(shim.coex.swallowOpcode == 0x200bu && shim.coexSwallowed == 0u);

  // 4. Non-matching 0x043d Command Status under short writes still remaps 0x3d -> 0x28.
  sm8750bt::BtVoiceReplies::Entry translated{};
  translated.format.translated = true;
  shim.rxFramer.setup.push(translated);
  const uint8_t scoCs[7] = {0x04u, 0x0fu, 0x04u, 0x00u, 0x01u, 0x3du, 0x04u};
  out.clear();
  size_t off = 0;
  while (off < sizeof(scoCs)) {
    off += shim.forwardRealRx(scoCs + off, sizeof(scoCs) - off, [&](const uint8_t *d, size_t n) -> size_t {
      if (n == 0u) return 0u;
      out.push_back(d[0]);
      return 1u;
    });
  }
  while (shim.rxFramer.evFlush) {
    (void)shim.forwardRealRx(nullptr, 0u, [&](const uint8_t *d, size_t) -> size_t {
      out.push_back(d[0]);
      return 1u;
    });
  }
  assert(out.size() == sizeof(scoCs) && out[5] == 0x28u && out[6] == 0x04u);
  assert(shim.rxFramer.setup.count == 0u && shim.coex.swallowOpcode == 0x200bu);

  // 5. Non-0x0e/0x0f event (0x3e) and short malformed 0x0e pass through untouched.
  const uint8_t metaAndShort[8] = {0x04u, 0x3eu, 0x01u, 0x02u, 0x04u, 0x0eu, 0x01u, 0xaau};
  out.clear();
  assert(shim.forwardRealRx(metaAndShort, sizeof(metaAndShort), [&](const uint8_t *d, size_t n) {
    out.insert(out.end(), d, d + n);
    return n;
  }) == sizeof(metaAndShort));
  assert(out.size() == sizeof(metaAndShort) && std::memcmp(out.data(), metaAndShort, sizeof(metaAndShort)) == 0);
  assert(shim.coex.swallowOpcode == 0x200bu);

  // 6. Matching 0x0e Command Complete (1-byte fragmented, with extra return param) is swallowed once;
  //    the second 0x0e for 0x200b passes through.
  const uint8_t ccMatch[8] = {0x04u, 0x0eu, 0x05u, 0x01u, 0x0bu, 0x20u, 0x00u, 0x99u};
  out.clear();
  for (size_t i = 0; i < sizeof(ccMatch); ++i) {
    assert(shim.forwardRealRx(&ccMatch[i], 1u, [&](const uint8_t *d, size_t n) {
      out.insert(out.end(), d, d + n);
      return n;
    }) == 1u);
  }
  assert(out.empty() && shim.coexSwallowed == 1u && shim.coex.swallowOpcode == 0u);
  assert(shim.forwardRealRx(ccMatch, sizeof(ccMatch), [&](const uint8_t *d, size_t n) {
    out.insert(out.end(), d, d + n);
    return n;
  }) == sizeof(ccMatch));
  assert(out.size() == sizeof(ccMatch) && shim.coexSwallowed == 1u);

  // 7. Toggle coex OFF -> restore exact sanitized unclamped command; swallow matching 0x0f Command Status
  //    packed right after a 0x3e event in the same buffer.
  shim.coex.setWifiCoex(false);
  assert(shim.coex.buildPendingUpdate(pending, sizeof(pending)) == 11u);
  assert(pending[4 + 1] == 0x30u && pending[4 + 3] == 0x30u && pending[4 + 5] == 0x01u);
  assert(shim.coex.restores == 1u && shim.coex.swallowOpcode == 0x200bu);
  const uint8_t packed[11] = {0x04u, 0x3eu, 0x01u, 0x02u, 0x04u, 0x0fu, 0x04u, 0x00u, 0x01u, 0x0bu, 0x20u};
  out.clear();
  assert(shim.forwardRealRx(packed, sizeof(packed), [&](const uint8_t *d, size_t n) {
    out.insert(out.end(), d, d + n);
    return n;
  }) == sizeof(packed));
  assert(out.size() == 4u && out[1] == 0x3eu && shim.coexSwallowed == 2u && shim.coex.swallowOpcode == 0u);

  // 8. HCI_Reset (0x0c03) clears cached savedCmd/pending/swallow while preserving coex.wifiCoex policy,
  //    so a following 0x200b in the same batch is still clamped.
  shim.coex.setWifiCoex(true);
  toCtrl.clear();
  txIn.push({0x01, 0x03, 0x0c, 0x00});
  txIn.push({0x01, 0x0b, 0x20, 0x07, 0x01, 0x30, 0x00, 0x30, 0x00, 0x00, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 2u);
  assert(toCtrl[1][4 + 1] == 80u && toCtrl[1][4 + 3] == 16u);
  assert(shim.coex.wifiCoex && !shim.coex.updatePending && shim.coex.swallowOpcode == 0u);
}

static void testMultiAdv0xfd48RandomAddrCaptureAndVscIntercept()
{
  ErhaiBtHciShim shim;
  shim.resetController();

  // 1. Send BCM_OP_CREATE_MULTI_ADV_INST (0xFD48, plen=7): subop=0x01, rand_addr={11,22,33,44,55,1a}.
  //    MUST capture rand_addr with MSB clamped to static random (0x1a -> 0xda), AND MUST still be
  //    intercepted by OGF 0x3f VSC handler (never forwarded to WCN7850) returning synthetic CC.
  Fifo txIn;
  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;
  txIn.push({0x01, 0x48, 0xfd, 0x07, 0x01, 0x11, 0x22, 0x33, 0x44, 0x55, 0x1a});
  // Also send an ordinary 0xFC00 VSC right after to confirm OGF 0x3f intercept is intact.
  txIn.push({0x01, 0x00, 0xfc, 0x01, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);

  assert(toCtrl.empty());
  assert(toHost.size() == 18u); // two 9-byte synthetic Command Complete events echoing first 2 param bytes
  assert((toHost == std::vector<uint8_t>{
      0x04u, 0x0eu, 0x06u, 0x01u, 0x48u, 0xfdu, 0x01u, 0x01u, 0x11u,
      0x04u, 0x0eu, 0x06u, 0x01u, 0x00u, 0xfcu, 0x01u, 0x00u, 0x00u,
  }));
  assert(shim.hasMultiAdvRandomAddr && shim.multiAdvRandCaptured == 1u);
  assert(shim.multiAdvRandomAddr[0] == 0x11u && shim.multiAdvRandomAddr[1] == 0x22u &&
         shim.multiAdvRandomAddr[2] == 0x33u && shim.multiAdvRandomAddr[3] == 0x44u &&
         shim.multiAdvRandomAddr[4] == 0x55u && shim.multiAdvRandomAddr[5] == 0xdau);

  uint8_t cmd2005[10] = {};
  assert(shim.buildMultiAdvSetRandomAddrCmd(cmd2005));
  assert(cmd2005[0] == 0x01u && cmd2005[1] == 0x05u && cmd2005[2] == 0x20u && cmd2005[3] == 0x06u);
  assert(cmd2005[9] == 0xdau);

  // 2. HCI_Reset (0x0c03) clears hasMultiAdvRandomAddr; short 0xFD48 (plen=6) does NOT capture.
  toCtrl.clear();
  toHost.clear();
  txIn.push({0x01, 0x03, 0x0c, 0x00});
  txIn.push({0x01, 0x48, 0xfd, 0x06, 0x01, 0xaa, 0xbb, 0xcc, 0xdd, 0xee});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][1] == 0x03u && toCtrl[0][2] == 0x0cu);
  assert((toHost == std::vector<uint8_t>{0x04u, 0x0eu, 0x06u, 0x01u, 0x48u, 0xfdu, 0x01u, 0x01u, 0xaau}));
  assert(!shim.hasMultiAdvRandomAddr && !shim.buildMultiAdvSetRandomAddrCmd(cmd2005));
  assert(shim.multiAdvRandCaptured == 1u);
}

static void testConnectionSubratingIsNotOffered()
{
  ErhaiBtHciShim shim;
  shim.resetController();
  const uint8_t features[15] = {
      0x04, 0x0e, 0x0c, 0x01, 0x03, 0x20, 0x00,
      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
  };
  std::vector<uint8_t> host;
  shim.forwardRealRx(features, sizeof(features),
                     [&](const uint8_t *p, size_t n) { host.insert(host.end(), p, p + n); return n; });
  std::vector<uint8_t> want(features, features + sizeof(features));
  want[11] = 0xdf;  // bit 37 (0x20 in byte 4 of LE features) cleared
  assert(host == want);
  assert(shim.hasLeFeatures && shim.leFeatures[4] == 0xdfu);
}

}  // namespace

static void testUnknownVscEchoAndChipId()
{
  ErhaiBtHciShim shim;
  shim.resetController();
  Fifo txIn;
  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;

  // plen = 0, 1, 2, 4 on unknown Broadcom/Apple VSCs + malformed 0xfd02.
  txIn.push({0x01, 0xaa, 0xfc, 0x00});
  txIn.push({0x01, 0xbb, 0xfc, 0x01, 0x42});
  txIn.push({0x01, 0xcc, 0xfc, 0x02, 0x13, 0x37});
  txIn.push({0x01, 0xdd, 0xfd, 0x04, 0xde, 0xad, 0xbe, 0xef});
  txIn.push({0x01, 0x02, 0xfd, 0x02, 0x01, 0x02});
  // Chip ID 0xb8 on 0xfc79, 0xfc5a, and 0xfdd0 sub (0x01, 0x17).
  txIn.push({0x01, 0x79, 0xfc, 0x00});
  txIn.push({0x01, 0x5a, 0xfc, 0x00});
  txIn.push({0x01, 0xd0, 0xfd, 0x02, 0x01, 0x17});
  // Malformed 0xfe29 (plen != 9) falls through to unknownVsc echoing first 2 bytes.
  txIn.push({0x01, 0x29, 0xfe, 0x03, 0x43, 0x02, 0x01});
  // Short 0xfdd0 04 39 (plen < 20) falls through to unknownVsc echoing [0x04, 0x39].
  txIn.push({0x01, 0xd0, 0xfd, 0x04, 0x04, 0x39, 0x02, 0x01});
  // Direct handleVsc() with null params pointer must safely zero-pad.
  assert(shim.handleVsc(0xfe99u, 3u, nullptr));
  std::vector<uint8_t> nullReply;
  shim.drainRx([&](const uint8_t *p, size_t n) { nullReply.insert(nullReply.end(), p, p + n); return n; });
  assert((nullReply == std::vector<uint8_t>{0x04, 0x0e, 0x06, 0x01, 0x99, 0xfe, 0x01, 0x00, 0x00}));

  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.empty());
  const std::vector<uint8_t> expected = {
      0x04, 0x0e, 0x06, 0x01, 0xaa, 0xfc, 0x01, 0x00, 0x00,
      0x04, 0x0e, 0x06, 0x01, 0xbb, 0xfc, 0x01, 0x42, 0x00,
      0x04, 0x0e, 0x06, 0x01, 0xcc, 0xfc, 0x01, 0x13, 0x37,
      0x04, 0x0e, 0x06, 0x01, 0xdd, 0xfd, 0x01, 0xde, 0xad,
      0x04, 0x0e, 0x06, 0x01, 0x02, 0xfd, 0x01, 0x01, 0x02,
      0x04, 0x0e, 0x0a, 0x01, 0x79, 0xfc, 0x00, 0xb8, 0x01, 0x00, 0x01, 0x01, 0x00,
      0x04, 0x0e, 0x0c, 0x01, 0x5a, 0xfc, 0x00, 0xb8, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x04, 0x0e, 0x09, 0x01, 0xd0, 0xfd, 0x00, 0x01, 0x17, 0xb8, 0x79, 0x01,
      0x04, 0x0e, 0x06, 0x01, 0x29, 0xfe, 0x01, 0x43, 0x02,
      0x04, 0x0e, 0x06, 0x01, 0xd0, 0xfd, 0x01, 0x04, 0x39,
  };
  assert(toHost == expected);
}

static void testSrsAtomicScanTranslationAnd0xfe29()
{
  ErhaiBtHciShim shim;
  shim.resetController();
  Fifo txIn;
  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;
  std::vector<uint8_t> rxOut;
  const uint8_t cc2041Ok[7] = {0x04, 0x0e, 0x04, 0x01, 0x41, 0x20, 0x00};
  const uint8_t cc2042Ok[7] = {0x04, 0x0e, 0x04, 0x01, 0x42, 0x20, 0x00};
  const uint8_t cc2041Err[7] = {0x04, 0x0e, 0x04, 0x01, 0x41, 0x20, 0x12};
  const uint8_t cc2042Err[7] = {0x04, 0x0e, 0x04, 0x01, 0x42, 0x20, 0x0c};
  auto takeAll = [&](const uint8_t *p, size_t n) { rxOut.insert(rxOut.end(), p, p + n); return n; };
  auto drainSynth = [&]() { rxOut.clear(); shim.drainRx(takeAll); };

  // 1. Start scan via 0xfdd0 04 01 with no random addr (oat 1 -> 0) and sub-min interval/window (0 -> 0x0010).
  //    A queued follow-up HCI_Reset must NOT be pulled while scanTrans != Idle.
  txIn.push({0x01, 0xd0, 0xfd, 0x0b, 0x04, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00});
  txIn.push({0x01, 0x03, 0x0c, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u);
  assert((toCtrl[0] == std::vector<uint8_t>{0x01, 0x41, 0x20, 0x08, 0x00, 0x00, 0x01, 0x01, 0x10, 0x00, 0x10, 0x00}));
  assert(shim.scanTrans == ErhaiBtHciShim::ScanTrans::WaitParams && shim.txPending());
  assert(shim.forwardRealRx(cc2041Ok, sizeof(cc2041Ok), takeAll) == 7u);
  toCtrl.clear();
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u);
  assert((toCtrl[0] == std::vector<uint8_t>{0x01, 0x42, 0x20, 0x06, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00}));
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  assert(shim.leScanActive && shim.scanTrans == ErhaiBtHciShim::ScanTrans::Idle);
  drainSynth();
  assert((rxOut == std::vector<uint8_t>{0x04, 0x0e, 0x06, 0x01, 0xd0, 0xfd, 0x00, 0x04, 0x01}));
  // Follow-up HCI_Reset now drains and clears leScanActive.
  toCtrl.clear();
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][1] == 0x03u && toCtrl[0][2] == 0x0cu);
  assert(!shim.leScanActive);

  // 2. 0x2041 error clears leScanActive and completes with status 0x12.
  toCtrl.clear();
  txIn.push({0x01, 0xd0, 0xfd, 0x0b, 0x04, 0x01, 0x01, 0x00, 0x01, 0x00, 0x00, 0x60, 0x00, 0x90, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u);
  // window > interval clamped to interval (0x0060).
  assert(toCtrl[0][8] == 0x60 && toCtrl[0][9] == 0x00 && toCtrl[0][10] == 0x60 && toCtrl[0][11] == 0x00);
  assert(shim.forwardRealRx(cc2041Err, sizeof(cc2041Err), takeAll) == 7u);
  drainSynth();
  assert((rxOut == std::vector<uint8_t>{0x04, 0x0e, 0x06, 0x01, 0xd0, 0xfd, 0x12, 0x04, 0x01}));
  assert(!shim.leScanActive && !shim.txPending());

  // 3. Reconfigure while active:
  //    3a. Failed intermediate 0x2042(0) aborts WaitDisable, preserves leScanActive=true, does NOT stage 0x2041.
  txIn.push({0x01, 0xd0, 0xfd, 0x0b, 0x04, 0x01, 0x01, 0x00, 0x01, 0x01, 0x00, 0x60, 0x00, 0x30, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(shim.forwardRealRx(cc2041Ok, sizeof(cc2041Ok), takeAll) == 7u);
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  assert(shim.leScanActive);
  drainSynth();

  toCtrl.clear();
  txIn.push({0x01, 0xd0, 0xfd, 0x0b, 0x04, 0x01, 0x01, 0x00, 0x01, 0x01, 0x00, 0x60, 0x00, 0x30, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][1] == 0x42u && toCtrl[0][4] == 0x00u);
  toCtrl.clear();
  assert(shim.forwardRealRx(cc2042Err, sizeof(cc2042Err), takeAll) == 7u);
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.empty());
  drainSynth();
  assert((rxOut == std::vector<uint8_t>{0x04, 0x0e, 0x06, 0x01, 0xd0, 0xfd, 0x0c, 0x04, 0x01}));
  assert(shim.leScanActive && !shim.txPending());

  //    3b. Rejected standalone disable keeps leScanActive=true.
  txIn.push({0x01, 0xd0, 0xfd, 0x0b, 0x04, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  toCtrl.clear();
  assert(shim.forwardRealRx(cc2042Err, sizeof(cc2042Err), takeAll) == 7u);
  drainSynth();
  assert((rxOut == std::vector<uint8_t>{0x04, 0x0e, 0x06, 0x01, 0xd0, 0xfd, 0x0c, 0x04, 0x01}));
  assert(shim.leScanActive && !shim.txPending());

  //    3c. Successful reconfigure passes through 0x2042(0) -> 0x2041 -> 0x2042(1), with unrelated RX events
  //        (0x3e, wrong-opcode 0x0e, extra-byte 0x0e, wrong-opcode 0x0f) flushing intact under 1-byte delivery.
  txIn.push({0x01, 0x05, 0x20, 0x06, 0xc1, 0x01, 0x02, 0x03, 0x04, 0xc5});  // random address set
  drainAllTx(shim, txIn, toCtrl, toHost);
  toCtrl.clear();
  std::vector<uint8_t> mcStart(4 + 38, 0x00);
  mcStart[0] = 0x01u; mcStart[1] = 0xd0u; mcStart[2] = 0xfdu; mcStart[3] = 38u;
  mcStart[4 + 0] = 0x04u; mcStart[4 + 1] = 0x39u; mcStart[4 + 2] = 0x02u;
  mcStart[4 + 3] = 0x01u;   // filter_dup = 1 (byte 3!)
  mcStart[4 + 9] = 0x01u;   // core 0 enabled
  mcStart[4 + 13] = 0x02u;  // priority = 2 (MUST NOT be mistaken for filter_dup!)
  mcStart[4 + 16] = 0x01u;  // own_addr_type = 1 (preserved because random addr is set)
  mcStart[4 + 17] = 0x00u;  // filter_policy = 0
  mcStart[4 + 18] = 0x01u;  // scanning_phys = 1M
  mcStart[4 + 20] = 0x01u;  // active scan
  mcStart[4 + 21] = 0x50u; mcStart[4 + 22] = 0x00u;  // interval = 0x0050
  mcStart[4 + 23] = 0x28u; mcStart[4 + 24] = 0x00u;  // window = 0x0028
  txIn.push(mcStart.data(), mcStart.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][1] == 0x42u && toCtrl[0][4] == 0x00u);

  const uint8_t noiseEvents[] = {
      0x04, 0x3e, 0x02, 0x02, 0x00,
      0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00,
      0x04, 0x0e, 0x05, 0x01, 0x5a, 0x0c, 0x00, 0x00,
      0x04, 0x0f, 0x04, 0x00, 0x01, 0x01, 0x04,
  };
  rxOut.clear();
  for (size_t i = 0; i < sizeof(noiseEvents); ++i) {
    assert(shim.forwardRealRx(noiseEvents + i, 1u, takeAll) == 1u);
    while (shim.rxFramer.evFlush) (void)shim.forwardRealRx(nullptr, 0u, takeAll);
  }
  assert(rxOut.size() == sizeof(noiseEvents));
  assert(std::memcmp(rxOut.data(), noiseEvents, sizeof(noiseEvents)) == 0);
  assert(shim.scanTrans == ErhaiBtHciShim::ScanTrans::WaitDisable);

  // Also test short-write backpressure on WaitDisable reply delivery path.
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  assert(!shim.leScanActive);
  toCtrl.clear();
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u);
  assert((toCtrl[0] == std::vector<uint8_t>{0x01, 0x41, 0x20, 0x08, 0x01, 0x00, 0x01, 0x01, 0x50, 0x00, 0x28, 0x00}));
  assert(shim.forwardRealRx(cc2041Ok, sizeof(cc2041Ok), takeAll) == 7u);
  toCtrl.clear();
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u);
  // Byte-3 dedup = 1 (NOT priority=2 from byte 13!).
  assert((toCtrl[0] == std::vector<uint8_t>{0x01, 0x42, 0x20, 0x06, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00}));
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  drainSynth();
  assert((rxOut == std::vector<uint8_t>{0x04, 0x0e, 0x06, 0x01, 0xd0, 0xfd, 0x00, 0x04, 0x39}));
  assert(shim.leScanActive && !shim.txPending());

  // 4. Verify 0xfdd0 04 39 byte-3 dedup=0 with byte-13 priority=2 emits filter_dup=0 (not 2!).
  mcStart[4 + 3] = 0x00u;
  mcStart[4 + 13] = 0x02u;
  toCtrl.clear();
  txIn.push(mcStart.data(), mcStart.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(shim.forwardRealRx(cc2041Ok, sizeof(cc2041Ok), takeAll) == 7u);
  toCtrl.clear();
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u);
  assert((toCtrl[0] == std::vector<uint8_t>{0x01, 0x42, 0x20, 0x06, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00}));
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  drainSynth();
  assert((rxOut == std::vector<uint8_t>{0x04, 0x0e, 0x06, 0x01, 0xd0, 0xfd, 0x00, 0x04, 0x39}));

  // 4b. Verify 0xfdd0 04 39 byte-3 dedup=2 with byte-13 priority=0 emits filter_dup=2.
  mcStart[4 + 3] = 0x02u;
  mcStart[4 + 13] = 0x00u;
  toCtrl.clear();
  txIn.push(mcStart.data(), mcStart.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(shim.forwardRealRx(cc2041Ok, sizeof(cc2041Ok), takeAll) == 7u);
  toCtrl.clear();
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert((toCtrl[0] == std::vector<uint8_t>{0x01, 0x42, 0x20, 0x06, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00}));
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  drainSynth();

  // 5. 0xfdd0 04 39 with core0_en=0 or plen in [20, 26) -> single 0x2042(0) replying with sub2=0x39.
  for (size_t plen : {size_t(20), size_t(38)}) {
    std::vector<uint8_t> mcStop(4 + plen, 0x00);
    mcStop[0] = 0x01u; mcStop[1] = 0xd0u; mcStop[2] = 0xfdu; mcStop[3] = uint8_t(plen);
    mcStop[4 + 0] = 0x04u; mcStop[4 + 1] = 0x39u;
    mcStop[4 + 9] = (plen == 20u) ? 0x01u : 0x00u;
    mcStop[4 + 18] = 0x01u;
    toCtrl.clear();
    txIn.push(mcStop.data(), mcStop.size());
    drainAllTx(shim, txIn, toCtrl, toHost);
    assert(toCtrl.size() == 1u);
    assert((toCtrl[0] == std::vector<uint8_t>{0x01, 0x42, 0x20, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}));
    assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
    drainSynth();
    assert((rxOut == std::vector<uint8_t>{0x04, 0x0e, 0x06, 0x01, 0xd0, 0xfd, 0x00, 0x04, 0x39}));
    assert(!shim.leScanActive && !shim.txPending());
  }

  // 6. _BCM_OlympicLESetScanEnable (0xfe29) -> single 0x2042 with its own 7-byte CC reply.
  for (const bool on : {true, false}) {
    toCtrl.clear();
    txIn.push({0x01, 0x29, 0xfe, 0x09, uint8_t(on ? 0x43 : 0x00), 0x02, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00});
    drainAllTx(shim, txIn, toCtrl, toHost);
    assert(toCtrl.size() == 1u);
    assert((toCtrl[0] == std::vector<uint8_t>{0x01, 0x42, 0x20, 0x06, on, on, 0x00, 0x00, 0x00, 0x00}));
    assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
    drainSynth();
    assert((rxOut == std::vector<uint8_t>{0x04, 0x0e, 0x04, 0x01, 0x29, 0xfe, 0x00}));
    assert(shim.leScanActive == on && !shim.txPending());
  }

  // 6b. 0xfe29 error reply via Command Status preserves leScanActive=false; out-of-range filterDup clamps to 1.
  toCtrl.clear();
  txIn.push({0x01, 0x29, 0xfe, 0x09, 0x01, 0x02, 0x09, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][5] == 0x01u);
  const uint8_t cs2042Err[7] = {0x04, 0x0f, 0x04, 0x0c, 0x01, 0x42, 0x20};
  assert(shim.forwardRealRx(cs2042Err, sizeof(cs2042Err), takeAll) == 7u);
  drainSynth();
  assert((rxOut == std::vector<uint8_t>{0x04, 0x0e, 0x04, 0x01, 0x29, 0xfe, 0x0c}));
  assert(!shim.leScanActive && !shim.txPending());

  // 6c. 0xfe29 disable rejected while active preserves leScanActive=true.
  txIn.push({0x01, 0x29, 0xfe, 0x09, 0x01, 0x02, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  assert(shim.leScanActive);
  drainSynth();
  txIn.push({0x01, 0x29, 0xfe, 0x09, 0x00, 0x02, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(shim.forwardRealRx(cc2042Err, sizeof(cc2042Err), takeAll) == 7u);
  drainSynth();
  assert((rxOut == std::vector<uint8_t>{0x04, 0x0e, 0x04, 0x01, 0x29, 0xfe, 0x0c}));
  assert(shim.leScanActive && !shim.txPending());

  // 7. Coex swallow interacts cleanly with scanHold mismatch, and resetSession() clears in-flight scanTrans.
  shim.coex.swallowOpcode = 0x200bu;
  txIn.push({0x01, 0x29, 0xfe, 0x09, 0x00, 0x02, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  const uint8_t coexCc[8] = {0x04, 0x0e, 0x05, 0x01, 0x0b, 0x20, 0x00, 0x99};
  const uint64_t swallowedBefore = shim.coexSwallowed;
  rxOut.clear();
  assert(shim.forwardRealRx(coexCc, sizeof(coexCc), takeAll) == sizeof(coexCc));
  assert(rxOut.empty() && shim.coex.swallowOpcode == 0u && shim.coexSwallowed == swallowedBefore + 1u);
  const uint8_t partialHold[4] = {0x04, 0x0e, 0x04, 0x01};
  assert(shim.forwardRealRx(partialHold, sizeof(partialHold), takeAll) == sizeof(partialHold));
  assert(shim.scanHoldLen == 4u);
  shim.resetSession();
  assert(shim.scanTrans == ErhaiBtHciShim::ScanTrans::Idle && shim.scanHoldLen == 0u && shim.rxFramer.pos == 4u);
  shim.resetController();
  assert(!shim.leScanActive && shim.rxFramer.pos == 0u);
}

static void testHasPendingWorkBlocksIdleSleep()
{
  ErhaiBtHciShim shim;
  assert(!shim.hasPendingWork());

  // 1. Staged complete TX frame (txReady == true) must block idle sleep.
  shim.txReady = true;
  assert(shim.hasPendingWork());
  shim.consumeForwarded();
  assert(!shim.hasPendingWork());

  // 2. Staged synthetic TX command (synthTxLen != 0, e.g. scanTrans step 2) must block idle sleep.
  shim.synthTxBuf[0] = 0x01u;
  shim.synthTxLen = 4u;
  assert(shim.hasPendingWork());
  shim.synthTxLen = 0u;
  assert(!shim.hasPendingWork());

  // 3. Queued synthetic RX reply (rxAvailable() != 0, e.g. VSC Command Complete) blocks idle sleep
  //    ONLY when rxFramer.pos == 0; when a real RX frame is mid-flight, hasDrainableRx() stays false
  //    so the worker sleeps on UART RX IRQ instead of polling.
  const uint8_t ev[7] = {0x04u, 0x0eu, 0x04u, 0x01u, 0x01u, 0xfcu, 0x00u};
  assert(shim.enqueueRx(ev, sizeof(ev)));
  assert(shim.rxAvailable() == sizeof(ev));
  assert(shim.hasDrainableRx() && shim.hasPendingWork());
  shim.rxFramer.pos = 3u;
  assert(!shim.hasDrainableRx() && !shim.hasPendingWork());
  shim.rxFramer.pos = 0u;
  assert(shim.hasDrainableRx() && shim.hasPendingWork());
  shim.drainRx([](const uint8_t *, size_t n) { return n; });
  assert(!shim.hasPendingWork());

  // 4. Held event waiting to flush (rxFramer.evFlush or advRandFlushLen) must block idle sleep.
  shim.rxFramer.evFlush = true;
  assert(shim.hasDrainableRx() && shim.hasPendingWork());
  shim.rxFramer.evFlush = false;
  assert(!shim.hasPendingWork());
  shim.advRandFlushLen = 8u;
  assert(shim.hasDrainableRx() && shim.hasReadyWork() && shim.hasPendingWork());
  shim.advRandFlushLen = 0u;
  assert(!shim.hasPendingWork());
}

static void testPlacementNewAndPassiveBle50()
{
  // Poison raw storage with 0xa5 before placement ::new to verify value-initialization clears
  // every member (including cumulative counters untouched by resetController() and non-zero
  // default initializers such as pendingSetRandQ[i].handle = 0xffu) without relying on zero-fill.
  alignas(ErhaiBtHciShim) uint8_t storage[sizeof(ErhaiBtHciShim)];
  std::memset(storage, 0xa5, sizeof(storage));
  ErhaiBtHciShim *shim = ::new (static_cast<void *>(storage)) ErhaiBtHciShim();

  assert(!shim->txPending() && shim->rxAvailable() == 0u);
  assert(shim->rxFramer.pos == 0u && shim->rxFramer.total == 0u);
  assert(!shim->sawLeMaskThisFrame && !shim->hasRandomAddress && !shim->hasLeFeatures);
  assert(shim->scoMtu == 0u && shim->advSetRandomMask == 0u && shim->leHandleCount == 0u);
  assert(shim->leMaskCount == 0u && shim->leMaskPatched == 0u && shim->vscCount == 0u &&
         shim->leAclPbFixed == 0u && shim->leReadySynth == 0u && shim->advRandReplayed == 0u);
  for (size_t i = 0; i < ErhaiBtHciShim::kPendingAdvQueueCap; ++i)
    assert(shim->pendingSetRandQ[i].handle == 0xffu);
  shim->resetController();

  const uint8_t wcnLeFeatEv[15] = {
      0x04, 0x0e, 0x0c, 0x01, 0x03, 0x20, 0x00,
      0x3f, 0x01, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00,
  };
  shim->forwardRealRx(wcnLeFeatEv, sizeof(wcnLeFeatEv), [](const uint8_t *, size_t n) { return n; });

  // Passive BLE 5.0 peer with DLE=1, 2M PHY=0 (e.g. BLE HID keyboard): emits only 0x3e/0x07 (14 B).
  const uint8_t enhConn02[] = {
      0x04, 0x3e, 0x1f, 0x0a, 0x00, 0x02, 0x00, 0x00,
      0x00, 1, 2, 3, 4, 5, 6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0c, 0x00, 0x00, 0x00, 0x24, 0x00, 0x00,
  };
  const uint8_t remFeat02[] = {
      0x04, 0x3e, 0x0c, 0x04, 0x00, 0x02, 0x00,
      0x7d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  };
  const std::vector<uint8_t> expDle02 = {
      0x04, 0x3e, 0x0b, 0x07, 0x02, 0x00, 0x1b, 0x00, 0x48, 0x01, 0x1b, 0x00, 0x48, 0x01,
  };
  std::vector<uint8_t> out;
  auto pushOut = [&](const uint8_t *p, size_t n) {
    out.insert(out.end(), p, p + n);
    return n;
  };
  shim->forwardRealRx(enhConn02, sizeof(enhConn02), pushOut);
  assert(shim->isLeHandle(0x0002u));
  out.clear();
  assert(shim->forwardRealRx(remFeat02, sizeof(remFeat02), pushOut) == sizeof(remFeat02));
  assert(shim->rxAvailable() == expDle02.size() && shim->leReadySynth == 1u);
  shim->drainRx(pushOut);
  assert(out.size() == sizeof(remFeat02) + expDle02.size());
  assert(std::vector<uint8_t>(out.begin() + sizeof(remFeat02), out.end()) == expDle02);

  // Passive BLE 5.0 peer with DLE=1 and 2M PHY=1: emits both 0x3e/0x07 (14 B) and 0x3e/0x0c (9 B).
  const uint8_t enhConn03[] = {
      0x04, 0x3e, 0x1f, 0x0a, 0x00, 0x03, 0x00, 0x00,
      0x00, 2, 2, 3, 4, 5, 6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0c, 0x00, 0x00, 0x00, 0x24, 0x00, 0x00,
  };
  const uint8_t remFeat03[] = {
      0x04, 0x3e, 0x0c, 0x04, 0x00, 0x03, 0x00,
      0x7d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  };
  const std::vector<uint8_t> expDle03 = {
      0x04, 0x3e, 0x0b, 0x07, 0x03, 0x00, 0x1b, 0x00, 0x48, 0x01, 0x1b, 0x00, 0x48, 0x01,
  };
  const std::vector<uint8_t> expPhy03 = {
      0x04, 0x3e, 0x06, 0x0c, 0x00, 0x03, 0x00, 0x01, 0x01,
  };
  shim->forwardRealRx(enhConn03, sizeof(enhConn03), pushOut);
  assert(shim->isLeHandle(0x0003u));
  out.clear();
  assert(shim->forwardRealRx(remFeat03, sizeof(remFeat03), pushOut) == sizeof(remFeat03));
  assert(shim->rxAvailable() == expDle03.size() + expPhy03.size() && shim->leReadySynth == 3u);
  shim->drainRx(pushOut);
  assert(out.size() == sizeof(remFeat03) + expDle03.size() + expPhy03.size());
  assert(std::vector<uint8_t>(out.begin() + sizeof(remFeat03),
                              out.begin() + sizeof(remFeat03) + expDle03.size()) == expDle03);
  assert(std::vector<uint8_t>(out.begin() + sizeof(remFeat03) + expDle03.size(), out.end()) == expPhy03);

  shim->~ErhaiBtHciShim();
}

static void testExtAdvSetRandDeferredReplay()
{
  ErhaiBtHciShim shim;
  shim.resetController();

  // Exact Apple bluetoothd boot sequence: pre-program random addresses for handles 0, 2
  // via 0x2035 BEFORE any 0x207f (v2) creates the advertising sets, then create handle 2 with
  // 0x207f (27 B, own_addr_type=0x01), followed by queued 0x2039.
  Fifo txIn;
  txIn.push({0x01, 0x35, 0x20, 0x07, 0x00, 0xc2, 0x11, 0x22, 0x33, 0x44, 0x01});
  txIn.push({0x01, 0x35, 0x20, 0x07, 0x02, 0xc2, 0x11, 0x22, 0x33, 0x44, 0x02});
  std::vector<uint8_t> v2Set2 = {0x01, 0x7f, 0x20, 0x1b};
  v2Set2.resize(4 + 27, 0x00);
  v2Set2[4 + 0] = 0x02;   // handle 2
  v2Set2[4 + 10] = 0x01;  // own_addr_type = random
  txIn.push(v2Set2.data(), v2Set2.size());
  txIn.push({0x01, 0x39, 0x20, 0x06, 0x01, 0x01, 0x02, 0x00, 0x00, 0x00});  // queued 0x2039 must wait!

  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;
  drainAllTx(shim, txIn, toCtrl, toHost);
  // Both 0x2035 pre-sets answered locally; only 0x207f forwarded; 0x2039 held while advRandTrans != Idle.
  assert(toHost.size() == 14u);
  assert(toCtrl.size() == 1u && toCtrl[0] == v2Set2);
  assert(shim.txPending());
  toHost.clear();
  toCtrl.clear();

  // Interleaved ExtAdvReport + 0x207f Command Complete (Selected_Tx_Power=0x04), 1 byte at a time
  // with 1-byte backpressure.
  const std::vector<uint8_t> rx1 = {
      0x04, 0x3e, 0x04, 0x0d, 0x01, 0x13, 0x00,        // interleaved ExtAdvReport
      0x04, 0x0e, 0x05, 0x01, 0x7f, 0x20, 0x00, 0x04,  // 0x207f CC (held!)
  };
  for (size_t pos = 0; pos < rx1.size();) {
    const size_t took = shim.forwardRealRx(rx1.data() + pos, 1, [&](const uint8_t *p, size_t n) -> size_t {
      if (!n) return 0;
      toHost.push_back(p[0]);
      return 1;
    });
    pos += took;
    if (!took) {
      (void)shim.forwardRealRx(rx1.data() + pos, rx1.size() - pos, [&](const uint8_t *p, size_t n) -> size_t {
        if (!n) return 0;
        toHost.push_back(p[0]);
        return 1;
      });
    }
  }
  assert(toHost.size() == 7u && toHost[1] == 0x3eu);
  assert(shim.hasReadyWork());  // synthetic 0x2035 is staged and MUST keep BT worker awake!
  assert(shim.advRandReplayed == 1u);
  toHost.clear();

  // Next TX drain emits replayed 0x2035 for handle 2 (still holding queued 0x2039!).
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u);
  assert((toCtrl[0] == std::vector<uint8_t>{0x01, 0x35, 0x20, 0x07, 0x02, 0xc2, 0x11, 0x22, 0x33, 0x44, 0x02}));
  toCtrl.clear();

  // Controller completes 0x2035 (ncmd=3) -> shim releases original 0x207f reply with ncmd=3 and tx_power=0x04.
  const uint8_t cc2035[7] = {0x04, 0x0e, 0x04, 0x03, 0x35, 0x20, 0x00};
  assert(shim.forwardRealRx(cc2035, sizeof(cc2035), [&](const uint8_t *p, size_t n) -> size_t {
    if (!n) return 0;
    toHost.push_back(p[0]);
    return 1;  // backpressure flushAdvRandHeld
  }) == 7u);
  assert(shim.hasReadyWork());
  while (shim.hasReadyWork()) {
    (void)shim.drainHeldRx([&](const uint8_t *p, size_t n) -> size_t {
      if (!n) return 0;
      toHost.push_back(p[0]);
      return 1;
    });
  }
  assert((toHost == std::vector<uint8_t>{0x04, 0x0e, 0x05, 0x03, 0x7f, 0x20, 0x00, 0x04}));
  toHost.clear();

  // Queued 0x2039 now flows cleanly, and subsequent 0x2035 rotation on created handle 2 forwards directly!
  txIn.push({0x01, 0x35, 0x20, 0x07, 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x5f});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toHost.empty());
  assert(toCtrl.size() == 2u);
  assert(toCtrl[0][1] == 0x39u && toCtrl[0][2] == 0x20u);
  assert((toCtrl[1] == std::vector<uint8_t>{0x01, 0x35, 0x20, 0x07, 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x5f}));
  toCtrl.clear();

  // Error path 1: 8-byte 0x207f error CC (status 0x12) -> no replay, error flushed directly to host.
  std::vector<uint8_t> v2Set0 = v2Set2;
  v2Set0[4 + 0] = 0x00;
  txIn.push(v2Set0.data(), v2Set0.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u);
  toCtrl.clear();
  const uint8_t cc207fErr[8] = {0x04, 0x0e, 0x05, 0x01, 0x7f, 0x20, 0x12, 0x00};
  assert(shim.forwardRealRx(cc207fErr, sizeof(cc207fErr), [&](const uint8_t *p, size_t n) {
    toHost.insert(toHost.end(), p, p + n);
    return n;
  }) == 8u);
  assert((toHost == std::vector<uint8_t>(cc207fErr, cc207fErr + 8)));
  assert(shim.advRandReplayed == 1u);
  assert(!shim.txPending());
  toHost.clear();

  // Error path 2: 7-byte Unknown HCI Command CC (plen=4, status=0x01) for 0x207f must not deadlock TX.
  txIn.push(v2Set0.data(), v2Set0.size());
  txIn.push({0x01, 0x03, 0x0c, 0x00});  // queued HCI_Reset must unblock after 7-byte error CC
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0] == v2Set0);
  toCtrl.clear();
  const uint8_t cc207fShortErr[7] = {0x04, 0x0e, 0x04, 0x01, 0x7f, 0x20, 0x01};
  assert(shim.forwardRealRx(cc207fShortErr, sizeof(cc207fShortErr), [&](const uint8_t *p, size_t n) {
    toHost.insert(toHost.end(), p, p + n);
    return n;
  }) == 7u);
  assert((toHost == std::vector<uint8_t>(cc207fShortErr, cc207fShortErr + 7)));
  assert(!shim.txPending());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && (toCtrl[0] == std::vector<uint8_t>{0x01, 0x03, 0x0c, 0x00}));
  toCtrl.clear();
  toHost.clear();

  // Error path 3: failed replayed 0x2035 CC must propagate error status in 0x2036 CC and not set applied mask.
  txIn.push({0x01, 0x35, 0x20, 0x07, 0x03, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66});
  std::vector<uint8_t> v1Set3(4 + 25, 0x00);
  v1Set3[0] = 0x01; v1Set3[1] = 0x36; v1Set3[2] = 0x20; v1Set3[3] = 25;
  v1Set3[4 + 0] = 0x03; v1Set3[4 + 10] = 0x01;
  txIn.push(v1Set3.data(), v1Set3.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0] == v1Set3);
  toCtrl.clear();
  toHost.clear();
  const uint8_t cc2036Ok[8] = {0x04, 0x0e, 0x05, 0x01, 0x36, 0x20, 0x00, 0x02};
  assert(shim.forwardRealRx(cc2036Ok, sizeof(cc2036Ok), [&](const uint8_t *p, size_t n) {
    toHost.insert(toHost.end(), p, p + n);
    return n;
  }) == 8u);
  assert(toHost.empty() && shim.hasTxWork());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][1] == 0x35u && toCtrl[0][4] == 0x03u);
  toCtrl.clear();
  const uint8_t cc2035Fail[7] = {0x04, 0x0e, 0x04, 0x02, 0x35, 0x20, 0x12};
  assert(shim.forwardRealRx(cc2035Fail, sizeof(cc2035Fail), [&](const uint8_t *p, size_t n) {
    toHost.insert(toHost.end(), p, p + n);
    return n;
  }) == 7u);
  assert((toHost == std::vector<uint8_t>{0x04, 0x0e, 0x05, 0x02, 0x36, 0x20, 0x12, 0x02}));
  assert((shim.advSetRandAppliedMask & (1u << 3)) == 0u);
  toHost.clear();

  // Failed 0x203c (0x0c Command Disallowed) keeps set 3 created; succeeded 0x203c clears it.
  txIn.push({0x01, 0x3c, 0x20, 0x01, 0x03});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u);
  toCtrl.clear();
  const uint8_t cc203cFail[7] = {0x04, 0x0e, 0x04, 0x01, 0x3c, 0x20, 0x0c};
  assert(shim.forwardRealRx(cc203cFail, sizeof(cc203cFail), [](const uint8_t *, size_t n) { return n; }) == 7u);
  assert((shim.advSetCreatedMask & (1u << 3)) != 0u);
  txIn.push({0x01, 0x3c, 0x20, 0x01, 0x03});
  drainAllTx(shim, txIn, toCtrl, toHost);
  toCtrl.clear();
  const uint8_t cc203cOk[7] = {0x04, 0x0e, 0x04, 0x01, 0x3c, 0x20, 0x00};
  assert(shim.forwardRealRx(cc203cOk, sizeof(cc203cOk), [](const uint8_t *, size_t n) { return n; }) == 7u);
  assert((shim.advSetCreatedMask & (1u << 3)) == 0u);

  // Spec-compliant 0x2036 with only 0x2005 (no prior 0x2035 for handle 4) must not trigger unsolicited replay.
  txIn.push({0x01, 0x05, 0x20, 0x06, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xc0});
  std::vector<uint8_t> v1Set4 = v1Set3;
  v1Set4[4 + 0] = 0x04;
  txIn.push(v1Set4.data(), v1Set4.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 2u);
  toCtrl.clear();
  const uint64_t replaysBefore = shim.advRandReplayed;
  assert(shim.forwardRealRx(cc2036Ok, sizeof(cc2036Ok), [&](const uint8_t *p, size_t n) {
    toHost.insert(toHost.end(), p, p + n);
    return n;
  }) == 8u);
  assert(shim.advRandReplayed == replaysBefore);
  assert(toHost.size() == 8u && !shim.txPending());
  toHost.clear();

  // resetSession() mid-hold must advance rxFramer so the remainder of the interrupted packet stays framed.
  txIn.push(v1Set4.data(), v1Set4.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  toCtrl.clear();
  // Feed first 4 bytes of an 8-byte CC into advRandHold, then close session (resetSession).
  assert(shim.forwardRealRx(cc2036Ok, 4u, [](const uint8_t *, size_t n) { return n; }) == 4u);
  shim.resetSession();
  assert(shim.rxFramer.pos == 4u && shim.rxFramer.total == 8u);
  // Remaining 4 bytes of interrupted CC + fresh valid 7-byte CC must stay framed cleanly.
  uint8_t tailAndNext[11] = {
      cc2036Ok[4], cc2036Ok[5], cc2036Ok[6], cc2036Ok[7],
      0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00,
  };
  assert(shim.forwardRealRx(tailAndNext, sizeof(tailAndNext), [&](const uint8_t *p, size_t n) {
    toHost.insert(toHost.end(), p, p + n);
    return n;
  }) == sizeof(tailAndNext));
  assert(shim.rxFramer.pos == 0u);
  toHost.clear();

  // Command Status (0x04 0x0f) for awaited AdvRandTrans (0x2036) or ScanTrans (0x2041) must clear
  // transaction state instead of wedging TX, and failed 0x2035 on a created set must not mutate masks.
  std::vector<uint8_t> v1Set5 = v1Set3;
  v1Set5[4 + 0] = 0x05;
  txIn.push(v1Set5.data(), v1Set5.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && shim.txPending());
  toCtrl.clear();
  const uint8_t cs2036Err[7] = {0x04, 0x0f, 0x04, 0x01, 0x01, 0x36, 0x20};
  assert(shim.forwardRealRx(cs2036Err, sizeof(cs2036Err), [&](const uint8_t *p, size_t n) {
    toHost.insert(toHost.end(), p, p + n);
    return n;
  }) == sizeof(cs2036Err));
  assert(!shim.txPending() && toHost.size() == sizeof(cs2036Err));
  toHost.clear();

  // Created set 5: failed 0x2035 must not set advSetRandomMask / advSetRandCachedMask / advSetRandAppliedMask.
  txIn.push(v1Set5.data(), v1Set5.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  toCtrl.clear();
  assert(shim.forwardRealRx(cc2036Ok, sizeof(cc2036Ok), [](const uint8_t *, size_t n) { return n; }) == 8u);
  assert((shim.advSetCreatedMask & (1u << 5)) != 0u);
  txIn.push({0x01, 0x35, 0x20, 0x07, 0x05, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xc5});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u);
  toCtrl.clear();
  const uint8_t cc2035Err[7] = {0x04, 0x0e, 0x04, 0x01, 0x35, 0x20, 0x12};
  assert(shim.forwardRealRx(cc2035Err, sizeof(cc2035Err), [](const uint8_t *, size_t n) { return n; }) == 7u);
  assert((shim.advSetRandomMask & (uint64_t(1) << 5)) == 0u);
  assert((shim.advSetRandCachedMask & (1u << 5)) == 0u);
  assert((shim.advSetRandAppliedMask & (1u << 5)) == 0u);

  // Command Status (0x04 0x0f) for awaited ScanTrans (0x2041) must complete SRS scan with error status.
  const uint8_t srsScan[15] = {0x01, 0xd0, 0xfd, 0x0b, 0x04, 0x01, 0x01, 0x01, 0x01, 0x00,
                               0x00, 0x20, 0x00, 0x10, 0x00};
  txIn.push(srsScan, sizeof(srsScan));
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][1] == 0x41u && toCtrl[0][2] == 0x20u);
  toCtrl.clear();
  const uint8_t cs2041Err[7] = {0x04, 0x0f, 0x04, 0x0c, 0x01, 0x41, 0x20};
  assert(shim.forwardRealRx(cs2041Err, sizeof(cs2041Err), [](const uint8_t *, size_t n) { return n; }) == 7u);
  assert(!shim.txPending());
  shim.drainRx([&](const uint8_t *p, size_t n) {
    toHost.insert(toHost.end(), p, p + n);
    return n;
  });
  assert(toHost.size() == 9u && toHost[4] == 0xd0u && toHost[5] == 0xfdu && toHost[6] == 0x0cu);
  toHost.clear();

  // Pipelined 0x2035 / 0x203c on created sets (FIFO order) and Command Status (0x0f) rejection.
  std::vector<uint8_t> v1Set6 = v1Set3;
  v1Set6[4 + 0] = 0x06;
  txIn.push(v1Set6.data(), v1Set6.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  toCtrl.clear();
  assert(shim.forwardRealRx(cc2036Ok, sizeof(cc2036Ok), [](const uint8_t *, size_t n) { return n; }) == 8u);
  assert((shim.advSetCreatedMask & (1u << 5)) != 0u && (shim.advSetCreatedMask & (1u << 6)) != 0u);

  // Pipeline two 0x2035 commands (set 5 then set 6); first succeeds, second fails with Command Status 0x0f.
  txIn.push({0x01, 0x35, 0x20, 0x07, 0x05, 0xc2, 0x00, 0x00, 0x00, 0x05, 0x55});
  txIn.push({0x01, 0x35, 0x20, 0x07, 0x06, 0xc2, 0x00, 0x00, 0x00, 0x06, 0x66});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 2u);
  toCtrl.clear();
  const uint8_t cc2035Ok2[7] = {0x04, 0x0e, 0x04, 0x02, 0x35, 0x20, 0x00};
  const uint8_t cs2035Err[7] = {0x04, 0x0f, 0x04, 0x12, 0x02, 0x35, 0x20};
  assert(shim.forwardRealRx(cc2035Ok2, sizeof(cc2035Ok2), [](const uint8_t *, size_t n) { return n; }) == 7u);
  assert(shim.forwardRealRx(cs2035Err, sizeof(cs2035Err), [](const uint8_t *, size_t n) { return n; }) == 7u);
  assert((shim.advSetRandAppliedMask & (1u << 5)) != 0u && shim.advSetRandAddr[5][5] == 0x55u);
  assert((shim.advSetRandAppliedMask & (1u << 6)) == 0u && (shim.advSetRandCachedMask & (1u << 6)) == 0u);
  assert(shim.pendingSetRandCount == 0u);

  // Pipelined out-of-range 0x2035(h=20) + created 0x2035(h=5): h=20 pushes a sentinel slot without
  // mutating advSetRandomMask, so its 0x42 CC pops only the sentinel and h=5 commits cleanly on status=0.
  txIn.push({0x01, 0x35, 0x20, 0x07, 0x14, 0xc2, 0xaa, 0xbb, 0xcc, 0xdd, 0xee});
  txIn.push({0x01, 0x35, 0x20, 0x07, 0x05, 0xc2, 0x00, 0x00, 0x00, 0x05, 0x77});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 2u && shim.pendingSetRandCount == 2u);
  assert((shim.advSetRandomMask & (uint64_t(1) << 20)) == 0u);
  toCtrl.clear();
  const uint8_t cc2035Unknown[7] = {0x04, 0x0e, 0x04, 0x01, 0x35, 0x20, 0x42};
  assert(shim.forwardRealRx(cc2035Unknown, sizeof(cc2035Unknown), [](const uint8_t *, size_t n) { return n; }) == 7u);
  assert(shim.pendingSetRandCount == 1u && (shim.advSetRandomMask & (uint64_t(1) << 20)) == 0u);
  assert(shim.forwardRealRx(cc2035Ok2, sizeof(cc2035Ok2), [](const uint8_t *, size_t n) { return n; }) == 7u);
  assert(shim.pendingSetRandCount == 0u && shim.advSetRandAddr[5][5] == 0x77u);
  assert((shim.advSetRandAppliedMask & (1u << 5)) != 0u);

  // Pipeline two 0x203c removals (set 5 then set 6); first fails via Command Status 0x0f, second succeeds via CC.
  txIn.push({0x01, 0x3c, 0x20, 0x01, 0x05});
  txIn.push({0x01, 0x3c, 0x20, 0x01, 0x06});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 2u);
  toCtrl.clear();
  const uint8_t cs203cErr[7] = {0x04, 0x0f, 0x04, 0x0c, 0x02, 0x3c, 0x20};
  assert(shim.forwardRealRx(cs203cErr, sizeof(cs203cErr), [](const uint8_t *, size_t n) { return n; }) == 7u);
  assert(shim.forwardRealRx(cc203cOk, sizeof(cc203cOk), [](const uint8_t *, size_t n) { return n; }) == 7u);
  assert((shim.advSetCreatedMask & (1u << 5)) != 0u);
  assert((shim.advSetCreatedMask & (1u << 6)) == 0u);
  assert(shim.pendingRemoveCount == 0u);

  // resetSession() preserves controller-side leScanActive (only HCI Reset 0x0c03 clears it).
  shim.leScanActive = true;
  shim.resetSession();
  assert(shim.leScanActive);
  txIn.push({0x01, 0x03, 0x0c, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(!shim.leScanActive);
  toCtrl.clear();
}

static void testContinuity0x2001And0xfc1aAndCoexScanTrans()
{
  ErhaiBtHciShim shim;
  shim.resetController();
  Fifo txIn;
  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;
  std::vector<uint8_t> rxOut;
  auto takeAll = [&](const uint8_t *p, size_t n) {
    rxOut.insert(rxOut.end(), p, p + n);
    return n;
  };

  // 1. 0xfc1a (SRS Write_BD_ADDR) returns 7-byte CC with status 0x00.
  txIn.push({0x01, 0x1a, 0xfc, 0x06, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.empty());
  assert((toHost == std::vector<uint8_t>{0x04, 0x0e, 0x04, 0x01, 0x1a, 0xfc, 0x00}));
  toHost.clear();

  // 2. 0x2001 bit 12 (LE Extended Advertising Report, 0x3e/0x0d) auto-enable:
  //    - Without Extended Advertising feature (leFeatures[1] & 0x10 == 0), bit 12 stays 0.
  const uint8_t noExtAdvFeat[15] = {
      0x04, 0x0e, 0x0c, 0x01, 0x03, 0x20, 0x00,
      0x3f, 0x01, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00,
  };
  shim.forwardRealRx(noExtAdvFeat, sizeof(noExtAdvFeat), [](const uint8_t *, size_t n) { return n; });
  txIn.push({0x01, 0x01, 0x20, 0x08, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && (toCtrl[0][4 + 1] & 0x10u) == 0u);
  toCtrl.clear();

  //    - With Extended Advertising feature (leFeatures[1] & 0x10 != 0):
  //      bit 1 set -> bit 12 ORed in; bit 1 clear -> bit 12 stays clear.
  const uint8_t extAdvFeat[15] = {
      0x04, 0x0e, 0x0c, 0x01, 0x03, 0x20, 0x00,
      0xff, 0xf9, 0x01, 0xff, 0xbe, 0x65, 0x00, 0x00,
  };
  shim.forwardRealRx(extAdvFeat, sizeof(extAdvFeat), [](const uint8_t *, size_t n) { return n; });
  txIn.push({0x01, 0x01, 0x20, 0x08, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
  txIn.push({0x01, 0x01, 0x20, 0x08, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 2u);
  assert((toCtrl[0][4 + 1] & 0x10u) == 0x10u);
  assert((toCtrl[1][4 + 1] & 0x10u) == 0x00u);
  toCtrl.clear();

  // 3. Standard 0x200c / 0x2042 track leScanActive and clamp 0x2042 params[0]>1->1, params[1]>2->1.
  //    Enabling scan via standard 0x2042 makes a subsequent 0xfdd0 emit WaitDisable (0x2042(0)) first.
  txIn.push({0x01, 0x0c, 0x20, 0x02, 0x01, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(shim.leScanActive);
  txIn.push({0x01, 0x0c, 0x20, 0x02, 0x00, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(!shim.leScanActive);
  toCtrl.clear();

  txIn.push({0x01, 0x42, 0x20, 0x06, 0x05, 0x09, 0x00, 0x00, 0x00, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][4] == 0x01u && toCtrl[0][5] == 0x01u);
  assert(shim.leScanActive && shim.coex.scanActive);
  toCtrl.clear();

  // Follow standard 0x2042(1) with 0xfdd0 scan start -> MUST emit 0x2042(0) WaitDisable first!
  const uint8_t cc2041Ok[7] = {0x04, 0x0e, 0x04, 0x01, 0x41, 0x20, 0x00};
  const uint8_t cc2042Ok[7] = {0x04, 0x0e, 0x04, 0x01, 0x42, 0x20, 0x00};
  shim.coex.setWifiCoex(true);
  shim.forceLeScanDedup = true;
  // Interval=0x0030 (48), window=0x0030 (48), active scan, dup=0.
  txIn.push({0x01, 0xd0, 0xfd, 0x0b, 0x04, 0x01, 0x01, 0x00, 0x01, 0x00, 0x00, 0x30, 0x00, 0x30, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][1] == 0x42u && toCtrl[0][4] == 0x00u);  // WaitDisable!
  toCtrl.clear();
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  drainAllTx(shim, txIn, toCtrl, toHost);
  // Translated 0x2041 MUST be clamped by coex (active: window 48->16, interval 48->80) and cached unclamped!
  assert(toCtrl.size() == 1u && toCtrl[0][1] == 0x41u && toCtrl[0][2] == 0x20u);
  assert(toCtrl[0][8] == 80u && toCtrl[0][9] == 0u && toCtrl[0][10] == 16u && toCtrl[0][11] == 0u);
  assert(shim.coex.clamps == 1u && shim.coex.savedLen == 12u);
  assert(shim.coex.savedCmd[8] == 0x30u && shim.coex.savedCmd[10] == 0x30u);
  toCtrl.clear();
  assert(shim.forwardRealRx(cc2041Ok, sizeof(cc2041Ok), takeAll) == 7u);
  drainAllTx(shim, txIn, toCtrl, toHost);
  // Translated 0x2042(1) MUST have forceLeScanDedup applied (dup 0 -> 1) and update coex.scanActive & lastExtEnableCmd!
  assert(toCtrl.size() == 1u && toCtrl[0][1] == 0x42u && toCtrl[0][4] == 0x01u && toCtrl[0][5] == 0x01u);
  assert(shim.leScanDedupForced == 1u);
  assert(shim.coex.scanActive && shim.coex.lastExtEnableCmd[5] == 0x01u);
  toCtrl.clear();
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  assert(!shim.txPending() && shim.leScanActive && shim.coex.scanActive);
  rxOut.clear();
  shim.drainRx(takeAll);
  assert((rxOut == std::vector<uint8_t>{0x04, 0x0e, 0x06, 0x01, 0xd0, 0xfd, 0x00, 0x04, 0x01}));

  // 4. Toggle coex OFF while 0xfdd0-started scan is active -> MUST run 3-step COEX_FSM (not bare 0x2041!),
  //    restoring unclamped 0x2041 (48, 48) and re-enabling with dedup=1.
  shim.coex.setWifiCoex(false);
  uint8_t coexCmd[sm8750bt::kCoexSavedCmdMax] = {};
  assert(shim.coex.buildPendingUpdate(coexCmd, sizeof(coexCmd)) == 10u);
  assert(coexCmd[1] == 0x42u && coexCmd[4] == 0x00u);  // step 1: disable
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  assert(shim.coex.buildPendingUpdate(coexCmd, sizeof(coexCmd)) == 12u);
  assert(coexCmd[1] == 0x41u && coexCmd[8] == 0x30u && coexCmd[10] == 0x30u);  // step 2: unclamped params
  assert(shim.forwardRealRx(cc2041Ok, sizeof(cc2041Ok), takeAll) == 7u);
  assert(shim.coex.buildPendingUpdate(coexCmd, sizeof(coexCmd)) == 10u);
  assert(coexCmd[1] == 0x42u && coexCmd[4] == 0x01u && coexCmd[5] == 0x01u);  // step 3: resume with dedup=1
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  assert(shim.coex.fsm == sm8750bt::kCoexFsmIdle && !shim.coex.updatePending);

  // 5. 2nd power-on bug repro: standard 0x2041 + 0xfe29(enable=1, dup=0) while coex=false.
  //    Must set coex.scanActive=true and apply forceLeScanDedup; toggling coex ON must use 3-step FSM!
  shim.resetController();
  shim.coex.setWifiCoex(false);
  shim.forceLeScanDedup = true;
  txIn.push({0x01, 0x41, 0x20, 0x08, 0x00, 0x00, 0x01, 0x01, 0x30, 0x00, 0x30, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && !shim.coex.scanActive);
  toCtrl.clear();
  txIn.push({0x01, 0x29, 0xfe, 0x09, 0x43, 0x02, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][1] == 0x42u && toCtrl[0][4] == 0x01u && toCtrl[0][5] == 0x01u);
  assert(shim.leScanDedupForced == 2u && shim.coex.scanActive);
  toCtrl.clear();
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  shim.drainRx([](const uint8_t *, size_t n) { return n; });
  shim.coex.setWifiCoex(true);
  assert(shim.coex.updatePending && shim.coex.fsm == sm8750bt::kCoexFsmSendDisable);
  assert(shim.coex.buildPendingUpdate(coexCmd, sizeof(coexCmd)) == 10u && coexCmd[1] == 0x42u && coexCmd[4] == 0x00u);
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  assert(shim.coex.buildPendingUpdate(coexCmd, sizeof(coexCmd)) == 12u && coexCmd[1] == 0x41u &&
         coexCmd[8] == 80u && coexCmd[10] == 16u);
  assert(shim.forwardRealRx(cc2041Ok, sizeof(cc2041Ok), takeAll) == 7u);
  assert(shim.coex.buildPendingUpdate(coexCmd, sizeof(coexCmd)) == 10u && coexCmd[1] == 0x42u && coexCmd[4] == 0x01u);
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);

  // 6. Mid-scanTrans setWifiCoex(true) upgrades kCoexFsmSendParams -> kCoexFsmSendDisable once 0x2042(1) runs.
  shim.resetController();
  shim.coex.setWifiCoex(false);
  shim.forceLeScanDedup = false;
  txIn.push({0x01, 0xd0, 0xfd, 0x0b, 0x04, 0x01, 0x01, 0x00, 0x01, 0x00, 0x00, 0x30, 0x00, 0x30, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][1] == 0x41u && shim.txPending());
  toCtrl.clear();
  // Wi-Fi turns coex ON while scanTrans is WaitParams (scanActive is still false -> fsm = SendParams).
  shim.coex.setWifiCoex(true);
  assert(shim.coex.updatePending && shim.coex.fsm == sm8750bt::kCoexFsmSendParams);
  // Complete 0x2041 -> scanTrans emits 0x2042(1), which MUST upgrade coex.fsm to SendDisable!
  assert(shim.forwardRealRx(cc2041Ok, sizeof(cc2041Ok), takeAll) == 7u);
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][1] == 0x42u && toCtrl[0][4] == 0x01u);
  assert(shim.coex.fsm == sm8750bt::kCoexFsmSendDisable && shim.coex.updatePending);
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  shim.drainRx([](const uint8_t *, size_t n) { return n; });
  assert(!shim.txPending());
  // Now coex update fires safely with 0x2042(0) disable first (never bare 0x2041 mid-scan!).
  assert(shim.coex.buildPendingUpdate(coexCmd, sizeof(coexCmd)) == 10u && coexCmd[1] == 0x42u && coexCmd[4] == 0x00u);
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);
  assert(shim.coex.buildPendingUpdate(coexCmd, sizeof(coexCmd)) == 12u && coexCmd[1] == 0x41u);
  assert(shim.forwardRealRx(cc2041Ok, sizeof(cc2041Ok), takeAll) == 7u);
  assert(shim.coex.buildPendingUpdate(coexCmd, sizeof(coexCmd)) == 10u && coexCmd[1] == 0x42u && coexCmd[4] == 0x01u);
  assert(shim.forwardRealRx(cc2042Ok, sizeof(cc2042Ok), takeAll) == 7u);

  // 7. Rejected 0xfe29(0) preserves coex.scanActive == true.
  const uint8_t cc2042Err[7] = {0x04, 0x0e, 0x04, 0x01, 0x42, 0x20, 0x0c};
  txIn.push({0x01, 0x29, 0xfe, 0x09, 0x00, 0x02, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00});
  drainAllTx(shim, txIn, toCtrl, toHost);
  toCtrl.clear();
  assert(shim.forwardRealRx(cc2042Err, sizeof(cc2042Err), takeAll) == 7u);
  shim.drainRx([](const uint8_t *, size_t n) { return n; });
  assert(shim.leScanActive && shim.coex.scanActive);

  // 8. coex.swallowOpcode mismatch inside advRandHold swallows cleanly without corrupting 0x207f transaction.
  shim.resetController();
  shim.coex.swallowOpcode = 0x200bu;
  std::vector<uint8_t> v2Set1(4 + 27, 0x00);
  v2Set1[0] = 0x01; v2Set1[1] = 0x7f; v2Set1[2] = 0x20; v2Set1[3] = 27;
  v2Set1[4 + 0] = 0x01;
  txIn.push(v2Set1.data(), v2Set1.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && shim.advRandTrans == ErhaiBtHciShim::AdvRandTrans::WaitParams);
  toCtrl.clear();
  const uint8_t coexCc[8] = {0x04, 0x0e, 0x05, 0x01, 0x0b, 0x20, 0x00, 0x99};
  const uint8_t cc207fOk[8] = {0x04, 0x0e, 0x05, 0x01, 0x7f, 0x20, 0x00, 0x04};
  const uint64_t swallowedBefore = shim.coexSwallowed;
  rxOut.clear();
  assert(shim.forwardRealRx(coexCc, sizeof(coexCc), takeAll) == sizeof(coexCc));
  assert(rxOut.empty() && shim.coex.swallowOpcode == 0u && shim.coexSwallowed == swallowedBefore + 1u);
  assert(shim.advRandTrans == ErhaiBtHciShim::AdvRandTrans::WaitParams);
  assert(shim.forwardRealRx(cc207fOk, sizeof(cc207fOk), takeAll) == sizeof(cc207fOk));
  assert((rxOut == std::vector<uint8_t>(cc207fOk, cc207fOk + 8)));
  assert(!shim.txPending() && (shim.advSetCreatedMask & (1u << 1)) != 0u);
}

static void testLeSetRandomAddressAutoInjection()
{
  ErhaiBtHciShim shim;
  shim.resetController();
  const uint8_t customSeed[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x1a};
  shim.setFallbackRandAddr(customSeed);
  assert((shim.fallbackRandAddr[5] & 0xc0u) == 0xc0u);  // static random MSB[7:6]=11

  Fifo txIn;
  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;
  auto takeAll = [&](const uint8_t *p, size_t n) -> size_t {
    toHost.insert(toHost.end(), p, p + n);
    return n;
  };

  // 1. 0x2041 (LE Set Extended Scan Parameters) with oat=0x01 auto-injects 0x2005 with fallbackRandAddr,
  //    blocks further host TX while awaiting 0x2005 CC, passes unrelated RX events cleanly, suppresses 0x2005 CC,
  //    and then forwards 0x2041 with oat=0x01 intact.
  const std::vector<uint8_t> scan41 = {0x01, 0x41, 0x20, 0x08, 0x01, 0x00, 0x01, 0x01, 0x10, 0x00, 0x10, 0x00};
  txIn.push(scan41.data(), scan41.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0].size() == 10u);
  assert(toCtrl[0][0] == 0x01u && toCtrl[0][1] == 0x05u && toCtrl[0][2] == 0x20u && toCtrl[0][3] == 0x06u);
  assert(toCtrl[0][4] == 0x11u && toCtrl[0][9] == 0xdau);
  assert(shim.suppressNext2005Cc && shim.txPending() && !shim.hasTxWork());

  // Unrelated LE Meta event arriving before 0x2005 CC must pass through intact (byte-by-byte fragmented).
  const uint8_t unrelatedEv[6] = {0x04, 0x3e, 0x03, 0x02, 0x00, 0x00};
  for (size_t i = 0; i < sizeof(unrelatedEv); ++i) {
    assert(shim.forwardRealRx(unrelatedEv + i, 1u, takeAll) == 1u);
  }
  assert(shim.drainHeldRx(takeAll));
  assert(toHost == std::vector<uint8_t>(unrelatedEv, unrelatedEv + sizeof(unrelatedEv)));
  assert(shim.suppressNext2005Cc);
  toHost.clear();

  // Deliver 0x2005 Command Complete (status=0x00) -> suppressed, hasRandomAddress=true, deferredTxReady=true.
  const uint8_t cc2005Ok[7] = {0x04, 0x0e, 0x04, 0x01, 0x05, 0x20, 0x00};
  for (size_t i = 0; i < sizeof(cc2005Ok); ++i) {
    assert(shim.forwardRealRx(cc2005Ok + i, 1u, takeAll) == 1u);
  }
  assert(toHost.empty() && !shim.suppressNext2005Cc && shim.hasRandomAddress);
  assert(shim.deferredTxReady && shim.hasTxWork() && shim.hasPendingWork());

  // Deferred 0x2041 now drains with oat=0x01 intact.
  toCtrl.clear();
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0] == scan41);
  assert(!shim.txPending());

  // Subsequent 0x2006 with oat=0x01 goes straight through without re-injecting 0x2005.
  std::vector<uint8_t> adv2006(4 + 15, 0x00);
  adv2006[0] = 0x01; adv2006[1] = 0x06; adv2006[2] = 0x20; adv2006[3] = 15;
  adv2006[4 + 5] = 0x01;
  txIn.push(adv2006.data(), adv2006.size());
  toCtrl.clear();
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0] == adv2006 && shim.randAddrInjected == 1u);

  // 2. 0xFD48 captured random address is used by subsequent auto-injected 0x2005 after HCI_Reset.
  shim.resetController();
  txIn.push({0x01, 0x48, 0xfd, 0x07, 0x01, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x0f});
  toCtrl.clear();
  toHost.clear();
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.empty() && !toHost.empty() && shim.hasMultiAdvRandomAddr);
  toHost.clear();
  std::vector<uint8_t> conn2043(4 + 10, 0x00);
  conn2043[0] = 0x01; conn2043[1] = 0x43; conn2043[2] = 0x20; conn2043[3] = 10;
  conn2043[4 + 1] = 0x03;  // RPA with random fallback
  txIn.push(conn2043.data(), conn2043.size());
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0].size() == 10u && toCtrl[0][1] == 0x05u && toCtrl[0][2] == 0x20u);
  assert(toCtrl[0][4] == 0xaau && toCtrl[0][9] == 0xcfu);  // clamped 0x0f -> 0xcf
  // Command Status error for 0x2005 falls back to Public (oat 3 -> 2).
  const uint8_t cs2005Err[7] = {0x04, 0x0f, 0x04, 0x0c, 0x01, 0x05, 0x20};
  assert(shim.forwardRealRx(cs2005Err, sizeof(cs2005Err), takeAll) == sizeof(cs2005Err));
  assert(toHost.empty() && !shim.hasRandomAddress && shim.deferredTxReady && shim.randAddrInjectFallback == 1u);
  toCtrl.clear();
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.size() == 1u && toCtrl[0][1] == 0x43u && toCtrl[0][4 + 1] == 0x02u);

  // 3. resetSession() cleanly discards in-flight 0x2005 injection state.
  txIn.push(scan41.data(), scan41.size());
  toCtrl.clear();
  drainAllTx(shim, txIn, toCtrl, toHost);
  assert(shim.suppressNext2005Cc);
  shim.resetSession();
  assert(!shim.suppressNext2005Cc && !shim.deferredTxReady && shim.deferredTxLen == 0u && !shim.txPending());
}

int main()
{
  testVscAndRxFramerAcrossSessions();
  testLeOwnAddressSanitization();
  testOversizedUnknownDropAndA2dpReassembly();
  testHfpScoVscRoutingAndFraming();
  testLeAclPacketBoundarySanitization();
  testConnectionSubratingIsNotOffered();
  testLeEventMaskAndLinkReadySynthesis();
  testShimCountersAndLeEviction();
  testLeScanDedupOverride();
  testCoexClampCacheAndEventSwallow();
  testMultiAdv0xfd48RandomAddrCaptureAndVscIntercept();
  testUnknownVscEchoAndChipId();
  testSrsAtomicScanTranslationAnd0xfe29();
  testHasPendingWorkBlocksIdleSleep();
  testPlacementNewAndPassiveBle50();
  testExtAdvSetRandDeferredReplay();
  testContinuity0x2001And0xfc1aAndCoexScanTrans();
  testLeSetRandomAddressAutoInjection();
  std::puts("hci_shim: Broadcom VSCs, SRS atomic scan translation, deferred ExtAdv rand-addr replay, 0x2005 auto-injection, continuous RX framer, LE address/mask/PB sanitization, ready events, HFP/SCO routing, coex clamp/swallow, LE dedup, oversized drop and A2DP MTU PASS");
  return 0;
}
