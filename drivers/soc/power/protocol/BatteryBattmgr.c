/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, UniXNU contributors. All rights reserved. */
#include "BatteryBattmgr.h"
#include "BatteryText.h"

#define NA 0xffu
#define F_SLOW 1u
#define F_PROBE 2u
#define F_LAYOUT 4u
#define NO_CYCLE 0xffu
#define UNDECIDED_LIMIT 3u

static const struct {
    uint8_t opcode, oplus, qti, flags;
} kFields[PbmFields] = {
    [PbmStatus] = {PBM_OP_BATTERY_GET, 0, 0, 0},
    [PbmPresent] = {PBM_OP_BATTERY_GET, 2, 2, 0},
    [PbmCapacity] = {PBM_OP_BATTERY_GET, 4, 4, 0},
    [PbmVoltage] = {PBM_OP_BATTERY_GET, 7, 7, 0},
    [PbmCurrent] = {PBM_OP_BATTERY_GET, 9, 9, 0},
    [PbmChargeType] = {PBM_OP_BATTERY_GET, 3, 3, 0},
    [PbmChargeLimit] = {PBM_OP_BATTERY_GET, 10, 10, 0},
    [PbmHealth] = {PBM_OP_BATTERY_GET, 1, 1, F_SLOW},
    [PbmTemperature] = {PBM_OP_BATTERY_GET, 12, 13, F_LAYOUT},
    [PbmChargeCounter] = {PBM_OP_BATTERY_GET, 14, 15, F_LAYOUT},
    [PbmTimeToFull] = {PBM_OP_BATTERY_GET, 19, 20, F_LAYOUT},
    [PbmTimeToEmpty] = {PBM_OP_BATTERY_GET, 20, 21, F_LAYOUT},
    [PbmChargeEnable] = {PBM_OP_BATTERY_GET, 24, NA, F_LAYOUT},
    [PbmCycles] = {PBM_OP_BATTERY_GET, 15, 16, F_LAYOUT | F_SLOW},
    [PbmDesign] = {PBM_OP_BATTERY_GET, 16, 17, F_LAYOUT | F_SLOW},
    [PbmFull] = {PBM_OP_BATTERY_GET, 17, 18, F_LAYOUT | F_SLOW},
    [PbmUsbOnline] = {PBM_OP_USB_GET, 0, 0, 0},
    [PbmUsbVoltage] = {PBM_OP_USB_GET, 1, 1, 0},
    [PbmUsbCurrent] = {PBM_OP_USB_GET, 3, 3, 0},
    [PbmUsbCurrentMax] = {PBM_OP_USB_GET, 4, 4, 0},
    [PbmUsbInputLimit] = {PBM_OP_USB_GET, 5, 5, 0},
    [PbmUsbType] = {PBM_OP_USB_GET, 6, 6, 0},
    [PbmUsbAdapter] = {PBM_OP_USB_GET, 7, 7, 0},
    [PbmUsbRealType] = {PBM_OP_USB_GET, 11, 11, 0},
    [PbmProbe12] = {PBM_OP_BATTERY_GET, 12, 12, F_PROBE},
    [PbmProbe13] = {PBM_OP_BATTERY_GET, 13, 13, F_PROBE},
    [PbmChargeLimitMax] = {PBM_OP_BATTERY_GET, 11, 11, F_SLOW},
    [PbmXmAdapterSvid] = {PBM_OP_XM_GET, NA, PbmPropXmAdapterSvid, F_LAYOUT},
    [PbmXmPdo2] = {PBM_OP_XM_GET, NA, PbmPropXmPdo2, F_LAYOUT},
    [PbmXmSmartChg] = {PBM_OP_XM_GET, NA, PbmPropXmSmartChg, F_LAYOUT},
};

static void header(uint8_t *out, uint32_t type, uint32_t opcode)
{
    pbat_put32(out, PBM_OWNER);
    pbat_put32(out + 4, type);
    pbat_put32(out + 8, opcode);
}

