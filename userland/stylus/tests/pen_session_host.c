// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan unit tests for PenSession.h (userland/stylus).
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "PenSession.h"
#include "PenForce.h"

static void testCandidateAndStandardUuids(void)
{
    assert(strcmp(MUYU_PEN_GATT_HID_SERVICE, "1812") == 0);
    assert(strcmp(MUYU_PEN_GATT_BATTERY_SERVICE, "180F") == 0);
    assert(strcmp(MUYU_PEN_GATT_BATTERY_LEVEL, "2A19") == 0);
    assert(strcmp(MUYU_PEN_GATT_DEVICE_INFO, "180A") == 0);
    assert(strcmp(MUYU_PEN_GATT_FW_REVISION, "2A26") == 0);

    assert(muyu_pen_is_candidate("Xiaomi Focus Pen"));
    assert(muyu_pen_is_candidate("xiaomi focus pen pro"));
    assert(muyu_pen_is_candidate("Xiaomi Smart Pen (2nd Gen)"));
    assert(muyu_pen_is_candidate("Focus Pen"));
    assert(!muyu_pen_is_candidate("Xiaomi Pad 7 Pro Keyboard"));
    assert(!muyu_pen_is_candidate("Apple Pencil"));
    assert(!muyu_pen_is_candidate(""));
    assert(!muyu_pen_is_candidate(NULL));
}

static void testUnconfiguredVendorProfileSafeDefault(void)
{
    MuyuPenVendorProfile empty;
    muyu_pen_vendor_profile_init(&empty);
    assert(!muyu_pen_vendor_configured(&empty));

    MuyuPenSession s;
    muyu_pen_session_init(&s);
    assert(s.battery_pct == -1 && !s.linked && !s.configured && !s.docked);

    // Connect triggers standard Firmware + Battery reads only; zero vendor writes.
    MuyuPenTxBatch b = muyu_pen_session_on_connect(&s, 0, true, true);
    assert(s.linked && b.count == 2u);
    assert(b.ops[0].kind == MUYU_PEN_TX_READ_FIRMWARE);
    assert(b.ops[1].kind == MUYU_PEN_TX_READ_BATTERY);

    // Configure with firmware revision infers scan_type but emits ZERO unverified vendor frames.
    b = muyu_pen_session_on_configure(&s, "M80P.01.02", &empty);
    assert(s.configured && s.scan_type == MUYU_PEN_SCAN_M80P);
    assert(strcmp(s.firmware, "M80P.01.02") == 0);
    assert(b.count == 0u);
    assert(muyu_pen_is_in_use(&s, muyu_pen_effective_scan_type(s.docked, -1, s.scan_type)));

    // Dock/undock with unconfigured vendor profile updates state without emitting vendor frames.
    b = muyu_pen_session_on_dock(&s, true, &empty);
    assert(s.docked && b.count == 0u);
    assert(muyu_pen_effective_scan_type(s.docked, -1, s.scan_type) == MUYU_PEN_SCAN_OFF);
    assert(!muyu_pen_is_in_use(&s, muyu_pen_effective_scan_type(s.docked, 2, s.scan_type)));
}

