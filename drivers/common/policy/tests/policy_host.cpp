// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for Sm8750Policy's portable Policy.h state machine.
#include "Policy.h"
#include <cassert>
#include <cstdio>
#include <string>

using namespace sm8750policy;

static std::string str(const Actions &a)
{
  std::string s;
  for (unsigned i = 0u; i < a.n; ++i) {
    if (!s.empty()) s += ' ';
    const Action &x = a.a[i];
    switch (x.kind) {
      case Kind::root: s += "root:" + std::to_string(x.value); break;
      case Kind::userActive: s += "userActive"; break;
      case Kind::backlightBlank: s += "blBlank:" + std::to_string(x.value); break;
      case Kind::touchBlank: s += "touchBlank:" + std::to_string(x.value); break;
      case Kind::displayPower: s += "dispPwr:" + std::to_string(x.value); break;
    }
  }
  return s;
}

static void testResolveSleep()
{
  bool on = false;
  uint32_t mask = 0u;

  // Legacy "on; ... wake mask 0x13" format.
  assert(resolveSleep(0, "on; state 1, poll 100 ms, wake mask 0x13, idle 0", 0u, 0u, &on, &mask) == SleepSource::kernel);
  assert(on && mask == 0x13u);

  // Leading whitespace and explicit wake mask 0x0 must be honored strictly.
  assert(resolveSleep(0, "  on; state 1, wake mask 0x0, idle 0", 1u, 0x13u, &on, &mask) == SleepSource::kernel);
  assert(on && mask == 0u);

  // Full real-length winZ29 machdep.piano_sleep string (>700 bytes, exceeding the old 640-byte buffer).
  const char *winZ29 =
      "on; state 3, pd=1, pdc=1, disp_rsc=0, rpmh_flush=1, bcm_all=1 (withdrawn=12), "
      "poll 100 ms, wake mask 0x1, max 45 s; suspends 6 (aborted 0), last 1000 ms, "
      "total 6000 ms, s2idle entries 6 (ss1 0 ss2 0 ss3 6, pd_resume 6, pd_err 0, pd_denied 0); "
      "wakes: power-key 0 lid 0 usb 0 volume-down 0 timer 6 other 0; "
      "driver cancels on (0 cancelled, 0 refused); "
      "llcc island1 reserved [early]; "
      "rpmh aosd 6 entries 4.120 s, cxsd 6 entries 4.050 s, ddr 6 entries 4.010 s [@0x48/0x68/0x88]; "
      "smem adsp 6 entries 3.900 s, cdsp 6 entries 5.100 s, modem 0 entries 0.000 s, wpss 6 entries 4.900 s; "
      "rpmh-tx 42 (first tcs0 0x30000=0x1 rb 0x30000=0x1 ok), flush 6 (s:12 w:12 busy:0 err:0), adsp 1; "
      "pdc v3.2 (v3.2+, spi hall:1 spmi:1, irqs hall:0 pon:0 rtc:6 foreign:0)\n";
  assert(std::string(winZ29).size() > 700u);
  assert(resolveSleep(0, winZ29, 0u, 0u, &on, &mask) == SleepSource::kernel);
  assert(on && mask == kWakePowerKey);

  // "on;" format omitting "wake mask " with "power-key" / "pdc=1".
  assert(resolveSleep(0, "on; state 3, pd=1, pdc=1; wakes: power-key 0 timer 2", 0u, 0u, &on, &mask) == SleepSource::kernel);
  assert(on && mask == kWakePowerKey);

  assert(resolveSleep(0, "on; state 3, pd=1, pdc=1, disp_rsc=0", 0u, 0u, &on, &mask) == SleepSource::kernel);
  assert(on && mask == kWakePowerKey);

  assert(resolveSleep(0, "on; state 3, wakes: power-key 1", 0u, 0u, &on, &mask) == SleepSource::kernel);
  assert(on && mask == kWakePowerKey);

  // "on;" format omitting "wake mask ", "power-key", and "pdc=1" -> falls back to argWake, else kWakePowerKey.
  assert(resolveSleep(0, "on; state 3, custom", 0u, 0x3u, &on, &mask) == SleepSource::kernel);
  assert(on && mask == 0x3u);

  assert(resolveSleep(0, "on; state 3, custom", 0u, 0u, &on, &mask) == SleepSource::kernel);
  assert(on && mask == kWakePowerKey);

  // Truncated / empty "wake mask " and "wake mask 0x" at end of string (ASan OOB guard).
  assert(resolveSleep(0, "on; wake mask ", 0u, 0u, &on, &mask) == SleepSource::kernel);
  assert(on && mask == kWakePowerKey);
  assert(resolveSleep(0, "on; wake mask 0x", 0u, 0x3u, &on, &mask) == SleepSource::kernel);
  assert(on && mask == 0x3u);
  assert(resolveSleep(0, "on; wake mask wake mask 0x5", 0u, 0u, &on, &mask) == SleepSource::kernel);
  assert(on && mask == 0x5u);
  assert(resolveSleep(0, "on; wake mask 0xfffffffff wake mask 0x7", 0u, 0u, &on, &mask) == SleepSource::kernel);
  assert(on && mask == 0x7u);
  assert(resolveSleep(0, "on; wake mask 0xfffffffff", 0u, 0u, &on, &mask) == SleepSource::kernel);
  assert(on && mask == kWakePowerKey);

  // Malformed "wake mask ," before a valid "wake mask 0x5".
  assert(resolveSleep(0, "on; wake mask , wake mask 0x5;", 0u, 0u, &on, &mask) == SleepSource::kernel);
  assert(on && mask == 0x5u);

  // "off;" string overrides boot-arg sleep=1.
  assert(resolveSleep(0, "off; state 0, wake mask 0x01", 1u, 0x13u, &on, &mask) == SleepSource::kernel);
  assert(!on && mask == 1u);

  // EPERM falls back to boot-args (and defaults wake mask to kWakePowerKey when argWake==0).
  assert(resolveSleep(kErrPerm, "", 1u, 0x15u, &on, &mask) == SleepSource::bootArgs);
  assert(on && mask == 0x15u);
  assert(resolveSleep(kErrPerm, "", 1u, 0u, &on, &mask) == SleepSource::bootArgs);
  assert(on && mask == kWakePowerKey);

  // ENOENT / ENOMEM / unknown error.
  assert(resolveSleep(kErrNoEnt, "", 1u, 0x15u, &on, &mask) == SleepSource::absent);
  assert(!on && mask == 0u);
  assert(resolveSleep(kErrNoMem, "", 1u, 0x15u, &on, &mask) == SleepSource::unreadable);
  assert(!on && mask == 0u);
  assert(resolveSleep(99, "", 1u, 0x15u, &on, &mask) == SleepSource::unreadable);
  assert(!on && mask == 0u);

  // Deferred/lazy reload: absent/unreadable -> retry; once kernel answers ("on;" or "off;"), stop retrying.
  SleepSource src = resolveSleep(kErrNoEnt, "", 1u, kWakePowerKey, &on, &mask);
  assert(src == SleepSource::absent && !on && mask == 0u);
  assert(shouldRetrySleepQuery(src, on, 1u));
  assert(shouldRetrySleepQuery(src, on, 0u));

  src = resolveSleep(kErrNoMem, "", 0u, kWakePowerKey, &on, &mask);
  assert(src == SleepSource::unreadable && !on && mask == 0u);
  assert(shouldRetrySleepQuery(src, on, 0u));

  src = resolveSleep(0, winZ29, 1u, kWakePowerKey, &on, &mask);
  assert(src == SleepSource::kernel && on && mask == kWakePowerKey);
  assert(!shouldRetrySleepQuery(src, on, 1u));

  src = resolveSleep(0, "off; state 0", 1u, kWakePowerKey, &on, &mask);
  assert(src == SleepSource::kernel && !on && mask == 0u);
  assert(!shouldRetrySleepQuery(src, on, 1u));
  assert(!shouldRetrySleepQuery(src, on, 0u));
}

