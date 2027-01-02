/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ASan + UBSan host unit tests for muyu-rotate (MuyuRotateCore.h). */
#include <math.h>
#include <stdint.h>
#include <stdio.h>

#include "MuyuRotateCore.h"
#include "RotatePolicy.h"

static int g_failures = 0;

#define CHECK(expr)                                                            \
    do {                                                                       \
        if (!(expr)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);    \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

static void test_orient_mapping(void)
{
    /* Native MuyuSensors 4-way orientation map */
    CHECK(muyu_rotate_orient_to_deg(MUYU_ROTATE_ORIENT_TOP, MUYU_ROTATE_MAP_MUYU, 0u) == 0);
    CHECK(muyu_rotate_orient_to_deg(MUYU_ROTATE_ORIENT_RIGHT, MUYU_ROTATE_MAP_MUYU, 0u) == 90);
    CHECK(muyu_rotate_orient_to_deg(MUYU_ROTATE_ORIENT_BOTTOM, MUYU_ROTATE_MAP_MUYU, 0u) == 180);
    CHECK(muyu_rotate_orient_to_deg(MUYU_ROTATE_ORIENT_LEFT, MUYU_ROTATE_MAP_MUYU, 0u) == 270);
    CHECK(muyu_rotate_orient_to_deg(MUYU_ROTATE_ORIENT_NONE, MUYU_ROTATE_MAP_MUYU, 0u) == -1);
    CHECK(muyu_rotate_orient_to_deg(MUYU_ROTATE_ORIENT_FLAT, MUYU_ROTATE_MAP_MUYU, 0u) == -1);
    CHECK(muyu_rotate_orient_to_deg(99u, MUYU_ROTATE_MAP_MUYU, 0u) == -1);

    /* Calibration offsets wrap cleanly mod 360 */
    CHECK(muyu_rotate_orient_to_deg(MUYU_ROTATE_ORIENT_TOP, MUYU_ROTATE_MAP_MUYU, 90u) == 90);
    CHECK(muyu_rotate_orient_to_deg(MUYU_ROTATE_ORIENT_LEFT, MUYU_ROTATE_MAP_MUYU, 90u) == 0);
    CHECK(muyu_rotate_orient_to_deg(MUYU_ROTATE_ORIENT_RIGHT, MUYU_ROTATE_MAP_MUYU, 180u) == 270);
    CHECK(muyu_rotate_orient_to_deg(MUYU_ROTATE_ORIENT_BOTTOM, MUYU_ROTATE_MAP_MUYU, 270u) == 90);
    /* Invalid offset falls back safely to 0 */
    CHECK(muyu_rotate_orient_to_deg(MUYU_ROTATE_ORIENT_RIGHT, MUYU_ROTATE_MAP_MUYU, 45u) == 90);

    /* Uke compatibility map (TongHuaQWQ/macOS-ForUke) */
    CHECK(muyu_rotate_orient_to_deg(3u, MUYU_ROTATE_MAP_UKE, 0u) == 0);
    CHECK(muyu_rotate_orient_to_deg(4u, MUYU_ROTATE_MAP_UKE, 0u) == 180);
    CHECK(muyu_rotate_orient_to_deg(1u, MUYU_ROTATE_MAP_UKE, 0u) == 90);
    CHECK(muyu_rotate_orient_to_deg(2u, MUYU_ROTATE_MAP_UKE, 0u) == 270);
    CHECK(muyu_rotate_orient_to_deg(0u, MUYU_ROTATE_MAP_UKE, 0u) == -1);
    CHECK(muyu_rotate_orient_to_deg(5u, MUYU_ROTATE_MAP_UKE, 0u) == -1);
    CHECK(muyu_rotate_orient_to_deg(6u, MUYU_ROTATE_MAP_UKE, 0u) == -1);
}

static void test_degree_normalization(void)
{
    CHECK(muyu_rotate_valid_deg(0));
    CHECK(muyu_rotate_valid_deg(90));
    CHECK(muyu_rotate_valid_deg(180));
    CHECK(muyu_rotate_valid_deg(270));
    CHECK(!muyu_rotate_valid_deg(-90));
    CHECK(!muyu_rotate_valid_deg(45));
    CHECK(!muyu_rotate_valid_deg(360));

    CHECK(muyu_rotate_normalize_deg(0.0) == 0u);
    CHECK(muyu_rotate_normalize_deg(89.6) == 90u);
    CHECK(muyu_rotate_normalize_deg(180.2) == 180u);
    CHECK(muyu_rotate_normalize_deg(270.4) == 270u);
    CHECK(muyu_rotate_normalize_deg(360.0) == 0u);
    CHECK(muyu_rotate_normalize_deg(-90.0) == 270u);
    CHECK(muyu_rotate_normalize_deg(45.0) == 0u);
    CHECK(muyu_rotate_normalize_deg((double)NAN) == 0u);
    CHECK(muyu_rotate_normalize_deg((double)INFINITY) == 0u);
    CHECK(muyu_rotate_normalize_deg(-(double)INFINITY) == 0u);
    CHECK(muyu_rotate_normalize_deg(1e12) == 0u);
    CHECK(muyu_rotate_normalize_deg(-1e12) == 0u);
}

static void test_debounce_cooldown_and_lock(void)
{
    MuyuRotateConfig cfg;
    MuyuRotateState st;
    muyu_rotate_config_init(&cfg);
    muyu_rotate_state_init(&st);

    uint32_t target = 999u;
    /* Current 0 deg, sensor reports TOP (0 deg) -> no-op */
    CHECK(!muyu_rotate_step(&st, &cfg, 0u, MUYU_ROTATE_ORIENT_TOP, 0, 1000u, &target));

    /* Rotate to RIGHT (90 deg): first sample arms dwell timer (100 ms) */
    CHECK(!muyu_rotate_step(&st, &cfg, 0u, MUYU_ROTATE_ORIENT_RIGHT, 0, 1000u, &target));
    CHECK(st.pending_deg == 90);
    /* Still inside 100 ms dwell -> wait */
    CHECK(!muyu_rotate_step(&st, &cfg, 0u, MUYU_ROTATE_ORIENT_RIGHT, 0, 1099u, &target));
    /* At 100 ms dwell -> triggers 90 deg */
    CHECK(muyu_rotate_step(&st, &cfg, 0u, MUYU_ROTATE_ORIENT_RIGHT, 0, 1100u, &target));
    CHECK(target == 90u);
    muyu_rotate_commit(&st, 1100u);
    CHECK(st.pending_deg == -1 && st.has_changed == 1u);

    /* Cooldown (600 ms): immediately flipping to BOTTOM (180 deg) must wait until 1700 ms */
    CHECK(!muyu_rotate_step(&st, &cfg, 90u, MUYU_ROTATE_ORIENT_BOTTOM, 0, 1200u, &target));
    CHECK(!muyu_rotate_step(&st, &cfg, 90u, MUYU_ROTATE_ORIENT_BOTTOM, 0, 1350u, &target));
    CHECK(!muyu_rotate_step(&st, &cfg, 90u, MUYU_ROTATE_ORIENT_BOTTOM, 0, 1699u, &target));
    CHECK(muyu_rotate_step(&st, &cfg, 90u, MUYU_ROTATE_ORIENT_BOTTOM, 0, 1700u, &target));
    CHECK(target == 180u);
    muyu_rotate_commit(&st, 1700u);

    /* Flat pose cancels pending candidate */
    CHECK(!muyu_rotate_step(&st, &cfg, 180u, MUYU_ROTATE_ORIENT_LEFT, 0, 3000u, &target));
    CHECK(st.pending_deg == 270);
    CHECK(!muyu_rotate_step(&st, &cfg, 180u, MUYU_ROTATE_ORIENT_FLAT, 0, 3050u, &target));
    CHECK(st.pending_deg == -1);

    /* Lock file suppresses rotation and clears pending state */
    CHECK(!muyu_rotate_step(&st, &cfg, 180u, MUYU_ROTATE_ORIENT_LEFT, 0, 4000u, &target));
    CHECK(st.pending_deg == 270);
    CHECK(!muyu_rotate_step(&st, &cfg, 180u, MUYU_ROTATE_ORIENT_LEFT, 1, 4500u, &target));
    CHECK(st.pending_deg == -1);

    /* Unlock resumes cleanly and completes full 4-way cycle to 270 -> 0 */
    CHECK(!muyu_rotate_step(&st, &cfg, 180u, MUYU_ROTATE_ORIENT_LEFT, 0, 5000u, &target));
    CHECK(muyu_rotate_step(&st, &cfg, 180u, MUYU_ROTATE_ORIENT_LEFT, 0, 5100u, &target));
    CHECK(target == 270u);
    muyu_rotate_commit(&st, 5100u);

    CHECK(!muyu_rotate_step(&st, &cfg, 270u, MUYU_ROTATE_ORIENT_TOP, 0, 6000u, &target));
    CHECK(muyu_rotate_step(&st, &cfg, 270u, MUYU_ROTATE_ORIENT_TOP, 0, 6100u, &target));
    CHECK(target == 0u);
    muyu_rotate_commit(&st, 6100u);

    /* Zero dwell triggers immediately when cooldown elapsed */
    cfg.dwell_ms = 0u;
    CHECK(muyu_rotate_step(&st, &cfg, 0u, MUYU_ROTATE_ORIENT_RIGHT, 0, 7000u, &target));
    CHECK(target == 90u);
}

static void test_parsers_and_clamps(void)
{
    uint32_t v = 0u;
    CHECK(muyu_rotate_parse_u32("100", &v) && v == 100u);
    CHECK(!muyu_rotate_parse_u32("-1", &v));
    CHECK(!muyu_rotate_parse_u32("12abc", &v));
    CHECK(!muyu_rotate_parse_u32("", &v));

    CHECK(muyu_rotate_parse_deg("0", &v) && v == 0u);
    CHECK(muyu_rotate_parse_deg("90", &v) && v == 90u);
    CHECK(muyu_rotate_parse_deg("180", &v) && v == 180u);
    CHECK(muyu_rotate_parse_deg("270", &v) && v == 270u);
    CHECK(!muyu_rotate_parse_deg("45", &v));
    CHECK(!muyu_rotate_parse_deg("360", &v));

    MuyuRotateOrientMap m = MUYU_ROTATE_MAP_MUYU;
    CHECK(muyu_rotate_parse_map("muyu", &m) && m == MUYU_ROTATE_MAP_MUYU);
    CHECK(muyu_rotate_parse_map("uke", &m) && m == MUYU_ROTATE_MAP_UKE);
    CHECK(!muyu_rotate_parse_map("invalid", &m));

    CHECK(MUYU_ROTATE_DEFAULT_POLL_MS == 250u);
    CHECK(muyu_rotate_clamp_poll_ms(1u) == MUYU_ROTATE_MIN_POLL_MS);
    CHECK(muyu_rotate_clamp_poll_ms(99999u) == MUYU_ROTATE_MAX_POLL_MS);
    CHECK(muyu_rotate_clamp_dwell_ms(99999u) == MUYU_ROTATE_MAX_DWELL_MS);
    CHECK(muyu_rotate_clamp_cooldown_ms(99999u) == MUYU_ROTATE_MAX_COOLDOWN_MS);
    CHECK(muyu_rotate_effective_poll_ms(250u, 0, 1) == 250u);
    CHECK(muyu_rotate_effective_poll_ms(250u, 1, 1) == MUYU_ROTATE_SLEEP_POLL_MS);
    CHECK(muyu_rotate_effective_poll_ms(250u, 0, 0) == MUYU_ROTATE_NO_SENSOR_POLL_MS);
}

static void test_lock_combine(void)
{
    CHECK(strcmp(MUYU_ROTATE_PREFS_DOMAIN, "org.muyu.rotate") == 0);
    CHECK(strcmp(MUYU_ROTATE_PREFS_LOCK_KEY, "Locked") == 0);
    CHECK(strcmp(MUYU_ROTATE_PREFS_NOTIFY, "org.muyu.rotate.prefs") == 0);
    CHECK(muyu_rotate_is_locked(0, 0) == 0);
    CHECK(muyu_rotate_is_locked(1, 0) == 1);
    CHECK(muyu_rotate_is_locked(0, 1) == 1);
    CHECK(muyu_rotate_is_locked(1, 1) == 1);
}

static void test_policy_cover_attach_hold_and_bounce(void)
{
    MuyuRotatePolicyConfig cfg;
    MuyuRotatePolicy p;
    MuyuRotateDecision d;
    muyu_policy_defaults(&cfg);
    muyu_policy_init(&p, &cfg);

    /* Initial display 90 deg, tablet held at RIGHT (90 deg), cover detached. */
    muyu_policy_observed(&p, 90, 1000u);
    muyu_policy_cover(&p, MUYU_COVER_DETACHED, 1000u);
    muyu_policy_orient(&p, MUYU_ROTATE_ORIENT_RIGHT, 1000u);
    CHECK(muyu_policy_step(&p, 1000u, 1).apply == -1);

    /* Attach keyboard cover -> immediately snaps to 0 deg landscape. */
    muyu_policy_cover(&p, MUYU_COVER_ATTACHED, 2000u);
    d = muyu_policy_step(&p, 2000u, 1);
    CHECK(d.apply == 0 && d.want == 0);
    muyu_policy_applied(&p, 0, 1, 2000u);
    muyu_policy_observed(&p, 0, 2100u);
    CHECK(p.shown == 0 && p.confirmed == 1u);

    /* While cover is attached (HOLD mode), turning tablet to 180 or manual rotate to 90 still snaps back to 0. */
    muyu_policy_orient(&p, MUYU_ROTATE_ORIENT_BOTTOM, 2500u);
    CHECK(muyu_policy_step(&p, 2800u, 1).apply == -1);
    muyu_policy_observed(&p, 90, 3000u);
    CHECK(muyu_policy_step(&p, 3599u, 1).apply == -1); /* cooldown 600 ms */
    d = muyu_policy_step(&p, 3600u, 1);
    CHECK(d.apply == 0);
    muyu_policy_applied(&p, 0, 1, 3600u);
    muyu_policy_observed(&p, 0, 3650u);

    /* Detach cover -> bounce debounce hold (1500 ms) suppresses rotation until 5500 ms + dwell. */
    muyu_policy_cover(&p, MUYU_COVER_DETACHED, 4000u);
    CHECK(p.hold_until_ms == 5500u);
    muyu_policy_orient(&p, MUYU_ROTATE_ORIENT_LEFT, 4100u);
    CHECK(muyu_policy_step(&p, 5499u, 1).apply == -1);
    CHECK(muyu_policy_deadline(&p, 5000u) == 5500u);
    /* At 5500 ms hold expires -> sensor arms fresh 100 ms dwell -> triggers at 5600 ms. */
    CHECK(muyu_policy_step(&p, 5500u, 1).apply == -1);
    d = muyu_policy_step(&p, 5600u, 1);
    CHECK(d.apply == 270);
}

static void test_policy_external_keyboard_landscape_lock(void)
{
    MuyuRotatePolicyConfig cfg;
    MuyuRotatePolicy p;
    MuyuRotateDecision d;
    muyu_policy_defaults(&cfg);
    cfg.core.cooldown_ms = 0u;
    muyu_policy_init(&p, &cfg);

    muyu_policy_observed(&p, 90, 1000u);
    muyu_policy_cover(&p, MUYU_COVER_DETACHED, 1000u);
    muyu_policy_orient(&p, MUYU_ROTATE_ORIENT_RIGHT, 1000u);

    /* External USB/BT keyboard connects -> snaps to 0 deg landscape. */
    muyu_policy_external_keyboard(&p, 1, 2000u);
    d = muyu_policy_step(&p, 2000u, 1);
    CHECK(d.apply == 0 && d.want == 0);
    muyu_policy_applied(&p, 0, 1, 2000u);
    muyu_policy_observed(&p, 0, 2050u);
    CHECK(p.shown == 0);

    /* Attach then detach cover while external keyboard remains connected -> stays locked in landscape. */
    muyu_policy_cover(&p, MUYU_COVER_ATTACHED, 3000u);
    muyu_policy_cover(&p, MUYU_COVER_DETACHED, 3500u);
    CHECK(p.hold_until_ms == 0u);
    muyu_policy_orient(&p, MUYU_ROTATE_ORIENT_BOTTOM, 3600u);
    CHECK(muyu_policy_step(&p, 4000u, 1).apply == -1);

    /* Disconnect external keyboard -> starts bounce hold (1500 ms), then auto-rotates to 180 after dwell. */
    muyu_policy_external_keyboard(&p, 0, 5000u);
    CHECK(p.hold_until_ms == 6500u);
    CHECK(muyu_policy_step(&p, 6499u, 1).apply == -1);
    CHECK(muyu_policy_step(&p, 6500u, 1).apply == -1); /* dwell */
    d = muyu_policy_step(&p, 6600u, 1);
    CHECK(d.apply == 180);

    /* External keyboard IGNORE mode leaves portrait rotation alone. */
    cfg.external_kbd_lock = MUYU_COVER_LOCK_IGNORE;
    muyu_policy_init(&p, &cfg);
    muyu_policy_observed(&p, 90, 1000u);
    muyu_policy_cover(&p, MUYU_COVER_DETACHED, 1000u);
    muyu_policy_external_keyboard(&p, 1, 1500u);
    CHECK(muyu_policy_step(&p, 1500u, 1).apply == -1);
}

static void test_policy_adaptive_idle_backoff(void)
{
    MuyuRotatePolicyConfig cfg;
    MuyuRotatePolicy p;
    muyu_policy_defaults(&cfg);
    muyu_policy_init(&p, &cfg);

    /* Direct adaptive poll curve: 250 -> 500 -> 1000 -> 2000 (awake cap), steady_hold -> 5000. */
    CHECK(muyu_rotate_adaptive_poll_ms(250u, 0u, 0, 1, 0) == 250u);
    CHECK(muyu_rotate_adaptive_poll_ms(250u, 1u, 0, 1, 0) == 500u);
    CHECK(muyu_rotate_adaptive_poll_ms(250u, 2u, 0, 1, 0) == 1000u);
    CHECK(muyu_rotate_adaptive_poll_ms(250u, 3u, 0, 1, 0) == 2000u);
    CHECK(muyu_rotate_adaptive_poll_ms(250u, 10u, 0, 1, 0) == 2000u);
    CHECK(muyu_rotate_adaptive_poll_ms(250u, 5u, 0, 1, 1) == MUYU_ROTATE_SLEEP_POLL_MS);
    CHECK(muyu_rotate_adaptive_poll_ms(250u, 0u, 1, 1, 0) == MUYU_ROTATE_SLEEP_POLL_MS);
    CHECK(muyu_rotate_adaptive_poll_ms(250u, 0u, 0, 0, 0) == MUYU_ROTATE_NO_SENSOR_POLL_MS);

    /* Policy-integrated next_poll_ms backs off when settled and resets on orientation event. */
    muyu_policy_observed(&p, 0, 1000u);
    muyu_policy_cover(&p, MUYU_COVER_DETACHED, 1000u);
    muyu_policy_orient(&p, MUYU_ROTATE_ORIENT_TOP, 1000u);
    CHECK(muyu_policy_next_poll_ms(&p, 1000u, 0, 1) == 250u);
    muyu_policy_note_idle_tick(&p);
    CHECK(muyu_policy_next_poll_ms(&p, 1250u, 0, 1) == 500u);
    muyu_policy_note_idle_tick(&p);
    muyu_policy_note_idle_tick(&p);
    CHECK(muyu_policy_next_poll_ms(&p, 2000u, 0, 1) == MUYU_ROTATE_IDLE_MAX_POLL_MS);

    /* Orientation change resets idle_ticks and returns exact dwell deadline (100 ms). */
    muyu_policy_orient(&p, MUYU_ROTATE_ORIENT_RIGHT, 3000u);
    CHECK(p.idle_ticks == 0u);
    CHECK(muyu_policy_step(&p, 3000u, 1).apply == -1);
    CHECK(muyu_policy_next_poll_ms(&p, 3000u, 0, 1) == 100u);

    /* Locked steady state ramps all the way to 5000 ms to minimize wakeups. */
    muyu_policy_orient(&p, MUYU_ROTATE_ORIENT_TOP, 3100u);
    muyu_policy_lock(&p, 1);
    for (int i = 0; i < 6; ++i) muyu_policy_note_idle_tick(&p);
    CHECK(muyu_policy_next_poll_ms(&p, 4000u, 0, 1) == MUYU_ROTATE_SLEEP_POLL_MS);
}

static void test_policy_manual_override_memory(void)
{
    MuyuRotatePolicyConfig cfg;
    MuyuRotatePolicy p;
    MuyuRotateDecision d;
    muyu_policy_defaults(&cfg);
    muyu_policy_init(&p, &cfg);

    muyu_policy_observed(&p, 0, 1000u);
    muyu_policy_orient(&p, MUYU_ROTATE_ORIENT_TOP, 1000u);

    /* User manually rotates to 90 deg via System Settings / MuyuControl while tablet is TOP (0). */
    muyu_policy_observed(&p, 90, 2000u);
    CHECK(p.manual == 1 && p.manual_edge_deg == 0 && p.manual_changes == 1u);

    /* Staying at TOP (0) or going flat does NOT undo manual override. */
    CHECK(muyu_policy_step(&p, 3000u, 1).apply == -1);
    muyu_policy_orient(&p, MUYU_ROTATE_ORIENT_FLAT, 3100u);
    CHECK(p.manual == 1);
    muyu_policy_orient(&p, MUYU_ROTATE_ORIENT_TOP, 3200u);
    CHECK(p.manual == 1);
    CHECK(muyu_policy_step(&p, 4000u, 1).apply == -1);

    /* Physically turning to BOTTOM (180 != manual_edge_deg 0) clears manual override and auto-rotates! */
    muyu_policy_orient(&p, MUYU_ROTATE_ORIENT_BOTTOM, 5000u);
    CHECK(p.manual == 0);
    CHECK(muyu_policy_step(&p, 5000u, 1).apply == -1); /* dwell */
    d = muyu_policy_step(&p, 5100u, 1);
    CHECK(d.apply == 180);
}

static void test_policy_readback_confirmation_and_backoff(void)
{
    MuyuRotatePolicyConfig cfg;
    MuyuRotatePolicy p;
    MuyuRotateDecision d;
    muyu_policy_defaults(&cfg);
    cfg.core.dwell_ms = 0u;
    cfg.core.cooldown_ms = 0u;
    muyu_policy_init(&p, &cfg);

    muyu_policy_observed(&p, 0, 1000u);
    muyu_policy_orient(&p, MUYU_ROTATE_ORIENT_RIGHT, 1000u);

    /* Request 90 deg; MonitorPanel accepts, but CGDisplayRotation stays 0 (unconfirmed). */
    d = muyu_policy_step(&p, 1000u, 1);
    CHECK(d.apply == 90);
    muyu_policy_applied(&p, 90, 1, 1000u);
    /* Stale read-back 0 while waiting is ignored; deadline polls every 250 ms until verify_ms (2000 ms). */
    muyu_policy_observed(&p, 0, 1250u);
    CHECK(p.asked == 90 && p.confirmed == 0u);
    CHECK(muyu_policy_deadline(&p, 1250u) == 1500u);
    CHECK(muyu_policy_step(&p, 2999u, 1).apply == -1);

    /* At 3000 ms (verify_ms elapsed): unconfirmed failure -> 2 s backoff (retry_at = 5000). */
    CHECK(muyu_policy_step(&p, 3000u, 1).apply == -1);
    CHECK(p.asked == -1 && p.unconfirmed == 1u && p.backoff_ms == 2000u && p.retry_at_ms == 5000u);
    CHECK(muyu_policy_step(&p, 4999u, 1).apply == -1);

    /* Retry at 5000 ms; MonitorPanel refuses -> backoff doubles to 4 s (retry_at = 9000). */
    d = muyu_policy_step(&p, 5000u, 1);
    CHECK(d.apply == 90);
    muyu_policy_applied(&p, 90, 0, 5000u);
    CHECK(p.refused == 1u && p.backoff_ms == 4000u && p.retry_at_ms == 9000u);
    CHECK(muyu_policy_step(&p, 8999u, 1).apply == -1);

    /* Physically turning to LEFT (270) clears backoff immediately! */
    muyu_policy_orient(&p, MUYU_ROTATE_ORIENT_LEFT, 5500u);
    CHECK(p.backoff_ms == 0u && p.retry_at_ms == 0u);
    d = muyu_policy_step(&p, 5500u, 1);
    CHECK(d.apply == 270);
    muyu_policy_applied(&p, 270, 1, 5500u);
    muyu_policy_observed(&p, 270, 5600u);
    CHECK(p.shown == 270 && p.confirmed == 1u && p.asked == -1);
}

int main(void)
{
    test_orient_mapping();
    test_degree_normalization();
    test_debounce_cooldown_and_lock();
    test_parsers_and_clamps();
    test_lock_combine();
    test_policy_cover_attach_hold_and_bounce();
    test_policy_external_keyboard_landscape_lock();
    test_policy_adaptive_idle_backoff();
    test_policy_manual_override_memory();
    test_policy_readback_confirmation_and_backoff();
    if (g_failures == 0) {
        printf("PASS: muyu-rotate host tests (all checks passed)\n");
        return 0;
    }
    fprintf(stderr, "FAIL: %d check(s) failed\n", g_failures);
    return 1;
}