static void testFullSessionAndAntiStatusEchoLoop(void)
{
    // Synthetic test profile simulating a verified vendor GATT configuration (NOT hardcoded in production).
    MuyuPenVendorProfile prof;
    muyu_pen_vendor_profile_init(&prof);
    snprintf(prof.service_uuid, sizeof(prof.service_uuid), "0000FFF0-0000-1000-8000-00805F9B34FB");
    snprintf(prof.command_char_uuid, sizeof(prof.command_char_uuid), "0000FFF1-0000-1000-8000-00805F9B34FB");
    prof.cmd_activate.size = 4u;
    prof.cmd_activate.bytes[0] = 0x01u;
    prof.cmd_activate.bytes[1] = 0x10u;
    prof.cmd_activate.bytes[2] = 0x01u;
    prof.cmd_activate.bytes[3] = 0x01u;
    prof.cmd_lifted.size = 3u;
    prof.cmd_lifted.bytes[0] = 0x01u;
    prof.cmd_lifted.bytes[1] = 0x11u;
    prof.cmd_lifted.bytes[2] = 0x01u;
    prof.cmd_docked.size = 3u;
    prof.cmd_docked.bytes[0] = 0x01u;
    prof.cmd_docked.bytes[1] = 0x12u;
    prof.cmd_docked.bytes[2] = 0x01u;
    prof.status_prefix_len = 3u;
    prof.status_prefix[0] = 0x01u;
    prof.status_prefix[1] = 0x10u;
    prof.status_prefix[2] = 0x01u;
    assert(muyu_pen_vendor_configured(&prof));

    MuyuPenSession s;
    muyu_pen_session_init(&s);

    // Before BLE link: docking emits nothing.
    assert(muyu_pen_session_on_dock(&s, true, &prof).count == 0u);
    assert(muyu_pen_session_on_dock(&s, false, &prof).count == 0u);

    // Connect -> configure with P81c firmware -> emits activate + lifted.
    MuyuPenTxBatch b = muyu_pen_session_on_connect(&s, 0, true, true);
    assert(b.count == 2u);
    b = muyu_pen_session_on_configure(&s, "P81C.02.04", &prof);
    assert(s.scan_type == MUYU_PEN_SCAN_P81C);
    assert(b.count == 2u);
    assert(b.ops[0].kind == MUYU_PEN_TX_WRITE_VENDOR && b.ops[0].frame.size == 4u);
    assert(b.ops[1].kind == MUYU_PEN_TX_WRITE_VENDOR && b.ops[1].frame.size == 3u);
    assert(muyu_pen_is_in_use(&s, muyu_pen_effective_scan_type(s.docked, -1, s.scan_type)));

    // Battery notifications (standard 0x180F / 0x2A19): valid 0..100 updates, >100/empty ignored, zero TX.
    const uint8_t batt87 = 87u;
    const uint8_t batt0 = 0u;
    const uint8_t batt100 = 100u;
    const uint8_t battBad = 101u;
    assert(muyu_pen_session_on_notify(&s, MUYU_PEN_NOTIFY_BATTERY, &batt87, 1u, &prof).count == 0u);
    assert(s.battery_pct == 87 && s.battery_updates == 1u);
    assert(muyu_pen_session_on_notify(&s, MUYU_PEN_NOTIFY_BATTERY, &battBad, 1u, &prof).count == 0u);
    assert(s.battery_pct == 87 && s.battery_updates == 1u);
    assert(muyu_pen_session_on_notify(&s, MUYU_PEN_NOTIFY_BATTERY, NULL, 0u, &prof).count == 0u);
    assert(muyu_pen_parse_battery_level(&batt0, 1u) == 0);
    assert(muyu_pen_parse_battery_level(&batt100, 1u) == 100);
    assert(muyu_pen_parse_battery_level(&battBad, 1u) == -1);

    // CRITICAL ANTI-STATUS-ECHO INVARIANT (erhai a6c403d9):
    // Incoming resting/active status reports MUST NEVER generate outgoing write frames!
    const uint8_t restingFrame[4] = {0x01u, 0x10u, 0x01u, 0x00u};
    const uint8_t activeFrame[4]  = {0x01u, 0x10u, 0x01u, 0x01u};
    const uint8_t shortFrame[3]   = {0x01u, 0x10u, 0x01u};
    b = muyu_pen_session_on_notify(&s, MUYU_PEN_NOTIFY_STATUS, restingFrame, sizeof(restingFrame), &prof);
    assert(b.count == 0u && s.rests && !muyu_pen_is_in_use(&s, MUYU_PEN_SCAN_P81C));
    // Malformed / short / empty status frames do not flip resting state or emit TX.
    b = muyu_pen_session_on_notify(&s, MUYU_PEN_NOTIFY_STATUS, shortFrame, sizeof(shortFrame), &prof);
    assert(b.count == 0u && s.rests);
    b = muyu_pen_session_on_notify(&s, MUYU_PEN_NOTIFY_STATUS, NULL, 0u, &prof);
    assert(b.count == 0u && s.rests);
    // Picked up again -> rests becomes false, STILL zero TX echoed!
    b = muyu_pen_session_on_notify(&s, MUYU_PEN_NOTIFY_STATUS, activeFrame, sizeof(activeFrame), &prof);
    assert(b.count == 0u && !s.rests && muyu_pen_is_in_use(&s, MUYU_PEN_SCAN_P81C));
    assert(s.status_notifications == 4u && s.echo_suppressed == 4u);

    // Dock -> emits docked command; undock -> emits activate + lifted.
    b = muyu_pen_session_on_dock(&s, true, &prof);
    assert(b.count == 1u && b.ops[0].frame.bytes[1] == 0x12u);
    assert(muyu_pen_effective_scan_type(s.docked, 2, s.scan_type) == MUYU_PEN_SCAN_OFF);
    b = muyu_pen_session_on_dock(&s, false, &prof);
    assert(b.count == 2u && b.ops[0].frame.bytes[1] == 0x10u && b.ops[1].frame.bytes[1] == 0x11u);

    // Disconnect -> clears linked/battery/rests while preserving remembered scan_type.
    muyu_pen_session_on_disconnect(&s);
    assert(!s.linked && !s.configured && !s.rests && s.battery_pct == -1);
    assert(s.scan_type == MUYU_PEN_SCAN_P81C);
    assert(muyu_pen_session_activate(&s, &prof).count == 0u);
    assert(!muyu_pen_is_in_use(&s, MUYU_PEN_SCAN_P81C));

    // Reconnect with remembered type and no FW characteristic still activates cleanly.
    b = muyu_pen_session_on_connect(&s, MUYU_PEN_SCAN_P81C, false, true);
    assert(b.count == 1u && b.ops[0].kind == MUYU_PEN_TX_READ_BATTERY);
    b = muyu_pen_session_on_configure(&s, NULL, &prof);
    assert(b.count == 2u && s.scan_type == MUYU_PEN_SCAN_P81C);
}

