/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure C11, zero-allocation, integer-only QMI SNS_CLIENT_SVC (400) + QSH protobuf codec
 * for SM8635 (muyu) ADSP ambient light sensor ("ambient_light"), RGB/CCT colour sensor ("rgb"),
 * and IMU accelerometer ("accel").
 * Zero floating-point instructions (kernel -mgeneral-regs-only safe). */
#ifndef QCOM_QSH_ALS_H
#define QCOM_QSH_ALS_H

#include <stddef.h>
#include <stdint.h>
#include "QcomQshPb.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QSH_QMI_TYPE_REQ                0u
#define QSH_QMI_TYPE_RESP               2u
#define QSH_QMI_TYPE_IND                4u

#define QSH_SNS_CLIENT_SVC_ID           400u  /* 0x0190 (qcom,no-wake-svc) */
#define QSH_SNS_CLIENT_REQ_MSG          0x0020u
#define QSH_SNS_CLIENT_REPORT_IND       0x0021u
#define QSH_SNS_CLIENT_JUMBO_IND        0x0022u

#define QSH_SUID_LOOKUP_LOW             0xABABABABABABABABULL
#define QSH_SUID_LOOKUP_HIGH            0xABABABABABABABABULL
#define QSH_MSGID_STD_ATTR_REQ          1u
#define QSH_MSGID_STD_FLUSH_REQ         2u
#define QSH_MSGID_CLIENT_DISABLE_REQ    10u
#define QSH_MSGID_STD_ERROR_EVENT       130u
#define QSH_MSGID_SUID_REQ              512u
#define QSH_MSGID_STD_SENSOR_CFG        513u
#define QSH_MSGID_STD_ON_CHANGE_CFG     514u
#define QSH_MSGID_SUID_EVENT            768u
#define QSH_MSGID_STD_SENSOR_EVENT      1025u

#define QSH_CLIENT_PROC_SSC             0u
#define QSH_CLIENT_PROC_APSS            1u
#define QSH_DELIVERY_WAKEUP             0u
#define QSH_DELIVERY_NO_WAKEUP          1u

#define QSH_ALS_MAX_VALUE               0x7fffffffu /* 32-bit signed HBM ceiling */
#define QSH_ALS_MAX_MILLILUX            4294967000u /* UINT32_MAX / 1000 * 1000 */
#define QSH_ACCEL_MAX_ABS_MG            16000       /* +/-16 g clamp */
#define QSH_ACCEL_5HZ_F32_BITS          0x40a00000u /* 5.0f IEEE-754 */
#define QSH_EVENT_MAX_DATA              8u          /* multi-channel QSH rgb/cct payload capacity */

typedef struct {
    uint64_t low;
    uint64_t high;
} QshSuid;

static inline uint16_t qsh_rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t qsh_rd32(const uint8_t *p)
{
    return (uint32_t)qsh_rd16(p) | ((uint32_t)qsh_rd16(p + 2) << 16);
}

static inline void qsh_wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static inline int qsh_suid_eq(QshSuid a, QshSuid b)
{
    return a.low == b.low && a.high == b.high;
}

/* Pure-integer IEEE-754 binary32 finiteness / positivity checks (zero FP instructions). */
static inline int qsh_f32_bits_is_finite_nonneg(uint32_t bits)
{
    const uint32_t sign = bits >> 31;
    const uint32_t exp = (bits >> 23) & 0xFFu;
    const uint32_t frac = bits & 0x7FFFFFu;
    if (exp == 0xFFu) return 0;
    if (exp == 0u && frac == 0u) return 1;
    return sign == 0u ? 1 : 0;
}

static inline int qsh_f32_bits_is_finite_pos(uint32_t bits)
{
    const uint32_t sign = bits >> 31;
    const uint32_t exp = (bits >> 23) & 0xFFu;
    const uint32_t frac = bits & 0x7FFFFFu;
    if (sign != 0u || exp == 0xFFu) return 0;
    return (exp != 0u || frac != 0u) ? 1 : 0;
}

/* Convert IEEE-754 binary32 bits to non-negative rounded uint32_t (0..0x7fffffff)
 * without FP instructions, preserving full 32-bit HBM lux and raw ADC dynamic range.
 * Returns 1 on valid finite non-negative input, 0 on negative/NaN/Inf. */
