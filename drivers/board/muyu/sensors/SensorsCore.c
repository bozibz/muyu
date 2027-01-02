/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 xiaomipad7pro-macos contributors. */
#include "SensorsCore.h"

#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif
#include <string.h>

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

/* ---- QRTR v1 ---- */

void muyu_qrtr_init(MuyuQrtrState *st, uint32_t local_node) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->local_node = local_node;
    st->remote_node = MUYU_QRTR_NODE_BCAST;
}

static uint32_t build_qrtr_ctrl(uint8_t *out, size_t cap, uint32_t type,
                                uint32_t src_node, uint32_t dst_node,
                                uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
    const uint32_t total = MUYU_QRTR_HDR_BYTES + MUYU_QRTR_CTRL_BYTES;
    if (!out || cap < total) return 0u;
    wr_le32(out + 0, MUYU_QRTR_VERSION_1);
    wr_le32(out + 4, type);
    wr_le32(out + 8, src_node);
    wr_le32(out + 12, MUYU_QRTR_PORT_CTRL);
    wr_le32(out + 16, 0u);
    wr_le32(out + 20, MUYU_QRTR_CTRL_BYTES);
    wr_le32(out + 24, dst_node);
    wr_le32(out + 28, MUYU_QRTR_PORT_CTRL);
    wr_le32(out + 32, type);
    wr_le32(out + 36, w0);
    wr_le32(out + 40, w1);
    wr_le32(out + 44, w2);
    wr_le32(out + 48, w3);
    return total;
}

uint32_t muyu_qrtr_build_hello(uint8_t *out, size_t cap, uint32_t src_node) {
    return build_qrtr_ctrl(out, cap, MUYU_QRTR_HELLO, src_node, MUYU_QRTR_NODE_BCAST, 0, 0, 0, 0);
}

uint32_t muyu_qrtr_build_resume_tx(uint8_t *out, size_t cap, uint32_t src_node,
                                   uint32_t dst_node, uint32_t client_node, uint32_t client_port) {
    return build_qrtr_ctrl(out, cap, MUYU_QRTR_RESUME_TX, src_node, dst_node,
                           client_node, client_port, 0, 0);
}

uint32_t muyu_qrtr_build_data(uint8_t *out, size_t cap,
                              uint32_t src_node, uint32_t src_port,
                              uint32_t dst_node, uint32_t dst_port,
                              uint32_t confirm_rx,
                              const uint8_t *payload, uint32_t payload_len) {
    if (!out) return 0u;
    const uint32_t aligned = (payload_len + 3u) & ~3u;
    if (aligned < payload_len) return 0u;
    if (payload_len > 0 && !payload) return 0u;
    if (cap < MUYU_QRTR_HDR_BYTES || aligned > cap - MUYU_QRTR_HDR_BYTES) return 0u;
    const uint32_t total = MUYU_QRTR_HDR_BYTES + aligned;
    wr_le32(out + 0, MUYU_QRTR_VERSION_1);
    wr_le32(out + 4, MUYU_QRTR_DATA);
    wr_le32(out + 8, src_node);
    wr_le32(out + 12, src_port);
    wr_le32(out + 16, confirm_rx);
    wr_le32(out + 20, payload_len);
    wr_le32(out + 24, dst_node);
    wr_le32(out + 28, dst_port);
    if (payload_len > 0) memcpy(out + MUYU_QRTR_HDR_BYTES, payload, payload_len);
    if (aligned > payload_len) {
        memset(out + MUYU_QRTR_HDR_BYTES + payload_len, 0, aligned - payload_len);
    }
    return total;
}

static void record_server(MuyuQrtrState *st, uint32_t svc, uint32_t inst, uint32_t node, uint32_t port) {
    for (uint32_t i = 0; i < MUYU_QRTR_MAX_SERVERS; ++i) {
        if (st->servers[i].valid && st->servers[i].service == svc && st->servers[i].instance == inst) {
            st->servers[i].node = node;
            st->servers[i].port = port;
            return;
        }
    }
    for (uint32_t i = 0; i < MUYU_QRTR_MAX_SERVERS; ++i) {
        if (!st->servers[i].valid) {
            st->servers[i].service = svc;
            st->servers[i].instance = inst;
            st->servers[i].node = node;
            st->servers[i].port = port;
            st->servers[i].valid = 1u;
            ++st->server_count;
            return;
        }
    }
}