static void testCliParser(void)
{
    const char *a_status[] = {"muyu-pen", "status"};
    const char *a_raw[]    = {"muyu-pen", "status", "--raw"};
    const char *a_extra[]  = {"muyu-pen", "status", "--other"};
    assert(muyu_pen_parse_cli(3, a_raw).verb == MUYU_PEN_CLI_STATUS_RAW);
    assert(muyu_pen_parse_cli(3, a_extra).verb == MUYU_PEN_CLI_INVALID);
    const char *a_off[]    = {"muyu-pen", "off"};
    const char *a_on[]     = {"muyu-pen", "on"};
    const char *a_on1[]    = {"muyu-pen", "on", "1"};
    const char *a_on2[]    = {"muyu-pen", "on", "2"};
    const char *a_bad1[]   = {"muyu-pen", "on", "3"};
    const char *a_bad2[]   = {"muyu-pen", "bogus"};
    const char *a_bad3[]   = {"muyu-pen"};

    MuyuPenCliCmd c = muyu_pen_parse_cli(2, a_status);
    assert(c.verb == MUYU_PEN_CLI_STATUS);
    c = muyu_pen_parse_cli(2, a_off);
    assert(c.verb == MUYU_PEN_CLI_OFF && c.choice == 0);
    c = muyu_pen_parse_cli(2, a_on);
    assert(c.verb == MUYU_PEN_CLI_ON && c.choice == -1);
    c = muyu_pen_parse_cli(3, a_on1);
    assert(c.verb == MUYU_PEN_CLI_ON && c.choice == 1);
    c = muyu_pen_parse_cli(3, a_on2);
    assert(c.verb == MUYU_PEN_CLI_ON && c.choice == 2);
    assert(muyu_pen_parse_cli(3, a_bad1).verb == MUYU_PEN_CLI_INVALID);
    assert(muyu_pen_parse_cli(2, a_bad2).verb == MUYU_PEN_CLI_INVALID);
    assert(muyu_pen_parse_cli(1, a_bad3).verb == MUYU_PEN_CLI_INVALID);
}

typedef struct {
    unsigned calls, fail_at;
    int observed[6];
} WriteLog;

static bool checkedSet(void *ctx, bool in_use, int value)
{
    WriteLog *log = (WriteLog *)ctx;
    assert(log->calls < 6);
    log->observed[log->calls++] = (in_use ? 100 : 0) + value;
    return log->fail_at != log->calls;
}

typedef struct {
    int model;
    bool active;
    unsigned reads, writes, releases;
} PropertyState;

static bool matchesProperty(void *ctx, bool inUse, int value)
{
    PropertyState *s = ctx;
    ++s->reads;
    return inUse ? s->active == (bool)value : s->model == value;
}

static bool writeProperty(void *ctx, bool inUse, int value)
{
    PropertyState *s = ctx;
    ++s->writes;
    if (inUse) {
        if (s->active && !value) ++s->releases;
        s->active = value != 0;
    } else {
        assert(!s->active);
        s->model = value;
    }
    return matchesProperty(ctx, inUse, value);
}

