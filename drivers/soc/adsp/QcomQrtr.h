/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room freestanding C11 IPC router (QRTR v1), QMI framing, and QMI service locator
 * (service 0x40, instance 0x101) for Xiaomi Pad 7 Pro (muyu, SM8635 / cliffs) ADSP "IPCRTR".
 * Zero allocation, zero waiting; every packet is bounds-checked before access. */
#ifndef QCOM_QRTR_H
#define QCOM_QRTR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QCOM_QRTR_VERSION_1        1u
#define QCOM_QRTR_HEADER           32u
#define QCOM_QRTR_CTRL_BYTES       20u
#define QCOM_QRTR_MAX_PACKET       1200u
#define QCOM_QRTR_PORT_CTRL        0xfffffffeu
#define QCOM_QRTR_NODE_BROADCAST   0xffffffffu
#define QCOM_QRTR_MAX_LOCAL        12u
#define QCOM_QRTR_MAX_REMOTE       32u

enum {
    QCOM_QRTR_DATA       = 1,
    QCOM_QRTR_HELLO      = 2,
    QCOM_QRTR_BYE        = 3,
    QCOM_QRTR_NEW_SERVER = 4,
    QCOM_QRTR_DEL_SERVER = 5,
    QCOM_QRTR_DEL_CLIENT = 6,
    QCOM_QRTR_RESUME_TX  = 7,
    QCOM_QRTR_EXIT       = 8,
    QCOM_QRTR_PING       = 9,
    QCOM_QRTR_NEW_LOOKUP = 10,
    QCOM_QRTR_DEL_LOOKUP = 11,
};

typedef struct QcomQrtr QcomQrtr;
typedef int (*QcomQrtrSend)(void *context, const uint8_t *packet, uint32_t length);
typedef void (*QcomQrtrReceive)(void *context, QcomQrtr *q, uint32_t port, uint32_t node,
                                uint32_t from_port, const uint8_t *data, uint32_t length);
typedef void (*QcomQrtrServiceEvent)(void *context, QcomQrtr *q, uint32_t service, uint32_t instance,
                                     uint32_t node, uint32_t port, int added);

struct QcomQrtr {
    uint32_t local_node;
    uint32_t remote_node;
    uint8_t  hello_sent;
    uint8_t  hello_received;
    uint8_t  hello_pending;     /* local HELLO failed admission on this link */
    QcomQrtrSend send;
    void *send_context;
    struct {
        uint32_t service;
        uint32_t instance;
        uint32_t port;
        uint8_t announce_pending; /* bit 0 direct, bit 1 broadcast */
        QcomQrtrReceive receive;
        void *context;
    } local[QCOM_QRTR_MAX_LOCAL];
    uint32_t local_count;
    struct {
        uint32_t service;
        uint32_t instance;
        uint32_t node;
        uint32_t port;
    } remote[QCOM_QRTR_MAX_REMOTE];
    uint32_t remote_count;
    QcomQrtrServiceEvent service_hook;
    void *service_hook_context;
    QcomQrtrReceive data_hook;
    void *data_hook_context;
    uint32_t rx_packets;
    uint32_t rx_data;
    uint32_t rx_bad;
    uint32_t rx_unrouted;
    uint32_t tx_packets;
    uint32_t tx_refused;
    uint32_t resumes_sent;
};

static inline uint16_t qcom_qrtr_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t qcom_qrtr_le32(const uint8_t *p)
{
    return (uint32_t)qcom_qrtr_le16(p) | ((uint32_t)qcom_qrtr_le16(p + 2) << 16);
}

static inline void qcom_qrtr_put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void qcom_qrtr_put32(uint8_t *p, uint32_t v)
{
    qcom_qrtr_put16(p, v);
    qcom_qrtr_put16(p + 2, v >> 16);
}