static inline int qsh_f32_bits_to_u32(uint32_t bits, uint32_t *out_val)
{
    const uint32_t sign = bits >> 31;
    const uint32_t exp = (bits >> 23) & 0xFFu;
    const uint32_t frac = bits & 0x7FFFFFu;
    if (!out_val) return 0;
    if (exp == 0xFFu) return 0;
    if (exp == 0u && frac == 0u) { *out_val = 0u; return 1; }
    if (sign) return 0;
    if (exp == 0u) { *out_val = 0u; return 1; }

    const int e = (int)exp - 127;
    if (e < -1) { *out_val = 0u; return 1; }
    if (e == -1) { *out_val = 1u; return 1; }
    if (e >= 31) { *out_val = QSH_ALS_MAX_VALUE; return 1; }

    const uint64_t sig = (uint64_t)(0x800000u | frac);
    uint64_t val;
    if (e >= 23) {
        val = sig << (unsigned)(e - 23);
    } else {
        const unsigned rs = (unsigned)(23 - e);
        val = (sig + (1ull << (rs - 1u))) >> rs;
    }
    if (val > (uint64_t)QSH_ALS_MAX_VALUE) val = QSH_ALS_MAX_VALUE;
    *out_val = (uint32_t)val;
    return 1;
}

/* Convert IEEE-754 binary32 bits to non-negative millilux without FP instructions.
 * Returns 1 on valid finite non-negative input, 0 on negative/NaN/Inf. */
static inline int qsh_f32_bits_to_millilux(uint32_t bits, uint32_t *out_mlux)
{
    const uint32_t sign = bits >> 31;
    const uint32_t exp = (bits >> 23) & 0xFFu;
    const uint32_t frac = bits & 0x7FFFFFu;
    if (!out_mlux) return 0;
    if (exp == 0xFFu) return 0;
    if (exp == 0u && frac == 0u) { *out_mlux = 0u; return 1; }
    if (sign) return 0;
    if (exp == 0u) { *out_mlux = 0u; return 1; }

    const int e = (int)exp - 127;
    if (e < -10) { *out_mlux = 0u; return 1; }
    if (e >= 23) { *out_mlux = QSH_ALS_MAX_MILLILUX; return 1; }

    uint64_t sig = (uint64_t)(0x800000u | frac) * 1000ull;
    const int shift = e - 23;
    uint64_t mlux;
    if (shift >= 0) {
        mlux = sig << (unsigned)shift;
    } else {
        const unsigned rs = (unsigned)(-shift);
        if (rs >= 64u) mlux = 0u;
        else {
            const uint64_t round = 1ull << (rs - 1u);
            mlux = (sig + round) >> rs;
        }
    }
    if (mlux > QSH_ALS_MAX_MILLILUX) mlux = QSH_ALS_MAX_MILLILUX;
    *out_mlux = (uint32_t)mlux;
    return 1;
}

/* Convert IEEE-754 binary32 m/s^2 acceleration to signed milli-g (1 g = 9.80665 m/s^2)
 * using pure integer arithmetic. Clamps magnitude to QSH_ACCEL_MAX_ABS_MG.
 * Returns 1 on valid finite input, 0 on NaN/Inf. */
static inline int qsh_f32_bits_to_mg(uint32_t bits, int32_t *out_mg)
{
    const uint32_t sign = bits >> 31;
    const uint32_t exp = (bits >> 23) & 0xFFu;
    const uint32_t frac = bits & 0x7FFFFFu;
    if (!out_mg) return 0;
    if (exp == 0xFFu) return 0;
    if (exp == 0u) { *out_mg = 0; return 1; }

    const int e = (int)exp - 127;
    if (e < -10) { *out_mg = 0; return 1; }
    if (e >= 8) {
        *out_mg = sign ? -QSH_ACCEL_MAX_ABS_MG : QSH_ACCEL_MAX_ABS_MG;
        return 1;
    }
    /* (m/s^2) * 1000 / 9.80665 ~= (m/s^2) * 101.97162 -> * 104419 / 1024. */
    uint64_t sig = (uint64_t)(0x800000u | frac) * 104419ull;
    const int shift = e - 23 - 10;
    uint64_t mag;
    if (shift >= 0) {
        mag = (shift >= 20) ? (uint64_t)QSH_ACCEL_MAX_ABS_MG : (sig << (unsigned)shift);
    } else {
        const unsigned rs = (unsigned)(-shift);
        if (rs >= 64u) mag = 0u;
        else {
            const uint64_t round = 1ull << (rs - 1u);
            mag = (sig + round) >> rs;
        }
    }
    if (mag > (uint64_t)QSH_ACCEL_MAX_ABS_MG) mag = (uint64_t)QSH_ACCEL_MAX_ABS_MG;
    *out_mg = sign ? -(int32_t)mag : (int32_t)mag;
    return 1;
}

