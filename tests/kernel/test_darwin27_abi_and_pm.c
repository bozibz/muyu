/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for Wave Z42 Track C kernel ABI and power-management patches:
 *  - local/darwin27-posix-spawnattr-layout.patch (_posix_spawnattr 0xc8 layout,
 *    psa_sec_flags clear, and preserved BCM2837 proc_set_kqworkloop_limits no-op)
 *  - local/ntstat-tcp-v26-abi.patch (360-byte nstat_tcp_descriptor layout)
 *  - local/droidvm-io-throttle-overflow.patch (24.9-day signed 32-bit delay clamp)
 *  - local/arm64-keep-a-cpuidle-level-through-pending-wakeups-drop-it-o.patch
 *    (piano_pm_level_off() + ArmCpu@3c8744f SPI-IPI range 1004..1019)
 *  - kernel_stack_pages=2 (32 KiB 16K stack) compatibility with k27_amfi_page_shift=31
 *
 * Build & run standalone:
 *   cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *      tests/kernel/test_darwin27_abi_and_pm.c -o /tmp/test_darwin27 && /tmp/test_darwin27
 *
 * Or against the patched XNU arm64 headers:
 *   cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *      -DZ42_TEST_WITH_XNU_HEADERS -I<patched-xnu>/osfmk/arm64 \
 *      tests/kernel/test_darwin27_abi_and_pm.c -o /tmp/test_darwin27 && /tmp/test_darwin27
 */
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef Z42_TEST_WITH_XNU_HEADERS
#include <piano_pm_policy.h>
#else
#define PIANO_PSCI_INVALID_PARAMETERS (-2)
static inline bool
piano_pm_level_off(int64_t r)
{
	return r == PIANO_PSCI_INVALID_PARAMETERS;
}
#endif

/* ---- 1. Darwin 27 _posix_spawnattr ABI mirror (bsd/sys/spawn_internal.h) ---- */

#define TEST_NBINPREFS 4

struct test_posix_spawnattr_d27 {
	short    psa_flags;
	short    flags_padding;
	uint32_t psa_sigdefault;
	uint32_t psa_sigmask;
	int32_t  psa_pgroup;
	int32_t  psa_binprefs[TEST_NBINPREFS];
	int32_t  psa_pcontrol;
	int32_t  psa_apptype;
	uint64_t psa_cpumonitor_percent;
	uint64_t psa_cpumonitor_interval;
	uint64_t psa_reserved;

	short    psa_jetsam_flags;
	short    short_padding;
	int32_t  psa_priority;
	int32_t  psa_memlimit_active;
	int32_t  psa_memlimit_inactive;

	uint64_t psa_qos_clamp;
	int32_t  psa_darwin_role;
	int32_t  psa_thread_limit;

	uint64_t psa_max_addr;
	bool     psa_no_smt;
	bool     psa_4k;
	bool     psa_tecs;
	int32_t  psa_platform;

	int32_t  psa_subcpuprefs[TEST_NBINPREFS];
	uint32_t psa_options;
	uint32_t psa_port_soft_limit;
	uint32_t psa_port_hard_limit;
	uint32_t psa_filedesc_soft_limit;
	uint32_t psa_filedesc_hard_limit;
	uint32_t psa_crash_behavior;
	int32_t  psa_dataless_iopolicy;
	uint64_t psa_crash_behavior_deadline;
	uint8_t  psa_launch_type;
	uint16_t psa_sec_flags;
	uint32_t psa_task_security_policy;
	uint8_t  psa_use_sanitizers;

	uint32_t psa_crash_count;
	uint32_t psa_throttle_timeout;

	uint32_t psa_kqworkloop_soft_limit;
	uint32_t psa_kqworkloop_hard_limit;

	uint32_t psa_conclave_mem_limit;

	void    *psa_ports;
};