static inline void qcom_qrtr_init(QcomQrtr *q, uint32_t local_node, QcomQrtrSend send, void *send_context)
{
    if (!q) return;
    for (size_t i = 0; i < sizeof(*q); ++i) ((uint8_t *)q)[i] = 0;
    q->local_node = local_node;
    q->remote_node = QCOM_QRTR_NODE_BROADCAST;
    q->send = send;
    q->send_context = send_context;
}

static inline void qcom_qrtr_reset_link(QcomQrtr *q)
{
    if (!q) return;
    if (q->service_hook) {
        for (uint32_t i = 0; i < q->remote_count; ++i) {
            q->service_hook(q->service_hook_context, q, q->remote[i].service, q->remote[i].instance,
                            q->remote[i].node, q->remote[i].port, 0);
        }
    }
    q->hello_sent = 0;
    q->hello_received = 0;
    q->hello_pending = 0;
    for (uint32_t i = 0; i < q->local_count; ++i) q->local[i].announce_pending = 0;
    q->remote_count = 0;
    q->remote_node = QCOM_QRTR_NODE_BROADCAST;
}

static inline int qcom_qrtr_emit(QcomQrtr *q, uint32_t type, uint32_t from_port,
                                 uint32_t node, uint32_t port,
                                 const uint8_t *data, uint32_t length)
{
    if (!q || !q->send) return -1;
    if (length > 0u && !data) return -1;
    const uint32_t padded = (length + 3u) & ~3u;
    if (padded < length || padded > QCOM_QRTR_MAX_PACKET - QCOM_QRTR_HEADER) return -1;
    uint8_t packet[QCOM_QRTR_MAX_PACKET];
    qcom_qrtr_put32(packet + 0, QCOM_QRTR_VERSION_1);
    qcom_qrtr_put32(packet + 4, type);
    qcom_qrtr_put32(packet + 8, q->local_node);
    qcom_qrtr_put32(packet + 12, from_port);
    qcom_qrtr_put32(packet + 16, 0u);
    qcom_qrtr_put32(packet + 20, length);
    qcom_qrtr_put32(packet + 24, node);
    qcom_qrtr_put32(packet + 28, port);
    for (uint32_t i = 0; i < padded; ++i) {
        packet[QCOM_QRTR_HEADER + i] = i < length ? data[i] : 0u;
    }
    if (q->send(q->send_context, packet, QCOM_QRTR_HEADER + padded) != 0) {
        q->tx_refused++;
        return -1;
    }
    q->tx_packets++;
    return 0;
}

static inline int qcom_qrtr_control(QcomQrtr *q, uint32_t command, const uint32_t words[4])
{
    uint8_t pkt[QCOM_QRTR_CTRL_BYTES];
    for (size_t i = 0; i < sizeof(pkt); ++i) pkt[i] = 0u;
    qcom_qrtr_put32(pkt, command);
    for (unsigned i = 0; words && i < 4u; ++i) {
        qcom_qrtr_put32(pkt + 4u + 4u * i, words[i]);
    }
    return qcom_qrtr_emit(q, command, QCOM_QRTR_PORT_CTRL, q->remote_node,
                          QCOM_QRTR_PORT_CTRL, pkt, sizeof(pkt));
}

static inline void qcom_qrtr_send_announcement(QcomQrtr *q, unsigned i)
{
    if (!q || i >= q->local_count || !q->local[i].announce_pending || q->hello_pending) return;
    const uint32_t words[4] = {
        q->local[i].service, q->local[i].instance, q->local_node, q->local[i].port
    };
    if (q->local[i].announce_pending & 1u) {
        if (qcom_qrtr_control(q, QCOM_QRTR_NEW_SERVER, words)) return;
        q->local[i].announce_pending &= ~1u;
    }
    if (q->local[i].announce_pending & 2u) {
        uint8_t pkt[QCOM_QRTR_CTRL_BYTES];
        qcom_qrtr_put32(pkt, QCOM_QRTR_NEW_SERVER);
        for (unsigned k = 0; k < 4u; ++k) {
            qcom_qrtr_put32(pkt + 4u + 4u * k, words[k]);
        }
        if (!qcom_qrtr_emit(q, QCOM_QRTR_NEW_SERVER, QCOM_QRTR_PORT_CTRL,
                            QCOM_QRTR_NODE_BROADCAST, QCOM_QRTR_PORT_CTRL, pkt, sizeof(pkt)))
            q->local[i].announce_pending &= ~2u;
    }
}