static void testPowerKeyLevelsAndGuards()
{
  Inputs in{};
  in.screen = Screen::on;
  in.sleepOn = false;

  // Level 1: decisions only -> passThrough.
  {
    Config c{};
    c.act = false;
    Engine e(c);
    Actions out;
    const char *why = "";
    assert(e.powerKey(in, 200u, out, &why) == Key::passThrough && out.n == 0u);
  }

  // Level 2 with powerKey disabled -> passThrough.
  {
    Config c{};
    c.act = true;
    c.powerKey = false;
    Engine e(c);
    Actions out;
    const char *why = "";
    assert(e.powerKey(in, 200u, out, &why) == Key::passThrough && out.n == 0u);
  }

  // Long press (>= 600 ms) always passes through to macOS.
  {
    Config c{};
    c.act = true;
    Engine e(c);
    Actions out;
    const char *why = "";
    assert(e.powerKey(in, 599u, out, &why) == Key::blankDisplay);
    in.blanked = false;
    assert(e.powerKey(in, 600u, out, &why) == Key::passThrough && out.n == 0u);
    assert(e.powerKey(in, 1500u, out, &why) == Key::passThrough && out.n == 0u);
  }
}

static void testPowerKeyBlankToggleAndSleep()
{
  Config c{};
  c.act = true;
  c.powerKey = true;
  c.blankOnNoSleep = true;
  Engine e(c);
  Actions out;
  const char *why = "";

  // 1. sleepOn == false, screen == on, blanked == false -> blank backlight + touch + displayPower(0).
  Inputs in{};
  in.screen = Screen::on;
  in.sleepOn = false;
  in.blanked = false;
  assert(e.powerKey(in, 250u, out, &why) == Key::blankDisplay);
  assert(str(out) == "blBlank:1 touchBlank:1 dispPwr:0");

  // 2. Press again while blanked -> unblank backlight + touch + displayPower(1) + requestUserActive.
  in.blanked = true;
  assert(e.powerKey(in, 250u, out, &why) == Key::unblankDisplay);
  assert(str(out) == "blBlank:0 touchBlank:0 dispPwr:1 userActive");

  // 3. Simulated external display power change resets blanked and Screen::off -> wakeDisplay.
  in.blanked = false;
  in.screen = Screen::off;
  assert(e.powerKey(in, 250u, out, &why) == Key::wakeDisplay);
  assert(str(out) == "dispPwr:1 userActive");

  // 4. Screen::off while blanked -> also clears backlightBlank, touchBlank, displayPower(1) + userActive.
  in.blanked = true;
  assert(e.powerKey(in, 250u, out, &why) == Key::wakeDisplay);
  assert(str(out) == "blBlank:0 touchBlank:0 dispPwr:1 userActive");

  // 5. sleepOn == true, screen == on -> kIOPMSleepNow.
  in.blanked = false;
  in.screen = Screen::on;
  in.sleepOn = true;
  assert(e.powerKey(in, 250u, out, &why) == Key::sleep);
  assert(str(out) == "root:1");

  // 6. sleepOn == true, screen == off -> wakeDisplay.
  in.screen = Screen::off;
  assert(e.powerKey(in, 250u, out, &why) == Key::wakeDisplay);
  assert(str(out) == "dispPwr:1 userActive");

  // 7. sleepOn == false and blankOnNoSleep == false -> passThrough.
  c.blankOnNoSleep = false;
  Engine eNoBlank(c);
  in.screen = Screen::on;
  in.sleepOn = false;
  assert(eNoBlank.powerKey(in, 250u, out, &why) == Key::passThrough && out.n == 0u);
}

