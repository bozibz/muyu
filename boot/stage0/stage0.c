/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Stage 0 pre-OS boot selector for boot_a (with or without an Android v4 kernel).
 *
 * Entry register preservation and PC-relative parameter block follow:
 *   Origin: slwyts <slwyts@foxmail.com>, Project-SunUEFI
 *   e195e1c7f11a2beb89648abf5c74b72d9071a66d, uefi/handoff/bootselect/Entry.S,
 *   and lenzhang/UniXNU-xiaomipad8pro 626df2c13c9c7af5fab29d2bdb9c8386e18b1e47,
 *   firmware/selector/selector.c.
 *
 * Hardware register specification (Linux 658c139dd9f3f51acd019545febb65f7a7956be2):
 *   - drivers/spmi/spmi-pmic-arb.c: PMIC arbiter v7 EE 0 observer channels,
 *     PMIC_ARB_MAX_PERIPHS_V7 (1024) and PMIC_ARB_TIMEOUT_US (1000 us).
 *   - arch/arm64/boot/dts/qcom/sm8750-erhai.dts: PON KPDPWR/RESIN (active high)
 *     and PM8550 GPIO6 volume-down (active low, debounce-interval = 15 ms).
 *
 * Built as a single translation unit in .text with -mcmodel=tiny, strict alignment,
 * general registers only and zero relocations. All board addresses, PPIDs and
 * bootargs tokens live in stage0_meta, filled by tools/boot/boot-hook.py from
 * boards/<board>/board.toml.
 */
#include "handoff.h"
#include "stage0_fdt.h"

typedef char stage0_meta_off16[(__builtin_offsetof(struct stage0_meta, stage0_offset) == 16u) ? 1 : -1];
typedef char stage0_meta_off24[(__builtin_offsetof(struct stage0_meta, orig_code1) == 24u) ? 1 : -1];
typedef char stage0_meta_off32[(__builtin_offsetof(struct stage0_meta, uefi_offset) == 32u) ? 1 : -1];

/* ---- Entry and PC-relative metadata/stack in .text ---- */
__asm__(
	".section .text,\"ax\",%progbits\n"
	"_start:\n"
	"	mov	x19, x0\n"		/* FDT physical address */
	"	mov	x20, x1\n"
	"	mov	x21, x2\n"
	"	mov	x22, x3\n"
	"	mov	x23, sp\n"
	"	mrs	x24, daif\n"
	"	msr	daifset, #15\n"
	"	adr	x25, _start\n"
	"	adr	x26, stage0_meta\n"
	"	ldr	x9, [x26, #16]\n"	/* stage0_offset */
	"	sub	x25, x25, x9\n"		/* arm64 Image base */
	"	adr	x9, stage0_stack_end\n"
	"	mov	sp, x9\n"
	"	mov	x0, x19\n"
	"	mov	x1, x26\n"
	"	bl	stage0_main\n"		/* 0 = Android kernel, 1 = BootShim/UEFI */
	"	cbz	w0, .Landroid\n"
	".Luefi:\n"
	"	ldr	x9, [x26, #32]\n"	/* uefi_offset */
	"	add	x9, x25, x9\n"
	"	b	.Ljump\n"
	".Landroid:\n"
	"	ldr	w8, [x26, #24]\n"	/* orig_code1: b primary_entry */
	"	cbz	w8, .Luefi\n"
	"	sbfx	x8, x8, #0, #26\n"
	"	add	x9, x25, #4\n"
	"	add	x9, x9, x8, lsl #2\n"
	".Ljump:\n"
	"	mov	sp, x23\n"
	"	mov	x0, x19\n"
	"	mov	x1, x20\n"
	"	mov	x2, x21\n"
	"	mov	x3, x22\n"
	"	msr	daif, x24\n"
	"	isb\n"
	"	br	x9\n"
	"	.balign 16\n"
	"stage0_meta:\n"
	"	.ascii	\"STAGE0-META-V1\\0\\0\"\n"
	"	.zero	256\n"			/* 16 + 256 = 272 bytes (STAGE0_META_BYTES) */
	"	.balign 16\n"
	"stage0_stack:\n"
	"	.zero	8192\n"
	"stage0_stack_end:\n"
	".previous\n");

/* ---- MMIO & architected counter ---- */

static inline stage0_u32 rd32(stage0_u64 addr)
{
	return *(volatile stage0_u32 *)addr;
}

