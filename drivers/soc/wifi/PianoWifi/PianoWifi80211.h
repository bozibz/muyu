// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi80211: PianoWifiEthernet as a Wi-Fi interface for airportd (, milestone M1), behind
// piano-wifi-apple80211=1 (default off: PianoWifiEthernet, the Ethernet-like path, stays the default and the control).
// Included once, at the end of PianoWifiEthernet.cpp: it derives from PianoWifiEthernet (declared there) and changes nothing of
// it — the data path, the link, the en0 hand-over and the scan list's copy are PianoWifiEthernet's own.
//
// What it adds, all of it public KPI or the families' own exported functions (no Apple class is subclassed, nothing is added to
// the collection):
//   - the identity airportd's enumeration and SystemConfiguration look for ( section
//     4): the controller's class chain carries the name IO80211Controller (a class of ours by that name, between PianoWifiEthernet
//     and this one: IO80211Family is not in our native collection, so the name is free; IOKit matching and IOObjectConformsTo
//     compare class names), the interface carries IO80211InterfaceRole = "Infrastructure", and its ifnet the Wi-Fi subfamily
//     (BSD type 6 / IFT_ETHER, family Ethernet, subfamily 3) through IONetworkInterface::setInterfaceSubType, IONetworkingFamily's
//     exported setter (not in the SDK header; 27.3 disassembly: it stores the value for attachToDataLinkLayer, which puts it in
//     ifnet_init_eparams.subfamily, only before the interface is attached);
//   - the apple80211 requests: an interface filter (iflt_attach, the BSD interface-filter KPI) whose ioctl callback answers
//     SIOCSA80211 / SIOCGA80211 before the interface's own handler (WifiApple80211.h); every other ioctl passes on, its first
//     occurrence logged;
//   - the apple80211 kernel events (power, scan, link and association transitions) with kev_post_msg, as UniXNU-sheng's WifiNet.cpp does;
//   - the controller registered (registerService) once the filter answers, so that launchd's IOKit match for airportd
//     (IOProviderClass IO80211Controller) can fire only when the requests are answered.
// One log line per distinct request (number, direction, length, result), a summary every 60 s while anything changed. Never a
// network's name or address in the log.
#pragma once
#include <IOKit/IOLocks.h>
#include <LogLine.h>
#include <MuyuConfig.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/copyio.h>   // copyin / copyout of the requesting task's buffers
#include <net/if_media.h>     // IFM_IEEE80211 / IFM_AUTO: the SIOCGIFMEDIA answer of sheng bit 0x20
#include <net/kpi_interfacefilter.h>
#include <IOKit/IOUserClient.h>
#include <sys/kern_event.h>
#include <sys/proc.h>     // proc_selfname, proc_selfpid: who asked for a scan
#include <sys/sockio.h>   // SIOCGIFMEDIA
#include <sys/sysctl.h>
#include "WifiApple80211.h"
#include "PianoWifiRadio.h"
#include "WifiScanCacheNotify.h"
#include "WifiScanPolicy.h"
#include "PianoWifiUcTransport.h"

// The KPI's private poster (Unsupported.exports): kev_msg_post refuses Apple's vendor code, which the apple80211 events carry.
extern "C" int piano_kev_post_msg(struct kev_msg *) __asm__("_kev_post_msg");
// kpi_interface.h's KERNEL_PRIVATE setter (Private.exports; com.apple.kpi.private in PianoWifiEthernet.json).
extern "C" errno_t ifnet_set_link_quality(ifnet_t interface, int quality);
// IONetworkInterface::setInterfaceSubType(unsigned int), a non-virtual member exported by the 27.3 IONetworkingFamily and absent
// from the SDK's header: called with the interface as its object (x0) and the subfamily (w1); true when it took the value
// (the interface not yet attached to the network stack).
extern "C" bool piano_netif_set_subtype(IONetworkInterface *netif, unsigned int subfamily)
    __asm__("__ZN18IONetworkInterface19setInterfaceSubTypeEj");
// The family's exported implementation, called directly like setInterfaceSubType
// above. Before BSD attachment it updates the saved flags used by ifnet_attach.
extern "C" bool piano_netif_set_flags(IONetworkInterface *netif, unsigned short flags, unsigned short clear)
    __asm__("__ZN18IONetworkInterface8setFlagsEtt");
#ifndef EJUSTRETURN
#define EJUSTRETURN (-2)   // sys/errno.h's kernel-private value: handled, the caller returns 0 and nothing after runs
#endif

class PianoWifi80211 : public PianoWifiEthernet {
  OSDeclareDefaultStructors(PianoWifi80211)

  using State = pianowifi::a80211::State;
  using Seen = pianowifi::a80211::Seen;
  static constexpr unsigned kAttachTickMs = 200, kAttachTicks = 900;   // the ifnet waited for up to 180 s
  static constexpr unsigned kScanDoneMs = 2000;   // fallback delay when answering from held scan list (sheng:
                                                  // answered at once, the daemon asks again straight away)
  static constexpr unsigned kScanPollMs = 50;     // poll interval while waiting for an on-demand firmware scan
  static constexpr unsigned kScanOnDemandMaxMs = 4000;
  static constexpr unsigned kReportMs = 60000;
  static constexpr unsigned kAssociationTickMs = 250;
  static constexpr unsigned kLqmMinIntervalMs = pianowifi::a80211::kLqmMinIntervalMs;
  static constexpr unsigned kLqmSteadyIntervalMs = pianowifi::a80211::kLqmSteadyIntervalMs;
  static constexpr unsigned kAssociateWaitMs = 8000, kAssociateWaitStepMs = 20;   // ASSOCIATE's bounded wait for an outcome
  static constexpr uint32_t kScanLinesMax = 400;   // two lines a scan: about 200 scans, the first half hour of a boot
  static constexpr const char kNativeSandboxGrantProcesses[] =
      "airportd,sharingd,wifip2pd,wifivelocityd,ControlCenter,SystemUIServer,WiFiAgent,System Settings,configd,symptomsd,"
      "nesessionmanager,UserEventAgent,AirPlayXPCHelper,rapportd,nearbyd,mDNSResponder,identityservicesd";

  IOLock *fLock = nullptr;
  IOLock *fSyncLock = nullptr;   // serialize snapshot/event delivery, separate from request scratch
  State *fState = nullptr;          // data allocations (no pointer in them): the state, the scratch buffer, the log's table
  uint8_t *fScratch = nullptr;
  Seen *fSeen = nullptr;
  IONetworkInterface *fNetif = nullptr;   // PianoWifiEthernet's interface (owned there), seen in configureInterface
  IOService *fWifi = nullptr;             // PianoWifi, whose registry property piano-wifi-scan is the scan list
  interface_filter_t fFilter = nullptr;
  volatile bool fFilterGone = false, fStopping = false;
  thread_call_t fAttachCall = nullptr, fScanDoneCall = nullptr, fScanCacheCall = nullptr, fReportCall = nullptr,
                fAssociationCall = nullptr;
  char fIfName[16] = {};
  unsigned fAttachTries = 0;
  bool fSubtypeTaken = false, fRegistered = false, fSysctl = false;
  int fAirportdPid = 0;
  int fDriverAvailablePosted = -1;   // the last DRIVER_AVAILABLE value posted (-1: none yet); guarded by fLock
  bool fDriverAvailableReasserted = false; // re-post event 55 once post-interfaceAdded; guarded by fLock
  int32_t fLinkQuality = -3;         // last IFNET_LQM_THRESH_* accepted by ifnet_set_link_quality (-3: none yet); under fSyncLock
  // counters (under fLock)
  uint64_t fRequests = 0, fUnknown = 0, fEvents = 0, fEventErrors = 0, fListRefreshes = 0, fOtherIoctls = 0;
  // Redacted join trace. Values only, never SSID, BSSID, credentials or caller data.
  uint64_t fTraceConfig = 0, fTraceSet20 = 0, fTraceSet20Accepted = 0, fTraceSet20Rejected = 0;
  uint64_t fTraceAssocChanges = 0, fTraceAuthorizedEdges = 0, fTraceWaitAuthorized = 0, fTraceWaitTimeout = 0, fTraceWaitUnassociated = 0;
  uint64_t fReported = ~0ull;
  uint32_t fEventCodesLogged = 0;
  uint32_t fPolledGeneration = 0, fPolledResult = 0;
  volatile uint32_t fCallsArmed = 0, fCallsInside = 0;   // thread calls armed / inside their callback (review F4)
  uint32_t fUcMode = 0;            // kUc*: the user-client switches
  uint64_t fUcOpens = 0, fUcRefused = 0, fUcSelectors = 0;   // newUserClient calls answered / refused, selectors served
  uint32_t fUcClients = 0;         // clients alive now
  uint32_t fUcActive = 0;          // requests that may still use fWifi
  friend class PianoWifi80211Uc;
  void clientGone() { if (!fLock) return; IOLockLock(fLock); if (fUcClients) --fUcClients; IOLockUnlock(fLock); }
  uint32_t fUcScanRecords = 0;     // records in the current selector-0 scan
  bool fUcScanActive = false;
  uint32_t fUcFailureLogs = 0;     // rate limit for raw user-client failure diagnostics
  uint32_t fScanLines = 0;   // the scans logged one by one (with the asking process), at most kScanLinesMax
  uint64_t fScanSerial = 0;  // every SCAN_REQ gets one (ADOPTION.md 6.1 item 3): the 15 ms CoreWLAN scan is found by it
  uint32_t fScanRecords = 0; // records served since the serial's scan; printed at its list end
  uint32_t fScanDonePending = 0; // one completion is required for every accepted scan request
  bool fScanDoneArmed = false;   // guarded by fLock; the delayed callback drains fScanDonePending
  pianowifi::a80211::ScanCacheNotifyState fScanCacheNotify = {}; // guarded by fLock; delays/coalesces event 15 after event 10
  uint32_t fOnDemandScanSeq = 0; // non-zero while waiting for piano_wifi_request_scan() completion
  uint64_t fOnDemandDeadlineMs = 0;
  bool fOnDemandScanActive = false;
  bool fOnDemandIsNameScan = false; // true when polling piano_wifi_name_scan_done_seq()
  pianowifi::ScanAirHistory fScanAir = {}; // WifiScanPolicy per-channel/full-band air-scan timestamps
  uint64_t fScanRefreshedMs = 0;           // continuous-clock ms when piano-wifi-scan was last published/refreshed
  uint64_t fScanGenSeen = 0;               // last piano-wifi-scan-gen observed from PianoWifi
  uint64_t fLinkUpAtMs = 0;                // continuous-clock ms when association became authorized (0 when down)
  bool fScanListPending = false; // background publication waiting for cursor == 0 (erhai 8e42b0e)
  bool fLqmEventEnabled = true;  // piano-wifi-lqm-event=0 disables BSD event 39 (default 1)
  bool fDebugLog = false;        // piano-wifi-debug=1 enables verbose UC selector and scan-cache logs
  uint64_t fLqmLastPostMs = 0;
  int32_t fLqmLastRssi = 0;
  uint8_t fLqmLastCca = 0;
  uint64_t fLqmEvents = 0;
  unsigned long fOtherSeen[16] = {};
  unsigned fOtherCount = 0;

  static errno_t filterIoctl(void *cookie, ifnet_t, protocol_family_t, unsigned long cmd, void *arg);
  static void filterDetached(void *cookie, ifnet_t);
  static void attachTick(thread_call_param_t self, thread_call_param_t);
  static void scanDoneTick(thread_call_param_t self, thread_call_param_t);
  static void scanCacheTick(thread_call_param_t self, thread_call_param_t);
  static void reportTick(thread_call_param_t self, thread_call_param_t);
  static void associationTick(thread_call_param_t self, thread_call_param_t);
  static int userIn(void *, uint64_t from, void *to, uint32_t length) { return copyin(from, to, length); }
  static int userOut(void *, const void *from, uint64_t to, uint32_t length) { return copyout(from, to, length); }
  // The user client's copies (sheng bit 0x8): the data of a client's request may ride inside the structure itself — kernel
  // memory — where copyout faults (their macOS-27.3 EFAULT fix); a copy that faults and whose target lies inside the
  // structure is answered with memcpy. The context is a UcIo (below), its `sheng` a snapshot taken before the request's lock.
  static int ucIn(void *ctx, uint64_t from, void *to, uint32_t length);
  static int ucOut(void *ctx, const void *from, uint64_t to, uint32_t length);

  void attachStep();
  errno_t apple80211(bool set, pianowifi::a80211::Req &rq, const pianowifi::a80211::UserIo *io = nullptr);
  void refreshScanLocked();
  void postEvent(uint32_t code, const pianowifi::a80211::LinkEvent &link = {},
                 const pianowifi::a80211::LinkQualityEvent *lqm = nullptr);
  void postLqmIfDue();
  void syncLinkQualityLocked(bool enabled, bool authorized, int32_t rssiDbm);
  void syncLinkQuality(bool enabled, bool authorized, int32_t rssiDbm);
  void scheduleScanCacheUpdated(bool powered, bool cachedOnly, uint64_t nowMs);
  void cancelScanCacheUpdated();
  void postDriverAvailable(bool available, const char *why);
  void syncDriverAvailable(bool force, const char *why);
  void waitAssociationOutcome();
  void scanStarted(uint32_t onDemandSeq = 0, bool isNameScan = false);
  void noteOtherIoctl(unsigned long cmd);
  void report(const char *why);
  void syncAssociation(bool emit = true, bool powerSetAccepted = false);
  void noteIdentity(const char *why);
  void setOverride(bool on, bool onInterface);
  void applyInterfaceBinding(bool on);
  void linkChanged(bool up) override;
  errno_t mediaIoctl(unsigned long cmd, void *data);
  void applyMedium();
  void applyGrant(bool on);

  // Armed only while the driver runs, and counted: stop() waits for every call to be out of its callback (review F4).
  void arm(thread_call_t call, unsigned ms)
  {
    if (!fLock) return;
    IOLockLock(fLock);
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) { IOLockUnlock(fLock); return; }
    uint64_t deadline = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    __atomic_fetch_add(&fCallsArmed, 1u, __ATOMIC_ACQ_REL);
    if (thread_call_enter_delayed(call, deadline)) __atomic_fetch_sub(&fCallsArmed, 1u, __ATOMIC_ACQ_REL);
    IOLockUnlock(fLock);
  }
  // A callback's own frame: it holds the count while it runs, so stop() cannot free under it.
  struct Tick {
    PianoWifi80211 *self;
    bool run;
    explicit Tick(PianoWifi80211 *s) : self(s), run(!__atomic_load_n(&s->fStopping, __ATOMIC_ACQUIRE))
    {
      __atomic_fetch_add(&self->fCallsInside, 1u, __ATOMIC_ACQ_REL);
      __atomic_fetch_sub(&self->fCallsArmed, 1u, __ATOMIC_ACQ_REL);
    }
    ~Tick() { __atomic_fetch_sub(&self->fCallsInside, 1u, __ATOMIC_ACQ_REL); }
  };
  void quiesceCalls();

 protected:
  bool configureInterface(IONetworkInterface *netif) override;
  void free() override;

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  uint32_t acceptMode();
  uint32_t shengMode();
  static int sysctlAccept(struct sysctl_oid *, void *, int, struct sysctl_req *req);
  static int sysctlSheng(struct sysctl_oid *, void *, int, struct sysctl_req *req);
  void setAcceptMode(uint32_t mode, const char *why);
  void setShengMode(uint32_t mode, const char *why);
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  // the user client's side (PianoWifi80211Uc.h)
  IOReturn newUserClient(task_t owningTask, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;
  IOReturn ucRequest(IOExternalMethodArguments *args, bool large, uint32_t &answered, uint32_t &requestType);
  uint32_t ucMode();
  bool debugLog() const { return fDebugLog; }
  void noteUserClient(const char *what, task_t task, uint32_t type, uint64_t calls);
  void noteSelector(uint32_t selector, uint32_t inBytes, uint32_t inDescriptorBytes, uint32_t outBytes,
                    uint32_t outDescriptorBytes, uint32_t scalarIn, uint32_t scalarOut, uint32_t requestType, uint32_t answered,
                    IOReturn result, uint64_t calls);
  void noteUcFailure(const char *reason, const IOExternalMethodArguments *args, uint32_t cmd, uint32_t length, uint64_t data,
                     uint32_t type, int32_t value, IOReturn result);
  static int sysctlUc(struct sysctl_oid *, void *, int, struct sysctl_req *req);
  static int sysctlGaps(struct sysctl_oid *, void *, int, struct sysctl_req *req);
  void setUcMode(uint32_t mode, const char *why);
  uint32_t gapMode();
  void setGapMode(uint32_t mode, const char *why);
  void refreshRegulatoryCountry();
  void countryChanged(bool force);
  // The country generation (piano_wifi_country) COUNTRY_CODE_CHANGED was last posted for; guarded by fLock
  uint32_t fCountryPosted = 0;
  bool fCountryPostedValid = false;
};