static void testDualHallLidOptIn()
{
  // Verified SM8635 TLMM geometry from muyu-live-fdt.dtb + DevProxyPolicy.h.
  static_assert(kTlmmBase == 0x0f100000ULL);
  static_assert(kLidHallGpio == 99u && kTableHallGpio == 100u);
  assert(decodeHallActiveLow(0u) == Lid::closed);
  assert(decodeHallActiveLow(1u) == Lid::open);
  assert(decodeTableFoldedActiveLow(0u));
  assert(!decodeTableFoldedActiveLow(1u));

  // Default Config::lid MUST remain false (opt-in).
  {
    Config def{};
    assert(!def.lid);
    def.act = true;
    Engine e(def);
    Inputs in{};
    in.lid = Lid::closed;
    in.power = Power::battery;
    in.sleepOn = true;
    in.wakeMask = kWakeLid;
    Actions out;
    const char *why = "";
    assert(e.stepLid(in, out, &why) == Close::none && out.n == 0u);
  }

  // Opt-in lid=true: never sleep before seeing lid open once since boot.
  {
    Config c{};
    c.act = true;
    c.lid = true;
    Engine e(c);
    Actions out;
    const char *why = "";
    Inputs in{};
    in.power = Power::battery;
    in.sleepOn = true;
    in.wakeMask = kWakeLid;
    in.lid = Lid::closed;
    assert(e.stepLid(in, out, &why) == Close::lock);
    assert(!e.seenOpen());
    // Now open -> records seenOpen_, enables clamshell sleep.
    in.lid = Lid::open;
    assert(e.stepLid(in, out, &why) == Close::sleep);
    assert(e.seenOpen());
    assert(str(out).find("root:" + std::to_string(kEnableClamshell)) != std::string::npos);
    // Close on battery with sleepOn + kWakeLid -> closes clamshell to sleep.
    in.lid = Lid::closed;
    assert(e.stepLid(in, out, &why) == Close::sleep);
    assert(str(out).find("root:" + std::to_string(kClamshellClosed)) != std::string::npos);
    // Open -> clamshell opened + userActive.
    in.lid = Lid::open;
    assert(e.stepLid(in, out, &why) == Close::sleep);
    assert(str(out).find("root:" + std::to_string(kClamshellOpened)) != std::string::npos);
    assert(str(out).find("userActive") != std::string::npos);
    // Folded flat behind tablet (table_hall=0 -> tableClosed=true) disables clamshell and suppresses false sleep.
    in.lid = Lid::closed;
    in.tableClosed = true;
    assert(e.stepLid(in, out, &why) == Close::lock);
    assert(str(out).find("root:" + std::to_string(kDisableClamshell)) != std::string::npos);
    assert(str(out).find("root:" + std::to_string(kClamshellClosed)) == std::string::npos);
    // External power locks only (never sleeps) and reports AC adaptor connected.
    in.tableClosed = false;
    in.power = Power::external;
    assert(e.stepLid(in, out, &why) == Close::lock);
    assert(str(out).find("root:" + std::to_string(kSetAcAdaptorConnected | kSetValue)) != std::string::npos);
    assert(str(out).find("root:" + std::to_string(kClamshellClosed)) != std::string::npos);
  }

  // Opt-in lid=true with sleepOn=false blanks backlight + touch + displayPower on close and restores on open.
  {
    Config c{};
    c.act = true;
    c.lid = true;
    c.blankOnNoSleep = true;
    Engine e(c);
    Actions out;
    const char *why = "";
    Inputs in{};
    in.power = Power::battery;
    in.sleepOn = false;
    in.lid = Lid::open;
    assert(e.stepLid(in, out, &why) == Close::lock);
    in.lid = Lid::closed;
    assert(e.stepLid(in, out, &why) == Close::lock);
    assert(str(out).find("blBlank:1 touchBlank:1 dispPwr:0") != std::string::npos);
    assert(e.lidBlanked());
    in.lid = Lid::open;
    assert(e.stepLid(in, out, &why) == Close::lock);
    assert(str(out).find("blBlank:0 touchBlank:0 dispPwr:1 userActive") != std::string::npos);
    assert(!e.lidBlanked());
  }
}