static inline void wr32(stage0_u64 addr, stage0_u32 val)
{
	*(volatile stage0_u32 *)addr = val;
}

static inline void cache_clean_inval(stage0_u64 base, stage0_u64 bytes)
{
	stage0_u64 ctr, line, addr, end;

	if (!base || !bytes)
		return;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	line = 4ULL << ((ctr >> 16) & 0xFu);
	addr = base & ~(line - 1ULL);
	end = base + bytes;
	for (; addr < end; addr += line)
		__asm__ volatile("dc civac, %0" :: "r"(addr) : "memory");
	stage0_mb();
}

static stage0_u64 read_ticks(void)
{
	stage0_u64 t;

	__asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t));
	return t;
}

/* Linux drivers/spmi/spmi-pmic-arb.c & sm8750-erhai.dts microsecond wait via cntvct_el0. */
static void wait_us(stage0_u32 us)
{
	stage0_u64 freq, span, start;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	if (!freq)
		return;
	span = (freq / 1000000ULL) * (stage0_u64)us + 1ULL;
	start = read_ticks();
	while ((read_ticks() - start) < span)
		;
}

/* ---- Qualcomm SPMI PMIC Arbiter v7 observer channel, EE 0 (spmi-pmic-arb.c) ---- */

#define PMIC_ARB_VERSION          0x0000UL
#define PMIC_ARB_FEATURES         0x0004UL
#define PMIC_ARB_MAX_PERIPHS_V7   1024u
#define PMIC_ARB_TIMEOUT_US       1000u  /* Linux spmi-pmic-arb.c:102 PMIC_ARB_TIMEOUT_US */
#define PMIC_ARB_CMD              0x00UL
#define PMIC_ARB_STATUS           0x08UL
#define PMIC_ARB_WDATA0           0x10UL
#define PMIC_ARB_RDATA0           0x18UL
#define PMIC_ARB_STATUS_DONE      0x01u
#define PMIC_ARB_STATUS_ERRORS    0x0Eu
#define SPMI_CMD_EXT_WRITEL       0u
#define SPMI_CMD_EXT_READL        1u
#define SPMI_CHNL_STRIDE          0x1000UL
#define PMIC_INT_RT_STS           0x10u

static int spmi_ready(const struct stage0_meta *m)
{
	stage0_u32 ver, count;

	if (!m->spmi_core || !m->spmi_cnfg || !m->spmi_obsv)
		return 0;
	ver = rd32(m->spmi_core + PMIC_ARB_VERSION);
	count = rd32(m->spmi_core + PMIC_ARB_FEATURES) & 0x7FFu;
	return (ver >> 28) == 7u && count > 0u && count <= PMIC_ARB_MAX_PERIPHS_V7;
}

/* Linux spmi-pmic-arb.c:1298,1779,1804: v7 APID map at core+0x2000, EE 0 preferred via cnfg+4*apid. */
static int spmi_find(const struct stage0_meta *m, stage0_u16 ppid)
{
	int apid = -1;
	stage0_u32 best_owner = 0xFFu;
	stage0_u32 count, i;

	if (!ppid)
		return -1;
	count = rd32(m->spmi_core + PMIC_ARB_FEATURES) & 0x7FFu;
	for (i = 0u; i < count; ++i) {
		stage0_u32 entry = rd32(m->spmi_core + 0x2000UL + 4UL * i);
		stage0_u32 owner;

		if (!entry || ((entry >> 8) & 0xFFFu) != ppid)
			continue;
		owner = rd32(m->spmi_cnfg + 4UL * i) & 0x7u;
		if (apid < 0 || (owner == 0u && best_owner != 0u)) {
			apid = (int)i;
			best_owner = owner;
		}
	}
	return apid;
}

static int spmi_find_ee0(const struct stage0_meta *m, stage0_u16 ppid)
{
	stage0_u32 count, i;

	if (!ppid)
		return -1;
	count = rd32(m->spmi_core + PMIC_ARB_FEATURES) & 0x7FFu;
	for (i = 0u; i < count; ++i) {
		stage0_u32 entry = rd32(m->spmi_core + 0x2000UL + 4UL * i);

		if (!entry || ((entry >> 8) & 0xFFFu) != ppid)
			continue;
		if ((rd32(m->spmi_cnfg + 4UL * i) & 0x7u) == 0u)
			return (int)i;
	}
	return -1;
}