static void testRevalidationDisconnect(void)
{
    MuyuPenReconnect retry = {0};
    MuyuPenSession s = {0};
    assert(!muyu_pen_reconnect_schedule(&retry, true, true)); // never verified
    muyu_pen_session_on_connect(&s, 1, false, false);
    muyu_pen_session_on_configure(&s, NULL, NULL);
    muyu_pen_reconnect_reset(&retry, true);
    // Wake/service invalidation clears active identity, not intent to reconnect.
    muyu_pen_session_on_disconnect(&s);
    assert(!s.linked && !muyu_pen_verified_scan(&s, true, true, 1));
    for (unsigned i = 0; i < 4; ++i) {
        assert(muyu_pen_reconnect_schedule(&retry, true, true) == (500u << i));
        const uint64_t event = retry.generation;
        assert(!muyu_pen_reconnect_schedule(&retry, true, true)); // duplicate callback
        assert(!muyu_pen_reconnect_take(&retry, event - 1, true, true));
        assert(muyu_pen_reconnect_take(&retry, event, true, true));
        assert(!muyu_pen_reconnect_take(&retry, event, true, true));
        // didFailToConnect and another disconnect still have the same budget.
        assert(!s.linked && retry.attempts == i + 1);
    }
    assert(!muyu_pen_reconnect_schedule(&retry, true, true));
    for (unsigned reason = 0; reason < 3; ++reason) {
        muyu_pen_reconnect_reset(&retry, true);
        assert(muyu_pen_reconnect_schedule(&retry, true, true) == 500);
        const uint64_t old = retry.generation;
        if (reason == 0) muyu_pen_reconnect_reset(&retry, false); // reject, prefs or off
        assert(!muyu_pen_reconnect_take(&retry, old, reason != 1, reason != 2));
        assert(!retry.eligible && !retry.pending);
        assert(!muyu_pen_reconnect_schedule(&retry, true, true));
    }
    muyu_pen_reconnect_reset(&retry, true);
    assert(muyu_pen_reconnect_schedule(&retry, true, true) == 500);
    const uint64_t old = retry.generation;
    muyu_pen_reconnect_reset(&retry, true);
    assert(!muyu_pen_reconnect_take(&retry, old, true, true));
    assert(!retry.pending && retry.eligible && retry.attempts == 0);
}

static void testPreferenceHandoff(void)
{
    MuyuPenSession session = {0};
    PropertyState live = {0};
    muyu_pen_session_on_connect(&session, 1, false, false);
    muyu_pen_session_on_configure(&session, NULL, NULL);
    assert(!muyu_pen_verified_scan(&session, false, true, 1));
    assert(!muyu_pen_verified_scan(&session, true, false, 1));
    assert(!muyu_pen_verified_scan(&session, true, true, 2));
    assert(muyu_pen_sync_request(&live, matchesProperty, writeProperty, false, 1, true));
    const int choices[] = {-1,1,1,-1,0,0};
    for (unsigned i = 0; i < sizeof(choices)/sizeof(choices[0]); ++i) {
        const int choice = choices[i];
        if (muyu_pen_cli_deactivate(choice))
            assert(muyu_pen_sync_request(&live, matchesProperty, writeProperty, true, 0, false));
        assert(live.active == (choice != 0));
        const int type = muyu_pen_verified_scan(&session, true, true, choice);
        assert(muyu_pen_sync_request(&live, matchesProperty, writeProperty, true, type,
                                     muyu_pen_is_in_use(&session, type)));
        assert(live.writes == (choice == 0 ? 5u : 3u));
        assert(live.releases == (choice == 0 ? 1u : 0u));
    }
    assert(!muyu_pen_cli_deactivate(2));
}

static void testRepeatedSync(void)
{
    PropertyState s = {0};
    assert(muyu_pen_sync_request(&s, matchesProperty, writeProperty, false, 1, true));
    assert(s.active && s.writes == 3 && !s.releases);
    for (unsigned i = 0; i < 100; ++i)
        assert(muyu_pen_sync_request(&s, matchesProperty, writeProperty, true, 1, true));
    assert(s.reads == 203 && s.writes == 3 && !s.releases);
    assert(muyu_pen_sync_request(&s, matchesProperty, writeProperty, false, 1, true));
    assert(s.active && s.writes == 6 && s.releases == 1);
    assert(muyu_pen_sync_request(&s, matchesProperty, writeProperty, true, 2, true));
    assert(s.active && s.model == 2 && s.releases == 2);
    s.active = false; // driver lost the property while the BLE link stayed up
    assert(muyu_pen_sync_request(&s, matchesProperty, writeProperty, true, 2, true));
    assert(s.active && s.releases == 2);
    assert(muyu_pen_sync_request(&s, matchesProperty, writeProperty, true, 0, false));
    assert(muyu_pen_sync_request(&s, matchesProperty, writeProperty, true, 0, false));
    assert(!s.active && !s.model && s.releases == 3);
}