// (A subclass of IOEthernetInterface named IO80211Interface was tried for wm2-diag's Rank 2 and cannot be built: the 27.3
// IONetworkingFamily does not export IONetworkInterface's reserved slot 10, so such a subclass's vtable does not link. The
// interface's identity is given by properties instead — IOClassNameOverride below, which is what 27.3's CoreWiFi reads anyway.)

// The caller of an open or of a request (WifiApple80211.h mayOpenClient, mayRequest): TASK's Wi-Fi entitlement and whether it
// is root; the kernel's own process for an ioctl, as IO80211's isCallingProcessEntitled counts it.
static pianowifi::a80211::Caller wifiCaller(task_t task, bool ioctl)
{
  pianowifi::a80211::Caller c;
  c.kernel = ioctl && proc_selfpid() == 0;
  OSObject *entitlement = IOUserClient::copyClientEntitlement(task, pianowifi::a80211::kWlanEntitlement);
  c.entitled = entitlement == kOSBooleanTrue;
  OSSafeReleaseNULL(entitlement);
  c.administrator = IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
  return c;
}

#include "PianoWifi80211Uc.h"

OSDefineMetaClassAndStructors(PianoWifi80211, PianoWifiEthernet)

namespace {
const pianowifi::a80211::Identity kIdentity = {"PianoWifi 1.0 (apple80211 M1)", "Qualcomm WCN7850", "PianoWifi"};

void note80211(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note80211(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("PianoWifi80211: ", fmt, ap);
  va_end(ap);
}
// machdep.piano_wifi_a80211 (root to write): the accept mode, read and set at run time. Filled in at run time rather than by
// SYSCTL_OID's static initializer: its parent and handler are signed pointers on arm64e (PianoWifi.cpp's pattern).
// The object behind it is held by a retain of its own and by a gate (review 2026-11-14 F1): the handler takes the gate, which
// the unregister closes and then waits to be empty, so a handler in flight can never meet a freed driver.
IOSimpleLock *gA80211Gate;             // guards the two words below
PianoWifi80211 *gA80211;               // retained while set
unsigned gA80211Busy;                  // handlers inside the gate
struct sysctl_oid gA80211Oid, gA80211UcOid, gA80211ShengOid, gA80211GapsOid;

// The driver for a sysctl handler, retained for the call (nullptr once the unregister has closed the gate).
PianoWifi80211 *a80211Enter()
{
  if (!gA80211Gate) return nullptr;
  const IOInterruptState state = IOSimpleLockLockDisableInterrupt(gA80211Gate);
  PianoWifi80211 *self = gA80211;
  if (self) ++gA80211Busy;
  IOSimpleLockUnlockEnableInterrupt(gA80211Gate, state);
  return self;
}
void a80211Leave()
{
  const IOInterruptState state = IOSimpleLockLockDisableInterrupt(gA80211Gate);
  if (gA80211Busy) --gA80211Busy;
  IOSimpleLockUnlockEnableInterrupt(gA80211Gate, state);
}
}  // namespace

SYSCTL_DECL(_machdep);

int PianoWifi80211::sysctlAccept(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  PianoWifi80211 *self = a80211Enter();
  struct Leave {
    PianoWifi80211 *held;
    ~Leave()
    {
      if (held) a80211Leave();
    }
  } leave{self};
  int value = self ? int(self->acceptMode()) : -1;
  int err = SYSCTL_OUT(req, &value, sizeof value);
  if (err || !req->newptr) return err;
  int incoming = 0;
  err = SYSCTL_IN(req, &incoming, sizeof incoming);
  if (err) return err;
  if (!self) return ENODEV;
  self->setAcceptMode(uint32_t(incoming), "machdep.piano_wifi_a80211");
  return 0;
}

namespace {
bool registerAcceptSysctl(PianoWifi80211 *self)
{
  gA80211Gate = IOSimpleLockAlloc();
  if (!gA80211Gate) return false;
  self->retain();   // given back by unregisterAcceptSysctl
  gA80211 = self;
  gA80211Busy = 0;
  bzero(&gA80211Oid, sizeof gA80211Oid);
  gA80211Oid.oid_parent = &sysctl__machdep_children;
  gA80211Oid.oid_number = OID_AUTO;
  gA80211Oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gA80211Oid.oid_name = "piano_wifi_a80211";
  gA80211Oid.oid_handler = PianoWifi80211::sysctlAccept;
  gA80211Oid.oid_fmt = "I";
  gA80211Oid.oid_descr = "PianoWifi80211's accept mode for apple80211 requests without a layout";
  gA80211Oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gA80211Oid);
  bzero(&gA80211UcOid, sizeof gA80211UcOid);
  gA80211UcOid.oid_parent = &sysctl__machdep_children;
  gA80211UcOid.oid_number = OID_AUTO;
  gA80211UcOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gA80211UcOid.oid_name = "piano_wifi_a80211_uc";
  gA80211UcOid.oid_handler = PianoWifi80211::sysctlUc;
  gA80211UcOid.oid_fmt = "I";
  gA80211UcOid.oid_descr = "PianoWifi80211's user-client switches";
  gA80211UcOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gA80211UcOid);
  bzero(&gA80211ShengOid, sizeof gA80211ShengOid);
  gA80211ShengOid.oid_parent = &sysctl__machdep_children;
  gA80211ShengOid.oid_number = OID_AUTO;
  gA80211ShengOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gA80211ShengOid.oid_name = "piano_wifi_sheng";
  gA80211ShengOid.oid_handler = PianoWifi80211::sysctlSheng;
  gA80211ShengOid.oid_fmt = "I";
  gA80211ShengOid.oid_descr = "PianoWifi80211's UniXNU-sheng binding bits";
  gA80211ShengOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gA80211ShengOid);
  bzero(&gA80211GapsOid, sizeof gA80211GapsOid);
  gA80211GapsOid.oid_parent = &sysctl__machdep_children;
  gA80211GapsOid.oid_number = OID_AUTO;
  gA80211GapsOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gA80211GapsOid.oid_name = "piano_wifi_a80211_gaps";
  gA80211GapsOid.oid_handler = PianoWifi80211::sysctlGaps;
  gA80211GapsOid.oid_fmt = "I";
  gA80211GapsOid.oid_descr = "PianoWifi80211's 207/51 gap fixes (bit 0 CHANNELS_INFO, bit 1 COUNTRY_CODE)";
  gA80211GapsOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gA80211GapsOid);
  return true;
}
// The gate closed, every handler inside it waited for, then the retain given back: after this the driver may be freed.
void unregisterAcceptSysctl()
{
  sysctl_unregister_oid(&gA80211Oid);
  sysctl_unregister_oid(&gA80211UcOid);
  sysctl_unregister_oid(&gA80211ShengOid);
  sysctl_unregister_oid(&gA80211GapsOid);
  if (!gA80211Gate) return;
  const IOInterruptState state = IOSimpleLockLockDisableInterrupt(gA80211Gate);
  PianoWifi80211 *self = gA80211;
  gA80211 = nullptr;
  IOSimpleLockUnlockEnableInterrupt(gA80211Gate, state);
  for (unsigned waited = 0; waited < 500; ++waited) {
    const IOInterruptState inner = IOSimpleLockLockDisableInterrupt(gA80211Gate);
    const unsigned busy = gA80211Busy;
    IOSimpleLockUnlockEnableInterrupt(gA80211Gate, inner);
    if (!busy) break;
    IOSleep(10);
  }
  IOSimpleLockFree(gA80211Gate);
  gA80211Gate = nullptr;
  if (self) self->release();
}
}  // namespace

// Enabled by default (piano-wifi-apple80211=1); explicit =0 falls back to PianoEthernet-only mode.
IOService *PianoWifi80211::probe(IOService *provider, SInt32 *score)
{
  uint32_t on = 1;
  if (PE_parse_boot_argn("piano-wifi-apple80211", &on, sizeof on) && !on) return nullptr;
  return PianoWifiEthernet::probe(provider, score);
}

// Inside PianoWifiEthernet::start's attachInterface, before the interface is registered (and so before the network stack
// attaches it): the subfamily and the role, which the network stack and airportd read once.
bool PianoWifi80211::configureInterface(IONetworkInterface *netif)
{
  if (!PianoWifiEthernet::configureInterface(netif)) return false;
  fNetif = netif;
  IOLockLock(fLock);
  ++fTraceConfig;
  IOLockUnlock(fLock);
  // airportd uses the attachment's IFF_UP as its default power preference.
  // Publish administrative availability before that event can be queued; a
  // later configd enable or our first power event cannot repair its old flags.
  // This is not link authorization: do not set IFF_RUNNING or reassert UP after
  // publication. The owner's default boot guard separately protects pre-join OFF.
  if (!piano_netif_set_flags(netif, IFF_UP, 0)) return false;
  note80211("PianoWifiBootPowerV1 initial administrative UP before BSD publication: flags %#x, running %u",
            unsigned(netif->getFlags()), (netif->getFlags() & IFF_RUNNING) ? 1u : 0u);
  fSubtypeTaken = piano_netif_set_subtype(netif, 3 /* IFNET_SUBFAMILY_WIFI */);
  netif->setProperty("IO80211InterfaceRole", "Infrastructure");
  // PianoWifiEthernet registers the interface before PianoWifi80211::start
  // can return. Install the grant while the interface is still configured so
  // an immediate airportd open sees it.
  if (fState && (fState->sheng & pianowifi::a80211::kShengGrant)) applyGrant(true);
  if (fUcMode & pianowifi::a80211::kUcOffer) applyInterfaceBinding(true);
  else if (fState && (fState->sheng & pianowifi::a80211::kShengInterfaceBinding)) applyInterfaceBinding(true);
  // The production form of ADOPTION.md P0: the override is on both services before this interface registers, so CoreWiFi cannot
  // see the child before the controller's identity is there (the sysctl's late set is the A/B of the same thing).
  if (fUcMode & pianowifi::a80211::kUcOverride) setOverride(true, (fUcMode & pianowifi::a80211::kUcOverrideIf) != 0);
  note80211("the interface is a Wi-Fi one: subfamily 3 %s, IO80211InterfaceRole Infrastructure",
            fSubtypeTaken ? "taken" : "REFUSED (the interface was attached already)");
  return true;
}

bool PianoWifi80211::start(IOService *provider)
{
  using namespace pianowifi::a80211;
  fLock = IOLockAlloc();
  fSyncLock = IOLockAlloc();
  fState = static_cast<State *>(IOMallocZeroData(sizeof(State)));
  fScratch = static_cast<uint8_t *>(IOMallocZeroData(kScratchBytes));
  fSeen = static_cast<Seen *>(IOMallocZeroData(sizeof(Seen)));
  fAttachCall = thread_call_allocate(&PianoWifi80211::attachTick, this);
  fScanDoneCall = thread_call_allocate(&PianoWifi80211::scanDoneTick, this);
  fScanCacheCall = thread_call_allocate(&PianoWifi80211::scanCacheTick, this);
  fReportCall = thread_call_allocate(&PianoWifi80211::reportTick, this);
  fAssociationCall = thread_call_allocate(&PianoWifi80211::associationTick, this);
  if (!fLock || !fSyncLock || !fState || !fScratch || !fSeen || !fAttachCall || !fScanDoneCall || !fScanCacheCall ||
      !fReportCall || !fAssociationCall) {
    note80211("no memory for the apple80211 state: not started");
    return false;
  }
  reset(*fState);
  scanCacheNotifyInit(fScanCacheNotify);
  uint32_t accept = 0;
  if (PE_parse_boot_argn("piano-wifi-apple80211-accept", &accept, sizeof accept)) fState->accept = accept;
  uint32_t gaps = kGapDefault;
  if (PE_parse_boot_argn("piano-wifi-apple80211-gaps", &gaps, sizeof gaps)) fState->gaps = gaps & kGapAll;
  // The UniXNU-sheng binding bits: what their hardware-verified macOS-27.3 en0 binding
  // does that ours does not, each its own A/B on this one front end. The medium bit was already applied where the dictionary
  // is published (PianoWifiEthernet::start read the same argument); the grant is installed during interface configuration.
  uint32_t sheng = pianowifi::a80211::kShengDailyDefault;
  if (PE_parse_boot_argn("piano-wifi-sheng", &sheng, sizeof sheng)) fState->sheng = sheng & pianowifi::a80211::kShengAll;
  else fState->sheng = pianowifi::a80211::kShengDailyDefault;
  // The production form of ADOPTION.md P0, confirmed on the tablet (wm3b, 2026-11-14: with the override airportd created its
  // CWFApple80211 and its SystemConfiguration objects for en2; without it, "Did NOT find matching WiFi interface"): the override
  // on the controller by default, set in configureInterface before the interface registers. piano-wifi-apple80211-uc=0 is the
  // control without it.
  // The raw Apple80211 path is the normal binding when this front end is enabled.  The
  // explicit boot argument remains an A/B override for older experiments.
  uint32_t uc = pianowifi::a80211::kUcOffer | pianowifi::a80211::kUcControllerName |
                pianowifi::a80211::kUcOverride | pianowifi::a80211::kUcOverrideIf;
  if (PE_parse_boot_argn("piano-wifi-apple80211-uc", &uc, sizeof uc)) uc &= 0x3f;
  // The next binding A/B routes discovery through the controller service, the only service we can offer a tested client
  // from without inventing an IOEthernetInterface subclass/vtable.  Interface registry facts are installed before its
  // synchronous registration in PianoWifiEthernet::start.
  if (fState->sheng & (kShengInterfaceBinding | kShengInterfaceUc)) uc |= kUcOffer | kUcControllerName | kUcOverride | kUcOverrideIf;
  fUcMode = uc;
  if (!PianoWifiEthernet::start(provider)) return false;   // PianoWifiEthernet: the interface, its data path, the link down
  IOEthernetAddress mac = {};
  getHardwareAddress(&mac);
  for (unsigned i = 0; i < 6; ++i) fState->mac[i] = mac.bytes[i];
  if (OSDictionary *matching = IOService::serviceMatching("PianoWifi")) {
    fWifi = IOService::copyMatchingService(matching);
    matching->release();
  }
  IOLockLock(fLock);
  refreshScanLocked();
  const uint32_t networks = fState->scan.count;
  IOLockUnlock(fLock);
  setProperty("piano-wifi-apple80211", true);
  note80211("started (piano-wifi-apple80211=1): %u network(s) in PianoWifi's scan list%s; waiting for the BSD interface",
            unsigned(networks), fWifi ? "" : " (PianoWifi not found: no scan list)");
  fSysctl = registerAcceptSysctl(this);
  note80211("user-client mode %#x (machdep.piano_wifi_a80211_uc changes it at run time: 0x1 a client offered, 0x2 the controller "
            "carries IOInterfaceName, 0x4 event payloads, 0x8 the interface's class IO80211Interface (boot only), 0x10 the event "
            "pipe)", unsigned(fUcMode));
  note80211("accept mode %#x (machdep.piano_wifi_a80211 changes it at run time: 0x1 INFRA_ENUMERATED set, 0x2 any other set, "
            "0x4 any other get zeroed, 0x8 VIRTUAL_IF_ROLE answered)", unsigned(fState->accept));
  note80211("gap switches %#x (machdep.piano_wifi_a80211_gaps changes it at run time: bit 0 CHANNELS_INFO, bit 1 COUNTRY_CODE)",
            unsigned(fState->gaps));
  note80211("sheng mode %#x (machdep.piano_wifi_sheng changes it at run time: 0x1 medium, 0x2 SSID/BSSID events, 0x4 caps 46, "
            "0x8 kernel-buffer user-client copies, 0x10 grant, 0x20 filter media, 0x40 interface binding/user-client A/B)",
            unsigned(fState->sheng));
  uint32_t lqmEvent = 1;
  PE_parse_boot_argn("piano-wifi-lqm-event", &lqmEvent, sizeof lqmEvent);
  fLqmEventEnabled = lqmEvent != 0;
  fDebugLog = MuyuConfig::get("piano-wifi-debug", uint32_t(0)) != 0u;
  note80211("LQM event 39 (184 B): %s (piano-wifi-lqm-event=%u)", fLqmEventEnabled ? "enabled" : "disabled", unsigned(lqmEvent != 0));
  arm(fAttachCall, kAttachTickMs);
  arm(fAssociationCall, kAssociationTickMs);
  return true;
}