static void testSystemWakeAndDedup()
{
  // Parse IOPMrootDomain strings (with and without "piano." prefix).
  assert(parseWakeReasonName("piano.power-key") == WakeReason::powerKey);
  assert(parseWakeReasonName("  piano.power-key") == WakeReason::powerKey);
  assert(parseWakeReasonName("power-key") == WakeReason::powerKey);
  assert(parseWakeReasonName("piano.lid") == WakeReason::lid);
  assert(parseWakeReasonName("piano.usb") == WakeReason::usb);
  assert(parseWakeReasonName("piano.volume-down") == WakeReason::volumeDown);
  assert(parseWakeReasonName("piano.timer") == WakeReason::timer);
  assert(parseWakeReasonName("piano.irq") == WakeReason::irq);
  assert(parseWakeReasonName("piano.keyboard") == WakeReason::keyboard);
  assert(parseWakeReasonName("piano.aborted") == WakeReason::aborted);
  assert(parseWakeReasonName("piano.cancelled") == WakeReason::cancelled);
  assert(parseWakeReasonName("piano.none") == WakeReason::none);
  assert(parseWakeReasonName("piano.") == WakeReason::unknown);
  assert(parseWakeReasonName("power-key-extra") == WakeReason::unknown);
  assert(parseWakeReasonName("") == WakeReason::unknown);
  assert(parseWakeReasonName(nullptr) == WakeReason::unknown);

  // Parse machdep.piano_sleep: must use "last <M> ms by <reason>", never cumulative "wakes:".
  WakeReason r = WakeReason::unknown;
  uint32_t suspends = 0u;
  bool hasSuspends = false;
  bool hasLastBy = false;

  const char *pwrKeyStr =
      "on; state 3, pd=1, pdc=1, disp_rsc=0, rpmh_flush=1, bcm_all=1 (withdrawn=12), "
      "mmcx_rel=1(d=0,v=0), poll 100 ms, wake mask 0x1, max 3600 s; suspends 1 (aborted 0), "
      "last 622043 ms by power-key, total 622043 ms; wakes: power-key 1 lid 0 usb 0 "
      "volume-down 0 timer 0 irq 0 keyboard 0 cancelled 0\n";
  parseSleepLastWake(pwrKeyStr, &r, &suspends, &hasSuspends, &hasLastBy);
  assert(r == WakeReason::powerKey && hasSuspends && suspends == 1u && hasLastBy);

  const char *timerAfterPwrStr =
      "on; state 3, pd=1, pdc=1; suspends 2 (aborted 0), last 120002 ms by timer, total 221286 ms; "
      "wakes: power-key 1 lid 0 timer 1\n";
  parseSleepLastWake(timerAfterPwrStr, &r, &suspends, &hasSuspends, &hasLastBy);
  assert(r == WakeReason::timer && hasSuspends && suspends == 2u && hasLastBy);

  const char *abortedAfterPwrStr =
      "on; state 3; suspends 3 (aborted 1), last 0 ms by aborted, total 221286 ms; wakes: power-key 1\n";
  parseSleepLastWake(abortedAfterPwrStr, &r, &suspends, &hasSuspends, &hasLastBy);
  assert(r == WakeReason::aborted && hasSuspends && suspends == 3u && hasLastBy);

  const char *cancelledStr =
      "on; state 3; suspends 4 (aborted 1), last 0 ms by cancelled, total 221286 ms; wakes: power-key 1 cancelled 1\n";
  parseSleepLastWake(cancelledStr, &r, &suspends, &hasSuspends, &hasLastBy);
  assert(r == WakeReason::cancelled && hasSuspends && suspends == 4u && hasLastBy);

  const char *lidStr =
      "on; state 3; suspends 5 (aborted 1), last 3000 ms by lid, total 224286 ms; wakes: power-key 1 lid 1\n";
  parseSleepLastWake(lidStr, &r, &suspends, &hasSuspends, &hasLastBy);
  assert(r == WakeReason::lid && hasSuspends && suspends == 5u && hasLastBy);

  // String omitting " by " must NOT match "power-key" inside cumulative "wakes:".
  const char *noByStr =
      "on; state 3; suspends 6 (aborted 0), last 1000 ms, total 6000 ms; wakes: power-key 1 timer 5\n";
  parseSleepLastWake(noByStr, &r, &suspends, &hasSuspends, &hasLastBy);
  assert(r == WakeReason::none && hasSuspends && suspends == 6u && !hasLastBy);

  // Explicit "by none" / unknown token reports hasLastBy=true (avoid stale IOPMrootDomain fallback).
  parseSleepLastWake("suspends 7, last 5 ms by none", &r, &suspends, &hasSuspends, &hasLastBy);
  assert(r == WakeReason::none && hasSuspends && suspends == 7u && hasLastBy);

  // Leading delimiter guard: embedded prefixes must NOT match.
  parseSleepLastWake("my_suspends 9, my_last 5 ms by power-key", &r, &suspends, &hasSuspends, &hasLastBy);
  assert(r == WakeReason::none && !hasSuspends && !hasLastBy);

  // Truncated / malformed / overflow safety.
  parseSleepLastWake("suspends 999999999999999, last 5 ms by ", &r, &suspends, &hasSuspends, &hasLastBy);
  assert(r == WakeReason::none && !hasSuspends && !hasLastBy);
  parseSleepLastWake("last 5 ms by power-key", &r, &suspends, &hasSuspends, &hasLastBy);
  assert(r == WakeReason::powerKey && !hasSuspends && hasLastBy);
  parseSleepLastWake("last 5 ms by very_long_unexpected_reason_token_name_overflow", &r, &suspends, &hasSuspends,
                     &hasLastBy);
  assert(r == WakeReason::unknown && !hasSuspends && hasLastBy);

  // Decisions-only (act=false) never emits requestUserActive.
  {
    Config c{};
    c.act = false;
    Engine e(c);
    Inputs in{};
    in.screen = Screen::off;
    in.sleepOn = true;
    Actions out;
    const char *why = "";
    assert(!e.systemWake(in, WakeReason::powerKey, 1000u, 1u, true, out, &why) && out.n == 0u);
  }

  // Interactive wake behavior (lid disabled, default).
  {
    Config c{};
    c.act = true;
    c.lid = false;
    Engine e(c);
    Actions out;
    const char *why = "";
    Inputs in{};
    in.sleepOn = true;

    // 1. power-key wake with Screen::off -> requestUserActive immediately!
    in.screen = Screen::off;
    assert(e.systemWake(in, WakeReason::powerKey, 10000u, 1u, true, out, &why));
    assert(str(out) == "userActive");

    // 2. Duplicate notification for same suspend count -> ignored.
    assert(!e.systemWake(in, WakeReason::powerKey, 10050u, 1u, true, out, &why) && out.n == 0u);

    // 3. Duplicate/trailing power-key press within dedup window right after s2idle wake
    //    must NOT immediately sleep (kIOPMSleepNow) or double-fire requestUserActive!
    in.screen = Screen::on;
    assert(e.powerKey(in, 200u, out, &why, 10200u) == Key::suppress && out.n == 0u);
    in.screen = Screen::off;
    assert(e.powerKey(in, 200u, out, &why, 10500u) == Key::suppress && out.n == 0u);
    in.screen = Screen::unknown;
    assert(e.powerKey(in, 200u, out, &why, 10000u + kPostWakePowerKeyDedupMs - 1u) == Key::suppress && out.n == 0u);

    // 4. Long press (>= 600 ms) still passes through to macOS even inside dedup window.
    in.screen = Screen::on;
    assert(e.powerKey(in, kLongPressMs, out, &why, 10200u) == Key::passThrough && out.n == 0u);

    // 4b. Unset/zero nowMs (< lastPowerKeyWakeMs_) does NOT suppress; in.blanked == true still wakes.
    assert(e.powerKey(in, 200u, out, &why, 0u) == Key::sleep && str(out) == "root:1");
    in.blanked = true;
    in.screen = Screen::off;
    assert(e.powerKey(in, 200u, out, &why, 10200u) == Key::wakeDisplay);
    assert(str(out) == "blBlank:0 touchBlank:0 dispPwr:1 userActive");
    in.blanked = false;
    in.screen = Screen::on;

    // 5. After dedup window expires, short press sleeps normally again.
    assert(e.powerKey(in, 200u, out, &why, 10000u + kPostWakePowerKeyDedupMs) == Key::sleep);
    assert(str(out) == "root:1");

    // 6. power-key wake with Screen::on -> still emits requestUserActive (guarantees FullWake exit from DarkWake).
    in.screen = Screen::on;
    assert(e.systemWake(in, WakeReason::powerKey, 15000u, 2u, true, out, &why));
    assert(str(out) == "userActive");

    // 7. timer wake right after (even if mach_absolute_time barely moved!) -> does NOT emit requestUserActive,
    //    AND clears stale post-wake dedup window so a real press afterwards sleeps normally.
    assert(!e.systemWake(in, WakeReason::timer, 15100u, 3u, true, out, &why) && out.n == 0u);
    assert(e.powerKey(in, 200u, out, &why, 15200u) == Key::sleep);
    assert(str(out) == "root:1");

    // 8. aborted and cancelled wakes -> do NOT emit requestUserActive.
    assert(!e.systemWake(in, WakeReason::aborted, 16000u, 4u, true, out, &why) && out.n == 0u);
    assert(!e.systemWake(in, WakeReason::cancelled, 17000u, 5u, true, out, &why) && out.n == 0u);
    assert(!e.systemWake(in, WakeReason::none, 18000u, 6u, true, out, &why) && out.n == 0u);

    // 9. hasSuspends == false / suspends == 0u must NOT poison lastWakeSuspends_.
    assert(e.systemWake(in, WakeReason::powerKey, 19000u, 0u, false, out, &why));
    assert(str(out) == "userActive");
    assert(e.systemWake(in, WakeReason::powerKey, 20000u, 0u, true, out, &why));
    assert(str(out) == "userActive");
    assert(e.systemWake(in, WakeReason::powerKey, 21000u, 7u, true, out, &why));
    assert(str(out) == "userActive");
  }

  {
    Config c{};
    c.act = c.lid = true;
    Engine e(c);
    Actions out;
    Inputs in{};
    in.blanked = true;
    in.screen = Screen::off;
    in.lid = Lid::open;
    const char *why = "";
    assert(!e.systemWake(in, WakeReason::timer, 10, 1, true, out, &why) && !out.n);
    assert(e.systemWake(in, WakeReason::powerKey, 20, 2, true, out, &why));
    assert(str(out) == "dispPwr:1 touchBlank:0 blBlank:0 userActive");
    assert(e.systemWake(in, WakeReason::lid, 30, 3, true, out, &why));
    assert(str(out) == "dispPwr:1 touchBlank:0 blBlank:0 userActive");
    assert(e.systemWake(in, WakeReason::powerKey, 32, 4, true, out, &why, nullptr, true));
    assert(str(out) == "dispPwr:1 touchBlank:0 blBlank:0");
    in.blanked = false;
    assert(e.systemWake(in, WakeReason::powerKey, 34, 5, true, out, &why, nullptr, true) && !out.n);
    in.lid = Lid::closed;
    assert(!e.systemWake(in, WakeReason::powerKey, 40, 6, true, out, &why) && !out.n);
  }

  // Lid semantics: power-key / lid wake when lid is closed stays dark; folded table_hall or open lid wakes.
  {
    Config c{};
    c.act = true;
    c.lid = true;
    Engine e(c);
    Actions out;
    const char *why = "";
    Inputs in{};
    in.sleepOn = true;
    in.screen = Screen::off;

    // Lid closed, not folded back: power-key and lid stay dark (and do NOT arm dedup).
    in.lid = Lid::closed;
    in.tableClosed = false;
    assert(!e.systemWake(in, WakeReason::powerKey, 5000u, 1u, true, out, &why) && out.n == 0u);
    assert(!e.systemWake(in, WakeReason::lid, 5100u, 2u, true, out, &why) && out.n == 0u);
    in.screen = Screen::on;
    assert(e.powerKey(in, 200u, out, &why, 5200u) == Key::sleep);

    // Lid closed but folded flat behind tablet (tableClosed=true): power-key wakes.
    in.screen = Screen::off;
    in.tableClosed = true;
    assert(e.systemWake(in, WakeReason::powerKey, 6000u, 3u, true, out, &why));
    assert(str(out) == "userActive");

    // Lid open: lid wake emits requestUserActive.
    in.lid = Lid::open;
    in.tableClosed = false;
    assert(e.systemWake(in, WakeReason::lid, 7000u, 4u, true, out, &why));
    assert(str(out) == "userActive");
  }
}