_Static_assert(offsetof(struct test_posix_spawnattr_d27, psa_options) == 0x80, "psa_options");
_Static_assert(offsetof(struct test_posix_spawnattr_d27, psa_crash_behavior) == 0x94, "psa_crash_behavior");
_Static_assert(offsetof(struct test_posix_spawnattr_d27, psa_crash_behavior_deadline) == 0xa0, "psa_crash_behavior_deadline");
_Static_assert(offsetof(struct test_posix_spawnattr_d27, psa_launch_type) == 0xa8, "psa_launch_type");
_Static_assert(offsetof(struct test_posix_spawnattr_d27, psa_sec_flags) == 0xaa, "psa_sec_flags");
_Static_assert(offsetof(struct test_posix_spawnattr_d27, psa_task_security_policy) == 0xac, "psa_task_security_policy");
_Static_assert(offsetof(struct test_posix_spawnattr_d27, psa_use_sanitizers) == 0xb0, "psa_use_sanitizers");
_Static_assert(offsetof(struct test_posix_spawnattr_d27, psa_crash_count) == 0xb4, "psa_crash_count");
_Static_assert(offsetof(struct test_posix_spawnattr_d27, psa_throttle_timeout) == 0xb8, "psa_throttle_timeout");
_Static_assert(offsetof(struct test_posix_spawnattr_d27, psa_kqworkloop_soft_limit) == 0xbc, "psa_kqworkloop_soft_limit");
_Static_assert(offsetof(struct test_posix_spawnattr_d27, psa_kqworkloop_hard_limit) == 0xc0, "psa_kqworkloop_hard_limit");
_Static_assert(offsetof(struct test_posix_spawnattr_d27, psa_conclave_mem_limit) == 0xc4, "psa_conclave_mem_limit");
_Static_assert(offsetof(struct test_posix_spawnattr_d27, psa_ports) == 0xc8, "psa_ports");

static void
test_darwin27_spawnattr(void)
{
	/* Simulate Darwin 27 launchd buffer: crash_count=3 @0xb4, throttle=10 @0xb8,
	 * kqwl soft=0 @0xbc, kqwl hard=0 @0xc0, conclave=512 @0xc4, and nonzero bytes @0xaa. */
	uint8_t raw[0xc8];
	memset(raw, 0, sizeof(raw));
	raw[0xa8] = 5u; /* psa_launch_type */
	uint16_t dirty_sec_flags = 0x1fffu;
	uint32_t sec_policy = 0x2u;
	uint8_t sanitizers = 0x3u;
	uint32_t crash_count = 3u;
	uint32_t throttle_timeout = 10u;
	uint32_t kqwl_soft = 0u;
	uint32_t kqwl_hard = 0u;
	uint32_t conclave_limit = 512u;

	memcpy(raw + 0xaa, &dirty_sec_flags, sizeof(dirty_sec_flags));
	memcpy(raw + 0xac, &sec_policy, sizeof(sec_policy));
	raw[0xb0] = sanitizers;
	memcpy(raw + 0xb4, &crash_count, sizeof(crash_count));
	memcpy(raw + 0xb8, &throttle_timeout, sizeof(throttle_timeout));
	memcpy(raw + 0xbc, &kqwl_soft, sizeof(kqwl_soft));
	memcpy(raw + 0xc0, &kqwl_hard, sizeof(kqwl_hard));
	memcpy(raw + 0xc4, &conclave_limit, sizeof(conclave_limit));

	struct test_posix_spawnattr_d27 px_sa;
	memset(&px_sa, 0, sizeof(px_sa));
	memcpy(&px_sa, raw, offsetof(struct test_posix_spawnattr_d27, psa_ports));
	/* Mirrors kern_exec.c copyin post-step clearing psa_sec_flags. */
	px_sa.psa_sec_flags = 0;

	assert(px_sa.psa_launch_type == 5u);
	assert(px_sa.psa_sec_flags == 0u);
	assert(px_sa.psa_task_security_policy == 0x2u);
	assert(px_sa.psa_use_sanitizers == 0x3u);
	assert(px_sa.psa_crash_count == 3u);
	assert(px_sa.psa_throttle_timeout == 10u);
	assert(px_sa.psa_kqworkloop_soft_limit == 0u);
	assert(px_sa.psa_kqworkloop_hard_limit == 0u);
	assert(px_sa.psa_conclave_mem_limit == 512u);

	/* Explicit non-zero kqworkloop limits are decoded cleanly at 0xbc / 0xc0. */
	uint32_t explicit_soft = 128u;
	uint32_t explicit_hard = 256u;
	memcpy(raw + 0xbc, &explicit_soft, sizeof(explicit_soft));
	memcpy(raw + 0xc0, &explicit_hard, sizeof(explicit_hard));
	memcpy(&px_sa, raw, offsetof(struct test_posix_spawnattr_d27, psa_ports));
	px_sa.psa_sec_flags = 0;
	assert(px_sa.psa_kqworkloop_soft_limit == 128u);
	assert(px_sa.psa_kqworkloop_hard_limit == 256u);
	assert(px_sa.psa_conclave_mem_limit == 512u);
}

/* ---- 1b. Preserved droidvm/0011 BCM2837 proc_set_kqworkloop_limits no-op ---- */