static inline size_t qsh_pb_encode_client_req_ex(uint8_t *out, size_t cap,
                                                 QshSuid suid, uint32_t msg_id,
                                                 uint32_t client_proc, uint32_t delivery,
                                                 const uint8_t *inner_payload, size_t inner_len)
{
    qshpb_writer w;
    size_t m1 = 0, m3 = 0, m4 = 0;
    qshpb_writer_init(&w, out, cap);

    qshpb_submsg_begin(&w, 1u, &m1);
    qshpb_put_fixed64(&w, 1u, suid.low);
    qshpb_put_fixed64(&w, 2u, suid.high);
    qshpb_submsg_end(&w, m1);

    qshpb_put_fixed32(&w, 2u, msg_id);

    qshpb_submsg_begin(&w, 3u, &m3);
    qshpb_put_uint64(&w, 1u, client_proc);
    qshpb_put_uint64(&w, 2u, delivery);
    qshpb_submsg_end(&w, m3);

    qshpb_submsg_begin(&w, 4u, &m4);
    if (inner_payload && inner_len > 0u) {
        qshpb_put_bytes(&w, 2u, inner_payload, inner_len);
    }
    qshpb_submsg_end(&w, m4);

    return (w.err == QSHPB_OK) ? w.pos : 0u;
}

static inline size_t qsh_pb_encode_client_req(uint8_t *out, size_t cap,
                                              QshSuid suid, uint32_t msg_id, uint32_t client_proc,
                                              const uint8_t *inner_payload, size_t inner_len)
{
    return qsh_pb_encode_client_req_ex(out, cap, suid, msg_id,
                                       client_proc, QSH_DELIVERY_NO_WAKEUP,
                                       inner_payload, inner_len);
}

static inline size_t qsh_pb_encode_suid_lookup_ex(uint8_t *out, size_t cap, const char *data_type,
                                                  int default_only, uint32_t client_proc, uint32_t delivery)
{
    uint8_t inner[64];
    qshpb_writer iw;
    size_t slen = 0;
    QshSuid s = {QSH_SUID_LOOKUP_LOW, QSH_SUID_LOOKUP_HIGH};
    while (data_type && data_type[slen]) slen++;
    qshpb_writer_init(&iw, inner, sizeof(inner));
    qshpb_put_bytes(&iw, 1u, (const uint8_t *)data_type, slen);
    qshpb_put_bool(&iw, 2u, 0);
    qshpb_put_bool(&iw, 3u, default_only ? 1 : 0);
    if (iw.err != QSHPB_OK) return 0u;
    return qsh_pb_encode_client_req_ex(out, cap, s, QSH_MSGID_SUID_REQ, client_proc, delivery, inner, iw.pos);
}

static inline size_t qsh_pb_encode_suid_lookup(uint8_t *out, size_t cap, const char *data_type,
                                                 uint32_t client_proc)
{
    return qsh_pb_encode_suid_lookup_ex(out, cap, data_type, 1, client_proc, QSH_DELIVERY_NO_WAKEUP);
}

static inline size_t qsh_pb_encode_sensor_cfg(uint8_t *out, size_t cap, QshSuid sensor_suid,
                                              uint32_t sample_rate_f32_bits, uint32_t client_proc)
{
    uint8_t inner[16];
    qshpb_writer iw;
    qshpb_writer_init(&iw, inner, sizeof(inner));
    qshpb_put_fixed32(&iw, 1u, sample_rate_f32_bits);
    if (iw.err != QSHPB_OK) return 0u;
    return qsh_pb_encode_client_req(out, cap, sensor_suid, QSH_MSGID_STD_SENSOR_CFG, client_proc, inner, iw.pos);
}

static inline size_t qsh_pb_encode_on_change_enable(uint8_t *out, size_t cap, QshSuid sensor_suid,
                                                  uint32_t client_proc)
{
    return qsh_pb_encode_client_req(out, cap, sensor_suid, QSH_MSGID_STD_ON_CHANGE_CFG, client_proc, NULL, 0u);
}

