/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 xiaomipad7pro-macos contributors. */
/*
 * Allocation-free, integer-only (no FP, -mgeneral-regs-only safe) C11 core for
 * MuyuSensors:
 *   - QRTR v1 wire codec & service registry
 *   - QMI SNS Client v01 framing & TLV helper
 *   - Minimal Protobuf varint / fixed32 / bytes codec
 *   - Fixed-point Q16 accelerometer orientation hysteresis filter (4 edges + flat + cover lock)
 *   - Ambient light (ALS) piecewise-linear lux -> permille curve with smoothing & hysteresis
 *   - Fail-closed guard state machine (boot-latched strike on repeated errors)
 *   - Zero-poll read-only `kern.unixnu_als_diag` formatter (matching UniXNU-sheng 40f37b0)
 */
#ifndef MUYU_SENSORS_CORE_H
#define MUYU_SENSORS_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- QRTR v1 ---- */
#define MUYU_QRTR_VERSION_1         1u
#define MUYU_QRTR_HDR_BYTES         32u
#define MUYU_QRTR_CTRL_BYTES        20u
#define MUYU_QRTR_NODE_LOCAL        1u
#define MUYU_QRTR_NODE_BCAST        0xFFFFFFFFu
#define MUYU_QRTR_PORT_CTRL         0xFFFFFFFEu
#define MUYU_QRTR_MAX_SERVERS       16u

enum {
    MUYU_QRTR_DATA       = 1u,
    MUYU_QRTR_HELLO      = 2u,
    MUYU_QRTR_BYE        = 3u,
    MUYU_QRTR_NEW_SERVER = 4u,
    MUYU_QRTR_DEL_SERVER = 5u,
    MUYU_QRTR_DEL_CLIENT = 6u,
    MUYU_QRTR_RESUME_TX  = 7u,
    MUYU_QRTR_PING       = 9u,
};

typedef struct {
    uint32_t version;
    uint32_t type;
    uint32_t src_node;
    uint32_t src_port;
    uint32_t confirm_rx;
    uint32_t size;
    uint32_t dst_node;
    uint32_t dst_port;
} MuyuQrtrHdr;

typedef struct {
    uint32_t service;
    uint32_t instance;
    uint32_t node;
    uint32_t port;
    uint8_t valid;
} MuyuQrtrService;

typedef struct {
    uint32_t local_node;
    uint32_t remote_node;
    uint8_t hello_rx;
    uint32_t rx_packets;
    uint32_t rx_data;
    uint32_t rx_bad;
    uint32_t server_count;
    MuyuQrtrService servers[MUYU_QRTR_MAX_SERVERS];
} MuyuQrtrState;

typedef struct {
    MuyuQrtrHdr hdr;
    const uint8_t *payload;
    uint32_t payload_len;
    uint8_t need_resume_tx;
    uint8_t need_hello_reply;
} MuyuQrtrRx;

void muyu_qrtr_init(MuyuQrtrState *st, uint32_t local_node);
uint32_t muyu_qrtr_build_hello(uint8_t *out, size_t cap, uint32_t src_node);
uint32_t muyu_qrtr_build_resume_tx(uint8_t *out, size_t cap, uint32_t src_node,
                                   uint32_t dst_node, uint32_t client_node, uint32_t client_port);
uint32_t muyu_qrtr_build_data(uint8_t *out, size_t cap,
                              uint32_t src_node, uint32_t src_port,
                              uint32_t dst_node, uint32_t dst_port,
                              uint32_t confirm_rx,
                              const uint8_t *payload, uint32_t payload_len);
int muyu_qrtr_ingest(MuyuQrtrState *st, const uint8_t *buf, uint32_t len, MuyuQrtrRx *out);
const MuyuQrtrService *muyu_qrtr_find_server(const MuyuQrtrState *st, uint32_t service);

/* ---- QMI ---- */
#define MUYU_QMI_HDR_BYTES          7u
#define MUYU_QMI_REQ                0x00u
#define MUYU_QMI_RESP               0x02u
#define MUYU_QMI_IND                0x04u

typedef struct {
    uint8_t type;
    uint16_t txn;
    uint16_t msg_id;
    const uint8_t *tlvs;
    uint32_t tlv_len;
} MuyuQmiMsg;