static inline void qcom_qrtr_announce(QcomQrtr *q, unsigned i)
{
    if (!q || i >= q->local_count || !q->local[i].service) return;
    q->local[i].announce_pending = q->remote_node == QCOM_QRTR_NODE_BROADCAST ? 1u : 3u;
    qcom_qrtr_send_announcement(q, i);
}

static inline int qcom_qrtr_add_service(QcomQrtr *q, uint32_t service, uint32_t instance,
                                        uint32_t port, QcomQrtrReceive receive, void *context)
{
    if (!q || !receive || port == QCOM_QRTR_PORT_CTRL) return -1;
    for (uint32_t i = 0; i < q->local_count; ++i) {
        if (q->local[i].port == port) {
            q->local[i].service = service;
            q->local[i].instance = instance;
            q->local[i].announce_pending = 0;
            q->local[i].receive = receive;
            q->local[i].context = context;
            if (q->hello_received) qcom_qrtr_announce(q, i);
            return 0;
        }
    }
    if (q->local_count == QCOM_QRTR_MAX_LOCAL) return -1;
    const unsigned i = q->local_count++;
    q->local[i].service = service;
    q->local[i].instance = instance;
    q->local[i].port = port;
    q->local[i].announce_pending = 0;
    q->local[i].receive = receive;
    q->local[i].context = context;
    if (q->hello_received) qcom_qrtr_announce(q, i);
    return 0;
}

static inline int qcom_qrtr_remove_port(QcomQrtr *q, uint32_t port)
{
    if (!q || port == QCOM_QRTR_PORT_CTRL) return -1;
    for (uint32_t i = 0; i < q->local_count; ++i) {
        if (q->local[i].port == port) {
            q->local[i] = q->local[--q->local_count];
            return 0;
        }
    }
    return -1;
}

static inline void qcom_qrtr_start(QcomQrtr *q)
{
    if (!q) return;
    if (qcom_qrtr_control(q, QCOM_QRTR_HELLO, NULL) == 0) q->hello_sent = 1u;
    q->hello_pending = !q->hello_sent;
}

static inline int qcom_qrtr_find_remote(const QcomQrtr *q, uint32_t service)
{
    if (!q) return -1;
    for (uint32_t i = 0; i < q->remote_count; ++i) {
        if (q->remote[i].service == service) return (int)i;
    }
    return -1;
}

static inline void qcom_qrtr_set_service_hook(QcomQrtr *q, QcomQrtrServiceEvent hook, void *context)
{
    if (!q) return;
    q->service_hook = hook;
    q->service_hook_context = context;
}

static inline void qcom_qrtr_set_data_hook(QcomQrtr *q, QcomQrtrReceive hook, void *context)
{
    if (!q) return;
    q->data_hook = hook;
    q->data_hook_context = context;
}

