/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Constant-time NIST P-256 (FIPS 186-4, IANA/RFC 5903 group 19) prime field, scalar,
 * Jacobian curve arithmetic, and Simplified SWU map-to-curve (RFC 9380 section 6.6.2,
 * IEEE 802.11-2020 section 12.4.4.2.3) for WPA3-SAE in piano-wifi-supplicant. */
#ifndef PIANO_SAE_P256_H
#define PIANO_SAE_P256_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef uint32_t p256_fe[8];   /* field element in Montgomery form (a * 2^256 mod p), little-endian limbs */
typedef uint32_t p256_sc[8];   /* 256-bit integer / scalar in plain representation, little-endian limbs */

struct p256_pt {
  p256_fe x, y, z;
};

/* NIST P-256 domain parameters (FIPS 186-4 section D.1.2.3, RFC 5903 section 8.1) and Montgomery/SSWU constants.
 * p = 2^256 - 2^224 + 2^192 + 2^96 - 1; -p^-1 mod 2^32 = 1. */
static const uint32_t kP256P[8] = {
  0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0xffffffffu
};
/* Group order r (FIPS 186-4 section D.1.2.3). */
static const uint32_t kP256R[8] = {
  0xfc632551u, 0xf3b9cac2u, 0xa7179e84u, 0xbce6faadu, 0xffffffffu, 0xffffffffu, 0x00000000u, 0xffffffffu
};
/* Montgomery 1 = 2^256 mod p, R^2 = 2^512 mod p, curve b * R mod p, SSWU Z = -10 * R mod p (RFC 9380 section 8.2). */
static const uint32_t kP256One[8] = {
  0x00000001u, 0x00000000u, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xfffffffeu, 0x00000000u
};
static const uint32_t kP256R2[8] = {
  0x00000003u, 0x00000000u, 0xffffffffu, 0xfffffffbu, 0xfffffffeu, 0xffffffffu, 0xfffffffdu, 0x00000004u
};
static const uint32_t kP256B[8] = {
  0x29c4bddfu, 0xd89cdf62u, 0x78843090u, 0xacf005cdu, 0xf7212ed6u, 0xe5a220abu, 0x04874834u, 0xdc30061du
};
static const uint32_t kP256Z[8] = {
  0xfffffff5u, 0xffffffffu, 0xffffffffu, 0x0000000au, 0x00000000u, 0x00000000u, 0x0000000bu, 0xfffffff5u
};
/* SSWU constants in Montgomery form (IEEE 802.11-2020 section 12.4.4.2.3): x1a = b/(Z*a) mod p, neg_b_over_a = -b/a mod p. */
static const uint32_t kP256SswuX1a[8] = {
  0xf0535ba9u, 0x5c8dc32du, 0x8c8cf08du, 0xc17f77a9u, 0x43f892a0u, 0x7696788eu, 0x99c03e24u, 0x98680033u
};
static const uint32_t kP256SswuNegBOverA[8] = {
  0x6341949fu, 0x9d899fcbu, 0x7d816585u, 0x8efaac9au, 0xa7b5ba47u, 0xa1e0b58eu, 0x01826d67u, 0xf4100209u
};

static inline void p256_wipe(void *p, size_t n)
{
  volatile uint8_t *v = (volatile uint8_t *)p;
  while (n--) *v++ = 0;
}

static inline uint32_t p256_ct_nz_mask(uint32_t v)
{
  return (uint32_t)(0u - ((v | (0u - v)) >> 31));
}

static inline uint32_t p256_ct_eq_mask(uint32_t a, uint32_t b)
{
  return ~p256_ct_nz_mask(a ^ b);
}

static inline uint32_t p256_is_zero(const uint32_t a[8])
{
  uint32_t acc = 0;
  for (int i = 0; i < 8; i++) acc |= a[i];
  return ~p256_ct_nz_mask(acc);
}

static inline void p256_cmov(uint32_t dst[8], const uint32_t src[8], uint32_t mask)
{
  for (int i = 0; i < 8; i++) dst[i] ^= (dst[i] ^ src[i]) & mask;
}