void pagani_bm_init(PbmState *b)
{
    if (!b) return;
    pbat_zero(b, sizeof *b);
    b->cursor = NO_CYCLE;
    b->last_timeout = -1;
    b->layout = PbmLayoutUnknown;
}

uint32_t pagani_bm_enable_request(uint8_t out[PBM_NOTIFY_REQUEST_BYTES])
{
    if (!out) return 0;
    header(out, PBM_TYPE_NOTIFY, PBM_OP_SET_NOTIFY);
    pbat_put32(out + 12, 0);
    pbat_put32(out + 16, 0);
    pbat_put32(out + 20, 0);
    pbat_put32(out + 24, 0);
    return PBM_NOTIFY_REQUEST_BYTES;
}

static int layout_known(const PbmState *b) { return b->layout != PbmLayoutUnknown; }

uint32_t pagani_bm_property(const PbmState *b, int field)
{
    if (!b || field < 0 || field >= PbmFields) return NA;
    return b->layout == PbmLayoutOplus ? kFields[field].oplus : kFields[field].qti;
}

static int wanted(const PbmState *b, unsigned field)
{
    const unsigned flags = kFields[field].flags;
    if ((flags & F_SLOW) && !b->slow_due) return 0;
    if ((flags & F_PROBE) && layout_known(b) && !b->layout_assumed) return 0;
    if ((flags & F_LAYOUT) && !layout_known(b)) return 0;
    return pagani_bm_property(b, (int)field) != NA;
}

static void skip_to_wanted(PbmState *b)
{
    while (b->cursor < PbmFields && !wanted(b, b->cursor)) b->cursor++;
}

static void advance(PbmState *b)
{
    b->in_flight = 0;
    b->cursor++;
    skip_to_wanted(b);
}

void pagani_bm_refresh(PbmState *b, int slow)
{
    if (!b) return;
    if (b->cursor != NO_CYCLE) {
        const uint32_t want = 1u + (slow != 0);
        if (want > b->refresh_wanted) b->refresh_wanted = want;
        return;
    }
    b->slow_due = slow || !pagani_bm_has(b, PbmFull) || !layout_known(b);
    b->cursor = 0;
    b->in_flight = 0;
    skip_to_wanted(b);
}

int pagani_bm_layout_from_probes(int has12, int32_t p12, int has13, int32_t p13)
{
    if (!has12 || !has13) return PbmLayoutUnknown;
    /* OPLUS: prop 12 is temperature (0.01 degC, -40..90 C), prop 13 is technology enum (1..15).
     * QTI:   prop 12 is constant charge current (or > 15 uA/other), prop 13 is temperature (0.01 degC). */
    if (p13 >= 1 && p13 <= 15 && p12 >= -4000 && p12 <= 9000) return PbmLayoutOplus;
    if (p13 >= -4000 && p13 <= 9000 && !(p13 >= 1 && p13 <= 15)) return PbmLayoutQti;
    return PbmLayoutUnknown;
}

static void clear_layout_fields(PbmState *b)
{
    for (unsigned f = 0; f < PbmFields; ++f)
        if (kFields[f].flags & F_LAYOUT) b->valid &= ~pagani_bm_bit((int)f);
}

static void decide_layout(PbmState *b)
{
    if (layout_known(b) && !b->layout_assumed) return;
    const int verdict = pagani_bm_layout_from_probes(pagani_bm_has(b, PbmProbe12), b->value[PbmProbe12],
                                                     pagani_bm_has(b, PbmProbe13), b->value[PbmProbe13]);
    if (verdict != PbmLayoutUnknown) {
        if (verdict != b->layout) clear_layout_fields(b);
        b->layout = (uint8_t)verdict;
        b->layout_assumed = 0;
        b->refresh_wanted = 2;
        return;
    }
    if (b->layout_assumed) return;
    if (++b->undecided_cycles >= UNDECIDED_LIMIT) {
        /* Fallback to standard QTI layout for telemetry reads, but strictly refuse writes while assumed. */
        b->layout = PbmLayoutQti;
        b->layout_assumed = 1;
        b->refresh_wanted = 2;
    }
}