static inline size_t qsh_pb_encode_client_disable(uint8_t *out, size_t cap, QshSuid sensor_suid,
                                                  uint32_t client_proc)
{
    return qsh_pb_encode_client_req(out, cap, sensor_suid, QSH_MSGID_CLIENT_DISABLE_REQ, client_proc, NULL, 0u);
}

static inline size_t qsh_qmi_encode_sns_req(uint8_t *out, size_t cap, uint16_t txn_id,
                                            const uint8_t *pb, uint16_t pb_len)
{
    uint16_t tlv_val_len = (uint16_t)(2u + pb_len);
    uint16_t msg_len = (uint16_t)(3u + tlv_val_len);
    if (!out || !pb || pb_len > 0xFFFAu || cap < (size_t)(7u + msg_len)) return 0u;
    out[0] = QSH_QMI_TYPE_REQ;
    qsh_wr16(out + 1, txn_id);
    qsh_wr16(out + 3, QSH_SNS_CLIENT_REQ_MSG);
    qsh_wr16(out + 5, msg_len);
    out[7] = 0x01u;
    qsh_wr16(out + 8, tlv_val_len);
    qsh_wr16(out + 10, pb_len);
    for (uint16_t i = 0; i < pb_len; i++) out[12u + i] = pb[i];
    return (size_t)(7u + msg_len);
}

static inline int qsh_qmi_extract_ind_pb(const uint8_t *qmi, size_t qmi_len,
                                         uint64_t *client_id_out,
                                         const uint8_t **pb_out, size_t *pb_len_out)
{
    if (!qmi || qmi_len < 7u || !pb_out || !pb_len_out) return -1;
    uint8_t type = qmi[0];
    uint16_t msg_id = qsh_rd16(qmi + 3);
    uint16_t msg_len = qsh_rd16(qmi + 5);
    if (type != QSH_QMI_TYPE_IND) return -2;
    if (msg_id != QSH_SNS_CLIENT_REPORT_IND && msg_id != QSH_SNS_CLIENT_JUMBO_IND) return -3;
    if (7u + (size_t)msg_len > qmi_len) return -4;

    size_t pos = 7u, end = 7u + (size_t)msg_len;
    int found_pb = 0;
    while (pos + 3u <= end) {
        uint8_t tag = qmi[pos];
        uint16_t len = qsh_rd16(qmi + pos + 1);
        pos += 3u;
        if (pos + len > end) return -5;
        if (tag == 0x01u && len == 8u && client_id_out) {
            uint64_t lo = qsh_rd32(qmi + pos);
            uint64_t hi = qsh_rd32(qmi + pos + 4);
            *client_id_out = lo | (hi << 32);
        } else if (tag == 0x02u && len >= 2u) {
            uint16_t arr_len = qsh_rd16(qmi + pos);
            if ((size_t)arr_len + 2u <= (size_t)len) {
                *pb_out = qmi + pos + 2u;
                *pb_len_out = arr_len;
                found_pb = 1;
            }
        }
        pos += len;
    }
    return found_pb ? 0 : -6;
}

static inline int qsh_qmi_extract_resp_err(const uint8_t *qmi, size_t qmi_len, uint32_t *out_res_err)
{
    if (!qmi || qmi_len < 7u || qmi[0] != QSH_QMI_TYPE_RESP) return -1;
    const uint16_t msg_len = qsh_rd16(qmi + 5);
    if (7u + (size_t)msg_len > qmi_len) return -2;
    size_t pos = 7u, end = 7u + (size_t)msg_len;
    while (pos + 3u <= end) {
        const uint8_t tag = qmi[pos];
        const uint16_t len = qsh_rd16(qmi + pos + 1);
        pos += 3u;
        if (pos + len > end) return -3;
        if (tag == 0x02u && len == 4u) {
            const uint16_t res = qsh_rd16(qmi + pos);
            const uint16_t err = qsh_rd16(qmi + pos + 2);
            if (out_res_err) *out_res_err = ((uint32_t)res << 16) | (uint32_t)err;
            return 0;
        }
        pos += len;
    }
    return -4;
}

