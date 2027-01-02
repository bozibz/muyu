/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for drivers/common/power/MuyuTimerRegistry.h.
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion \
 *      -fsanitize=address,undefined -I. \
 *      tests/kernel/test_muyu_timer_registry.c -o /tmp/test_muyu_timer_registry \
 *      && /tmp/test_muyu_timer_registry
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "drivers/common/power/MuyuTimerRegistry.h"

static void
test_leeway_clamping(void)
{
	/* Event-driven / zero period keeps requested leeway (usually 0). */
	assert(muyu_timer_min_leeway_us(0u) == 0u);
	assert(muyu_timer_clamp_leeway_us(0u, 0u) == 0u);
	assert(muyu_timer_clamp_leeway_us(0u, 500u) == 500u);

	/* Ceiling division guarantees >= 10% even for non-multiples of 10. */
	assert(muyu_timer_min_leeway_us(1u) == 1u);
	assert(muyu_timer_min_leeway_us(9u) == 1u);
	assert(muyu_timer_min_leeway_us(10u) == 1u);
	assert(muyu_timer_min_leeway_us(11u) == 2u);
	assert(muyu_timer_min_leeway_us(15u) == 2u);
	assert(muyu_timer_min_leeway_us(100u) == 10u);
	assert(muyu_timer_min_leeway_us(500000u) == 50000u);
	assert(muyu_timer_min_leeway_us(UINT64_MAX) == (UINT64_MAX / 10u) + 1u);

	/* Requested leeway below 10% is clamped up; >= 10% is preserved. */
	assert(muyu_timer_clamp_leeway_us(1000u, 0u) == 100u);
	assert(muyu_timer_clamp_leeway_us(1000u, 99u) == 100u);
	assert(muyu_timer_clamp_leeway_us(1000u, 100u) == 100u);
	assert(muyu_timer_clamp_leeway_us(1000u, 250u) == 250u);
	assert(muyu_timer_clamp_leeway_us(15u, 1u) == 2u);
	assert(muyu_timer_clamp_leeway_us(15u, 3u) == 3u);

	/* Percentage calculation is exact and overflow-safe. */
	assert(muyu_timer_leeway_pct(0u, 0u) == 0u);
	assert(muyu_timer_leeway_pct(1000u, 100u) == 10u);
	assert(muyu_timer_leeway_pct(15u, 2u) == 13u);
	assert(muyu_timer_leeway_pct(500000u, 50000u) == 10u);
	assert(muyu_timer_leeway_pct(1000u, 1000u) == 100u);
	assert(muyu_timer_leeway_pct(1000u, 2500u) == 250u);
	assert(muyu_timer_leeway_pct(UINT64_MAX, UINT64_MAX) == 100u);
	assert(muyu_timer_leeway_pct(UINT64_MAX, (UINT64_MAX / 10u) + 1u) == 10u);
	assert(muyu_timer_leeway_pct(1u, UINT64_MAX) == UINT64_MAX);
}

