// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifiEthernet: the macOS side of the Wi-Fi path as settles it — **an Ethernet-like
// interface, not a Wi-Fi one**: an IOEthernetController that publishes the interface (en0 on the 27.3 line, boot 10b; en1 where
// PianoNullEthernet takes en0), built in, carrying the networks PianoWifi's level 6 scan found as the registry property
// `piano-wifi-scan`. With PianoWifi's level 8 it carries the station's frames (802.3 both ways) through PianoWifi's network
// boundary (PianoWifiNet.h): it attaches with piano_wifi_net_attach, its output goes to piano_wifi_net_send, PianoWifi's thread
// hands it the received frames and the link's state (up once the port is authorized, down when the association ends). EAPOL
// frames never come here: they are the 802.1X port's (docs §13.7).
//
// Why a separate kext: the controller needs IONetworkingFamily, and PianoWifi — which owns the chip, the rails and the DMA
// window — needs nothing of it. This one has no hardware of its own: it matches the resource `PianoWifiLink`, which PianoWifi
// publishes only when level 6 came up, so without `piano-wifi=6` (or when the level failed) macOS never sees the interface.
// It links against PianoWifi (a library dependency) for the three boundary functions. Its shape is PianoNullEthernet's, which
// is already vtable-checked in this collection (tooling/k27/kext/PianoWifiEthernet.json carries the same check).
//
// The address: the interface takes the virtual device's (PianoWifi's property `piano-wifi-mac`), which the station's frames
// carry as their source; until that is there it keeps the locally administered address below, piano's own made-up one and
// not the unit's (the unit's own is in the `persist` partition, never logged, never committed).
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOBSD.h>   // kIOBSDNameKey
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <net/kpi_interface.h>
#include <net/if.h>   // IFF_UP, IFF_RUNNING
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"   // the family's headers mix anonymous enums
#define __PRIVATE_SPI__   // the shipped family uses IONetworkController's reserved slots 2-5, as PianoNullEthernet does
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOBasicOutputQueue.h>
#pragma clang diagnostic pop
#include "PianoWifiNet.h"
#include "WifiTransferWindow.h"
#include "WifiApple80211.h"   // kSheng*: the UniXNU-sheng binding bits, read where the medium is chosen (below; the class
                              // that acts on them is included at the end of this file)
#include "WifiAssocSnapshot.h"

namespace {
constexpr UInt64 kLinkSpeed = 150 * 1000000ULL;      // what a 2.4 GHz link of this chip reaches; macOS shows it, nothing more
constexpr uint64_t kWaitNs = 2ULL * 1000 * 1000 * 1000;

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("PianoWifiEthernet: ", fmt, ap);
  va_end(ap);
}
}  // namespace

class PianoWifiEthernet : public IOEthernetController {
  OSDeclareDefaultStructors(PianoWifiEthernet)

  IOEthernetInterface *fInterface = nullptr;
  bool fTakeEn0 = false;   // piano-wifi-en0=1: take over PianoNullEthernet's built-in en0 (its address, primary)
  // Direct output callers take errno; the family queue takes an IOOutputStatus.
  bool fTxErrno = true;
  bool takeOverEn0();
  // A work loop of its own (PianoUsbNet's pattern). Boot 10g: without one the controller had its provider's (IOResources,
  // none), the family's command gate never ran, and en0 was UP and RUNNING in ifconfig while enable() was never called and
  // not one frame reached outputPacket.
  IOWorkLoop *fWorkLoop = nullptr;
  // Locally administered, "PIAN"; not the unit's own. The same as WifiHw.h kLocalMac, the virtual device's address when the
  // firmware reports none; never PianoNullEthernet's 0x01 (boot 10h: an interface with en0's address got no name of its own).
  // PianoWifi publishes the address the device really took as piano-wifi-mac, which wins.
  IOEthernetAddress fAddress = {{0x02, 0x50, 0x49, 0x41, 0x4e, 0x04}};
  bool fAttached = false;
  bool fCsumEnabled = true;   // fail-safe gated by piano-wifi-csum (default 1)
  bool fTsoEnabled = false;   // fail-safe gated by piano-wifi-tso (default 0; requires fCsumEnabled)
  static constexpr uint32_t kRxBatchFlushLimit = 64u;
  uint32_t fRxBatchCount = 0;
  UInt64 fRxBatchBytes = 0;
  UInt64 fRxBatchesFlushed = 0;
  IOBasicOutputQueue *fQueue = nullptr;   // owned by IONetworkController
  bool fQueueEnabled = false, fQueueLink = false;  // fWorkLoop only
  pianowifi::TransferWindow fTraffic;              // queue lifetime, fWorkLoop only
  uint32_t fRxSubmitted = 0;                       // submitted frames, under the client callback barrier
  enum class QueueOp : uintptr_t { enable, link, service, medium };
  static IOReturn queueWorkLoopAction(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3);
  void runQueueOp(QueueOp op, uintptr_t value = 0, uintptr_t extra = 0, void *out = nullptr);
  UInt32 sendPacket(mbuf_t packet, bool queued);
  UInt32 queuedOutput(mbuf_t packet, void *) { return sendPacket(packet, true); }
  static uint32_t queueAction(void *ctx, piano_wifi_queue_action action);
  UInt64 fTxFrames = 0, fTxDrops = 0, fRxFrames = 0, fRxDrops = 0, fLinkChanges = 0;
  // after boot 10f-c (the port open, en0 "link up", and not one frame of en0's ever handed to PianoWifi): why each output was
  // dropped, whether the stack brought the interface up at all, and the first frames each way (length, type, group bit)
  UInt64 fTxDown = 0, fTxSize = 0, fTxRefused = 0, fEnables = 0, fDisables = 0;
  int fLastRefusal = 0;
  unsigned fRxLogged = 0;
  void counters(const char *why);