static void testIdentityAndReadback(void)
{
    assert(!muyu_pen_infer_scan_type("1.2.3"));
    assert(!muyu_pen_infer_scan_type("not-a-pen-M80P"));
    assert(!muyu_pen_infer_scan_type("M80P2"));
    assert(!muyu_pen_effective_scan_type(false, 99, 1));
    const uint8_t id[] = {2, 1, 2, 3, 4, 5, 6}, map[] = {5, 13, 9, 2};
    uint8_t other[sizeof map];
    memcpy(other, map, sizeof map);
    other[3] ^= 1;
    for (int model = 1; model <= 2; ++model) {
        assert(muyu_pen_identity_matches(true, model, 0, id, sizeof id, map, sizeof map,
                                        id, sizeof id, map, sizeof map));
        assert(!muyu_pen_identity_matches(false, model, model, id, sizeof id, map, sizeof map,
                                         id, sizeof id, map, sizeof map));
        assert(!muyu_pen_identity_matches(true, model, 3 - model, id, sizeof id, map, sizeof map,
                                         id, sizeof id, map, sizeof map));
        assert(!muyu_pen_identity_matches(true, model, 0, id, sizeof id, map, sizeof map,
                                         id, sizeof id - 1, map, sizeof map));
        assert(!muyu_pen_identity_matches(true, model, 0, id, sizeof id, map, sizeof map,
                                         id, sizeof id, other, sizeof other));
        assert(!muyu_pen_identity_matches(true, model, 0, id, sizeof id, map, sizeof map,
                                         id, sizeof id, map, sizeof map - 1));
        for (unsigned i = 0; i <= 3; ++i) {
            WriteLog log = {0, i, {0}};
            assert(muyu_pen_sync_request(&log, NULL, checkedSet, false, model, true) == (i == 0));
            assert(log.calls == (i == 0 ? 3u : i == 3 ? 4u : i));
            assert(log.observed[0] == 100);
            if (i != 1u) assert(log.observed[1] == model);
            if (i == 3u) assert(log.observed[3] == 100);
        }
        WriteLog wake = {0};
        for (int i = 0; i < 2; ++i) assert(muyu_pen_sync_request(&wake, NULL, checkedSet, false, model, true));
        assert(wake.calls == 6 && !memcmp(wake.observed, wake.observed + 3, sizeof(int) * 3));
    }
    WriteLog invalid = {0};
    assert(!muyu_pen_sync_request(&invalid, NULL, checkedSet, false, 0, true));
    assert(!muyu_pen_sync_request(&invalid, NULL, checkedSet, false, 3, false));
    assert(invalid.calls == 0);
    MuyuPenSession s = {0};
    muyu_pen_session_on_connect(&s, MUYU_PEN_SCAN_M80P, false, false);
    assert(!muyu_pen_is_in_use(&s, MUYU_PEN_SCAN_M80P)); // identity not configured
    muyu_pen_session_on_configure(&s, NULL, NULL);
    assert(!muyu_pen_is_in_use(&s, MUYU_PEN_SCAN_P81C));
}

// Synthetic short items with the same collection count and input sizes.
// Keep the paired device's actual Report Map and raw traces out of fixtures.
static void testForceProfiles(void)
{
    const uint8_t input[] = {0xa1,1,0x85,0,0x75,8,0x95,1,0x81,2,0xc0};
    const uint8_t force[] = {0xa1,1,0x85,5,0x75,16,0x95,4,0x81,6,0x75,8,0x95,6,0x81,6,0xc0};
    for (int model = 1; model <= 2; ++model) {
        const bool pro = model == 2;
        uint8_t pnp[] = {1,0x22,0,pro ? 0x81 : 0x80,pro ? 0x50 : 0x4d,0,0};
        uint8_t map[137] = {0};
        const size_t len = pro ? 137 : 115;
        size_t pos = 0;
        for (unsigned i = 1; i <= (pro ? 3u : 2u); ++i) {
            memcpy(map+pos, input, sizeof input);
            map[pos+3] = i == 3 ? 6 : i;
            pos += sizeof input;
        }
        const size_t tail = len - sizeof force;
        if ((tail - pos) % 2) {
            map[pos++] = 6;
            map[pos++] = 1;
            map[pos++] = 0;
        }
        while (pos < tail) {
            map[pos++] = 5; // ordinary Usage Page
            map[pos++] = 1;
        }
        memcpy(map+tail, force, sizeof force);
        for (unsigned source = 0; source < 4; ++source) {
            pnp[0] = source;
            assert(muyu_pen_force_profile(model, pnp, sizeof pnp, map, len) == (source == 1 || source == 2));
        }
        pnp[0] = 1;
        for (int policy = -1; policy <= 1; ++policy) {
            for (unsigned valid = 0; valid <= 1; ++valid) {
                int type = model;
                bool active = true;
                const bool allow = policy == 0 || (policy == 1 && valid != 0);
                assert(muyu_pen_force_guard(policy, valid, &type, &active, pnp, sizeof pnp, map, len) == allow);
                assert(type == (allow ? model : 0) && active == allow);
                WriteLog log = {0};
                assert(muyu_pen_sync_request(&log, NULL, checkedSet, false, type, active));
                assert(log.calls == (allow ? 3u : 2u));
                assert(log.observed[0] == 100 && log.observed[1] == type);
                if (allow) assert(log.observed[2] == 101);
            }
        }
        for (unsigned i = 1; i <= 4; ++i) {
            pnp[i] ^= 1;
            assert(!muyu_pen_force_profile(model, pnp, sizeof pnp, map, len));
            pnp[i] ^= 1;
        }
        assert(!muyu_pen_force_profile(3-model, pnp, sizeof pnp, map, len));
        assert(!muyu_pen_force_profile(model, NULL, sizeof pnp, map, len));
        assert(!muyu_pen_force_profile(model, pnp, sizeof pnp-1, map, len));
        assert(!muyu_pen_force_profile(model, pnp, sizeof pnp, map, len-1));
        assert(!muyu_pen_force_profile(model, pnp, sizeof pnp, NULL, len));
        const size_t corrupt[] = {3,5,7,9,11,13,15,16};
        for (unsigned i = 0; i < sizeof corrupt / sizeof corrupt[0]; ++i) {
            map[tail+corrupt[i]] ^= 1;
            assert(!muyu_pen_force_profile(model, pnp, sizeof pnp, map, len));
            map[tail+corrupt[i]] ^= 1;
        }
        int type = model;
        bool active = true;
        assert(!muyu_pen_force_guard(1, true, &type, &active, pnp, sizeof pnp, map, len-1));
        assert(!active && type == 0);
        PropertyState previous = {model, true, 0, 0, 0};
        assert(muyu_pen_sync_request(&previous, matchesProperty, writeProperty, true, type, active));
        assert(previous.releases == 1 && !previous.active && previous.model == 0);
        type = model;
        active = true;
        assert(muyu_pen_force_guard(0, true, &type, &active, pnp, sizeof pnp, map, len-1));
        assert(active && type == model); // diagnostic-only control keeps the original identity rules
        map[3] = 5;
        assert(!muyu_pen_force_profile(model, pnp, sizeof pnp, map, len));
        map[3] = 1;
        map[tail+5] = 8;
        map[tail+7] = 8; // still 14 bytes but no leading LE16 fields
        assert(!muyu_pen_force_profile(model, pnp, sizeof pnp, map, len));
        memcpy(map+tail, force, sizeof force);
        map[len-1] = 0xfe;
        assert(!muyu_pen_force_profile(model, pnp, sizeof pnp, map, len));
    }
}