static void
test_register_duplicate_and_validation(void)
{
	struct muyu_timer_registry reg = MUYU_TIMER_REGISTRY_INIT;
	assert(muyu_timer_count(&reg) == 0u);

	/* Reject invalid pointers and malformed names/owners. */
	assert(muyu_timer_register(NULL, "a", "kext", 1000u, 0u, false, true) == MUYU_TIMER_ERR_NULL);
	assert(muyu_timer_register(&reg, NULL, "kext", 1000u, 0u, false, true) == MUYU_TIMER_ERR_INVALID);
	assert(muyu_timer_register(&reg, "", "kext", 1000u, 0u, false, true) == MUYU_TIMER_ERR_INVALID);
	assert(muyu_timer_register(&reg, "bad,name", "kext", 1000u, 0u, false, true) == MUYU_TIMER_ERR_INVALID);
	assert(muyu_timer_register(&reg, "bad=name", "kext", 1000u, 0u, false, true) == MUYU_TIMER_ERR_INVALID);
	assert(muyu_timer_register(&reg, "bad name", "kext", 1000u, 0u, false, true) == MUYU_TIMER_ERR_INVALID);
	assert(muyu_timer_register(&reg, "bad;name", "kext", 1000u, 0u, false, true) == MUYU_TIMER_ERR_INVALID);
	assert(muyu_timer_register(&reg, "ok", "", 1000u, 0u, false, true) == MUYU_TIMER_ERR_INVALID);
	assert(muyu_timer_register(&reg, "ok", "bad,owner", 1000u, 0u, false, true) == MUYU_TIMER_ERR_INVALID);

	/* Overlong name rejected cleanly. */
	char long_name[MUYU_TIMER_NAME_MAX + 4u];
	memset(long_name, 'x', sizeof(long_name) - 1u);
	long_name[sizeof(long_name) - 1u] = '\0';
	assert(muyu_timer_register(&reg, long_name, "kext", 1000u, 0u, false, true) == MUYU_TIMER_ERR_INVALID);

	/* Valid registration clamps leeway >= 10%. */
	const int32_t h0 = muyu_timer_register(&reg, "wifi.tx_idle", "PianoWifi", 16000u, 500u, false, true);
	assert(h0 >= 0);
	assert(muyu_timer_count(&reg) == 1u);
	assert(muyu_timer_find(&reg, "wifi.tx_idle") == h0);
	assert(muyu_timer_find(&reg, "missing") == MUYU_TIMER_ERR_NOT_FOUND);

	struct muyu_timer_entry snap;
	assert(muyu_timer_get(&reg, h0, &snap) == MUYU_TIMER_OK);
	assert(strcmp(snap.name, "wifi.tx_idle") == 0);
	assert(strcmp(snap.owner_kext, "PianoWifi") == 0);
	assert(snap.period_us == 16000u);
	assert(snap.leeway_us == 1600u);
	assert(snap.fire_count == 0u);
	assert(!snap.event_driven);
	assert(snap.active);
	assert(snap.occupied);

	/* Duplicate registration rejected without bumping count. */
	assert(muyu_timer_register(&reg, "wifi.tx_idle", "OtherKext", 50000u, 5000u, true, false) ==
	       MUYU_TIMER_ERR_DUPLICATE);
	assert(muyu_timer_count(&reg) == 1u);

	/* Update period re-clamps leeway. */
	assert(muyu_timer_update_period(&reg, h0, 100000u, 100u) == MUYU_TIMER_OK);
	assert(muyu_timer_get(&reg, h0, &snap) == MUYU_TIMER_OK);
	assert(snap.period_us == 100000u);
	assert(snap.leeway_us == 10000u);

	/* Update active flag. */
	assert(muyu_timer_set_active(&reg, h0, false) == MUYU_TIMER_OK);
	assert(muyu_timer_get(&reg, h0, &snap) == MUYU_TIMER_OK);
	assert(!snap.active);
}

static void
test_table_full_and_unregister(void)
{
	struct muyu_timer_registry reg;
	muyu_timer_registry_init(&reg);

	int32_t handles[MUYU_TIMER_REGISTRY_MAX_ENTRIES];
	for (uint32_t i = 0u; i < MUYU_TIMER_REGISTRY_MAX_ENTRIES; ++i) {
		char name[32];
		snprintf(name, sizeof(name), "timer_%u", i);
		handles[i] = muyu_timer_register(&reg, name, "TestKext", 10000u, 0u, false, true);
		assert(handles[i] >= 0);
	}
	assert(muyu_timer_count(&reg) == MUYU_TIMER_REGISTRY_MAX_ENTRIES);

	/* 65th registration fails with FULL. */
	assert(muyu_timer_register(&reg, "overflow", "TestKext", 10000u, 1000u, false, true) ==
	       MUYU_TIMER_ERR_FULL);

	/* Unregister one slot by handle and verify reuse. */
	assert(muyu_timer_unregister(&reg, handles[7]) == MUYU_TIMER_OK);
	assert(muyu_timer_unregister(&reg, handles[7]) == MUYU_TIMER_ERR_NOT_FOUND);
	assert(muyu_timer_count(&reg) == MUYU_TIMER_REGISTRY_MAX_ENTRIES - 1u);

	const int32_t reused = muyu_timer_register(&reg, "reused_slot", "TestKext", 20000u, 5000u, true, true);
	assert(reused == handles[7]);
	assert(muyu_timer_count(&reg) == MUYU_TIMER_REGISTRY_MAX_ENTRIES);

	/* Unregister by name. */
	assert(muyu_timer_unregister_by_name(&reg, "reused_slot") == MUYU_TIMER_OK);
	assert(muyu_timer_unregister_by_name(&reg, "reused_slot") == MUYU_TIMER_ERR_NOT_FOUND);
	assert(muyu_timer_count(&reg) == MUYU_TIMER_REGISTRY_MAX_ENTRIES - 1u);

	/* Out-of-range handles fail cleanly. */
	assert(muyu_timer_unregister(&reg, -1) == MUYU_TIMER_ERR_INVALID);
	assert(muyu_timer_unregister(&reg, (int32_t)MUYU_TIMER_REGISTRY_MAX_ENTRIES) == MUYU_TIMER_ERR_INVALID);
}

