/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* WPA3-SAE Group 19 (NIST P-256) Dragonfly authentication (IEEE 802.11-2020 section 12.4):
 * supports both Hunting-and-Pecking (section 12.4.4.2.2) and Hash-to-Element H2E (section 12.4.4.2.3). */
#ifndef PIANO_SAE_CRYPTO_H
#define PIANO_SAE_CRYPTO_H

#include "SaeP256.h"

enum {
  PIANO_SAE_GROUP_P256 = 19,
  PIANO_SAE_COMMIT_LEN = 98,
  PIANO_SAE_CONFIRM_LEN = 34,
  PIANO_SAE_HP_MIN_ROUNDS = 40,
  PIANO_WIFI_AUTH_ALG_SAE = 3,
  PIANO_WIFI_AUTH_SEQ_COMMIT = 1,
  PIANO_WIFI_AUTH_SEQ_CONFIRM = 2,
  PIANO_WIFI_SAE_H2E_STATUS = 126,
  PIANO_WIFI_RSNXE_ID = 244,
  PIANO_WIFI_RSNXE_H2E = 0x20
};

struct sae_ops {
  void (*hmac_sha256)(const uint8_t *key, size_t key_len, const uint8_t *data, size_t data_len, uint8_t out[32]);
  void (*rand_bytes)(uint8_t *out, size_t len);
};

struct sae_ctx {
  bool active, h2e, commit_sent, confirm_sent, verified;
  struct p256_pt pwe;
  p256_sc rand_val, mask_val, own_scalar, peer_scalar;
  uint8_t own_commit[PIANO_SAE_COMMIT_LEN];
  uint8_t peer_commit[PIANO_SAE_COMMIT_LEN];
  uint8_t kck[32], pmk[32], pmkid[16];
  uint16_t send_confirm;
};

static inline void sae_ctx_wipe(struct sae_ctx *ctx)
{
  p256_wipe(ctx, sizeof *ctx);
}

static inline bool sae_ct_eq(const uint8_t *a, const uint8_t *b, size_t n)
{
  uint8_t diff = 0;
  for (size_t i = 0; i < n; i++) diff |= (uint8_t)(a[i] ^ b[i]);
  return diff == 0;
}

static inline void sae_mac_pair_order(uint8_t out[12], const uint8_t a[6], const uint8_t b[6])
{
  bool a_hi = memcmp(a, b, 6) >= 0;
  memcpy(out, a_hi ? a : b, 6);
  memcpy(out + 6, a_hi ? b : a, 6);
}

static inline void sae_kdf_sha256(const struct sae_ops *ops, const uint8_t *key, size_t key_len, const char *label,
                                  const uint8_t *context, size_t context_len, uint8_t *out, size_t out_len)
{
  size_t label_len = strlen(label), done = 0;
  uint16_t bits = (uint16_t)(out_len * 8);
  uint8_t buf[256];
  for (uint16_t i = 1; done < out_len; i++) {
    size_t n = 0;
    buf[n++] = (uint8_t)(i & 0xff); buf[n++] = (uint8_t)(i >> 8);
    memcpy(buf + n, label, label_len); n += label_len;
    if (context_len) { memcpy(buf + n, context, context_len); n += context_len; }
    buf[n++] = (uint8_t)(bits & 0xff); buf[n++] = (uint8_t)(bits >> 8);
    uint8_t digest[32];
    ops->hmac_sha256(key, key_len, buf, n, digest);
    size_t take = out_len - done < 32 ? out_len - done : 32;
    memcpy(out + done, digest, take);
    done += take;
    p256_wipe(digest, sizeof digest);
  }
  p256_wipe(buf, sizeof buf);
}

static inline void sae_hkdf_expand(const struct sae_ops *ops, const uint8_t prk[32], const char *info, uint8_t *out,
                                   size_t out_len)
{
  size_t info_len = strlen(info), done = 0;
  uint8_t prev[32], buf[128];
  size_t prev_len = 0;
  for (uint8_t ctr = 1; done < out_len; ctr++) {
    size_t n = 0;
    if (prev_len) { memcpy(buf, prev, prev_len); n += prev_len; }
    memcpy(buf + n, info, info_len); n += info_len;
    buf[n++] = ctr;
    ops->hmac_sha256(prk, 32, buf, n, prev);
    prev_len = 32;
    size_t take = out_len - done < 32 ? out_len - done : 32;
    memcpy(out + done, prev, take);
    done += take;
  }
  p256_wipe(prev, sizeof prev);
  p256_wipe(buf, sizeof buf);
}

