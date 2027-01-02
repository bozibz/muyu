// SPDX-License-Identifier: BSD-2-Clause-Patent
// The small, private kernel boundary used by PianoWifi's apple80211 front end.
// It carries only the station's already-established association state; SSID and
// addresses are copied into the request answer and never logged or persisted.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_WIFI_ASSOC_SNAPSHOT_VERSION 3u
#define PIANO_WIFI_ASSOC_SSID_MAX 32u
#define PIANO_WIFI_ASSOC_RSN_MAX 64u

enum {
  PIANO_WIFI_AUTH_OPEN = 1,
  PIANO_WIFI_AUTH_WPA2_PSK = 2,
  PIANO_WIFI_AUTH_WPA2_PSK_SHA256 = 3,
  PIANO_WIFI_AUTH_WPA3_SAE = 4,
  PIANO_WIFI_AUTH_WPA2_ENTERPRISE = 5,
  PIANO_WIFI_AUTH_WPA2_ENTERPRISE_SHA256 = 6,
};

static inline int piano_wifi_auth_type_is_enterprise(uint8_t auth_type)
{
  return auth_type == PIANO_WIFI_AUTH_WPA2_ENTERPRISE || auth_type == PIANO_WIFI_AUTH_WPA2_ENTERPRISE_SHA256;
}

struct piano_wifi_assoc_snapshot {
  uint32_t version;
  uint8_t power;
  uint8_t associated;
  uint8_t authorized;
  uint8_t state;       // Apple80211 STATE: 0 INIT, 3 ASSOC, 4 RUN
  uint8_t ssid_length;
  uint8_t ssid[PIANO_WIFI_ASSOC_SSID_MAX];
  uint8_t bssid[6];
  uint16_t channel;
  uint32_t frequency_mhz;
  int32_t rssi_dbm;
  int32_t noise_dbm;
  uint32_t rate_mbps;
  uint8_t auth_type;  // 1=open, 2=WPA2-PSK, 3=WPA2-PSK-SHA256, 4=WPA3-SAE
  uint8_t cipher;     // 0=open, 4=CCMP-128
  uint8_t op_mode;    // 1=station
  uint8_t reserved;
  uint32_t associate_result;
  uint32_t user_stop;  // public link hidden during user stop/replacement; local leave is voluntary
  uint32_t join_generation;  // accepted SET20 serial, zero for kernel-only diagnostic joins
  uint16_t capability;       // the selected BSS's advertised capability field
  uint8_t rsn_length;
  uint8_t rsn[PIANO_WIFI_ASSOC_RSN_MAX]; // whole RSN IE of the selected BSS
  uint8_t phy_kind;          // WifiHtVht.h PhyKind: 0=legacy, 1=HT, 2=VHT, 3=HE
  uint8_t bandwidth_mhz;     // 20, 40, 80, 160
  uint8_t ht40_above;        // 1 when 40 MHz secondary channel is above primary
  uint8_t nss;               // negotiated spatial streams
  uint8_t mcs;               // negotiated max MCS index
  uint8_t reserved_phy;
  uint16_t guard_interval_ns;  // 400, 800, 1600, 3200
};

// Returns 0 and fills a current-version snapshot. The function is safe before the
// station starts and reports power off/idle in that case.
int piano_wifi_assoc_snapshot(struct piano_wifi_assoc_snapshot *out);

// Separate read-only link-quality snapshot (keeps PIANO_WIFI_ASSOC_SNAPSHOT_VERSION 3u ABI intact).
// Carries live RSSI, SNR, noise floor, CCA busy %, and real TX/RX counters/rates for Event 39 LQM.
#define PIANO_WIFI_LQM_SNAPSHOT_VERSION 1u
struct piano_wifi_lqm_snapshot {
  uint32_t version;
  uint8_t valid;         // 1 when associated and authorized
  uint8_t snr_valid;
  uint8_t noise_valid;
  uint8_t cca_valid;
  int32_t rssi_dbm;
  int16_t snr_db;
  int16_t noise_dbm;
  uint8_t cca_percent;   // 0..100 when cca_valid == 1
  uint8_t reserved[3];
  uint32_t tx_rate_mbps;
  uint32_t rx_rate_mbps;
  uint32_t tx_frames;
  uint32_t rx_frames;
  uint32_t tx_retries;
  uint32_t tx_failures;
  uint32_t rx_errors;
};
int piano_wifi_lqm_snapshot(struct piano_wifi_lqm_snapshot *out);

// 1 while the radio can scan and join (a pass reached level 7, the chip is up and the user power is ON), else 0: the front end
// posts it to airportd as DRIVER_AVAILABLE (BSD event 55).
int piano_wifi_assoc_radio_usable(void);

enum { PIANO_WIFI_USER_OFF = 0, PIANO_WIFI_USER_ON = 1, PIANO_WIFI_USER_LEAVE = 2 };
// Leave and ON publish intent. OFF waits for bounded hardware confirmation
// from the radio worker, which owns WMI, DMA and physical power.
int piano_wifi_user_control(uint32_t operation);

// The regulatory country. piano_wifi_country: the country of the domain the firmware set (two capital letters and a
// NUL in alpha2[3]) and a generation that moves with every change of it; ENOENT before the firmware's first regulatory event.
// piano_wifi_set_country: asks the firmware for another country and returns 0 only once the firmware's regulatory event
// confirmed it and that domain's channel list went out; EINVAL when refused, ETIMEDOUT without an answer in time (the radio
// then keeps the domain piano_wifi_country names), ENXIO while the radio is not up, EBUSY while another change runs.
int piano_wifi_country(char *alpha2, uint32_t *generation);
int piano_wifi_set_country(const char *alpha2);

#define PIANO_WIFI_REG_CHANNELS_VERSION 1u
#define PIANO_WIFI_REG_CHANNELS_MAX 48u
enum {
  PIANO_WIFI_REG_CHAN_INDOOR = 1u << 0,
  PIANO_WIFI_REG_CHAN_RADAR = 1u << 1,
  PIANO_WIFI_REG_CHAN_PASSIVE = 1u << 2,
};

struct piano_wifi_reg_channel {
  uint16_t frequency;
  uint8_t flags;       // PIANO_WIFI_REG_CHAN_*
  uint8_t max_bw_mhz;  // 20, 40, or 80
};

struct piano_wifi_reg_channels {
  uint32_t version;
  uint32_t generation;
  uint32_t count;
  struct piano_wifi_reg_channel channels[PIANO_WIFI_REG_CHANNELS_MAX];
};

// Regulatory channel list derived from the firmware's latest regulatory domain
// event; returns ENOENT before the first regulatory event has been published.
int piano_wifi_reg_channels(struct piano_wifi_reg_channels *out);

#ifdef __cplusplus
}
#endif
