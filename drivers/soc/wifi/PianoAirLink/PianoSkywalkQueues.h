// SPDX-License-Identifier: BSD-2-Clause-Patent
// Four-queue / two-pool IOSkywalkEthernetInterface datapath for PianoAirLink (awdl0).
// Pinned to macOS 27.3 (26C5035r) IOSkywalkFamily exported symbols.
#pragma once

#include "PianoAirLinkState.h"

#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <stdint.h>

class PianoSkywalkEvents;
class IOEventSource;
class IOTimerEventSource;
class IOWorkLoop;
class IOSkywalkPacket;
class IOSkywalkPacketBufferPool;
class IOSkywalkPacketQueue;
class IOSkywalkRxSubmissionQueue;
class IOSkywalkTxSubmissionQueue;

class PianoSkywalkQueues {
public:
  using SendFn = int (*)(void *context, const uint8_t *frame, uint32_t length);

  static constexpr uint32_t kQueues = 4u;
  static constexpr uint32_t kFrameMax = 1600u;

  struct Statistics {
    uint32_t rxDelivered;
    uint32_t rxDropped;
    uint32_t txAccepted;
    uint32_t txCompleted;
    uint32_t txDropped;
    uint32_t txRetries;
  };

  IOReturn open(IOService *owner, IOWorkLoop *loop, SendFn send, void *context);
  IOReturn quiesce();
  IOReturn close();

  // Reverse-order enable (3 -> 2 -> 1 -> 0) and forward disable (0 -> 1 -> 2 -> 3); call on loop_.
  void enableQueues();
  void disableQueues();

  // Thread-safe RX enqueue helper (safe to invoke from PianoWifi's ladder thread).
  bool enqueueRxParts(const uint8_t dstMac[6], const uint8_t srcMac[6], uint16_t etherTypeHost,
                      const uint8_t *payload, uint32_t payloadLen);

  void registrationQueues(IOSkywalkPacketQueue *(&out)[kQueues]) const;
  IOSkywalkPacketBufferPool *txPool() const { return txPool_; }
  IOSkywalkPacketBufferPool *rxPool() const { return rxPool_; }
  Statistics statistics() const;

private:
  friend class PianoSkywalkEvents;

  // Queue/pool sizes sized to match IOSkywalkEthernetInterface AWDL bursts (MTU 1500 <= 2048 B buffer,
  // 4 KiB page segments, 128-entry ring depth matching WifiAwdlBridge::kAwdlDataQueueCap, 64-frame drain batch).
  static constexpr uint32_t kDepth = 128u;
  static constexpr uint32_t kRxDepth = 256u;
  static constexpr uint32_t kCapacity = 2048u;
  static constexpr uint32_t kTxPoolCount = 1024u;
  static constexpr uint32_t kRxPoolCount = 256u;
  static constexpr uint32_t kSegmentSize = 4096u;
  static constexpr uint32_t kDrainBatch = 64u;

  struct Frame {
    uint16_t length;
    uint8_t bytes[kFrameMax];
  };

  static uint32_t submit(OSObject *target, IOSkywalkTxSubmissionQueue *queue,
                         IOSkywalkPacket *const *packets, uint32_t count, void *context);
  static uint32_t receiveBuffers(OSObject *target, IOSkywalkRxSubmissionQueue *queue,
                                 IOSkywalkPacket *const *packets, uint32_t count, void *context);

  bool flushTransmit();
  void onTxRetryTimeout();
  bool drain();
  bool completeReceive(const Frame &frame);
  void releaseResources();

  IOWorkLoop *loop_ = nullptr;
  IOEventSource *queues_[kQueues]{};
  uint32_t added_ = 0u;
  IOSkywalkPacketBufferPool *txPool_ = nullptr;
  IOSkywalkPacketBufferPool *rxPool_ = nullptr;
  PianoSkywalkEvents *events_ = nullptr;
  IOTimerEventSource *txRetryTimer_ = nullptr;
  bool eventsAttached_ = false;
  bool txRetryAdded_ = false;
  bool queuesEnabled_ = false;
  bool open_ = false;
  SendFn send_ = nullptr;
  void *context_ = nullptr;
  piano_airlink::BoundedBackoffRetry txRetry_{5u, 160u, 8u};
  uint32_t txRetryScheduled_ = 0u;

  IOLock *rxLock_ = nullptr;
  Frame *rx_ = nullptr;  // kRxDepth ring slots + 1 heap-resident drain scratch slot
  uint32_t rxHead_ = 0u;
  uint32_t rxCount_ = 0u;

  IOSkywalkPacket *txDone_[kDepth]{};
  uint32_t txDoneCount_ = 0u;

  uint32_t rxDelivered_ = 0u;
  uint32_t rxDropped_ = 0u;
  uint32_t txAccepted_ = 0u;
  uint32_t txCompleted_ = 0u;
  uint32_t txDropped_ = 0u;
};