  void takeScanList(IOService *wifi);
  void flushRxQueue();
  static void netInput(void *ctx, const uint8_t *frame, uint32_t length);
  static void netInputCsum(void *ctx, const uint8_t *frame, uint32_t length, uint32_t csum_valid);
  static void netLink(void *ctx, int up, const uint8_t *mac);

 protected:
  // Called after the link state and selected medium are updated. The plain
  // Ethernet personality has no additional event work; PianoWifi80211 uses
  // the hook for the sheng event pair.
  virtual void linkChanged(bool) {}
  void syncRunning(bool authorized, bool force = false);
  bool setMedium11(bool on11);
  UInt64 currentLinkSpeed() const
  {
    struct piano_wifi_assoc_snapshot snap = {};
    if (piano_wifi_assoc_snapshot(&snap) == 0 && snap.rate_mbps) return UInt64(snap.rate_mbps) * 1000000ULL;
    return kLinkSpeed;
  }

  // The link's medium, for PianoWifi80211 (the subclass included at the end of this file): the Ethernet one is always there,
  // the IEEE 802.11 one (piano-wifi-sheng bit 0x1, the UniXNU-sheng macOS fact: "the framework lists wireless interfaces by
  // this media type" — their en0's SIOCGIFMEDIA answer, ShengEthernet.cpp:271-277) beside it while the apple80211 front end
  // runs, and which of the two is the selected medium is a run-time switch (machdep.piano_wifi_sheng re-selects).
  // fMedium11On, fLinkUp and fLinkSpeed are mutated strictly on fWorkLoop; fLinkUp uses acquire/release for lockless reads.
  IONetworkMedium *fMedium = nullptr;
  IONetworkMedium *fMedium11 = nullptr;
  UInt64 fLinkSpeed = 0;
  bool fMedium11On = false, fLinkUp = false;

 protected:   // PianoWifi80211's free() reaches the chain (the medium members above too: applyMedium re-selects them)
  IOOutputQueue *createOutputQueue() override
  {
    fQueue = IOBasicOutputQueue::withTarget(this, static_cast<IOOutputAction>(&PianoWifiEthernet::queuedOutput), 0);
    return fQueue;
  }
  bool createWorkLoop() override
  {
    fWorkLoop = IOWorkLoop::workLoop();
    return fWorkLoop != nullptr;
  }
  void free() override
  {
    OSSafeReleaseNULL(fMedium);
    OSSafeReleaseNULL(fMedium11);
    OSSafeReleaseNULL(fWorkLoop);
    IOEthernetController::free();
  }

 public:
  IOWorkLoop *getWorkLoop() const override { return fWorkLoop; }
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn getHardwareAddress(IOEthernetAddress *address) override
  {
    *address = fAddress;
    return kIOReturnSuccess;
  }
  IOReturn enable(IONetworkInterface *) override
  {
    runQueueOp(QueueOp::enable, 1);
    ++fEnables;
    note("the interface is brought up (enable %llu): the stack may send now%s", fEnables, __atomic_load_n(&fLinkUp, __ATOMIC_ACQUIRE) ? "" : " (the link is down)");
    return kIOReturnSuccess;
  }
  IOReturn disable(IONetworkInterface *) override
  {
    runQueueOp(QueueOp::enable, 0);
    ++fDisables;
    note("the interface is taken down (disable %llu)", fDisables);
    return kIOReturnSuccess;
  }
  IOReturn getChecksumSupport(UInt32 *checksumMask, UInt32 checksumFamily, bool) override
  {
    if (!checksumMask) return kIOReturnBadArgument;
    if (checksumFamily != kChecksumFamilyTCPIP) {
      *checksumMask = 0;
      return kIOReturnUnsupported;
    }
    *checksumMask = fCsumEnabled ? (kChecksumIP | kChecksumTCP | kChecksumUDP | kChecksumTCPIPv6 | kChecksumUDPIPv6) : 0u;
    return kIOReturnSuccess;
  }
  UInt32 getFeatures() const override
  {
    // TSO segmentation (mbuf_get_tso_requested() / TCL TSO descriptor programming) is not
    // implemented yet; never advertise kIONetworkFeatureTSOIPv4/IPv6 to avoid >MTU drops.
    return kIONetworkFeatureNoBSDWait;
  }
  UInt32 outputPacket(mbuf_t packet, void *) override { return sendPacket(packet, false); }
  IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
  IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
  IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
};

OSDefineMetaClassAndStructors(PianoWifiEthernet, IOEthernetController)