static inline void p256_copy(uint32_t dst[8], const uint32_t src[8])
{
  memcpy(dst, src, 8 * sizeof(uint32_t));
}

static inline uint32_t p256_add_raw(uint32_t out[8], const uint32_t a[8], const uint32_t b[8])
{
  uint64_t c = 0;
  for (int i = 0; i < 8; i++) {
    c += (uint64_t)a[i] + b[i];
    out[i] = (uint32_t)c;
    c >>= 32;
  }
  return (uint32_t)c;
}

static inline uint32_t p256_sub_raw(uint32_t out[8], const uint32_t a[8], const uint32_t b[8])
{
  uint64_t borrow = 0;
  for (int i = 0; i < 8; i++) {
    uint64_t diff = (uint64_t)a[i] - b[i] - borrow;
    out[i] = (uint32_t)diff;
    borrow = (diff >> 63) & 1u;
  }
  return (uint32_t)borrow;
}

static inline uint32_t p256_lt_mask(const uint32_t a[8], const uint32_t b[8])
{
  uint32_t tmp[8];
  uint32_t borrow = p256_sub_raw(tmp, a, b);
  p256_wipe(tmp, sizeof tmp);
  return 0u - borrow;
}

static inline void p256_from_be(uint32_t out[8], const uint8_t be[32])
{
  for (int i = 0; i < 8; i++) {
    const uint8_t *q = be + (7 - i) * 4;
    out[i] = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | q[3];
  }
}

static inline void p256_to_be(uint8_t be[32], const uint32_t a[8])
{
  for (int i = 0; i < 8; i++) {
    uint32_t w = a[7 - i];
    be[4 * i] = (uint8_t)(w >> 24);
    be[4 * i + 1] = (uint8_t)(w >> 16);
    be[4 * i + 2] = (uint8_t)(w >> 8);
    be[4 * i + 3] = (uint8_t)w;
  }
}

/* ------------------------------------------------------------------------------------ prime field arithmetic mod p */
static inline void p256_fe_add(p256_fe out, const p256_fe a, const p256_fe b)
{
  p256_fe sum, red;
  uint32_t carry = p256_add_raw(sum, a, b);
  uint32_t borrow = p256_sub_raw(red, sum, kP256P);
  uint32_t take_red = 0u - (carry | (borrow ^ 1u));
  p256_copy(out, sum);
  p256_cmov(out, red, take_red);
}

static inline void p256_fe_sub(p256_fe out, const p256_fe a, const p256_fe b)
{
  p256_fe diff, fix;
  uint32_t borrow = p256_sub_raw(diff, a, b);
  p256_add_raw(fix, diff, kP256P);
  p256_copy(out, diff);
  p256_cmov(out, fix, 0u - borrow);
}

static inline void p256_fe_neg(p256_fe out, const p256_fe a)
{
  p256_fe zero = {0};
  p256_fe_sub(out, zero, a);
}

/* CIOS Montgomery multiplication: out = a * b * 2^-256 mod p (since -p^-1 mod 2^32 = 1, m = t[0]). */
static inline void p256_fe_mul(p256_fe out, const p256_fe a, const p256_fe b)
{
  uint32_t t[10] = {0};
  for (int i = 0; i < 8; i++) {
    uint64_t carry = 0;
    for (int j = 0; j < 8; j++) {
      carry += (uint64_t)a[j] * b[i] + t[j];
      t[j] = (uint32_t)carry;
      carry >>= 32;
    }
    carry += t[8];
    t[8] = (uint32_t)carry;
    t[9] = (uint32_t)(carry >> 32);

    uint32_t m = t[0];
    carry = (uint64_t)m * kP256P[0] + t[0];
    carry >>= 32;
    for (int j = 1; j < 8; j++) {
      carry += (uint64_t)m * kP256P[j] + t[j];
      t[j - 1] = (uint32_t)carry;
      carry >>= 32;
    }
    carry += t[8];
    t[7] = (uint32_t)carry;
    t[8] = t[9] + (uint32_t)(carry >> 32);
    t[9] = 0;
  }
  p256_fe red;
  uint32_t borrow = p256_sub_raw(red, t, kP256P);
  uint32_t take_red = 0u - (t[8] | (borrow ^ 1u));
  p256_copy(out, t);
  p256_cmov(out, red, take_red);
}