static void testForceReferences(void)
{
    MuyuPenForce s = {0};
    const uint8_t ref[] = {5,1}, other[] = {2,1}, output[] = {5,2}, invalid[] = {0,1}, pro[] = {6,1};
    assert(!muyu_pen_force_begin(&s, false, true, 1, 1, 1));
    assert(!muyu_pen_force_begin(&s, true, false, 1, 1, 1));
    assert(!muyu_pen_force_begin(&s, true, true, 0, 1, 1));
    assert(!muyu_pen_force_begin(&s, true, true, UINT64_MAX, 1, 1));
    assert(!muyu_pen_force_begin(&s, true, true, 1, 0, 1));
    assert(!muyu_pen_force_begin(&s, true, true, 1, 3, 1));
    assert(!muyu_pen_force_begin(&s, true, true, 1, 1, 0));
    assert(!muyu_pen_force_begin(&s, true, true, 1, 1, MUYU_PEN_FORCE_MAX_REFS+1));
    assert(muyu_pen_force_begin(&s, true, true, 1, 1, 2));
    const uint64_t serial = s.generation;
    assert(!muyu_pen_force_reference(&s, serial+1, 0, ref, 2, true));
    assert(!muyu_pen_force_reference(&s, serial, 1, ref, 2, true));
    assert(!muyu_pen_force_reference(&s, serial, 0, NULL, 2, true));
    assert(!muyu_pen_force_reference(&s, serial, 0, ref, 1, true));
    assert(!muyu_pen_force_reference(&s, serial, 0, ref, 3, true));
    assert(!muyu_pen_force_reference(&s, serial, 0, ref, 2, false));
    assert(!muyu_pen_force_reference(&s, serial, 0, output, 2, true));
    assert(!muyu_pen_force_reference(&s, serial, 0, invalid, 2, true));
    assert(!muyu_pen_force_reference(&s, serial, 0, pro, 2, true));
    assert(muyu_pen_force_reference(&s, serial, 0, ref, 2, true));
    assert(!muyu_pen_force_confirm(&s, serial, 1, true)); // still another characteristic to inspect
    assert(!muyu_pen_force_reference(&s, serial, 1, ref, 2, true));
    assert(!muyu_pen_force_clear(&s)); // still resolving, no notification owned
    assert(muyu_pen_force_begin(&s, true, true, 1, 1, 1));
    assert(!muyu_pen_force_reference(&s, s.generation, 0, other, 2, true));
    assert(!muyu_pen_force_clear(&s));
    assert(muyu_pen_force_begin(&s, true, true, 2, 2, 2));
    assert(!muyu_pen_force_reference(&s, serial, 0, ref, 2, true));
    assert(muyu_pen_force_reference(&s, s.generation, 0, pro, 2, false));
    assert(muyu_pen_force_reference(&s, s.generation, 1, ref, 2, true));
    assert(s.phase == MUYU_FORCE_SUBSCRIBING && s.target == 1);
    const uint64_t pending = s.generation;
    assert(!muyu_pen_force_confirm(&s, pending, 1, true));
    assert(!muyu_pen_force_confirm(&s, pending, 2, false));
    assert(muyu_pen_force_clear(&s)); // wake during subscribe must also issue unsubscribe
    assert(!muyu_pen_force_confirm(&s, pending, 2, true));
    assert(!muyu_pen_force_clear(&s));
}