static void remove_server(MuyuQrtrState *st, uint32_t svc, uint32_t inst, uint32_t node, uint32_t port) {
    for (uint32_t i = 0; i < MUYU_QRTR_MAX_SERVERS; ++i) {
        if (st->servers[i].valid && st->servers[i].service == svc && st->servers[i].instance == inst &&
            st->servers[i].node == node && st->servers[i].port == port) {
            st->servers[i].valid = 0u;
            if (st->server_count > 0) --st->server_count;
        }
    }
}

int muyu_qrtr_ingest(MuyuQrtrState *st, const uint8_t *buf, uint32_t len, MuyuQrtrRx *out) {
    if (!st || !buf || !out) return -1;
    memset(out, 0, sizeof(*out));
    if (len < MUYU_QRTR_HDR_BYTES) {
        ++st->rx_bad;
        return -1;
    }
    MuyuQrtrHdr h;
    h.version = rd_le32(buf + 0);
    h.type = rd_le32(buf + 4);
    h.src_node = rd_le32(buf + 8);
    h.src_port = rd_le32(buf + 12);
    h.confirm_rx = rd_le32(buf + 16);
    h.size = rd_le32(buf + 20);
    h.dst_node = rd_le32(buf + 24);
    h.dst_port = rd_le32(buf + 28);
    if (h.version != MUYU_QRTR_VERSION_1 || h.size > len - MUYU_QRTR_HDR_BYTES) {
        ++st->rx_bad;
        return -1;
    }
    ++st->rx_packets;
    out->hdr = h;
    out->payload = buf + MUYU_QRTR_HDR_BYTES;
    out->payload_len = h.size;

    if (h.type == MUYU_QRTR_DATA) {
        ++st->rx_data;
        if (h.confirm_rx != 0u) out->need_resume_tx = 1u;
        return 0;
    }
    if (h.type == MUYU_QRTR_HELLO || h.type == MUYU_QRTR_PING) {
        st->remote_node = h.src_node;
        st->hello_rx = 1u;
        out->need_hello_reply = 1u;
        return 0;
    }
    if (h.type == MUYU_QRTR_NEW_SERVER || h.type == MUYU_QRTR_DEL_SERVER) {
        if (h.size < MUYU_QRTR_CTRL_BYTES) {
            ++st->rx_bad;
            return -1;
        }
        const uint32_t svc = rd_le32(out->payload + 4);
        const uint32_t inst = rd_le32(out->payload + 8);
        const uint32_t node = rd_le32(out->payload + 12);
        const uint32_t port = rd_le32(out->payload + 16);
        if (h.type == MUYU_QRTR_NEW_SERVER) {
            record_server(st, svc, inst, node, port);
        } else {
            remove_server(st, svc, inst, node, port);
        }
        return 0;
    }
    if (h.type == MUYU_QRTR_BYE) {
        for (uint32_t i = 0; i < MUYU_QRTR_MAX_SERVERS; ++i) {
            if (st->servers[i].valid && st->servers[i].node == h.src_node) {
                st->servers[i].valid = 0u;
                if (st->server_count > 0) --st->server_count;
            }
        }
        return 0;
    }
    return 0;
}

const MuyuQrtrService *muyu_qrtr_find_server(const MuyuQrtrState *st, uint32_t service) {
    if (!st) return NULL;
    for (uint32_t i = 0; i < MUYU_QRTR_MAX_SERVERS; ++i) {
        if (st->servers[i].valid && st->servers[i].service == service) {
            return &st->servers[i];
        }
    }
    return NULL;
}

/* ---- QMI ---- */

int muyu_qmi_parse(const uint8_t *buf, uint32_t len, MuyuQmiMsg *out) {
    if (!buf || !out || len < MUYU_QMI_HDR_BYTES) return -1;
    const uint16_t tlv_len = rd_le16(buf + 5);
    if ((uint32_t)tlv_len > len - MUYU_QMI_HDR_BYTES) return -1;
    out->type = buf[0];
    out->txn = rd_le16(buf + 1);
    out->msg_id = rd_le16(buf + 3);
    out->tlvs = buf + MUYU_QMI_HDR_BYTES;
    out->tlv_len = tlv_len;
    return 0;
}

const uint8_t *muyu_qmi_find_tlv(const MuyuQmiMsg *msg, uint8_t tlv_type, uint32_t *out_len) {
    if (!msg || !msg->tlvs) return NULL;
    uint32_t pos = 0;
    while (msg->tlv_len - pos >= 3u) {
        const uint8_t t = msg->tlvs[pos];
        const uint16_t l = rd_le16(msg->tlvs + pos + 1u);
        if (msg->tlv_len - (pos + 3u) < (uint32_t)l) return NULL;
        if (t == tlv_type) {
            if (out_len) *out_len = l;
            return msg->tlvs + pos + 3u;
        }
        pos += 3u + (uint32_t)l;
    }
    return NULL;
}