static inline void p256_fe_sqr(p256_fe out, const p256_fe a)
{
  p256_fe_mul(out, a, a);
}

static inline void p256_fe_to_mont(p256_fe out, const uint32_t plain[8])
{
  p256_fe_mul(out, plain, kP256R2);
}

static inline void p256_fe_from_mont(uint32_t out[8], const p256_fe mont)
{
  static const uint32_t one[8] = {1u, 0, 0, 0, 0, 0, 0, 0};
  p256_fe_mul(out, mont, one);
}

static inline void p256_fe_pow(p256_fe out, const p256_fe base, const uint32_t exp[8])
{
  p256_fe acc, cur, prod;
  p256_copy(acc, kP256One);
  p256_copy(cur, base);
  for (int i = 0; i < 8; i++) {
    uint32_t w = exp[i];
    for (int bit = 0; bit < 32; bit++) {
      p256_fe_mul(prod, acc, cur);
      p256_cmov(acc, prod, 0u - ((w >> bit) & 1u));
      p256_fe_sqr(cur, cur);
    }
  }
  p256_copy(out, acc);
  p256_wipe(acc, sizeof acc);
  p256_wipe(cur, sizeof cur);
  p256_wipe(prod, sizeof prod);
}

/* Multiplicative inverse: a^(p-2) mod p (maps 0 -> 0 as required by SSWU when m == 0). */
static inline void p256_fe_inv(p256_fe out, const p256_fe a)
{
  static const uint32_t exp[8] = {
    0xfffffffdu, 0xffffffffu, 0xffffffffu, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0xffffffffu
  };
  p256_fe_pow(out, a, exp);
}

/* Principal square root for p == 3 (mod 4): a^((p+1)/4) mod p (FIPS 186-4 P-256). */
static inline void p256_fe_sqrt(p256_fe out, const p256_fe a)
{
  static const uint32_t exp[8] = {
    0x00000000u, 0x00000000u, 0x40000000u, 0x00000000u, 0x00000000u, 0x40000000u, 0xc0000000u, 0x3fffffffu
  };
  p256_fe_pow(out, a, exp);
}

static inline uint32_t p256_fe_is_qr(const p256_fe a, p256_fe sqrt_out)
{
  p256_fe r, sq, diff;
  p256_fe_sqrt(r, a);
  p256_fe_sqr(sq, r);
  p256_fe_sub(diff, sq, a);
  p256_copy(sqrt_out, r);
  uint32_t ok = p256_is_zero(diff);
  p256_wipe(r, sizeof r);
  p256_wipe(sq, sizeof sq);
  p256_wipe(diff, sizeof diff);
  return ok;
}

/* Evaluate curve RHS g(x) = x^3 - 3*x + b (Montgomery form). */
static inline void p256_rhs(p256_fe out, const p256_fe x)
{
  p256_fe x2, x3, three_x;
  p256_fe_sqr(x2, x);
  p256_fe_mul(x3, x2, x);
  p256_fe_add(three_x, x, x);
  p256_fe_add(three_x, three_x, x);
  p256_fe_sub(out, x3, three_x);
  p256_fe_add(out, out, kP256B);
}

static inline void p256_fe_from_be_mod_p(p256_fe out, const uint8_t *be, size_t len)
{
  p256_fe acc = {0};
  for (size_t i = 0; i < len; i++) {
    uint8_t byte = be[i];
    for (int bit = 7; bit >= 0; bit--) {
      uint32_t carry = (uint32_t)((byte >> bit) & 1u);
      for (int j = 0; j < 8; j++) {
        uint32_t next = acc[j] >> 31;
        acc[j] = (acc[j] << 1) | carry;
        carry = next;
      }
      uint32_t red[8];
      uint32_t borrow = p256_sub_raw(red, acc, kP256P);
      p256_cmov(acc, red, 0u - (carry | (borrow ^ 1u)));
    }
  }
  p256_fe_to_mont(out, acc);
  p256_wipe(acc, sizeof acc);
}

