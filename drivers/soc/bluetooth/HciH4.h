// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// HCI over a UART (H4, Bluetooth Core Specification Vol 4 Part A): the packet indicators, an encoder for commands and ACL data, and an
// incremental decoder that turns the byte stream from the controller into whole packets. Portable (host tests in tests/bt_host.cpp);
// no allocation, bounded buffers, every length checked before it is used.
//
// The Qualcomm parts add single-byte in-band sleep messages (IBS) between packets: 0xfc WAKE_ACK, 0xfd WAKE_IND, 0xfe SLEEP_IND (the
// Ubuntu piano kernel's hci_qca.c, read as the specification of the wire protocol). They are not H4 indicators, so the decoder
// reports them as such wherever a packet may start. Command packets are decoded too: the UART loopback self test sees its own.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace sm8750bt {

enum : uint8_t { kH4Command = 0x01, kH4Acl = 0x02, kH4Sco = 0x03, kH4Event = 0x04, kH4Iso = 0x05 };
enum : uint8_t { kIbsWakeAck = 0xfc, kIbsWakeInd = 0xfd, kIbsSleepInd = 0xfe };
enum : uint8_t { kEvCommandComplete = 0x0e, kEvCommandStatus = 0x0f, kEvHardwareError = 0x10, kEvVendor = 0xff };
inline bool isIbs(uint8_t b) { return b == kIbsWakeAck || b == kIbsWakeInd || b == kIbsSleepInd; }

inline uint16_t le16(const uint8_t *p) { return uint16_t(p[0] | p[1] << 8); }
inline uint32_t le32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

// An H4 command: 01, opcode (little endian), parameter length, parameters. Returns the frame's length, 0 when it does not fit.
inline size_t h4Command(uint8_t *out, size_t cap, uint16_t opcode, const uint8_t *params, uint8_t len)
{
  if (cap < size_t(4) + len || (len && !params)) return 0;
  out[0] = kH4Command;
  out[1] = uint8_t(opcode);
  out[2] = uint8_t(opcode >> 8);
  out[3] = len;
  for (uint8_t i = 0; i < len; ++i) out[4 + i] = params[i];
  return size_t(4) + len;
}
// An H4 ACL packet: 02, handle (12 bits) with packet boundary and broadcast flags (bits 15:12), length (little endian), data.
inline size_t h4Acl(uint8_t *out, size_t cap, uint16_t handle, uint8_t flags, const uint8_t *data, uint16_t len)
{
  if (cap < size_t(5) + len || handle > 0xeff || (len && !data)) return 0;
  const uint16_t h = uint16_t(handle | uint16_t(flags & 0xfu) << 12);
  out[0] = kH4Acl;
  out[1] = uint8_t(h);
  out[2] = uint8_t(h >> 8);
  out[3] = uint8_t(len);
  out[4] = uint8_t(len >> 8);
  for (uint16_t i = 0; i < len; ++i) out[5 + i] = data[i];
  return size_t(5) + len;
}

// The byte-stream decoder. feed() hands each complete packet to sink(type, packet, length), the packet being its header and
// payload without the indicator byte, and each IBS byte to sink(byte, nullptr, 0). A byte that cannot start a packet is skipped and
// counted (resynchronisation); a packet longer than the buffer is skipped whole and counted.
class H4Decoder {
 public:
  static constexpr size_t kMax = 4 + 2064;   // header (4) + full-MTU A2DP ACL (ErhaiBtHciShim::kTxBufBytes)
  struct Stats {
    uint64_t packets = 0, ibs = 0, resyncs = 0, oversized = 0, bytes = 0;
  };

  template <class Sink> size_t feed(const uint8_t *in, size_t n, Sink &&sink)
  {
    for (size_t i = 0; i < n; ++i) {
      const uint8_t b = in[i];
      ++stats_.bytes;
      if (!type_) {
        if (isIbs(b)) {
          ++stats_.ibs;
          sink(b, static_cast<const uint8_t *>(nullptr), size_t(0));
          continue;
        }
        header_ = headerLength(b);
        if (!header_) {
          ++stats_.resyncs;
          lost_ = true;
          continue;
        }
        type_ = b;
        have_ = 0;
        need_ = header_;
        skip_ = false;
        continue;
      }
      if (!skip_) buf_[have_] = b;
      ++have_;
      if (have_ < need_) continue;
      if (need_ == header_) {
        const size_t payload = payloadLength();
        need_ = header_ + payload;
        if (need_ > kMax) {
          skip_ = true;
          ++stats_.oversized;
          lost_ = true;
        }
        if (payload) continue;
      }
      if (!skip_) {
        ++stats_.packets;
        sink(type_, static_cast<const uint8_t *>(buf_), have_);
      }
      type_ = 0;
    }
    return n;
  }
  bool idle() const { return type_ == 0; }
  // A byte that starts no packet, or a length that no packet has: "a reset is needed" (Vol 4 Part A 4).
  bool lost() const { return lost_; }
  const Stats &stats() const { return stats_; }
  void reset()
  {
    type_ = 0;
    have_ = need_ = header_ = 0;
    skip_ = lost_ = false;
  }