/* IEEE 802.11-2020 section 12.4.4.2.2 Hunting-and-Pecking PWE derivation (constant-time >= 40 iterations). */
static inline bool sae_derive_pwe_hp(struct p256_pt *pwe, const struct sae_ops *ops, const uint8_t *pw, size_t pw_len,
                                     const uint8_t sta_mac[6], const uint8_t ap_mac[6])
{
  if (!pw || pw_len == 0 || pw_len > 64) return false;
  uint8_t mac_ctx[12], p_be[32], pw_buf[65], pwd_seed[32], pwd_val[32];
  sae_mac_pair_order(mac_ctx, sta_mac, ap_mac);
  p256_to_be(p_be, kP256P);
  memcpy(pw_buf, pw, pw_len);

  p256_fe saved_x = {0}, saved_y = {0};
  uint32_t found = 0;
  for (unsigned ctr = 1; ctr <= 255; ctr++) {
    if (ctr > PIANO_SAE_HP_MIN_ROUNDS && found) break;
    pw_buf[pw_len] = (uint8_t)ctr;
    ops->hmac_sha256(mac_ctx, sizeof mac_ctx, pw_buf, pw_len + 1, pwd_seed);
    sae_kdf_sha256(ops, pwd_seed, sizeof pwd_seed, "SAE Hunting and Pecking", p_be, sizeof p_be, pwd_val, sizeof pwd_val);

    uint32_t x_plain[8], y_plain[8];
    p256_from_be(x_plain, pwd_val);
    uint32_t in_range = p256_lt_mask(x_plain, kP256P);

    p256_fe mx, rhs, my, ny;
    p256_fe_to_mont(mx, x_plain);
    p256_rhs(rhs, mx);
    uint32_t qr = p256_fe_is_qr(rhs, my);
    p256_fe_from_mont(y_plain, my);
    uint32_t flip = p256_ct_nz_mask((y_plain[0] ^ pwd_seed[31]) & 1u);
    p256_fe_neg(ny, my);
    p256_cmov(my, ny, flip);

    uint32_t save = in_range & qr & ~found;
    p256_cmov(saved_x, mx, save);
    p256_cmov(saved_y, my, save);
    found |= save;

    p256_wipe(x_plain, sizeof x_plain); p256_wipe(y_plain, sizeof y_plain);
    p256_wipe(mx, sizeof mx); p256_wipe(rhs, sizeof rhs);
    p256_wipe(my, sizeof my); p256_wipe(ny, sizeof ny);
  }
  if (found) p256_pt_from_affine(pwe, saved_x, saved_y);
  p256_wipe(pw_buf, sizeof pw_buf);
  p256_wipe(pwd_seed, sizeof pwd_seed);
  p256_wipe(pwd_val, sizeof pwd_val);
  p256_wipe(saved_x, sizeof saved_x);
  p256_wipe(saved_y, sizeof saved_y);
  return found != 0;
}

/* IEEE 802.11-2020 sections 12.4.4.2.3 & 12.4.4.3.2 Hash-to-Element (H2E) PWE derivation. */
static inline bool sae_derive_pwe_h2e(struct p256_pt *pwe, const struct sae_ops *ops, const uint8_t *ssid, size_t ssid_len,
                                      const uint8_t *pw, size_t pw_len, const uint8_t sta_mac[6], const uint8_t ap_mac[6])
{
  if (!ssid || !ssid_len || !pw || !pw_len || pw_len > 64) return false;
  uint8_t pwd_seed[32], v1[48], v2[48], mac_ctx[12], zero32[32] = {0}, val[32];
  p256_fe u1, u2;
  struct p256_pt p1, p2, pt;
  p256_sc s;

  ops->hmac_sha256(ssid, ssid_len, pw, pw_len, pwd_seed);
  sae_hkdf_expand(ops, pwd_seed, "SAE Hash to Element u1 P1", v1, sizeof v1);
  sae_hkdf_expand(ops, pwd_seed, "SAE Hash to Element u2 P2", v2, sizeof v2);
  p256_fe_from_be_mod_p(u1, v1, sizeof v1);
  p256_fe_from_be_mod_p(u2, v2, sizeof v2);
  p256_sswu(&p1, u1);
  p256_sswu(&p2, u2);
  p256_pt_add(&pt, &p1, &p2);
  bool ok = !p256_is_zero(pt.z);
  if (ok) {
    sae_mac_pair_order(mac_ctx, sta_mac, ap_mac);
    ops->hmac_sha256(zero32, sizeof zero32, mac_ctx, sizeof mac_ctx, val);
    p256_sc_from_be_mod_rm1_plus1(s, val, sizeof val);
    p256_pt_mul(pwe, s, &pt);
    ok = !p256_is_zero(pwe->z);
  }
  p256_wipe(pwd_seed, sizeof pwd_seed); p256_wipe(v1, sizeof v1); p256_wipe(v2, sizeof v2);
  p256_wipe(val, sizeof val); p256_wipe(u1, sizeof u1); p256_wipe(u2, sizeof u2);
  p256_wipe(&p1, sizeof p1); p256_wipe(&p2, sizeof p2); p256_wipe(&pt, sizeof pt);
  p256_wipe(s, sizeof s);
  return ok;
}