/* --------------------------------------------------------------------------------------- scalar arithmetic mod r */
static inline void p256_sc_add(p256_sc out, const p256_sc a, const p256_sc b)
{
  p256_sc sum, red;
  uint32_t carry = p256_add_raw(sum, a, b);
  uint32_t borrow = p256_sub_raw(red, sum, kP256R);
  uint32_t take_red = 0u - (carry | (borrow ^ 1u));
  p256_copy(out, sum);
  p256_cmov(out, red, take_red);
}

static inline void p256_sc_from_be_mod_rm1_plus1(p256_sc out, const uint8_t *be, size_t len)
{
  static const uint32_t one[8] = {1u, 0, 0, 0, 0, 0, 0, 0};
  uint32_t rm1[8];
  p256_sub_raw(rm1, kP256R, one);
  uint32_t acc[8] = {0};
  for (size_t i = 0; i < len; i++) {
    uint8_t byte = be[i];
    for (int bit = 7; bit >= 0; bit--) {
      uint32_t carry = (uint32_t)((byte >> bit) & 1u);
      for (int j = 0; j < 8; j++) {
        uint32_t next = acc[j] >> 31;
        acc[j] = (acc[j] << 1) | carry;
        carry = next;
      }
      uint32_t red[8];
      uint32_t borrow = p256_sub_raw(red, acc, rm1);
      p256_cmov(acc, red, 0u - (carry | (borrow ^ 1u)));
    }
  }
  p256_add_raw(out, acc, one);
  p256_wipe(acc, sizeof acc);
}

static inline bool p256_sc_in_sae_range(const p256_sc s)
{
  /* Require 1 < s < r (IEEE 802.11-2020 section 12.4.5.4). */
  static const uint32_t one[8] = {1u, 0, 0, 0, 0, 0, 0, 0};
  uint32_t gt1 = p256_lt_mask(one, s);
  uint32_t ltr = p256_lt_mask(s, kP256R);
  return (gt1 & ltr) != 0;
}

/* -------------------------------------------------------------------------------- Jacobian elliptic curve arithmetic */
static inline void p256_pt_set_inf(struct p256_pt *p)
{
  memset(p, 0, sizeof *p);
}

static inline void p256_pt_cmov(struct p256_pt *dst, const struct p256_pt *src, uint32_t mask)
{
  p256_cmov(dst->x, src->x, mask);
  p256_cmov(dst->y, src->y, mask);
  p256_cmov(dst->z, src->z, mask);
}

static inline void p256_pt_from_affine(struct p256_pt *out, const p256_fe x, const p256_fe y)
{
  p256_copy(out->x, x);
  p256_copy(out->y, y);
  p256_copy(out->z, kP256One);
}

static inline void p256_pt_dbl(struct p256_pt *out, const struct p256_pt *p)
{
  p256_fe delta, gamma, beta, alpha, t1, t2, x3, y3, z3;
  p256_fe_sqr(delta, p->z);
  p256_fe_sqr(gamma, p->y);
  p256_fe_mul(beta, p->x, gamma);
  p256_fe_sub(t1, p->x, delta);
  p256_fe_add(t2, p->x, delta);
  p256_fe_mul(alpha, t1, t2);
  p256_fe_add(t1, alpha, alpha);
  p256_fe_add(alpha, t1, alpha);

  p256_fe_sqr(x3, alpha);
  p256_fe_add(t1, beta, beta);
  p256_fe_add(t1, t1, t1);
  p256_fe_add(t2, t1, t1);
  p256_fe_sub(x3, x3, t2);

  p256_fe_add(z3, p->y, p->z);
  p256_fe_sqr(z3, z3);
  p256_fe_sub(z3, z3, gamma);
  p256_fe_sub(z3, z3, delta);

  p256_fe_sub(t2, t1, x3);
  p256_fe_mul(y3, alpha, t2);
  p256_fe_sqr(t1, gamma);
  p256_fe_add(t1, t1, t1);
  p256_fe_add(t1, t1, t1);
  p256_fe_add(t1, t1, t1);
  p256_fe_sub(y3, y3, t1);

  uint32_t is_inf = p256_is_zero(p->z);
  p256_copy(out->x, x3);
  p256_copy(out->y, y3);
  p256_copy(out->z, z3);
  struct p256_pt inf;
  p256_pt_set_inf(&inf);
  p256_pt_cmov(out, &inf, is_inf);
}