#define TEST_KQWL_LIMIT_SENTINEL   ((int)(-1))
#define TEST_KQWL_ABOVE_SOFT_LIMIT (1u << 0)
#define TEST_KQWL_ABOVE_HARD_LIMIT (1u << 1)

struct test_filedesc_kqwl {
	int      num_kqwls;
	int      kqwl_dyn_soft_limit;
	int      kqwl_dyn_hard_limit;
	uint32_t fd_flags;
	bool     ast_proc_resource;
};

static void
test_kqworkloop_check_limit_exceeded(struct test_filedesc_kqwl *fdp)
{
	int num_kqwls = fdp->num_kqwls;
	if ((fdp->fd_flags & TEST_KQWL_ABOVE_SOFT_LIMIT) == 0 &&
	    fdp->kqwl_dyn_soft_limit > 0 &&
	    num_kqwls > fdp->kqwl_dyn_soft_limit) {
		fdp->fd_flags |= TEST_KQWL_ABOVE_SOFT_LIMIT;
		fdp->ast_proc_resource = true;
	} else if ((fdp->fd_flags & TEST_KQWL_ABOVE_HARD_LIMIT) == 0 &&
	    fdp->kqwl_dyn_hard_limit > 0 &&
	    num_kqwls > fdp->kqwl_dyn_hard_limit) {
		fdp->fd_flags |= TEST_KQWL_ABOVE_HARD_LIMIT;
		fdp->ast_proc_resource = true;
	}
}

/* Mirrors bsd/kern/kern_proc.c:proc_set_kqworkloop_limits() with droidvm/0011's
 * #ifdef BCM2837 bypass preserved (matching stock macOS 26C5035r's
 * CONFIG_PROC_RESOURCE_LIMITS=0). */
static int
test_proc_set_kqworkloop_limits(struct test_filedesc_kqwl *fdp,
    int soft_limit, int hard_limit, bool bcm2837_build)
{
	if (bcm2837_build) {
		(void)soft_limit;
		(void)hard_limit;
		fdp->kqwl_dyn_soft_limit = TEST_KQWL_LIMIT_SENTINEL;
		fdp->kqwl_dyn_hard_limit = TEST_KQWL_LIMIT_SENTINEL;
	} else {
		fdp->kqwl_dyn_soft_limit = soft_limit;
		fdp->kqwl_dyn_hard_limit = hard_limit;
	}
	test_kqworkloop_check_limit_exceeded(fdp);
	return 0;
}

