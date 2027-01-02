// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 xiaomipad7pro-macos contributors.
//
// Host ASan+UBSan unit tests for MuyuSensors (DTB constants, QRTR v1 codec,
// QMI TLV parsing, Protobuf wire helpers, integer orientation hysteresis,
// ALS curve + hysteresis + fault latch, fail-closed guard, and zero-poll
// kern.unixnu_als_diag formatter).
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "MuyuAlsHidCore.h"
#include "MuyuAutoStream.h"
#include "QcomQshAls.h"
#include "SensorsBoardMuyu.h"
#include "SensorsColour.h"
#include "SensorsCore.h"

static int gFailures = 0;
#define CHECK(expr)                                                                 \
  do {                                                                              \
    if (!(expr)) {                                                                  \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);               \
      ++gFailures;                                                                  \
    }                                                                               \
  } while (0)

static void testDtbConstants() {
  CHECK(MUYU_ADSP_PAS_BASE == 0x03000000ULL);
  CHECK(MUYU_ADSPSLPI_MEM_PHYS == 0x9d400000ULL);
  CHECK(MUYU_ADSPSLPI_MEM_SIZE == 0x04500000ULL);
  CHECK(MUYU_Q6_ADSP_DTB_PHYS == 0xa1900000ULL);
  CHECK(MUYU_CMD_DB_PHYS == 0x81c60000ULL);
  CHECK(MUYU_SMEM_PHYS == 0x81d00000ULL);
  CHECK(MUYU_IPCC_BASE == 0x00406000ULL);
  CHECK(MUYU_IPCC_CLIENT_ADSP == 3u);
  CHECK(MUYU_IPCC_CLIENT_SLPI == 4u);
  CHECK(MUYU_SENSORS_PD_TYPE == 2u);
  CHECK(MUYU_SENSORS_SMMU_SID_A == 0x1005u);
  CHECK(MUYU_SENSORS_SMMU_SID_B == 0x1045u);
  CHECK(MUYU_QMI_SVC_SNS_CLIENT == 0x0190u);
  CHECK(MUYU_QMI_SVC_TFTP_RFS == 0x1000u);
}

static void wrLe32(uint8_t *p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
  p[2] = static_cast<uint8_t>(v >> 16);
  p[3] = static_cast<uint8_t>(v >> 24);
}

static void testQrtr() {
  MuyuQrtrState st;
  muyu_qrtr_init(&st, MUYU_QRTR_NODE_LOCAL);

  uint8_t pkt[128] = {};
  uint32_t n = muyu_qrtr_build_hello(pkt, sizeof(pkt), 2u);
  CHECK(n == MUYU_QRTR_HDR_BYTES + MUYU_QRTR_CTRL_BYTES);

  MuyuQrtrRx rx;
  CHECK(muyu_qrtr_ingest(&st, pkt, n, &rx) == 0);
  CHECK(st.hello_rx == 1u && st.remote_node == 2u && rx.need_hello_reply == 1u);

  // Announce SNS_CLIENT (400) via NEW_SERVER
  uint8_t ns[MUYU_QRTR_HDR_BYTES + MUYU_QRTR_CTRL_BYTES] = {};
  wrLe32(ns + 0, MUYU_QRTR_VERSION_1);
  wrLe32(ns + 4, MUYU_QRTR_NEW_SERVER);
  wrLe32(ns + 8, 2u);
  wrLe32(ns + 12, MUYU_QRTR_PORT_CTRL);
  wrLe32(ns + 20, MUYU_QRTR_CTRL_BYTES);
  wrLe32(ns + 24, MUYU_QRTR_NODE_BCAST);
  wrLe32(ns + 28, MUYU_QRTR_PORT_CTRL);
  wrLe32(ns + 32, MUYU_QRTR_NEW_SERVER);
  wrLe32(ns + 36, MUYU_QMI_SVC_SNS_CLIENT);
  wrLe32(ns + 40, 1u);
  wrLe32(ns + 44, 2u);
  wrLe32(ns + 48, 0x1234u);
  CHECK(muyu_qrtr_ingest(&st, ns, sizeof(ns), &rx) == 0);
  const MuyuQrtrService *svc = muyu_qrtr_find_server(&st, MUYU_QMI_SVC_SNS_CLIENT);
  CHECK(svc != nullptr && svc->node == 2u && svc->port == 0x1234u);

  // Data packet with confirm_rx=1 requests RESUME_TX
  const uint8_t payload[5] = {1, 2, 3, 4, 5};
  n = muyu_qrtr_build_data(pkt, sizeof(pkt), 2u, 0x1234u, 1u, 0x4001u, 1u, payload, sizeof(payload));
  CHECK(n == MUYU_QRTR_HDR_BYTES + 8u); // padded to 4-byte boundary
  CHECK(muyu_qrtr_ingest(&st, pkt, n, &rx) == 0);
  CHECK(rx.need_resume_tx == 1u && rx.payload_len == 5u && memcmp(rx.payload, payload, 5) == 0);

  // RESUME_TX packet builds cleanly
  CHECK(muyu_qrtr_build_resume_tx(pkt, sizeof(pkt), 1u, 2u, 2u, 0x1234u) ==
        MUYU_QRTR_HDR_BYTES + MUYU_QRTR_CTRL_BYTES);

  // Null out pointer guard
  CHECK(muyu_qrtr_build_data(nullptr, 64u, 1u, 1u, 2u, 2u, 0u, payload, 5u) == 0u);

  // Malformed short packet & wrong version rejected
  CHECK(muyu_qrtr_ingest(&st, pkt, 10u, &rx) != 0);
  pkt[0] = 99u;
  CHECK(muyu_qrtr_ingest(&st, pkt, MUYU_QRTR_HDR_BYTES, &rx) != 0);
  CHECK(st.rx_bad == 2u);
}

static void testQmiAndProtobuf() {
  uint8_t msg[32] = {};
  const uint32_t hdr = muyu_qmi_build_hdr(msg, sizeof(msg), MUYU_QMI_REQ, 7u, MUYU_QMI_SNS_CLIENT_REQ, 6u);
  CHECK(hdr == MUYU_QMI_HDR_BYTES);
  msg[7] = 0x01; // TLV type 1
  msg[8] = 0x03; msg[9] = 0x00; // len 3
  msg[10] = 'a'; msg[11] = 'b'; msg[12] = 'c';

  MuyuQmiMsg q;
  CHECK(muyu_qmi_parse(msg, hdr + 6u, &q) == 0);
  CHECK(q.type == MUYU_QMI_REQ && q.txn == 7u && q.msg_id == MUYU_QMI_SNS_CLIENT_REQ);
  uint32_t tlvLen = 0;
  const uint8_t *tlv = muyu_qmi_find_tlv(&q, 0x01, &tlvLen);
  CHECK(tlv != nullptr && tlvLen == 3u && memcmp(tlv, "abc", 3) == 0);
  CHECK(muyu_qmi_find_tlv(&q, 0x99, &tlvLen) == nullptr);

  // Protobuf round-trip
  uint8_t pb[64] = {};
  MuyuPbWriter w = {pb, sizeof(pb), 0, 0};
  const uint8_t inner[3] = {0x11, 0x22, 0x33};
  muyu_pb_write_bytes(&w, 1u, inner, sizeof(inner));
  muyu_pb_write_tag(&w, 2u, 0u);
  muyu_pb_write_varint(&w, 300u);
  CHECK(!w.overflow);

  MuyuPbReader r = {pb, w.pos, 0};
  uint32_t f = 0, wt = 0, blen = 0;
  const uint8_t *bp = nullptr;
  CHECK(muyu_pb_read_tag(&r, &f, &wt) == 0 && f == 1u && wt == 2u);
  CHECK(muyu_pb_read_bytes(&r, &bp, &blen) == 0 && blen == 3u && memcmp(bp, inner, 3) == 0);
  CHECK(muyu_pb_read_tag(&r, &f, &wt) == 0 && f == 2u && wt == 0u);
  uint64_t v = 0;
  CHECK(muyu_pb_read_varint(&r, &v) == 0 && v == 300u);
}