static int finish(PbmState *b)
{
    if (b->cursor == NO_CYCLE || b->cursor < PbmFields) return 0;
    b->cursor = NO_CYCLE;
    b->cycles_done++;
    decide_layout(b);
    if (b->refresh_wanted) {
        const int slow = b->refresh_wanted == 2;
        b->refresh_wanted = 0;
        pagani_bm_refresh(b, slow);
    }
    return 1;
}

static int set_allowed(const PbmState *b, uint32_t opcode, uint32_t property)
{
    if (!layout_known(b) || b->layout_assumed) return 0;
    if (opcode == PBM_OP_USB_SET) {
        if (property == PbmPropUsbInputLimit) return 1;
        return b->layout == PbmLayoutOplus && property == PbmPropOplusRerunAicl;
    }
    if (opcode == PBM_OP_XM_SET) {
        return b->layout == PbmLayoutQti &&
               (property == PbmPropXmAuthentic || property == PbmPropXmSlaveAuthentic ||
                property == PbmPropXmPdVerified || property == PbmPropXmVerifyProcess ||
                property == PbmPropXmVdmCmd1 || property == PbmPropXmVdmCmd2 ||
                property == PbmPropXmVdmCmd3 || property == PbmPropXmVdmVerify ||
                property == PbmPropXmVdmRemoveComp || property == PbmPropXmSmartChg);
    }
    if (opcode != PBM_OP_BATTERY_SET) return 0;
    if (property == PbmPropFloatVoltage || property == PbmPropChargeControlLimit) return 1;
    return b->layout == PbmLayoutOplus &&
           (property == PbmPropOplusChargeEnable || property == PbmPropOplusSetPdo ||
            property == PbmPropOplusFullPara || property == PbmPropOplusSetFull ||
            property == PbmPropOplusSetQc || property == PbmPropOplusFastchgAllow);
}

int pagani_bm_set(PbmState *b, uint32_t opcode, uint32_t property, uint32_t value, uint32_t tag)
{
    if (!b || !set_allowed(b, opcode, property)) return -2;
    if (b->queued >= PBM_PENDING_SETS) {
        b->sets_dropped++;
        return -1;
    }
    PbmSet *s = &b->queue[b->queued++];
    s->opcode = opcode;
    s->property = property;
    s->value = value;
    s->tag = tag;
    s->is_vdm_blob = 0;
    for (int i = 0; i < 4; ++i) s->blob[i] = 0;
    return 0;
}

int pagani_bm_set_vdm(PbmState *b, uint32_t property, const uint32_t words[4], uint32_t tag)
{
    if (!b || !layout_known(b) || b->layout_assumed || b->layout != PbmLayoutQti || !words ||
        (property != PbmPropXmVdmSeed && property != PbmPropXmVdmRandom)) {
        return -2;
    }
    if (b->queued >= PBM_PENDING_SETS) {
        b->sets_dropped++;
        return -1;
    }
    PbmSet *s = &b->queue[b->queued++];
    s->opcode = PBM_OP_XM_SET;
    s->property = property;
    s->value = 0;
    s->tag = tag;
    s->is_vdm_blob = 1;
    for (int i = 0; i < 4; ++i) s->blob[i] = words[i];
    return 0;
}

int pagani_bm_busy(const PbmState *b) { return b ? (b->in_flight || b->set_in_flight) : 0; }