uint32_t muyu_qmi_build_hdr(uint8_t *out, size_t cap, uint8_t type,
                            uint16_t txn, uint16_t msg_id, uint16_t tlv_len) {
    if (!out || cap < MUYU_QMI_HDR_BYTES) return 0u;
    out[0] = type;
    wr_le16(out + 1, txn);
    wr_le16(out + 3, msg_id);
    wr_le16(out + 5, tlv_len);
    return MUYU_QMI_HDR_BYTES;
}

/* ---- Minimal Protobuf ---- */

int muyu_pb_read_varint(MuyuPbReader *r, uint64_t *out) {
    if (!r || !out) return -1;
    uint64_t val = 0;
    unsigned shift = 0;
    while (r->pos < r->len) {
        const uint8_t b = r->p[r->pos++];
        val |= ((uint64_t)(b & 0x7fu)) << shift;
        if ((b & 0x80u) == 0u) {
            *out = val;
            return 0;
        }
        shift += 7u;
        if (shift >= 64u) return -1;
    }
    return -1;
}

int muyu_pb_read_tag(MuyuPbReader *r, uint32_t *field, uint32_t *wire) {
    uint64_t tag = 0;
    if (muyu_pb_read_varint(r, &tag) != 0) return -1;
    const uint32_t fn = (uint32_t)(tag >> 3);
    if (fn == 0u) return -1;
    if (field) *field = fn;
    if (wire) *wire = (uint32_t)(tag & 0x07u);
    return 0;
}

int muyu_pb_read_fixed32(MuyuPbReader *r, uint32_t *out) {
    if (!r || !out || r->len - r->pos < 4u) return -1;
    *out = rd_le32(r->p + r->pos);
    r->pos += 4u;
    return 0;
}

int muyu_pb_read_bytes(MuyuPbReader *r, const uint8_t **out_ptr, uint32_t *out_len) {
    uint64_t n = 0;
    if (muyu_pb_read_varint(r, &n) != 0) return -1;
    if (n > (uint64_t)(r->len - r->pos)) return -1;
    if (out_ptr) *out_ptr = r->p + r->pos;
    if (out_len) *out_len = (uint32_t)n;
    r->pos += (size_t)n;
    return 0;
}

int muyu_pb_skip(MuyuPbReader *r, uint32_t wire) {
    uint64_t tmp = 0;
    switch (wire) {
    case 0u: return muyu_pb_read_varint(r, &tmp);
    case 1u:
        if (r->len - r->pos < 8u) return -1;
        r->pos += 8u;
        return 0;
    case 2u: return muyu_pb_read_bytes(r, NULL, NULL);
    case 5u:
        if (r->len - r->pos < 4u) return -1;
        r->pos += 4u;
        return 0;
    default:
        return -1;
    }
}

void muyu_pb_write_varint(MuyuPbWriter *w, uint64_t v) {
    if (!w || w->overflow) return;
    do {
        if (w->pos >= w->cap) {
            w->overflow = 1u;
            return;
        }
        uint8_t b = (uint8_t)(v & 0x7fu);
        v >>= 7;
        if (v != 0u) b |= 0x80u;
        w->p[w->pos++] = b;
    } while (v != 0u);
}

void muyu_pb_write_tag(MuyuPbWriter *w, uint32_t field, uint32_t wire) {
    muyu_pb_write_varint(w, ((uint64_t)field << 3) | (uint64_t)(wire & 0x07u));
}

void muyu_pb_write_bytes(MuyuPbWriter *w, uint32_t field, const uint8_t *data, size_t len) {
    if (!w || w->overflow) return;
    muyu_pb_write_tag(w, field, 2u);
    muyu_pb_write_varint(w, (uint64_t)len);
    if (w->overflow || len > w->cap - w->pos) {
        w->overflow = 1u;
        return;
    }
    if (len > 0 && data) memcpy(w->p + w->pos, data, len);
    w->pos += len;
}

/* ---- Orientation filter (integer milli-g, no FP) ---- */

static uint32_t uabs32(int32_t x) {
    return x < 0 ? (uint32_t)(0u - (uint32_t)x) : (uint32_t)x;
}