static void testWakeRaceBoundedRetry()
{
  Config c{};
  c.act = true;
  c.lid = false;
  Engine e(c);
  Actions out;
  const char *why = "";
  Inputs in{};
  in.sleepOn = true;
  in.screen = Screen::off;
  bool stale = false;
  WakeRetryState retry;

  // Cycle 1 completes cleanly with suspends=1.
  retry.armNewWake();
  assert(retry.due(1000u));
  assert(e.systemWake(in, WakeReason::powerKey, 1000u, 1u, true, out, &why, &stale));
  assert(!stale && str(out) == "userActive");
  assert(!retry.onResult(stale, 1000u) && !retry.pending);

  // Cycle 2 wakes before kernel bumps suspends (still reads 1): retry 1 scheduled at +30 ms.
  retry.armNewWake();
  assert(!e.systemWake(in, WakeReason::powerKey, 5000u, 1u, true, out, &why, &stale));
  assert(stale && out.n == 0u);
  assert(retry.onResult(stale, 5000u) && retry.pending && retry.retries == 1u);
  assert(!retry.due(5000u) && !retry.due(5029u) && retry.due(5030u));

  // Non-forced check (e.g. power-key wake path with forceRetry=false) before +30 ms does not consume retry.
  const bool forceRetry = false;
  assert(!forceRetry && !retry.due(5015u) && retry.pending && retry.retries == 1u);

  // Retry 1 still reads stale suspends=1: retry 2 scheduled at +30 ms.
  assert(!e.systemWake(in, WakeReason::powerKey, 5030u, 1u, true, out, &why, &stale));
  assert(stale && out.n == 0u);
  assert(retry.onResult(stale, 5030u) && retry.pending && retry.retries == 2u);
  assert(!retry.due(5059u) && retry.due(5060u));

  // Retry 2 observes bumped suspends=2: emits requestUserActive and clears retry state.
  assert(e.systemWake(in, WakeReason::powerKey, 5060u, 2u, true, out, &why, &stale));
  assert(!stale && str(out) == "userActive");
  assert(!retry.onResult(stale, 5060u) && !retry.pending && retry.retries == 0u);

  // Genuine duplicate notification for same suspend=2 exhausts after kWakeRetryMax (2) retries.
  retry.armNewWake();
  for (uint32_t i = 0u; i < kWakeRetryMax; ++i) {
    const uint64_t t = 9000u + uint64_t(i) * kWakeRetryDelayMs;
    assert(!e.systemWake(in, WakeReason::powerKey, t, 2u, true, out, &why, &stale) && stale);
    assert(retry.onResult(stale, t) && retry.retries == i + 1u);
  }
  const uint64_t finalT = 9000u + uint64_t(kWakeRetryMax) * kWakeRetryDelayMs;
  assert(!e.systemWake(in, WakeReason::powerKey, finalT, 2u, true, out, &why, &stale) && stale);
  assert(!retry.onResult(stale, finalT) && !retry.pending && retry.retries == 0u);

  // New wake notification while retry is armed resets retry count and runs immediately.
  retry.armNewWake();
  assert(!e.systemWake(in, WakeReason::powerKey, 12000u, 2u, true, out, &why, &stale) && stale);
  assert(retry.onResult(stale, 12000u) && retry.retries == 1u);
  retry.armNewWake();
  assert(retry.pending && retry.retries == 0u && retry.due(12001u));
  assert(e.systemWake(in, WakeReason::powerKey, 12001u, 3u, true, out, &why, &stale) && !stale);
  assert(!retry.onResult(stale, 12001u) && !retry.pending);

  // clear() cancels an armed retry (used on power-key transitions and stop()).
  retry.armNewWake();
  assert(!e.systemWake(in, WakeReason::powerKey, 15000u, 3u, true, out, &why, &stale) && stale);
  assert(retry.onResult(stale, 15000u) && retry.pending && retry.retries == 1u);
  retry.clear();
  assert(!retry.pending && retry.retries == 0u && retry.nextRetryMs == 0u && !retry.due(16000u));

  // Non-acting level (sm8750-policy=1) never sets staleSuspend / never schedules retries.
  Config dry{};
  dry.act = false;
  Engine dryEngine(dry);
  stale = true;
  assert(!dryEngine.systemWake(in, WakeReason::powerKey, 1000u, 1u, true, out, &why, &stale) && !stale);
}