static void
test_fire_counters(void)
{
	struct muyu_timer_registry reg;
	muyu_timer_registry_init(&reg);

	const int32_t h1 = muyu_timer_register(&reg, "gpu.mailbox", "MuyuGpu", 64000u, 0u, false, true);
	const int32_t h2 = muyu_timer_register(&reg, "power.poll", "MuyuPower", 1000000u, 150000u, false, true);
	assert(h1 >= 0 && h2 >= 0);

	for (int i = 0; i < 42; ++i) {
		assert(muyu_timer_record_fire(&reg, h1) == MUYU_TIMER_OK);
	}
	assert(muyu_timer_record_fire_delta(&reg, h2, 100u) == MUYU_TIMER_OK);
	assert(muyu_timer_total_fires(&reg) == 142u);

	struct muyu_timer_entry e1, e2;
	assert(muyu_timer_get(&reg, h1, &e1) == MUYU_TIMER_OK);
	assert(muyu_timer_get(&reg, h2, &e2) == MUYU_TIMER_OK);
	assert(e1.fire_count == 42u);
	assert(e1.leeway_us == 6400u);
	assert(e2.fire_count == 100u);
	assert(e2.leeway_us == 150000u);

	/* Invalid / unregistered fire calls fail safely. */
	assert(muyu_timer_record_fire(&reg, -1) == MUYU_TIMER_ERR_INVALID);
	assert(muyu_timer_record_fire(&reg, 63) == MUYU_TIMER_ERR_NOT_FOUND);
	assert(muyu_timer_unregister(&reg, h1) == MUYU_TIMER_OK);
	assert(muyu_timer_record_fire(&reg, h1) == MUYU_TIMER_ERR_NOT_FOUND);
	assert(muyu_timer_total_fires(&reg) == 100u);
}

static void
test_formatting_and_bounds(void)
{
	struct muyu_timer_registry reg;
	muyu_timer_registry_init(&reg);

	const int32_t h1 = muyu_timer_register(&reg, "usb.watch", "PianoUsbHost", 500000u, 10000u, false, true);
	const int32_t h2 = muyu_timer_register(&reg, "adsp.retry", "MuyuAdspGlink", 0u, 0u, true, false);
	assert(h1 >= 0 && h2 >= 0);
	assert(muyu_timer_record_fire_delta(&reg, h1, 7u) == MUYU_TIMER_OK);

	struct muyu_timer_entry e1;
	assert(muyu_timer_get(&reg, h1, &e1) == MUYU_TIMER_OK);

	char buf[256];
	size_t out_len = 0u;
	const int32_t n = muyu_timer_format_entry(&e1, buf, sizeof(buf), &out_len);
	assert(n > 0);
	assert((size_t)n == out_len);
	assert(strcmp(buf,
	              "name=usb.watch,period_us=500000,leeway_us=50000,fires=7,pct=10,owner=PianoUsbHost,ev=0,act=1") == 0);

	/* Zero-length buffer returns TOO_SMALL without dereferencing buf. */
	assert(muyu_timer_format_entry(&e1, buf, 0u, &out_len) == MUYU_TIMER_ERR_TOO_SMALL);
	assert(out_len == 0u);

	/* Exact-fit buffer succeeds; 1 byte shorter truncates and NUL-terminates. */
	const size_t exact_cap = strlen(buf) + 1u;
	char exact[256];
	assert(muyu_timer_format_entry(&e1, exact, exact_cap, &out_len) == (int32_t)(exact_cap - 1u));
	assert(strcmp(exact, buf) == 0);

	char small[16];
	memset(small, 'Z', sizeof(small));
	assert(muyu_timer_format_entry(&e1, small, sizeof(small), &out_len) == MUYU_TIMER_ERR_TOO_SMALL);
	assert(out_len == sizeof(small) - 1u);
	assert(small[sizeof(small) - 1u] == '\0');
	assert(strncmp(small, "name=usb.watch,", sizeof(small) - 1u) == 0);

	/* Multi-entry sysctl dump format. */
	char all[512];
	const int32_t count = muyu_timer_format_all(&reg, all, sizeof(all), &out_len);
	assert(count == 2);
	assert(out_len == strlen(all));
	const char *expected_all =
		"name=usb.watch,period_us=500000,leeway_us=50000,fires=7,pct=10,owner=PianoUsbHost,ev=0,act=1\n"
		"name=adsp.retry,period_us=0,leeway_us=0,fires=0,pct=0,owner=MuyuAdspGlink,ev=1,act=0";
	assert(strcmp(all, expected_all) == 0);

	/* Truncated multi-entry dump returns TOO_SMALL and stays NUL-terminated. */
	char tiny[100];
	assert(muyu_timer_format_all(&reg, tiny, sizeof(tiny), &out_len) == MUYU_TIMER_ERR_TOO_SMALL);
	assert(out_len < sizeof(tiny));
	assert(tiny[out_len] == '\0');
	assert(tiny[sizeof(tiny) - 1u] == '\0' || out_len < sizeof(tiny) - 1u);
}

int
main(void)
{
	test_leeway_clamping();
	test_register_duplicate_and_validation();
	test_table_full_and_unregister();
	test_fire_counters();
	test_formatting_and_bounds();
	puts("test_muyu_timer_registry: all tests passed");
	return 0;
}
