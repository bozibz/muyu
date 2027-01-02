/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, UniXNU contributors. All rights reserved.
 * Qualcomm PMIC GLINK battery manager (owner 32778 / 0x800a on "PMIC_RTR_ADSP_APPS") codec and state machine.
 * Adapted for Xiaomi Pad 7 Pro (muyu, SM8635 cliffs): defaults undecided layout fallback to QTI and refuses all
 * writes when layout is unknown or assumed.
 */
#ifndef MUYU_BATTERY_BATTMGR_H
#define MUYU_BATTERY_BATTMGR_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PBM_OWNER 32778u            /* 0x800a: the battery/charger manager */
#define PBM_TYPE_REQUEST 1u
#define PBM_TYPE_NOTIFY 2u
#define PBM_OP_SET_NOTIFY 0x04u
#define PBM_OP_NOTIFY 0x07u
#define PBM_OP_BATTERY_GET 0x30u
#define PBM_OP_BATTERY_SET 0x31u
#define PBM_OP_USB_GET 0x32u
#define PBM_OP_USB_SET 0x33u
#define PBM_OP_XM_GET 0x50u
#define PBM_OP_XM_SET 0x51u
#define PBM_REQUEST_BYTES 24u
#define PBM_VDM_REQUEST_BYTES 32u
#define PBM_NOTIFY_REQUEST_BYTES 28u
#define PBM_MESSAGE_MAX 64u
#define PBM_PENDING_SETS 4u

/* Property layouts. */
enum { PbmLayoutUnknown = 0, PbmLayoutOplus = 1, PbmLayoutQti = 2 };

/* Standard QTI property numbers (permitted for writes only once layout is verified). */
enum {
    PbmPropFloatVoltage = 8,        /* battery: float voltage, mV */
    PbmPropChargeControlLimit = 10, /* battery: charge current limit (uA, or thermal index 0..15 on muyu) */
    PbmPropUsbInputLimit = 5,       /* usb: input current limit, uA; 0 suspends input, 0xffffffff lifts limit */
    /* Xiaomi OEM properties (opcode 0x50/0x51, permitted only on verified PbmLayoutQti). */
    PbmPropXmAuthentic = 0x04,      /* fg1 battery auth (1 = authentic) */
    PbmPropXmVerifyProcess = 0x13,  /* VDM verification session active (1/0) */
    PbmPropXmVdmCmd1 = 0x14,        /* VDM cmd 1: GET_CHARGER_VERSION */
    PbmPropXmVdmCmd2 = 0x15,        /* VDM cmd 2: GET_CHARGER_VOLTAGE */
    PbmPropXmVdmCmd3 = 0x16,        /* VDM cmd 3: GET_CHARGER_TEMP */
    PbmPropXmVdmSeed = 0x17,        /* VDM cmd 4: 16B SESSION_SEED blob (32B msg) */
    PbmPropXmVdmRandom = 0x18,      /* VDM cmd 5: 16B RANDOM challenge blob (32B msg) */
    PbmPropXmVdmVerify = 0x19,      /* VDM cmd 6: VERIFY_ADAPTER (1 = unlock) */
    PbmPropXmVdmRemoveComp = 0x1a,  /* VDM cmd 7: REMOVE_CURRENT_COMPENSATION */
    PbmPropXmAdapterSvid = 0x1e,    /* partner SVID (0x2717 = Xiaomi) */
    PbmPropXmPdVerified = 0x1f,     /* PD/PPS adapter verified (1 = unlock >8.69A FCC) */
    PbmPropXmPdo2 = 0x20,           /* partner PDO2 (0 on 5V-only hosts) */
    PbmPropXmSmartChg = 0x70,       /* smart_chg hardware bypass charging */
    PbmPropXmSlaveAuthentic = 0xd2, /* fg2 slave battery auth (1 = authentic) */
    /* smart_chg (0x70) mode flags (high 16 bits carry charge limit % on enable). */
    PbmSmartChgNavDisable = 0x02,
    PbmSmartChgNavEnable = 0x03,
    PbmSmartChgGlobalDisable = 0x10,
    PbmSmartChgGlobalEnable = 0x11,
    PbmSmartChgMaxTries = 3,
    /* OPLUS-only properties (never permitted on PbmLayoutQti). */
    PbmPropOplusChargeEnable = 24,
    PbmPropOplusSetPdo = 25,
    PbmPropOplusSetQc = 26,
    PbmPropOplusFastchgAllow = 46,
    PbmPropOplusFullPara = 48,
    PbmPropOplusSetFull = 64,
    PbmPropOplusRerunAicl = 67,
};

/* Refresh fields in order (at most 64). */
enum {
    PbmStatus, PbmPresent, PbmCapacity, PbmVoltage, PbmCurrent, PbmChargeType, PbmChargeLimit, PbmHealth,
    PbmTemperature, PbmChargeCounter, PbmTimeToFull, PbmTimeToEmpty, PbmChargeEnable, PbmCycles, PbmDesign, PbmFull,
    PbmUsbOnline, PbmUsbVoltage, PbmUsbCurrent, PbmUsbCurrentMax, PbmUsbInputLimit, PbmUsbType, PbmUsbAdapter, PbmUsbRealType,
    PbmProbe12, PbmProbe13, PbmChargeLimitMax, PbmXmAdapterSvid, PbmXmPdo2, PbmXmSmartChg,
    PbmFields
};

typedef struct {
    uint32_t opcode, property, value;
    uint32_t tag;
    uint8_t is_vdm_blob;
    uint32_t blob[4];
} PbmSet;

typedef struct {
    int32_t value[PbmFields];
    uint64_t valid;
    uint8_t cursor, in_flight, slow_due, layout, layout_assumed, enabled;
    uint32_t refresh_wanted;
    uint32_t cycles_done, responses, notifications, errors, timeouts, ignored, undecided_cycles;
    int last_timeout;
    uint32_t last_notification;
    PbmSet queue[PBM_PENDING_SETS];
    uint32_t queued;
    PbmSet flight;
    uint8_t set_in_flight;
    uint32_t sets_sent, sets_ok, sets_failed, sets_dropped;
    PbmSet last_set;
    int32_t last_set_result;
    uint32_t last_set_done;
} PbmState;

enum { PbmIgnored = 0, PbmAnswer = 1, PbmCycleDone = 2, PbmNotified = 3, PbmEnabled = 4, PbmSetDone = 5 };

void pagani_bm_init(PbmState *b);
uint32_t pagani_bm_enable_request(uint8_t out[PBM_NOTIFY_REQUEST_BYTES]);
void pagani_bm_refresh(PbmState *b, int slow);
int pagani_bm_set(PbmState *b, uint32_t opcode, uint32_t property, uint32_t value, uint32_t tag);
int pagani_bm_set_vdm(PbmState *b, uint32_t property, const uint32_t words[4], uint32_t tag);
uint32_t pagani_bm_next(PbmState *b, uint8_t *out);
void pagani_bm_timeout(PbmState *b);
int pagani_bm_busy(const PbmState *b);
int pagani_bm_receive(PbmState *b, const uint8_t *data, uint32_t length);
uint32_t pagani_bm_property(const PbmState *b, int field);
int pagani_bm_layout_from_probes(int has12, int32_t p12, int has13, int32_t p13);
static inline int pagani_bm_has(const PbmState *b, int field)
{
    if (!b || field < 0 || field >= PbmFields) return 0;
    return (int)((b->valid >> field) & 1u);
}
static inline uint64_t pagani_bm_bit(int field) { return (uint64_t)1 << field; }

#ifdef __cplusplus
}
#endif
#endif