static void testOrientAndAlsAndGuard() {
  MuyuOrientFilter of;
  muyu_orient_init(&of, 300u);
  CHECK(of.current == MUYU_ORIENT_NONE);
  // First sample starts dwell, does not flip immediately
  CHECK(!muyu_orient_update(&of, 0, 980, 100, 1000u, 0));
  CHECK(!muyu_orient_update(&of, 0, 980, 100, 1200u, 0));
  CHECK(muyu_orient_update(&of, 0, 980, 100, 1300u, 0));
  CHECK(of.current == MUYU_ORIENT_TOP);

  // Rotate to RIGHT-UP (ax=+980)
  CHECK(!muyu_orient_update(&of, 980, 0, 50, 2000u, 0));
  CHECK(muyu_orient_update(&of, 980, 0, 50, 2350u, 0));
  CHECK(of.current == MUYU_ORIENT_RIGHT);

  // Flat pose
  CHECK(!muyu_orient_update(&of, 50, 50, 990, 3000u, 0));
  CHECK(muyu_orient_update(&of, 50, 50, 990, 3350u, 0));
  CHECK(of.current == MUYU_ORIENT_FLAT);

  // Keyboard cover locks to TOP immediately
  CHECK(muyu_orient_update(&of, 980, 0, 0, 4000u, 1));
  CHECK(of.current == MUYU_ORIENT_TOP && of.cover_locked == 1u);

  // INT32_MIN regression test (must not trigger UBSan signed integer overflow)
  muyu_orient_init(&of, 0u);
  CHECK(!muyu_orient_update(&of, 0, INT32_MIN, 0, 1000u, 0));
  CHECK(muyu_orient_update(&of, 0, INT32_MIN, 0, 1000u, 0));
  CHECK(of.current == MUYU_ORIENT_BOTTOM);
  CHECK(!muyu_orient_update(&of, INT32_MIN, 0, 0, 2000u, 0));
  CHECK(muyu_orient_update(&of, INT32_MIN, 0, 0, 2000u, 0));
  CHECK(of.current == MUYU_ORIENT_LEFT);
  CHECK(!muyu_orient_update(&of, 0, 0, INT32_MIN, 3000u, 0));
  CHECK(muyu_orient_update(&of, 0, 0, INT32_MIN, 3000u, 0));
  CHECK(of.current == MUYU_ORIENT_FLAT);

  // ALS curve + hysteresis + 0-lux darkness + fault latch
  MuyuAlsFilter af;
  muyu_als_init(&af);
  CHECK(muyu_als_curve_permille(0u) == 80u);
  CHECK(muyu_als_curve_permille(5000u) == 1000u);
  CHECK(muyu_als_curve_permille(99999u) == 1000u);
  CHECK(muyu_als_update(&af, 0u) == 1 && af.last_target == 80 && af.valid == 1u);
  // Small change within hysteresis deadband (30 permille) ignored
  CHECK(muyu_als_update(&af, 2u) == 0 && af.last_target == 80);
  // Larger change moves target
  CHECK(muyu_als_update(&af, 200u) == 1 && af.last_target == 450);
  // Fault latch blocks further updates
  muyu_als_latch_fault(&af);
  CHECK(af.fault_latched == 1u && af.last_target == -1 && muyu_als_update(&af, 1000u) == 0);

  // Fail-closed guard
  MuyuSensorGuard g;
  muyu_guard_init(&g, 3u);
  CHECK(muyu_guard_allow(&g) == 1);
  muyu_guard_result(&g, 0);
  muyu_guard_result(&g, 0);
  muyu_guard_result(&g, 1); // reset strikes
  CHECK(muyu_guard_allow(&g) == 1);
  muyu_guard_result(&g, 0);
  muyu_guard_result(&g, 0);
  muyu_guard_result(&g, 0);
  CHECK(muyu_guard_allow(&g) == 0 && g.tripped == 1u);
}

static void testAlsDiagFormat() {
  MuyuAlsDiagSnapshot snap;
  memset(&snap, 0, sizeof(snap));
  snap.als[0] = 1;
  snap.als[8] = 123456;
  strcpy(snap.qrtr_text, "svc400@2:4097");
  snap.fastrpc[2] = 12;
  snap.fastrpc[15] = 1;

  char buf[1024];
  const size_t n = muyu_als_diag_format(&snap, buf, sizeof(buf));
  CHECK(n > 0 && n < sizeof(buf));
  CHECK(strstr(buf, "als: m=1 ") != nullptr);
  CHECK(strstr(buf, "mlux=123456") != nullptr);
  CHECK(strstr(buf, "qrtr: st=0 ") != nullptr);
  CHECK(strstr(buf, "qrtr-svc: svc400@2:4097\n") != nullptr);
  CHECK(strstr(buf, "tftp: att=0 ") != nullptr);
  CHECK(strstr(buf, "fastrpc: st=0 rv=0 cb=12 ") != nullptr);
  CHECK(strstr(buf, "ro=1\n") != nullptr);

  // Small buffer truncation safety
  char tiny[16];
  const size_t tn = muyu_als_diag_format(&snap, tiny, sizeof(tiny));
  CHECK(tn == sizeof(tiny) - 1 && tiny[sizeof(tiny) - 1] == '\0');
}