static void testPowerPolicySettings()
{
  PowerPolicyState ps;
  assert(ps.effectiveMode == kPowerModeAuto);
  assert(ps.mask == kPmSettingsDefault);
  // Non-mode settings do not change effectiveMode.
  assert(!ps.applySetting(kPmBitWakeOnClamshell, false));
  assert(ps.effectiveMode == kPowerModeAuto);
  // ProMode -> High.
  assert(ps.applySetting(kPmBitProMode, true));
  assert(ps.effectiveMode == kPowerModeHigh);
  // SilentRunning wins over ProMode for thermal/power safety.
  assert(ps.applySetting(kPmBitSilentRunning, true));
  assert(ps.effectiveMode == kPowerModeLow);
  // Clearing SilentRunning reveals ProMode again.
  assert(ps.applySetting(kPmBitSilentRunning, false));
  assert(ps.effectiveMode == kPowerModeHigh);
  // Explicit userspace override wins over PMSettings.
  assert(ps.setUserMode(kPowerModeAuto));
  assert(!ps.applySetting(kPmBitSilentRunning, true));
  assert(ps.effectiveMode == kPowerModeAuto);
  assert(!ps.setUserMode(99u));
  ps.setAcConnected(true);
  assert((ps.mask & kPmBitAcConnected) != 0u);
  ps.setAcConnected(false);
  assert((ps.mask & kPmBitAcConnected) == 0u);
}