// Every 200 ms until the network stack has attached the interface (its ifnet exists once it has a BSD name): then the filter,
// the first events and the controller's registration.
void PianoWifi80211::attachStep()
{
  if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
  ifnet_t ifp = fNetif ? fNetif->getIfnet() : nullptr;
  if (!ifp) {
    if (++fAttachTries < kAttachTicks) arm(fAttachCall, kAttachTickMs);
    else note80211("no BSD interface after %u s: the apple80211 requests are not answered", kAttachTicks * kAttachTickMs / 1000);
    return;
  }
  snprintf(fIfName, sizeof fIfName, "%s%u", ifnet_name(ifp), unsigned(ifnet_unit(ifp)));
  note80211("PianoWifiBootPowerV1 filter attach: flags %#x, up %u, running %u",
            unsigned(ifnet_flags(ifp)), (ifnet_flags(ifp) & IFF_UP) ? 1u : 0u,
            (ifnet_flags(ifp) & IFF_RUNNING) ? 1u : 0u);
  // IO80211.framework finds the interface's service by the property IOInterfaceName (any class) and reads the role there; the
  // family sets it with the name, this only makes sure of it.
  OSObject *existingName = fNetif->copyProperty("IOInterfaceName");
  const bool named = existingName != nullptr;
  OSSafeReleaseNULL(existingName);
  if (!named) fNetif->setProperty("IOInterfaceName", fIfName);
  iff_filter filter = {};
  filter.iff_cookie = this;
  filter.iff_name = "com.unixnu.driver.PianoWifi80211";
  filter.iff_protocol = 0;   // every protocol's ioctls
  filter.iff_ioctl = &PianoWifi80211::filterIoctl;
  filter.iff_detached = &PianoWifi80211::filterDetached;
  retain();   // the filter's reference, given back in filterDetached
  const errno_t e = iflt_attach(ifp, &filter, &fFilter);
  if (e) {
    fFilter = nullptr;
    release();
    note80211("%s: the interface filter was refused (%d): the apple80211 requests are not answered", fIfName, e);
    return;
  }
  note80211("%s: ifnet appeared (unit %u); apple80211 requests answered from now on (after %u ms); the BSD interface reads "
            "type %u, family %u, subfamily %u; IOInterfaceName %s", fIfName, unsigned(ifnet_unit(ifp)),
            fAttachTries * kAttachTickMs, unsigned(ifnet_type(ifp)), unsigned(ifnet_family(ifp)), unsigned(ifnet_subfamily(ifp)),
            named ? "the family's" : "set here");
  if (fUcMode & pianowifi::a80211::kUcControllerName) {
    // The lookup user space makes by IOInterfaceName takes any class: with these the controller can be what it finds and opens.
    setProperty("IOInterfaceName", fIfName);
    setProperty("IO80211InterfaceRole", "Infrastructure");
    setProperty("IOInterfaceNamePrefix", "en");
    note80211("%s: the controller carries IOInterfaceName and the Infrastructure role too (user-client mode 0x2)", fIfName);
  }
  if (fUcMode & pianowifi::a80211::kUcOffer) applyInterfaceBinding(true);
  else if (shengMode() & pianowifi::a80211::kShengInterfaceBinding) applyInterfaceBinding(true);
  noteIdentity("at the filter's attach");
  registerService();
  fRegistered = true;
  setProperty("piano-wifi-apple80211-answering", fIfName);   // the BSD name; the airportd starter waits for this key
  note80211("%s: the controller is registered (class chain PianoWifi80211 < PianoWifiEthernet): airportd's "
            "IOKit match may fire", fIfName);
  // Publish initial OFF link quality so SystemConfiguration/apsd start from a known metric.
  syncLinkQuality(false, false, 0);
  // Publish the completed binding before sending the initial BSD notifications.
  postEvent(pianowifi::a80211::kEvPowerChanged);
  pianowifi::a80211::LinkEvent down = {};
  down.down = 1;
  postEvent(pianowifi::a80211::kEvLinkChanged, down);
  postEvent(pianowifi::a80211::kEvSsidChanged);
  postEvent(pianowifi::a80211::kEvBssidChanged);
  arm(fReportCall, 5000);   // the first summary soon (who matched the controller), then every minute
}

void PianoWifi80211::attachTick(thread_call_param_t p, thread_call_param_t)
{
  auto *self = static_cast<PianoWifi80211 *>(p);
  Tick tick(self);
  if (tick.run) self->attachStep();
}

errno_t PianoWifi80211::filterIoctl(void *cookie, ifnet_t, protocol_family_t, unsigned long cmd, void *arg)
{
  auto *self = static_cast<PianoWifi80211 *>(cookie);
  if (!self || !arg) return EOPNOTSUPP;
  if (cmd == pianowifi::a80211::kSiocSA80211 || cmd == pianowifi::a80211::kSiocGA80211) {
    const bool set = cmd == pianowifi::a80211::kSiocSA80211;
    auto &rq = *static_cast<pianowifi::a80211::Req *>(arg);
    if (const int refused = set ? pianowifi::a80211::mayRequest(wifiCaller(current_task(), true), set, rq.type) : 0) {
      static unsigned said;
      if (said++ < 16)
        note80211("%s: set %d refused (%d): pid %d does not hold %s%s", self->fIfName, int(rq.type), refused, proc_selfpid(),
                  pianowifi::a80211::kWlanEntitlement,
                  rq.type == pianowifi::a80211::kCountryCode ? " (the country is the entitled callers')" : " and is not root");
      return refused;
    }
    return self->apple80211(set, rq);
  }
  // sheng bit 0x20 or AWDL enabled: SIOCGIFMEDIA/SIOCGIFMEDIA64/SIOCGIFXMEDIA/SIOCGIFXMEDIA64 answered in the filter outright
  // so the primary Wi-Fi ifnet presents as IEEE 802.11 to wifip2pd/CoreWiFi with exact arm64e 44B/48B copyout.
  bool isMedia64 = false;
  if (pianowifi::a80211::isMediaGetIoctl(cmd, isMedia64) &&
      ((self->shengMode() & pianowifi::a80211::kShengMediaFilter) || piano_wifi_airlink_available() != 0)) {
    const errno_t e = self->mediaIoctl(cmd, arg);
    static unsigned said;
    if (said++ < 8)
      note80211("%s: SIOCGIFMEDIA%s answered in the filter (%d): IEEE 802.11 auto",
                self->fIfName, isMedia64 ? "64" : "", e);
    return e ? e : EJUSTRETURN;
  }
  self->noteOtherIoctl(cmd);
  return EOPNOTSUPP;   // not ours: the protocol and the interface handle it as before
}

// The stack has freed the filter (our detach, or the interface's own teardown): nothing may be detached after this.
void PianoWifi80211::filterDetached(void *cookie, ifnet_t)
{
  auto *self = static_cast<PianoWifi80211 *>(cookie);
  self->fFilter = nullptr;
  self->fFilterGone = true;
  self->release();
}

// The user client's copy pair's context (sheng bit 0x8, ucRequest below): the two structure buffers the client call carries —
// kernel memory — and the sheng snapshot taken before the request, so ucIn/ucOut can fall back to memcpy for a copy whose
// address lies inside one of them (WifiApple80211.h shengKernelBuffer; their macOS-27.3 EFAULT fix).
struct UcIo {
  uint8_t *inBase = nullptr;    // the client's structure buffers: kernel memory, written by the memcpy fallback
  uint32_t inBytes = 0;
  uint8_t *outBase = nullptr;
  uint32_t outBytes = 0;
  uint32_t sheng = 0;
  bool inlineData = false;       // the sheng user-client request carries its data in the input structure
  uint8_t *directOut = nullptr;  // selector-0 get data can be the structure output buffer itself
  uint32_t directOutBytes = 0;
  IOMemoryDescriptor *directOutDescriptor = nullptr;  // large selector-0 get data (IOKit OOL output)
  uint64_t directOutToken = 0;
};

int PianoWifi80211::ucIn(void *ctx, uint64_t from, void *to, uint32_t length)
{
  auto *uc = static_cast<UcIo *>(ctx);
  uint32_t offset = 0;
  if (uc->inlineData && pianowifi::a80211::shengKernelBuffer(from, length, uc->inBase, uc->inBytes, offset)) {
    memcpy(to, uc->inBase + offset, length);
    return 0;
  }
  const int e = copyin(from, to, length);
  if (!e || !(uc->sheng & pianowifi::a80211::kShengUcKernel)) return e;
  if (!pianowifi::a80211::shengKernelBuffer(from, length, uc->inBase, uc->inBytes, offset)) return e;
  memcpy(to, uc->inBase + offset, length);
  return 0;
}

int PianoWifi80211::ucOut(void *ctx, const void *from, uint64_t to, uint32_t length)
{
  auto *uc = static_cast<UcIo *>(ctx);
  uint32_t offset = 0;
  if (uc->directOutDescriptor && to >= uc->directOutToken &&
      to - uc->directOutToken <= uc->directOutBytes &&
      length <= uc->directOutBytes - uint32_t(to - uc->directOutToken)) {
    return pianowifi::a80211::writeDescriptor(uc->directOutDescriptor, uc->directOutBytes, to - uc->directOutToken, from, length)
               ? 0
               : EFAULT;
  }
  const uint64_t direct = reinterpret_cast<uint64_t>(uc->directOut);
  if (uc->directOut && to >= direct && to - direct <= uc->directOutBytes &&
      length <= uc->directOutBytes - uint32_t(to - direct)) {
    memcpy(uc->directOut + (to - direct), from, length);
    return 0;
  }
  if (uc->inlineData && pianowifi::a80211::shengKernelBuffer(to, length, uc->inBase, uc->inBytes, offset)) {
    memcpy(uc->inBase + offset, from, length);
    return 0;
  }
  const int e = copyout(from, to, length);
  if (!e || !(uc->sheng & pianowifi::a80211::kShengUcKernel)) return e;
  if (pianowifi::a80211::shengKernelBuffer(to, length, uc->outBase, uc->outBytes, offset)) {
    memcpy(uc->outBase + offset, from, length);
    return 0;
  }
  if (pianowifi::a80211::shengKernelBuffer(to, length, uc->inBase, uc->inBytes, offset)) {
    memcpy(uc->inBase + offset, from, length);
    return 0;
  }
  return e;
}