void muyu_orient_init(MuyuOrientFilter *f, uint32_t dwell_ms) {
    if (!f) return;
    memset(f, 0, sizeof(*f));
    f->current = MUYU_ORIENT_NONE;
    f->candidate = MUYU_ORIENT_NONE;
    f->dwell_ms = dwell_ms;
}

static MuyuOrient classify_pose(int32_t ax_mg, int32_t ay_mg, int32_t az_mg) {
    const uint32_t absx = uabs32(ax_mg);
    const uint32_t absy = uabs32(ay_mg);
    const uint32_t absz = uabs32(az_mg);
    /* Flat threshold: |az| dominates (> 750 mg) and tilt axes small (< 450 mg). */
    if (absz >= 750u && absx < 450u && absy < 450u) {
        return MUYU_ORIENT_FLAT;
    }
    /* Hysteresis band: require dominant axis >= 600 mg. */
    if (absy >= absx && absy >= 600u) {
        return ay_mg > 0 ? MUYU_ORIENT_TOP : MUYU_ORIENT_BOTTOM;
    }
    if (absx > absy && absx >= 600u) {
        return ax_mg > 0 ? MUYU_ORIENT_RIGHT : MUYU_ORIENT_LEFT;
    }
    return MUYU_ORIENT_NONE;
}

int muyu_orient_update(MuyuOrientFilter *f, int32_t ax_mg, int32_t ay_mg, int32_t az_mg,
                       uint64_t now_ms, int cover_attached) {
    if (!f) return 0;
    f->cover_locked = cover_attached ? 1u : 0u;
    if (cover_attached) {
        /* Keyboard cover dock locks orientation to landscape normal (TOP). */
        f->candidate = MUYU_ORIENT_TOP;
        f->candidate_since_ms = now_ms;
        if (f->current != MUYU_ORIENT_TOP) {
            f->current = MUYU_ORIENT_TOP;
            return 1;
        }
        return 0;
    }
    const MuyuOrient pose = classify_pose(ax_mg, ay_mg, az_mg);
    if (pose == MUYU_ORIENT_NONE || pose == f->current) {
        f->candidate = f->current;
        f->candidate_since_ms = now_ms;
        return 0;
    }
    if (pose != f->candidate) {
        f->candidate = pose;
        f->candidate_since_ms = now_ms;
        return 0;
    }
    if (now_ms - f->candidate_since_ms >= (uint64_t)f->dwell_ms) {
        f->current = pose;
        return 1;
    }
    return 0;
}

const char *muyu_orient_name(MuyuOrient o) {
    switch (o) {
    case MUYU_ORIENT_TOP: return "normal";
    case MUYU_ORIENT_RIGHT: return "right-up";
    case MUYU_ORIENT_BOTTOM: return "bottom-up";
    case MUYU_ORIENT_LEFT: return "left-up";
    case MUYU_ORIENT_FLAT: return "flat";
    default: return "none";
    }
}

/* ---- ALS curve ---- */

static const MuyuAlsPoint kAlsCurve[] = {
    {0u, 80u},      /* 0 lux is valid darkness */
    {10u, 150u},
    {50u, 280u},
    {200u, 450u},
    {500u, 650u},
    {1000u, 820u},
    {5000u, 1000u},
};

void muyu_als_init(MuyuAlsFilter *f) {
    if (!f) return;
    memset(f, 0, sizeof(*f));
    f->last_target = -1;
}

uint32_t muyu_als_curve_permille(uint32_t lux) {
    const size_t n = sizeof(kAlsCurve) / sizeof(kAlsCurve[0]);
    if (lux <= kAlsCurve[0].lux) return kAlsCurve[0].permille;
    if (lux >= kAlsCurve[n - 1].lux) return kAlsCurve[n - 1].permille;
    for (size_t i = 0; i + 1u < n; ++i) {
        const MuyuAlsPoint a = kAlsCurve[i];
        const MuyuAlsPoint b = kAlsCurve[i + 1u];
        if (lux >= a.lux && lux <= b.lux) {
            const uint32_t span = b.lux - a.lux;
            const uint32_t dx = lux - a.lux;
            const uint32_t dy = b.permille - a.permille;
            return a.permille + (uint32_t)(((uint64_t)dx * dy) / span);
        }
    }
    return kAlsCurve[n - 1].permille;
}