static inline bool sae_rand_scalar(p256_sc out, const struct sae_ops *ops)
{
  uint8_t raw[32];
  for (int tries = 0; tries < 64; tries++) {
    ops->rand_bytes(raw, sizeof raw);
    p256_from_be(out, raw);
    if (p256_sc_in_sae_range(out)) {
      p256_wipe(raw, sizeof raw);
      return true;
    }
  }
  p256_wipe(raw, sizeof raw);
  return false;
}

static inline bool sae_start_commit(struct sae_ctx *ctx, const struct sae_ops *ops, bool h2e, const uint8_t *ssid,
                                    size_t ssid_len, const uint8_t *pw, size_t pw_len, const uint8_t sta_mac[6],
                                    const uint8_t ap_mac[6], uint8_t commit_out[PIANO_SAE_COMMIT_LEN])
{
  sae_ctx_wipe(ctx);
  bool pwe_ok = h2e ? sae_derive_pwe_h2e(&ctx->pwe, ops, ssid, ssid_len, pw, pw_len, sta_mac, ap_mac)
                    : sae_derive_pwe_hp(&ctx->pwe, ops, pw, pw_len, sta_mac, ap_mac);
  if (!pwe_ok) return false;
  for (int tries = 0; tries < 16; tries++) {
    if (!sae_rand_scalar(ctx->rand_val, ops) || !sae_rand_scalar(ctx->mask_val, ops)) {
      sae_ctx_wipe(ctx);
      return false;
    }
    p256_sc_add(ctx->own_scalar, ctx->rand_val, ctx->mask_val);
    if (!p256_sc_in_sae_range(ctx->own_scalar)) continue;
    struct p256_pt elem;
    p256_pt_mul(&elem, ctx->mask_val, &ctx->pwe);
    p256_fe_neg(elem.y, elem.y);
    uint8_t xy[64];
    bool ok = p256_pt_to_be(xy, &elem);
    p256_wipe(&elem, sizeof elem);
    if (!ok) continue;
    ctx->own_commit[0] = (uint8_t)(PIANO_SAE_GROUP_P256 & 0xff);
    ctx->own_commit[1] = (uint8_t)(PIANO_SAE_GROUP_P256 >> 8);
    p256_to_be(ctx->own_commit + 2, ctx->own_scalar);
    memcpy(ctx->own_commit + 34, xy, 64);
    p256_wipe(xy, sizeof xy);
    memcpy(commit_out, ctx->own_commit, PIANO_SAE_COMMIT_LEN);
    ctx->active = true;
    ctx->h2e = h2e;
    ctx->commit_sent = true;
    return true;
  }
  sae_ctx_wipe(ctx);
  return false;
}

static inline void sae_compute_confirm(const struct sae_ops *ops, const uint8_t kck[32], uint16_t send_confirm,
                                       const uint8_t first_commit[PIANO_SAE_COMMIT_LEN],
                                       const uint8_t second_commit[PIANO_SAE_COMMIT_LEN], uint8_t out[32])
{
  uint8_t msg[2 + 96 + 96];
  msg[0] = (uint8_t)(send_confirm & 0xff);
  msg[1] = (uint8_t)(send_confirm >> 8);
  memcpy(msg + 2, first_commit + 2, 96);
  memcpy(msg + 98, second_commit + 2, 96);
  ops->hmac_sha256(kck, 32, msg, sizeof msg, out);
  p256_wipe(msg, sizeof msg);
}