// One request, in the requesting thread (airportd's ioctl, or the user client's selector 0 through ucRequest): the answer under
// the lock, its log line and its effects after. `ioOverride` is the user client's copy pair (a request whose data rides inside
// the client's own structure); without it the plain copyin/copyout of the ioctl path.
// F3 (review 2026-11-14, accepted): the user copies happen under fLock, because the state and the one scratch buffer are shared.
// A paged-out user buffer therefore stalls other apple80211 requests, the summary line and the accept sysctl — never the data
// path, the link or PianoWifi's ladder, which share no lock with this. The buffers are airportd's own, small and touched again
// and again; a separate per-request buffer would be the fix if that ever shows up on the tablet.
errno_t PianoWifi80211::apple80211(bool set, pianowifi::a80211::Req &rq, const pianowifi::a80211::UserIo *ioOverride)
{
  using namespace pianowifi::a80211;
  if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return ENXIO;
  syncAssociation(false);
  const int32_t type = rq.type, value = rq.value;
  const uint32_t length = rq.length;
  const bool set20 = set && type == kAssociate;
  if (set20) {
    IOLockLock(fLock);
    ++fTraceSet20;
    IOLockUnlock(fLock);
  }
  if (type == kCountryCode) refreshRegulatoryCountry();
  struct piano_wifi_reg_channels regChannels = {};
  const bool needRegChannels = !set && (type == kChannelsInfo || type == kSupportedChannels || type == kHwSupportedChannels);
  const struct piano_wifi_reg_channels *regPtr =
      (needRegChannels && piano_wifi_reg_channels(&regChannels) == 0) ? &regChannels : nullptr;
  const UserIo plain = {nullptr, &PianoWifi80211::userIn, &PianoWifi80211::userOut};
  const UserIo &io = ioOverride ? *ioOverride : plain;
  // F6 (review 2026-11-14): the request carries the interface's name; one naming another interface is refused, even though the
  // BSD layer routed it to this ifnet (the filter sees whatever the caller sent).
  if (rq.name[0] && strncmp(rq.name, fIfName, sizeof rq.name) != 0) {
    char named[17] = {};
    memcpy(named, rq.name, sizeof rq.name);
    static unsigned said;
    if (said++ < 8) note80211("%s: a request of type %d names %.16s, not this interface: ENXIO", fIfName, int(type), named);
    return ENXIO;
  }
  const bool scanSet = set && (type == kScanReq || type == kScanReqMultiple);
  uint32_t directed = 0, scanType = 0xffffffffu, probeCount = 0;
  uint32_t nameScanSeq = 0;
  uint64_t nowNs = 0;
  absolutetime_to_nanoseconds(mach_continuous_time(), &nowNs);
  IOLockLock(fLock);
  if (scanSet || (!set && type == kScanResult && shouldRefreshScanList(fScanListPending, *fState))) {
    refreshScanLocked();
  }
  uint8_t probeLengths[pianowifi::kScanNamesMax] = {};
  uint8_t probeNames[pianowifi::kScanNamesMax][pianowifi::kSsidMax] = {};
  if (scanSet) {
    ScanAsk ask, probe;
    scanReqInfo(rq, io, ask, fScratch);
    scanType = ask.scanType;
    directed = ask.nameCount ? ask.nameLength[0] : 0u;
    probeCount = scanAskProbes(*fState, ask, probe);
    for (uint32_t k = 0; k < probeCount && k < pianowifi::kScanNamesMax; ++k) {
      probeLengths[k] = probe.nameLength[k];
      for (uint32_t i = 0; i < pianowifi::kSsidMax; ++i) probeNames[k][i] = probe.names[k][i];
    }
    scanAskWipe(ask);
    scanAskWipe(probe);
  }
  fState->nowNs = nowNs;
  fState->awdlEnabled = piano_wifi_airlink_available() != 0;
  Answer a = handle(*fState, kIdentity, set, rq, io, fScratch, regPtr);
  const uint32_t generation = fState->association.generation, result = fState->association.result;
  const bool traceJoin = !set && type == kAssociateResult && !a.error && generation &&
                         (generation != fPolledGeneration || result != fPolledResult);
  if (traceJoin) {
    fPolledGeneration = generation;
    fPolledResult = result;
  }
  ++fRequests;
  const uint32_t networks = fState->scan.count, cursor = fState->cursor;
  IOLockUnlock(fLock);
  if (traceJoin) note80211("PianoWifiAppleJoinV1 GET21 generation %u result %u", generation, result);
  if (set && type == kAssociate) {
    if (a.associationProfile) {
      const int e = piano_wifi_net_menu_join_profile(&a.associationProfileData);
      piano_wifi_profile_wipe(&a.associationProfileData);
      if (e) {
        a.error = e;
        IOLockLock(fLock);
        ++fTraceSet20Rejected;
        IOLockUnlock(fLock);
        note80211("%s: ASSOCIATE refused: the validated profile could not be handed to level 7 (errno %d)", fIfName, e);
      } else {
        IOLockLock(fLock);
        ++fTraceSet20Accepted;
        IOLockUnlock(fLock);
        char caller[32] = {};
        proc_selfname(caller, sizeof caller);
        note80211("PianoWifiSET20SourceV1 accepted caller=%s", !strcmp(caller, "airportd") ? "airportd" : "other");
        waitAssociationOutcome();
        syncAssociation(true);
      }
    } else if (a.error) {
      IOLockLock(fLock);
      ++fTraceSet20Rejected;
      IOLockUnlock(fLock);
      if (a.associationHeaderValid) {
        note80211("%s: ASSOCIATE refused: %s (layout %u; h00 %08x h04 %08x h08 %08x h0c %08x; credential length %u cipher %u; no profile kept)",
                  fIfName, associateProblemName(a.associationProblem), unsigned(a.associationLayout),
                  unsigned(a.associationHeader0), unsigned(a.associationHeader4), unsigned(a.associationHeader8),
                  unsigned(a.associationHeaderC), unsigned(a.associationCredentialLength),
                  unsigned(a.associationCredentialCipher));
      } else {
        note80211("%s: ASSOCIATE refused: %s (layout %u; no profile kept)", fIfName,
                  associateProblemName(a.associationProblem), unsigned(a.associationLayout));
      }
    }
  }
  if (a.effects & kDoSetCountry) {
    // The firmware sets the country; the request returns once its regulatory event confirmed it (or with why not), outside
    // every lock, and the front end then takes the new country and tells airportd (COUNTRY_CODE_CHANGED).
    char was[3] = {};
    IOLockLock(fLock);
    memcpy(was, fState->country, sizeof was);
    IOLockUnlock(fLock);
    a.error = piano_wifi_set_country(a.country);
    if (!a.error) countryChanged(true);
    note80211("%s: PianoWifiCountryV1 SET51 %s (was %s) -> %d (%s)", fIfName, a.country, was, a.error,
              !a.error ? "the firmware's regulatory event confirmed it" : a.error == EINVAL ? "the firmware refused it"
              : a.error == ETIMEDOUT ? "no answer in time: the radio keeps its domain" : a.error == ENXIO ? "the radio is not up"
              : "another change runs");
  }
  if (a.effects & (kDoPowerChanged | kDoDisassociate)) {
    a.error = piano_wifi_user_control((a.effects & kDoDisassociate) ? PIANO_WIFI_USER_LEAVE :
                                     a.powerOn ? PIANO_WIFI_USER_ON : PIANO_WIFI_USER_OFF);
    const bool powerSetAccepted = !a.error && (a.effects & kDoPowerChanged);
    if (powerSetAccepted) {
      note80211("PianoWifiPowerAckV2 SET19 %s accepted: coherent power notification", a.powerOn ? "on" : "off");
      if (!a.powerOn) cancelScanCacheUpdated();
    }
    syncAssociation(true, powerSetAccepted);
  }
  if (a.effects & kDoVirtualIfCreate) {
    a.error = piano_wifi_airlink_request_create(fIfName, a.virtualIfMac, a.virtualIfRole);
    note80211("%s: PianoWifiVirtualIfCreateV1 SET94 role=%u -> %d", fIfName, unsigned(a.virtualIfRole), a.error);
  }
  IOLockLock(fLock);
  const bool first = fSeen->first(type, set, length, a.error);
  if (a.error == kErrUnsupported) ++fUnknown;
  IOLockUnlock(fLock);
  if (first) {
    char extra[64] = "";
    if (scanSet) snprintf(extra, sizeof extra, "; %u network(s)%s", unsigned(networks), directed ? ", a directed scan" : "");
    else if (type == kScanResult && !set) snprintf(extra, sizeof extra, "; cursor %u of %u", unsigned(cursor), unsigned(networks));
    if (type == kCardCapabilities && !set)
      note80211("%s: PianoWifiMixedSecurityCaps advertises TKIP bit 1, WPA bit 13, WPA2 bit 14", fIfName);
    note80211("%s: %s %d %s len %u val %d -> %d (wrote %u, len %u, val %d)%s%s", fIfName, set ? "set" : "get", int(type),
              requestName(type), unsigned(length), int(value), a.error, unsigned(a.wrote), unsigned(rq.length), int(rq.value), extra,
              a.accepted ? " [accept mode]" : "");
  }
  if (!set && type == kPower && !a.error) {
    char caller[32] = {};
    proc_selfname(caller, sizeof caller);
    if (!strcmp(caller, "airportd")) {
      const int pid = proc_selfpid();
      if (__atomic_exchange_n(&fAirportdPid, pid, __ATOMIC_ACQ_REL) != pid) {
        IOLockLock(fLock);
        fDriverAvailableReasserted = false;
        IOLockUnlock(fLock);
        setProperty("piano-wifi-airportd-adopted", uint64_t(pid), 32);
        note80211("PianoWifiAirportdAvailabilityV1 adopted pid %d via GET19", pid);
        syncDriverAvailable(true, "airportd adoption");   // a new airportd's device node starts unavailable
      }
    }
  }
  // 27.3 airportd calls GET19 during interfaceAdded BEFORE _bsdDriver_init and
  // "en0 is an AirPort interface.", so the adoption event 55 above can be dropped,
  // leaving isDriverAvailable=0 forever (every auto-join aborts with DriverUnavailable).
  // Re-assert event 55 once after airportd finishes interface setup (SET469/SET575 or
  // first scan request) when the radio is usable.
  if (scanSet || (set && (type == 469 || type == 575))) {
    const int adoptedPid = __atomic_load_n(&fAirportdPid, __ATOMIC_ACQUIRE);
    if (adoptedPid && piano_wifi_assoc_radio_usable() != 0) {
      bool shouldReassert = false;
      IOLockLock(fLock);
      if (!fDriverAvailableReasserted) {
        shouldReassert = true;
      }
      IOLockUnlock(fLock);
      if (shouldReassert) {
        char caller[32] = {};
        proc_selfname(caller, sizeof caller);
        if (!strcmp(caller, "airportd") && proc_selfpid() == adoptedPid) {
          IOLockLock(fLock);
          const bool claim = !fDriverAvailableReasserted;
          if (claim) fDriverAvailableReasserted = true;
          IOLockUnlock(fLock);
          if (claim) {
            syncDriverAvailable(true, scanSet ? "first airportd scan" : "airportd post-init");
          }
        }
      }
    }
  }
  // Every scan request and every list end, with a serial and the asking process (ADOPTION.md 6.1 item 3): that is how a
  // client's scan through airportd — CoreWLAN's, which came back empty in 15 ms — is told from airportd's own scheduled ones.
  if (scanSet || (!set && type == kScanResult)) {
    uint64_t serial = 0;
    uint32_t records = 0;
    bool end = false;
    IOLockLock(fLock);
    if (scanSet) {
      serial = ++fScanSerial;
      fScanRecords = 0;
    } else {
      serial = fScanSerial;
      if (a.error == kErrEndOfResults) {
        end = true;
        records = fScanRecords;
      } else if (!a.error) {
        ++fScanRecords;
      }
    }
    IOLockUnlock(fLock);
    if ((scanSet || end) && __atomic_fetch_add(&fScanLines, 1u, __ATOMIC_RELAXED) < kScanLinesMax) {
      char proc[32] = "?";
      proc_selfname(proc, sizeof proc);
      if (scanSet)
        note80211("%s: scan %llu asked by %s[%d]: %s len %u -> %d, scan type %s (%u network(s) in the list%s)", fIfName, serial,
                  proc, proc_selfpid(), requestName(type), unsigned(length), a.error,
                  scanType == 0xffffffffu ? "?" : (scanType == kScanTypeCached ? "3 (the held results)" : "other"),
                  unsigned(networks), directed ? ", a directed scan" : "");
      else
        note80211("%s: scan %llu read to its end by %s[%d]: %u record(s) served, the list end answered %d", fIfName, serial, proc,
                  proc_selfpid(), unsigned(records), a.error);
    }
  }
  uint32_t onDemandSeq = 0;
  bool onDemandIsNameScan = false;
  if (a.effects & kDoScanStarted) {
    if (probeCount > 0) {
      // Hidden-SSID active directed probe across 5 GHz then 2.4 GHz (WifiNameScan.h).
      if (piano_wifi_request_name_scan(probeNames, probeLengths, probeCount, &nameScanSeq) == 0 && nameScanSeq != 0) {
        onDemandSeq = nameScanSeq;
        onDemandIsNameScan = true;
      }
    } else if (scanType != kScanTypeCached) {
      // Wire WifiScanPolicy.h (15 s stable-link settle + 20 s cooldown + 60 s held staleness)
      // so airportd/CoreWLAN scans during DHCP or captive-portal probes stay on held results
      // instead of pulling the radio off-channel. Explicit kScanTypeCached always stays cached.
      const uint64_t scanNowMs = (nowNs / 1000000ull) ? (nowNs / 1000000ull) : 1ull;
      bool goOnAir = false;
      IOLockLock(fLock);
      const pianowifi::ScanLinkState linkState =
          pianowifi::scanLinkStateOf(fState->association.associated, fState->association.authorized);
      const uint64_t linkMs = pianowifi::scanLinkElapsedMs(linkState, fLinkUpAtMs, scanNowMs);
      bool joinedPresent = false;
      if (fState->association.authorized && fState->scan.count) {
        for (uint32_t i = 0; i < fState->scan.count; ++i) {
          if (!memcmp(fState->scan.bss[i].bssid, fState->association.bssid, 6)) {
            joinedPresent = true;
            break;
          }
        }
      }
      const bool heldFresh =
          pianowifi::scanHeldFresh(fScanRefreshedMs, scanNowMs, fState->scan.count, joinedPresent);
      goOnAir = pianowifi::scanShouldGoOnAir(fScanAir, linkState, linkMs, heldFresh, nullptr, 0, scanNowMs);
      IOLockUnlock(fLock);
      if (goOnAir) {
        uint32_t seq = 0;
        if (piano_wifi_request_scan(directed, scanType, &seq) == 0 && seq != 0) {
          onDemandSeq = seq;
          IOLockLock(fLock);
          pianowifi::scanAirMark(fScanAir, nullptr, 0, scanNowMs);
          IOLockUnlock(fLock);
        }
      }
    }
    // Cached type-3 scans return held results synchronously: Apple80211Scan does not wait for SCAN_DONE,
    // and emitting one would prematurely terminate the next live scan's wait (ScanEnds / scanEndKind).
    if (scanEndKind(scanType, onDemandSeq != 0) != kScanEndHeld) scanStarted(onDemandSeq, onDemandIsNameScan);
  }
  for (uint32_t k = 0; k < pianowifi::kScanNamesMax; ++k) {
    volatile uint8_t *p = probeNames[k];
    for (uint32_t i = 0; i < pianowifi::kSsidMax; ++i) p[i] = 0;
  }
  return a.error ? a.error : EJUSTRETURN;   // EJUSTRETURN: answered, nothing after this filter runs (ifnet_ioctl makes it 0)
}

// PianoWifi's scan list (the registry property of level 6: PianoWifi.cpp publishScan) into the compact snapshot.
void PianoWifi80211::refreshScanLocked()
{
  using namespace pianowifi::a80211;
  ScanSnapshot &snap = fState->scan;
  snap.count = 0;
  if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
  OSObject *property = fWifi ? fWifi->copyProperty("piano-wifi-scan") : nullptr;
  OSArray *list = OSDynamicCast(OSArray, property);
  for (unsigned i = 0; list && i < list->getCount() && snap.count < pianowifi::kScanEntriesMax; ++i) {
    OSDictionary *d = OSDynamicCast(OSDictionary, list->getObject(i));
    if (!d) continue;
    Bss &b = snap.bss[snap.count];
    bzero(&b, sizeof b);
    OSString *bssid = OSDynamicCast(OSString, d->getObject("bssid"));
    if (!bssid || !parseBssid(bssid->getCStringNoCopy(), b.bssid)) continue;
    if (OSData *raw = OSDynamicCast(OSData, d->getObject("ssid-raw"))) {
      b.ssidLength = uint8_t(raw->getLength() <= pianowifi::kSsidMax ? raw->getLength() : pianowifi::kSsidMax);
      memcpy(b.ssid, raw->getBytesNoCopy(), b.ssidLength);
    } else if (OSString *ssid = OSDynamicCast(OSString, d->getObject("ssid"))) {
      b.ssidLength = uint8_t(ssid->getLength() <= pianowifi::kSsidMax ? ssid->getLength() : pianowifi::kSsidMax);
      memcpy(b.ssid, ssid->getCStringNoCopy(), b.ssidLength);
    }
    auto number = [d](const char *key) -> uint32_t {
      OSNumber *n = OSDynamicCast(OSNumber, d->getObject(key));
      return n ? n->unsigned32BitValue() : 0;
    };
    b.channel = uint16_t(number("channel"));
    b.freq = number("freq");
    b.rssi = int32_t(number("rssi"));
    b.capability = uint16_t(number("capability"));
    b.beaconInterval = uint16_t(number("beacon-interval"));
    if (OSData *rates = OSDynamicCast(OSData, d->getObject("rates"))) {
      b.rateCount = uint8_t(rates->getLength() <= sizeof b.rates ? rates->getLength() : sizeof b.rates);
      memcpy(b.rates, rates->getBytesNoCopy(), b.rateCount);
    }
    if (OSData *rsn = OSDynamicCast(OSData, d->getObject("rsn"))) {
      b.rsnLength = uint8_t(rsn->getLength() <= sizeof b.rsn ? rsn->getLength() : 0);
      memcpy(b.rsn, rsn->getBytesNoCopy(), b.rsnLength);
    }
    if (OSData *rsnxe = OSDynamicCast(OSData, d->getObject("rsnxe"))) {
      b.rsnxeLength = uint8_t(rsnxe->getLength() <= sizeof b.rsnxe ? rsnxe->getLength() : 0);
      memcpy(b.rsnxe, rsnxe->getBytesNoCopy(), b.rsnxeLength);
    }
    if (OSData *htCap = OSDynamicCast(OSData, d->getObject("ht-cap"))) {
      if (htCap->getLength() == sizeof b.htCap) {
        memcpy(b.htCap, htCap->getBytesNoCopy(), sizeof b.htCap);
        b.htCapSeen = true;
      }
    }
    if (OSData *vhtCap = OSDynamicCast(OSData, d->getObject("vht-cap"))) {
      if (vhtCap->getLength() == sizeof b.vhtCap) {
        memcpy(b.vhtCap, vhtCap->getBytesNoCopy(), sizeof b.vhtCap);
        b.vhtCapSeen = true;
      }
    }
    if (OSData *heCap = OSDynamicCast(OSData, d->getObject("he-cap"))) {
      if (heCap->getLength() >= 22 && heCap->getLength() <= sizeof b.heCap) {
        b.heCapLength = uint8_t(heCap->getLength());
        memcpy(b.heCap, heCap->getBytesNoCopy(), b.heCapLength);
      }
    }
    b.hidden = d->getObject("hidden") == kOSBooleanTrue;
    ++snap.count;
  }
  OSSafeReleaseNULL(property);
  OSObject *genObj = fWifi ? fWifi->copyProperty("piano-wifi-scan-gen") : nullptr;
  OSNumber *genNum = OSDynamicCast(OSNumber, genObj);
  const uint64_t pubGen = genNum ? genNum->unsigned64BitValue() : 0;
  OSSafeReleaseNULL(genObj);
  uint64_t nowMs = 0;
  absolutetime_to_nanoseconds(mach_continuous_time(), &nowMs);
  nowMs /= 1000000ull;
  if (!nowMs) nowMs = 1;
  if (!snap.count) {
    fScanRefreshedMs = 0;
    fScanGenSeen = pubGen;
  } else if (pubGen != fScanGenSeen || !fScanRefreshedMs) {
    fScanGenSeen = pubGen;
    fScanRefreshedMs = nowMs;
  }
  fScanListPending = false;
  ++fListRefreshes;
}