static inline int qsh_qmi_parse_sns_resp(const uint8_t *qmi, size_t qmi_len,
                                         uint16_t *txn_out, int *ok_out, uint32_t *res_err_out)
{
    uint32_t res_err = 0u;
    if (!qmi || qmi_len < 7u || qmi[0] != QSH_QMI_TYPE_RESP) return -1;
    if (qsh_rd16(qmi + 3) != QSH_SNS_CLIENT_REQ_MSG) return -2;
    if (qsh_qmi_extract_resp_err(qmi, qmi_len, &res_err) != 0) return -3;
    if (txn_out) *txn_out = qsh_rd16(qmi + 1);
    if (ok_out) *ok_out = (res_err == 0u) ? 1 : 0;
    if (res_err_out) *res_err_out = res_err;
    return 0;
}

typedef struct {
    QshSuid src_suid;
    int has_suid_resp;
    char suid_data_type[32];
    QshSuid found_suid;
    int has_sensor_data;
    int has_error_event;
    uint32_t data_count;
    uint32_t data_total;
    uint32_t data_bits[QSH_EVENT_MAX_DATA];
    uint32_t accuracy;
    uint32_t suid_count;
    uint32_t ev_count;
    uint32_t ev_msg_ids[8];
    uint32_t last_msg_id;
    uint32_t error_code;
} QshEventParsed;

static inline int qsh_pb_parse_suid_msg(qshpb_reader *r, QshSuid *out)
{
    uint32_t f = 0, w = 0;
    int rc;
    out->low = 0;
    out->high = 0;
    while ((rc = qshpb_next_field(r, &f, &w)) == QSHPB_OK) {
        if (f == 1u && w == QSHPB_WT_I64) {
            if (qshpb_get_fixed64(r, w, &out->low) != QSHPB_OK) return -1;
        } else if (f == 2u && w == QSHPB_WT_I64) {
            if (qshpb_get_fixed64(r, w, &out->high) != QSHPB_OK) return -1;
        } else {
            if (qshpb_skip(r, w) != QSHPB_OK) return -1;
        }
    }
    return (rc == QSHPB_END) ? 0 : -1;
}