int muyu_als_update(MuyuAlsFilter *f, uint32_t lux) {
    if (!f || f->fault_latched) return 0;
    const uint32_t raw = muyu_als_curve_permille(lux);
    f->last_lux = lux;
    f->valid = 1u;
    if (f->last_target < 0) {
        f->last_target = (int32_t)raw;
        ++f->updates;
        return 1;
    }
    const uint32_t prev = (uint32_t)f->last_target;
    const uint32_t diff = (raw >= prev) ? (raw - prev) : (prev - raw);
    if (diff >= MUYU_ALS_HYSTERESIS_PERMILLE) {
        f->last_target = (int32_t)raw;
        ++f->updates;
        return 1;
    }
    return 0;
}

void muyu_als_latch_fault(MuyuAlsFilter *f) {
    if (!f) return;
    f->fault_latched = 1u;
    f->valid = 0u;
    f->last_target = -1;
}

/* ---- Guard ---- */

void muyu_guard_init(MuyuSensorGuard *g, uint32_t max_strikes) {
    if (!g) return;
    g->max_strikes = max_strikes ? max_strikes : 3u;
    g->strikes = 0u;
    g->tripped = 0u;
}

int muyu_guard_allow(const MuyuSensorGuard *g) {
    if (!g || g->tripped) return 0;
    return 1;
}

void muyu_guard_result(MuyuSensorGuard *g, int ok) {
    if (!g || g->tripped) return;
    if (ok) {
        g->strikes = 0u;
        return;
    }
    if (++g->strikes >= g->max_strikes) {
        g->tripped = 1u;
    }
}

/* ---- Read-only kern.unixnu_als_diag formatter (UniXNU-sheng 40f37b0) ---- */

size_t muyu_als_diag_format(const MuyuAlsDiagSnapshot *s, char *out, size_t cap) {
    if (!s || !out || cap == 0) return 0;
    size_t at = 0;
    out[0] = '\0';

    int n = snprintf(
        out + at, cap - at,
        "als: m=%d st=%d n=%d:%d rx=%d err=%d smp=%d tx=%d mlux=%d sm=%d nits=%d upd=%d sup=%d man=%d on=%d txe=%d\n",
        s->als[0], s->als[1], s->als[2], s->als[3], s->als[4], s->als[5], s->als[6], s->als[7],
        s->als[8], s->als[9], s->als[10], s->als[11], s->als[12], s->als[13], s->als[14], s->als[15]);
    if (n > 0) at += (size_t)n < cap - at ? (size_t)n : cap - at - 1u;

    if (at + 1u < cap) {
        n = snprintf(
            out + at, cap - at,
            "qrtr: st=%d rx=%d data=%d bad=%d tx=%d ref=%d req=%d ans=%d node=%d svc=%d up=%d dn=%d unrt=%d last=%x\n",
            s->qrtr[0], s->qrtr[1], s->qrtr[2], s->qrtr[3], s->qrtr[4], s->qrtr[5], s->qrtr[6],
            s->qrtr[7], s->qrtr[8], s->qrtr[9], s->qrtr[10], s->qrtr[11], s->qrtr[12], s->qrtr[13]);
        if (n > 0) at += (size_t)n < cap - at ? (size_t)n : cap - at - 1u;
    }

    if (s->qrtr_text[0] && at + 1u < cap) {
        n = snprintf(out + at, cap - at, "qrtr-svc: %.95s\n", s->qrtr_text);
        if (n > 0) at += (size_t)n < cap - at ? (size_t)n : cap - at - 1u;
    }

    if (at + 1u < cap) {
        n = snprintf(
            out + at, cap - at,
            "tftp: att=%d rrq=%d wrq=%d srv=%d eno=%d rx=%d\n",
            s->tftp[0], s->tftp[1], s->tftp[2], s->tftp[3], s->tftp[4], s->tftp[5]);
        if (n > 0) at += (size_t)n < cap - at ? (size_t)n : cap - at - 1u;
    }

    if (at + 1u < cap) {
        n = snprintf(
            out + at, cap - at,
            "fastrpc: st=%d rv=%d cb=%d rx=%d flis=%d hit=%d miss=%d wr=%d dma=%x heap=%x up=%d def=%d tx=%d sc=%x h=%x ro=%d\n",
            s->fastrpc[0], s->fastrpc[1], s->fastrpc[2], s->fastrpc[3], s->fastrpc[4], s->fastrpc[5],
            s->fastrpc[6], s->fastrpc[7], s->fastrpc[8], s->fastrpc[9], s->fastrpc[10], s->fastrpc[11],
            s->fastrpc[12], s->fastrpc[13], s->fastrpc[14], s->fastrpc[15]);
        if (n > 0) at += (size_t)n < cap - at ? (size_t)n : cap - at - 1u;
    }

    out[at] = '\0';
    return at;
}
