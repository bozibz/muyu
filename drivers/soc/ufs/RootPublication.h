// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro @ 2438556c77c90c22c7b76e57eb8b40c44b35f1af, package/NativeUfs/RootPublication.h
// leozhang, 2026-11-18: video: dispose output surface references without stopping the task client
#pragma once
// Shared production lifecycle decisions; adapters own IOKit objects and waits.
struct UfsRootPlan { unsigned count = 0, order[4] = {}; };
static bool ufsBuildRootPlan (const char *const *names, unsigned count, UfsRootPlan &plan)
{
  plan = {};
  if (!names || count < 2 || count > 4) return false;
  unsigned system = count, os = count;
  for (unsigned i = 0; i < count; ++i) {
    if (!names[i] || !names[i][0]) return false;
    for (unsigned j = 0; j < i; ++j) if (!strcmp (names[i], names[j])) return false;
    if (!strcmp (names[i], "SystemOS")) system = i;
    if (!strcmp (names[i], "OS")) os = i;
  }
  if (system == count || os == count) return false;
  plan.order[0] = system;
  unsigned position = 1;
  for (unsigned i = 0; i < count; ++i) if (i != system && i != os) plan.order[position++] = i;
  plan.order[position] = os;
  plan.count = count;
  return true;
}
enum class UfsRootPhase { Complete, Prepare, Identity, Schedule, Start, Media };
struct UfsRootPublicationResult {
  UfsRootPhase phase;
  unsigned index;
  unsigned published;
};
template <class Ops> static void ufsDiscardPrepared (Ops &ops, unsigned count)
{
  while (count) ops.discard (--count);
}
template <class Ops>
static UfsRootPublicationResult ufsPrepareRootWindows (Ops &ops, unsigned count)
{
  if (count < 2 || count > 4) return { UfsRootPhase::Prepare, 0, 0 };
  for (unsigned i = 0; i < count; ++i) {
    if (!ops.prepare (i)) {
      // Include a partially allocated/initialized current object.
      ufsDiscardPrepared (ops, i + 1);
      return { UfsRootPhase::Prepare, i, 0 };
    }
  }
  if (!ops.validate ()) {
    ufsDiscardPrepared (ops, count);
    return { UfsRootPhase::Identity, count, 0 };
  }
  if (!ops.schedule ()) {
    ufsDiscardPrepared (ops, count);
    return { UfsRootPhase::Schedule, count, 0 };
  }
  return { UfsRootPhase::Complete, count, 0 };
}
template <class Ops>
static UfsRootPublicationResult ufsPublishRootWindows (Ops &ops, const UfsRootPlan &plan)
{
  unsigned published = 0;
  for (unsigned position = 0; position < plan.count; ++position) {
    unsigned index = plan.order[position];
    bool started = ops.start (index);
    if (!started || !ops.wait (index)) {
      // Keep already-started objects alive: their asynchronous clients may
      // still own I/O. Only discard windows that have never been published.
      unsigned first = position + (started ? 1 : 0);
      for (unsigned p = plan.count; p > first; --p) ops.discard (plan.order[p - 1]);
      return { started ? UfsRootPhase::Media : UfsRootPhase::Start, index, published + (started ? 1U : 0U) };
    }
    ++published;
  }
  return { UfsRootPhase::Complete, plan.count, published };
}
// XNU matches the IOBSD resource before any APFS window can start. Preserve
// the original deadline even if a strict matching dictionary or wait fails.
template <class Ops>
static UfsRootPublicationResult ufsPublishAfterBsd (Ops &ops, const UfsRootPlan &plan)
{
  // NativeUfs.cpp:2126 at fe12bdc gives IOBSD 60 s before publishing anyway.
  constexpr uint64_t timeout = 60ULL * 1000000000;
  const uint64_t deadline = ops.now () + timeout;
  bool matched = false;
  const bool valid = ops.waitForBsd (timeout, matched);
  if (!valid || !matched) {
    if (!valid || ops.now () < deadline) ops.bsdWaitFailed (valid);
    for (uint64_t now = ops.now (); now < deadline; now = ops.now ())
      ops.sleep (deadline - now);
    ops.bsdTimedOut ();
  }
  return ufsPublishRootWindows (ops, plan);
}
// A same-UUID IOMedia is ready only when its parent traversal reaches the
// actual verified window. An invalid or overlong iterator fails closed.
template <class Iterator, class Entry>
static bool ufsMediaHasAncestor (Iterator &iterator, Entry *window)
{
  for (unsigned steps = 0; steps < 256 && iterator.isValid (); ++steps) {
    auto *entry = iterator.getNextObject ();
    if (!entry) return false;
    if (entry == window) return iterator.isValid ();
  }
  return false;
}

// Shape emitted by the ADT builder. Never drop extra XNU matching constraints.
static inline bool ufsIsBootVolumeSelector (unsigned keys, const char *provider, unsigned properties)
{
  return keys == 2 && provider && !strcmp (provider, "IOMedia") && properties == 1;
}

template <class Properties>
static bool ufsHasBsdVolume (const Properties &properties, const char *wanted)
{
  const char *uuid = properties.string ("UUID");
  const char *name = properties.string (kIOBSDNameKey);
  return uuid && !strcmp (uuid, wanted) && name && name[0] &&
    properties.number (kIOBSDMajorKey) && properties.number (kIOBSDMinorKey);
}

// A matched volume can precede its BSD properties. Only this exceptional case
// needs the existing 100 ms media recheck, within the same 30 s window budget.
enum class UfsMediaWait { Ready, Timeout, Error };

// Without a usable notification, preserve the original bounded busy wait.
template <class Device, class Sleep>
static unsigned ufsSettleUnverifiedWindow (UfsMediaWait result, Device &device, Sleep sleep)
{
  unsigned tick = 0;
  // NativeUfs.cpp:2149-2154 at fe12bdc gave matching five 100 ms ticks, and up to 300 while busy.
  if (result == UfsMediaWait::Error)
    for (; tick < 300 && (tick < 5 || device.getBusyState ()); ++tick) sleep (100);
  return tick;
}

template <class Ops>
static UfsMediaWait ufsWaitForVolume (Ops &ops)
{
  constexpr uint64_t ms = 1000000;
  const uint64_t deadline = ops.now () + 30000 * ms;
  auto *media = ops.wait (30000 * ms);
  if (!media) return ops.now () >= deadline ? UfsMediaWait::Timeout : UfsMediaWait::Error;
  const bool ready = ops.now () < deadline && ops.ready (media);
  media->release ();
  if (ops.now () >= deadline) return UfsMediaWait::Timeout;
  if (ready) return UfsMediaWait::Ready;
  while (ops.now () < deadline) {
    const bool found = ops.findReady ();
    const uint64_t now = ops.now ();
    if (now >= deadline) break;
    if (found) return UfsMediaWait::Ready;
    const uint64_t remaining = deadline - now;
    // NativeUfs.cpp:2150-2151 at fe12bdc used 300 checks spaced 100 ms apart, a 30 s budget.
    ops.sleep (remaining < 100 * ms ? remaining : 100 * ms);
  }
  return UfsMediaWait::Timeout;
}