int muyu_qmi_parse(const uint8_t *buf, uint32_t len, MuyuQmiMsg *out);
const uint8_t *muyu_qmi_find_tlv(const MuyuQmiMsg *msg, uint8_t tlv_type, uint32_t *out_len);
uint32_t muyu_qmi_build_hdr(uint8_t *out, size_t cap, uint8_t type,
                            uint16_t txn, uint16_t msg_id, uint16_t tlv_len);

/* ---- Minimal Protobuf wire helpers ---- */
typedef struct {
    const uint8_t *p;
    size_t len;
    size_t pos;
} MuyuPbReader;

typedef struct {
    uint8_t *p;
    size_t cap;
    size_t pos;
    uint8_t overflow;
} MuyuPbWriter;

int muyu_pb_read_varint(MuyuPbReader *r, uint64_t *out);
int muyu_pb_read_tag(MuyuPbReader *r, uint32_t *field, uint32_t *wire);
int muyu_pb_read_fixed32(MuyuPbReader *r, uint32_t *out);
int muyu_pb_read_bytes(MuyuPbReader *r, const uint8_t **out_ptr, uint32_t *out_len);
int muyu_pb_skip(MuyuPbReader *r, uint32_t wire);
void muyu_pb_write_varint(MuyuPbWriter *w, uint64_t v);
void muyu_pb_write_tag(MuyuPbWriter *w, uint32_t field, uint32_t wire);
void muyu_pb_write_bytes(MuyuPbWriter *w, uint32_t field, const uint8_t *data, size_t len);

/* ---- Orientation filter (integer mg units: 1 g = 1000 mg) ---- */
typedef enum {
    MUYU_ORIENT_NONE = 0,
    MUYU_ORIENT_TOP = 1,       /* 0 deg (landscape normal, camera up) */
    MUYU_ORIENT_RIGHT = 2,     /* 90 deg */
    MUYU_ORIENT_BOTTOM = 3,    /* 180 deg */
    MUYU_ORIENT_LEFT = 4,      /* 270 deg */
    MUYU_ORIENT_FLAT = 5,      /* face up/down */
} MuyuOrient;

typedef struct {
    MuyuOrient current;
    MuyuOrient candidate;
    uint64_t candidate_since_ms;
    uint32_t dwell_ms;
    uint8_t cover_locked;
} MuyuOrientFilter;

void muyu_orient_init(MuyuOrientFilter *f, uint32_t dwell_ms);
/* Returns 1 if `current` changed. ax/ay/az in milli-g (panel frame). */
int muyu_orient_update(MuyuOrientFilter *f, int32_t ax_mg, int32_t ay_mg, int32_t az_mg,
                       uint64_t now_ms, int cover_attached);
const char *muyu_orient_name(MuyuOrient o);

/* ---- ALS lux -> permille curve with smoothing & hysteresis ---- */
#define MUYU_ALS_HYSTERESIS_PERMILLE  30u

typedef struct {
    uint32_t lux;
    uint32_t permille;
} MuyuAlsPoint;

typedef struct {
    int32_t last_target;       /* -1 before first valid reading */
    uint32_t last_lux;
    uint8_t fault_latched;     /* boot-latched on invalid/error state */
    uint8_t valid;
    uint32_t updates;
} MuyuAlsFilter;

void muyu_als_init(MuyuAlsFilter *f);
uint32_t muyu_als_curve_permille(uint32_t lux);
/* Returns 1 if target moved (beyond hysteresis or first reading). 0 lux is valid darkness. */
int muyu_als_update(MuyuAlsFilter *f, uint32_t lux);
void muyu_als_latch_fault(MuyuAlsFilter *f);

/* ---- Fail-closed guard ---- */
typedef struct {
    uint32_t max_strikes;
    uint32_t strikes;
    uint8_t tripped;
} MuyuSensorGuard;

void muyu_guard_init(MuyuSensorGuard *g, uint32_t max_strikes);
int muyu_guard_allow(const MuyuSensorGuard *g);
void muyu_guard_result(MuyuSensorGuard *g, int ok);

/* ---- Read-only kern.unixnu_als_diag formatter (UniXNU-sheng 40f37b0 format) ---- */
typedef struct {
    int32_t als[16];
    int32_t qrtr[16];
    char qrtr_text[96];
    int32_t tftp[8];
    int32_t fastrpc[16];
} MuyuAlsDiagSnapshot;

/* Zero-poll pure formatter; never blocks or touches hardware. Returns byte count written (excl NUL). */
size_t muyu_als_diag_format(const MuyuAlsDiagSnapshot *s, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MUYU_SENSORS_CORE_H */