typedef struct {
    unsigned writes;
    bool fail;
    uint8_t last[24];
} ForceLog;

static bool writeForce(void *ctx, const uint8_t *bytes, size_t len)
{
    ForceLog *log = ctx;
    assert(len == sizeof log->last);
    ++log->writes;
    memcpy(log->last, bytes, len);
    return !log->fail;
}

static void testForceSend(void)
{
    const uint8_t ref[] = {5,1};
    const uint64_t token = UINT64_C(0x1122334455667788);
    const uint64_t ns = UINT64_C(0x0102030405060708);
    assert(muyu_pen_force_ns(12, 125, 3) == 500);
    assert(muyu_pen_force_ns(UINT64_MAX, 3, 3) == UINT64_MAX);
    assert(!muyu_pen_force_ns(UINT64_MAX, 2, 1));
    assert(!muyu_pen_force_ns(1, 2, 0));
    unsigned attempts = 0;
    assert(muyu_pen_force_delay_ms(&attempts) == 250);
    assert(muyu_pen_force_delay_ms(&attempts) == 500);
    assert(muyu_pen_force_delay_ms(&attempts) == 1000);
    for (unsigned i = 0; i < 10; ++i) assert(!muyu_pen_force_delay_ms(&attempts));
    for (int model = 1; model <= 2; ++model) {
        MuyuPenForce s = {0};
        ForceLog log = {0};
        uint8_t payload[15] = {5,0x12,0xff,0xff};
        const uint8_t expected[24] = {
            'M','P','F',1,model,5,5,0x12,0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,
            8,7,6,5,4,3,2,1
        };
        assert(muyu_pen_force_begin(&s, true, true, token, model, 1));
        const uint64_t g = s.generation;
        assert(muyu_pen_force_reference(&s, g, 0, ref, sizeof ref, true));
        assert(muyu_pen_force_send(&s,g,model,token,ns,payload,14,writeForce,&log) == MUYU_FORCE_IGNORED);
        assert(muyu_pen_force_confirm(&s, g, token, true));
        assert(!muyu_pen_force_begin(&s, true, true, token, model, 1));
        assert(muyu_pen_force_send(&s,g,model,token,ns,payload,15,writeForce,&log) == MUYU_FORCE_BAD_INPUT);
        assert(muyu_pen_force_send(&s,g,model,token,ns,payload,13,writeForce,&log) == MUYU_FORCE_BAD_INPUT);
        assert(muyu_pen_force_send(&s,g,model,token,ns,NULL,14,writeForce,&log) == MUYU_FORCE_BAD_INPUT);
        assert(muyu_pen_force_send(&s,g,3-model,token,ns,payload,14,writeForce,&log) == MUYU_FORCE_STALE);
        assert(muyu_pen_force_send(&s,g,model,token+1,ns,payload,14,writeForce,&log) == MUYU_FORCE_STALE);
        assert(muyu_pen_force_send(&s,g,model,0,ns,payload,14,writeForce,&log) == MUYU_FORCE_STALE);
        assert(log.writes == 0);
        assert(muyu_pen_force_send(&s,g,model,token,ns,payload,14,writeForce,&log) == MUYU_FORCE_SENT);
        assert(log.writes == 1 && !memcmp(log.last, expected, sizeof expected));
        assert(muyu_pen_force_send(&s,g,model,token,ns,payload,14,writeForce,&log) == MUYU_FORCE_BAD_INPUT);
        payload[0] = 0;
        payload[1] = model == 1 ? 0x20 : 0x40;
        assert(muyu_pen_force_send(&s,g,model,token,ns+1,payload,14,writeForce,&log) == MUYU_FORCE_BAD_INPUT);
        payload[0] = 0xff;
        --payload[1];
        assert(muyu_pen_force_send(&s,g,model,token,ns+2,payload,14,writeForce,&log) == MUYU_FORCE_SENT);
        payload[0] = payload[1] = 0;
        assert(muyu_pen_force_send(&s,g,model,token,ns+3,payload,14,writeForce,&log) == MUYU_FORCE_SENT);
        assert(log.writes == 3 && !log.last[6] && !log.last[7]);
        log.fail = true;
        assert(muyu_pen_force_send(&s,g,model,token,ns+4,payload,14,writeForce,&log) == MUYU_FORCE_WRITE_FAILED);
        assert(muyu_pen_force_clear(&s));
        assert(!s.session && s.phase == MUYU_FORCE_IDLE);
        log.fail = false;
        assert(muyu_pen_force_send(&s,g,model,token,ns+5,payload,14,writeForce,&log) == MUYU_FORCE_IGNORED);
        assert(muyu_pen_force_begin(&s, true, true, token+1, model, 1));
        assert(muyu_pen_force_reference(&s, s.generation, 0, ref, sizeof ref, true));
        assert(muyu_pen_force_confirm(&s, s.generation, token+1, true));
        assert(muyu_pen_force_send(&s,g,model,token+1,ns+6,payload,14,writeForce,&log) == MUYU_FORCE_IGNORED);
        assert(log.writes == 4); // neither the failed packet nor a delayed callback was replayed
        assert(muyu_pen_force_clear(&s));
    }
}