static void testQshAlsAndAccelAndHidAndS2idle() {
  // 1. QSH Protobuf wire bounds & round-trip.
  uint8_t pb[256] = {};
  QshSuid alsSuid = {0x1122334455667788ULL, 0x99aabbccddeeff00ULL};
  QshSuid accSuid = {0x0102030405060708ULL, 0x1112131415161718ULL};

  size_t n = qsh_pb_encode_suid_lookup(pb, sizeof(pb), "ambient_light", QSH_CLIENT_PROC_SSC);
  CHECK(n > 0u);
  uint8_t qmi[384] = {};
  size_t qlen = qsh_qmi_encode_sns_req(qmi, sizeof(qmi), 1u, pb, static_cast<uint16_t>(n));
  CHECK(qlen > 7u && qmi[0] == QSH_QMI_TYPE_REQ);

  // Verify on_change_enable & client_disable (s2idle) & accel 5Hz cfg encode cleanly.
  CHECK(qsh_pb_encode_on_change_enable(pb, sizeof(pb), alsSuid, QSH_CLIENT_PROC_SSC) > 0u);
  CHECK(qsh_pb_encode_client_disable(pb, sizeof(pb), alsSuid, QSH_CLIENT_PROC_SSC) > 0u);
  CHECK(qsh_pb_encode_sensor_cfg(pb, sizeof(pb), accSuid, QSH_ACCEL_5HZ_F32_BITS, QSH_CLIENT_PROC_SSC) > 0u);

  // The fixed SUID (20 bytes) and message ID (5 bytes) precede suspend_config.
  // Field 1 is the client processor. Field 2 must always request NO_WAKEUP.
  for (uint32_t proc = 0; proc <= 1; ++proc) {
    const uint8_t config[] = {0x1a, 4, 8, static_cast<uint8_t>(proc), 16, 1};
    auto verify = [&](size_t bytes) {
      CHECK(bytes >= 25 + sizeof(config) && !memcmp(pb + 25, config, sizeof(config)));
    };
    verify(qsh_pb_encode_suid_lookup(pb, sizeof(pb), "ambient_light", proc));
    verify(qsh_pb_encode_on_change_enable(pb, sizeof(pb), alsSuid, proc));
    verify(qsh_pb_encode_client_disable(pb, sizeof(pb), alsSuid, proc));
    verify(qsh_pb_encode_sensor_cfg(pb, sizeof(pb), accSuid, QSH_ACCEL_5HZ_F32_BITS, proc));
  }

  // Tiny buffer rejected cleanly (no overflow).
  CHECK(qsh_pb_encode_suid_lookup(pb, 4u, "ambient_light", QSH_CLIENT_PROC_SSC) == 0u);

  // Truncated/bad-wire protobuf rejected.
  qshpb_reader badr;
  uint8_t badBytes[2] = {0x0b, 0x00}; // field 1, SGROUP (disallowed)
  qshpb_reader_init(&badr, badBytes, sizeof(badBytes));
  uint32_t bf = 0, bw = 0;
  CHECK(qshpb_next_field(&badr, &bf, &bw) == QSHPB_E_GROUP);

  // 2. IEEE-754 binary32 -> 32-bit HBM u32 + millilux (integer-only, zero FP).
  uint32_t uval = 999u;
  CHECK(qsh_f32_bits_to_u32(0x00000000u, &uval) == 1 && uval == 0u);               // +0.0
  CHECK(qsh_f32_bits_to_u32(0x3f000000u, &uval) == 1 && uval == 1u);               // 0.5 -> 1
  CHECK(qsh_f32_bits_to_u32(0x41480000u, &uval) == 1 && uval == 13u);              // 12.5 -> 13
  CHECK(qsh_f32_bits_to_u32(0x48435000u, &uval) == 1 && uval == 200000u);          // 200k HBM lux preserved!
  CHECK(qsh_f32_bits_to_u32(0x49b71b00u, &uval) == 1 && uval == 1500000u);         // 1.5M raw ADC / HBM preserved!
  CHECK(qsh_f32_bits_to_u32(0x4f000000u, &uval) == 1 && uval == QSH_ALS_MAX_VALUE);// 2^31 -> 0x7fffffff
  CHECK(qsh_f32_bits_to_u32(0xbf800000u, &uval) == 0);                             // -1.0 rejected
  CHECK(qsh_f32_bits_to_u32(0x7fc00000u, &uval) == 0);                             // NaN rejected
  CHECK(qsh_f32_bits_to_u32(0x7f800000u, &uval) == 0);                             // +Inf rejected

  uint32_t mlux = 999u;
  CHECK(qsh_f32_bits_to_millilux(0x00000000u, &mlux) == 1 && mlux == 0u);          // +0.0
  CHECK(qsh_f32_bits_to_millilux(0x41480000u, &mlux) == 1 && mlux == 12500u);      // 12.5 lux
  CHECK(qsh_f32_bits_to_millilux(0x48435000u, &mlux) == 1 && mlux == 200000000u);  // 200k lux preserved (no 100k cap)
  CHECK(qsh_f32_bits_to_millilux(0x4b000000u, &mlux) == 1 && mlux == QSH_ALS_MAX_MILLILUX); // 8.38M lux clamps to u32 ceiling
  CHECK(qsh_f32_bits_to_millilux(0xbf800000u, &mlux) == 0);                        // -1.0 rejected
  CHECK(qsh_f32_bits_to_millilux(0x7fc00000u, &mlux) == 0);                        // NaN rejected
  CHECK(qsh_f32_bits_to_millilux(0x7f800000u, &mlux) == 0);                        // +Inf rejected

  // 3. IEEE-754 binary32 -> signed mg (accel) feeding SensorsCore orientation filter.
  int32_t mg = 0;
  CHECK(qsh_f32_bits_to_mg(0x00000000u, &mg) == 1 && mg == 0);
  CHECK(qsh_f32_bits_to_mg(0x411ce80au, &mg) == 1 && mg >= 995 && mg <= 1005);     // +9.80665 m/s^2 ~= +1000 mg
  CHECK(qsh_f32_bits_to_mg(0xc11ce80au, &mg) == 1 && mg <= -995 && mg >= -1005);   // -9.80665 m/s^2 ~= -1000 mg
  CHECK(qsh_f32_bits_to_mg(0x7fc00000u, &mg) == 0);                                // NaN rejected
  CHECK(qsh_f32_bits_to_mg(0xff800000u, &mg) == 0);                                // -Inf rejected
  CHECK(qsh_f32_bits_to_mg(0x461c4000u, &mg) == 1 && mg == QSH_ACCEL_MAX_ABS_MG);  // 10000 m/s^2 clamps to +16g

  // Build synthetic QSH accel indication (3 floats: 0, +9.81, 0) wrapped in QMI IND 0x0021.
  uint8_t dataPay[32] = {};
  qshpb_writer dw;
  qshpb_writer_init(&dw, dataPay, sizeof(dataPay));
  uint8_t floats[12] = {};
  wrLe32(floats + 0, 0x00000000u);
  wrLe32(floats + 4, 0x411ce80au);
  wrLe32(floats + 8, 0x00000000u);
  qshpb_put_bytes(&dw, 1u, floats, sizeof(floats));
  qshpb_put_uint64(&dw, 2u, 3u);
  CHECK(dw.err == QSHPB_OK);

  uint8_t indPb[128] = {};
  qshpb_writer iw;
  qshpb_writer_init(&iw, indPb, sizeof(indPb));
  size_t m1 = 0, m2 = 0;
  qshpb_submsg_begin(&iw, 1u, &m1);
  qshpb_put_fixed64(&iw, 1u, accSuid.low);
  qshpb_put_fixed64(&iw, 2u, accSuid.high);
  qshpb_submsg_end(&iw, m1);
  qshpb_submsg_begin(&iw, 2u, &m2);
  qshpb_put_fixed32(&iw, 1u, QSH_MSGID_STD_SENSOR_EVENT);
  qshpb_put_bytes(&iw, 3u, dataPay, dw.pos);
  qshpb_submsg_end(&iw, m2);
  CHECK(iw.err == QSHPB_OK);

  uint8_t indQmi[160] = {};
  uint16_t tlvValLen = static_cast<uint16_t>(2u + iw.pos);
  uint16_t msgLen = static_cast<uint16_t>(3u + tlvValLen);
  indQmi[0] = QSH_QMI_TYPE_IND;
  indQmi[1] = 1u; indQmi[2] = 0u;
  indQmi[3] = static_cast<uint8_t>(QSH_SNS_CLIENT_REPORT_IND);
  indQmi[4] = static_cast<uint8_t>(QSH_SNS_CLIENT_REPORT_IND >> 8);
  indQmi[5] = static_cast<uint8_t>(msgLen);
  indQmi[6] = static_cast<uint8_t>(msgLen >> 8);
  indQmi[7] = 0x02u;
  indQmi[8] = static_cast<uint8_t>(tlvValLen);
  indQmi[9] = static_cast<uint8_t>(tlvValLen >> 8);
  indQmi[10] = static_cast<uint8_t>(iw.pos);
  indQmi[11] = static_cast<uint8_t>(iw.pos >> 8);
  memcpy(indQmi + 12, indPb, iw.pos);

  const uint8_t *extracted = nullptr;
  size_t extractedLen = 0u;
  CHECK(qsh_qmi_extract_ind_pb(indQmi, 7u + msgLen, nullptr, &extracted, &extractedLen) == 0);
  QshEventParsed ev;
  CHECK(qsh_pb_parse_client_event(extracted, extractedLen, &ev) == 0);
  CHECK(ev.has_sensor_data && ev.data_count == 3u && qsh_suid_eq(ev.src_suid, accSuid));
  int32_t ax = 0, ay = 0, az = 0;
  CHECK(qsh_f32_bits_to_mg(ev.data_bits[0], &ax) &&
        qsh_f32_bits_to_mg(ev.data_bits[1], &ay) &&
        qsh_f32_bits_to_mg(ev.data_bits[2], &az));
  MuyuOrientFilter of;
  muyu_orient_init(&of, 300u);
  CHECK(!muyu_orient_update(&of, ax, ay, az, 1000u, 0));
  CHECK(muyu_orient_update(&of, ax, ay, az, 1300u, 0));
  CHECK(of.current == MUYU_ORIENT_TOP);

  // 4. AppleVendor 0xFF00 / 0x04 CoreBrightness ALS properties, channels, 32-bit HBM lux, wake replay & UUID.
  CHECK(MUYU_ALS_HID_USAGE_PAGE_APPLE_VENDOR == 0xff00u);
  CHECK(MUYU_ALS_HID_USAGE_ALS == 0x0004u);
  CHECK(MUYU_ALS_HID_EVENT_TYPE_ALS == 12u);
  CHECK(MUYU_ALS_HID_SENSOR_TYPE == 8u);
  CHECK(MUYU_ALS_HID_LOCATION_FRONT == 0x0101u);
  CHECK(MUYU_ALS_HID_PLACEMENT_FRONT == 1u);
  CHECK(MUYU_ALS_HID_ORIENTATION_NORTH == 1u);
  CHECK(MUYU_ALS_HID_FAST_INTEGRATION_US == 100000u);
  CHECK(MUYU_ALS_HID_SUPER_FAST_INTEGRATION_US == 99000u);
  CHECK(MUYU_ALS_HID_SLOW_INTEGRATION_US == 250000u);
  CHECK(MUYU_ALS_HID_SENSOR_PROP_REPORT_INT == 1u);
  CHECK(MUYU_ALS_HID_MAX_VALUE == 0x7fffffffu);
  CHECK(MUYU_ALS_HID_MAX_LUX == 0x7fffffffu);

  CHECK(muyu_als_clamp_value(250000u) == 250000u);
  CHECK(muyu_als_clamp_value(0xffffffffu) == 0x7fffffffu);
  CHECK(muyu_als_mlux_to_lux(12499u) == 12u);
  CHECK(muyu_als_mlux_to_lux(12500u) == 13u);
  CHECK(muyu_als_mlux_to_lux(200000000u) == 200000u); // full HBM lux preserved
  CHECK(muyu_als_lux_to_mlux(200000u) == 200000000u);
  CHECK(muyu_als_lux_to_mlux(0x7fffffffu) == 4294967000u);
  CHECK(muyu_als_clamp_report_interval_us(0u) == MUYU_ALS_HID_DEFAULT_INTERVAL_US);
  CHECK(muyu_als_clamp_report_interval_us(1000u) == MUYU_ALS_HID_MIN_INTERVAL_US);
  CHECK(muyu_als_clamp_report_interval_us(99999999u) == MUYU_ALS_HID_MAX_INTERVAL_US);

  // ch0 = raw_adc when present, else calibrated lux; ch1..ch3 = 0; 32-bit clamp enforced.
  MuyuAlsChannels ch{};
  muyu_als_derive_channels(500u, 81920u, &ch);
  CHECK(ch.ch0 == 81920u && ch.ch1 == 0u && ch.ch2 == 0u && ch.ch3 == 0u);
  muyu_als_derive_channels(250000u, 0u, &ch);
  CHECK(ch.ch0 == 250000u && ch.ch1 == 0u && ch.ch2 == 0u && ch.ch3 == 0u);
  muyu_als_derive_channels(0u, 0u, &ch);
  CHECK(ch.ch0 == 0u && ch.ch1 == 0u && ch.ch2 == 0u && ch.ch3 == 0u);
  muyu_als_derive_channels(100u, 0x90000000u, &ch);
  CHECK(ch.ch0 == 0x7fffffffu && ch.ch1 == 0u && ch.ch2 == 0u && ch.ch3 == 0u);

  // copyMatchingEvent predicate.
  CHECK(muyu_als_matching_accepts(0, 0u) == 1);
  CHECK(muyu_als_matching_accepts(1, 12u) == 1);
  CHECK(muyu_als_matching_accepts(1, 11u) == 0);

  MuyuAlsHidFilter hf;
  muyu_als_hid_filter_init(&hf, 250000u);
  CHECK(muyu_als_hid_filter_accept(&hf, 100u, 1000u) == 1); // first sample
  CHECK(muyu_als_hid_filter_accept(&hf, 100u, 1100u) == 0); // flat within interval
  CHECK(muyu_als_hid_filter_accept(&hf, 100u, 1500u) == 0); // flat after interval: no periodic spam
  CHECK(muyu_als_hid_filter_defer_ms(&hf, 100u, 0, 0u, 1100u) == 0u);
  CHECK(muyu_als_hid_filter_accept_ex(&hf, 100u, 1100u, 1) == 1); // wake replay forces dispatch
  // Lux deadband: at 100 lux, threshold is max(2, 100/20) = 5 lux.
  CHECK(muyu_als_hid_filter_accept(&hf, 104u, 1500u) == 0); // +4 lux < 5% deadband even after interval
  CHECK(muyu_als_hid_filter_defer_ms(&hf, 104u, 0, 0u, 1200u) == 0u);
  CHECK(muyu_als_hid_filter_accept(&hf, 105u, 1200u) == 0); // +5 lux exceeds deadband, rate-limited within 250 ms
  CHECK(muyu_als_hid_filter_defer_ms(&hf, 105u, 0, 0u, 1200u) == 150u); // 1100 + 250 - 1200 = 150 ms
  CHECK(muyu_als_hid_filter_accept(&hf, 105u, 1350u) == 1 && hf.last_lux == 105u); // accepted at 250 ms
  CHECK(muyu_als_hid_filter_accept(&hf, 250000u, 1400u) == 0); // HBM jump rate-limited within 250 ms
  CHECK(muyu_als_hid_filter_defer_ms(&hf, 250000u, 0, 0u, 1400u) == 200u);
  CHECK(muyu_als_hid_filter_accept(&hf, 250000u, 1600u) == 1 && hf.last_lux == 250000u); // 32-bit HBM lux
  CHECK(muyu_als_hid_filter_accept(&hf, 250000u, 5000u) == 0); // flat HBM does not re-dispatch periodically
  // Low-lux minimum deadband = 2 lux (suppresses 0 <-> 1 dark-room flicker).
  CHECK(muyu_als_hid_filter_accept(&hf, 0u, 5250u) == 1 && hf.last_lux == 0u);
  CHECK(muyu_als_hid_filter_accept(&hf, 1u, 6000u) == 0);
  CHECK(muyu_als_hid_filter_accept(&hf, 2u, 6000u) == 1 && hf.last_lux == 2u);
  // s2idle suspend suppresses dispatch (including force_replay) and defer; resume forces next sample through.
  muyu_als_hid_filter_set_suspended(&hf, 1);
  CHECK(muyu_als_hid_filter_accept_ex(&hf, 200u, 7000u, 1) == 0);
  CHECK(muyu_als_hid_filter_defer_ms(&hf, 200u, 0, 0u, 7000u) == 0u);
  muyu_als_hid_filter_set_suspended(&hf, 0);
  CHECK(muyu_als_hid_filter_accept(&hf, 2u, 7001u) == 1);

  char uuid[37] = {};
  muyu_als_format_container_uuid(0x0123456789abcdefULL, uuid);
  CHECK(strlen(uuid) == 36u && uuid[8] == '-' && uuid[13] == '-' && uuid[14] == '5' && uuid[18] == '-' && uuid[23] == '-');
  char uuid2[37] = {};
  muyu_als_format_container_uuid(0x0123456789abcdefULL, uuid2);
  CHECK(strcmp(uuid, uuid2) == 0);
}