// Vendor Apple, class 6 (IEEE 802.11), subclass 1 (apple80211), the interface's name (16 bytes) and the payload.
void PianoWifi80211::postEvent(uint32_t code, const pianowifi::a80211::LinkEvent &link,
                               const pianowifi::a80211::LinkQualityEvent *lqm)
{
  using namespace pianowifi::a80211;
  static_assert(KEV_MSG_HEADER_SIZE == kBsdEventHeaderSize, "kernel event header layout");
  if (code == kEvLinkChanged) {
    IOLockLock(fLock);
    fState->linkEvent = link;
    IOLockUnlock(fLock);
  }
  char name[kBsdEventNameSize] = {};
  memcpy(name, fIfName, sizeof name);
  Power power = {};
  if (code == kEvPowerChanged) {
    power.version = 1;
    power.radios = 1;
    IOLockLock(fLock);
    power.state[0] = fState->power ? 1 : 0;
    IOLockUnlock(fLock);
  }
  DriverAvailability availability = {};
  if (code == kEvDriverAvailable) {
    IOLockLock(fLock);
    availability.available = fDriverAvailablePosted > 0 ? 1u : 0u;
    IOLockUnlock(fLock);
  }
  const auto payload = bsdEventPayload(code, link, code == kEvScanDone && (ucMode() & kUcEventPayloads),
                                       code == kEvPowerChanged ? &power : nullptr,
                                       code == kEvDriverAvailable ? &availability : nullptr,
                                       code == kEvRssiChanged ? lqm : nullptr);
  struct kev_msg m = {};
  m.vendor_code = KEV_VENDOR_APPLE;
  m.kev_class = kEventClass;
  m.kev_subclass = kEventSubclass;
  m.event_code = code;
  m.dv[0].data_length = sizeof name;
  m.dv[0].data_ptr = name;
  m.dv[1].data_length = payload.size;
  m.dv[1].data_ptr = const_cast<void *>(payload.data);
  const int e = piano_kev_post_msg(&m);
  IOLockLock(fLock);
  ++fEvents;
  if (e) ++fEventErrors;
  const bool first = code < 32 && !(fEventCodesLogged & (1u << code));
  if (code < 32) fEventCodesLogged |= 1u << code;
  IOLockUnlock(fLock);
  if (code == kEvLinkChanged) {
    note80211("PianoWifiPowerLifecycleV1 event4 down %u voluntary %u reason %u bytes %u -> %d",
              unsigned(link.down), link.involuntary ? 0u : 1u, unsigned(link.reason), unsigned(payload.size), e);
  }
  if (code == kEvPowerChanged)
    note80211("PianoWifiPowerLifecycleV1 event1 power changed bytes %u -> %d", unsigned(payload.size), e);
  if (code == kEvDriverAvailable)
    note80211("PianoWifiDriverAvailableV1 event55 available %u bytes %u -> %d", unsigned(availability.available),
              unsigned(payload.size), e);
  if (first || e || code == kEvAssocDone || code == kEvSsidChanged || code == kEvBssidChanged)
    note80211("%s: event %u (%u payload bytes) posted -> %d", fIfName, unsigned(code), unsigned(payload.size), e);
}

// DRIVER_AVAILABLE follows the controller's radio usability, once airportd has adopted the interface (before that no airportd
// device node exists to take it). `force` posts the current value again (a new airportd PID). fSyncLock orders the posts.
void PianoWifi80211::postDriverAvailable(bool available, const char *why)
{
  IOLockLock(fLock);
  fDriverAvailablePosted = available ? 1 : 0;
  IOLockUnlock(fLock);
  note80211("%s: PianoWifiDriverAvailableV1 %s: driver %savailable", fIfName, why, available ? "" : "not ");
  postEvent(pianowifi::a80211::kEvDriverAvailable);
}

void PianoWifi80211::syncDriverAvailable(bool force, const char *why)
{
  if (!__atomic_load_n(&fAirportdPid, __ATOMIC_ACQUIRE)) return;
  const bool usable = piano_wifi_assoc_radio_usable() != 0;
  IOLockLock(fLock);
  const int posted = fDriverAvailablePosted;
  if (!usable) fDriverAvailableReasserted = false;
  IOLockUnlock(fLock);
  if (!force && posted == (usable ? 1 : 0)) return;
  postDriverAvailable(usable, force ? why : usable ? "the radio reached level 7" : "the radio went down");
}

// ASSOCIATE returns when the join has an outcome (AUTOJOIN-ON.md, wifi-aj2 2026-11-20): airportd logs SET20's return as "Join
// SUCCEEDED" and runs its next queued auto-join request at once (retry, login, hotspot, known-network-added triggers). Our station
// needs about a second (device, peer, authentication, association, the 4-way port) before the network is current, so that request
// saw no current network, passed airportd's AlreadyAssoc gate, and its own association began with "Will disassociate due to new
// association request": every join was cut ~170 ms in (generations 4..11+ after a toggle). Waiting here, outside every lock, until
// the station is authorized, failed, superseded or powered off (bounded) lets the next request find the network current.
void PianoWifi80211::waitAssociationOutcome()
{
  const unsigned waitMs = piano_wifi_assoc_radio_usable() ? kAssociateWaitMs : 20000;
  struct piano_wifi_assoc_snapshot raw = {};
  if (piano_wifi_assoc_snapshot(&raw) != 0 || raw.version != PIANO_WIFI_ASSOC_SNAPSHOT_VERSION) return;
  const uint32_t generation = raw.join_generation;
  uint64_t start = 0, now = 0, elapsedNs = 0;
  clock_get_uptime(&start);
  const char *outcome = "timeout";
  for (;;) {
    IOSleep(kAssociateWaitStepMs);
    bzero(&raw, sizeof raw);
    if (piano_wifi_assoc_snapshot(&raw) != 0 || raw.version != PIANO_WIFI_ASSOC_SNAPSHOT_VERSION) { outcome = "no snapshot"; break; }
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now - start, &elapsedNs);
    if (raw.join_generation != generation) { outcome = "superseded"; break; }
    if (!raw.power) { outcome = "power off"; break; }
    if (raw.authorized) { outcome = "authorized"; break; }
    if (raw.associate_result == 2 || raw.associate_result == 9) { outcome = raw.associate_result == 9 ? "timed out" : "failed"; break; }
    if (elapsedNs >= uint64_t(waitMs) * 1000000ull) { outcome = raw.associated ? "associated, not yet authorized" : "timeout"; break; }
  }
  note80211("%s: PianoWifiAssociateWaitV1 generation %u: %s after %llu ms", fIfName, unsigned(generation), outcome,
            (unsigned long long)(elapsedNs / 1000000ull));
  IOLockLock(fLock);
  if (!strcmp(outcome, "authorized")) ++fTraceWaitAuthorized;
  else if (!strcmp(outcome, "timeout") || !strcmp(outcome, "associated, not yet authorized") || !strcmp(outcome, "timed out"))
    ++fTraceWaitTimeout;
  if (!strcmp(outcome, "timeout")) ++fTraceWaitUnassociated;
  IOLockUnlock(fLock);
}

// One completion per accepted scan. When onDemandSeq != 0, polls quickly (kScanPollMs) for the real
// firmware scan completion (bounded by kScanOnDemandMaxMs), refreshes piano-wifi-scan immediately on
// completion, and posts scan-cache-updated + scan-done without waiting the legacy fixed 2 s delay.
void PianoWifi80211::scanStarted(uint32_t onDemandSeq, bool isNameScan)
{
  bool schedule = false;
  unsigned delayMs = onDemandSeq ? kScanPollMs : kScanDoneMs;
  uint64_t nowMs = 0;
  absolutetime_to_nanoseconds(mach_continuous_time(), &nowMs);
  nowMs /= 1000000ull;
  IOLockLock(fLock);
  ++fScanDonePending;
  if (onDemandSeq) {
    fOnDemandScanSeq = onDemandSeq;
    fOnDemandDeadlineMs = nowMs + kScanOnDemandMaxMs;
    fOnDemandScanActive = true;
    fOnDemandIsNameScan = isNameScan;
  }
  if (!fScanDoneArmed) {
    fScanDoneArmed = true;
    schedule = true;
  }
  IOLockUnlock(fLock);
  if (schedule) arm(fScanDoneCall, delayMs);
}

void PianoWifi80211::scanDoneTick(thread_call_param_t p, thread_call_param_t)
{
  auto *self = static_cast<PianoWifi80211 *>(p);
  Tick tick(self);
  if (!tick.run) return;
  uint64_t nowMs = 0;
  absolutetime_to_nanoseconds(mach_continuous_time(), &nowMs);
  nowMs /= 1000000ull;
  uint32_t pending = 0;
  IOLockLock(self->fLock);
  if (self->fOnDemandScanActive && self->fOnDemandScanSeq) {
    const uint32_t doneSeq = self->fOnDemandIsNameScan ? piano_wifi_name_scan_done_seq(nullptr) : piano_wifi_scan_done_seq();
    const bool completed = doneSeq != 0 && int32_t(doneSeq - self->fOnDemandScanSeq) >= 0;
    const bool timedOut = nowMs >= self->fOnDemandDeadlineMs;
    if (!completed && !timedOut) {
      IOLockUnlock(self->fLock);
      self->arm(self->fScanDoneCall, kScanPollMs);
      return;
    }
    self->fOnDemandScanActive = false;
    self->fOnDemandIsNameScan = false;
    self->fOnDemandScanSeq = 0;
    // erhai 8e42b0e: preserve an active SCAN_RESULT reader's cursor until the next list boundary.
    if (self->fState->cursor) self->fScanListPending = true;
    else self->refreshScanLocked();
  }
  const bool power = self->fState->power;
  pending = self->fScanDonePending;
  self->fScanDonePending = 0;
  self->fScanDoneArmed = false;
  IOLockUnlock(self->fLock);
  while (pending--) {
    // Emit kEvScanDone (10) first, then delay and coalesce kEvScanCacheUpdated (15) by 50 ms
    // so airportd/CoreWLAN commit scan records before cache observers re-query (ref: sqlsec eaa3489).
    self->postEvent(pianowifi::a80211::kEvScanDone);
    if (power) self->scheduleScanCacheUpdated(true, false, nowMs);
  }
}

void PianoWifi80211::scheduleScanCacheUpdated(bool powered, bool cachedOnly, uint64_t nowMs)
{
  uint32_t delayMs = 0;
  IOLockLock(fLock);
  const bool shouldArm = pianowifi::a80211::scanCacheNotifyOnScanDone(fScanCacheNotify, powered, cachedOnly, nowMs, &delayMs);
  IOLockUnlock(fLock);
  if (shouldArm) arm(fScanCacheCall, delayMs);
}

void PianoWifi80211::cancelScanCacheUpdated()
{
  bool cancelled = false;
  IOLockLock(fLock);
  cancelled = pianowifi::a80211::scanCacheNotifyOnPowerOff(fScanCacheNotify);
  IOLockUnlock(fLock);
  if (cancelled && fScanCacheCall) thread_call_cancel(fScanCacheCall);
}

void PianoWifi80211::scanCacheTick(thread_call_param_t p, thread_call_param_t)
{
  auto *self = static_cast<PianoWifi80211 *>(p);
  Tick tick(self);
  if (!tick.run) return;
  IOLockLock(self->fLock);
  const bool power = self->fState && self->fState->power;
  const bool emit = pianowifi::a80211::scanCacheNotifyOnFire(self->fScanCacheNotify, power);
  IOLockUnlock(self->fLock);
  if (!emit) return;
  self->postEvent(pianowifi::a80211::kEvScanCacheUpdated);
  if (self->fDebugLog)
    note80211("%s: PianoWifiPowerAckV2 scan cache updated BSD event %u posted %u ms after scan done", self->fIfName,
              unsigned(pianowifi::a80211::kEvScanCacheUpdated), unsigned(pianowifi::a80211::kScanCacheNotifyDelayMs));
}

void PianoWifi80211::noteOtherIoctl(unsigned long cmd)
{
  IOLockLock(fLock);
  ++fOtherIoctls;
  bool first = true;
  for (unsigned i = 0; i < fOtherCount; ++i) first = first && fOtherSeen[i] != cmd;
  if (first && fOtherCount < sizeof fOtherSeen / sizeof fOtherSeen[0]) fOtherSeen[fOtherCount++] = cmd;
  else first = false;
  IOLockUnlock(fLock);
  if (first)
    note80211("%s: ioctl %#lx (group '%c', number %lu, %lu bytes) passed on", fIfName, cmd, char((cmd >> 8) & 0xff), cmd & 0xff,
              (cmd >> 16) & 0x1fff);
}

uint32_t PianoWifi80211::ucMode()
{
  IOLockLock(fLock);
  const uint32_t mode = fUcMode;
  IOLockUnlock(fLock);
  return mode;
}

// The discovery identity 27.3's CoreWiFi reads, on one line (ADOPTION.md 6.1 item 2): the controller's override, the
// interface's class and its names.
void PianoWifi80211::noteIdentity(const char *why)
{
  char override[48] = "(absent)", ifClass[48] = "?", role[32] = "(absent)", name[20] = "(absent)", prefix[12] = "(absent)";
  int unit = -1;
  auto text = [](IORegistryEntry *where, const char *key, char *out, size_t size) {
    if (!where) return;
    OSObject *o = where->copyProperty(key);
    if (OSString *str = OSDynamicCast(OSString, o)) strlcpy(out, str->getCStringNoCopy(), size);
    OSSafeReleaseNULL(o);
  };
  text(this, "IOClassNameOverride", override, sizeof override);
  if (fNetif) {
    strlcpy(ifClass, fNetif->getMetaClass() ? fNetif->getMetaClass()->getClassName() : "?", sizeof ifClass);
    text(fNetif, "IO80211InterfaceRole", role, sizeof role);
    text(fNetif, "IOInterfaceName", name, sizeof name);
    text(fNetif, "IOInterfaceNamePrefix", prefix, sizeof prefix);
    OSObject *o = fNetif->copyProperty("IOInterfaceUnit");
    if (OSNumber *n = OSDynamicCast(OSNumber, o)) unit = int(n->unsigned32BitValue());
    OSSafeReleaseNULL(o);
  }
  char ifOverride[48] = "(absent)";
  if (fNetif) text(fNetif, "IOClassNameOverride", ifOverride, sizeof ifOverride);
  note80211("identity (%s): controller class PianoWifi80211 < PianoWifiEthernet, IOClassNameOverride %s; interface class %s, "
            "IOClassNameOverride %s, IO80211InterfaceRole %s, IOInterfaceName %s, IOInterfaceNamePrefix %s, IOInterfaceUnit %d; "
            "BSD %s", why, override, ifClass, ifOverride, role, name, prefix, unit, fIfName[0] ? fIfName : "(none yet)");
}

// IOClassNameOverride = "IO80211Controller" (ADOPTION.md P0): the one discovery input of 27.3's CoreWiFi that we lack. CoreWiFi
// reads registry properties (it imports no IOObjectConformsTo), so the class-name chain that satisfies launchd and
// SystemConfiguration says nothing to it.
void PianoWifi80211::setOverride(bool on, bool onInterface)
{
  if (on) setProperty("IOClassNameOverride", "IO80211Controller");
  else removeProperty("IOClassNameOverride");
  if (fNetif) {
    // The controller override is the cache-adoption A/B.  When the sheng interface-binding
    // A/B is enabled, keep the child typed as an IO80211Interface: configureInterface()
    // installs that property before this helper runs, and replacing it with the controller
    // class makes CoreWiFi log "not a valid 80211 interface" even though en0 is matched.
    if (onInterface) {
      if (shengMode() & pianowifi::a80211::kShengInterfaceBinding)
        fNetif->setProperty("IOClassNameOverride", "IO80211Interface");
      else
        fNetif->setProperty("IOClassNameOverride", "IO80211Controller");
    } else if (!(shengMode() & pianowifi::a80211::kShengInterfaceBinding)) {
      fNetif->removeProperty("IOClassNameOverride");
    }
  }
}

// The clean negative creates CWFApple80211 but then rejects en0 as a non-802.11 interface and cannot find its network service.
// Public sheng facts put the primary flag, interface identity and grant on the interface before registration.  This switch
// applies those facts and makes the controller's already-tested user client discoverable; it does not invent virtual-interface
// wire layouts or claim an IOEthernetInterface subclass.
void PianoWifi80211::applyInterfaceBinding(bool on)
{
  if (on) {
    setProperty(kIOBuiltin, true);
    if (fUcMode & pianowifi::a80211::kUcOffer)
      setProperty("IOUserClientClass", "PianoWifi80211Uc");
    setProperty("IO80211InterfaceRole", "Infrastructure");
    if (fIfName[0]) setProperty("IOInterfaceName", fIfName);
    setProperty("IOInterfaceNamePrefix", "en");
    setProperty("NativeSandboxGrantProcess", kNativeSandboxGrantProcesses);
    if (fNetif) {
      fNetif->setProperty(kIOPrimaryInterface, true);
      fNetif->setProperty("IO80211InterfaceRole", "Infrastructure");
      fNetif->setProperty("IOInterfaceNamePrefix", "en");
      fNetif->setProperty("IOClassNameOverride", "IO80211Interface");
      fNetif->setProperty("NativeSandboxGrantProcess", kNativeSandboxGrantProcesses);
      if (fUcMode & pianowifi::a80211::kUcOffer)
        fNetif->setProperty("IOUserClientClass", "PianoWifi80211Uc");
    }
  } else {
    removeProperty("IOUserClientClass");
    if (!(fUcMode & pianowifi::a80211::kUcControllerName)) removeProperty("IOInterfaceName");
    if (!(shengMode() & pianowifi::a80211::kShengGrant)) removeProperty("NativeSandboxGrantProcess");
    if (fNetif) {
      fNetif->setProperty(kIOPrimaryInterface, false);
      if (!(fUcMode & pianowifi::a80211::kUcOverrideIf)) fNetif->removeProperty("IOClassNameOverride");
      fNetif->removeProperty("IOUserClientClass");
      if (!(shengMode() & pianowifi::a80211::kShengGrant)) fNetif->removeProperty("NativeSandboxGrantProcess");
    }
  }
  note80211("%s: interface binding %s (primary=%s, interface IOClassNameOverride=%s, controller user client %s)", fIfName,
            on ? "enabled" : "disabled", on ? "true" : "false", on ? "IO80211Interface" : "absent",
            on ? "offered" : "unchanged");
}