static inline void qcom_qrtr_remote_server(QcomQrtr *q, const uint8_t *w, int add)
{
    const uint32_t service = qcom_qrtr_le32(w);
    const uint32_t instance = qcom_qrtr_le32(w + 4);
    const uint32_t node = qcom_qrtr_le32(w + 8);
    const uint32_t port = qcom_qrtr_le32(w + 12);
    if (!service && !instance && !node && !port) return;
    for (uint32_t i = 0; i < q->remote_count; ++i) {
        if (q->remote[i].node != node || q->remote[i].port != port) continue;
        if (add) {
            q->remote[i].service = service;
            q->remote[i].instance = instance;
            if (q->service_hook) {
                q->service_hook(q->service_hook_context, q, service, instance, node, port, 1);
            }
            return;
        }
        const uint32_t old_svc = q->remote[i].service;
        const uint32_t old_inst = q->remote[i].instance;
        q->remote[i] = q->remote[--q->remote_count];
        if (q->service_hook) {
            q->service_hook(q->service_hook_context, q, old_svc, old_inst, node, port, 0);
        }
        return;
    }
    if (!add || q->remote_count == QCOM_QRTR_MAX_REMOTE) return;
    q->remote[q->remote_count].service = service;
    q->remote[q->remote_count].instance = instance;
    q->remote[q->remote_count].node = node;
    q->remote[q->remote_count].port = port;
    q->remote_count++;
    if (q->service_hook) {
        q->service_hook(q->service_hook_context, q, service, instance, node, port, 1);
    }
}

static inline int qcom_qrtr_receive(QcomQrtr *q, const uint8_t *packet, uint32_t length)
{
    if (!q || !packet || length < QCOM_QRTR_HEADER || qcom_qrtr_le32(packet) != QCOM_QRTR_VERSION_1) {
        if (q) q->rx_bad++;
        return -1;
    }
    const uint32_t type = qcom_qrtr_le32(packet + 4);
    const uint32_t src_node = qcom_qrtr_le32(packet + 8);
    const uint32_t src_port = qcom_qrtr_le32(packet + 12);
    const uint32_t confirm = qcom_qrtr_le32(packet + 16);
    const uint32_t size = qcom_qrtr_le32(packet + 20);
    const uint32_t dst_node = qcom_qrtr_le32(packet + 24);
    const uint32_t dst_port = qcom_qrtr_le32(packet + 28);
    if (size > length - QCOM_QRTR_HEADER) {
        q->rx_bad++;
        return -1;
    }
    const uint8_t *data = packet + QCOM_QRTR_HEADER;
    q->rx_packets++;
    if (type == QCOM_QRTR_DATA) {
        q->rx_data++;
        unsigned i = 0;
        while (i < q->local_count && q->local[i].port != dst_port) ++i;
        if (i < q->local_count) {
            q->local[i].receive(q->local[i].context, q, dst_port, src_node, src_port, data, size);
        } else if (q->data_hook) {
            q->data_hook(q->data_hook_context, q, dst_port, src_node, src_port, data, size);
        } else {
            q->rx_unrouted++;
        }
        if (confirm) {
            uint8_t ctrl[QCOM_QRTR_CTRL_BYTES];
            for (size_t k = 0; k < sizeof(ctrl); ++k) ctrl[k] = 0u;
            qcom_qrtr_put32(ctrl + 0, QCOM_QRTR_RESUME_TX);
            qcom_qrtr_put32(ctrl + 4, dst_node);
            qcom_qrtr_put32(ctrl + 8, dst_port);
            if (qcom_qrtr_emit(q, QCOM_QRTR_RESUME_TX, QCOM_QRTR_PORT_CTRL, src_node,
                               QCOM_QRTR_PORT_CTRL, ctrl, sizeof(ctrl)) == 0) {
                q->resumes_sent++;
            }
        }
        return 0;
    }
    if (size < 4u) {
        q->rx_bad++;
        return -1;
    }
    switch (type) {
    case QCOM_QRTR_HELLO:
        q->remote_node = src_node;
        if (!q->hello_sent) qcom_qrtr_start(q);
        q->hello_received = 1u;
        for (unsigned i = 0; i < q->local_count; ++i) qcom_qrtr_announce(q, i);
        break;
    case QCOM_QRTR_NEW_SERVER:
    case QCOM_QRTR_DEL_SERVER:
        if (size < QCOM_QRTR_CTRL_BYTES) {
            q->rx_bad++;
            return -1;
        }
        qcom_qrtr_remote_server(q, data + 4, type == QCOM_QRTR_NEW_SERVER);
        break;
    case QCOM_QRTR_NEW_LOOKUP:
        if (size < QCOM_QRTR_CTRL_BYTES) {
            q->rx_bad++;
            return -1;
        }
        {
            const uint32_t svc = qcom_qrtr_le32(data + 4);
            for (unsigned i = 0; i < q->local_count; ++i) {
                if (q->local[i].service && q->local[i].service == svc) qcom_qrtr_announce(q, i);
            }
        }
        break;
    case QCOM_QRTR_BYE:
        qcom_qrtr_reset_link(q);
        break;
    default:
        break;
    }
    return 0;
}