static void testAutoStreamLifecycleAndSleepDrain() {
  MuyuStreamConfig cfg;
  muyu_stream_defaults(&cfg);
  CHECK(cfg.response_ms == 2000u && cfg.first_event_ms == 3000u && cfg.rearms == 2u);
  CHECK(cfg.retry_first_ms == 1000u && cfg.retry_max_ms == 32000u);

  // 1. Nested off/on ("latest wish wins") + FIRST sample before QMI enable response.
  MuyuAutoStream s;
  muyu_stream_init(&s, &cfg);
  CHECK(muyu_stream_is_idle(&s) == 1);
  CHECK(muyu_stream_action(&s, 1000u) == MUYU_STREAM_ACT_NONE);

  muyu_stream_want(&s, 1, 1000u);
  CHECK(muyu_stream_action(&s, 1000u) == MUYU_STREAM_ACT_ENABLE);
  muyu_stream_sent(&s, MUYU_STREAM_ACT_ENABLE, 11u, 1000u);
  CHECK(s.state == MUYU_STREAM_ENABLING && s.sessions == 1u);
  CHECK(muyu_stream_is_idle(&s) == 0);

  // Nested close -> open while ENABLE is still in flight: no disable sent, latest wish wins.
  muyu_stream_want(&s, 0, 1010u);
  CHECK(muyu_stream_action(&s, 1010u) == MUYU_STREAM_ACT_NONE);
  CHECK(muyu_stream_event(&s, 1015u) == MUYU_STREAM_EV_DROP); // dropped while want == 0
  muyu_stream_want(&s, 1, 1020u);
  CHECK(muyu_stream_action(&s, 1020u) == MUYU_STREAM_ACT_NONE);

  // First sample arriving BEFORE QMI ENABLE response is marked FIRST and not dropped!
  CHECK(muyu_stream_event(&s, 1050u) == MUYU_STREAM_EV_FIRST);
  CHECK(muyu_stream_event(&s, 1060u) == MUYU_STREAM_EV_USE);
  // Wrong txn ignored; matching txn transitions to ON with watchdog already satisfied.
  CHECK(muyu_stream_response_txn(&s, 99u, 1, 1100u) == 0);
  CHECK(muyu_stream_response_txn(&s, 11u, 1, 1100u) == 1);
  CHECK(s.state == MUYU_STREAM_ON && s.waiting == 0);
  CHECK(muyu_stream_deadline(&s, 1100u) == 0u); // settled -> zero idle wakeups!

  // 2. 3 s first-event watchdog with bounded disable->enable re-arms (2 re-arms, then silent).
  muyu_stream_init(&s, &cfg);
  muyu_stream_want(&s, 1, 10000u);
  muyu_stream_sent(&s, MUYU_STREAM_ACT_ENABLE, 1u, 10000u);
  CHECK(muyu_stream_response_txn(&s, 1u, 1, 10050u) == 1);
  CHECK(s.state == MUYU_STREAM_ON && s.waiting == 1);
  CHECK(muyu_stream_deadline(&s, 10050u) == 13050u);

  // Before 3 s: no rearm
  muyu_stream_tick(&s, 13049u);
  CHECK(s.rearm == 0 && s.rearmed == 0u);
  // At 3 s: rearm #1 triggers DISABLE -> ENABLE
  muyu_stream_tick(&s, 13050u);
  CHECK(s.rearm == 1 && s.rearmed == 1u && s.rearms_left == 1u);
  CHECK(muyu_stream_action(&s, 13050u) == MUYU_STREAM_ACT_DISABLE);
  muyu_stream_sent(&s, MUYU_STREAM_ACT_DISABLE, 2u, 13050u);
  CHECK(muyu_stream_event(&s, 13060u) == MUYU_STREAM_EV_DROP); // dropped while disabling
  CHECK(muyu_stream_response_txn(&s, 2u, 1, 13100u) == 1);
  CHECK(s.state == MUYU_STREAM_OFF && muyu_stream_action(&s, 13100u) == MUYU_STREAM_ACT_ENABLE);
  muyu_stream_sent(&s, MUYU_STREAM_ACT_ENABLE, 3u, 13100u);
  CHECK(muyu_stream_response_txn(&s, 3u, 1, 13150u) == 1);
  CHECK(s.sessions == 2u && s.waiting == 1);

  // Rearm #2 at 16150
  muyu_stream_tick(&s, 16150u);
  CHECK(s.rearm == 1 && s.rearmed == 2u && s.rearms_left == 0u);
  muyu_stream_sent(&s, MUYU_STREAM_ACT_DISABLE, 4u, 16150u);
  CHECK(muyu_stream_response_txn(&s, 4u, 1, 16200u) == 1);
  muyu_stream_sent(&s, MUYU_STREAM_ACT_ENABLE, 5u, 16200u);
  CHECK(muyu_stream_response_txn(&s, 5u, 1, 16250u) == 1);
  // After exhausting rearms: stays quietly ON (silent == 1, no further rearm)
  muyu_stream_tick(&s, 19250u);
  CHECK(s.rearm == 0 && s.silent == 1u && s.state == MUYU_STREAM_ON);
  CHECK(muyu_stream_action(&s, 19250u) == MUYU_STREAM_ACT_NONE);
  CHECK(muyu_stream_deadline(&s, 19250u) == 0u);

  // 3. 2 s response timeout + late response ignored + dirty DISABLE before fresh ENABLE + backoff 1s..32s.
  muyu_stream_init(&s, &cfg);
  muyu_stream_want(&s, 1, 20000u);
  muyu_stream_sent(&s, MUYU_STREAM_ACT_ENABLE, 21u, 20000u);
  muyu_stream_tick(&s, 21999u);
  CHECK(s.timeouts == 0u && s.outstanding == MUYU_STREAM_ACT_ENABLE);
  muyu_stream_tick(&s, 22000u);
  CHECK(s.timeouts == 1u && s.dirty == 1 && s.state == MUYU_STREAM_OFF);
  CHECK(s.backoff_ms == 1000u && s.retry_at == 23000u);
  // Late response ignored
  CHECK(muyu_stream_response_txn(&s, 21u, 1, 22100u) == 0);
  CHECK(muyu_stream_action(&s, 22999u) == MUYU_STREAM_ACT_NONE);
  // After 1 s backoff: mandatory DISABLE goes out first because dirty == 1
  CHECK(muyu_stream_action(&s, 23000u) == MUYU_STREAM_ACT_DISABLE);
  muyu_stream_sent(&s, MUYU_STREAM_ACT_DISABLE, 22u, 23000u);
  CHECK(muyu_stream_response_txn(&s, 22u, 1, 23050u) == 1);
  CHECK(s.dirty == 0 && s.backoff_ms == 0u);
  CHECK(muyu_stream_action(&s, 23050u) == MUYU_STREAM_ACT_ENABLE);

  // 4. QMI Error 130 dirty-state exponential backoff (1s -> 2s -> 4s -> 8s -> 16s -> 32s -> 32s).
  muyu_stream_init(&s, &cfg);
  muyu_stream_want(&s, 1, 30000u);
  muyu_stream_sent(&s, MUYU_STREAM_ACT_ENABLE, 30u, 30000u);
  // Error 130 arrives while ENABLE is still in flight: ENABLE stays out, response ok keeps backoff!
  muyu_stream_error(&s, 30100u);
  CHECK(s.dirty == 1 && s.backoff_ms == 1000u && s.retry_at == 31100u);
  CHECK(muyu_stream_event(&s, 30110u) == MUYU_STREAM_EV_DROP); // dirty drops samples
  CHECK(muyu_stream_response_txn(&s, 30u, 1, 30150u) == 1);
  CHECK(s.dirty == 1 && s.backoff_ms == 1000u && s.retry_at == 31100u); // backoff preserved!
  CHECK(muyu_stream_action(&s, 31099u) == MUYU_STREAM_ACT_NONE);
  CHECK(muyu_stream_action(&s, 31100u) == MUYU_STREAM_ACT_DISABLE);

  // Verify exponential doubling caps at 32000 ms
  uint64_t t = 40000u;
  const uint32_t expected[] = {2000u, 4000u, 8000u, 16000u, 32000u, 32000u};
  for (unsigned k = 0; k < 6u; ++k) {
    muyu_stream_error(&s, t);
    CHECK(s.backoff_ms == expected[k]);
    t += 100u;
  }

  // Verify QSH Error 130 protobuf parser + QMI RESP parser
  uint8_t errPay[8] = {0x08, 0x05}; // field 1 varint = 5 (SNS_STD_ERROR_FAILED)
  QshSuid alsSuid = {0x1122334455667788ULL, 0x99aabbccddeeff00ULL};
  uint8_t errPb[64] = {};
  qshpb_writer ew;
  qshpb_writer_init(&ew, errPb, sizeof(errPb));
  size_t em1 = 0, em2 = 0;
  qshpb_submsg_begin(&ew, 1u, &em1);
  qshpb_put_fixed64(&ew, 1u, alsSuid.low);
  qshpb_put_fixed64(&ew, 2u, alsSuid.high);
  qshpb_submsg_end(&ew, em1);
  qshpb_submsg_begin(&ew, 2u, &em2);
  qshpb_put_fixed32(&ew, 1u, QSH_MSGID_STD_ERROR_EVENT);
  qshpb_put_bytes(&ew, 3u, errPay, 2u);
  qshpb_submsg_end(&ew, em2);
  CHECK(ew.err == QSHPB_OK);
  QshEventParsed pev;
  CHECK(qsh_pb_parse_client_event(errPb, ew.pos, &pev) == 0);
  CHECK(pev.has_error_event == 1 && pev.error_code == 5u && qsh_suid_eq(pev.src_suid, alsSuid));

  // Synthetic QMI RESP OK and RESP ERR
  uint8_t respOk[14] = {
      QSH_QMI_TYPE_RESP, 0x34, 0x12, 0x20, 0x00, 0x07, 0x00,
      0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00
  };
  uint16_t rtxn = 0u;
  int rok = 0;
  uint32_t rerr = 99u;
  CHECK(qsh_qmi_parse_sns_resp(respOk, sizeof(respOk), &rtxn, &rok, &rerr) == 0);
  CHECK(rtxn == 0x1234u && rok == 1 && rerr == 0u);
  respOk[10] = 0x01; // QMI_RESULT_FAILURE
  respOk[12] = 0x03; // QMI_ERR_INTERNAL
  CHECK(qsh_qmi_parse_sns_resp(respOk, sizeof(respOk), &rtxn, &rok, &rerr) == 0);
  CHECK(rtxn == 0x1234u && rok == 0 && rerr == 0x00010003u);

  // 5. Synchronous sleep drain: active ON + in-flight ENABLING streams drain cleanly,
  // and unresponsive stream hits force_off after kSleepWaitMs.
  MuyuAutoStream als, acc;
  muyu_stream_init(&als, &cfg);
  muyu_stream_init(&acc, &cfg);
  muyu_stream_want(&als, 1, 50000u);
  muyu_stream_sent(&als, MUYU_STREAM_ACT_ENABLE, 50u, 50000u);
  CHECK(muyu_stream_response_txn(&als, 50u, 1, 50010u) == 1);
  CHECK(muyu_stream_event(&als, 50020u) == MUYU_STREAM_EV_FIRST);
  // Accel has an ENABLE still in flight when sleep starts
  muyu_stream_want(&acc, 1, 50000u);
  muyu_stream_sent(&acc, MUYU_STREAM_ACT_ENABLE, 51u, 50000u);

  // Sleep begins at 50100 ms
  muyu_stream_want(&als, 0, 50100u);
  muyu_stream_want(&acc, 0, 50100u);
  CHECK(!muyu_stream_is_idle(&als) && !muyu_stream_is_idle(&acc));
  // ALS immediately emits DISABLE; Accel waits for its in-flight ENABLE answer first
  CHECK(muyu_stream_action(&als, 50100u) == MUYU_STREAM_ACT_DISABLE);
  CHECK(muyu_stream_action(&acc, 50100u) == MUYU_STREAM_ACT_NONE);
  muyu_stream_sent(&als, MUYU_STREAM_ACT_DISABLE, 52u, 50100u);
  // Accel's ENABLE answer arrives at 50110 -> Accel immediately emits DISABLE
  CHECK(muyu_stream_response_txn(&acc, 51u, 1, 50110u) == 1);
  CHECK(muyu_stream_action(&acc, 50110u) == MUYU_STREAM_ACT_DISABLE);
  muyu_stream_sent(&acc, MUYU_STREAM_ACT_DISABLE, 53u, 50110u);
  // Both DISABLE responses arrive at 50120 -> both idle cleanly well within kSleepWaitMs!
  CHECK(muyu_stream_response_txn(&als, 52u, 1, 50120u) == 1);
  CHECK(muyu_stream_response_txn(&acc, 53u, 1, 50120u) == 1);
  CHECK(muyu_stream_is_idle(&als) == 1 && muyu_stream_is_idle(&acc) == 1);
  CHECK(als.disable_acks == 1u && acc.disable_acks == 1u);
  CHECK(!muyu_stream_response_txn(&acc, 53u, 1, 50121u) && acc.disable_acks == 1u);

  // Wake at 60000 ms -> fresh session emits FIRST sample flag!
  muyu_stream_want(&als, 1, 60000u);
  CHECK(muyu_stream_action(&als, 60000u) == MUYU_STREAM_ACT_ENABLE);
  muyu_stream_sent(&als, MUYU_STREAM_ACT_ENABLE, 54u, 60000u);
  CHECK(muyu_stream_response_txn(&als, 54u, 1, 60010u) == 1);
  CHECK(muyu_stream_event(&als, 60020u) == MUYU_STREAM_EV_FIRST);

  // Unresponsive sleep drain -> force_off cleans state
  muyu_stream_want(&als, 0, 61000u);
  muyu_stream_sent(&als, MUYU_STREAM_ACT_DISABLE, 55u, 61000u);
  CHECK(muyu_stream_is_idle(&als) == 0);
  muyu_stream_force_off(&als);
  CHECK(muyu_stream_is_idle(&als) == 1 && als.forced_off == 1u);
  CHECK(!muyu_stream_response_txn(&als, 55u, 1, 62000u) && als.disable_acks == 1u);
  muyu_stream_sent(&als, MUYU_STREAM_ACT_DISABLE, 56u, 63000u);
  CHECK(muyu_stream_response_txn(&als, 56u, 0, 63001u) && als.disable_acks == 1u);
  muyu_stream_init(&als, &cfg);
  CHECK(als.disable_acks == 0u);
}