 private:
  static size_t headerLength(uint8_t type)
  {
    switch (type) {
    case kH4Command: return 3;
    case kH4Acl: return 4;
    case kH4Sco: return 3;
    case kH4Event: return 2;
    case kH4Iso: return 4;
    default: return 0;
    }
  }
  size_t payloadLength() const
  {
    switch (type_) {
    case kH4Command: return buf_[2];
    case kH4Acl: return le16(buf_ + 2);
    case kH4Sco: return buf_[2];
    case kH4Event: return buf_[1];
    case kH4Iso: return le16(buf_ + 2) & 0x3fffu;
    default: return 0;
    }
  }
  uint8_t buf_[kMax] = {};
  uint8_t type_ = 0;
  size_t have_ = 0, need_ = 0, header_ = 0;
  bool skip_ = false, lost_ = false;
  Stats stats_;
};

// The controller says that it failed: Hardware Error (0x10), or the Qualcomm vendor crash event
// (ff .. 01 09), followed by ~1.2 MB of unframed memory dump and a reset without host state.
// 待对照 muyu 实时 FDT/厂商模块核实 (exact WCN7850 SM8635 crash dump vendor subevent format).
inline bool controllerFailed(const uint8_t *ev, size_t len)
{
  return ev && len >= 1 &&
         (ev[0] == kEvHardwareError || (ev[0] == kEvVendor && len >= 4 && ev[2] == 0x01 && ev[3] == 0x09));
}

// Runtime Qualcomm IBS state machine: tracks controller sleep/wake indications and host wake-ACK handshakes.
struct QcaIbsState {
  bool peerAsleep = false;
  bool waitingAck = false;
  uint64_t sleepInds = 0, wakeInds = 0, wakeAcksRx = 0, wakeAcksSent = 0, wakeIndsSent = 0;

  void reset()
  {
    peerAsleep = false;
    waitingAck = false;
    sleepInds = wakeInds = wakeAcksRx = wakeAcksSent = wakeIndsSent = 0;
  }

  // Updates IBS state from an inter-frame byte; returns true when the host must send kIbsWakeAck.
  bool onRxIbs(uint8_t b)
  {
    switch (b) {
    case kIbsSleepInd:
      ++sleepInds;
      peerAsleep = true;
      return false;
    case kIbsWakeInd:
      ++wakeInds;
      peerAsleep = false;
      return true;
    case kIbsWakeAck:
      ++wakeAcksRx;
      peerAsleep = false;
      waitingAck = false;
      return false;
    default: return false;
    }
  }
};

// Observes buf[start .. start + len) through dec, strips inter-frame IBS bytes in place, and returns the compacted byte count.
template <class OnPacket>
inline size_t h4ObserveStripIbs(H4Decoder &dec, QcaIbsState &ibs, uint8_t *buf, size_t start, size_t len, bool &needWakeAck,
                                OnPacket &&onPacket)
{
  needWakeAck = false;
  size_t write = start;
  for (size_t i = start; i < start + len; ++i) {
    bool strip = false;
    dec.feed(buf + i, 1, [&](uint8_t type, const uint8_t *packet, size_t bytes) {
      if (!packet) {
        if (ibs.onRxIbs(type)) needWakeAck = true;
        strip = true;
        return;
      }
      onPacket(type, packet, bytes);
    });
    if (!strip) buf[write++] = buf[i];
  }
  return write - start;
}

// Events: [code][parameter length][parameters].
struct CommandComplete {
  uint8_t ncmd = 0;
  uint16_t opcode = 0;
  const uint8_t *ret = nullptr;   // the return parameters (the first is the status of most commands)
  size_t retLen = 0;
};
inline bool parseCommandComplete(const uint8_t *ev, size_t len, CommandComplete &cc)
{
  if (len < 5 || ev[0] != kEvCommandComplete || size_t(ev[1]) + 2 != len || ev[1] < 3) return false;
  cc.ncmd = ev[2];
  cc.opcode = le16(ev + 3);
  cc.ret = ev + 5;
  cc.retLen = len - 5;
  return true;
}
struct CommandStatus {
  uint8_t status = 0, ncmd = 0;
  uint16_t opcode = 0;
};
inline bool parseCommandStatus(const uint8_t *ev, size_t len, CommandStatus &cs)
{
  if (len != 6 || ev[0] != kEvCommandStatus || ev[1] != 4) return false;
  cs.status = ev[2];
  cs.ncmd = ev[3];
  cs.opcode = le16(ev + 4);
  return true;
}

}  // namespace sm8750bt
