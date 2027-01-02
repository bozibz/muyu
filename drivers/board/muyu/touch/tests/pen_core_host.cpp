// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (ASan+UBSan) for Xiaomi Focus Pen pure-C11 model & SPI capture helper (MuyuPenCore.h).
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "MuyuPenCore.h"

static void testSpiRawPenCapture() {
  MuyuPenSpiCapture cap{};
  muyu_pen_capture_reset(&cap);
  assert(!muyu_pen_capture_wants_frame(&cap));

  uint8_t hdr[16] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80,
                     0x1d, 0x00, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
  uint8_t zeros[128] = {};
  uint8_t pay1[128] = {};
  pay1[4] = 0x5a;
  pay1[5] = 0xa5;
  pay1[12] = 0x7f;

  // Unarmed capture must be a strict no-op (zero overhead when muyu-pen=0).
  assert(muyu_pen_capture_record(&cap, 10u, 4u, 0x1du, hdr, sizeof(hdr), pay1, sizeof(pay1)) == 0);
  assert(cap.total_seen == 0u && cap.count == 0u);

  // Arm for 2 non-zero packets; all-zero packets are skipped without consuming slots.
  muyu_pen_capture_arm(&cap, 2u);
  assert(muyu_pen_capture_wants_frame(&cap));
  assert(muyu_pen_capture_record(&cap, 11u, 4u, 0x1du, hdr, sizeof(hdr), zeros, sizeof(zeros)) == 0);
  assert(cap.total_seen == 1u && cap.skipped_zero == 1u && cap.count == 0u);
  assert(muyu_pen_capture_wants_frame(&cap));

  // First non-zero packet with low offset (< 48) captures from offset 0 so exact offsets match directly.
  assert(muyu_pen_capture_record(&cap, 12u, 4u, 0x1du, hdr, sizeof(hdr), pay1, sizeof(pay1)) == 1);
  assert(cap.count == 1u && cap.armed == 1u);
  assert(cap.frames[0].seq == 1u && cap.frames[0].frame_counter == 12u);
  assert(cap.frames[0].frame_type == 4u && cap.frames[0].data_type == 0x1du);
  assert(cap.frames[0].first_nonzero_off == 4u && cap.frames[0].capture_off == 0u);
  assert(cap.frames[0].nonzero_count == 3u && cap.frames[0].payload_len == MUYU_PEN_CAPTURE_PAYLOAD_BYTES);
  assert(cap.frames[0].payload[4] == 0x5a && cap.frames[0].payload[5] == 0xa5 && cap.frames[0].payload[12] == 0x7f);
  assert(cap.frames[0].hdr_len == MUYU_PEN_CAPTURE_HDR_BYTES && cap.frames[0].hdr_bytes[8] == 0x1du);

  // Second non-zero packet with deep offset (>= 48) anchors capture_off at first_nonzero_off and auto-disarms.
  uint8_t pay2[128] = {};
  pay2[70] = 0xde;
  pay2[71] = 0xad;
  assert(muyu_pen_capture_record(&cap, 13u, 3u, 0x1du, hdr, sizeof(hdr), pay2, sizeof(pay2)) == 1);
  assert(cap.count == 2u && cap.armed == 0u && !muyu_pen_capture_wants_frame(&cap));
  assert(cap.frames[1].seq == 2u && cap.frames[1].first_nonzero_off == 70u);
  assert(cap.frames[1].capture_off == 70u && cap.frames[1].nonzero_count == 2u);
  assert(cap.frames[1].payload[0] == 0xde && cap.frames[1].payload[1] == 0xad);

  // Further packets after reaching limit are ignored cleanly.
  assert(muyu_pen_capture_record(&cap, 14u, 4u, 0x1du, hdr, sizeof(hdr), pay1, sizeof(pay1)) == 0);
  assert(cap.count == 2u);

  // Format hex dump output & verify bounded truncation safety.
  char text[1024] = {};
  const size_t written = muyu_pen_capture_format(&cap, text, sizeof(text));
  assert(written > 0u && written < sizeof(text));
  assert(std::strstr(text, "armed=0 captured=2/2 seen=3 zero=1") != nullptr);
  assert(std::strstr(text, "#1 c=12 t=4 dt=0x1d nz=3 first=0x4 off=0x0") != nullptr);
  assert(std::strstr(text, "#2 c=13 t=3 dt=0x1d nz=2 first=0x46 off=0x46") != nullptr);
  assert(std::strstr(text, "dead") != nullptr);

  char tiny[24] = {};
  const size_t tinyWritten = muyu_pen_capture_format(&cap, tiny, sizeof(tiny));
  assert(tinyWritten == sizeof(tiny) - 1u && tiny[sizeof(tiny) - 1u] == '\0');

  // Clamping over max frames & explicit disarm (0).
  muyu_pen_capture_arm(&cap, 99u);
  assert(cap.armed == 1u && cap.limit == MUYU_PEN_CAPTURE_MAX_FRAMES && cap.count == 0u);
  muyu_pen_capture_arm(&cap, 0u);
  assert(cap.armed == 0u && cap.limit == 0u && cap.count == 0u);
}