static inline void p256_pt_add(struct p256_pt *out, const struct p256_pt *p, const struct p256_pt *q)
{
  p256_fe z1z1, z2z2, u1, u2, s1, s2, h, r, hh, hhh, v, x3, y3, z3, t1, t2;
  p256_fe_sqr(z1z1, p->z);
  p256_fe_sqr(z2z2, q->z);
  p256_fe_mul(u1, p->x, z2z2);
  p256_fe_mul(u2, q->x, z1z1);
  p256_fe_mul(t1, q->z, z2z2);
  p256_fe_mul(s1, p->y, t1);
  p256_fe_mul(t2, p->z, z1z1);
  p256_fe_mul(s2, q->y, t2);

  p256_fe_sub(h, u2, u1);
  p256_fe_sub(r, s2, s1);

  uint32_t p_inf = p256_is_zero(p->z);
  uint32_t q_inf = p256_is_zero(q->z);
  uint32_t h_zero = p256_is_zero(h);
  uint32_t r_zero = p256_is_zero(r);

  p256_fe_sqr(hh, h);
  p256_fe_mul(hhh, h, hh);
  p256_fe_mul(v, u1, hh);

  p256_fe_sqr(x3, r);
  p256_fe_sub(x3, x3, hhh);
  p256_fe_sub(x3, x3, v);
  p256_fe_sub(x3, x3, v);

  p256_fe_sub(t1, v, x3);
  p256_fe_mul(y3, r, t1);
  p256_fe_mul(t2, s1, hhh);
  p256_fe_sub(y3, y3, t2);

  p256_fe_mul(t1, p->z, q->z);
  p256_fe_mul(z3, t1, h);

  struct p256_pt res, dbl, inf;
  p256_copy(res.x, x3);
  p256_copy(res.y, y3);
  p256_copy(res.z, z3);
  p256_pt_dbl(&dbl, p);
  p256_pt_set_inf(&inf);

  p256_pt_cmov(&res, &inf, h_zero & ~r_zero);
  p256_pt_cmov(&res, &dbl, h_zero & r_zero);
  p256_pt_cmov(&res, q, p_inf);
  p256_pt_cmov(&res, p, q_inf & ~p_inf);
  *out = res;
}

static inline void p256_pt_mul(struct p256_pt *out, const p256_sc s, const struct p256_pt *p)
{
  struct p256_pt acc, sum;
  p256_pt_set_inf(&acc);
  for (int i = 7; i >= 0; i--) {
    uint32_t w = s[i];
    for (int bit = 31; bit >= 0; bit--) {
      uint32_t mask = 0u - ((w >> bit) & 1u);
      p256_pt_dbl(&acc, &acc);
      p256_pt_add(&sum, &acc, p);
      p256_pt_cmov(&acc, &sum, mask);
    }
  }
  *out = acc;
  p256_wipe(&acc, sizeof acc);
  p256_wipe(&sum, sizeof sum);
}