// The sheng path posts the link event together with the SSID/BSSID state
// events whenever the association changes.  The initial attach has its own
// down event above; this hook covers later link callbacks from PianoWifi's
// Ethernet personality.
void PianoWifi80211::linkChanged(bool up)
{
  // Association state is part of the normal menu contract; the sheng A/B bit
  // only controls the extra interface-binding probes, not whether GET 13/21
  // and completion events are kept coherent.
  (void)up;
  syncAssociation(true);
}

// Pull the supplicant's stable snapshot and turn changes into the kev stream
// airportd consumes.  This is deliberately polled: the station and the
// Ethernet personality live in a separate kext and have no callback ABI to
// the apple80211 front end.  Polling also covers roam/rejoin and a firmware
// initiated leave uniformly.
void PianoWifi80211::syncAssociation(bool emit, bool powerSetAccepted)
{
  using namespace pianowifi::a80211;
  if (!fState || !fSyncLock) return;
  IOLockLock(fSyncLock);
  struct piano_wifi_assoc_snapshot raw = {};
  if (piano_wifi_assoc_snapshot(&raw) != 0 || raw.version != PIANO_WIFI_ASSOC_SNAPSHOT_VERSION) {
    IOLockUnlock(fSyncLock);
    return;
  }
  Association next = {};
  next.associated = raw.associated != 0;
  next.authorized = raw.authorized != 0;
  next.ssidLength = raw.ssid_length <= pianowifi::kSsidMax ? raw.ssid_length : pianowifi::kSsidMax;
  memcpy(next.ssid, raw.ssid, next.ssidLength);
  memcpy(next.bssid, raw.bssid, sizeof next.bssid);
  next.channel = raw.channel;
  next.frequency = raw.frequency_mhz;
  next.rssi = raw.rssi_dbm;
  next.noise = raw.noise_dbm;
  next.rate = raw.rate_mbps;
  next.authType = raw.auth_type;
  next.cipher = raw.cipher;
  next.opMode = raw.op_mode ? raw.op_mode : kOpModeStation;
  next.result = raw.associate_result;
  next.generation = raw.join_generation;
  next.state = raw.state;
  next.phyKind = raw.phy_kind;
  next.bandwidthMhz = raw.bandwidth_mhz ? raw.bandwidth_mhz : 20;
  next.ht40Above = raw.ht40_above;
  next.nss = raw.nss ? raw.nss : 1;
  next.mcs = raw.mcs;
  next.guardIntervalNs = raw.guard_interval_ns ? raw.guard_interval_ns : 800;
  Association old = {};
  bool powerChanged = false;
  bool changed = false, associatedChanged = false, authorizedChanged = false, resultChanged = false, bssidChanged = false,
       ssidChanged = false, stateChanged = false;
  IOLockLock(fLock);
  powerChanged = powerEventRequired(*fState, raw.power != 0, powerSetAccepted);
  old = observeAssociation(*fState, next, raw.power != 0, emit, raw.capability, raw.rsn, raw.rsn_length);
  LinkEvent link = {};
  link.down = next.authorized ? 0 : 1;
  link.rssi = next.rssi;
  link.noise = uint16_t(next.noise);
  link.involuntary = raw.user_stop ? 0 : 1;
  link.reason = 0;   // local voluntary leave, as sheng; on-air IEEE reason3 is separate
  associatedChanged = old.associated != next.associated;
  authorizedChanged = old.authorized != next.authorized;
  resultChanged = old.result != next.result;
  stateChanged = old.state != next.state;
  for (unsigned i = 0; i < 6; ++i) bssidChanged = bssidChanged || old.bssid[i] != next.bssid[i];
  ssidChanged = old.ssidLength != next.ssidLength || memcmp(old.ssid, next.ssid, pianowifi::kSsidMax) != 0;
  changed = associatedChanged || authorizedChanged || resultChanged || old.generation != next.generation ||
            stateChanged || bssidChanged || ssidChanged ||
            old.channel != next.channel || old.rssi != next.rssi ||
            old.phyKind != next.phyKind || old.bandwidthMhz != next.bandwidthMhz || old.rate != next.rate;
  uint64_t linkNowNs = 0;
  absolutetime_to_nanoseconds(mach_continuous_time(), &linkNowNs);
  const uint64_t linkNowMs = (linkNowNs / 1000000ull) ? (linkNowNs / 1000000ull) : 1ull;
  if (old.generation != next.generation) ++fTraceAssocChanges;
  if (!old.authorized && next.authorized) {
    ++fTraceAuthorizedEdges;
    fLinkUpAtMs = linkNowMs;
  } else if (next.authorized && !fLinkUpAtMs) {
    fLinkUpAtMs = linkNowMs;
  } else if (!next.authorized) {
    fLinkUpAtMs = 0;
  }
  IOLockUnlock(fLock);
  if (!emit) { IOLockUnlock(fSyncLock); return; }
  // Maintain en0 IFNET_LQM_THRESH_* / OFF on associate, roam, RSSI change, disconnect, and power off
  // (refs: erhai Sm8750Wifi80211.h:1308-1312; sqlsec d5b284a X1EEthernet.cpp:917-942).
  syncLinkQualityLocked(raw.power != 0, next.authorized, next.rssi);
  if (powerChanged && !raw.power) cancelScanCacheUpdated();
  // The initial idle state has no authorization edge. Reconcile after BSD
  // publication and family enable as well as on subsequent link changes,
  // before airportd/configd receive the matching power/association events.
  syncRunning(next.authorized);
  if (powerChanged) postEvent(kEvPowerChanged);
  syncDriverAvailable(false, nullptr);
  if (!changed) { IOLockUnlock(fSyncLock); return; }
  // Emit the association notice before the public link-up sequence, which
  // waits for AUTHORIZE so configd cannot start DHCP early.
  const auto events = associationEvents(old, next, raw.user_stop);
  for (unsigned i = 0; i < events.count; ++i) postEvent(events.codes[i], link);
  if (shouldLogAssociationState(events))
    note80211("%s: association state %s (channel %u, %u MHz, phy %u, mcs %u, nss %u, rssi %d, rate %u; events emitted)",
              fIfName, next.associated ? (next.authorized ? "authorized" : "associated") : "idle",
              unsigned(next.channel), unsigned(next.bandwidthMhz), unsigned(next.phyKind), unsigned(next.mcs),
              unsigned(next.nss), int(next.rssi), unsigned(next.rate));
  IOLockUnlock(fSyncLock);
}

void PianoWifi80211::syncLinkQualityLocked(bool enabled, bool authorized, int32_t rssiDbm)
{
  const int32_t quality = pianowifi::a80211::linkQuality(enabled, authorized, rssiDbm);
  if (quality == fLinkQuality) return;
  ifnet_t ifp = fNetif ? fNetif->getIfnet() : nullptr;
  if (!ifp) return;
  const errno_t err = ifnet_set_link_quality(ifp, quality);
  if (err == 0) {
    fLinkQuality = quality;
    note80211("%s: en0 link quality -> %d (power=%u, auth=%u, rssi=%d)", fIfName, int(quality), enabled ? 1u : 0u,
              authorized ? 1u : 0u, int(rssiDbm));
  } else {
    note80211("%s: ifnet_set_link_quality(%d) failed: err=%d (power=%u, auth=%u, rssi=%d)", fIfName, int(quality),
              int(err), enabled ? 1u : 0u, authorized ? 1u : 0u, int(rssiDbm));
  }
}

void PianoWifi80211::syncLinkQuality(bool enabled, bool authorized, int32_t rssiDbm)
{
  if (!fSyncLock) return;
  IOLockLock(fSyncLock);
  syncLinkQualityLocked(enabled, authorized, rssiDbm);
  IOLockUnlock(fSyncLock);
}