/* Linux spmi-pmic-arb.c:383 pmic_arb_wait_for_done (PMIC_ARB_TIMEOUT_US = 1000 us). */
static int spmi_wait_done(stage0_u64 ch_base)
{
	stage0_u32 left = PMIC_ARB_TIMEOUT_US;

	for (;;) {
		stage0_u32 st = rd32(ch_base + PMIC_ARB_STATUS);

		if (st & PMIC_ARB_STATUS_DONE)
			return (st & PMIC_ARB_STATUS_ERRORS) ? -1 : 0;
		if (!left--)
			return -2;
		wait_us(1u);
	}
}

/* Observer channel read (Linux spmi-pmic-arb.c:1516: obsv + 0x20 * apid on EE 0). */
static int spmi_read8(const struct stage0_meta *m, int apid, stage0_u8 reg, stage0_u8 *val)
{
	stage0_u64 ch;
	int rc;

	if (apid < 0)
		return -1;
	ch = m->spmi_obsv + 0x20UL * (stage0_u32)apid;
	wr32(ch + PMIC_ARB_CMD, (SPMI_CMD_EXT_READL << 27) | ((stage0_u32)reg << 4));
	stage0_mb();
	rc = spmi_wait_done(ch);
	if (!rc)
		*val = (stage0_u8)rd32(ch + PMIC_ARB_RDATA0);
	return rc;
}

/* EE 0 write channel (Linux spmi-pmic-arb.c: chnl + 0x1000 * apid) with read-back check. */
static int spmi_write8(const struct stage0_meta *m, int apid, stage0_u8 reg, stage0_u8 val)
{
	stage0_u64 ch;
	stage0_u8 rb = (stage0_u8)~val;
	int rc;

	if (apid < 0 || !m->spmi_chnl)
		return -1;
	ch = m->spmi_chnl + SPMI_CHNL_STRIDE * (stage0_u32)apid;
	wr32(ch + PMIC_ARB_WDATA0, (stage0_u32)val);
	wr32(ch + PMIC_ARB_CMD, (SPMI_CMD_EXT_WRITEL << 27) | ((stage0_u32)reg << 4));
	stage0_mb();
	rc = spmi_wait_done(ch);
	if (rc)
		return rc;
	rc = spmi_read8(m, apid, reg, &rb);
	if (rc)
		return rc;
	return rb == val ? 0 : -1;
}

struct s0_sdam_ctx {
	const struct stage0_meta *m;
	int apid;
};

static int s0_sdam_read8(void *ctx, stage0_u8 reg, stage0_u8 *val)
{
	const struct s0_sdam_ctx *c = (const struct s0_sdam_ctx *)ctx;

	return spmi_read8(c->m, c->apid, reg, val);
}

static int s0_sdam_write8(void *ctx, stage0_u8 reg, stage0_u8 val)
{
	const struct s0_sdam_ctx *c = (const struct s0_sdam_ctx *)ctx;

	return spmi_write8(c->m, c->apid, reg, val);
}

/* ---- Buttons (sm8750-erhai.dts: PON active-high, PM8550 GPIO6 active-low, 15 ms debounce) ---- */

static unsigned sample_keys(const struct stage0_meta *m, int pon_apid, int gpio_apid)
{
	stage0_u8 pon = 0u, gpio = 0xFFu;
	unsigned keys = 0u;

	if (pon_apid >= 0 && !spmi_read8(m, pon_apid, PMIC_INT_RT_STS, &pon)) {
		if (m->pon_power_bit && (pon & m->pon_power_bit))
			keys |= STAGE0_KEY_POWER;
		if (m->pon_vol_up_bit && (pon & m->pon_vol_up_bit))
			keys |= STAGE0_KEY_VOL_UP;
		if (m->pon_vol_down_bit && (pon & m->pon_vol_down_bit))
			keys |= STAGE0_KEY_VOL_DOWN;
	}
	if (gpio_apid >= 0 && !spmi_read8(m, gpio_apid, PMIC_INT_RT_STS, &gpio)) {
		if (m->gpio_vol_up_bit && !(gpio & m->gpio_vol_up_bit))
			keys |= STAGE0_KEY_VOL_UP;
		if (m->gpio_vol_down_bit && !(gpio & m->gpio_vol_down_bit))
			keys |= STAGE0_KEY_VOL_DOWN;
	}
	return keys;
}