static void testPowerButtonStretch420ms()
{
  PowerButtonStretch st;
  // Brief 50 ms tap is stretched to 420 ms.
  assert(st.update(true, false, 1000u));
  assert(!st.needsReleaseTimer());
  assert(st.update(false, false, 1050u));
  assert(st.needsReleaseTimer() && st.holdUntilMs == 1420u);
  assert(!st.tick(1419u) && st.outDown);
  assert(st.tick(1420u) && !st.outDown && !st.needsReleaseTimer());

  // Long physical hold > 420 ms releases immediately.
  assert(st.update(true, false, 2000u));
  assert(!st.update(false, false, 2500u));
  assert(!st.needsReleaseTimer());

  // Wake swallow cancels stretched hold immediately.
  assert(st.update(true, false, 3000u));
  assert(st.update(false, false, 3050u));
  assert(st.needsReleaseTimer());
  assert(!st.update(false, true, 3100u));
  assert(!st.outDown && !st.needsReleaseTimer());
}

static void testWakeAntiFlashGate()
{
  WakeAntiFlashGate g;
  g.arm(true, 100u, 1000u);
  assert(!g.poll(true, 100u, 1050u));
  assert(!g.poll(true, 101u, 1100u));
  // 2nd new frame releases backlight exactly once.
  assert(g.poll(true, 102u, 1150u));
  assert(!g.poll(true, 103u, 1200u));

  // Wrap-around safe unsigned frame subtraction.
  g.arm(true, 0xffffffffu, 2000u);
  assert(!g.poll(true, 0u, 2050u));
  assert(g.poll(true, 1u, 2100u));

  // Timeout fallback (1500 ms) when compositor presents no new frames.
  g.arm(true, 50u, 3000u);
  assert(!g.poll(true, 50u, 4499u));
  assert(g.poll(true, 50u, 4500u));

  // Blind fallback (600 ms) when swap counter is unavailable.
  g.arm(false, 0u, 5000u);
  assert(!g.poll(false, 0u, 5599u));
  assert(g.poll(false, 0u, 5600u));
}

static void testAdaptiveLidPollCadence()
{
  // System asleep -> 0 ms (parked on lock, zero timer wakeups).
  assert(lidPollIntervalMs(true, false, true, 0u) == 0u);
  assert(lidPollIntervalMs(true, true, false, 99999u) == 0u);

  // Recent Hall edge (< 5 s) -> 250 ms responsive burst.
  assert(lidPollIntervalMs(false, false, true, 0u) == kLidPollFastMs);
  assert(lidPollIntervalMs(false, true, true, kLidPollFastHoldMs - 1u) == kLidPollFastMs);

  // Steady state after 5 s: 1000 ms display on, 2000 ms display off/blanked.
  assert(lidPollIntervalMs(false, false, true, kLidPollFastHoldMs) == kLidPollIdleMs);
  assert(lidPollIntervalMs(false, true, true, kLidPollFastHoldMs) == kLidPollBlankedMs);

  // Never saw an edge yet: immediately uses idle/blanked cadence (not 4 Hz).
  assert(lidPollIntervalMs(false, false, false, 0u) == kLidPollIdleMs);
  assert(lidPollIntervalMs(false, true, false, 0u) == kLidPollBlankedMs);
}