static void testSleepAndRetirement(void)
{
    MuyuPenForceDrain d = {0};
    MuyuPenSession session = {0};
    (void)muyu_pen_session_on_connect(&session, MUYU_PEN_SCAN_M80P, false, false);
    (void)muyu_pen_session_on_configure(&session, NULL, NULL);
    PropertyState old = {MUYU_PEN_SCAN_M80P, true, 0, 0, 0};

    // Simulate an advisory arriving while a stale pre-sleep identity is
    // still visible. InUse and Type must both be read back as off.
    const bool asleep = true;
    const int type = muyu_pen_verified_scan(&session, muyu_pen_link_allowed(&d, asleep), true, -1);
    assert(type == 0 && !muyu_pen_is_in_use(&session, type));
    assert(muyu_pen_sync_request(&old, matchesProperty, writeProperty, true, type, false));
    assert(!old.active && old.model == 0 && old.releases == 1);
    muyu_pen_session_on_disconnect(&session);
    assert(!muyu_pen_verified_scan(&session, muyu_pen_link_allowed(&d, false), true, -1));

    // A completed descriptor callback invalidates its independent timer.
    const uint64_t previous = muyu_pen_drain_arm(&d);
    assert(previous && !muyu_pen_drain_arm(&d));
    assert(muyu_pen_drain_clear(&d, false));
    assert(!muyu_pen_drain_timeout(&d, previous, true));
    assert(!muyu_pen_drain_clear(&d, false));
    MuyuPenForce force = {0};
    MuyuPenReconnect retry = {0};
    for (unsigned i = 0; i < 4; ++i) {
        // Revalidating PnP on each reconnect must not reset the ceiling
        // for consecutive unsubscribe errors or missing descriptor replies.
        muyu_pen_reconnect_reset(&retry, true);
        const uint64_t drainGeneration = muyu_pen_drain_arm(&d);
        assert(drainGeneration && d.waiting);
        (void)muyu_pen_force_clear(&force); // invalidates subscription timers only
        (void)muyu_pen_force_clear(&force);
        assert(!muyu_pen_drain_timeout(&d, previous, true));
        assert(!muyu_pen_drain_timeout(&d, drainGeneration, false)); // different or unverified peer
        assert(muyu_pen_drain_timeout(&d, drainGeneration, true));
        assert(!muyu_pen_drain_timeout(&d, drainGeneration, true)); // duplicate error or delayed timeout
        assert(!muyu_pen_drain_clear(&d, false)); // late off/descriptor callback
        assert(d.waiting && d.cancelling && !muyu_pen_link_allowed(&d, false));
        assert(muyu_pen_drain_clear(&d, true)); // confirmed disconnect
        assert(!d.waiting && !d.cancelling);
        assert(!muyu_pen_drain_timeout(&d, drainGeneration, true));
        assert(muyu_pen_link_allowed(&d, false) == (i < 3));
        if (i < 3) {
            assert(muyu_pen_reconnect_schedule(&retry, true, true) == 500);
            assert(muyu_pen_reconnect_take(&retry, retry.generation, true, true));
        }
    }
    assert(d.exhausted && d.restarts == 3 && !muyu_pen_drain_arm(&d));
}

int main(void)
{
    testSleepAndRetirement();
    testForceProfiles();
    testForceReferences();
    testForceSend();
    testCandidateAndStandardUuids();
    testUnconfiguredVendorProfileSafeDefault();
    testFullSessionAndAntiStatusEchoLoop();
    testCliParser();
    testIdentityAndReadback();
    testRepeatedSync();
    testRevalidationDisconnect();
    testPreferenceHandoff();
    printf("pen_session_host: ALL CHECKS PASSED\n");
    return 0;
}
