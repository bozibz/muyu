/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Portable C11 host test for NIST P-256 arithmetic, SSWU, WPA3-SAE Group 19 (H&P/H2E),
 * and Enterprise 802.1X state machine in piano-wifi-supplicant. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../EnterpriseState.h"
#include "../SaeCrypto.h"

static int gFails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "sae_host FAIL line %d: %s\n", __LINE__, #c); gFails++; } } while (0)

static const uint32_t kSha256K[64] = {
  0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
  0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
  0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
  0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
  0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
  0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
  0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
  0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t rotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(uint32_t st[8], const uint8_t b[64])
{
  uint32_t w[64];
  for (int i = 0; i < 16; i++)
    w[i] = ((uint32_t)b[4 * i] << 24) | ((uint32_t)b[4 * i + 1] << 16) | ((uint32_t)b[4 * i + 2] << 8) | b[4 * i + 3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = st[0], bb = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
  for (int i = 0; i < 64; i++) {
    uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
    uint32_t ch = (e & f) ^ (~e & g);
    uint32_t t1 = h + s1 + ch + kSha256K[i] + w[i];
    uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
    uint32_t maj = (a & bb) ^ (a & c) ^ (bb & c);
    uint32_t t2 = s0 + maj;
    h = g; g = f; f = e; e = d + t1; d = c; c = bb; bb = a; a = t1 + t2;
  }
  st[0] += a; st[1] += bb; st[2] += c; st[3] += d; st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

static void host_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
  uint32_t st[8] = {
    0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
  };
  size_t off = 0;
  while (off + 64 <= len) { sha256_block(st, data + off); off += 64; }
  uint8_t blk[64];
  memset(blk, 0, sizeof blk);
  size_t rem = len - off;
  if (rem) memcpy(blk, data + off, rem);
  blk[rem] = 0x80;
  if (rem >= 56) { sha256_block(st, blk); memset(blk, 0, sizeof blk); }
  uint64_t bits = (uint64_t)len * 8;
  for (int i = 0; i < 8; i++) blk[63 - i] = (uint8_t)(bits >> (8 * i));
  sha256_block(st, blk);
  for (int i = 0; i < 8; i++) {
    out[4 * i] = (uint8_t)(st[i] >> 24); out[4 * i + 1] = (uint8_t)(st[i] >> 16);
    out[4 * i + 2] = (uint8_t)(st[i] >> 8); out[4 * i + 3] = (uint8_t)st[i];
  }
}

static void host_hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *data, size_t data_len, uint8_t out[32])
{
  uint8_t k0[64];
  memset(k0, 0, sizeof k0);
  if (key_len > 64) host_sha256(key, key_len, k0);
  else if (key_len) memcpy(k0, key, key_len);
  uint8_t ipad[64], opad[64];
  for (int i = 0; i < 64; i++) { ipad[i] = k0[i] ^ 0x36; opad[i] = k0[i] ^ 0x5c; }
  uint8_t *inbuf = (uint8_t *)malloc(64 + data_len);
  memcpy(inbuf, ipad, 64);
  if (data_len) memcpy(inbuf + 64, data, data_len);
  uint8_t inner[32];
  host_sha256(inbuf, 64 + data_len, inner);
  free(inbuf);
  uint8_t obuf[96];
  memcpy(obuf, opad, 64);
  memcpy(obuf + 64, inner, 32);
  host_sha256(obuf, sizeof obuf, out);
}

static uint64_t gPrng = 0x123456789abcdef0ull;
static void det_rand(uint8_t *out, size_t len)
{
  for (size_t i = 0; i < len; i++) {
    gPrng ^= gPrng >> 12; gPrng ^= gPrng << 25; gPrng ^= gPrng >> 27;
    out[i] = (uint8_t)((gPrng * 2685821657736338717ull) >> 56);
  }
}

static void hex_to_bytes(uint8_t *out, const char *hex, size_t n)
{
  for (size_t i = 0; i < n; i++) {
    unsigned v = 0;
    sscanf(hex + 2 * i, "%2x", &v);
    out[i] = (uint8_t)v;
  }
}

static bool hex_eq(const uint8_t *b, const char *hex, size_t n)
{
  uint8_t ref[64];
  hex_to_bytes(ref, hex, n);
  return memcmp(b, ref, n) == 0;
}

int main(void)
{
  const struct sae_ops ops = { .hmac_sha256 = host_hmac_sha256, .rand_bytes = det_rand };

  /* 1. RFC 5903 section 8.1 Group 19 (NIST P-256) ECDH test vector. */
  uint8_t g_xy[64], i_priv_be[32], r_priv_be[32];
  hex_to_bytes(g_xy,      "6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296", 32);
  hex_to_bytes(g_xy + 32, "4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5", 32);
  hex_to_bytes(i_priv_be, "c88f01f510d9ac3f70a292daa2316de544e9aab8afe84049c62a9c57862d1433", 32);
  hex_to_bytes(r_priv_be, "c6ef9c5d78ae012a011164acb397ce2088685d8f06bf9be0b283ab46476bee53", 32);
  struct p256_pt g_pt, pi, pr, sh1, sh2, r_g;
  CHECK(p256_pt_from_be(&g_pt, g_xy));
  p256_sc si, sr;
  p256_from_be(si, i_priv_be);
  p256_from_be(sr, r_priv_be);
  p256_pt_mul(&pi, si, &g_pt);
  p256_pt_mul(&pr, sr, &g_pt);
  p256_pt_mul(&sh1, si, &pr);
  p256_pt_mul(&sh2, sr, &pi);
  uint8_t xy1[64], xy2[64];
  CHECK(p256_pt_to_be(xy1, &sh1) && p256_pt_to_be(xy2, &sh2));
  CHECK(hex_eq(xy1, "d6840f6b42f6edafd13116e0e12565202fef8e9ece7dce03812464d04b9442de", 32));
  CHECK(memcmp(xy1, xy2, 64) == 0);
  p256_pt_mul(&r_g, kP256R, &g_pt);
  CHECK(!p256_pt_to_be(xy1, &r_g));
  struct p256_pt neg_g = g_pt, zero_pt;
  p256_fe_neg(neg_g.y, neg_g.y);
  p256_pt_add(&zero_pt, &g_pt, &neg_g);
  CHECK(!p256_pt_to_be(xy1, &zero_pt));
  p256_fe fe_zero = {0};
  struct p256_pt sswu0, sswu0_chk;
  p256_sswu(&sswu0, fe_zero);
  CHECK(p256_pt_to_be(xy1, &sswu0) && p256_pt_from_be(&sswu0_chk, xy1));

  /* 2. IEEE 802.11-2020 H2E & H&P PWE vectors. */
  const uint8_t ssid[] = "test-ssid", pw[] = "correct horse";
  const uint8_t aa[6] = {0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
  const uint8_t spa[6] = {0x12, 0x13, 0x14, 0x15, 0x16, 0x17};
  struct p256_pt pwe;
  CHECK(sae_derive_pwe_h2e(&pwe, &ops, ssid, 9, pw, 13, spa, aa));
  CHECK(p256_pt_to_be(xy1, &pwe));
  CHECK(hex_eq(xy1,      "f866399c3de9a11978f27519a79cdce37b054aa283fb5db606490630a36f6401", 32));
  CHECK(hex_eq(xy1 + 32, "a1a2e3caad5652cfe508fb6b18f3c7ae063413ca032be799c20bd17be392fd9c", 32));

  CHECK(sae_derive_pwe_hp(&pwe, &ops, pw, 13, spa, aa));
  CHECK(p256_pt_to_be(xy1, &pwe));
  CHECK(hex_eq(xy1,      "2851d5f355cbb2b0575beb56148ae2d4b89c92a3420fb4eeb64a3e42c8ba9adf", 32));
  CHECK(hex_eq(xy1 + 32, "e5ecf2a213a665edeaba224461a132e8eaaa66ec7b1ffc0ad5d7832c0aa4e7c4", 32));

  /* 3. Full two-peer SAE exchange (H&P and H2E) + reflection & invalid commit rejection. */
  for (int mode = 0; mode < 2; mode++) {
    bool h2e = mode == 1;
    struct sae_ctx sta, ap;
    uint8_t sta_commit[PIANO_SAE_COMMIT_LEN], ap_commit[PIANO_SAE_COMMIT_LEN];
    uint8_t sta_confirm[PIANO_SAE_CONFIRM_LEN], ap_confirm[PIANO_SAE_CONFIRM_LEN];
    uint8_t sta_pmkid[16], ap_pmkid[16];
    CHECK(sae_start_commit(&sta, &ops, h2e, ssid, 9, pw, 13, spa, aa, sta_commit));
    CHECK(sae_start_commit(&ap,  &ops, h2e, ssid, 9, pw, 13, aa, spa, ap_commit));
    CHECK(sae_process_peer_commit(&sta, &ops, sta_commit, sta_confirm, sta_pmkid) == 0);
    uint8_t bad_commit[PIANO_SAE_COMMIT_LEN];
    memcpy(bad_commit, ap_commit, sizeof bad_commit);
    bad_commit[97] ^= 1;
    CHECK(sae_process_peer_commit(&sta, &ops, bad_commit, sta_confirm, sta_pmkid) == -1);
    memcpy(bad_commit, ap_commit, sizeof bad_commit);
    memset(bad_commit + 2, 0, 32);
    bad_commit[33] = 1;
    CHECK(sae_process_peer_commit(&sta, &ops, bad_commit, sta_confirm, sta_pmkid) == -1);
    CHECK(sae_process_peer_commit(&sta, &ops, ap_commit, sta_confirm, sta_pmkid) == 1);
    CHECK(sae_process_peer_commit(&ap,  &ops, sta_commit, ap_confirm, ap_pmkid) == 1);
    CHECK(memcmp(sta.pmk, ap.pmk, 32) == 0);
    CHECK(memcmp(sta.kck, ap.kck, 32) == 0);
    CHECK(memcmp(sta_pmkid, ap_pmkid, 16) == 0);
    uint8_t bad_confirm[PIANO_SAE_CONFIRM_LEN];
    memcpy(bad_confirm, ap_confirm, sizeof bad_confirm);
    bad_confirm[10] ^= 0x80;
    CHECK(!sae_verify_peer_confirm(&sta, &ops, bad_confirm));
    CHECK(sae_verify_peer_confirm(&sta, &ops, ap_confirm));
    CHECK(sae_verify_peer_confirm(&ap,  &ops, sta_confirm));
    sae_ctx_wipe(&sta);
    sae_ctx_wipe(&ap);
  }

  /* 4. Wrong passphrase yields mismatched confirm. */
  struct sae_ctx s1, s2;
  uint8_t c1[PIANO_SAE_COMMIT_LEN], c2[PIANO_SAE_COMMIT_LEN];
  uint8_t cf1[PIANO_SAE_CONFIRM_LEN], cf2[PIANO_SAE_CONFIRM_LEN], pid1[16], pid2[16];
  CHECK(sae_start_commit(&s1, &ops, true, ssid, 9, pw, 13, spa, aa, c1));
  CHECK(sae_start_commit(&s2, &ops, true, ssid, 9, (const uint8_t *)"wrong password", 14, aa, spa, c2));
  CHECK(sae_process_peer_commit(&s1, &ops, c2, cf1, pid1) == 1);
  CHECK(sae_process_peer_commit(&s2, &ops, c1, cf2, pid2) == 1);
  CHECK(!sae_verify_peer_confirm(&s1, &ops, cf2));
  CHECK(!sae_verify_peer_confirm(&s2, &ops, cf1));
  sae_ctx_wipe(&s1);
  sae_ctx_wipe(&s2);

  /* 5. Enterprise 802.1X state (AKM 1 & AKM 5). */
  CHECK(ent_akm_is_enterprise(1) && ent_akm_is_enterprise(5));
  CHECK(!ent_akm_is_enterprise(0) && !ent_akm_is_enterprise(2) && !ent_akm_is_enterprise(6) && !ent_akm_is_enterprise(8));
  CHECK(ent_key_desc_version(1) == 2 && ent_key_desc_version(2) == 2);
  CHECK(ent_key_desc_version(5) == 3 && ent_key_desc_version(6) == 3 && ent_key_desc_version(8) == 0);
  CHECK(!ent_akm_uses_sha256(1) && !ent_akm_uses_sha256(2));
  CHECK(ent_akm_uses_sha256(5) && ent_akm_uses_sha256(6) && ent_akm_uses_sha256(8));

  struct ent_state ent;
  memset(&ent, 0, sizeof ent);
  ent_state_reset_for_link(&ent, 12);
  uint8_t m1_akm1[99 + 22];
  memset(m1_akm1, 0, sizeof m1_akm1);
  m1_akm1[0] = 2; m1_akm1[1] = 3; m1_akm1[4] = 2;
  m1_akm1[5] = 0x00; m1_akm1[6] = (uint8_t)(2 | 0x08 | 0x80);
  m1_akm1[98] = 22;
  m1_akm1[99] = 0xdd; m1_akm1[100] = 20;
  m1_akm1[101] = 0x00; m1_akm1[102] = 0x0f; m1_akm1[103] = 0xac; m1_akm1[104] = 4;
  for (int i = 0; i < 16; i++) m1_akm1[105 + i] = (uint8_t)(0xa0 + i);
  uint8_t got_pmkid[16] = {0};
  CHECK(ent_is_eapol_m1(m1_akm1, sizeof m1_akm1, 1));
  CHECK(ent_extract_m1_pmkid(m1_akm1, sizeof m1_akm1, got_pmkid) && got_pmkid[0] == 0xa0 && got_pmkid[15] == 0xaf);
  CHECK(!ent_is_eapol_m1(m1_akm1, sizeof m1_akm1, 5));
  CHECK(!ent_is_eapol_m1(m1_akm1, sizeof m1_akm1 - 1, 1));
  CHECK(!ent_extract_m1_pmkid(m1_akm1, sizeof m1_akm1 - 1, got_pmkid));
  m1_akm1[5] = 0x01;
  CHECK(!ent_is_eapol_m1(m1_akm1, sizeof m1_akm1, 1));
  m1_akm1[5] = 0x00;
  uint8_t m1_akm5[99];
  memset(m1_akm5, 0, sizeof m1_akm5);
  m1_akm5[0] = 2; m1_akm5[1] = 3; m1_akm5[4] = 2;
  m1_akm5[5] = 0x00; m1_akm5[6] = (uint8_t)(3 | 0x08 | 0x80);
  CHECK(ent_is_eapol_m1(m1_akm5, sizeof m1_akm5, 5));
  CHECK(!ent_extract_m1_pmkid(m1_akm5, sizeof m1_akm5, got_pmkid));
  CHECK(!ent_is_eapol_m1(m1_akm5, sizeof m1_akm5, 1));

  CHECK(ent_state_buffer_early_m1(&ent, 12, 1, m1_akm1, sizeof m1_akm1));
  ent_state_clear_early_m1(&ent);
  CHECK(ent.early_m1_len == 0 && ent.early_m1_generation == 0);
  CHECK(ent_state_buffer_early_m1(&ent, 12, 1, m1_akm1, sizeof m1_akm1));
  piano_ent_pmk_t pmk_msg;
  memset(&pmk_msg, 0, sizeof pmk_msg);
  pmk_msg.version = PIANO_ENT_PMK_VERSION;
  pmk_msg.generation = 12;
  memset(pmk_msg.pmk, 0x5a, sizeof pmk_msg.pmk);
  CHECK(!ent_state_accept_pmk(&ent, 12, 2, &pmk_msg));
  CHECK(!ent_state_accept_pmk(&ent, 11, 1, &pmk_msg));
  pmk_msg.version = 99;
  CHECK(!ent_state_accept_pmk(&ent, 12, 1, &pmk_msg));
  pmk_msg.version = PIANO_ENT_PMK_VERSION;
  CHECK(ent_state_accept_pmk(&ent, 12, 1, &pmk_msg) && ent.pmk_ready && ent.pmk_generation == 12);
  uint8_t taken[sizeof m1_akm1];
  size_t taken_len = 0;
  CHECK(!ent_state_take_early_m1(&ent, 11, taken, sizeof taken, &taken_len));
  CHECK(ent_state_take_early_m1(&ent, 12, taken, sizeof taken, &taken_len) &&
        taken_len == sizeof m1_akm1 && memcmp(taken, m1_akm1, sizeof m1_akm1) == 0);
  CHECK(!ent_state_take_early_m1(&ent, 12, taken, sizeof taken, &taken_len));
  CHECK(ent_state_buffer_early_m1(&ent, 12, 1, m1_akm1, sizeof m1_akm1));
  ent_state_reset_for_link(&ent, 13);
  CHECK(!ent.pmk_ready && ent.pmk_generation == 0 && ent.early_m1_len == 0);
  for (size_t i = 0; i < sizeof ent.pmk; i++) CHECK(ent.pmk[i] == 0);
  ent_state_wipe(&ent);

  printf(gFails ? "sae_host: %d failure(s)\n" : "sae_host: all checks passed\n", gFails);
  return gFails ? 1 : 0;
}