/*
 * Normal boot adds zero wait when no volume key is held on the initial read.
 * When a volume key reads asserted, confirm across the 15 ms debounce interval
 * from Linux arch/arm64/boot/dts/qcom/sm8750-erhai.dts (debounce-interval = <15>,
 * three follow-up samples 5000 us apart).
 */
static unsigned read_keys(const struct stage0_meta *m, int pon_apid, int gpio_apid)
{
	unsigned keys = sample_keys(m, pon_apid, gpio_apid);
	unsigned i;

	if (!(keys & STAGE0_KEY_VOL_MASK))
		return keys;
	for (i = 0u; i < 3u; ++i) {
		wait_us(5000u);
		keys &= sample_keys(m, pon_apid, gpio_apid);
		if (!(keys & STAGE0_KEY_VOL_MASK))
			break;
	}
	return keys;
}

/* ---- Environment guard & Stage 0 entry logic ---- */

static int check_el1_mmu_off(void)
{
	stage0_u64 el, sctlr;

	__asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
	if (el != 4ULL)
		return 0;
	__asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
	return (sctlr & 1ULL) == 0ULL;
}

static __attribute__((used, noinline)) int stage0_main(const void *fdt, const struct stage0_meta *m)
{
	struct stage0_in in;
	struct stage0_out out;
	struct s0_sdam_ctx sdam_ctx;
	struct stage0_sdam_io sdam_io;
	int sdam = -1;
	int clear_ok = 0;
	stage0_u32 hf_flags;

	in.can_run = check_el1_mmu_off();
	in.have_android = (m->have_android != 0u && m->orig_code1 != 0u);
	in.have_uefi = (m->uefi_offset != 0ULL && m->uefi_size != 0ULL);
	in.boot_mode = STAGE0_MODE_NORMAL;
	in.request_target = STAGE0_ID_NONE;
	in.keys = 0u;

	sdam_ctx.m = m;
	sdam_ctx.apid = -1;
	sdam_io.read8 = s0_sdam_read8;
	sdam_io.write8 = s0_sdam_write8;
	sdam_io.ctx = &sdam_ctx;
	sdam_io.base = m->sdam_offset;

	if (in.can_run) {
		in.boot_mode = stage0_fdt_bootmode(
			(const stage0_u8 *)fdt, STAGE0_FDT_MAX,
			m->charger_args, STAGE0_BOOTARG_CAP,
			m->recovery_args, STAGE0_BOOTARG_CAP);
	}
	if (in.can_run && !(in.boot_mode != STAGE0_MODE_NORMAL && in.have_android)) {
		if (spmi_ready(m)) {
			int pon = spmi_find(m, m->pon_ppid);
			int gpio = spmi_find(m, m->gpio_ppid);

			sdam = spmi_find_ee0(m, m->sdam_ppid);
			sdam_ctx.apid = sdam;
			if (sdam >= 0 && m->sdam_stage_offset)
				(void)stage0_sdam_stage_write(&sdam_io, m->sdam_stage_offset, STAGE0_BOOT_STAGE_STAGE0);
			if (sdam >= 0 && m->sdam_offset)
				(void)stage0_sdam_request_read(&sdam_io, &in.request_target);
			in.keys = read_keys(m, pon, gpio);
		}
	}

	stage0_decide(&in, &out);
	if (out.clear_request && sdam >= 0 && m->sdam_offset)
		clear_ok = stage0_sdam_request_clear(&sdam_io);
	hf_flags = stage0_finalize_decision(&in, &out, clear_ok);

#define STAGE0_ACTIVE_FB_BYTES (3200ULL * 2136ULL * 4ULL)

	if (out.dest == STAGE0_DEST_UEFI) {
		stage0_u64 flush_bytes = m->splash_size;

		if (flush_bytes > STAGE0_ACTIVE_FB_BYTES)
			flush_bytes = STAGE0_ACTIVE_FB_BYTES;
		cache_clean_inval(m->splash_base, flush_bytes);
		if (m->mailbox_base) {
			cache_clean_inval(m->mailbox_base, STAGE0_MAILBOX_USED);
			stage0_emit_handoff((volatile void *)m->mailbox_base, &in, &out, hf_flags);
			cache_clean_inval(m->mailbox_base + STAGE0_HANDOFF_OFFSET, STAGE0_RECORD_BYTES);
		}
		return 1;
	}
	return 0;
}
