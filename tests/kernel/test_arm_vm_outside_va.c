/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for arm_vm_outside_va placement and bounds under 4 KiB and
 * 16 KiB translation granules (local/arm64-mixed16k-outside-va-round-twig.patch).
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion \
 *      -fsanitize=address,undefined tests/kernel/test_arm_vm_outside_va.c \
 *      -o /tmp/test_arm_vm_outside_va && /tmp/test_arm_vm_outside_va
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define GiB(n) ((uint64_t)(n) << 30)
#define MiB(n) ((uint64_t)(n) << 20)

/* Match XNU osfmk/mach/arm/vm_param.h and osfmk/arm64/proc_reg.h. */
#define VM_MIN_KERNEL_AND_KEXT_ADDRESS UINT64_C(0xffffffe000000000)
#define DEFAULT_GVIRTBASE              UINT64_C(0xfffffff000000000)

struct tt_geom {
	const char *name;
	uint64_t l1_size;
	uint64_t twig_size;
};

struct outside_va_result {
	uint64_t under;
	uint64_t floor_va;
	uint64_t va;
	uint64_t va_end;
	bool valid;
};

static uint64_t
round_up_pow2(uint64_t value, uint64_t align)
{
	const uint64_t offmask = align - 1u;
	return (value + offmask) & ~offmask;
}

static struct outside_va_result
compute_outside_va(uint64_t g_virt_base, uint64_t length, const struct tt_geom *g, bool use_twig)
{
	const uint64_t l1_offmask = g->l1_size - 1u;
	const uint64_t under = (g_virt_base & ~l1_offmask) - GiB(4);
	const uint64_t floor_va = VM_MIN_KERNEL_AND_KEXT_ADDRESS + GiB(4);
	const uint64_t rounded = use_twig ? round_up_pow2(length, g->twig_size)
	                                  : round_up_pow2(length, g->l1_size);
	const uint64_t va = under - rounded;
	const uint64_t va_end = va + length;
	const bool valid = !(va < floor_va || va >= under) && (va_end <= under);

	struct outside_va_result out = {
		.under = under,
		.floor_va = floor_va,
		.va = va,
		.va_end = va_end,
		.valid = valid,
	};
	return out;
}

static void
test_span_placement(uint64_t length, const struct tt_geom *g4k, const struct tt_geom *g16k)
{
	const struct outside_va_result l1_4k = compute_outside_va(DEFAULT_GVIRTBASE, length, g4k, false);
	const struct outside_va_result tw_4k = compute_outside_va(DEFAULT_GVIRTBASE, length, g4k, true);
	const struct outside_va_result l1_16k = compute_outside_va(DEFAULT_GVIRTBASE, length, g16k, false);
	const struct outside_va_result tw_16k = compute_outside_va(DEFAULT_GVIRTBASE, length, g16k, true);

	/* On 16K, ROUND_L1(length) rounds up to 64 GiB and underflows below floor_va. */
	assert(l1_16k.va == UINT64_C(0xffffffdf00000000));
	assert(l1_16k.va < l1_16k.floor_va);
	assert(!l1_16k.valid);

	/* On 4K, both ROUND_L1 and ROUND_TWIG succeed for GiB-aligned spans. */
	assert(l1_4k.valid);
	assert(tw_4k.valid);
	assert(tw_4k.va == l1_4k.va);

	/* On 16K, ROUND_TWIG succeeds with >= 50 GiB headroom and matches 4K placement. */
	assert(tw_16k.valid);
	assert(tw_16k.va == tw_4k.va);
	assert(tw_16k.va_end == tw_4k.va_end);
	assert((tw_16k.va & (g16k->twig_size - 1u)) == 0u);
	assert(tw_16k.va - tw_16k.floor_va >= GiB(50));
}

static void
test_twig_sub_gib_and_unaligned_lengths(const struct tt_geom *g4k, const struct tt_geom *g16k)
{
	/* Twig-aligned 32 MiB span: still overflows under 16K ROUND_L1, fits cleanly with ROUND_TWIG. */
	const struct outside_va_result l1_16k_32m = compute_outside_va(DEFAULT_GVIRTBASE, MiB(32), g16k, false);
	const struct outside_va_result tw_16k_32m = compute_outside_va(DEFAULT_GVIRTBASE, MiB(32), g16k, true);
	const struct outside_va_result tw_4k_32m = compute_outside_va(DEFAULT_GVIRTBASE, MiB(32), g4k, true);

	assert(!l1_16k_32m.valid);
	assert(tw_16k_32m.valid);
	assert(tw_4k_32m.valid);
	assert(tw_16k_32m.va == tw_4k_32m.va);
	assert(tw_16k_32m.va - tw_16k_32m.floor_va >= GiB(50));

	/* Unaligned span (2 GiB + 1 MiB) rounds up to 32 MiB on 16K and 2 MiB on 4K without crossing under. */
	const uint64_t odd_len = GiB(2) + MiB(1);
	const struct outside_va_result tw_16k_odd = compute_outside_va(DEFAULT_GVIRTBASE, odd_len, g16k, true);
	const struct outside_va_result tw_4k_odd = compute_outside_va(DEFAULT_GVIRTBASE, odd_len, g4k, true);

	assert(tw_16k_odd.valid);
	assert(tw_4k_odd.valid);
	assert(tw_16k_odd.under - tw_16k_odd.va == GiB(2) + MiB(32));
	assert(tw_4k_odd.under - tw_4k_odd.va == GiB(2) + MiB(2));
	assert((tw_16k_odd.va & (g16k->twig_size - 1u)) == 0u);
	assert((tw_4k_odd.va & (g4k->twig_size - 1u)) == 0u);
	assert(tw_16k_odd.va_end <= tw_16k_odd.under);
	assert(tw_4k_odd.va_end <= tw_4k_odd.under);
}

int
main(void)
{
	const struct tt_geom g4k = { .name = "4K", .l1_size = GiB(1), .twig_size = MiB(2) };
	const struct tt_geom g16k = { .name = "16K", .l1_size = GiB(64), .twig_size = MiB(32) };

	test_span_placement(GiB(2), &g4k, &g16k);
	test_span_placement(GiB(4), &g4k, &g16k);
	test_twig_sub_gib_and_unaligned_lengths(&g4k, &g16k);

	printf("test_arm_vm_outside_va: ok (4K L1=1GiB/twig=2MiB, 16K L1=64GiB/twig=32MiB)\n");
	return 0;
}