static inline int qsh_pb_parse_client_event(const uint8_t *pb, size_t pb_len, QshEventParsed *out)
{
    if (!pb || !out) return -1;
    for (size_t i = 0; i < sizeof(*out); i++) ((uint8_t *)out)[i] = 0u;
    qshpb_reader r;
    qshpb_reader_init(&r, pb, pb_len);
    uint32_t f = 0, w = 0;
    int rc;
    while ((rc = qshpb_next_field(&r, &f, &w)) == QSHPB_OK) {
        if (f == 1u && w == QSHPB_WT_LEN) {
            qshpb_reader sub;
            if (qshpb_get_submsg(&r, w, &sub) != QSHPB_OK) return -1;
            if (qsh_pb_parse_suid_msg(&sub, &out->src_suid) != 0) return -1;
        } else if (f == 2u && w == QSHPB_WT_LEN) {
            qshpb_reader ev;
            if (qshpb_get_submsg(&r, w, &ev) != QSHPB_OK) return -1;
            uint32_t ef = 0, ew = 0, msg_id = 0;
            const uint8_t *pay = NULL;
            size_t plen = 0;
            while ((rc = qshpb_next_field(&ev, &ef, &ew)) == QSHPB_OK) {
                if (ef == 1u && ew == QSHPB_WT_I32) {
                    if (qshpb_get_fixed32(&ev, ew, &msg_id) != QSHPB_OK) return -1;
                } else if (ef == 3u && ew == QSHPB_WT_LEN) {
                    if (qshpb_get_bytes(&ev, ew, &pay, &plen) != QSHPB_OK) return -1;
                } else {
                    if (qshpb_skip(&ev, ew) != QSHPB_OK) return -1;
                }
            }
            if (rc != QSHPB_END) return -1;
            out->last_msg_id = msg_id;
            if (out->ev_count < 8u) out->ev_msg_ids[out->ev_count] = msg_id;
            out->ev_count++;
            if (msg_id == QSH_MSGID_SUID_EVENT && pay && plen > 0u) {
                qshpb_reader sr;
                qshpb_reader_init(&sr, pay, plen);
                uint32_t sf = 0, sw = 0;
                while ((rc = qshpb_next_field(&sr, &sf, &sw)) == QSHPB_OK) {
                    if (sf == 1u && sw == QSHPB_WT_LEN) {
                        const uint8_t *dt = NULL;
                        size_t dlen = 0;
                        if (qshpb_get_bytes(&sr, sw, &dt, &dlen) != QSHPB_OK) return -1;
                        size_t cpy = dlen < sizeof(out->suid_data_type) - 1u ? dlen : sizeof(out->suid_data_type) - 1u;
                        for (size_t k = 0; k < cpy; k++) out->suid_data_type[k] = (char)dt[k];
                        out->suid_data_type[cpy] = 0;
                        out->has_suid_resp = 1;
                    } else if (sf == 2u && sw == QSHPB_WT_LEN) {
                        qshpb_reader ssub;
                        QshSuid cand = {0, 0};
                        if (qshpb_get_submsg(&sr, sw, &ssub) != QSHPB_OK) return -1;
                        if (qsh_pb_parse_suid_msg(&ssub, &cand) != 0) return -1;
                        out->suid_count++;
                        if ((out->found_suid.low == 0u && out->found_suid.high == 0u) &&
                            (cand.low != 0u || cand.high != 0u)) {
                            out->found_suid = cand;
                        }
                        out->has_suid_resp = 1;
                    } else {
                        if (qshpb_skip(&sr, sw) != QSHPB_OK) return -1;
                    }
                }
                if (rc != QSHPB_END) return -1;
            } else if ((msg_id == 129u || msg_id == QSH_MSGID_STD_ERROR_EVENT || msg_id == 770u) && pay && plen > 0u) {
                if (msg_id == QSH_MSGID_STD_ERROR_EVENT) out->has_error_event = 1;
                qshpb_reader er;
                qshpb_reader_init(&er, pay, plen);
                uint32_t erf = 0, erw = 0;
                while ((rc = qshpb_next_field(&er, &erf, &erw)) == QSHPB_OK) {
                    if (erf == 1u && erw == QSHPB_WT_VARINT) {
                        uint64_t code = 0;
                        if (qshpb_get_uint64(&er, erw, &code) != QSHPB_OK) return -1;
                        out->error_code = (uint32_t)code;
                    } else {
                        if (qshpb_skip(&er, erw) != QSHPB_OK) return -1;
                    }
                }
                if (rc != QSHPB_END) return -1;
            } else if (msg_id == QSH_MSGID_STD_ERROR_EVENT) {
                out->has_error_event = 1;
            } else if (msg_id == QSH_MSGID_STD_SENSOR_EVENT && pay && plen > 0u) {
                qshpb_reader dr;
                qshpb_reader_init(&dr, pay, plen);
                uint32_t df = 0, dw = 0;
                while ((rc = qshpb_next_field(&dr, &df, &dw)) == QSHPB_OK) {
                    if (df == 1u && dw == QSHPB_WT_LEN) {
                        const uint8_t *fp = NULL;
                        size_t flen = 0;
                        if (qshpb_get_bytes(&dr, dw, &fp, &flen) != QSHPB_OK) return -1;
                        if (flen % 4u != 0u) return -1;
                        size_t cnt = flen / 4u;
                        for (size_t k = 0; k < cnt; k++) {
                            out->data_total++;
                            if (out->data_count < QSH_EVENT_MAX_DATA) {
                                out->data_bits[out->data_count++] = qsh_rd32(fp + k * 4u);
                            }
                        }
                        out->has_sensor_data = 1;
                    } else if (df == 1u && dw == QSHPB_WT_I32) {
                        uint32_t bits = 0;
                        if (qshpb_get_fixed32(&dr, dw, &bits) != QSHPB_OK) return -1;
                        out->data_total++;
                        if (out->data_count < QSH_EVENT_MAX_DATA) {
                            out->data_bits[out->data_count++] = bits;
                        }
                        out->has_sensor_data = 1;
                    } else if (df == 2u && dw == QSHPB_WT_VARINT) {
                        uint64_t st = 0;
                        if (qshpb_get_uint64(&dr, dw, &st) != QSHPB_OK) return -1;
                        out->accuracy = (uint32_t)st;
                    } else {
                        if (qshpb_skip(&dr, dw) != QSHPB_OK) return -1;
                    }
                }
                if (rc != QSHPB_END) return -1;
            }
        } else {
            if (qshpb_skip(&r, w) != QSHPB_OK) return -1;
        }
    }
    return (rc == QSHPB_END) ? 0 : -1;
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_QSH_ALS_H */