void PianoWifi80211::postLqmIfDue()
{
  using namespace pianowifi::a80211;
  if (!fLqmEventEnabled || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
  struct piano_wifi_lqm_snapshot raw = {};
  if (piano_wifi_lqm_snapshot(&raw) != 0 || raw.version != PIANO_WIFI_LQM_SNAPSHOT_VERSION || !raw.valid) return;
  uint64_t nowNs = 0;
  absolutetime_to_nanoseconds(mach_continuous_time(), &nowNs);
  const uint64_t nowMs = nowNs / 1000000ull;
  IOLockLock(fLock);
  const bool power = fState && fState->power;
  const bool authorized = fState && fState->association.authorized;
  const uint64_t elapsed = fLqmLastPostMs && nowMs >= fLqmLastPostMs ? nowMs - fLqmLastPostMs : UINT64_MAX;
  const int32_t dRssi = raw.rssi_dbm >= fLqmLastRssi ? raw.rssi_dbm - fLqmLastRssi : fLqmLastRssi - raw.rssi_dbm;
  const uint8_t dCca = raw.cca_percent >= fLqmLastCca ? raw.cca_percent - fLqmLastCca : fLqmLastCca - raw.cca_percent;
  const bool due = elapsed >= kLqmSteadyIntervalMs ||
                   (elapsed >= kLqmMinIntervalMs && (dRssi >= 3 || (raw.cca_valid && dCca >= 10)));
  if (!due) {
    IOLockUnlock(fLock);
    syncLinkQuality(power, authorized, raw.rssi_dbm);
    return;
  }
  fLqmLastPostMs = nowMs;
  fLqmLastRssi = raw.rssi_dbm;
  fLqmLastCca = raw.cca_percent;
  const bool first = fLqmEvents == 0;
  ++fLqmEvents;
  IOLockUnlock(fLock);
  syncLinkQuality(power, authorized, raw.rssi_dbm);
  LqmMetrics m = {};
  m.rssiValid = true;
  m.rssiDbm = raw.rssi_dbm;
  m.snrValid = raw.snr_valid != 0;
  m.snrDb = raw.snr_db;
  m.noiseValid = raw.noise_valid != 0;
  m.noiseDbm = raw.noise_dbm;
  m.ccaValid = raw.cca_valid != 0;
  m.ccaPercent = raw.cca_percent;
  m.txRateMbps = raw.tx_rate_mbps;
  m.rxRateMbps = raw.rx_rate_mbps;
  m.txFrames = raw.tx_frames;
  m.rxFrames = raw.rx_frames;
  m.txRetries = raw.tx_retries;
  m.txFailures = raw.tx_failures;
  m.rxErrors = raw.rx_errors;
  LinkQualityEvent ev = {};
  fillLinkQualityEvent(ev, m);
  postEvent(kEvRssiChanged, {}, &ev);
  if (first)
    note80211("%s: LQM event 39 (184 B) first post: rssi=%d snr=%d(%u) noise=%d(%u) cca=%u%%(%u) tx=%uMbps rx=%uMbps",
              fIfName, int(raw.rssi_dbm), int(raw.snr_db), unsigned(raw.snr_valid), int(raw.noise_dbm),
              unsigned(raw.noise_valid), unsigned(raw.cca_percent), unsigned(raw.cca_valid),
              unsigned(raw.tx_rate_mbps), unsigned(raw.rx_rate_mbps));
}

void PianoWifi80211::associationTick(thread_call_param_t p, thread_call_param_t)
{
  auto *self = static_cast<PianoWifi80211 *>(p);
  Tick tick(self);
  if (!tick.run) return;
  self->syncAssociation(true);
  self->postLqmIfDue();
  self->countryChanged(false);
  self->arm(self->fAssociationCall, kAssociationTickMs);
}

// Answers SIOCGIFMEDIA / SIOCGIFMEDIA64 / SIOCGIFXMEDIA / SIOCGIFXMEDIA64 with exact arm64e
// ifmediareq (44B, ulist @ +36) vs ifmediareq64 (48B, ulist @ +40) copyout handling.
errno_t PianoWifi80211::mediaIoctl(unsigned long cmd, void *data)
{
  uint64_t userList = 0u;
  int32_t mediaWord = IFM_IEEE80211 | IFM_AUTO;
  const bool linkUp = __atomic_load_n(&fLinkUp, __ATOMIC_ACQUIRE);
  if (pianowifi::a80211::fillMediaIoctlReply(cmd, data, linkUp, mediaWord, userList, mediaWord) != 0) {
    return EINVAL;
  }
  if (userList != 0u) {
    const int err = copyout(&mediaWord, static_cast<user_addr_t>(userList), sizeof(mediaWord));
    if (err != 0) return errno_t(err);
  }
  return 0;
}

// sheng bit 0x1: the 802.11 medium is selected while the bit is on, the Ethernet one otherwise (both stay published — the
// dictionary was built with them in PianoWifiEthernet::start). The family answers SIOCGIFMEDIA from the selection, so the
// re-select announces the link status again with the chosen medium, as a link change does.
void PianoWifi80211::applyMedium()
{
  const bool on11 = (shengMode() & pianowifi::a80211::kShengMedium) != 0 && fMedium11 != nullptr;
  if (!setMedium11(on11)) return;
  note80211("%s: the selected medium is %s (the family's SIOCGIFMEDIA answer follows it)", fIfName,
            on11 ? "IEEE 802.11 auto" : "Ethernet auto full duplex");
}

// sheng bit 0x10: NativeSandboxGrantProcess on the interface and controller, the kernel-side grant that stands in for the
// sandbox's verdict when any listed Wi-Fi or Continuity daemon opens the service's user client (the k27 IOUserClient
// native_sandbox_grant patch parses comma-separated process names). The controller carries it too — it is the service our user
// client is offered on, and what a lookup by IOInterfaceName (user-client mode 0x2) finds.
void PianoWifi80211::applyGrant(bool on)
{
  if (on) {
    setProperty("NativeSandboxGrantProcess", kNativeSandboxGrantProcesses);
    if (fNetif) fNetif->setProperty("NativeSandboxGrantProcess", kNativeSandboxGrantProcesses);
  } else {
    removeProperty("NativeSandboxGrantProcess");
    if (fNetif) fNetif->removeProperty("NativeSandboxGrantProcess");
  }
  note80211("%s: NativeSandboxGrantProcess %s%s (the kernel's native_sandbox_grant stands in for the sandbox verdict at the open)",
            fIfName, on ? "= " : "removed", on ? kNativeSandboxGrantProcesses : "");
}

void PianoWifi80211::setUcMode(uint32_t mode, const char *why)
{
  IOLockLock(fLock);
  const uint32_t was = fUcMode;
  fUcMode = mode & 0x3f;
  IOLockUnlock(fLock);
  using namespace pianowifi::a80211;
  if ((fUcMode & (kUcOverride | kUcOverrideIf)) != (was & (kUcOverride | kUcOverrideIf)))
    setOverride((fUcMode & kUcOverride) != 0, (fUcMode & kUcOverrideIf) != 0);
  // kUcControllerName takes effect at once; the interface's class is decided when the interface is made (a boot argument only).
  const bool name = (fUcMode & pianowifi::a80211::kUcControllerName) != 0;
  if (name != ((was & pianowifi::a80211::kUcControllerName) != 0)) {
    if (name) {
      setProperty("IOInterfaceName", fIfName);
      setProperty("IO80211InterfaceRole", "Infrastructure");
      setProperty("IOInterfaceNamePrefix", "en");
    } else {
      removeProperty("IOInterfaceName");
    }
  }
  note80211("%s: stage mode %#x (was %#x, %s): 0x1 a user client offered, 0x2 the controller carries IOInterfaceName%s, "
            "0x4 event payloads, 0x8 IOClassNameOverride on the controller, 0x10 the event pipe, 0x20 the override on the "
            "interface too", fIfName, unsigned(fUcMode), unsigned(was), why, name ? " (set now)" : "");
  noteIdentity(why);
}

uint32_t PianoWifi80211::gapMode()
{
  IOLockLock(fLock);
  const uint32_t mode = fState->gaps;
  IOLockUnlock(fLock);
  return mode;
}

void PianoWifi80211::setGapMode(uint32_t mode, const char *why)
{
  using namespace pianowifi::a80211;
  const uint32_t masked = mode & kGapAll;
  IOLockLock(fLock);
  const uint32_t was = fState->gaps;
  fState->gaps = masked;
  fSeen->clear();
  IOLockUnlock(fLock);
  note80211("%s: gap switches %#x (was %#x, %s): CHANNELS_INFO %s, COUNTRY_CODE %s",
            fIfName, unsigned(masked), unsigned(was), why, (masked & kGapChannelsInfo) ? "on" : "off",
            (masked & kGapCountryCode) ? "on" : "off");
}

// PianoWifi publishes the alpha2 from the firmware regulatory event on its
// service. XX remains the explicit fallback until that event has appeared.
void PianoWifi80211::refreshRegulatoryCountry()
{
  char text[3] = {};
  if (piano_wifi_country(text, nullptr) || text[0] < 'A' || text[0] > 'Z' || text[1] < 'A' || text[1] > 'Z') return;
  IOLockLock(fLock);
  fState->country[0] = text[0];
  fState->country[1] = text[1];
  fState->country[2] = 0;
  IOLockUnlock(fLock);
}

// The country of the firmware's domain changed (a SET 51 confirmed, `force`; or seen by the association tick: a radio
// restart whose firmware kept another domain, an answer after its request's wait): GET 51 answers the new one, and airportd is
// told once per change with COUNTRY_CODE_CHANGED (it clears its scan cache and reads the country again). The tick's first look
// only takes the generation: the country airportd read at its start is no change.
void PianoWifi80211::countryChanged(bool force)
{
  char text[3] = {};
  uint32_t generation = 0;
  if (piano_wifi_country(text, &generation)) return;
  IOLockLock(fLock);
  const bool changed = !fCountryPostedValid || generation != fCountryPosted;
  const bool post = (force || fCountryPostedValid) && generation != fCountryPosted;
  fCountryPosted = generation;
  fCountryPostedValid = true;
  IOLockUnlock(fLock);
  if (changed) refreshRegulatoryCountry();
  if (!post) return;
  postEvent(pianowifi::a80211::kEvCountryCodeChanged);
  note80211("%s: PianoWifiCountryV1 the regulatory domain is %s's now: COUNTRY_CODE_CHANGED posted", fIfName, text);
}

// Every open logged, whoever asks and whatever it asks for: that is the question wm3 answers.
IOReturn PianoWifi80211::newUserClient(task_t owningTask, void *security, UInt32 type, OSDictionary *properties,
                                       IOUserClient **handler)
{
  const uint32_t mode = ucMode();
  if (!handler) {
    noteUcFailure("newUserClient handler pointer is null", nullptr, ~0u, 0, 0, ~0u, 0, kIOReturnBadArgument);
    return kIOReturnBadArgument;
  }
  if (!(mode & pianowifi::a80211::kUcOffer)) {
    IOLockLock(fLock);
    ++fUcRefused;
    IOLockUnlock(fLock);
    noteUserClient("refused (no client offered: mode 0x1 is off)", owningTask, uint32_t(type), 0);
    noteUcFailure("newUserClient offer is disabled", nullptr, ~0u, 0, 0, ~0u, 0, kIOReturnUnsupported);
    return PianoWifiEthernet::newUserClient(owningTask, security, type, properties, handler);
  }
  if (!pianowifi::a80211::mayOpenClient(wifiCaller(owningTask, false))) {
    IOLockLock(fLock);
    ++fUcRefused;
    IOLockUnlock(fLock);
    noteUserClient("refused (the task does not hold com.apple.wlan.authentication)", owningTask, uint32_t(type), 0);
    return kIOReturnNotPermitted;
  }
  if (type != 0) {
    IOLockLock(fLock);
    ++fUcRefused;
    IOLockUnlock(fLock);
    noteUserClient("refused (only IOServiceOpen type 0 is supported)", owningTask, uint32_t(type), 0);
    noteUcFailure("newUserClient type is not zero", nullptr, ~0u, 0, 0, ~0u, 0, kIOReturnUnsupported);
    return kIOReturnUnsupported;
  }
  PianoWifi80211Uc *client = OSTypeAlloc(PianoWifi80211Uc);
  if (!client || !client->initWithOwner(this, owningTask, uint32_t(type))) {
    OSSafeReleaseNULL(client);
    IOLockLock(fLock);
    ++fUcRefused;
    IOLockUnlock(fLock);
    noteUserClient("refused (no memory)", owningTask, uint32_t(type), 0);
    noteUcFailure("newUserClient allocation or init failed", nullptr, ~0u, 0, 0, ~0u, 0, kIOReturnNoMemory);
    return kIOReturnNoMemory;
  }
  if (!client->attach(this) || !client->start(this)) {
    client->detach(this);
    client->release();
    IOLockLock(fLock);
    ++fUcRefused;
    IOLockUnlock(fLock);
    noteUserClient("refused (the client did not start)", owningTask, uint32_t(type), 0);
    noteUcFailure("newUserClient start failed", nullptr, ~0u, 0, 0, ~0u, 0, kIOReturnError);
    return kIOReturnError;
  }
  IOLockLock(fLock);
  ++fUcOpens;
  ++fUcClients;
  client->fCounted = true;
  IOLockUnlock(fLock);
  noteUserClient("accepted", owningTask, uint32_t(type), 0);
  *handler = client;
  return kIOReturnSuccess;
}

// An apple80211 request through the client: the five fields of the structure read, the request answered by the same handler the
// ioctls use, and the driver's errno returned unchanged.  For a raw get, IO80211's variable structure output is the data buffer.
IOReturn PianoWifi80211::ucRequest(IOExternalMethodArguments *args, bool large, uint32_t &answered, uint32_t &requestType)
{
  using namespace pianowifi::a80211;
  requestType = ~0u;
  IOLockLock(fLock);
  if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) { IOLockUnlock(fLock); return kIOReturnNotReady; }
  ++fUcActive;
  IOLockUnlock(fLock);
  struct ActiveRequest {
    PianoWifi80211 *self;
    ~ActiveRequest() {
      IOLockLock(self->fLock);
      if (self->fUcActive) --self->fUcActive;
      IOLockUnlock(self->fLock);
    }
  } active{this};
  uint32_t cmd = ~0u, length = ~0u, type = ~0u;
  int32_t val = 0;
  uint64_t data = 0;
  const uint32_t want = large ? kUcLargeBytes : kUcSmallBytes;
  struct StagedInputGuard {
    uint8_t *buf = nullptr;
    uint32_t bytes = 0;
    ~StagedInputGuard()
    {
      if (!buf) return;
      for (volatile uint8_t *p = buf; p < buf + bytes; ++p) *p = 0;
      IOFreeData(buf, bytes);
    }
  } staged{nullptr, want};
  const uint8_t *in = static_cast<const uint8_t *>(args->structureInput);
  uint32_t inputBytes = args->structureInputSize;
  auto fail = [&](const char *reason, IOReturn result) -> IOReturn {
    noteUcFailure(reason, args, cmd, length, data, type, val, result);
    return result;
  };
  const uint32_t offset = large ? kUcLargeBytes - kUcSmallBytes : 0;
  IOMemoryDescriptor *inputDescriptor = args->structureInputDescriptor;
  const IOByteCount inputDescriptorLength = inputDescriptor ? inputDescriptor->getLength() : 0;
  if (inputDescriptor && (inputDescriptorLength < want || inputDescriptorLength > UINT32_MAX))
    return fail("input descriptor length is shorter than the selected structure", kIOReturnBadArgument);
  // IOUserClient creates structureInputDescriptor with kIODirectionOut: the
  // caller wrote it and this kext reads it.  Wiring is deliberately outside
  // apple80211(), before that routine takes fLock; the guard completes it on
  // every return path, including allocation, short-request, and driver-error paths.
  pianowifi::a80211::DescriptorPreparation<IOMemoryDescriptor> inputPreparation(inputDescriptor, kIODirectionOut);
  if (!inputPreparation.ok()) {
    return fail("input descriptor prepare refused", kIOReturnBadArgument);
  }
  if (inputDescriptor) {
    staged.buf = static_cast<uint8_t *>(IOMallocData(want));
    if (!staged.buf || !pianowifi::a80211::readDescriptor(inputDescriptor, inputDescriptorLength, staged.buf, want)) {
      return fail("input descriptor allocation or read failed", kIOReturnBadArgument);
    }
    in = staged.buf;
    inputBytes = want;
  }
  if (!in || inputBytes < want) {
    return fail("inline input structure is shorter than the selected structure", kIOReturnBadArgument);
  }
  // Keep the field reads below inside the structure supplied by IOUserClient.
  // The selector-6 size/offset pair is a host-derived ABI fact and must not be
  // trusted until the 40-byte request fits; a stale large-layout constant must
  // fail closed instead of becoming an out-of-bounds kernel read.
  if (offset > inputBytes || kUcNameAt > inputBytes - offset || sizeof(Req) > inputBytes - offset - kUcNameAt) {
    return fail("request fields do not fit the selected structure", kIOReturnBadArgument);
  }
  memcpy(&cmd, in + kUcCmdAt, 4);
  memcpy(&length, in + kUcLenAt, 4);
  memcpy(&data, in + kUcDataAt, 8);
  memcpy(&type, in + offset + kUcTypeAt, 4);
  memcpy(&val, in + offset + kUcValAt, 4);
  requestType = type;
  if (!ucCommandAccepted(cmd)) {
    return fail("request command is neither full SIOCGA80211 nor SIOCSA80211", kIOReturnBadArgument);
  }
  Req rq;
  bzero(&rq, sizeof rq);
  memcpy(rq.name, in + offset + kUcNameAt, sizeof rq.name);
  rq.name[sizeof rq.name - 1] = 0;
  rq.type = int32_t(type);
  rq.value = val;
  rq.length = length;
  rq.data = data;
  // The client's copies (sheng bit 0x8): the request's data may ride inside the structure the client passed, kernel memory the
  // kext holds, where copyin/copyout fault (their macOS-27.3 EFAULT fix is memcpy); ucIn/ucOut fall back to that only for a
  // copy whose address lies inside one of the two structure buffers, and only while the bit is on.
  UcIo ucio;
  ucio.inBase = const_cast<uint8_t *>(in);   // the memcpy fallback writes into it (the kext owns the copy)
  ucio.inBytes = inputBytes;
  ucio.outBase = static_cast<uint8_t *>(args->structureOutput);
  ucio.outBytes = args->structureOutputSize;
  ucio.sheng = shengMode();
  IOMemoryDescriptor *outputDescriptor = args->structureOutputDescriptor;
  const IOByteCount outputDescriptorLength = outputDescriptor ? outputDescriptor->getLength() : 0;
  uint32_t outputBytes = args->structureOutputSize;
  if (outputDescriptor) {
    if (outputDescriptorLength > UINT32_MAX) {
      return fail("output descriptor length does not fit 32 bits", kIOReturnBadArgument);
    }
    outputBytes = uint32_t(outputDescriptorLength);
    if (args->structureOutputDescriptorSize && args->structureOutputDescriptorSize < outputBytes)
      outputBytes = args->structureOutputDescriptorSize;
  }
  // IOUserClient creates structureOutputDescriptor with kIODirectionIn: this
  // kext writes the caller's output.  It is prepared before apple80211() can
  // call ucOut(), and completed by scope exit after all descriptor writes.
  pianowifi::a80211::DescriptorPreparation<IOMemoryDescriptor> outputPreparation(outputDescriptor, kIODirectionIn);
  if (!outputPreparation.ok()) {
    return fail("output descriptor prepare refused", kIOReturnBadArgument);
  }
  if (cmd == kUcGetCmd && outputDescriptor && outputBytes) {
    // OOL output has no inline pointer. A private token lets the common
    // apple80211 copy routine address the descriptor without treating it as a
    // user pointer; ucOut bounds every write before writeBytes().
    ucio.directOutDescriptor = outputDescriptor;
    ucio.directOutBytes = outputBytes;
    ucio.directOutToken = 0xffffffffffff0000ull;
    rq.data = ucio.directOutToken;
    rq.length = outputBytes;
  } else if (cmd == kUcGetCmd && args->structureOutput && args->structureOutputSize) {
    // The bind sanity call (DRIVER_VERSION) also uses this form, with no request data pointer.
    rq.data = reinterpret_cast<uint64_t>(args->structureOutput);
    rq.length = args->structureOutputSize;
    ucio.directOut = static_cast<uint8_t *>(args->structureOutput);
    ucio.directOutBytes = args->structureOutputSize;
  }
  // Apple80211IOCTLSetWrapper copies a SET payload into the kernel input
  // structure at offset 0x08 before IOConnectCallStructMethod.  With an OOL
  // input descriptor (the normal 0x3c30-byte selector-0 call), the word we
  // decoded as `data` is consequently the payload's first eight bytes.  Point
  // the common handler at that kernel buffer so SET 20 parses the request,
  // rather than treating those bytes as a user virtual address.  The same
  // helper also covers the inline structure form used by the host fixture.
  uint64_t inlineSetData = 0;
  if (cmd == kUcSetCmd &&
      pianowifi::a80211::ucInlineSetPayload(in, inputBytes, kUcDataAt, length, inlineSetData)) {
    if (type == kAssociate)
      note80211("%s: user-client SET payload fetched from kernel input+0x08 (PianoWifiUcInlinePayloadV1)", fIfName);
    ucio.inlineData = true;
    rq.data = inlineSetData;
  }
  uint32_t inlineOffset = 0;
  if (!ucio.inlineData && !inputDescriptor && cmd == kUcSetCmd && shengKernelBuffer(data, length, in, inputBytes, inlineOffset)) {
    // Raw sets carry their payload inline in the selector input when the wrapper has no
    // user pointer to copy from.  Accept that layout independently of the sheng A/B bit.
    ucio.inlineData = true;
    rq.data = reinterpret_cast<uint64_t>(in + inlineOffset);
  } else if (!inputDescriptor && (ucio.sheng & kShengUcKernel) && inputBytes > kUcDataAt) {
    // Sheng's interface client marks this condition in apple80211req and
    // points req_data at its inline data area. Use the same explicit kernel
    // buffer path here instead of probing copyout and guessing from EFAULT.
    ucio.inlineData = true;
    ucio.inBase = const_cast<uint8_t *>(in);
    ucio.inBytes = inputBytes;
    rq.data = reinterpret_cast<uint64_t>(ucio.inBase);
  }
  const UserIo uio = {&ucio, &PianoWifi80211::ucIn, &PianoWifi80211::ucOut};
  const errno_t e = apple80211(cmd == kUcSetCmd, rq, &uio);
  if (cmd == kUcGetCmd && (ucio.directOut || ucio.directOutDescriptor)) {
    answered = rq.length < ucio.directOutBytes ? rq.length : ucio.directOutBytes;
    if (ucio.directOutDescriptor) args->structureOutputDescriptorSize = answered;
    else args->structureOutputSize = answered;
  }
  // A set has no variable output buffer; preserve its small length/value answer when a caller supplied a structure output.
  uint8_t *out = static_cast<uint8_t *>(args->structureOutput);
  if (cmd == kUcSetCmd && out && args->structureOutputSize >= 8) {
    memcpy(out, &rq.length, 4);
    memcpy(out + 4, &rq.value, 4);
    answered = 8;
    args->structureOutputSize = answered;
  } else if (cmd == kUcSetCmd && outputDescriptor && outputBytes >= 8) {
    uint32_t resultPair[2] = {rq.length, uint32_t(rq.value)};
    if (!pianowifi::a80211::writeDescriptor(outputDescriptor, outputBytes, 0, resultPair, sizeof resultPair)) {
      return fail("set result pair does not fit the output descriptor", kIOReturnBadArgument);
    }
    answered = sizeof resultPair;
    args->structureOutputDescriptorSize = answered;
  }
  IOLockLock(fLock);
  ++fUcSelectors;
  IOLockUnlock(fLock);
  // The driver's own errno reaches user space here (which the ioctl path cannot do): 5 ends a scan's result list.
  if (e == EJUSTRETURN || e == 0) {
    if (cmd == kUcGetCmd && type == kScanResult) {
      IOLockLock(fLock);
      if (fUcScanActive) ++fUcScanRecords;
      IOLockUnlock(fLock);
    } else if (cmd == kUcSetCmd && (type == kScanReq || type == kScanReqMultiple)) {
      IOLockLock(fLock);
      fUcScanActive = true;
      fUcScanRecords = 0;
      IOLockUnlock(fLock);
    }
    return kIOReturnSuccess;
  }
  if (cmd == kUcGetCmd && type == kScanResult && e == kErrEndOfResults) {
    uint32_t records = 0;
    IOLockLock(fLock);
    records = fUcScanRecords;
    fUcScanActive = false;
    IOLockUnlock(fLock);
    if (fDebugLog)
      note80211("%s: %u records served through the user client, list end 5", fIfName, unsigned(records));
  }
  const IOReturn result = e > 0 ? IOReturn(e) : kIOReturnError;
  if (!(cmd == kUcGetCmd && type == kScanResult && e == kErrEndOfResults))
    noteUcFailure("apple80211 returned an unhandled error", args, cmd, length, data, type, val, result);
  return result;
}