static uint32_t floatToBits(float v) {
  uint32_t b = 0u;
  memcpy(&b, &v, sizeof(b));
  return b;
}

static void testSensorsColourPlanckianAndRgb() {
  // 1. CIE 015 Illuminant A (2856 K, 250 lux) cross-check (matching erhai 59fa96f7).
  double xyz[3] = {};
  sensors_colour_xyz(2856.0, 250.0, xyz);
  const double sumA = xyz[0] + xyz[1] + xyz[2];
  CHECK(xyz[1] == 250.0);
  CHECK(fabs(xyz[0] / sumA - 0.44757) < 5e-4);
  CHECK(fabs(xyz[1] / sumA - 0.40745) < 5e-4);

  // 2. Anchor temperatures: 2700 K, 4000 K, 6500 K, 10000 K + chromaticity & monotonicity.
  const double temps[4] = {2700.0, 4000.0, 6500.0, 10000.0};
  const double expX[4] = {0.4599, 0.3805, 0.3135, 0.2807};
  const double expY[4] = {0.4106, 0.3768, 0.3237, 0.2884};
  double prevCx = 1.0;
  double prevZx = 0.0;
  for (unsigned i = 0; i < 4u; ++i) {
    double cxyz[3] = {};
    double xy[2] = {};
    sensors_colour_xyz(temps[i], 400.0, cxyz);
    sensors_colour_xy(temps[i], xy);
    const double s = cxyz[0] + cxyz[1] + cxyz[2];
    const double cx = cxyz[0] / s;
    const double cy = cxyz[1] / s;
    CHECK(cxyz[1] == 400.0);
    CHECK(cxyz[0] > 0.0 && cxyz[2] > 0.0);
    CHECK(fabs(cx - xy[0]) < 1e-12 && fabs(cy - xy[1]) < 1e-12);
    CHECK(fabs(cx - expX[i]) < 2e-3 && fabs(cy - expY[i]) < 2e-3);
    CHECK(cx < prevCx);
    CHECK((cxyz[2] / cxyz[0]) > prevZx);
    prevCx = cx;
    prevZx = cxyz[2] / cxyz[0];
  }

  // 3. McCamy round-trip across 2000..8000 K (< 30 K, matching erhai 59fa96f7) and 10000 K.
  for (double kelvin = 2000.0; kelvin <= 8000.0; kelvin += 500.0) {
    sensors_colour_xyz(kelvin, 250.0, xyz);
    const double recovered = sensors_colour_xyz_to_cct(xyz[0], xyz[1], xyz[2]);
    CHECK(fabs(recovered - kelvin) < 30.0);
  }
  sensors_colour_xyz(10000.0, 250.0, xyz);
  CHECK(fabs(sensors_colour_xyz_to_cct(xyz[0], xyz[1], xyz[2]) - 10000.0) < 150.0);

  // 4. Boundary guards: clamping (<1000 K, >15000 K), NaN/Inf kelvin, 0/negative/NaN/Inf lux, NULL.
  double xyzLow[3] = {}, xyzMin[3] = {}, xyzHigh[3] = {}, xyzMax[3] = {};
  sensors_colour_xyz(100.0, 100.0, xyzLow);
  sensors_colour_xyz(1000.0, 100.0, xyzMin);
  CHECK(fabs(xyzLow[0] - xyzMin[0]) < 1e-12 && xyzLow[1] == 100.0 && fabs(xyzLow[2] - xyzMin[2]) < 1e-12);
  sensors_colour_xyz(-500.0, 100.0, xyzLow);
  CHECK(fabs(xyzLow[0] - xyzMin[0]) < 1e-12);

  sensors_colour_xyz(50000.0, 100.0, xyzHigh);
  sensors_colour_xyz(15000.0, 100.0, xyzMax);
  CHECK(fabs(xyzHigh[0] - xyzMax[0]) < 1e-12 && xyzHigh[1] == 100.0 && fabs(xyzHigh[2] - xyzMax[2]) < 1e-12);

  double xyzNanK[3] = {}, xyzDef[3] = {};
  sensors_colour_xyz(NAN, 120.0, xyzNanK);
  sensors_colour_xyz(SENSORS_COLOUR_CCT_DEFAULT_K, 120.0, xyzDef);
  CHECK(sensors_colour_is_finite(xyzNanK[0]) && xyzNanK[1] == 120.0 && sensors_colour_is_finite(xyzNanK[2]));
  CHECK(fabs(xyzNanK[0] - xyzDef[0]) < 1e-12 && fabs(xyzNanK[2] - xyzDef[2]) < 1e-12);

  double xyzZero[3] = {1.0, 2.0, 3.0};
  sensors_colour_xyz(6500.0, 0.0, xyzZero);
  CHECK(xyzZero[0] == 0.0 && xyzZero[1] == 0.0 && xyzZero[2] == 0.0);
  sensors_colour_xyz(6500.0, -50.0, xyzZero);
  CHECK(xyzZero[0] == 0.0 && xyzZero[1] == 0.0 && xyzZero[2] == 0.0);
  sensors_colour_xyz(6500.0, NAN, xyzZero);
  CHECK(xyzZero[0] == 0.0 && xyzZero[1] == 0.0 && xyzZero[2] == 0.0);
  sensors_colour_xyz(6500.0, INFINITY, xyzZero);
  CHECK(xyzZero[0] == 0.0 && xyzZero[1] == 0.0 && xyzZero[2] == 0.0);

  // NULL pointer safety (must not crash under ASan).
  sensors_colour_uv(6500.0, nullptr);
  sensors_colour_xy(6500.0, nullptr);
  sensors_colour_xyz(6500.0, 100.0, nullptr);
  sensors_colour_scale_xyz(nullptr, 100.0, xyzZero);
  sensors_colour_scale_xyz(xyzDef, 100.0, nullptr);

  // 5. Linear RGB -> CIE XYZ + McCamy CCT helper.
  double rgbXyz[3] = {};
  double cct = 0.0;
  // Equal linear sRGB (1, 1, 1) == D65 (~6504 K).
  CHECK(sensors_colour_rgb_to_xyz(1.0, 1.0, 1.0, 300.0, rgbXyz, &cct) == 1);
  CHECK(rgbXyz[1] == 300.0 && fabs(cct - 6504.0) < 25.0);
  const double d65Sum = rgbXyz[0] + rgbXyz[1] + rgbXyz[2];
  CHECK(fabs(rgbXyz[0] / d65Sum - 0.3127) < 1e-3 && fabs(rgbXyz[1] / d65Sum - 0.3290) < 1e-3);

  // Warm RGB (red-heavy) -> lower CCT, X > Z.
  CHECK(sensors_colour_rgb_to_xyz(1.0, 0.55, 0.20, 150.0, rgbXyz, &cct) == 1);
  CHECK(rgbXyz[1] == 150.0 && cct >= 2200.0 && cct <= 3800.0 && rgbXyz[0] > rgbXyz[2]);

  // Cool RGB (blue-heavy) -> higher CCT, Z > X.
  CHECK(sensors_colour_rgb_to_xyz(0.70, 0.85, 1.0, 500.0, rgbXyz, &cct) == 1);
  CHECK(rgbXyz[1] == 500.0 && cct >= 8000.0 && cct <= 13000.0 && rgbXyz[2] > rgbXyz[0]);

  // Invalid/degenerate RGB inputs rejected cleanly.
  CHECK(sensors_colour_rgb_to_xyz(0.0, 0.0, 0.0, 100.0, rgbXyz, &cct) == 0 && cct == 0.0);
  CHECK(sensors_colour_rgb_to_xyz(-1.0, 1.0, 1.0, 100.0, rgbXyz, &cct) == 0);
  CHECK(sensors_colour_rgb_to_xyz(NAN, 1.0, 1.0, 100.0, rgbXyz, &cct) == 0);
  CHECK(sensors_colour_rgb_to_xyz(INFINITY, 1.0, 1.0, 100.0, rgbXyz, &cct) == 0);
  CHECK(sensors_colour_rgb_to_xyz(0.0, 1.0, 0.0, 100.0, rgbXyz, &cct) == 0); // pure saturated green
  CHECK(sensors_colour_rgb_to_xyz(0.0, 0.0, 1.0, 100.0, rgbXyz, &cct) == 0); // pure saturated blue
}