int main() {
  // 1. Live-verified M80p stroke sample normalization
  MuyuPenRawSample s{};
  s.model = MUYU_PEN_MODEL_M80P;
  s.raw_x = 0x2559u;
  s.raw_y = 0x57acu;
  s.raw_pressure = 3031u;
  s.tilt_x_deg = -51;
  s.tilt_y_deg = 56;
  s.in_range = 1u;
  s.tip_down = 1u;
  s.distance = 0u;
  MuyuPenHidReport r{};
  assert(muyu_pen_normalize(&s, &r) == 0);
  assert(r.in_range == 1u && r.tip_switch == 1u);
  assert(r.x_norm > 14000u && r.x_norm < 15500u);
  assert(r.y_norm > 22000u && r.y_norm < 24000u);
  assert(r.pressure_norm > 12000u && r.pressure_norm < 12300u);
  assert(r.tilt_x_deg == -51 && r.tilt_y_deg == 56);

  // 2. Hover zeroes pressure & tip_switch; out-of-range tilt clamps to +/-60
  s.tip_down = 0u;
  s.distance = 1u;
  s.tilt_x_deg = -75;
  s.tilt_y_deg = 80;
  assert(muyu_pen_normalize(&s, &r) == 0);
  assert(r.in_range == 1u && r.tip_switch == 0u && r.pressure_norm == 0u);
  assert(r.tilt_x_deg == -60 && r.tilt_y_deg == 60);

  // 3. P81c full-scale pressure & coordinate clamping
  s.model = MUYU_PEN_MODEL_P81C;
  s.raw_x = 99999u;
  s.raw_y = 99999u;
  s.raw_pressure = MUYU_PEN_PRESSURE_P81C_MAX;
  s.tip_down = 1u;
  s.distance = 0u;
  assert(muyu_pen_normalize(&s, &r) == 0);
  assert(r.x_norm == 32767u && r.y_norm == 32767u && r.pressure_norm == 32767u);

  // 4. Palm suppression tail during and after pen proximity
  MuyuPenPalmState ps{};
  assert(!muyu_pen_should_suppress_finger(&ps, 1000u, MUYU_PEN_PALM_TAIL_MS));
  muyu_pen_palm_update(&ps, 1u, 1000u);
  assert(muyu_pen_should_suppress_finger(&ps, 1000u, MUYU_PEN_PALM_TAIL_MS));
  muyu_pen_palm_update(&ps, 0u, 1050u);
  assert(muyu_pen_should_suppress_finger(&ps, 1100u, MUYU_PEN_PALM_TAIL_MS));
  assert(!muyu_pen_should_suppress_finger(&ps, 1300u, MUYU_PEN_PALM_TAIL_MS));

  // 5. Verified NT36532E extend custom commands & live Host-DL firmware identity
  assert(MUYU_PEN_NVT_PID_LIVE == 0x598Fu);
  assert(MUYU_PEN_NVT_FW_VER_LIVE == 0x11u);
  assert(MUYU_PEN_NVT_FW_TYPE_LIVE == 0x01u);
  assert(MUYU_PEN_NVT_SUBCMD_STYLUS_ENABLE == 0x04u);
  assert(MUYU_PEN_NVT_VAL_STYLUS_DISABLE == 0u);
  assert(MUYU_PEN_NVT_VAL_STYLUS_ENABLE == 1u);
  assert(MUYU_PEN_NVT_SUBCMD_IDLE_BASELINE == 0x19u);
  assert(MUYU_PEN_NVT_SUBCMD_SCAN_MODE == 0x01u);
  assert(MUYU_PEN_NVT_SUBCMD_GESTURE_DBCLK == 0x11u);
  assert(MUYU_PEN_NVT_SUBCMD_PRE_DEEP_SLEEP == 0x1Bu);

  // 6. Wireless reverse-charging classification (active-low Hall polarity + live transitions)
  assert(muyu_pen_classify_charge(nullptr) == MUYU_PEN_CHG_DETACHED);
  MuyuPenChargeSnapshot cs{};
  // Both halls far (1, 1) -> detached even if reverse_state is stale
  cs.hall3 = MUYU_PEN_HALL_FAR;
  cs.hall4 = MUYU_PEN_HALL_FAR;
  cs.reverse_state = MUYU_PEN_REV_CHG_STATE_CHARGING;
  assert(muyu_pen_classify_charge(&cs) == MUYU_PEN_CHG_DETACHED);

  // Live docked observation: pen_hall3=0 (near), pen_hall4=1 (far)
  cs.hall3 = MUYU_PEN_HALL_NEAR;
  cs.hall4 = MUYU_PEN_HALL_FAR;
  cs.reverse_state = MUYU_PEN_REV_CHG_STATE_OFF;
  cs.soc_raw = 255u;
  assert(muyu_pen_classify_charge(&cs) == MUYU_PEN_CHG_ATTACHED);
  assert(!muyu_pen_soc_valid(cs.soc_raw));

  // Active reverse charging (4), pen_soc=100 -> CHARGING
  cs.reverse_state = MUYU_PEN_REV_CHG_STATE_CHARGING;
  cs.soc_raw = 100u;
  assert(muyu_pen_classify_charge(&cs) == MUYU_PEN_CHG_CHARGING);
  assert(muyu_pen_soc_valid(cs.soc_raw));

  // Charge complete / docked standby (2) -> DONE
  cs.reverse_state = MUYU_PEN_REV_CHG_STATE_DONE;
  assert(muyu_pen_classify_charge(&cs) == MUYU_PEN_CHG_DONE);

  // Misaligned while docked -> MISALIGNED
  cs.place_err = 1u;
  assert(muyu_pen_classify_charge(&cs) == MUYU_PEN_CHG_MISALIGNED);
  cs.place_err = 0u;

  // Alternate hall4 near (hall3=1, hall4=0) also classifies as docked
  cs.hall3 = MUYU_PEN_HALL_FAR;
  cs.hall4 = MUYU_PEN_HALL_NEAR;
  cs.reverse_state = MUYU_PEN_REV_CHG_STATE_OFF;
  cs.soc_raw = 88u;
  assert(muyu_pen_classify_charge(&cs) == MUYU_PEN_CHG_ATTACHED);
  assert(muyu_pen_soc_valid(cs.soc_raw));

  // 7. BLE HID button scan codes sanity
  assert(MUYU_PEN_BLE_SCAN_PAGEUP == 0x07004bu);
  assert(MUYU_PEN_BLE_SCAN_PAGEDOWN == 0x07004eu);
  assert(MUYU_PEN_BLE_SCAN_F19 == 0x07006eu);

  // 8. SPI raw pen packet capture diagnostic helper
  testSpiRawPenCapture();

  std::printf("pen_core_host: ALL CHECKS PASSED\n");
  return 0;
}