void PianoWifi80211::noteUserClient(const char *what, task_t task, uint32_t type, uint64_t calls)
{
  char name[32] = "?";
  int pid = -1;
  if (task) {
    proc_t p = (proc_t)get_bsdtask_info(task);
    if (p) {
      pid = proc_pid(p);
      proc_name(pid, name, sizeof name);
    }
  }
  note80211("%s: open by %s[%d]: type %u %s, %llu call(s) so far (opens %llu, refused %llu, alive %u)", fIfName, name, pid,
            unsigned(type), what, calls, fUcOpens, fUcRefused, unsigned(fUcClients));
}

void PianoWifi80211::noteSelector(uint32_t selector, uint32_t inBytes, uint32_t inDescriptorBytes, uint32_t outBytes,
                                  uint32_t outDescriptorBytes, uint32_t scalarIn, uint32_t scalarOut, uint32_t requestType,
                                  uint32_t answered, IOReturn result, uint64_t calls)
{
  if (requestType == ~0u)
    note80211("%s: selector %u type ? -> %#x; struct in %u (descriptor %u) out %u (descriptor %u), scalars in %u out %u, wrote %u, call %llu",
              fIfName, unsigned(selector), unsigned(result), unsigned(inBytes), unsigned(inDescriptorBytes), unsigned(outBytes),
              unsigned(outDescriptorBytes), unsigned(scalarIn), unsigned(scalarOut), unsigned(answered), calls);
  else
    note80211("%s: selector %u type %u -> %#x; struct in %u (descriptor %u) out %u (descriptor %u), scalars in %u out %u, wrote %u, call %llu",
              fIfName, unsigned(selector), unsigned(requestType), unsigned(result), unsigned(inBytes), unsigned(inDescriptorBytes),
              unsigned(outBytes), unsigned(outDescriptorBytes), unsigned(scalarIn), unsigned(scalarOut), unsigned(answered), calls);
}

void PianoWifi80211::noteUcFailure(const char *reason, const IOExternalMethodArguments *args, uint32_t cmd, uint32_t length,
                                   uint64_t data, uint32_t type, int32_t value, IOReturn result)
{
  // A malformed caller can hit this path repeatedly while CoreWLAN retries. Keep enough evidence for the next boot without
  // turning a retry loop into a console flood or logging raw payload bytes (inline SET 20/SET 3 carry credentials).
  const uint32_t serial = __atomic_fetch_add(&fUcFailureLogs, 1u, __ATOMIC_RELAXED);
  if (serial >= 32) return;
  auto contains = [](uint64_t pointer, const void *base, uint32_t bytes) {
    if (!base || !bytes) return false;
    const uint64_t begin = reinterpret_cast<uint64_t>(base);
    return pointer >= begin && pointer - begin < bytes;
  };
  const char *where = data == 0 ? "null" : "user address";
  if (args && contains(data, args->structureInput, args->structureInputSize)) where = "inside input";
  else if (args && contains(data, args->structureOutput, args->structureOutputSize)) where = "inside output";
  note80211("%s: IOUC failure (%s) result %#x cmd %#x len %u data %s type %#x val %d", fIfName, reason,
            unsigned(result), unsigned(cmd), unsigned(length), where, unsigned(type), int(value));
}

int PianoWifi80211::sysctlUc(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  PianoWifi80211 *self = a80211Enter();
  struct Leave {
    PianoWifi80211 *held;
    ~Leave()
    {
      if (held) a80211Leave();
    }
  } leave{self};
  int value = self ? int(self->ucMode()) : -1;
  int err = SYSCTL_OUT(req, &value, sizeof value);
  if (err || !req->newptr) return err;
  int incoming = 0;
  err = SYSCTL_IN(req, &incoming, sizeof incoming);
  if (err) return err;
  if (!self) return ENODEV;
  self->setUcMode(uint32_t(incoming), "machdep.piano_wifi_a80211_uc");
  return 0;
}

int PianoWifi80211::sysctlGaps(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  PianoWifi80211 *self = a80211Enter();
  struct Leave {
    PianoWifi80211 *held;
    ~Leave()
    {
      if (held) a80211Leave();
    }
  } leave{self};
  int value = self ? int(self->gapMode()) : -1;
  int err = SYSCTL_OUT(req, &value, sizeof value);
  if (err || !req->newptr) return err;
  int incoming = 0;
  err = SYSCTL_IN(req, &incoming, sizeof incoming);
  if (err) return err;
  if (!self) return ENODEV;
  self->setGapMode(uint32_t(incoming), "machdep.piano_wifi_a80211_gaps");
  return 0;
}

uint32_t PianoWifi80211::acceptMode()
{
  IOLockLock(fLock);
  const uint32_t mode = fState->accept;
  IOLockUnlock(fLock);
  return mode;
}

// A new accept mode: the kind table starts again, so the log shows every kind airportd asks from now on with the new answers.
void PianoWifi80211::setAcceptMode(uint32_t mode, const char *why)
{
  IOLockLock(fLock);
  const uint32_t was = fState->accept;
  fState->accept = mode & 0xf;
  fSeen->clear();
  IOLockUnlock(fLock);
  note80211("%s: accept mode %#x (was %#x, %s): every request kind is logged again from here", fIfName, unsigned(mode & 0xf),
            unsigned(was), why);
}

uint32_t PianoWifi80211::shengMode()
{
  IOLockLock(fLock);
  const uint32_t mode = fState->sheng;
  IOLockUnlock(fLock);
  return mode;
}

// A new set of the UniXNU-sheng binding bits: each bit its own A/B, the ones with a state
// beyond the answers applied at once — the medium re-selected (0x1), the grant property set or removed (0x10). The kind table
// starts again so every request is re-logged with the new answers (bit 0x4 changes CARD_CAPABILITIES).
void PianoWifi80211::setShengMode(uint32_t mode, const char *why)
{
  using namespace pianowifi::a80211;
  const uint32_t masked = mode & kShengAll;
  IOLockLock(fLock);
  const uint32_t was = fState->sheng;
  fState->sheng = masked;
  fSeen->clear();
  IOLockUnlock(fLock);
  if (((masked ^ was) & kShengMedium) && fMedium11) applyMedium();
  if ((masked ^ was) & kShengGrant) applyGrant((masked & kShengGrant) != 0);
  if ((masked ^ was) & (kShengInterfaceBinding | kShengInterfaceUc)) {
    const bool on = (masked & kShengInterfaceBinding) != 0;
    applyInterfaceBinding(on);
    if (masked & kShengInterfaceUc)
      setUcMode(ucMode() | kUcOffer | kUcControllerName | kUcOverride | kUcOverrideIf, "sheng interface user client");
  }
  note80211("%s: sheng mode %#x (was %#x, %s): 0x1 the 802.11 medium selected, 0x2 SSID/BSSID events beside link ones, 0x4 card "
            "caps bit 46, 0x8 kernel-buffer copies for user-client requests, 0x10 NativeSandboxGrantProcess, 0x20 SIOCGIFMEDIA "
            "in the filter, 0x40 interface identity, 0x80 interface user client, 0x100 association state, 0x200 interface name "
            "(BSD/IOKit preassignment, piano-wifi-sheng=1023); every request kind is "
            "logged again from here",
            fIfName, unsigned(masked), unsigned(was), why);
}

int PianoWifi80211::sysctlSheng(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  PianoWifi80211 *self = a80211Enter();
  struct Leave {
    PianoWifi80211 *held;
    ~Leave()
    {
      if (held) a80211Leave();
    }
  } leave{self};
  int value = self ? int(self->shengMode()) : -1;
  int err = SYSCTL_OUT(req, &value, sizeof value);
  if (err || !req->newptr) return err;
  int incoming = 0;
  err = SYSCTL_IN(req, &incoming, sizeof incoming);
  if (err) return err;
  if (!self) return ENODEV;
  self->setShengMode(uint32_t(incoming), "machdep.piano_wifi_sheng");
  return 0;
}

void PianoWifi80211::report(const char *why)
{
  IOLockLock(fLock);
  const uint64_t requests = fRequests, unknown = fUnknown, events = fEvents, eventErrors = fEventErrors, other = fOtherIoctls;
  const uint32_t kinds = fSeen->count, overflow = fSeen->overflow, scans = fState->scanRequests, results = fState->resultsServed;
  const uint32_t ends = fState->listEnds, networks = fState->scan.count, powerSets = fState->powerSets;
  const bool power = fState->power;
  const uint32_t accept = fState->accept, accepted = fState->acceptedUnknown, ucMode = fUcMode, ucClients = fUcClients;
  const uint64_t ucOpens = fUcOpens, ucRefused = fUcRefused, ucSelectors = fUcSelectors, serial = fScanSerial;
  const uint64_t tc = fTraceConfig, t20 = fTraceSet20, t20a = fTraceSet20Accepted, t20r = fTraceSet20Rejected;
  const uint64_t tac = fTraceAssocChanges, tae = fTraceAuthorizedEdges, twa = fTraceWaitAuthorized;
  const uint64_t twt = fTraceWaitTimeout, twu = fTraceWaitUnassociated;
  const uint64_t stamp = requests + events + other;
  const bool changed = stamp != fReported;
  fReported = stamp;
  IOLockUnlock(fLock);
  if (!changed) return;
  unsigned clients = 0;
  char names[96] = "";
  if (OSIterator *it = getClientIterator()) {
    while (OSObject *o = it->getNextObject()) {
      const size_t at = strlen(names);
      if (clients++ < 3 && at + 2 < sizeof names)
        snprintf(names + at, sizeof names - at, "%s%s", at ? " " : "", o->getMetaClass()->getClassName());
    }
    it->release();
  }
  // The client line goes first and alone: in wm2 four of six summaries were cut by interleaving and this tail was lost.
  note80211("%s (%s): the controller's clients: %u (%s); user clients: %llu opened, %llu refused, %u alive, %llu selector call(s); "
            "modes accept %#x uc %#x", fIfName, why, clients, names, ucOpens, ucRefused, unsigned(ucClients), ucSelectors,
            unsigned(accept), unsigned(ucMode));
  note80211("%s (%s): %llu request(s) of %u kind(s)%s, %llu unknown, %u answered by the accept mode; %u scan(s) (serial %llu), %u "
            "result(s) served, %u list end(s), %u network(s); power %s (%u set(s)); %llu event(s), %llu refused; %llu other "
            "ioctl(s)",
            fIfName, why, requests, unsigned(kinds), overflow ? " (the kind table is full)" : "", unknown, unsigned(accepted),
            unsigned(scans), serial, unsigned(results), unsigned(ends), unsigned(networks), power ? "on" : "off",
            unsigned(powerSets), events, eventErrors, other);
  note80211("%s (%s): join-trace config=%llu set20=%llu accepted=%llu rejected=%llu assoc-changes=%llu authorized-edges=%llu "
            "wait-authorized=%llu wait-timeout=%llu wait-unassociated=%llu airportd=%s",
            fIfName, why, tc, t20, t20a, t20r, tac, tae, twa, twt, twu,
            __atomic_load_n(&fAirportdPid, __ATOMIC_ACQUIRE) ? "adopted" : "not-adopted");
}

void PianoWifi80211::reportTick(thread_call_param_t p, thread_call_param_t)
{
  auto *self = static_cast<PianoWifi80211 *>(p);
  Tick tick(self);
  if (!tick.run) return;
  self->report("summary");
  self->arm(self->fReportCall, kReportMs);
}

// Every thread call out of its callback and none armed: fStopping is already set, so no callback arms another (review F4).
void PianoWifi80211::quiesceCalls()
{
  if (fAttachCall) thread_call_cancel_wait(fAttachCall);
  if (fScanDoneCall) thread_call_cancel_wait(fScanDoneCall);
  if (fScanCacheCall) thread_call_cancel_wait(fScanCacheCall);
  if (fReportCall) thread_call_cancel_wait(fReportCall);
  if (fAssociationCall) thread_call_cancel_wait(fAssociationCall);
  // cancel_wait either drained the callback or removed its queued invocation.
  __atomic_store_n(&fCallsArmed, 0u, __ATOMIC_RELEASE);
  for (unsigned waited = 0; waited < 500; ++waited) {
    if (!__atomic_load_n(&fCallsArmed, __ATOMIC_ACQUIRE) && !__atomic_load_n(&fCallsInside, __ATOMIC_ACQUIRE)) return;
    if (fAttachCall) thread_call_cancel_wait(fAttachCall);
    if (fScanDoneCall) thread_call_cancel_wait(fScanDoneCall);
    if (fScanCacheCall) thread_call_cancel_wait(fScanCacheCall);
    if (fReportCall) thread_call_cancel_wait(fReportCall);
    if (fAssociationCall) thread_call_cancel_wait(fAssociationCall);
    __atomic_store_n(&fCallsArmed, 0u, __ATOMIC_RELEASE);
    IOSleep(10);
  }
  note80211("a thread call was still armed or running after 5 s at the stop");
}

void PianoWifi80211::stop(IOService *provider)
{
  IOLockLock(fLock);
  __atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
  pianowifi::a80211::scanCacheNotifyOnPowerOff(fScanCacheNotify);
  IOLockUnlock(fLock);
  if (fSysctl) unregisterAcceptSysctl();
  fSysctl = false;
  quiesceCalls();
  syncLinkQuality(false, false, 0);
  // Only a filter the stack has not freed itself may be detached (review F2): fFilterGone / fFilter are set by the detached
  // callback, which the stack calls for its own teardown too.
  interface_filter_t filter = fFilter;
  if (filter && !fFilterGone) {
    fFilter = nullptr;
    iflt_detach(filter);   // the detached callback gives the filter's reference back
    for (unsigned i = 0; i < 200 && !fFilterGone; ++i) IOSleep(10);
    if (!fFilterGone) note80211("the interface filter did not report its detach within 2 s");
  }
  if (fRegistered) report("at the stop");
  for (;;) {
    IOLockLock(fLock);
    const bool idle = fUcActive == 0;
    IOLockUnlock(fLock);
    if (idle) break;
    IOSleep(1);
  }
  OSSafeReleaseNULL(fWifi);
  PianoWifiEthernet::stop(provider);
}

void PianoWifi80211::free()
{
  if (fAttachCall) thread_call_free(fAttachCall);
  if (fScanDoneCall) thread_call_free(fScanDoneCall);
  if (fScanCacheCall) thread_call_free(fScanCacheCall);
  if (fReportCall) thread_call_free(fReportCall);
  if (fAssociationCall) thread_call_free(fAssociationCall);
  fAttachCall = fScanDoneCall = fScanCacheCall = fReportCall = fAssociationCall = nullptr;
  if (fState) IOFreeData(fState, sizeof(State));
  if (fScratch) IOFreeData(fScratch, pianowifi::a80211::kScratchBytes);
  if (fSeen) IOFreeData(fSeen, sizeof(Seen));
  fState = nullptr;
  fScratch = nullptr;
  fSeen = nullptr;
  if (fSyncLock) IOLockFree(fSyncLock);
  fSyncLock = nullptr;
  if (fLock) IOLockFree(fLock);
  fLock = nullptr;
  PianoWifiEthernet::free();
}