static void testSleepCancelTimestampGate()
{
  // Dual-Hall effective lid closure: table_hall folded flat behind tablet suppresses lid close.
  assert(!isEffectiveLidClosed(false, Lid::closed, false));
  assert(!isEffectiveLidClosed(true, Lid::open, false));
  assert(isEffectiveLidClosed(true, Lid::closed, false));
  assert(!isEffectiveLidClosed(true, Lid::closed, true));

  // WillSleep timestamp update predicates.
  assert(shouldClearCancelWakeOnWillSleep(0ULL, 10000ULL));
  assert(!shouldClearCancelWakeOnWillSleep(8000ULL, 10000ULL));
  assert(!shouldClearCancelWakeOnWillSleep(5000ULL, 10000ULL));
  assert(shouldClearCancelWakeOnWillSleep(4999ULL, 10000ULL));
  assert(shouldClearCancelWakeOnWillSleep(12000ULL, 10000ULL));

  assert(shouldOverwriteSleepEnterOnWillSleep(0ULL, 10000ULL));
  assert(!shouldOverwriteSleepEnterOnWillSleep(8000ULL, 10000ULL));
  assert(!shouldOverwriteSleepEnterOnWillSleep(5000ULL, 10000ULL));
  assert(shouldOverwriteSleepEnterOnWillSleep(4999ULL, 10000ULL));
  assert(shouldOverwriteSleepEnterOnWillSleep(12000ULL, 10000ULL));

  // User-wake cancel window (Screen::off or sleep within 45 s).
  assert(shouldCancelSleepOnUserWake(Screen::off, 0ULL, 0ULL, 10000ULL));
  assert(!shouldCancelSleepOnUserWake(Screen::on, 0ULL, 0ULL, 10000ULL));
  assert(shouldCancelSleepOnUserWake(Screen::on, 1000ULL, 0ULL, 45999ULL));
  assert(!shouldCancelSleepOnUserWake(Screen::on, 1000ULL, 0ULL, 46000ULL));
  assert(shouldCancelSleepOnUserWake(Screen::on, 0ULL, 1000ULL, 45999ULL));
  assert(!shouldCancelSleepOnUserWake(Screen::on, 0ULL, 1000ULL, 46000ULL));

  // setPowerState(kOff) race-safe sleep-cancel gate (PR #16 b4729f4):
  // 1. User wake AFTER sleepEnterMs with lid open -> cancel.
  assert(shouldCancelSleepInPowerOff(true, true, Lid::open, false, 10000ULL, 10200ULL, 10500ULL));
  assert(shouldCancelSleepInPowerOff(true, true, Lid::open, false, 10000ULL, 10000ULL, 10000ULL));
  // 2. Stale pre-sleep wakeMs < sleepEnterMs (e.g. idle/menu sleep after an earlier wake) -> NEVER cancel!
  assert(!shouldCancelSleepInPowerOff(true, true, Lid::open, false, 10000ULL, 9999ULL, 10500ULL));
  // 3. Clamshell sleep with lid closed -> NEVER cancel!
  assert(!shouldCancelSleepInPowerOff(true, true, Lid::closed, false, 10000ULL, 10200ULL, 10500ULL));
  // 4. Dual-Hall cover folded behind tablet (tableClosed=true) -> NOT clamshell, allow cancel.
  assert(shouldCancelSleepInPowerOff(true, true, Lid::closed, true, 10000ULL, 10200ULL, 10500ULL));
  // 5. Decisions-only (act=false), zero stamps, or expired 45 s window -> NEVER cancel.
  assert(!shouldCancelSleepInPowerOff(false, true, Lid::open, false, 10000ULL, 10200ULL, 10500ULL));
  assert(!shouldCancelSleepInPowerOff(true, true, Lid::open, false, 0ULL, 10200ULL, 10500ULL));
  assert(!shouldCancelSleepInPowerOff(true, true, Lid::open, false, 10000ULL, 0ULL, 10500ULL));
  assert(!shouldCancelSleepInPowerOff(true, true, Lid::open, false, 10000ULL, 10200ULL, 10200ULL + kSleepCancelWindowMs));

  // Instant double-tap power-key wake within 1500 ms of fSleepAskedMs (before Screen::off arrives).
  assert(shouldTreatPowerKeyAsScreenOff(Screen::on, 5000ULL, 0ULL, 5300ULL));
  assert(shouldTreatPowerKeyAsScreenOff(Screen::on, 5000ULL, 4999ULL, 6499ULL));
  assert(!shouldTreatPowerKeyAsScreenOff(Screen::on, 5000ULL, 0ULL, 6500ULL));
  // Not triggered if a wake occurred after sleepAskedMs (e.g. post-s2idle wake where mach_absolute_time froze).
  assert(!shouldTreatPowerKeyAsScreenOff(Screen::on, 5000ULL, 5100ULL, 5200ULL));
  assert(!shouldTreatPowerKeyAsScreenOff(Screen::off, 5000ULL, 0ULL, 5300ULL));

  // Verify double-tap feeds into Engine::powerKey -> Key::wakeDisplay instead of second Key::sleep.
  {
    Config c{};
    c.act = true;
    Engine e(c);
    Inputs in{};
    in.screen = Screen::on;
    in.sleepOn = true;
    if (shouldTreatPowerKeyAsScreenOff(in.screen, 5000ULL, 0ULL, 5400ULL)) {
      in.screen = Screen::off;
    }
    Actions out;
    const char *why = "";
    assert(e.powerKey(in, 200u, out, &why, 5400ULL) == Key::wakeDisplay);
    assert(str(out) == "dispPwr:1 userActive");
  }

  // External piano-policy-user-wake gate (500 ms post-sleep guard, 250 ms debounce, dual-Hall lid check).
  assert(!shouldAcceptUserWake(true, Lid::open, false, Screen::on, false, 0ULL, 0ULL, 10000ULL));
  assert(shouldAcceptUserWake(true, Lid::open, false, Screen::off, false, 0ULL, 0ULL, 10000ULL));
  assert(shouldAcceptUserWake(true, Lid::open, false, Screen::on, true, 0ULL, 0ULL, 10000ULL));
  assert(!shouldAcceptUserWake(true, Lid::closed, false, Screen::off, false, 0ULL, 0ULL, 10000ULL));
  assert(shouldAcceptUserWake(true, Lid::closed, true, Screen::off, false, 0ULL, 0ULL, 10000ULL));
  assert(!shouldAcceptUserWake(true, Lid::open, false, Screen::off, false, 9600ULL, 0ULL, 10099ULL));
  assert(shouldAcceptUserWake(true, Lid::open, false, Screen::off, false, 9600ULL, 0ULL, 10100ULL));
  assert(!shouldAcceptUserWake(true, Lid::open, false, Screen::off, false, 0ULL, 9800ULL, 10049ULL));
  assert(shouldAcceptUserWake(true, Lid::open, false, Screen::off, false, 0ULL, 9800ULL, 10050ULL));
}

int main()
{
  testResolveSleep();
  testPowerKeyLevelsAndGuards();
  testPowerKeyBlankToggleAndSleep();
  testDualHallLidOptIn();
  testSystemWakeAndDedup();
  testWakeRaceBoundedRetry();
  testPowerPolicySettings();
  testPowerButtonStretch420ms();
  testWakeAntiFlashGate();
  testAdaptiveLidPollCadence();
  testSleepCancelTimestampGate();
  std::printf("policy_host: all passed\n");
  return 0;
}