static size_t buildQshSensorEventPb(uint8_t *out, size_t cap, QshSuid suid,
                                    const uint32_t *floats, size_t count, int packed) {
  uint8_t dataPay[128] = {};
  qshpb_writer dw;
  qshpb_writer_init(&dw, dataPay, sizeof(dataPay));
  if (packed) {
    uint8_t raw[64] = {};
    CHECK(count * 4u <= sizeof(raw));
    for (size_t i = 0; i < count; ++i) wrLe32(raw + i * 4u, floats[i]);
    qshpb_put_bytes(&dw, 1u, raw, count * 4u);
  } else {
    for (size_t i = 0; i < count; ++i) qshpb_put_fixed32(&dw, 1u, floats[i]);
  }
  qshpb_put_uint64(&dw, 2u, 3u);
  CHECK(dw.err == QSHPB_OK);

  qshpb_writer iw;
  qshpb_writer_init(&iw, out, cap);
  size_t m1 = 0, m2 = 0;
  qshpb_submsg_begin(&iw, 1u, &m1);
  qshpb_put_fixed64(&iw, 1u, suid.low);
  qshpb_put_fixed64(&iw, 2u, suid.high);
  qshpb_submsg_end(&iw, m1);
  qshpb_submsg_begin(&iw, 2u, &m2);
  qshpb_put_fixed32(&iw, 1u, QSH_MSGID_STD_SENSOR_EVENT);
  qshpb_put_bytes(&iw, 3u, dataPay, dw.pos);
  qshpb_submsg_end(&iw, m2);
  CHECK(iw.err == QSHPB_OK);
  return iw.pos;
}