// What level 6 found, copied onto this driver so that `ioreg -c PianoWifiEthernet` (and tooling/native/piano-wifi) finds the
// list on the interface's own driver as well as on PianoWifi. The addresses are whole, as the list a later join needs; a log
// line never carries them.
void PianoWifiEthernet::takeScanList(IOService *wifi)
{
  if (!wifi) return;
  if (OSObject *scan = wifi->copyProperty("piano-wifi-scan")) {
    setProperty("piano-wifi-scan", scan);
    if (OSArray *list = OSDynamicCast(OSArray, scan)) note("the scan list has %u network(s)", list->getCount());
    scan->release();
  }
  if (OSObject *summary = wifi->copyProperty("piano-wifi-scan-summary")) {
    setProperty("piano-wifi-scan-summary", summary);
    summary->release();
  }
  if (OSObject *mac = wifi->copyProperty("piano-wifi-mac")) {
    OSData *bytes = OSDynamicCast(OSData, mac);
    if (bytes && bytes->getLength() == sizeof fAddress.bytes) {
      memcpy(fAddress.bytes, bytes->getBytesNoCopy(), sizeof fAddress.bytes);
      note("the interface takes the virtual device's address (its first three bytes %02x:%02x:%02x)", fAddress.bytes[0],
           fAddress.bytes[1], fAddress.bytes[2]);
    }
    mac->release();
  }
}

void PianoWifiEthernet::counters(const char *why)
{
  ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
  const uint32_t flags = ifp ? uint32_t(ifnet_flags(ifp)) : 0;
  OSString *name = fInterface ? OSDynamicCast(OSString, fInterface->getProperty(kIOBSDNameKey)) : nullptr;
  note("%s: %s (%s), interface flags %#x (up %u, running %u), enables %llu; out %llu sent, dropped %llu (link down %llu, "
       "size %llu, refused %llu, last %d); family queue dropped %u; in %llu, dropped %llu",
       why, name ? name->getCStringNoCopy() : "no BSD name yet", ifp ? "attached to the network stack" : "not attached",
       flags, (flags & IFF_UP) ? 1u : 0u, (flags & IFF_RUNNING) ? 1u : 0u, fEnables, fTxFrames, fTxDrops, fTxDown, fTxSize,
       fTxRefused, fLastRefusal, fQueue ? fQueue->IOBasicOutputQueue::getDropCount() : 0, fRxFrames, fRxDrops);
}

void PianoWifiEthernet::flushRxQueue()
{
  if (!fInterface || !fRxBatchCount) return;
  const UInt32 submitted = fInterface->flushInputQueue();
  const UInt64 bytes = fRxBatchBytes;
  fRxBatchCount = 0;
  fRxBatchBytes = 0;
  if (submitted) {
    ++fRxBatchesFlushed;
    fRxSubmitted += submitted;
    if (ifnet_t ifp = fInterface->getIfnet()) {
      if (ifnet_capabilities_supported(ifp) & IFCAP_SKYWALK)
        ifnet_stat_increment_in(ifp, submitted, bytes, 0);
    }
  }
}

// A received frame, on PianoWifi's thread (serialized by gNetCallLock): queued into the family's
// input queue and submitted as a batch via flushInputQueue() at poll end (or when full / before link down).
void PianoWifiEthernet::netInput(void *ctx, const uint8_t *frame, uint32_t length)
{
  netInputCsum(ctx, frame, length, 0);
}

void PianoWifiEthernet::netInputCsum(void *ctx, const uint8_t *frame, uint32_t length, uint32_t csum_valid)
{
  auto *self = static_cast<PianoWifiEthernet *>(ctx);
  if (!self || !self->fInterface || !frame || length < 14 || length > PIANO_WIFI_NET_FRAME_MAX) return;
  mbuf_t m = self->allocatePacket(length);
  if (!m) {
    ++self->fRxDrops;
    return;
  }
  if (mbuf_copyback(m, 0, length, frame, MBUF_DONTWAIT) != 0) {
    self->freePacket(m);
    ++self->fRxDrops;
    return;
  }
  if (self->fCsumEnabled && csum_valid) {
    UInt32 validMask = 0;
    if (csum_valid & PIANO_WIFI_CSUM_IP4) validMask |= kChecksumIP;
    if (csum_valid & PIANO_WIFI_CSUM_TCP4) validMask |= kChecksumTCP;
    if (csum_valid & PIANO_WIFI_CSUM_UDP4) validMask |= kChecksumUDP;
    if (csum_valid & PIANO_WIFI_CSUM_TCP6) validMask |= kChecksumTCPIPv6;
    if (csum_valid & PIANO_WIFI_CSUM_UDP6) validMask |= kChecksumUDPIPv6;
    if (validMask) self->setChecksumResult(m, kChecksumFamilyTCPIP, validMask, validMask);
  }
  const UInt32 submitted = self->fInterface->inputPacket(m, length, IONetworkInterface::kInputOptionQueuePacket);
  if (submitted) {
    const UInt64 bytes = self->fRxBatchBytes + length;
    self->fRxBatchCount = 0;
    self->fRxBatchBytes = 0;
    ++self->fRxBatchesFlushed;
    self->fRxSubmitted += submitted;
    if (ifnet_t ifp = self->fInterface->getIfnet()) {
      if (ifnet_capabilities_supported(ifp) & IFCAP_SKYWALK)
        ifnet_stat_increment_in(ifp, submitted, bytes, 0);
    }
  } else {
    ++self->fRxBatchCount;
    self->fRxBatchBytes += length;
    if (self->fRxBatchCount >= kRxBatchFlushLimit) self->flushRxQueue();
  }
  ++self->fRxFrames;
  if (self->fRxLogged < 6) {
    ++self->fRxLogged;
    note("in: frame %llu, %u bytes, type %#06x, %s", self->fRxFrames, length, unsigned(frame[12] << 8 | frame[13]),
         (frame[0] & 1) ? "group addressed" : "to us");
  }
}