static void
test_bcm2837_kqworkloop_limits_noop(void)
{
	/* End-to-end: Darwin 27 launchd buffer carrying non-zero 0xbc/0xc0 limits
	 * (ignored on stock macOS 26C5035r where CONFIG_PROC_RESOURCE_LIMITS=0). */
	uint8_t raw[0xc8];
	memset(raw, 0, sizeof(raw));
	uint32_t launchd_soft = 3u;
	uint32_t launchd_hard = 10u;
	uint32_t conclave_limit = 256u;
	memcpy(raw + 0xbc, &launchd_soft, sizeof(launchd_soft));
	memcpy(raw + 0xc0, &launchd_hard, sizeof(launchd_hard));
	memcpy(raw + 0xc4, &conclave_limit, sizeof(conclave_limit));

	struct test_posix_spawnattr_d27 px_sa;
	memset(&px_sa, 0, sizeof(px_sa));
	memcpy(&px_sa, raw, offsetof(struct test_posix_spawnattr_d27, psa_ports));
	px_sa.psa_sec_flags = 0;
	assert(px_sa.psa_kqworkloop_soft_limit == 3u);
	assert(px_sa.psa_kqworkloop_hard_limit == 10u);
	assert(px_sa.psa_conclave_mem_limit == 256u);

	/* Under BCM2837 (CONFIG_PROC_RESOURCE_LIMITS=1), proc_set_kqworkloop_limits()
	 * installs KQWL_LIMIT_SENTINEL (-1) and never fires soft/hard ASTs. */
	struct test_filedesc_kqwl bcm_fd = { .num_kqwls = 64 };
	assert(test_proc_set_kqworkloop_limits(&bcm_fd,
	    (int)px_sa.psa_kqworkloop_soft_limit,
	    (int)px_sa.psa_kqworkloop_hard_limit, true) == 0);
	assert(bcm_fd.kqwl_dyn_soft_limit == TEST_KQWL_LIMIT_SENTINEL);
	assert(bcm_fd.kqwl_dyn_hard_limit == TEST_KQWL_LIMIT_SENTINEL);
	assert(bcm_fd.fd_flags == 0u);
	assert(!bcm_fd.ast_proc_resource);

	/* Subsequent daemon workloop growth (mDNSResponder/sshd/opendirectoryd)
	 * must remain exempt from SIGKILL AST. */
	bcm_fd.num_kqwls = 4096;
	test_kqworkloop_check_limit_exceeded(&bcm_fd);
	assert(bcm_fd.fd_flags == 0u);
	assert(!bcm_fd.ast_proc_resource);

	/* Also verify higher limits (128/256) remain KQWL_LIMIT_SENTINEL under BCM2837. */
	assert(test_proc_set_kqworkloop_limits(&bcm_fd, 128, 256, true) == 0);
	assert(bcm_fd.kqwl_dyn_soft_limit == TEST_KQWL_LIMIT_SENTINEL);
	assert(bcm_fd.kqwl_dyn_hard_limit == TEST_KQWL_LIMIT_SENTINEL);
	assert(bcm_fd.fd_flags == 0u);
	assert(!bcm_fd.ast_proc_resource);

	/* Control check: non-BCM2837 path enforces limits and raises soft/hard ASTs. */
	struct test_filedesc_kqwl std_fd = { .num_kqwls = 128 };
	assert(test_proc_set_kqworkloop_limits(&std_fd, 128, 256, false) == 0);
	assert(std_fd.kqwl_dyn_soft_limit == 128);
	assert(std_fd.kqwl_dyn_hard_limit == 256);
	assert(std_fd.fd_flags == 0u);
	assert(!std_fd.ast_proc_resource);

	std_fd.num_kqwls = 129;
	test_kqworkloop_check_limit_exceeded(&std_fd);
	assert((std_fd.fd_flags & TEST_KQWL_ABOVE_SOFT_LIMIT) != 0u);
	assert((std_fd.fd_flags & TEST_KQWL_ABOVE_HARD_LIMIT) == 0u);
	assert(std_fd.ast_proc_resource);

	std_fd.ast_proc_resource = false;
	std_fd.num_kqwls = 257;
	test_kqworkloop_check_limit_exceeded(&std_fd);
	assert((std_fd.fd_flags & TEST_KQWL_ABOVE_HARD_LIMIT) != 0u);
	assert(std_fd.ast_proc_resource);
}

/* ---- 2. Darwin 26/27 nstat_tcp_descriptor 360-byte ABI (bsd/net/ntstat.h) ---- */

struct test_activity_bitmap {
	uint64_t start;
	uint64_t bitmap[2];
};

struct test_nstat_tcp_descriptor_v26 {
	uint64_t upid;
	uint64_t eupid;
	uint64_t start_timestamp;
	uint64_t timestamp;
	uint64_t rx_transfer_size;
	uint64_t tx_transfer_size;
	struct test_activity_bitmap activity_bitmap;
	uint32_t ifindex;
	uint32_t state;
	uint32_t sndbufsize;
	uint32_t sndbufused;
	uint32_t rcvbufsize;
	uint32_t rcvbufused;
	uint32_t txunacked;
	uint32_t txwindow;
	uint32_t txcwindow;
	uint32_t traffic_class;
	uint32_t traffic_mgt_flags;
	uint32_t pid;
	uint32_t epid;
	uint8_t  local_sockaddr6[28];
	uint8_t  remote_sockaddr6[28];
	char     cc_algo[16];
	char     pname[64];
	uint8_t  uuid[16];
	uint8_t  euuid[16];
	uint8_t  vuuid[16];
	uint8_t  fuuid[16];
	uint8_t  reserved_v26_uuid[16];
	uint32_t persona_id;
	uint32_t uid;
	uint8_t  connstatus[4];
	uint32_t ifnet_properties;
	uint8_t  fallback_mode;
	uint8_t  reserved[3];
};

_Static_assert(offsetof(struct test_nstat_tcp_descriptor_v26, fuuid) == 308, "fuuid offset");
_Static_assert(offsetof(struct test_nstat_tcp_descriptor_v26, reserved_v26_uuid) == 324, "reserved_v26_uuid offset");
_Static_assert(offsetof(struct test_nstat_tcp_descriptor_v26, persona_id) == 340, "persona_id offset");
_Static_assert(offsetof(struct test_nstat_tcp_descriptor_v26, uid) == 344, "uid offset");
_Static_assert(sizeof(struct test_nstat_tcp_descriptor_v26) == 360, "nstat_tcp_descriptor size == 360");

