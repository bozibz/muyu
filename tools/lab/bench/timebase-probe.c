// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * timebase-probe: userspace verification and microbenchmark for UX1
 * (19.2 MHz counter scaled 5/4 to 24 MHz timebase via droidvm-timebase-hz).
 *
 * Build on macOS / arm64e target:
 *   cc -O2 -Wall -Wextra -o timebase-probe tools/bench/timebase-probe.c
 *   codesign --force --sign - --pagesize 4096 timebase-probe
 */
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include <time.h>

static uint64_t
read_slow_traps(int *ok)
{
	uint64_t val = 0;
	size_t len = sizeof(val);

	if (sysctlbyname("machdep.timebase_traps", &val, &len, NULL, 0) != 0) {
		*ok = 0;
		return 0;
	}
	*ok = 1;
	return val;
}

static uint64_t
timespec_ns(const struct timespec *ts)
{
	return (uint64_t)ts->tv_sec * 1000000000ULL + (uint64_t)ts->tv_nsec;
}

int
main(int argc, char **argv)
{
	uint64_t iters = 1000000ULL;

	if (argc > 1) {
		char *end = NULL;
		unsigned long long parsed = strtoull(argv[1], &end, 10);
		if (end != argv[1] && parsed > 0) {
			iters = (uint64_t)parsed;
		}
	}

	mach_timebase_info_data_t info = { 0, 0 };
	mach_timebase_info(&info);
	printf("timebase_info: numer=%u denom=%u\n", info.numer, info.denom);

	int trap_ok0 = 0, trap_ok1 = 0;
	uint64_t traps_before = read_slow_traps(&trap_ok0);

	/* 1. Monotonicity + latency probe for mach_absolute_time() */
	struct timespec wall0, wall1;
	clock_gettime(CLOCK_MONOTONIC_RAW, &wall0);
	uint64_t abs_prev = mach_absolute_time();
	uint64_t abs_start = abs_prev;
	uint64_t abs_back = 0;
	for (uint64_t i = 0; i < iters; i++) {
		uint64_t now = mach_absolute_time();
		if (now < abs_prev) {
			abs_back++;
		}
		abs_prev = now;
	}
	clock_gettime(CLOCK_MONOTONIC_RAW, &wall1);
	uint64_t abs_end = abs_prev;

	uint64_t traps_after_abs = read_slow_traps(&trap_ok1);

	/* 2. Monotonicity + latency probe for mach_continuous_time() */
	struct timespec cwall0, cwall1;
	clock_gettime(CLOCK_MONOTONIC_RAW, &cwall0);
	uint64_t cont_prev = mach_continuous_time();
	uint64_t cont_start = cont_prev;
	uint64_t cont_back = 0;
	uint64_t cont_lt_abs = 0;
	for (uint64_t i = 0; i < iters; i++) {
		uint64_t now = mach_continuous_time();
		if (now < cont_prev) {
			cont_back++;
		}
		cont_prev = now;
	}
	clock_gettime(CLOCK_MONOTONIC_RAW, &cwall1);
	uint64_t cont_end = cont_prev;
	uint64_t a = mach_absolute_time();
	uint64_t c = mach_continuous_time();
	if (c < a) {
		cont_lt_abs++;
	}

	uint64_t traps_after_cont = read_slow_traps(&trap_ok1);

	uint64_t abs_wall_ns = timespec_ns(&wall1) - timespec_ns(&wall0);
	uint64_t cont_wall_ns = timespec_ns(&cwall1) - timespec_ns(&cwall0);
	double abs_ns_per_call = (double)abs_wall_ns / (double)iters;
	double cont_ns_per_call = (double)cont_wall_ns / (double)iters;

	double abs_scaled_ns = (double)(abs_end - abs_start) * (double)info.numer / (double)info.denom;
	double abs_ratio = abs_wall_ns ? abs_scaled_ns / (double)abs_wall_ns : 0.0;
	double cont_scaled_ns = (double)(cont_end - cont_start) * (double)info.numer / (double)info.denom;
	double cont_ratio = cont_wall_ns ? cont_scaled_ns / (double)cont_wall_ns : 0.0;

	printf("abstime:  iters=%llu ns/call=%.1f back=%llu scale_ratio=%.6f\n",
	    (unsigned long long)iters, abs_ns_per_call,
	    (unsigned long long)abs_back, abs_ratio);
	printf("conttime: iters=%llu ns/call=%.1f back=%llu lt_abs=%llu scale_ratio=%.6f\n",
	    (unsigned long long)iters, cont_ns_per_call,
	    (unsigned long long)cont_back, (unsigned long long)cont_lt_abs, cont_ratio);

	if (trap_ok0 && trap_ok1) {
		uint64_t abs_traps = traps_after_abs - traps_before;
		uint64_t cont_traps = traps_after_cont - traps_after_abs;
		printf("slow_traps: abs_delta=%llu cont_delta=%llu (fast-trap hit ~= %.2f%% / %.2f%%)\n",
		    (unsigned long long)abs_traps, (unsigned long long)cont_traps,
		    iters > abs_traps ? 100.0 * (double)(iters - abs_traps) / (double)iters : 0.0,
		    iters > cont_traps ? 100.0 * (double)(iters - cont_traps) / (double)iters : 0.0);
	} else {
		printf("slow_traps: unavailable (machdep.timebase_traps sysctl missing)\n");
	}

	if (abs_back != 0 || cont_back != 0 || cont_lt_abs != 0) {
		fprintf(stderr, "FAIL: non-monotonic timebase detected\n");
		return 1;
	}
	return 0;
}