// The link's state, on PianoWifi's thread (and once from the attach).
void PianoWifiEthernet::netLink(void *ctx, int up, const uint8_t *mac)
{
  auto *self = static_cast<PianoWifiEthernet *>(ctx);
  if (!self) return;
  const bool now = up != 0;
  if (!now) self->flushRxQueue();
  // The station takes en0's address unless a join profile names one of its own (WifiProfile.h, mac=); en0 then takes the
  // station's so its frames carry the source the station joined with.
  if (mac && now && memcmp(mac, self->fAddress.bytes, sizeof self->fAddress.bytes) != 0) {
    ifnet_t ifp = self->fInterface ? self->fInterface->getIfnet() : nullptr;
    const errno_t rc = ifp ? ifnet_set_lladdr(ifp, mac, sizeof self->fAddress.bytes) : ENXIO;
    if (!rc) memcpy(self->fAddress.bytes, mac, sizeof self->fAddress.bytes);
    note("the station joined with an address of its own (a join profile names one): the interface %s (%d)",
         rc ? "cannot take it, its frames carry the wrong source" : "takes it", rc);
  }
  const UInt64 speed = now ? self->currentLinkSpeed() : 0ULL;
  bool stateChanged = false;
  self->runQueueOp(QueueOp::link, now ? 1u : 0u, uintptr_t(speed), &stateChanged);
  if (!stateChanged) {
    self->syncRunning(now);
    return;
  }
  self->syncRunning(now, true);
  self->linkChanged(now);
  note("the link is %s (PianoWifi's port %s)", now ? "up" : "down", now ? "is authorized" : "closed: the association ended");
  self->counters(now ? "at the link's up" : "at the link's down");
}

// Family enable can set RUNNING while the station is still waiting for its
// first profile. A repeated down is also meaningful after late BSD attach or
// re-enable; repair only this bit, without changing administrative IFF_UP.
void PianoWifiEthernet::syncRunning(bool authorized, bool force)
{
  ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
  if (ifp) {
    if (!force && ((ifnet_flags(ifp) & IFF_RUNNING) != 0) == authorized) return;
    ifnet_set_flags(ifp, authorized ? IFF_RUNNING : 0, IFF_RUNNING);
    const uint32_t flags = uint32_t(ifnet_flags(ifp));
    note("the authorized link set IFF_RUNNING=%u (PianoWifiBsdLinkV1 ifnet flags %#x; DHCP gate %s)", (flags & IFF_RUNNING) ? 1u : 0u, flags,
         (flags & IFF_RUNNING) ? "open" : "closed");
  }
}

bool PianoWifiEthernet::setMedium11(bool on11)
{
  bool changed = false;
  runQueueOp(QueueOp::medium, on11 ? 1u : 0u, 0, &changed);
  return changed;
}

void PianoWifiEthernet::runQueueOp(QueueOp op, uintptr_t value, uintptr_t extra, void *out)
{
  if (!fWorkLoop) return;
  fWorkLoop->runAction(&PianoWifiEthernet::queueWorkLoopAction, this,
                       reinterpret_cast<void *>(static_cast<uintptr_t>(op)), reinterpret_cast<void *>(value),
                       reinterpret_cast<void *>(extra), out);
}

// All IOBasicOutputQueue control calls (setCapacity/start/stop/flush/service) and link/medium status updates run
// under fWorkLoop per IOBasicOutputQueue.h, preventing concurrent netLink()/applyMedium() races.
IOReturn PianoWifiEthernet::queueWorkLoopAction(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3)
{
  auto *self = static_cast<PianoWifiEthernet *>(owner);
  const auto op = static_cast<QueueOp>(reinterpret_cast<uintptr_t>(arg0));
  const bool value = arg1 != nullptr;
  if (op == QueueOp::service) {
    if (self->fQueue && self->fTraffic.running) self->fQueue->IOBasicOutputQueue::service(IOBasicOutputQueue::kServiceAsync);
    return kIOReturnSuccess;
  }
  if (op == QueueOp::medium) {
    IONetworkMedium *chosen = value ? self->fMedium11 : self->fMedium;
    if (!chosen || !self->fMedium11 || value == self->fMedium11On) return kIOReturnSuccess;
    self->fMedium11On = value;
    self->setSelectedMedium(chosen);
    const bool up = self->fLinkUp;
    self->setLinkStatus(up ? (kIONetworkLinkValid | kIONetworkLinkActive) : kIONetworkLinkValid, chosen,
                        up ? self->fLinkSpeed : 0);
    if (arg3) *static_cast<bool *>(arg3) = true;
    return kIOReturnSuccess;
  }
  if (op == QueueOp::link) self->fQueueLink = value;
  else self->fQueueEnabled = value;
  const bool run = self->fQueueEnabled && self->fQueueLink;
  if (auto *queue = self->fQueue) {
    constexpr const char *property = "muyu-wifi-transfer";
    self->fTraffic.reconcile(run,
      [queue](bool on) { return queue->IOBasicOutputQueue::setCapacity(on ? PIANO_WIFI_NET_QUEUE_SLOTS : 0); },
      [queue] { return queue->IOBasicOutputQueue::start(); },
      [queue] {
        queue->IOBasicOutputQueue::stop();  // waits for an in-flight output callback
        queue->IOBasicOutputQueue::flush();
      },
      [self] { self->removeProperty(property); },
      [self](uint64_t epoch) {
        if (!self->fInterface) return;
        // One record, published only on a successful start. Registry
        // entry IDs identify objects in this boot, not the network.
        char text[128];
        const int n = snprintf(text, sizeof text, "v=1 controller=%llu interface=%llu epoch=%llu",
                               (unsigned long long)self->getRegistryEntryID(),
                               (unsigned long long)self->fInterface->getRegistryEntryID(),
                               (unsigned long long)epoch);
        if (n > 0 && size_t(n) < sizeof text) self->setProperty(property, text);
      });
  }
  if (op == QueueOp::link) {
    const UInt64 speed = value ? UInt64(reinterpret_cast<uintptr_t>(arg2)) : 0ULL;
    const bool linkChanged = value != self->fLinkUp;
    const bool speedChanged = value && speed != self->fLinkSpeed;
    if (linkChanged || speedChanged) {
      __atomic_store_n(&self->fLinkUp, value, __ATOMIC_RELEASE);
      self->fLinkSpeed = speed;
      if (linkChanged) ++self->fLinkChanges;
      IONetworkMedium *medium = (self->fMedium11On && self->fMedium11) ? self->fMedium11 : self->fMedium;
      self->setLinkStatus(value ? (kIONetworkLinkValid | kIONetworkLinkActive) : kIONetworkLinkValid, medium, speed);
    }
    if (arg3) *static_cast<bool *>(arg3) = linkChanged;
  }
  return kIOReturnSuccess;
}

