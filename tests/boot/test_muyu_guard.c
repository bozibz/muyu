/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host unit tests for boot/stage0/muyu_guard.{h,c}.
 *
 * Includes a self-contained FIPS 180-4 SHA-256 implementation strictly for
 * testing the AVB verifier callback without external libraries.
 *
 * Offline host simulation only; NOT hardware validation.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../boot/stage0/muyu_guard.h"
#include "../../boot/guard/boot_guard.h"

static unsigned g_checks = 0u;

#define CHECK(expr) do {                                                \
	++g_checks;                                                     \
	if (!(expr)) {                                                  \
		fprintf(stderr, "FAIL %s:%d: %s\n",                     \
		        __FILE__, __LINE__, #expr);                     \
		exit(1);                                                \
	}                                                               \
} while (0)

/* ---- Minimal standalone FIPS 180-4 SHA-256 (test helper only) ---- */

struct sha256_ctx {
	uint32_t state[8];
	uint64_t bitlen;
	uint8_t  buf[64];
	size_t   buflen;
};

static const uint32_t k_sha256[64] = {
	0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
	0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
	0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
	0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
	0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
	0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
	0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
	0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
	0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
	0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
	0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
	0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
	0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
	0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
	0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
	0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t rotr32(uint32_t x, unsigned n)
{
	return (x >> n) | (x << (32u - n));
}

static void sha256_transform(struct sha256_ctx *c, const uint8_t block[64])
{
	uint32_t w[64];
	uint32_t a, b, cc, d, e, f, g, h;
	unsigned i;

	for (i = 0u; i < 16u; ++i) {
		w[i] = ((uint32_t)block[i * 4u + 0u] << 24) |
		       ((uint32_t)block[i * 4u + 1u] << 16) |
		       ((uint32_t)block[i * 4u + 2u] << 8) |
		       ((uint32_t)block[i * 4u + 3u]);
	}
	for (i = 16u; i < 64u; ++i) {
		uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
		uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
		w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
	}

	a = c->state[0];
	b = c->state[1];
	cc = c->state[2];
	d = c->state[3];
	e = c->state[4];
	f = c->state[5];
	g = c->state[6];
	h = c->state[7];

	for (i = 0u; i < 64u; ++i) {
		uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t t1 = h + S1 + ch + k_sha256[i] + w[i];
		uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
		uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
		uint32_t t2 = S0 + maj;

		h = g;
		g = f;
		f = e;
		e = d + t1;
		d = cc;
		cc = b;
		b = a;
		a = t1 + t2;
	}

	c->state[0] += a;
	c->state[1] += b;
	c->state[2] += cc;
	c->state[3] += d;
	c->state[4] += e;
	c->state[5] += f;
	c->state[6] += g;
	c->state[7] += h;
}

static void sha256_init(struct sha256_ctx *c)
{
	c->state[0] = 0x6a09e667u;
	c->state[1] = 0xbb67ae85u;
	c->state[2] = 0x3c6ef372u;
	c->state[3] = 0xa54ff53au;
	c->state[4] = 0x510e527fu;
	c->state[5] = 0x9b05688cu;
	c->state[6] = 0x1f83d9abu;
	c->state[7] = 0x5be0cd19u;
	c->bitlen = 0u;
	c->buflen = 0u;
}

static void sha256_update(struct sha256_ctx *c, const uint8_t *data, size_t len)
{
	size_t i;

	for (i = 0u; i < len; ++i) {
		c->buf[c->buflen++] = data[i];
		if (c->buflen == 64u) {
			sha256_transform(c, c->buf);
			c->bitlen += 512u;
			c->buflen = 0u;
		}
	}
}

static void sha256_final(struct sha256_ctx *c, uint8_t out[32])
{
	unsigned i;

	c->bitlen += (uint64_t)c->buflen * 8u;
	c->buf[c->buflen++] = 0x80u;
	if (c->buflen > 56u) {
		while (c->buflen < 64u) {
			c->buf[c->buflen++] = 0u;
		}
		sha256_transform(c, c->buf);
		c->buflen = 0u;
	}
	while (c->buflen < 56u) {
		c->buf[c->buflen++] = 0u;
	}
	for (i = 0u; i < 8u; ++i) {
		c->buf[56u + i] = (uint8_t)(c->bitlen >> (56u - i * 8u));
	}
	sha256_transform(c, c->buf);
	for (i = 0u; i < 8u; ++i) {
		out[i * 4u + 0u] = (uint8_t)(c->state[i] >> 24);
		out[i * 4u + 1u] = (uint8_t)(c->state[i] >> 16);
		out[i * 4u + 2u] = (uint8_t)(c->state[i] >> 8);
		out[i * 4u + 3u] = (uint8_t)(c->state[i]);
	}
}

static int test_avb_hash_cb(
	void *ctx,
	enum muyu_avb_hash_alg alg,
	const muyu_u8 *salt,
	muyu_size salt_len,
	const muyu_u8 *payload,
	muyu_size payload_len,
	muyu_u8 *digest_out,
	muyu_size digest_cap,
	muyu_size *digest_len_out)
{
	struct sha256_ctx sc;

	(void)ctx;
	if (alg != MUYU_AVB_HASH_SHA256 || digest_cap < 32u) {
		return -1;
	}
	sha256_init(&sc);
	if (salt && salt_len > 0u) {
		sha256_update(&sc, salt, salt_len);
	}
	if (payload && payload_len > 0u) {
		sha256_update(&sc, payload, payload_len);
	}
	sha256_final(&sc, digest_out);
	*digest_len_out = 32u;
	return 0;
}

/* ---- Mock cross-reset byte store with fault injection & write log ---- */

struct mock_write_rec {
	uint8_t rel;
	uint8_t val;
};

struct mock_store {
	uint8_t mem[8];
	uint8_t stage[2];
	int     fail_read_rel;      /* -1 = disabled */
	int     fail_write_rel;     /* -1 = disabled */
	int     corrupt_read_rel;   /* -1 = disabled */
	uint8_t corrupt_xor;
	struct mock_write_rec log[64];
	size_t  log_len;
	unsigned reads;
	unsigned writes;
};

static void mock_store_init(struct mock_store *s)
{
	memset(s, 0, sizeof(*s));
	s->fail_read_rel = -1;
	s->fail_write_rel = -1;
	s->corrupt_read_rel = -1;
	s->corrupt_xor = 0x01u;
}

static int mock_read8(void *ctx, muyu_u8 rel, muyu_u8 *val_out)
{
	struct mock_store *s = (struct mock_store *)ctx;

	if (rel >= sizeof(s->mem)) {
		return -1;
	}
	if (s->fail_read_rel == (int)rel) {
		return -1;
	}
	++s->reads;
	*val_out = s->mem[rel];
	if (s->corrupt_read_rel == (int)rel) {
		*val_out = (muyu_u8)(*val_out ^ s->corrupt_xor);
	}
	return 0;
}

static int mock_write8(void *ctx, muyu_u8 rel, muyu_u8 val)
{
	struct mock_store *s = (struct mock_store *)ctx;

	if (rel >= sizeof(s->mem)) {
		return -1;
	}
	if (s->fail_write_rel == (int)rel) {
		return -1;
	}
	++s->writes;
	if (s->log_len < 64u) {
		s->log[s->log_len].rel = rel;
		s->log[s->log_len].val = val;
		++s->log_len;
	}
	s->mem[rel] = val;
	return 0;
}

static int mock_stage_read8(void *ctx, muyu_u8 rel, muyu_u8 *val_out)
{
	struct mock_store *s = (struct mock_store *)ctx;

	if (rel >= 2u) {
		return -1;
	}
	*val_out = s->stage[rel];
	return 0;
}

static int mock_stage_write8(void *ctx, muyu_u8 rel, muyu_u8 val)
{
	struct mock_store *s = (struct mock_store *)ctx;

	if (rel >= 2u) {
		return -1;
	}
	s->stage[rel] = val;
	return 0;
}

static struct muyu_guard_io mock_io(struct mock_store *s)
{
	struct muyu_guard_io io = { mock_read8, mock_write8, s };
	return io;
}

static struct muyu_guard_io mock_stage_io(struct mock_store *s)
{
	struct muyu_guard_io io = { mock_stage_read8, mock_stage_write8, s };
	return io;
}

/* ---- Big-endian helpers for AVB fixture construction ---- */

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static void put_be64(uint8_t *p, uint64_t v)
{
	put_be32(p, (uint32_t)(v >> 32));
	put_be32(p + 4u, (uint32_t)v);
}

static size_t align8(size_t n)
{
	return (n + 7u) & ~((size_t)7u);
}

/* Build a valid sealed AVB image into caller-supplied buffer. */
struct avb_fixture {
	uint8_t buf[2048];
	size_t  total_size;
	size_t  orig_size;
	size_t  vb_off;
	size_t  vb_size;
	size_t  desc_start;
	size_t  digest_off;
};

static void build_avb_fixture(
	struct avb_fixture *fx,
	const char *part_name,
	const char *hash_alg_str,
	uint32_t digest_len_override,
	int include_prop,
	int duplicate_hash,
	int omit_hash,
	const char *prop_key,
	const char *prop_val)
{
	static const uint8_t salt[8] = { 0x10, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
	uint8_t digest[32];
	size_t dlen_out = 0u;
	size_t pos = 0u;
	size_t desc_bytes = 0u;
	uint8_t *vb;
	uint8_t *footer;
	size_t i;

	memset(fx, 0, sizeof(*fx));
	fx->orig_size = 128u;
	for (i = 0u; i < fx->orig_size; ++i) {
		fx->buf[i] = (uint8_t)(0xA5u ^ i);
	}
	CHECK(test_avb_hash_cb(NULL, MUYU_AVB_HASH_SHA256,
	                       salt, sizeof(salt),
	                       fx->buf, fx->orig_size,
	                       digest, sizeof(digest), &dlen_out) == 0);
	CHECK(dlen_out == 32u);

	fx->vb_off = 256u;
	vb = fx->buf + fx->vb_off;
	fx->desc_start = 256u; /* auth_size = 0, desc_off = 0 */
	pos = fx->desc_start;

	if (include_prop) {
		const char *k = prop_key ? prop_key : "com.android.build.boot.os_version";
		const char *v = prop_val ? prop_val : "15";
		size_t klen = strlen(k);
		size_t vlen = strlen(v);
		size_t body_len = align8(16u + klen + 1u + vlen + 1u);

		put_be64(vb + pos, 0u);
		put_be64(vb + pos + 8u, body_len);
		pos += 16u;
		put_be64(vb + pos, klen);
		put_be64(vb + pos + 8u, vlen);
		memcpy(vb + pos + 16u, k, klen);
		vb[pos + 16u + klen] = 0u;
		memcpy(vb + pos + 16u + klen + 1u, v, vlen);
		vb[pos + 16u + klen + 1u + vlen] = 0u;
		pos += body_len;
	}

	if (!omit_hash) {
		int copies = duplicate_hash ? 2 : 1;
		int c;

		for (c = 0; c < copies; ++c) {
			size_t nlen = strlen(part_name);
			uint32_t dlen = digest_len_override ? digest_len_override : 32u;
			size_t body_len = align8(116u + nlen + sizeof(salt) + dlen);
			uint8_t *body;

			put_be64(vb + pos, 2u);
			put_be64(vb + pos + 8u, body_len);
			pos += 16u;
			body = vb + pos;
			put_be64(body + 0u, fx->orig_size);
			strncpy((char *)(body + 8u), hash_alg_str, 31u);
			put_be32(body + 40u, (uint32_t)nlen);
			put_be32(body + 44u, (uint32_t)sizeof(salt));
			put_be32(body + 48u, dlen);
			memcpy(body + 116u, part_name, nlen);
			memcpy(body + 116u + nlen, salt, sizeof(salt));
			if (c == 0) {
				fx->digest_off = fx->vb_off + pos + 116u + nlen + sizeof(salt);
			}
			memcpy(body + 116u + nlen + sizeof(salt),
			       digest, dlen <= sizeof(digest) ? dlen : sizeof(digest));
			pos += body_len;
		}
	}

	desc_bytes = pos - fx->desc_start;
	fx->vb_size = pos;
	fx->total_size = fx->vb_off + fx->vb_size + 64u;
	CHECK(fx->total_size <= sizeof(fx->buf));

	/* AVB0 header */
	memcpy(vb, "AVB0", 4u);
	put_be32(vb + 4u, 1u);               /* required major */
	put_be32(vb + 8u, 0u);               /* required minor */
	put_be64(vb + 12u, 0u);              /* auth_size */
	put_be64(vb + 20u, desc_bytes);      /* aux_size */
	put_be32(vb + 28u, 0u);              /* algorithm = NONE (hash-only fixture) */
	put_be64(vb + 96u, 0u);              /* desc_off */
	put_be64(vb + 104u, desc_bytes);     /* desc_size */
	put_be64(vb + 112u, 7u);             /* rollback_index */
	put_be32(vb + 120u, 0u);             /* flags */
	put_be32(vb + 124u, 2u);             /* rollback_index_location */

	/* AVBf footer */
	footer = fx->buf + fx->total_size - 64u;
	memcpy(footer, "AVBf", 4u);
	put_be32(footer + 4u, 1u);
	put_be32(footer + 8u, 0u);
	put_be64(footer + 12u, fx->orig_size);
	put_be64(footer + 20u, fx->vb_off);
	put_be64(footer + 28u, fx->vb_size);
}

/* ---- Test suites ---- */

static void test_primitives_and_layout(void)
{
	static const uint8_t crc_vec[] = "123456789";
	uint8_t a[64];
	uint8_t b[64];
	size_t i;

	CHECK(sizeof(struct muyu_guard_snapshot) == 32u);
	CHECK(offsetof(struct muyu_guard_snapshot, magic) == 0u);
	CHECK(offsetof(struct muyu_guard_snapshot, version) == 8u);
	CHECK(offsetof(struct muyu_guard_snapshot, flags) == 12u);
	CHECK(offsetof(struct muyu_guard_snapshot, launcher) == 16u);
	CHECK(offsetof(struct muyu_guard_snapshot, boot_bin) == 17u);
	CHECK(offsetof(struct muyu_guard_snapshot, macos) == 18u);
	CHECK(offsetof(struct muyu_guard_snapshot, linux_os) == 19u);
	CHECK(offsetof(struct muyu_guard_snapshot, active_slot) == 20u);
	CHECK(offsetof(struct muyu_guard_snapshot, reserved) == 21u);
	CHECK(offsetof(struct muyu_guard_snapshot, crc32) == 28u);

	CHECK(muyu_crc32(crc_vec, 9u) == 0xCBF43926u);
	CHECK(muyu_crc32(NULL, 0u) == 0u);
	CHECK(muyu_crc32(NULL, 4u) == 0u);

	CHECK(muyu_sat_inc_u8(0u) == 1u);
	CHECK(muyu_sat_inc_u8(14u) == 15u);
	CHECK(muyu_sat_inc_u8(15u) == 15u);
	CHECK(muyu_sat_inc_u8(255u) == 15u);

	for (i = 0u; i < sizeof(a); ++i) {
		a[i] = (uint8_t)(i * 3u + 5u);
		b[i] = a[i];
	}
	CHECK(muyu_ct_memeq(a, b, 32u) == 1);
	CHECK(muyu_ct_memeq(a, b, 64u) == 1);
	CHECK(muyu_ct_memeq(a, b, 0u) == 1);
	CHECK(muyu_ct_memeq(NULL, b, 32u) == 0);
	CHECK(muyu_ct_memeq(a, NULL, 32u) == 0);

	/* Single-bit flips at first, middle, and last bytes. */
	b[0] ^= 0x01u;
	CHECK(muyu_ct_memeq(a, b, 32u) == 0);
	b[0] ^= 0x01u;
	b[16] ^= 0x80u;
	CHECK(muyu_ct_memeq(a, b, 32u) == 0);
	b[16] ^= 0x80u;
	b[31] ^= 0x01u;
	CHECK(muyu_ct_memeq(a, b, 32u) == 0);
	b[31] ^= 0x01u;
	b[63] ^= 0x40u;
	CHECK(muyu_ct_memeq(a, b, 64u) == 0);
}

static void test_sha256_vectors(void)
{
	static const uint8_t exp_empty[32] = {
		0xe3,0xb0,0xc4,0x42,0x98,0xfc,0x1c,0x14,0x9a,0xfb,0xf4,0xc8,0x99,0x6f,0xb9,0x24,
		0x27,0xae,0x41,0xe4,0x64,0x9b,0x93,0x4c,0xa4,0x95,0x99,0x1b,0x78,0x52,0xb8,0x55
	};
	static const uint8_t exp_abc[32] = {
		0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
		0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
	};
	static const char msg56[] = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
	static const uint8_t exp_56[32] = {
		0x24,0x8d,0x6a,0x61,0xd2,0x06,0x38,0xb8,0xe5,0xc0,0x26,0x93,0x0c,0x3e,0x60,0x39,
		0xa3,0x3c,0xe4,0x59,0x64,0xff,0x21,0x67,0xf6,0xec,0xed,0xd4,0x19,0xdb,0x06,0xc1
	};
	uint8_t out[32];
	size_t olen = 0u;

	CHECK(test_avb_hash_cb(NULL, MUYU_AVB_HASH_SHA256, NULL, 0u,
	                       (const uint8_t *)"", 0u, out, sizeof(out), &olen) == 0);
	CHECK(olen == 32u && memcmp(out, exp_empty, 32u) == 0);

	CHECK(test_avb_hash_cb(NULL, MUYU_AVB_HASH_SHA256, NULL, 0u,
	                       (const uint8_t *)"abc", 3u, out, sizeof(out), &olen) == 0);
	CHECK(olen == 32u && memcmp(out, exp_abc, 32u) == 0);

	CHECK(test_avb_hash_cb(NULL, MUYU_AVB_HASH_SHA256, NULL, 0u,
	                       (const uint8_t *)msg56, strlen(msg56), out, sizeof(out), &olen) == 0);
	CHECK(olen == 32u && memcmp(out, exp_56, 32u) == 0);
}

static void test_normal_boot_and_healthy_clear(void)
{
	struct mock_store store;
	struct muyu_guard_io io = mock_io(&store);
	struct muyu_guard_io sio = mock_stage_io(&store);
	struct muyu_guard_snapshot snap;
	struct muyu_guard_input in = { MUYU_VBUS_UNKNOWN, 1 };
	struct muyu_guard_step_out out;
	uint8_t req_val = 0u;
	int present = 0;

	mock_store_init(&store);
	muyu_guard_snapshot_init(&snap, 1);
	CHECK(muyu_guard_snapshot_valid(&snap) == 1);

	/* Stage 0 -> UEFI launch -> Pre-exit primary. */
	muyu_guard_step(&snap, MUYU_EV_STAGE0_ENTER, &in, &io, &out);
	CHECK(out.err == MUYU_OK && out.action == MUYU_ACT_BOOT_PRIMARY);
	CHECK(snap.active_slot == MUYU_SLOT_PRIMARY);

	muyu_guard_step(&snap, MUYU_EV_UEFI_LAUNCH_PRIMARY, &in, &io, &out);
	CHECK(out.err == MUYU_OK && out.action == MUYU_ACT_BOOT_PRIMARY);
	CHECK(snap.launcher == 1u);
	/* Non-zero write must write complement byte FIRST (+3 before +2). */
	CHECK(store.log_len == 2u);
	CHECK(store.log[0].rel == MUYU_GUARD_REL_LAUNCHER + 1u && store.log[0].val == (uint8_t)~1u);
	CHECK(store.log[1].rel == MUYU_GUARD_REL_LAUNCHER && store.log[1].val == 1u);

	muyu_guard_step(&snap, MUYU_EV_DARWIN_PRE_EXIT_OK, &in, &io, &out);
	CHECK(out.err == MUYU_OK && out.action == MUYU_ACT_BOOT_PRIMARY);
	CHECK(snap.launcher == 0u && snap.boot_bin == 1u && snap.macos == 1u);
	CHECK(store.mem[MUYU_GUARD_REL_MACOS] == 0x11u);
	CHECK(store.mem[MUYU_GUARD_REL_MACOS + 1u] == (uint8_t)~0x11u);

	/* Simulate concurrent one-shot Android request and foreign stage marker. */
	CHECK(muyu_guard_pair_write(&io, MUYU_GUARD_REL_REQUEST, MUYU_REQ_ANDROID, 0) == MUYU_OK);
	store.stage[0] = 0x5Au;
	store.stage[1] = 0xA5u;
	store.log_len = 0u;

	/* Seed linux_os pair too so boot-healthy must clear all three counter pairs. */
	CHECK(muyu_guard_pair_write(&io, MUYU_GUARD_REL_LINUX, 1u, 1) == MUYU_OK);
	snap.linux_os = 1u;
	muyu_guard_snapshot_seal(&snap);
	store.log_len = 0u;

	muyu_guard_step(&snap, MUYU_EV_BOOT_HEALTHY, &in, &io, &out);
	CHECK(out.err == MUYU_OK && out.action == MUYU_ACT_NONE);
	CHECK(snap.launcher == 0u && snap.boot_bin == 0u && snap.macos == 0u && snap.linux_os == 0u);
	CHECK((snap.flags & MUYU_GF_HEALTHY_SEEN) != 0u);
	CHECK((snap.flags & MUYU_GF_CLEAR_ERR) == 0u);
	CHECK(muyu_guard_snapshot_valid(&snap) == 1);

	/* Clear must write value byte (0x00) FIRST for each of the 3 counter pairs. */
	CHECK(store.log_len == 6u);
	CHECK(store.log[0].rel == MUYU_GUARD_REL_LAUNCHER && store.log[0].val == 0u);
	CHECK(store.log[1].rel == MUYU_GUARD_REL_LAUNCHER + 1u && store.log[1].val == 0u);
	CHECK(store.log[2].rel == MUYU_GUARD_REL_MACOS && store.log[2].val == 0u);
	CHECK(store.log[3].rel == MUYU_GUARD_REL_MACOS + 1u && store.log[3].val == 0u);
	CHECK(store.log[4].rel == MUYU_GUARD_REL_LINUX && store.log[4].val == 0u);
	CHECK(store.log[5].rel == MUYU_GUARD_REL_LINUX + 1u && store.log[5].val == 0u);

	/* Concurrent one-shot request and foreign stage marker must remain untouched. */
	CHECK(muyu_guard_pair_read(&io, MUYU_GUARD_REL_REQUEST, &req_val, &present) == MUYU_OK);
	CHECK(present == 1 && req_val == MUYU_REQ_ANDROID);
	CHECK(store.stage[0] == 0x5Au && store.stage[1] == 0xA5u);

	/* Stage writer must refuse overwriting foreign stage bytes. */
	CHECK(muyu_guard_stage_write(&sio, MUYU_STAGE_STAGE0) == MUYU_ERR_FOREIGN_STAGE);
	CHECK(store.stage[0] == 0x5Au && store.stage[1] == 0xA5u);

	/* Own stage rotation works cleanly when cleared. */
	store.stage[0] = MUYU_STAGE_NONE;
	store.stage[1] = MUYU_STAGE_NONE;
	CHECK(muyu_guard_stage_write(&sio, MUYU_STAGE_UEFI) == MUYU_OK);
	CHECK(store.stage[0] == MUYU_STAGE_UEFI && store.stage[1] == MUYU_STAGE_NONE);
	CHECK(muyu_guard_stage_write(&sio, MUYU_STAGE_STAGE0) == MUYU_OK);
	CHECK(store.stage[0] == MUYU_STAGE_STAGE0 && store.stage[1] == MUYU_STAGE_UEFI);
}

static void test_boot_healthy_readback_and_unpaired(void)
{
	struct mock_store store;
	struct muyu_guard_io io = mock_io(&store);
	struct muyu_guard_io write_only = { NULL, mock_write8, &store };
	struct muyu_guard_snapshot snap;
	struct muyu_guard_input in = { MUYU_VBUS_UNKNOWN, 1 };
	struct muyu_guard_step_out out;
	uint8_t val = 99u;
	int present = 99;

	/* Missing io / read8 must fail closed (never fake healthy). */
	mock_store_init(&store);
	muyu_guard_snapshot_init(&snap, 1);
	snap.boot_bin = 1u;
	snap.macos = 1u;
	muyu_guard_snapshot_seal(&snap);

	muyu_guard_step(&snap, MUYU_EV_BOOT_HEALTHY, &in, NULL, &out);
	CHECK(out.err == MUYU_ERR_ARG && out.action == MUYU_ACT_PAUSE_MENU);
	CHECK(snap.boot_bin == 1u && snap.macos == 1u);
	CHECK((snap.flags & MUYU_GF_CLEAR_ERR) != 0u);
	CHECK((snap.flags & MUYU_GF_HEALTHY_SEEN) == 0u);

	muyu_guard_snapshot_init(&snap, 1);
	snap.boot_bin = 1u;
	snap.macos = 1u;
	muyu_guard_snapshot_seal(&snap);
	muyu_guard_step(&snap, MUYU_EV_BOOT_HEALTHY, &in, &write_only, &out);
	CHECK(out.err == MUYU_ERR_ARG && out.action == MUYU_ACT_PAUSE_MENU);
	CHECK(snap.boot_bin == 1u && (snap.flags & MUYU_GF_HEALTHY_SEEN) == 0u);

	/* Read-back mismatch on macOS counter pair must reject clear and raise CLEAR_ERR. */
	mock_store_init(&store);
	store.corrupt_read_rel = MUYU_GUARD_REL_MACOS + 1u;
	muyu_guard_snapshot_init(&snap, 1);
	snap.launcher = 1u;
	snap.boot_bin = 2u;
	snap.macos = 2u;
	snap.linux_os = 1u;
	snap.active_slot = MUYU_SLOT_PREV;
	muyu_guard_snapshot_seal(&snap);

	muyu_guard_step(&snap, MUYU_EV_BOOT_HEALTHY, &in, &io, &out);
	CHECK(out.err == MUYU_ERR_READBACK && out.action == MUYU_ACT_PAUSE_MENU);
	CHECK(snap.boot_bin == 2u && snap.macos == 2u && snap.linux_os == 1u);
	CHECK(snap.active_slot == MUYU_SLOT_PREV);
	CHECK((snap.flags & MUYU_GF_CLEAR_ERR) != 0u);
	CHECK((snap.flags & MUYU_GF_HEALTHY_SEEN) == 0u);

	/* Write failure injection on linux counter pair. */
	mock_store_init(&store);
	store.fail_write_rel = MUYU_GUARD_REL_LINUX;
	muyu_guard_snapshot_init(&snap, 1);
	snap.boot_bin = 1u;
	snap.macos = 1u;
	muyu_guard_snapshot_seal(&snap);
	muyu_guard_step(&snap, MUYU_EV_BOOT_HEALTHY, &in, &io, &out);
	CHECK(out.err == MUYU_ERR_IO && out.action == MUYU_ACT_PAUSE_MENU);
	CHECK(snap.boot_bin == 1u && (snap.flags & MUYU_GF_CLEAR_ERR) != 0u);

	/* Torn clear (0x00, 0xFE) and torn write (0x02, 0x00) rejected as unpaired. */
	mock_store_init(&store);
	store.mem[MUYU_GUARD_REL_MACOS] = 0x00u;
	store.mem[MUYU_GUARD_REL_MACOS + 1u] = 0xFEu;
	CHECK(muyu_guard_pair_read(&io, MUYU_GUARD_REL_MACOS, &val, &present) == MUYU_ERR_UNPAIRED);
	CHECK(val == 0u && present == 0);

	store.mem[MUYU_GUARD_REL_MACOS] = 0x02u;
	store.mem[MUYU_GUARD_REL_MACOS + 1u] = 0x00u;
	CHECK(muyu_guard_pair_read(&io, MUYU_GUARD_REL_MACOS, &val, &present) == MUYU_ERR_UNPAIRED);
}

static void test_fallback_thresholds_and_latched_healthy(void)
{
	struct mock_store store;
	struct muyu_guard_io io = mock_io(&store);
	struct muyu_guard_snapshot snap;
	struct muyu_guard_input in = { MUYU_VBUS_UNKNOWN, 1 };
	struct muyu_guard_step_out out;
	int i;

	/* Without BOOT.PREV.BIN: pause after 2 unconfirmed attempts. */
	mock_store_init(&store);
	muyu_guard_snapshot_init(&snap, 0);
	muyu_guard_step(&snap, MUYU_EV_STAGE0_ENTER, &in, &io, &out);
	CHECK(out.action == MUYU_ACT_BOOT_PRIMARY);
	muyu_guard_step(&snap, MUYU_EV_DARWIN_PRE_EXIT_OK, &in, &io, &out);
	CHECK(snap.boot_bin == 1u && snap.macos == 1u);

	muyu_guard_step(&snap, MUYU_EV_STAGE0_ENTER, &in, &io, &out);
	CHECK(out.action == MUYU_ACT_BOOT_PRIMARY);
	muyu_guard_step(&snap, MUYU_EV_DARWIN_PRE_EXIT_OK, &in, &io, &out);
	CHECK(snap.boot_bin == 2u && snap.macos == 2u);

	muyu_guard_step(&snap, MUYU_EV_STAGE0_ENTER, &in, &io, &out);
	CHECK(out.action == MUYU_ACT_PAUSE_MENU);

	/* Without BOOT.PREV.BIN: macos >= 2 pauses even when boot_bin == 0. */
	muyu_guard_snapshot_init(&snap, 0);
	snap.boot_bin = 0u;
	snap.macos = 2u;
	muyu_guard_snapshot_seal(&snap);
	muyu_guard_step(&snap, MUYU_EV_STAGE0_ENTER, &in, &io, &out);
	CHECK(out.action == MUYU_ACT_PAUSE_MENU);

	/* With BOOT.PREV.BIN: 2 primary -> 2 prev -> pause at total 4. */
	mock_store_init(&store);
	muyu_guard_snapshot_init(&snap, 1);
	for (i = 0; i < 2; ++i) {
		muyu_guard_step(&snap, MUYU_EV_STAGE0_ENTER, &in, &io, &out);
		CHECK(out.action == MUYU_ACT_BOOT_PRIMARY);
		CHECK(snap.active_slot == MUYU_SLOT_PRIMARY);
		muyu_guard_step(&snap, MUYU_EV_DARWIN_PRE_EXIT_OK, &in, &io, &out);
		CHECK(out.err == MUYU_OK);
	}
	CHECK(snap.boot_bin == 2u && snap.macos == 2u);

	for (i = 0; i < 2; ++i) {
		muyu_guard_step(&snap, MUYU_EV_STAGE0_ENTER, &in, &io, &out);
		CHECK(out.action == MUYU_ACT_BOOT_PREV);
		CHECK(snap.active_slot == MUYU_SLOT_PREV);
		muyu_guard_step(&snap, MUYU_EV_DARWIN_PRE_EXIT_OK, &in, &io, &out);
		CHECK(out.err == MUYU_OK && out.action == MUYU_ACT_BOOT_PREV);
	}
	CHECK(snap.boot_bin == 2u && snap.macos == 4u);

	muyu_guard_step(&snap, MUYU_EV_STAGE0_ENTER, &in, &io, &out);
	CHECK(out.action == MUYU_ACT_PAUSE_MENU);

	/* Primary load failure with BOOT.PREV.BIN latches boot_bin >= 2 and switches to PREV. */
	mock_store_init(&store);
	muyu_guard_snapshot_init(&snap, 1);
	muyu_guard_step(&snap, MUYU_EV_DARWIN_PRIMARY_FAIL, &in, &io, &out);
	CHECK(out.err == MUYU_OK && out.action == MUYU_ACT_BOOT_PREV);
	CHECK(snap.boot_bin == 2u && snap.macos == 1u && snap.active_slot == MUYU_SLOT_PREV);

	/* Latch is monotonic (never lowered from 5 back to 2). */
	snap.boot_bin = 5u;
	muyu_guard_snapshot_seal(&snap);
	muyu_guard_step(&snap, MUYU_EV_DARWIN_PRIMARY_FAIL, &in, &io, &out);
	CHECK(snap.boot_bin == 5u && snap.macos == 2u && out.action == MUYU_ACT_BOOT_PREV);

	/* PREV load failure pauses at menu and increments macos. */
	muyu_guard_step(&snap, MUYU_EV_DARWIN_PREV_FAIL, &in, &io, &out);
	CHECK(out.err == MUYU_OK && out.action == MUYU_ACT_PAUSE_MENU);
	CHECK(snap.boot_bin == 5u && snap.macos == 3u && snap.active_slot == MUYU_SLOT_PREV);

	/* Healthy clear from latched fallback state clears all 4 counters per §1.3 item 3. */
	CHECK(muyu_guard_pair_write(&io, MUYU_GUARD_REL_REQUEST, MUYU_REQ_LINUX, 0) == MUYU_OK);
	muyu_guard_step(&snap, MUYU_EV_BOOT_HEALTHY, &in, &io, &out);
	CHECK(out.err == MUYU_OK && out.action == MUYU_ACT_NONE);
	CHECK(snap.boot_bin == 0u && snap.macos == 0u && snap.launcher == 0u && snap.linux_os == 0u);
	CHECK(snap.active_slot == MUYU_SLOT_PRIMARY);
	CHECK((snap.flags & MUYU_GF_HEALTHY_SEEN) != 0u);
	CHECK(store.mem[MUYU_GUARD_REL_REQUEST] == MUYU_REQ_LINUX);

	/* Primary failure without BOOT.PREV.BIN latches and pauses. */
	muyu_guard_snapshot_init(&snap, 0);
	muyu_guard_step(&snap, MUYU_EV_DARWIN_PRIMARY_FAIL, &in, &io, &out);
	CHECK(out.action == MUYU_ACT_PAUSE_MENU && snap.boot_bin == 2u && snap.macos == 1u);

	/* Counter saturation at 15. */
	snap.macos = 15u;
	muyu_guard_snapshot_seal(&snap);
	muyu_guard_step(&snap, MUYU_EV_DARWIN_PREV_FAIL, &in, &io, &out);
	CHECK(snap.macos == 15u && muyu_guard_snapshot_valid(&snap) == 1);
}

static void test_launcher_android_and_io_error(void)
{
	struct mock_store store;
	struct muyu_guard_io io = mock_io(&store);
	struct muyu_guard_snapshot snap;
	struct muyu_launcher_plan plan;
	struct muyu_guard_step_out out;
	struct muyu_guard_input in;
	uint8_t req = 0u;
	int present = 0;

	/* Launcher plan matrix matching BootHandoff.h. */
	muyu_guard_launcher_plan(0u, MUYU_VBUS_ABSENT, &plan);
	CHECK(plan.try_primary == 1 && plan.try_prev == 1 && plan.on_timeout == MUYU_ACT_COLD_RESET);
	muyu_guard_launcher_plan(1u, MUYU_VBUS_UNKNOWN, &plan);
	CHECK(plan.try_primary == 1 && plan.on_timeout == MUYU_ACT_TERMINAL && plan.terminal == MUYU_TERM_FASTBOOT);
	muyu_guard_launcher_plan(1u, MUYU_VBUS_PRESENT, &plan);
	CHECK(plan.on_timeout == MUYU_ACT_TERMINAL && plan.terminal == MUYU_TERM_FASTBOOT);
	muyu_guard_launcher_plan(1u, MUYU_VBUS_ABSENT, &plan);
	CHECK(plan.on_timeout == MUYU_ACT_TERMINAL && plan.terminal == MUYU_TERM_SHUTDOWN);
	muyu_guard_launcher_plan(2u, MUYU_VBUS_PRESENT, &plan);
	CHECK(plan.try_primary == 0 && plan.try_prev == 1 && plan.on_timeout == MUYU_ACT_TERMINAL);
	muyu_guard_launcher_plan(4u, MUYU_VBUS_ABSENT, &plan);
	CHECK(plan.try_primary == 0 && plan.try_prev == 0 && plan.on_timeout == MUYU_ACT_TERMINAL);

	/* 1st launcher timeout -> cold reset; 2nd -> terminal shutdown if unplugged. */
	mock_store_init(&store);
	muyu_guard_snapshot_init(&snap, 1);
	muyu_guard_launcher_timeout(&snap, MUYU_VBUS_ABSENT, &io, &out);
	CHECK(out.err == MUYU_OK && out.action == MUYU_ACT_COLD_RESET && snap.launcher == 1u);
	muyu_guard_launcher_timeout(&snap, MUYU_VBUS_ABSENT, &io, &out);
	CHECK(out.err == MUYU_OK && out.action == MUYU_ACT_TERMINAL &&
	      out.terminal == MUYU_TERM_SHUTDOWN && snap.launcher == 2u);

	/* Launching with prior launcher == 2 stops at terminal (Fastboot on unknown VBUS). */
	in.vbus = MUYU_VBUS_UNKNOWN;
	in.have_android = 1;
	muyu_guard_step(&snap, MUYU_EV_UEFI_LAUNCH_PRIMARY, &in, &io, &out);
	CHECK(out.action == MUYU_ACT_TERMINAL && out.terminal == MUYU_TERM_FASTBOOT);

	/* One-shot Android request clears launcher and preserves macos/boot_bin/linux_os. */
	mock_store_init(&store);
	muyu_guard_snapshot_init(&snap, 1);
	snap.launcher = 1u;
	snap.boot_bin = 1u;
	snap.macos = 1u;
	snap.linux_os = 1u;
	muyu_guard_snapshot_seal(&snap);
	muyu_guard_step(&snap, MUYU_EV_USER_REQUEST_ANDROID, &in, &io, &out);
	CHECK(out.err == MUYU_OK && out.action == MUYU_ACT_HANDOFF_ANDROID);
	CHECK(out.request_target == MUYU_REQ_ANDROID);
	CHECK(snap.launcher == 0u && snap.boot_bin == 1u && snap.macos == 1u && snap.linux_os == 1u);
	CHECK(muyu_guard_pair_read(&io, MUYU_GUARD_REL_REQUEST, &req, &present) == MUYU_OK);
	CHECK(present == 1 && req == MUYU_REQ_ANDROID);

	/* Refuse Android handoff when no Android kernel is present. */
	in.have_android = 0;
	muyu_guard_step(&snap, MUYU_EV_USER_REQUEST_ANDROID, &in, &io, &out);
	CHECK(out.err == MUYU_ERR_RANGE && out.action == MUYU_ACT_PAUSE_MENU);

	/* Explicit SDAM IO error latches CLEAR_ERR and pauses at menu. */
	muyu_guard_step(&snap, MUYU_EV_SDAM_IO_ERROR, &in, &io, &out);
	CHECK(out.err == MUYU_ERR_IO && out.action == MUYU_ACT_PAUSE_MENU);
	CHECK((snap.flags & MUYU_GF_CLEAR_ERR) != 0u);
}

static void assert_corrupt_rejected(const struct muyu_guard_snapshot *bad)
{
	struct muyu_guard_snapshot copy = *bad;
	struct muyu_guard_input in = { MUYU_VBUS_UNKNOWN, 1 };
	struct muyu_guard_step_out out;

	CHECK(muyu_guard_snapshot_valid(&copy) == 0);
	muyu_guard_step(&copy, MUYU_EV_STAGE0_ENTER, &in, NULL, &out);
	CHECK(out.snapshot_bad == 1 && out.err == MUYU_ERR_CORRUPT &&
	      out.action == MUYU_ACT_PAUSE_MENU);
	/* Fail-closed: corrupt input snapshot must not be silently mutated. */
	CHECK(memcmp(&copy, bad, sizeof(copy)) == 0);
}

static void test_corrupt_snapshots(void)
{
	struct muyu_guard_snapshot good;
	struct muyu_guard_snapshot bad;
	struct muyu_guard_input in = { MUYU_VBUS_UNKNOWN, 1 };
	struct muyu_guard_step_out out;
	size_t i;

	muyu_guard_snapshot_init(&good, 1);
	CHECK(muyu_guard_snapshot_valid(&good) == 1);

	/* Bad magic. */
	bad = good;
	bad.magic ^= 1ULL;
	muyu_guard_snapshot_seal(&bad);
	/* Re-seal resets magic; instead recompute raw CRC over corrupted magic. */
	bad.magic ^= 1ULL;
	bad.crc32 = muyu_crc32((const muyu_u8 *)&bad, MUYU_GUARD_SNAPSHOT_BODY);
	assert_corrupt_rejected(&bad);

	/* Bad version. */
	bad = good;
	bad.version = 2u;
	bad.crc32 = muyu_crc32((const muyu_u8 *)&bad, MUYU_GUARD_SNAPSHOT_BODY);
	assert_corrupt_rejected(&bad);

	/* Non-zero reserved byte (each of 7 bytes). */
	for (i = 0u; i < 7u; ++i) {
		bad = good;
		bad.reserved[i] = 1u;
		bad.crc32 = muyu_crc32((const muyu_u8 *)&bad, MUYU_GUARD_SNAPSHOT_BODY);
		assert_corrupt_rejected(&bad);
	}

	/* Unknown flag bit. */
	bad = good;
	bad.flags |= (1u << 4);
	bad.crc32 = muyu_crc32((const muyu_u8 *)&bad, MUYU_GUARD_SNAPSHOT_BODY);
	assert_corrupt_rejected(&bad);

	/* Counter > 15. */
	bad = good;
	bad.launcher = 16u;
	bad.crc32 = muyu_crc32((const muyu_u8 *)&bad, MUYU_GUARD_SNAPSHOT_BODY);
	assert_corrupt_rejected(&bad);

	bad = good;
	bad.boot_bin = 16u;
	bad.crc32 = muyu_crc32((const muyu_u8 *)&bad, MUYU_GUARD_SNAPSHOT_BODY);
	assert_corrupt_rejected(&bad);

	bad = good;
	bad.macos = 16u;
	bad.crc32 = muyu_crc32((const muyu_u8 *)&bad, MUYU_GUARD_SNAPSHOT_BODY);
	assert_corrupt_rejected(&bad);

	bad = good;
	bad.linux_os = 16u;
	bad.crc32 = muyu_crc32((const muyu_u8 *)&bad, MUYU_GUARD_SNAPSHOT_BODY);
	assert_corrupt_rejected(&bad);

	/* Invalid active_slot. */
	bad = good;
	bad.active_slot = 2u;
	bad.crc32 = muyu_crc32((const muyu_u8 *)&bad, MUYU_GUARD_SNAPSHOT_BODY);
	assert_corrupt_rejected(&bad);

	/* CRC-32 mismatch and body bit-flip without re-sealing. */
	bad = good;
	bad.crc32 ^= 0x01u;
	assert_corrupt_rejected(&bad);

	bad = good;
	bad.macos ^= 0x01u;
	assert_corrupt_rejected(&bad);

	/* Safe reset yields a valid fail-closed menu snapshot. */
	muyu_guard_snapshot_reset_safe(&bad, 1);
	CHECK(muyu_guard_snapshot_valid(&bad) == 1);
	CHECK((bad.flags & (MUYU_GF_CLEAR_ERR | MUYU_GF_FORCE_MENU)) ==
	      (MUYU_GF_CLEAR_ERR | MUYU_GF_FORCE_MENU));
	muyu_guard_step(&bad, MUYU_EV_STAGE0_ENTER, &in, NULL, &out);
	CHECK(out.action == MUYU_ACT_PAUSE_MENU);
}

static void test_avb_verifier(void)
{
	struct avb_fixture fx;
	struct muyu_avb_hash_cb cb = { test_avb_hash_cb, NULL };
	struct muyu_avb_info info;
	uint8_t *footer;
	uint8_t *vb;
	uint8_t *desc_hdr;

	/* Valid sealed boot image with property + salted SHA-256 hash descriptor. */
	build_avb_fixture(&fx, "boot", "sha256", 0u, 1, 0, 0, NULL, NULL);
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_OK);
	CHECK(info.footer_version_major == 1u);
	CHECK(info.original_size == fx.orig_size);
	CHECK(info.partition_size == fx.total_size);
	CHECK(info.vbmeta_offset == fx.vb_off);
	CHECK(info.vbmeta_size == fx.vb_size);
	CHECK(info.rollback_index == 7u);
	CHECK(info.rollback_index_location == 2u);
	CHECK(info.hash_alg == MUYU_AVB_HASH_SHA256);
	CHECK(info.prop_count == 1u);

	/* NULL hash callback rejected. */
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, NULL, &info) == MUYU_AVB_ERR_ARG);

	/* Truncated image (< 64 bytes). */
	CHECK(muyu_avb_verify_image(fx.buf, 0u, &cb, &info) == MUYU_AVB_ERR_TRUNCATED);
	CHECK(muyu_avb_verify_image(fx.buf, 63u, &cb, &info) == MUYU_AVB_ERR_TRUNCATED);

	/* Bad AVBf magic. */
	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	fx.buf[fx.total_size - 64u] = 'X';
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_FOOTER_MAGIC);

	/* Footer bounds & uint64 overflow. */
	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	footer = fx.buf + fx.total_size - 64u;
	put_be64(footer + 12u, 0u); /* orig_size == 0 */
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_FOOTER_BOUNDS);

	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	footer = fx.buf + fx.total_size - 64u;
	put_be64(footer + 12u, fx.vb_off + 1u); /* orig_size > vb_off */
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_FOOTER_BOUNDS);

	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	footer = fx.buf + fx.total_size - 64u;
	put_be64(footer + 28u, 255u); /* vb_size < 256 */
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_FOOTER_BOUNDS);

	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	footer = fx.buf + fx.total_size - 64u;
	put_be64(footer + 20u, UINT64_C(0xFFFFFFFFFFFFFF80));
	put_be64(footer + 28u, UINT64_C(0x100)); /* overflow attempt */
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_FOOTER_BOUNDS);

	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	footer = fx.buf + fx.total_size - 64u;
	put_be64(footer + 28u, fx.vb_size + 1u); /* extends into footer */
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_FOOTER_BOUNDS);

	/* Missing AVB0 magic. */
	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	fx.buf[fx.vb_off + 3u] = '1';
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_VBMETA_MAGIC);

	/* vbmeta auth/aux/desc integer overflow. */
	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	vb = fx.buf + fx.vb_off;
	put_be64(vb + 12u, UINT64_MAX);
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_VBMETA_BOUNDS);

	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	vb = fx.buf + fx.vb_off;
	put_be64(vb + 96u, UINT64_C(0xFFFFFFFFFFFFFFF8));
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_DESC_BOUNDS);

	/* Misaligned desc_off, desc_size, and descriptor num_bytes. */
	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	vb = fx.buf + fx.vb_off;
	put_be64(vb + 96u, 4u);
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_DESC_ALIGN);

	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	vb = fx.buf + fx.vb_off;
	put_be64(vb + 104u, 4u);
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_DESC_ALIGN);

	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	desc_hdr = fx.buf + fx.vb_off + fx.desc_start;
	put_be64(desc_hdr + 8u, 121u);
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_DESC_ALIGN);

	/* Invalid property key (contains ':') and klen overflow. */
	build_avb_fixture(&fx, "boot", "sha256", 0u, 1, 0, 0, "bad:key", "v");
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_PROP_INVALID);

	build_avb_fixture(&fx, "boot", "sha256", 0u, 1, 0, 0, "ok", "v");
	put_be64(fx.buf + fx.vb_off + fx.desc_start + 16u, UINT64_MAX);
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_PROP_INVALID);

	/* Missing / duplicate hash descriptors. */
	build_avb_fixture(&fx, "boot", "sha256", 0u, 1, 0, 1, NULL, NULL);
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_NO_HASH_DESC);

	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 1, 0, NULL, NULL);
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_DUP_HASH_DESC);

	/* Unsupported hash algorithm. */
	build_avb_fixture(&fx, "boot", "sha1", 0u, 0, 0, 0, NULL, NULL);
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_HASH_ALG);

	/* Wrong digest length. */
	build_avb_fixture(&fx, "boot", "sha256", 31u, 0, 0, 0, NULL, NULL);
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_DIGEST_LEN);

	/* img_len mismatch and nlen/slen/dlen overflow. */
	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	put_be64(fx.buf + fx.vb_off + fx.desc_start + 16u, fx.orig_size - 1u);
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_HASH_DESC);

	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	put_be32(fx.buf + fx.vb_off + fx.desc_start + 16u + 40u, UINT32_MAX);
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_HASH_DESC);

	/* Wrong partition name (must strictly be "boot"). */
	build_avb_fixture(&fx, "init_boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_PARTITION);

	build_avb_fixture(&fx, "boot_a", "sha256", 0u, 0, 0, 0, NULL, NULL);
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_PARTITION);

	/* 1-bit flip in payload. */
	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	fx.buf[17] ^= 0x01u;
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_DIGEST_MISMATCH);

	/* 1-bit flip in expected digest. */
	build_avb_fixture(&fx, "boot", "sha256", 0u, 0, 0, 0, NULL, NULL);
	fx.buf[fx.digest_off + 31u] ^= 0x80u;
	CHECK(muyu_avb_verify_image(fx.buf, fx.total_size, &cb, &info) == MUYU_AVB_ERR_DIGEST_MISMATCH);
}