uint32_t pagani_bm_next(PbmState *b, uint8_t *out)
{
    if (!b || !out || b->in_flight || b->set_in_flight) return 0;
    if (b->queued) {
        b->flight = b->queue[0];
        for (uint32_t i = 1; i < b->queued; ++i) b->queue[i - 1] = b->queue[i];
        b->queued--;
        header(out, PBM_TYPE_REQUEST, b->flight.opcode);
        if (b->flight.is_vdm_blob != 0) {
            pbat_put32(out + 12, b->flight.property);
            pbat_put32(out + 16, b->flight.blob[0]);
            pbat_put32(out + 20, b->flight.blob[1]);
            pbat_put32(out + 24, b->flight.blob[2]);
            pbat_put32(out + 28, b->flight.blob[3]);
            b->set_in_flight = 1;
            b->sets_sent++;
            return PBM_VDM_REQUEST_BYTES;
        }
        pbat_put32(out + 12, 0);
        pbat_put32(out + 16, b->flight.property);
        pbat_put32(out + 20, b->flight.value);
        b->set_in_flight = 1;
        b->sets_sent++;
        return PBM_REQUEST_BYTES;
    }
    if (b->cursor == NO_CYCLE || b->cursor >= PbmFields) return 0;
    header(out, PBM_TYPE_REQUEST, kFields[b->cursor].opcode);
    pbat_put32(out + 12, 0);
    pbat_put32(out + 16, pagani_bm_property(b, b->cursor));
    pbat_put32(out + 20, 0);
    b->in_flight = 1;
    return PBM_REQUEST_BYTES;
}

static void set_finished(PbmState *b, int32_t result)
{
    b->set_in_flight = 0;
    b->last_set = b->flight;
    b->last_set_result = result;
    b->last_set_done++;
    if (!result) b->sets_ok++;
    else b->sets_failed++;
}

void pagani_bm_timeout(PbmState *b)
{
    if (!b) return;
    if (b->set_in_flight) {
        b->timeouts++;
        set_finished(b, -60);
        return;
    }
    if (b->cursor == NO_CYCLE || !b->in_flight) return;
    b->timeouts++;
    b->last_timeout = b->cursor;
    b->valid &= ~pagani_bm_bit(b->cursor);
    advance(b);
    finish(b);
}

int pagani_bm_receive(PbmState *b, const uint8_t *data, uint32_t length)
{
    if (!b) return PbmIgnored;
    if (!data || length < 12 || pbat_le32(data) != PBM_OWNER) {
        b->ignored++;
        return PbmIgnored;
    }
    const uint32_t opcode = pbat_le32(data + 8);
    if (opcode == PBM_OP_NOTIFY) {
        b->notifications++;
        b->last_notification = length >= 16 ? pbat_le32(data + 12) : 0;
        pagani_bm_refresh(b, 0);
        return PbmNotified;
    }
    if (opcode == PBM_OP_SET_NOTIFY) {
        b->enabled = 1;
        return PbmEnabled;
    }
    if (opcode == PBM_OP_BATTERY_SET || opcode == PBM_OP_USB_SET || opcode == PBM_OP_XM_SET) {
        if (!b->set_in_flight || length < 24 || opcode != b->flight.opcode) {
            b->ignored++;
            return PbmIgnored;
        }
        if (opcode == PBM_OP_XM_SET && (length == 32u || length == 52u)) {
            set_finished(b, 0);
        } else {
            set_finished(b, (int32_t)pbat_le32(data + 20));
        }
        pagani_bm_refresh(b, 0);
        return PbmSetDone;
    }
    if (b->cursor == NO_CYCLE || b->cursor >= PbmFields || !b->in_flight || length < 24) {
        b->ignored++;
        return PbmIgnored;
    }
    const uint32_t property = pbat_le32(data + 12), value = pbat_le32(data + 16), result = pbat_le32(data + 20);
    if (opcode != kFields[b->cursor].opcode || property != pagani_bm_property(b, b->cursor)) {
        b->ignored++;
        return PbmIgnored;
    }
    b->responses++;
    if (result) {
        b->errors++;
        b->valid &= ~pagani_bm_bit(b->cursor);
    } else {
        b->value[b->cursor] = (int32_t)value;
        b->valid |= pagani_bm_bit(b->cursor);
    }
    advance(b);
    return finish(b) ? PbmCycleDone : PbmAnswer;
}