/* Returns 1 on success, 0 on reflection (caller ignores), -1 on invalid commit. */
static inline int sae_process_peer_commit(struct sae_ctx *ctx, const struct sae_ops *ops,
                                          const uint8_t peer_commit[PIANO_SAE_COMMIT_LEN],
                                          uint8_t confirm_out[PIANO_SAE_CONFIRM_LEN], uint8_t pmkid_out[16])
{
  if (!ctx->active || !ctx->commit_sent) return -1;
  uint16_t group = (uint16_t)(peer_commit[0] | ((uint16_t)peer_commit[1] << 8));
  if (group != PIANO_SAE_GROUP_P256) return -1;
  if (sae_ct_eq(peer_commit + 2, ctx->own_commit + 2, 96)) return 0;

  p256_sc peer_sc;
  p256_from_be(peer_sc, peer_commit + 2);
  if (!p256_sc_in_sae_range(peer_sc)) { p256_wipe(peer_sc, sizeof peer_sc); return -1; }

  struct p256_pt peer_elem, sp, sum, k_pt;
  if (!p256_pt_from_be(&peer_elem, peer_commit + 34)) { p256_wipe(peer_sc, sizeof peer_sc); return -1; }

  p256_pt_mul(&sp, peer_sc, &ctx->pwe);
  p256_pt_add(&sum, &sp, &peer_elem);
  p256_pt_mul(&k_pt, ctx->rand_val, &sum);
  uint8_t k_xy[64];
  bool k_ok = p256_pt_to_be(k_xy, &k_pt);
  p256_wipe(&peer_elem, sizeof peer_elem); p256_wipe(&sp, sizeof sp);
  p256_wipe(&sum, sizeof sum); p256_wipe(&k_pt, sizeof k_pt);
  if (!k_ok) { p256_wipe(peer_sc, sizeof peer_sc); p256_wipe(k_xy, sizeof k_xy); return -1; }

  p256_copy(ctx->peer_scalar, peer_sc);
  memcpy(ctx->peer_commit, peer_commit, PIANO_SAE_COMMIT_LEN);
  p256_wipe(peer_sc, sizeof peer_sc);

  uint8_t zero32[32] = {0}, keyseed[32], ssum_be[32], keys[64];
  p256_sc ssum;
  p256_sc_add(ssum, ctx->own_scalar, ctx->peer_scalar);
  p256_to_be(ssum_be, ssum);
  ops->hmac_sha256(zero32, sizeof zero32, k_xy, 32, keyseed);
  sae_kdf_sha256(ops, keyseed, sizeof keyseed, "SAE KCK and PMK", ssum_be, sizeof ssum_be, keys, sizeof keys);
  memcpy(ctx->kck, keys, 32);
  memcpy(ctx->pmk, keys + 32, 32);
  memcpy(ctx->pmkid, ssum_be, 16);
  memcpy(pmkid_out, ctx->pmkid, 16);

  ctx->send_confirm = 1;
  confirm_out[0] = (uint8_t)(ctx->send_confirm & 0xff);
  confirm_out[1] = (uint8_t)(ctx->send_confirm >> 8);
  sae_compute_confirm(ops, ctx->kck, ctx->send_confirm, ctx->own_commit, ctx->peer_commit, confirm_out + 2);
  ctx->confirm_sent = true;

  p256_wipe(k_xy, sizeof k_xy); p256_wipe(keyseed, sizeof keyseed);
  p256_wipe(ssum_be, sizeof ssum_be); p256_wipe(keys, sizeof keys);
  p256_wipe(ssum, sizeof ssum);
  return 1;
}

static inline bool sae_verify_peer_confirm(struct sae_ctx *ctx, const struct sae_ops *ops,
                                           const uint8_t peer_confirm[PIANO_SAE_CONFIRM_LEN])
{
  if (!ctx->active || !ctx->confirm_sent) return false;
  uint16_t peer_sc = (uint16_t)(peer_confirm[0] | ((uint16_t)peer_confirm[1] << 8));
  uint8_t expected[32];
  sae_compute_confirm(ops, ctx->kck, peer_sc, ctx->peer_commit, ctx->own_commit, expected);
  bool ok = sae_ct_eq(expected, peer_confirm + 2, 32);
  p256_wipe(expected, sizeof expected);
  if (ok) ctx->verified = true;
  return ok;
}

#endif /* PIANO_SAE_CRYPTO_H */
