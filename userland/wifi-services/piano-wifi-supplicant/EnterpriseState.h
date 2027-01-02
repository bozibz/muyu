/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Portable C11 enterprise 802.1X state for piano-wifi-supplicant: AKM 1/5 helpers,
 * generation-bound PMK storage, and single-slot early EAPOL-Key M1 buffering when
 * the AP transmits M1 before the PMK message arrives.
 *
 * NOTE: PianoWifiNet.h does not yet define a kernel->supplicant PIANO_WIFI_8021X_PMK
 * message type; this header carries a matching portable struct so the full state
 * machine and host tests remain active and ready for future kernel wiring. */
#ifndef PIANO_WIFI_ENTERPRISE_STATE_H
#define PIANO_WIFI_ENTERPRISE_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../../../drivers/soc/wifi/PianoWifi/PianoWifiNet.h"

#ifdef PIANO_WIFI_8021X_PMK
#define PIANO_ENT_PMK_VERSION PIANO_WIFI_8021X_PMK_VERSION
#define PIANO_ENT_PMK_BYTES PIANO_WIFI_8021X_PMK_BYTES
typedef struct piano_wifi_8021x_pmk piano_ent_pmk_t;
#else
#define PIANO_ENT_PMK_VERSION 1u
#define PIANO_ENT_PMK_BYTES 32u
struct piano_ent_pmk {
  uint32_t version;
  uint32_t generation;
  uint8_t pmk[PIANO_ENT_PMK_BYTES];
} __attribute__((packed));
typedef struct piano_ent_pmk piano_ent_pmk_t;
#endif

struct ent_state {
  uint8_t pmk[PIANO_ENT_PMK_BYTES];
  bool pmk_ready;
  uint32_t pmk_generation;
  uint8_t early_m1[PIANO_WIFI_8021X_EAPOL_MAX];
  size_t early_m1_len;
  uint32_t early_m1_generation;
};

static inline void ent_wipe(void *p, size_t n)
{
  volatile uint8_t *v = (volatile uint8_t *)p;
  while (n--) *v++ = 0;
}

static inline bool ent_akm_is_enterprise(uint8_t akm)
{
  return akm == 1 || akm == 5;
}

/* IEEE 802.11-2020 Table 12-11 EAPOL-Key descriptor version by AKM suite type:
 *   AKM 8 (SAE): 0 (AKM-defined)
 *   AKM 5 (802.1X-SHA256) / AKM 6 (PSK-SHA256): 3 (AES-128-CMAC + KDF-SHA256)
 *   AKM 1 (802.1X) / AKM 2 (PSK): 2 (HMAC-SHA1-128 + PRF-384) */
static inline uint16_t ent_key_desc_version(uint8_t akm)
{
  if (akm == 8) return 0;
  if (akm == 5 || akm == 6) return 3;
  return 2;
}

static inline bool ent_akm_uses_sha256(uint8_t akm)
{
  return akm == 5 || akm == 6 || akm == 8;
}

static inline void ent_state_wipe(struct ent_state *e)
{
  if (!e) return;
  ent_wipe(e->pmk, sizeof e->pmk);
  ent_wipe(e->early_m1, sizeof e->early_m1);
  e->pmk_ready = false;
  e->pmk_generation = 0;
  e->early_m1_len = 0;
  e->early_m1_generation = 0;
}

static inline void ent_state_reset_for_link(struct ent_state *e, uint32_t generation)
{
  if (!e) return;
  if (!e->pmk_ready || e->pmk_generation != generation) {
    ent_wipe(e->pmk, sizeof e->pmk);
    e->pmk_ready = false;
    e->pmk_generation = 0;
  }
  if (!e->early_m1_len || e->early_m1_generation != generation) {
    ent_wipe(e->early_m1, sizeof e->early_m1);
    e->early_m1_len = 0;
    e->early_m1_generation = 0;
  }
}

static inline bool ent_state_accept_pmk(struct ent_state *e, uint32_t link_generation, uint8_t akm,
                                        const piano_ent_pmk_t *wire)
{
  if (!e || !wire || !link_generation || !ent_akm_is_enterprise(akm)) return false;
  if (wire->version != PIANO_ENT_PMK_VERSION || wire->generation != link_generation) return false;
  memcpy(e->pmk, wire->pmk, PIANO_ENT_PMK_BYTES);
  e->pmk_ready = true;
  e->pmk_generation = link_generation;
  return true;
}

static inline bool ent_is_eapol_m1(const uint8_t *pdu, size_t len, uint8_t akm)
{
  if (!pdu || len < 99 || len > PIANO_WIFI_8021X_EAPOL_MAX) return false;
  if (pdu[1] != 3 || pdu[4] != 2) return false;
  uint16_t info = (uint16_t)((uint16_t)pdu[5] << 8 | pdu[6]);
  uint16_t data_len = (uint16_t)((uint16_t)pdu[97] << 8 | pdu[98]);
  if ((size_t)99 + data_len > len) return false;
  if ((info & 0x0007u) != ent_key_desc_version(akm)) return false;
  return (info & (0x0008u | 0x0080u | 0x0100u | 0x0040u)) == (0x0008u | 0x0080u);
}

static inline bool ent_state_buffer_early_m1(struct ent_state *e, uint32_t generation, uint8_t akm,
                                             const uint8_t *pdu, size_t len)
{
  if (!e || !generation || !ent_akm_is_enterprise(akm) || !ent_is_eapol_m1(pdu, len, akm)) return false;
  memcpy(e->early_m1, pdu, len);
  e->early_m1_len = len;
  e->early_m1_generation = generation;
  return true;
}

static inline bool ent_state_take_early_m1(struct ent_state *e, uint32_t generation, uint8_t *out, size_t cap,
                                           size_t *out_len)
{
  if (!e || !out || !out_len || !e->early_m1_len || e->early_m1_generation != generation || e->early_m1_len > cap)
    return false;
  memcpy(out, e->early_m1, e->early_m1_len);
  *out_len = e->early_m1_len;
  ent_wipe(e->early_m1, sizeof e->early_m1);
  e->early_m1_len = 0;
  e->early_m1_generation = 0;
  return true;
}

static inline void ent_state_clear_early_m1(struct ent_state *e)
{
  if (!e) return;
  ent_wipe(e->early_m1, sizeof e->early_m1);
  e->early_m1_len = 0;
  e->early_m1_generation = 0;
}

static inline bool ent_extract_m1_pmkid(const uint8_t *pdu, size_t len, uint8_t out_pmkid[16])
{
  if (!pdu || !out_pmkid || len < 99 || len > PIANO_WIFI_8021X_EAPOL_MAX) return false;
  uint16_t data_len = (uint16_t)((uint16_t)pdu[97] << 8 | pdu[98]);
  if ((size_t)99 + data_len > len) return false;
  const uint8_t *d = pdu + 99;
  for (size_t i = 0; i + 2 <= data_len;) {
    uint8_t id = d[i], elen = d[i + 1];
    if (id == 0xdd && elen == 0) break;
    if (i + 2 + elen > data_len) return false;
    if (id == 0xdd && elen == 20 && d[i + 2] == 0x00 && d[i + 3] == 0x0f && d[i + 4] == 0xac && d[i + 5] == 4) {
      memcpy(out_pmkid, d + i + 6, 16);
      return true;
    }
    i += 2 + (size_t)elen;
  }
  return false;
}

#endif /* PIANO_WIFI_ENTERPRISE_STATE_H */