UInt32 PianoWifiEthernet::sendPacket(mbuf_t packet, bool queued)
{
  const size_t length = mbuf_pkthdr_len(packet);
  uint32_t csumFlags = 0;
  if (fCsumEnabled && length >= 14 && length <= PIANO_WIFI_NET_FRAME_MAX) {
    mbuf_csum_request_flags_t req = 0;
    u_int32_t val = 0;
    if (mbuf_get_csum_requested(packet, &req, &val) == 0) {
      if (req & MBUF_CSUM_REQ_IP) csumFlags |= PIANO_WIFI_CSUM_IP4;
      if (req & MBUF_CSUM_REQ_TCP) csumFlags |= PIANO_WIFI_CSUM_TCP4;
      if (req & MBUF_CSUM_REQ_UDP) csumFlags |= PIANO_WIFI_CSUM_UDP4;
      if (req & MBUF_CSUM_REQ_TCPIPV6) csumFlags |= PIANO_WIFI_CSUM_TCP6;
      if (req & MBUF_CSUM_REQ_UDPIPV6) csumFlags |= PIANO_WIFI_CSUM_UDP6;
    }
  }
  const int rc = length <= PIANO_WIFI_NET_FRAME_MAX
                   ? piano_wifi_net_send_mbuf_csum(this, packet, uint32_t(length), queued, csumFlags)
                   : EMSGSIZE;
  if (queued && rc == EAGAIN) return kIOReturnOutputStall;  // only the family owns this mbuf
  freePacket(packet);
  if (!rc) {
    if (ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr) {
      if (ifnet_capabilities_supported(ifp) & IFCAP_SKYWALK)
        ifnet_stat_increment_out(ifp, 1, length, 0);
    }
    ++fTxFrames;
    return kIOReturnOutputSuccess;
  }
  ++fTxDrops;
  if (rc == ENETDOWN) ++fTxDown;
  else if (rc == EMSGSIZE) ++fTxSize;
  else ++fTxRefused;
  fLastRefusal = rc;
  return !queued && fTxErrno ? UInt32(rc) : kIOReturnOutputDropped;
}

uint32_t PianoWifiEthernet::queueAction(void *ctx, piano_wifi_queue_action action)
{
  auto *self = static_cast<PianoWifiEthernet *>(ctx);
  switch (action) {
  case PIANO_WIFI_TX_RESUME:
    self->runQueueOp(QueueOp::service);
    return 0;
  case PIANO_WIFI_TX_DROP_COUNT:
    return self->fQueue ? self->fQueue->IOBasicOutputQueue::getDropCount() : 0;
  case PIANO_WIFI_RX_FLUSH:
    self->flushRxQueue();
    return 0;
  case PIANO_WIFI_RX_SUBMITTED_COUNT:
    return self->fRxSubmitted;
  case PIANO_WIFI_RX_DROP_COUNT:
    return uint32_t(self->fRxDrops);
  }
  return 0;
}

// piano-wifi-en0=1: the Wi-Fi interface becomes the built-in en0. PianoNullEthernet publishes en0 at boot (TimeSync takes
// its clock identifier from a built-in interface's address once, at its start, and WindowServer waits for that); once level
// 6 is up and this driver starts, PianoNullEthernet is terminated, its interface leaves the network stack, and this one
// registers with the same address (/chosen/mac-address-wifi0, the tablet's own, else 02:50:49:41:4e:01; PianoWifi gives the
// firmware's virtual device that address and publishes it as piano-wifi-mac, which this driver takes), built
// in and primary — so configd's saved naming gives it en0 again. Off by default: the interface takes its own address and the
// next free unit (boot 10i). Returns true once no interface is named en0 any more.
// The stack's own view of en0: an ifnet of that name (ifnet_find_by_name), and an interface in the registry that carries it.
static bool ifnetNamed(const char *name)
{
  ifnet_t ifp = nullptr;
  if (ifnet_find_by_name(name, &ifp) != 0 || !ifp) return false;
  ifnet_release(ifp);
  return true;
}