static inline int qcom_qrtr_send_data(QcomQrtr *q, uint32_t from_port, uint32_t node,
                                      uint32_t port, const uint8_t *data, uint32_t length)
{
    return qcom_qrtr_emit(q, QCOM_QRTR_DATA, from_port, node, port, data, length);
}

static inline void qcom_qrtr_format_services(const QcomQrtr *q, char *out, size_t cap)
{
    static const char kHex[] = "0123456789abcdef";
    if (!out || cap == 0u) return;
    out[0] = '\0';
    if (!q) return;
    size_t at = 0u;
    for (uint32_t i = 0; i < q->remote_count && at + 4u < cap; ++i) {
        if (at > 0u) out[at++] = ' ';
        uint32_t vals[2] = {q->remote[i].service, q->remote[i].instance};
        for (unsigned v = 0; v < 2u; ++v) {
            if (v == 1u) {
                if (at + 1u >= cap) break;
                out[at++] = ':';
            }
            char digits[8];
            unsigned n = 0u;
            uint32_t x = vals[v];
            do {
                digits[n++] = kHex[x & 15u];
                x >>= 4;
            } while (x && n < 8u);
            while (n && at + 1u < cap) out[at++] = digits[--n];
        }
    }
    out[at] = '\0';
}

/* ---- QMI framing ---- */
#define QCOM_QMI_HEADER 7u
enum {
    QCOM_QMI_REQUEST    = 0,
    QCOM_QMI_RESPONSE   = 2,
    QCOM_QMI_INDICATION = 4,
};

typedef struct {
    uint8_t  type;
    uint16_t transaction;
    uint16_t message;
    const uint8_t *tlvs;
    uint32_t length;
} QcomQmiMessage;

static inline int qcom_qmi_parse(const uint8_t *data, uint32_t length, QcomQmiMessage *m)
{
    if (!data || !m || length < QCOM_QMI_HEADER) return -1;
    m->type = data[0];
    m->transaction = qcom_qrtr_le16(data + 1);
    m->message = qcom_qrtr_le16(data + 3);
    m->length = qcom_qrtr_le16(data + 5);
    if (m->length > length - QCOM_QMI_HEADER) return -1;
    m->tlvs = data + QCOM_QMI_HEADER;
    return 0;
}

static inline const uint8_t *qcom_qmi_tlv(const QcomQmiMessage *m, uint8_t type, uint32_t *size)
{
    if (!m || !m->tlvs) return NULL;
    for (uint32_t at = 0; at + 3u <= m->length;) {
        const uint32_t n = qcom_qrtr_le16(m->tlvs + at + 1);
        if (n > m->length - at - 3u) return NULL;
        if (m->tlvs[at] == type) {
            if (size) *size = n;
            return m->tlvs + at + 3u;
        }
        at += 3u + n;
    }
    return NULL;
}

/* ---- QMI Service Locator (service 0x40, instance 0x101) ---- */
#define QCOM_SERVLOC_SERVICE         0x40u
#define QCOM_SERVLOC_INSTANCE        0x101u
#define QCOM_SERVLOC_GET_DOMAIN_LIST 0x21u
#define QCOM_SERVLOC_NAME_MAX        64u
#define QCOM_SERVLOC_LIST_MAX        32u

typedef struct {
    const char *domain;
    uint32_t instance;
    const char *const *services;
} QcomPdDomain;

