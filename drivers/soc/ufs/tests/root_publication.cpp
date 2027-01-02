// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

// IOBSD.h publishes these string keys.
constexpr const char *kIOBSDNameKey = "BSD Name";
constexpr const char *kIOBSDMajorKey = "BSD Major";
constexpr const char *kIOBSDMinorKey = "BSD Minor";
#include "RootPublication.h"

namespace {
constexpr uint64_t ms = 1000000;

struct Volume {
  uint64_t matchedMs;
  uint64_t bsdMs;
  unsigned uuid, parent;
  bool alias = false;
  bool inactive = false;
  unsigned releases = 0;
  void release () { ++releases; }
};

struct Wait {
  std::vector<Volume> volumes;
  uint64_t time = 0;
  unsigned query = 1;
  uint64_t errorAt = UINT64_MAX;
  unsigned checks = 0;
  uint64_t wakeDelayMs = 0, deliveryDelayMs = 0;

  uint64_t now () { return time; }
  void sleep (uint64_t nanoseconds) { assert (nanoseconds); time += nanoseconds + wakeDelayMs * ms; }
  Volume *wait (uint64_t budget) {
    const uint64_t end = time + budget;
    // XNU filters UUID and parent in the notification itself. IOParentMatch
    // also finds legacy aliases; readiness must check the actual ancestors.
    for (auto &v : volumes) {
      if (v.uuid != query || (v.parent != query && !v.alias)) continue;
      if (v.matchedMs * ms > end || v.matchedMs * ms > errorAt) break;
      if (time < v.matchedMs * ms) time = v.matchedMs * ms;
      time += deliveryDelayMs * ms;
      return &v;
    }
    time = errorAt < end ? errorAt : end;
    return nullptr;
  }
  bool ready (Volume *v) {
    return v->matchedMs * ms <= time && v->bsdMs * ms <= time && v->parent == query &&
      v->uuid == query && !v->inactive;
  }
  bool findReady () {
    ++checks;
    for (auto &v : volumes) if (ready (&v)) return true;
    return false;
  }
};

struct Properties {
  const char *uuid = "system", *name = "disk2s1";
  bool major = true, minor = true;
  const char *string (const char *key) const {
    return !strcmp (key, "UUID") ? uuid : !strcmp (key, "BSD Name") ? name : nullptr;
  }
  bool number (const char *key) const {
    return (!strcmp (key, "BSD Major") && major) || (!strcmp (key, "BSD Minor") && minor);
  }
};

void testBsdProperties ()
{
  Properties props;
  assert (ufsHasBsdVolume (props, "system"));
  assert (!ufsHasBsdVolume (props, "os"));
  for (const char *name : {static_cast<const char *> (nullptr), ""}) {
    props.name = name;
    assert (!ufsHasBsdVolume (props, "system"));
  }
  props = {};
  props.major = false;
  assert (!ufsHasBsdVolume (props, "system"));
  props = {};
  props.minor = false;
  assert (!ufsHasBsdVolume (props, "system"));
  props = {};
  props.uuid = nullptr;
  assert (!ufsHasBsdVolume (props, "system"));
}

void testVolumeWait ()
{
  Wait early {{{0, 0, 2, 2}, {10, 10, 1, 2}, {20, 20, 1, 1}}};
  assert (ufsWaitForVolume (early) == UfsMediaWait::Ready && early.time == 20 * ms);
  assert (early.checks == 0 && early.volumes[2].releases == 1);
  early.time = 80 * ms;
  assert (ufsWaitForVolume (early) == UfsMediaWait::Ready && early.time == 80 * ms);

  Wait lateBsd {{{20, 70, 1, 1}}};
  assert (ufsWaitForVolume (lateBsd) == UfsMediaWait::Ready && lateBsd.time == 120 * ms);
  Wait stale {{{20, 20, 1, 1, false, true}, {60, 60, 1, 1}}};
  assert (ufsWaitForVolume (stale) == UfsMediaWait::Ready && stale.time == 120 * ms);
  Wait alias {{{20, 20, 1, 2, true}, {60, 60, 1, 1}}};
  assert (ufsWaitForVolume (alias) == UfsMediaWait::Ready && alias.time == 120 * ms);

  Wait missing {{{0, 0, 2, 2}}};
  assert (ufsWaitForVolume (missing) == UfsMediaWait::Timeout && missing.time == 30000 * ms);
  assert (!missing.checks);
  Wait partial {{{29980, 30001, 1, 1}}};
  assert (ufsWaitForVolume (partial) == UfsMediaWait::Timeout && partial.time == 30000 * ms);

  Wait overslept {{{29980, 30001, 1, 1}}};
  overslept.wakeDelayMs = 2;
  assert (ufsWaitForVolume (overslept) == UfsMediaWait::Timeout && overslept.time == 30002 * ms);

  Wait delayedDelivery {{{29980, 29980, 1, 1}}};
  delayedDelivery.deliveryDelayMs = 21;
  assert (ufsWaitForVolume (delayedDelivery) == UfsMediaWait::Timeout && delayedDelivery.volumes[0].releases == 1);

  Wait cancelled {};
  cancelled.errorAt = 20 * ms;
  assert (ufsWaitForVolume (cancelled) == UfsMediaWait::Error && cancelled.time == 20 * ms);
  Wait registrationError {};
  registrationError.errorAt = 0;
  assert (ufsWaitForVolume (registrationError) == UfsMediaWait::Error && !registrationError.time);
}

struct Publisher {
  Wait media;
  std::vector<unsigned> started, discarded;
  std::vector<uint64_t> startTimes;
  uint64_t bsdAtMs = 0;
  bool bsdPresent = true, registrationOK = true, bsdTimeout = false;
  bool bsdErrorLogged = false, mediaDictionaryOK = true;
  uint64_t busyUntil = 0;
  uint64_t now () { return media.now (); }
  bool getBusyState () { return now () < busyUntil; }
  void sleep (uint64_t ns) { media.sleep (ns); }
  void bsdWaitFailed (bool valid) {
    assert (valid == registrationOK && started.empty ());
    bsdErrorLogged = true;
  }
  bool waitForBsd (uint64_t ns, bool &matched) {
    assert (ns == 60000 * ms);
    media.time += bsdAtMs * ms;
    matched = bsdPresent;
    return registrationOK;
  }
  void bsdTimedOut () { bsdTimeout = true; }
  bool start (unsigned i) {
    started.push_back (i);
    startTimes.push_back (media.time);
    return true;
  }
  bool wait (unsigned index) {
    media.query = index + 1;
    auto result = mediaDictionaryOK || index == 0 ? ufsWaitForVolume (media) : UfsMediaWait::Error;
    ufsSettleUnverifiedWindow (result, *this, [this] (unsigned ticksMs) { sleep (ticksMs * ms); });
    return true;
  }
  void discard (unsigned i) { discarded.push_back (i); }
};

void testWindowOrder ()
{
  const char *labels[] = {"OS", "SystemOS"};
  UfsRootPlan plan;
  assert (ufsBuildRootPlan (labels, 2, plan));
  Publisher published {{{{0, 0, 1, 1}, {20, 20, 2, 2}}}, {}, {}, {}};
  assert (ufsPublishAfterBsd (published, plan).phase == UfsRootPhase::Complete);
  assert ((published.started == std::vector<unsigned> {1, 0}));
  assert ((published.startTimes == std::vector<uint64_t> {0, 20 * ms}));
  Publisher lateBsd {{{{0, 0, 1, 1}, {5, 5, 2, 2}}}, {}, {}, {}};
  lateBsd.bsdAtMs = 20;
  assert (ufsPublishAfterBsd (lateBsd, plan).phase == UfsRootPhase::Complete);
  assert ((lateBsd.startTimes == std::vector<uint64_t> {20 * ms, 20 * ms}));
  for (bool valid : {false, true}) {
    Publisher failed {{{{0, 0, 1, 1}, {0, 0, 2, 2}}}, {}, {}, {}};
    failed.media.time = 10 * ms;
    failed.registrationOK = valid;
    failed.bsdAtMs = valid ? 20 : 0;
    failed.bsdPresent = false;
    assert (ufsPublishAfterBsd (failed, plan).phase == UfsRootPhase::Complete);
    assert (failed.bsdErrorLogged && failed.bsdTimeout && failed.discarded.empty ());
    assert ((failed.started == std::vector<unsigned> {1, 0}));
    assert ((failed.startTimes == std::vector<uint64_t> {60010 * ms, 60010 * ms}));
  }
  Publisher bsdTimeout {{{{0, 0, 1, 1}, {0, 0, 2, 2}}}, {}, {}, {}};
  bsdTimeout.bsdAtMs = 60000;
  bsdTimeout.bsdPresent = false;
  assert (ufsPublishAfterBsd (bsdTimeout, plan).phase == UfsRootPhase::Complete && bsdTimeout.bsdTimeout);
  assert (!bsdTimeout.bsdErrorLogged);
  assert ((bsdTimeout.startTimes == std::vector<uint64_t> {60000 * ms, 60000 * ms}));
  Publisher timeout {{{{0, 0, 1, 1}}}, {}, {}, {}};
  assert (ufsPublishAfterBsd (timeout, plan).phase == UfsRootPhase::Complete);
  assert ((timeout.startTimes == std::vector<uint64_t> {0, 30000 * ms}));
  for (uint64_t busyMs : {0U, 720U, 60000U}) {
    Publisher earlyNull {{{{0, 0, 1, 1}}}, {}, {}, {}};
    earlyNull.media.errorAt = 20 * ms;
    earlyNull.busyUntil = busyMs * ms;
    assert (ufsPublishAfterBsd (earlyNull, plan).phase == UfsRootPhase::Complete);
    assert ((earlyNull.started == std::vector<unsigned> {1, 0}) && earlyNull.discarded.empty ());
    const uint64_t nextMs = busyMs == 0 ? 520 : busyMs == 720 ? 720 : 30020;
    assert (earlyNull.startTimes[1] == nextMs * ms);
  }
  Publisher badDictionary {{{{0, 0, 1, 1}}}, {}, {}, {}};
  badDictionary.mediaDictionaryOK = false;
  assert (ufsPublishAfterBsd (badDictionary, plan).phase == UfsRootPhase::Complete);
  assert ((badDictionary.started == std::vector<unsigned> {1, 0}) && badDictionary.discarded.empty ());
  assert (badDictionary.startTimes[1] == 500 * ms);
}
}

int main ()
{
  assert (ufsIsBootVolumeSelector (2, "IOMedia", 1));
  assert (!ufsIsBootVolumeSelector (3, "IOMedia", 1));
  assert (!ufsIsBootVolumeSelector (2, "IOMedia", 2));
  assert (!ufsIsBootVolumeSelector (2, nullptr, 1));
  assert (!ufsIsBootVolumeSelector (2, "IOResources", 1));
  testBsdProperties ();
  testVolumeWait ();
  testWindowOrder ();
}