static void testQsh8FloatRgbAndCrgbAndFallback() {
  CHECK(QSH_EVENT_MAX_DATA == 8u);
  const QshSuid rgbSuid = {0x3bc0000100000001ULL, 0x3bc0000200000002ULL};

  // 1. QSH "rgb" SUID lookup, enable, disable encode cleanly.
  uint8_t pb[256] = {};
  CHECK(qsh_pb_encode_suid_lookup(pb, sizeof(pb), "rgb", QSH_CLIENT_PROC_SSC) > 0u);
  CHECK(qsh_pb_encode_on_change_enable(pb, sizeof(pb), rgbSuid, QSH_CLIENT_PROC_SSC) > 0u);
  CHECK(qsh_pb_encode_client_disable(pb, sizeof(pb), rgbSuid, QSH_CLIENT_PROC_SSC) > 0u);

  // Pure-integer f32 finiteness/positivity helpers.
  CHECK(qsh_f32_bits_is_finite_nonneg(0x00000000u) == 1);
  CHECK(qsh_f32_bits_is_finite_nonneg(floatToBits(5300.0f)) == 1);
  CHECK(qsh_f32_bits_is_finite_nonneg(floatToBits(-1.0f)) == 0);
  CHECK(qsh_f32_bits_is_finite_nonneg(0x7fc00000u) == 0);
  CHECK(qsh_f32_bits_is_finite_pos(0x00000000u) == 0);
  CHECK(qsh_f32_bits_is_finite_pos(floatToBits(5300.0f)) == 1);
  CHECK(qsh_f32_bits_is_finite_pos(floatToBits(-5.0f)) == 0);
  CHECK(qsh_f32_bits_is_finite_pos(0x7f800000u) == 0);

  // 2. Packed 8-float QSH "rgb" event decodes all 8 channels without truncation.
  const uint32_t eightPacked[8] = {
      floatToBits(5300.0f), floatToBits(1.0f), floatToBits(1.0f), floatToBits(1.0f),
      floatToBits(2.0f), floatToBits(123.5f), floatToBits(456.25f), floatToBits(789.0f),
  };
  size_t pbLen = buildQshSensorEventPb(pb, sizeof(pb), rgbSuid, eightPacked, 8u, 1);
  QshEventParsed ev;
  CHECK(qsh_pb_parse_client_event(pb, pbLen, &ev) == 0);
  CHECK(ev.has_sensor_data == 1 && ev.data_count == 8u && ev.data_total == 8u);
  CHECK(qsh_suid_eq(ev.src_suid, rgbSuid));
  for (unsigned i = 0; i < 8u; ++i) CHECK(ev.data_bits[i] == eightPacked[i]);

  // 3. Unpacked 8-float QSH "rgb" event decodes all 8 channels without truncation.
  const uint32_t eightUnpacked[8] = {
      floatToBits(120.0f), floatToBits(150.0f), floatToBits(95.0f), floatToBits(4200.0f),
      floatToBits(365.0f), floatToBits(50.0f), floatToBits(250.0f), floatToBits(3.0f),
  };
  pbLen = buildQshSensorEventPb(pb, sizeof(pb), rgbSuid, eightUnpacked, 8u, 0);
  CHECK(qsh_pb_parse_client_event(pb, pbLen, &ev) == 0);
  CHECK(ev.has_sensor_data == 1 && ev.data_count == 8u && ev.data_total == 8u);
  for (unsigned i = 0; i < 8u; ++i) CHECK(ev.data_bits[i] == eightUnpacked[i]);

  // 4. Oversized 12-float payload caps data_bits at 8 safely (ASan bounds check) & records data_total=12.
  uint32_t twelve[12];
  for (unsigned i = 0; i < 12u; ++i) twelve[i] = floatToBits(100.0f * static_cast<float>(i + 1u));
  pbLen = buildQshSensorEventPb(pb, sizeof(pb), rgbSuid, twelve, 12u, 1);
  CHECK(qsh_pb_parse_client_event(pb, pbLen, &ev) == 0);
  CHECK(ev.has_sensor_data == 1 && ev.data_count == 8u && ev.data_total == 12u);
  for (unsigned i = 0; i < 8u; ++i) CHECK(ev.data_bits[i] == twelve[i]);

  // 5. QSH "rgb" payload decoder variants.
  SensorsQshRgbDecoded dec{};
  // 5a. Sensortek stk3bcx/stk37600 CCT-first 8-float payload.
  CHECK(sensors_colour_decode_qsh_rgb(eightPacked, 8u, SENSORS_RGB_LAYOUT_AUTO, &dec) == 1);
  CHECK(dec.valid == 1 && dec.source == SENSORS_RGB_SRC_CCT && fabs(dec.kelvin - 5300.0) < 1e-6);
  CHECK(fabs(dec.xyz_unit[1] - 1.0) < 1e-12);
  double scaled[3] = {};
  sensors_colour_scale_xyz(dec.xyz_unit, 200.0, scaled);
  CHECK(fabs(scaled[1] - 200.0) < 1e-12 && scaled[0] > 0.0 && scaled[2] > 0.0);

  // 5b. [R, G, B, CCT, ...] where CCT >> R+G+B.
  CHECK(sensors_colour_decode_qsh_rgb(eightUnpacked, 8u, SENSORS_RGB_LAYOUT_AUTO, &dec) == 1);
  CHECK(dec.valid == 1 && dec.source == SENSORS_RGB_SRC_CCT && fabs(dec.kelvin - 4200.0) < 1e-6);

  // 5c. Standard QCOM sns_rgb.proto 3-float linear RGB (equal white -> D65).
  const uint32_t rgbWhite[3] = {floatToBits(250.0f), floatToBits(250.0f), floatToBits(250.0f)};
  CHECK(sensors_colour_decode_qsh_rgb(rgbWhite, 3u, SENSORS_RGB_LAYOUT_AUTO, &dec) == 1);
  CHECK(dec.valid == 1 && dec.source == SENSORS_RGB_SRC_RGB && fabs(dec.kelvin - 6504.0) < 25.0);

  // 5d. 4-float [R, G, B, Clear] where Clear ~= R+G+B (must NOT mistake Clear=1500 for 1500 K!).
  const uint32_t rgbc[4] = {
      floatToBits(500.0f), floatToBits(600.0f), floatToBits(400.0f), floatToBits(1500.0f),
  };
  CHECK(sensors_colour_decode_qsh_rgb(rgbc, 4u, SENSORS_RGB_LAYOUT_AUTO, &dec) == 1);
  CHECK(dec.valid == 1 && dec.source == SENSORS_RGB_SRC_RGB && dec.kelvin > 4000.0 && dec.kelvin < 6000.0);

  // 5e. 6-float [R, G, B, C, W, CCT] -> explicit calibrated CCT in data[5].
  const uint32_t rgb6[6] = {
      floatToBits(100.0f), floatToBits(110.0f), floatToBits(90.0f),
      floatToBits(300.0f), floatToBits(50.0f), floatToBits(5000.0f),
  };
  CHECK(sensors_colour_decode_qsh_rgb(rgb6, 6u, SENSORS_RGB_LAYOUT_AUTO, &dec) == 1);
  CHECK(dec.valid == 1 && dec.source == SENSORS_RGB_SRC_CCT && fabs(dec.kelvin - 5000.0) < 1e-6);

  // 5f. 2-float [CCT, lux] carries optional lux.
  const uint32_t cctLux[2] = {floatToBits(3200.0f), floatToBits(180.5f)};
  CHECK(sensors_colour_decode_qsh_rgb(cctLux, 2u, SENSORS_RGB_LAYOUT_AUTO, &dec) == 1);
  CHECK(dec.valid == 1 && dec.source == SENSORS_RGB_SRC_CCT && fabs(dec.kelvin - 3200.0) < 1e-6);
  CHECK(dec.has_lux == 1 && fabs(dec.lux - 180.5) < 1e-3);

  // 5g. Explicit layout overrides + invalid/NaN/zero rejection.
  CHECK(sensors_colour_decode_qsh_rgb(eightUnpacked, 8u, SENSORS_RGB_LAYOUT_RGB012, &dec) == 1);
  CHECK(dec.source == SENSORS_RGB_SRC_RGB);
  CHECK(sensors_colour_decode_qsh_rgb(eightUnpacked, 8u, SENSORS_RGB_LAYOUT_CCT3, &dec) == 1);
  CHECK(dec.source == SENSORS_RGB_SRC_CCT && fabs(dec.kelvin - 4200.0) < 1e-6);
  const uint32_t allZero[4] = {0u, 0u, 0u, 0u};
  const uint32_t nanPayload[4] = {0x7fc00000u, 0x7fc00000u, 0x7fc00000u, 0x7fc00000u};
  CHECK(sensors_colour_decode_qsh_rgb(allZero, 4u, SENSORS_RGB_LAYOUT_AUTO, &dec) == 0 && dec.valid == 0);
  CHECK(sensors_colour_decode_qsh_rgb(nanPayload, 4u, SENSORS_RGB_LAYOUT_AUTO, &dec) == 0 && dec.valid == 0);
  CHECK(sensors_colour_decode_qsh_rgb(nullptr, 4u, SENSORS_RGB_LAYOUT_AUTO, &dec) == 0);

  // 6. Empty QSH SUID response for "rgb" (signals clean lux-only fallback when "rgb" is absent).
  uint8_t suidPay[16] = {};
  qshpb_writer sw;
  qshpb_writer_init(&sw, suidPay, sizeof(suidPay));
  qshpb_put_bytes(&sw, 1u, reinterpret_cast<const uint8_t *>("rgb"), 3u);
  CHECK(sw.err == QSHPB_OK);

  qshpb_writer sew;
  qshpb_writer_init(&sew, pb, sizeof(pb));
  size_t sm1 = 0, sm2 = 0;
  qshpb_submsg_begin(&sew, 1u, &sm1);
  qshpb_put_fixed64(&sew, 1u, QSH_SUID_LOOKUP_LOW);
  qshpb_put_fixed64(&sew, 2u, QSH_SUID_LOOKUP_HIGH);
  qshpb_submsg_end(&sew, sm1);
  qshpb_submsg_begin(&sew, 2u, &sm2);
  qshpb_put_fixed32(&sew, 1u, QSH_MSGID_SUID_EVENT);
  qshpb_put_bytes(&sew, 3u, suidPay, sw.pos);
  qshpb_submsg_end(&sew, sm2);
  CHECK(sew.err == QSHPB_OK);
  CHECK(qsh_pb_parse_client_event(pb, sew.pos, &ev) == 0);
  CHECK(ev.has_suid_resp == 1 && strcmp(ev.suid_data_type, "rgb") == 0);
  CHECK(ev.suid_count == 0u && ev.found_suid.low == 0u && ev.found_suid.high == 0u);

  // 7. CoreBrightness "crgb" gating, deferred publication until first valid "rgb" sample,
  //    CCT clamping, colour-change HID dispatch, and lux-only fallback.
  CHECK(MUYU_ALS_HID_CRGB_SUPPORTED == 1u);
  CHECK(muyu_als_should_publish_crgb(1, 1) == 1);
  CHECK(muyu_als_should_publish_crgb(1, 0) == 0);
  CHECK(muyu_als_should_publish_crgb(0, 1) == 0);
  CHECK(muyu_als_should_publish_crgb(0, 0) == 0);
  CHECK(muyu_als_clamp_cct_k(0u) == 0u);
  CHECK(muyu_als_clamp_cct_k(500u) == MUYU_ALS_HID_CCT_MIN_K);
  CHECK(muyu_als_clamp_cct_k(6500u) == 6500u);
  CHECK(muyu_als_clamp_cct_k(25000u) == MUYU_ALS_HID_CCT_MAX_K);

  // 7b. Deferred crgb publication gate: crgb MUST stay 0 at startup/probe, after SUID
  //     discovery, and after invalid RGB samples; flips to 1 ONLY on first valid sample.
  {
    MuyuAlsCrgbGate gate{};
    muyu_als_crgb_gate_init(&gate, 1);
    CHECK(muyu_als_crgb_gate_is_published(&gate) == 0);
    CHECK(gate.crgb_published == 0u && gate.prop_state == 0);

    // SUID discovery alone must NOT publish crgb=1.
    CHECK(muyu_als_crgb_gate_on_suid(&gate, 1) == 0);
    CHECK(muyu_als_crgb_gate_is_published(&gate) == 0);
    CHECK(gate.crgb_published == 0u && gate.prop_state == 0);

    // Invalid (all-zero / NaN) RGB sample decode must NOT publish crgb=1.
    SensorsQshRgbDecoded badDec{};
    const int badOk = sensors_colour_decode_qsh_rgb(allZero, 4u, SENSORS_RGB_LAYOUT_AUTO, &badDec);
    CHECK(badOk == 0);
    CHECK(muyu_als_crgb_gate_on_sample(&gate, badOk) == 0);
    CHECK(muyu_als_crgb_gate_is_published(&gate) == 0);
    CHECK(gate.crgb_published == 0u);

    // First valid RGB sample flips crgb 0 -> 1 and reports property state transition.
    SensorsQshRgbDecoded goodDec{};
    const int goodOk = sensors_colour_decode_qsh_rgb(eightPacked, 8u, SENSORS_RGB_LAYOUT_AUTO, &goodDec);
    CHECK(goodOk == 1 && goodDec.valid == 1);
    CHECK(muyu_als_crgb_gate_on_sample(&gate, goodOk) == 1);
    CHECK(muyu_als_crgb_gate_is_published(&gate) == 1);
    CHECK(gate.crgb_published == 1u && gate.prop_state == 1);

    // Subsequent valid samples keep crgb=1 without redundant property updates.
    CHECK(muyu_als_crgb_gate_on_sample(&gate, 1) == 0);
    CHECK(muyu_als_crgb_gate_is_published(&gate) == 1);

    // Fallback clears crgb back to 0; recovery on a later valid sample re-publishes crgb=1.
    CHECK(muyu_als_crgb_gate_on_fallback(&gate) == 1);
    CHECK(muyu_als_crgb_gate_is_published(&gate) == 0);
    CHECK(gate.crgb_published == 0u && gate.prop_state == -1);
    CHECK(muyu_als_crgb_gate_on_fallback(&gate) == 0);
    CHECK(muyu_als_crgb_gate_on_sample(&gate, 1) == 1);
    CHECK(muyu_als_crgb_gate_is_published(&gate) == 1);

    // SUID absent before any sample transitions cleanly to fallback-lux-only with crgb=0.
    MuyuAlsCrgbGate absentGate{};
    muyu_als_crgb_gate_init(&absentGate, 1);
    CHECK(muyu_als_crgb_gate_on_suid(&absentGate, 0) == 1);
    CHECK(muyu_als_crgb_gate_is_published(&absentGate) == 0 && absentGate.prop_state == -1);

    // TrueTone disabled: crgb stays 0 even if a valid sample arrives.
    MuyuAlsCrgbGate disabledGate{};
    muyu_als_crgb_gate_init(&disabledGate, 0);
    CHECK(muyu_als_crgb_gate_on_sample(&disabledGate, 1) == 0);
    CHECK(muyu_als_crgb_gate_is_published(&disabledGate) == 0 && disabledGate.crgb_published == 0u);
  }

  MuyuAlsHidFilter hf;
  muyu_als_hid_filter_init(&hf, 250000u);
  // First colour sample emits immediately.
  CHECK(muyu_als_hid_filter_accept_color(&hf, 200u, 1, 3000u, 1000u, 0) == 1);
  CHECK(hf.last_has_color == 1u && hf.last_cct_k == 3000u && hf.last_lux == 200u);
  // Identical lux + CCT never re-dispatches even after 250 ms.
  CHECK(muyu_als_hid_filter_accept_color(&hf, 200u, 1, 3000u, 1050u, 0) == 0);
  CHECK(muyu_als_hid_filter_accept_color(&hf, 200u, 1, 3000u, 2000u, 0) == 0);
  // Small CCT jitter (< 60 K) is suppressed even after interval expiry.
  CHECK(muyu_als_hid_filter_accept_color(&hf, 200u, 1, 3059u, 2000u, 0) == 0);
  CHECK(muyu_als_hid_filter_defer_ms(&hf, 200u, 1, 3059u, 1050u) == 0u);
  // Significant CCT change (>= 60 K) is rate-limited within min_ms and accepted once min_ms elapses.
  CHECK(muyu_als_hid_filter_accept_color(&hf, 200u, 1, 3060u, 1100u, 0) == 0);
  CHECK(muyu_als_hid_filter_defer_ms(&hf, 200u, 1, 3060u, 1100u) == 150u);
  CHECK(muyu_als_hid_filter_accept_color(&hf, 200u, 1, 5000u, 1250u, 0) == 1);
  CHECK(hf.last_cct_k == 5000u);
  // Graceful fallback to lux-only (has_color 1 -> 0 at same 200 lux) dispatches immediately.
  CHECK(muyu_als_hid_filter_accept_color(&hf, 200u, 0, 0u, 1260u, 0) == 1);
  CHECK(hf.last_has_color == 0u && hf.last_cct_k == 0u);
  // Lux-only mode enforces 5% deadband (at 200 lux: threshold = 10) and min_ms rate limit.
  CHECK(muyu_als_hid_filter_accept_color(&hf, 209u, 0, 0u, 1600u, 0) == 0);
  CHECK(muyu_als_hid_filter_accept_color(&hf, 350u, 0, 0u, 1300u, 0) == 0);
  CHECK(muyu_als_hid_filter_accept_color(&hf, 350u, 0, 0u, 1510u, 0) == 1);
  // Suspend blocks colour dispatch; resume replays cleanly.
  muyu_als_hid_filter_set_suspended(&hf, 1);
  CHECK(muyu_als_hid_filter_accept_color(&hf, 350u, 1, 6500u, 2000u, 1) == 0);
  muyu_als_hid_filter_set_suspended(&hf, 0);
  CHECK(muyu_als_hid_filter_accept_color(&hf, 350u, 1, 6500u, 2010u, 0) == 1);
}

int main() {
  testDtbConstants();
  testQrtr();
  testQmiAndProtobuf();
  testOrientAndAlsAndGuard();
  testAlsDiagFormat();
  testQshAlsAndAccelAndHidAndS2idle();
  testAutoStreamLifecycleAndSleepDrain();
  testSensorsColourPlanckianAndRgb();
  testQsh8FloatRgbAndCrgbAndFallback();
  if (gFailures == 0) {
    printf("PASS: MuyuSensors host tests (all checks passed)\n");
    return 0;
  }
  fprintf(stderr, "FAIL: %d check(s) failed\n", gFailures);
  return 1;
}