struct sim_nvram {
	boot_guard_u8 slot[BOOT_GUARD_SLOTS][BOOT_GUARD_SLOT_BYTES];
	int           fail_write;
	int           drop_clear_write;
};

static int sim_nvram_read(void *ctx, unsigned slot, boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
	struct sim_nvram *n = (struct sim_nvram *)ctx;

	if (slot >= BOOT_GUARD_SLOTS) {
		return -1;
	}
	memcpy(record, n->slot[slot], BOOT_GUARD_RECORD_BYTES);
	return 0;
}

static int sim_nvram_write(void *ctx, unsigned slot, const boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
	struct sim_nvram *n = (struct sim_nvram *)ctx;

	if (slot >= BOOT_GUARD_SLOTS || n->fail_write) {
		return -1;
	}
	if (n->drop_clear_write) {
		/* Simulate write that returns OK without actually clearing the slot. */
		return 0;
	}
	memset(n->slot[slot], 0, BOOT_GUARD_SLOT_BYTES);
	memcpy(n->slot[slot], record, BOOT_GUARD_RECORD_BYTES);
	return 0;
}

static void test_nvram_bridge_and_fastboot_request(void)
{
	struct sim_nvram nv;
	struct boot_guard_io nio = { sim_nvram_read, sim_nvram_write, &nv };
	struct boot_guard g;
	struct mock_store store;
	struct muyu_guard_io sio = { mock_read8, mock_write8, &store };
	struct muyu_guard_snapshot snap;
	struct muyu_guard_input in = { MUYU_VBUS_UNKNOWN, 1 };
	struct muyu_guard_step_out out;
	muyu_u8 req = 0u;
	int present = 0;

	memset(&nv, 0, sizeof(nv));
	mock_store_init(&store);
	muyu_guard_snapshot_init(&snap, 1);

	/* Seed one-shot fastboot request through MUYU_EV_USER_REQUEST_FASTBOOT. */
	muyu_guard_step(&snap, MUYU_EV_USER_REQUEST_FASTBOOT, &in, &sio, &out);
	CHECK(out.err == MUYU_OK);
	CHECK(out.action == MUYU_ACT_TERMINAL);
	CHECK(out.terminal == MUYU_TERM_FASTBOOT);
	CHECK(out.request_target == MUYU_REQ_FASTBOOT);
	CHECK(muyu_guard_pair_read(&sio, MUYU_GUARD_REL_REQUEST, &req, &present) == MUYU_OK);
	CHECK(present == 1 && req == MUYU_REQ_FASTBOOT);

	/* Persist 2 BOOT.BIN failures into macos_nvram and reload -> selects BOOT.PREV.BIN. */
	snap.launcher = 1u;
	snap.boot_bin = 2u;
	snap.macos = 2u;
	snap.linux_os = 1u;
	muyu_guard_snapshot_seal(&snap);
	CHECK(muyu_guard_nvram_save(&snap, &nio) == MUYU_OK);

	muyu_guard_snapshot_init(&snap, 1);
	CHECK(muyu_guard_nvram_load(&snap, &nio) == MUYU_OK);
	CHECK(snap.launcher == 1u && snap.boot_bin == 2u && snap.macos == 2u && snap.linux_os == 1u);
	CHECK(snap.active_slot == MUYU_SLOT_PREV);

	/* Write failure during boot-healthy latches MUYU_GF_CLEAR_ERR. */
	nv.fail_write = 1;
	CHECK(muyu_guard_nvram_boot_healthy(&snap, &nio) == MUYU_ERR_IO);
	CHECK((snap.flags & MUYU_GF_CLEAR_ERR) != 0u);
	CHECK((snap.flags & MUYU_GF_HEALTHY_SEEN) == 0u);
	nv.fail_write = 0;

	/* Silent dropped clear fails read-back verification. */
	nv.drop_clear_write = 1;
	CHECK(muyu_guard_nvram_boot_healthy(&snap, &nio) == MUYU_ERR_READBACK);
	CHECK((snap.flags & MUYU_GF_CLEAR_ERR) != 0u);
	nv.drop_clear_write = 0;

	/* Successful boot-healthy zeroes macos_nvram counters and leaves SDAM2 request untouched. */
	CHECK(muyu_guard_nvram_boot_healthy(&snap, &nio) == MUYU_OK);
	CHECK(snap.launcher == 0u && snap.boot_bin == 0u && snap.macos == 0u && snap.linux_os == 0u);
	CHECK(snap.active_slot == MUYU_SLOT_PRIMARY);
	CHECK((snap.flags & MUYU_GF_CLEAR_ERR) == 0u);
	CHECK((snap.flags & MUYU_GF_HEALTHY_SEEN) != 0u);
	boot_guard_read(&nio, &g);
	CHECK(g.launcher == 0u && g.boot_bin == 0u && g.macos == 0u && g.linux_os == 0u);
	CHECK(muyu_guard_pair_read(&sio, MUYU_GUARD_REL_REQUEST, &req, &present) == MUYU_OK);
	CHECK(present == 1 && req == MUYU_REQ_FASTBOOT);
}

int main(void)
{
	test_primitives_and_layout();
	test_sha256_vectors();
	test_normal_boot_and_healthy_clear();
	test_boot_healthy_readback_and_unpaired();
	test_fallback_thresholds_and_latched_healthy();
	test_launcher_android_and_io_error();
	test_corrupt_snapshots();
	test_avb_verifier();
	test_nvram_bridge_and_fastboot_request();

	printf("PASS: test_muyu_guard (%u checks)\n", g_checks);
	return 0;
}