static bool registryNamed(const char *name)
{
  OSDictionary *named = IOService::serviceMatching("IONetworkInterface");
  OSDictionary *props = OSDictionary::withCapacity(1);
  OSString *bsd = OSString::withCString(name);
  IOService *found = nullptr;
  if (named && props && bsd) {
    props->setObject(kIOBSDNameKey, bsd);
    named->setObject(gIOPropertyMatchKey, props);
    found = IOService::copyMatchingService(named);
  }
  OSSafeReleaseNULL(named);
  OSSafeReleaseNULL(props);
  OSSafeReleaseNULL(bsd);
  if (!found) return false;
  found->release();
  return true;
}

// The null controller's own interface (its child in the service plane), retained, or null once it is gone.
static IONetworkInterface *nullInterface(IOService *null)
{
  IONetworkInterface *found = nullptr;
  if (OSIterator *children = null->getChildIterator(gIOServicePlane)) {
    while (OSObject *child = children->getNextObject()) {
      IONetworkInterface *iface = OSDynamicCast(IONetworkInterface, child);
      if (iface && !iface->isInactive()) {
        found = iface;
        found->retain();
        break;
      }
    }
    children->release();
  }
  return found;
}

bool PianoWifiEthernet::takeOverEn0()
{
  // PianoNullEthernet never calls registerService() on itself (only its interface is registered), so matching does not find
  // it (boot 10j: "no PianoNullEthernet to stand down"): it is looked for among IOResources' children by its class.
  IOService *null = nullptr;
  if (IOService *resources = IOService::getResourceService()) {
    if (OSIterator *children = resources->getChildIterator(gIOServicePlane)) {
      while (OSObject *child = children->getNextObject()) {
        IOService *svc = OSDynamicCast(IOService, child);
        if (svc && svc->getMetaClass() && strcmp(svc->getMetaClass()->getClassName(), "PianoNullEthernet") == 0) {
          null = svc;
          null->retain();
          break;
        }
      }
      children->release();
    }
  }
  if (!null) {
    note("en0: no PianoNullEthernet to stand down (ifnet en0 %s)", ifnetNamed("en0") ? "exists" : "does not exist");
    return !ifnetNamed("en0") && !registryNamed("en0");
  }
  // Before: whether the stack has named anything en0 yet (configd names the interfaces; at this point of the boot it may not
  // have), and the null's interface with its BSD name.
  IONetworkInterface *theirs = nullInterface(null);
  OSString *theirName = theirs ? OSDynamicCast(OSString, theirs->getProperty(kIOBSDNameKey)) : nullptr;
  note("en0: before the stand-down: ifnet en0 %s, an interface named en0 in the registry %s; PianoNullEthernet's interface %s%s",
       ifnetNamed("en0") ? "exists" : "does not exist", registryNamed("en0") ? "exists" : "does not exist",
       theirs ? "is there, BSD name " : "is not there", theirs ? (theirName ? theirName->getCStringNoCopy() : "none yet") : "");
  OSSafeReleaseNULL(theirs);
  // Boots 10j and 10k-en0: terminate() left en0 the null's (its interface stayed attached and named, ours never got a name).
  // The null detaches its interface itself, synchronously; terminate() is only the fallback for a null without the call.
  const OSSymbol *standDown = OSSymbol::withCString("PianoNullEthernetStandDown");
  const IOReturn rc = standDown ? null->callPlatformFunction(standDown, true, nullptr, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
  OSSafeReleaseNULL(standDown);
  note("en0: PianoNullEthernet is asked to stand down (piano-wifi-en0=1): %s (%#x)",
       rc == kIOReturnSuccess ? "its interface was detached" : "no stand-down call: the controller is terminated instead", rc);
  if (rc != kIOReturnSuccess) null->terminate();
  // Free means the stack's real state: no ifnet named en0, no interface in the registry named en0, and the null's interface
  // gone from the registry; the times at which each came are logged.
  uint64_t ifnetGoneMs = ~0ull, nameGoneMs = ~0ull, ifaceGoneMs = ~0ull;
  bool free = false;
  unsigned waited = 0;
  for (; waited <= 10000; waited += 100) {
    const bool ifnetThere = ifnetNamed("en0"), nameThere = registryNamed("en0");
    IONetworkInterface *iface = nullInterface(null);
    const bool ifaceThere = iface != nullptr;
    OSSafeReleaseNULL(iface);
    if (!ifnetThere && ifnetGoneMs == ~0ull) ifnetGoneMs = waited;
    if (!nameThere && nameGoneMs == ~0ull) nameGoneMs = waited;
    if (!ifaceThere && ifaceGoneMs == ~0ull) ifaceGoneMs = waited;
    if (!ifnetThere && !nameThere && !ifaceThere) {
      free = true;
      break;
    }
    IOSleep(100);
  }
  // The controller itself stays (without its interface): terminating it let IOResources' next matching start a new instance,
  // which took en0 again (boot 10m-en0).
  null->release();
  auto at = [](uint64_t ms) { return ms == ~0ull ? -1 : int(ms); };
  if (free)
    note("en0: free after %u ms (ifnet en0 gone at %d ms, the registry's name at %d ms, the null's interface at %d ms): this "
         "interface is registered as the primary built-in one",
         waited, at(ifnetGoneMs), at(nameGoneMs), at(ifaceGoneMs));
  else
    note("en0: still taken after 10 s (ifnet en0 %s, the registry's name %s, the null's interface %s): this interface is "
         "registered as a secondary one",
         ifnetGoneMs == ~0ull ? "still there" : "gone", nameGoneMs == ~0ull ? "still there" : "gone",
         ifaceGoneMs == ~0ull ? "still there" : "gone");
  return free;
}

bool PianoWifiEthernet::start(IOService *provider)
{
  if (!IOEthernetController::start(provider)) return false;
  if (!fQueue || getOutputQueue() != fQueue) {
    note("cannot install the family output queue");
    return false;
  }
  // piano-wifi-en0: by default at level 8 (piano-wifi=8, since boot 10o-en0) this interface takes en0 over from
  // PianoNullEthernet; the same default as PianoWifi's, whose station takes the null's address for it.
  uint32_t level = 0, takeEn0 = 0;
  if (!PE_parse_boot_argn("piano-wifi", &level, sizeof level)) level = 8;
  if (!PE_parse_boot_argn("piano-wifi-en0", &takeEn0, sizeof takeEn0)) takeEn0 = level >= 8 ? 1 : 0;
  fTakeEn0 = takeEn0 != 0;
  uint32_t txErrno = 1;
  if (!PE_parse_boot_argn("piano-wifi-txerr", &txErrno, sizeof txErrno)) txErrno = 1;
  fTxErrno = txErrno != 0;
  const uint32_t offload = piano_wifi_net_offload_flags();
  uint32_t csumArg = (offload & PIANO_WIFI_OFFLOAD_CSUM) ? 1u : 0u;
  PE_parse_boot_argn("piano-wifi-csum", &csumArg, sizeof csumArg);
  fCsumEnabled = (csumArg != 0u) && ((offload & PIANO_WIFI_OFFLOAD_CSUM) != 0u);
  uint32_t tsoArg = (offload & PIANO_WIFI_OFFLOAD_TSO) ? 1u : 0u;
  PE_parse_boot_argn("piano-wifi-tso", &tsoArg, sizeof tsoArg);
  fTsoEnabled = false;
  if (tsoArg) note("offload: piano-wifi-tso=%u ignored (unsupported until TSO TX segmentation exists)", tsoArg);
  note("offload: csum=%u tso=%u batch-rx=1 (limit %u)", unsigned(fCsumEnabled), unsigned(fTsoEnabled), kRxBatchFlushLimit);
  // PianoWifi is the service that published the resource this driver matched: its properties are the scan's.
  OSDictionary *matching = IOService::serviceMatching("PianoWifi");
  IOService *wifi = matching ? IOService::waitForMatchingService(matching, kWaitNs) : nullptr;
  OSSafeReleaseNULL(matching);
  takeScanList(wifi);
  OSSafeReleaseNULL(wifi);

  // The medium: Ethernet auto full duplex (what the interface has been until now), and — while the apple80211 front end runs
  // — an IEEE 802.11 auto one beside it, the UniXNU-sheng macOS-verified form (their en0's SIOCGIFMEDIA answer; the family
  // answers that ioctl from this dictionary, ShengEthernet.cpp:271-277). piano-wifi-sheng bit 0x1 selects the 802.11 one from
  // the start; both stay published either way, so the run-time switch (machdep.piano_wifi_sheng, PianoWifi80211::applyMedium)
  // only re-selects, never re-publishes.
  uint32_t apple80211On = 1, sheng = pianowifi::a80211::kShengDailyDefault;
  PE_parse_boot_argn("piano-wifi-apple80211", &apple80211On, sizeof apple80211On);
  PE_parse_boot_argn("piano-wifi-sheng", &sheng, sizeof sheng);
  OSDictionary *media = OSDictionary::withCapacity(2);
  IONetworkMedium *medium = IONetworkMedium::medium(IOMediumType(kIOMediumEthernetAuto) | IOMediumType(kIOMediumOptionFullDuplex),
                                                    kLinkSpeed);
  if (apple80211On && media && medium) {
    if (IONetworkMedium *medium11 = IONetworkMedium::medium(IOMediumType(kIOMediumIEEE80211Auto), kLinkSpeed)) {
      if (IONetworkMedium::addMedium(media, medium11)) fMedium11 = medium11;
      else medium11->release();
    }
  }
  if (!media || !medium || !IONetworkMedium::addMedium(media, medium) || !publishMediumDictionary(media)) {
    OSSafeReleaseNULL(media);
    OSSafeReleaseNULL(medium);
    OSSafeReleaseNULL(fMedium11);
    note("cannot publish the medium");
    return false;
  }
  media->release();
  fMedium = medium;   // kept for the link's changes (released in stop)
  fMedium11On = apple80211On != 0 && (sheng & pianowifi::a80211::kShengMedium) != 0 && fMedium11 != nullptr;
  IONetworkMedium *selected = fMedium11On ? fMedium11 : medium;
  setSelectedMedium(selected);
  // The interface exists and is valid, but there is no link until PianoWifi's port is authorized.
  setLinkStatus(kIONetworkLinkValid, selected, 0);
  if (fMedium11)
    note("the medium dictionary carries an IEEE 802.11 auto medium beside the Ethernet one (piano-wifi-apple80211): %s is "
         "selected (piano-wifi-sheng bit 0x1, machdep.piano_wifi_sheng re-selects at run time)",
         fMedium11On ? "the 802.11 one" : "the Ethernet one");
  if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&fInterface), false)) {
    OSSafeReleaseNULL(fMedium);
    OSSafeReleaseNULL(fMedium11);
    note("cannot attach the interface");
    return false;
  }
  fInterface->setProperty(kIOBuiltin, true);
  // PianoNullEthernet keeps the primary built-in en0 (TimeSync), unless this interface takes it over (piano-wifi-en0=1).
  const bool en0Free = fTakeEn0 && takeOverEn0();
  fInterface->setProperty(kIOPrimaryInterface, en0Free);
  // InterfaceNamer normally assigns a missing interface only after the registry becomes quiet.  The
  // IO80211Interface identity A/B makes that wait observable because its namer path opens IONetworkStack
  // and waits for the interface identity before declaring quiet.  The sheng port's verified path avoids
  // the cycle by publishing the complete en0 identity before registration.  Keep this behind its own bit:
  // it is only valid for the Wi-Fi en0 hand-over, and leaves the family naming path unchanged otherwise.
  // Off by default: pre-naming the interface before IONetworkStack registers it leaves IOInterfaceState
  // stuck at 0 on macOS 27.3 (no en0 in ifconfig -l, Wi-Fi forced Off), so IONetworkStack/configd assign
  // the name; piano-wifi-en0-name=0 explicitly guards against preassignment even if kShengInterfaceName is set,
  // while piano-wifi-en0-name=1 restores explicit preassignment on a successful en0 hand-over.
  uint32_t en0Name = 0;
  const bool hasEn0NameArg = PE_parse_boot_argn("piano-wifi-en0-name", &en0Name, sizeof en0Name);
  const bool preassigned =
      en0Free && (hasEn0NameArg ? (en0Name != 0) : ((sheng & pianowifi::a80211::kShengInterfaceName) != 0));
  if (preassigned) {
    OSString *name = OSString::withCString("en0");
    OSNumber *unit = OSNumber::withNumber(0ULL, 32);
    if (name && unit) {
      fInterface->setProperty(kIOBSDNameKey, name);
      fInterface->setProperty("BSD Name", name);
      fInterface->setProperty("IOInterfaceName", name);
      fInterface->setProperty("IOInterfaceNamePrefix", "en");
      fInterface->setProperty("IOInterfaceUnit", unit);
      fInterface->setProperty(kIOBuiltin, true);
      fInterface->setProperty(kIOPrimaryInterface, true);
      note("en0: preassigned BSD/IOKit identity before registration (unit 0, prefix en, built-in primary)");
    } else {
      note("en0: cannot preassign BSD/IOKit identity (no property object)");
    }
    OSSafeReleaseNULL(name);
    OSSafeReleaseNULL(unit);
  }
  fInterface->registerService(kIOServiceSynchronous);
  // PianoWifi's network boundary: from here its thread may hand frames and the link's state to this driver.
  piano_wifi_net_client client;
  bzero(&client, sizeof client);
  client.version = PIANO_WIFI_NET_VERSION;
  client.ctx = this;
  client.input = &PianoWifiEthernet::netInput;
  client.link = &PianoWifiEthernet::netLink;
  const int rc = piano_wifi_net_attach_queue(&client, &PianoWifiEthernet::queueAction);
  fAttached = rc == 0;
  if (fAttached) piano_wifi_net_set_rx_csum(this, &PianoWifiEthernet::netInputCsum);
  // Without the preassignment bit the BSD name comes later, from configd (the counters' lines carry it): getUnitNumber() is 0
  // until then, which is why boot 10a's "en0 published" was taken for the BSD name it never had.
  note("the interface is published (MAC %02x:%02x:%02x:..:%02x, built in, %s, link down until the station's port is "
       "authorized, its own work loop %s; macOS names it); PianoWifi's data path %s; the scan list is the property "
       "piano-wifi-scan",
       fAddress.bytes[0], fAddress.bytes[1], fAddress.bytes[2], fAddress.bytes[5], en0Free ? "primary (en0 was freed)" : "not primary",
       fWorkLoop ? "running" : "MISSING",
       fAttached ? "attached" : rc == ENODEV ? "not there (below level 6)" : "refused the attach");
  return true;
}

void PianoWifiEthernet::stop(IOService *provider)
{
  if (fAttached) piano_wifi_net_detach(this);   // returns when no callback of ours runs
  fAttached = false;
  flushRxQueue();
  runQueueOp(QueueOp::link, false);
  counters("at the stop");
  if (fInterface) {
    detachInterface(fInterface);
    OSSafeReleaseNULL(fInterface);
  }
  OSSafeReleaseNULL(fMedium);
  OSSafeReleaseNULL(fMedium11);
  IOEthernetController::stop(provider);
}

// piano-wifi-apple80211=1: the same controller as a Wi-Fi interface for airportd: a
// subclass of the class above, kept in its own file and compiled in this translation unit (it needs the class's declaration).
#include "PianoWifi80211.h"