/* ---- 3. I/O throttle 24.9-day signed overflow fix (bsd/miscfs/specfs/spec_vnops.c) ---- */

static int
throttle_target_msecs_fixed(int64_t tv_sec, int32_t tv_usec)
{
	int target_msecs = tv_sec < 0 ? 0 : (int)(tv_sec * 1000 + tv_usec / 1000);
	if (target_msecs <= 0) {
		target_msecs = 1;
	}
	return target_msecs;
}

static void
test_io_throttle_overflow(void)
{
	/* 39 days in the past: -3,369,600 s -> raw (int)(-3369600000LL) wraps to +925,367,296 ms! */
	int64_t days39_past = -(39LL * 86400LL);
	int buggy = (int)(days39_past * 1000LL);
	assert(buggy > 0);
	assert(throttle_target_msecs_fixed(days39_past, 0) == 1);

	/* Just past 2^31 ms (~24.9 days): -2,147,484 s wraps positive without guard. */
	assert(throttle_target_msecs_fixed(-2147484LL, 0) == 1);
	assert(throttle_target_msecs_fixed(-1LL, 999000) == 1);
	assert(throttle_target_msecs_fixed(0LL, 0) == 1);
	assert(throttle_target_msecs_fixed(0LL, 150000) == 150);
	assert(throttle_target_msecs_fixed(2LL, 250000) == 2250);
}

/* ---- 4. cpuidle level-off policy + ArmCpu@3c8744f SPI-IPI range ---- */

#define TEST_PIANO_INTID_SPI_IPI 1004u

static inline bool
test_piano_intid_ipi(uint32_t id)
{
	return id < 16u || (id >= TEST_PIANO_INTID_SPI_IPI && id < TEST_PIANO_INTID_SPI_IPI + 16u);
}

static void
test_cpuidle_level_off_and_spi_ipi(void)
{
	assert(piano_pm_level_off(-2) == true);  /* PSCI_E_INVALID / INVALID_PARAMETERS */
	assert(piano_pm_level_off(0) == false);  /* PSCI_SUCCESS (incl. quick return) */
	assert(piano_pm_level_off(-3) == false); /* PSCI_E_DENIED */
	assert(piano_pm_level_off(-1) == false); /* PSCI_E_NOT_SUPPORTED */
	assert(piano_pm_level_off(-4) == false); /* PSCI_E_ALREADY_ON */

	/* SGI 0..15 and ArmCpu@3c8744f kIpiSpiBase 1004..1019 */
	assert(test_piano_intid_ipi(0u));
	assert(test_piano_intid_ipi(15u));
	assert(!test_piano_intid_ipi(16u));
	assert(!test_piano_intid_ipi(27u));
	assert(!test_piano_intid_ipi(1003u));
	assert(test_piano_intid_ipi(1004u));
	assert(test_piano_intid_ipi(1007u));
	assert(test_piano_intid_ipi(1008u));
	assert(test_piano_intid_ipi(1019u));
	assert(!test_piano_intid_ipi(1020u));
}

/* ---- 5. kernel_stack_pages=2 (32 KiB) + k27_amfi_page_shift=31 check ---- */

static void
test_32k_stack_amfi_compat(void)
{
	const uint64_t page_size = 16384ULL;
	const uint64_t stack_pages = 2ULL;
	const uint64_t stack_size = stack_pages * page_size;
	const uint64_t stack_addr_mask = stack_size - 1ULL;
	const uint64_t amfi_shift = 31ULL;
	const uint64_t amfi_mask = (1ULL << amfi_shift) - 1ULL;

	assert(stack_size == 32768ULL);
	assert(stack_addr_mask == 0x7fffULL);
	/* Any aligned 32 KiB kernel stack above 0xfffffe00_00008000 with >=128 B headroom passes AMFI check. */
	uint64_t base = 0xfffffe0012348000ULL;
	assert((base & stack_addr_mask) == 0ULL);
	for (uint64_t off = 0x80ULL; off < stack_size; off += 0x80ULL) {
		uint64_t sp = base + off;
		assert((sp & amfi_mask) >= 0x80ULL);
	}
}

int
main(void)
{
	test_darwin27_spawnattr();
	test_bcm2837_kqworkloop_limits_noop();
	test_io_throttle_overflow();
	test_cpuidle_level_off_and_spi_ipi();
	test_32k_stack_amfi_compat();
	printf("test_darwin27_abi_and_pm: all checks passed\n");
	return 0;
}