static inline bool p256_pt_to_be(uint8_t out_xy[64], const struct p256_pt *p)
{
  if (p256_is_zero(p->z)) return false;
  p256_fe zinv, zinv2, zinv3, ax, ay;
  uint32_t px[8], py[8];
  p256_fe_inv(zinv, p->z);
  p256_fe_sqr(zinv2, zinv);
  p256_fe_mul(zinv3, zinv2, zinv);
  p256_fe_mul(ax, p->x, zinv2);
  p256_fe_mul(ay, p->y, zinv3);
  p256_fe_from_mont(px, ax);
  p256_fe_from_mont(py, ay);
  p256_to_be(out_xy, px);
  p256_to_be(out_xy + 32, py);
  p256_wipe(zinv, sizeof zinv); p256_wipe(zinv2, sizeof zinv2); p256_wipe(zinv3, sizeof zinv3);
  p256_wipe(ax, sizeof ax); p256_wipe(ay, sizeof ay);
  p256_wipe(px, sizeof px); p256_wipe(py, sizeof py);
  return true;
}

static inline bool p256_pt_from_be(struct p256_pt *out, const uint8_t xy[64])
{
  uint32_t px[8], py[8];
  p256_from_be(px, xy);
  p256_from_be(py, xy + 32);
  if (!p256_lt_mask(px, kP256P) || !p256_lt_mask(py, kP256P)) return false;
  p256_fe mx, my, y2, rhs, diff;
  p256_fe_to_mont(mx, px);
  p256_fe_to_mont(my, py);
  p256_fe_sqr(y2, my);
  p256_rhs(rhs, mx);
  p256_fe_sub(diff, y2, rhs);
  bool on_curve = p256_is_zero(diff) != 0;
  if (on_curve) p256_pt_from_affine(out, mx, my);
  p256_wipe(px, sizeof px); p256_wipe(py, sizeof py);
  p256_wipe(mx, sizeof mx); p256_wipe(my, sizeof my);
  return on_curve;
}

static inline void p256_sswu(struct p256_pt *out, const p256_fe u)
{
  p256_fe u2, zu2, m, t, one_plus_t, x1, x1b, x2, gx1, gx2, x, y, ny;
  uint32_t u_plain[8], y_plain[8];

  p256_fe_sqr(u2, u);
  p256_fe_mul(zu2, kP256Z, u2);
  p256_fe_sqr(m, zu2);
  p256_fe_add(m, m, zu2);

  uint32_t m_zero = p256_is_zero(m);
  p256_fe_inv(t, m);
  p256_fe_add(one_plus_t, kP256One, t);
  p256_fe_mul(x1b, kP256SswuNegBOverA, one_plus_t);
  p256_copy(x1, x1b);
  p256_cmov(x1, kP256SswuX1a, m_zero);

  p256_rhs(gx1, x1);
  p256_fe_mul(x2, zu2, x1);
  p256_rhs(gx2, x2);

  p256_fe y1, y2;
  uint32_t gx1_qr = p256_fe_is_qr(gx1, y1);
  p256_fe_sqrt(y2, gx2);

  p256_copy(x, x2);
  p256_cmov(x, x1, gx1_qr);
  p256_copy(y, y2);
  p256_cmov(y, y1, gx1_qr);

  p256_fe_from_mont(u_plain, u);
  p256_fe_from_mont(y_plain, y);
  uint32_t flip = p256_ct_nz_mask((u_plain[0] ^ y_plain[0]) & 1u);
  p256_fe_neg(ny, y);
  p256_cmov(y, ny, flip);

  p256_pt_from_affine(out, x, y);
  p256_wipe(u2, sizeof u2); p256_wipe(zu2, sizeof zu2); p256_wipe(m, sizeof m);
  p256_wipe(t, sizeof t); p256_wipe(x1, sizeof x1); p256_wipe(x2, sizeof x2);
  p256_wipe(gx1, sizeof gx1); p256_wipe(gx2, sizeof gx2); p256_wipe(x, sizeof x);
  p256_wipe(y, sizeof y); p256_wipe(ny, sizeof ny); p256_wipe(y1, sizeof y1); p256_wipe(y2, sizeof y2);
  p256_wipe(u_plain, sizeof u_plain); p256_wipe(y_plain, sizeof y_plain);
}

#endif /* PIANO_SAE_P256_H */