static inline int qcom_servloc_same(const char *a, const uint8_t *b, uint32_t n)
{
    uint32_t i = 0u;
    for (; i < n && a[i]; ++i) {
        if ((uint8_t)a[i] != b[i]) return 0;
    }
    return i == n && !a[i];
}

static inline int qcom_servloc_provides(const QcomPdDomain *d, const uint8_t *name, uint32_t n)
{
    if (qcom_servloc_same("tms/servreg", name, n)) return 1;
    for (unsigned i = 0; d->services && d->services[i]; ++i) {
        if (qcom_servloc_same(d->services[i], name, n)) return 1;
    }
    return 0;
}

static inline uint32_t qcom_servloc_answer(const QcomPdDomain *domains, unsigned count,
                                           const uint8_t *request, uint32_t length,
                                           uint8_t *out, uint32_t capacity)
{
    if (!domains || !request || !out) return 0u;
    QcomQmiMessage m;
    uint32_t name_size = 0u, offset_size = 0u;
    if (qcom_qmi_parse(request, length, &m) != 0 ||
        m.type != QCOM_QMI_REQUEST ||
        m.message != QCOM_SERVLOC_GET_DOMAIN_LIST) {
        return 0u;
    }
    const uint8_t *name = qcom_qmi_tlv(&m, 0x01u, &name_size);
    const uint8_t *skip = qcom_qmi_tlv(&m, 0x10u, &offset_size);
    if (!name || name_size > QCOM_SERVLOC_NAME_MAX || (skip && offset_size != 4u)) return 0u;
    while (name_size && !name[name_size - 1u]) --name_size;
    const uint32_t first = skip ? qcom_qrtr_le32(skip) : 0u;
    if (capacity < QCOM_QMI_HEADER + 7u + 5u + 5u + 4u) return 0u;
    uint8_t *p = out + QCOM_QMI_HEADER;
    p[0] = 0x02u;
    qcom_qrtr_put16(p + 1, 4u);
    qcom_qrtr_put32(p + 3, 0u);
    p += 7u;
    uint32_t total = 0u, listed = 0u;
    uint8_t *list = p + 5u + 5u;
    uint8_t *entry = list + 4u;
    for (unsigned i = 0; i < count; ++i) {
        if (!domains[i].domain || !qcom_servloc_provides(&domains[i], name, name_size)) continue;
        const uint32_t index = total++;
        if (index < first || listed == QCOM_SERVLOC_LIST_MAX) continue;
        uint32_t n = 0u;
        while (domains[i].domain[n] && n < QCOM_SERVLOC_NAME_MAX) ++n;
        if ((uint32_t)(entry - out) + 1u + n + 9u > capacity) return 0u;
        entry[0] = (uint8_t)n;
        for (uint32_t b = 0; b < n; ++b) entry[1u + b] = (uint8_t)domains[i].domain[b];
        entry += 1u + n;
        qcom_qrtr_put32(entry, domains[i].instance);
        entry[4] = 0u;
        qcom_qrtr_put32(entry + 5, 0u);
        entry += 9u;
        listed++;
    }
    p[0] = 0x10u;
    qcom_qrtr_put16(p + 1, 2u);
    qcom_qrtr_put16(p + 3, total);
    p += 5u;
    p[0] = 0x11u;
    qcom_qrtr_put16(p + 1, 2u);
    qcom_qrtr_put16(p + 3, 1u);
    p += 5u;
    if (listed) {
        p[0] = 0x12u;
        qcom_qrtr_put16(p + 1, (uint32_t)(entry - p - 3));
        p[3] = (uint8_t)listed;
        p = entry;
    }
    out[0] = QCOM_QMI_RESPONSE;
    qcom_qrtr_put16(out + 1, m.transaction);
    qcom_qrtr_put16(out + 3, m.message);
    qcom_qrtr_put16(out + 5, (uint32_t)(p - out - QCOM_QMI_HEADER));
    return (uint32_t)(p - out);
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_QRTR_H */
