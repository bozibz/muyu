/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure layout, hit-test, and touch/key parity helpers for UniXNU graphical picker. */
#ifndef PICKER_LOGIC_H
#define PICKER_LOGIC_H

#ifdef __UINT32_TYPE__
typedef __UINT8_TYPE__   pkr_u8;
typedef __UINT32_TYPE__  pkr_u32;
#else
typedef unsigned char    pkr_u8;
typedef unsigned int     pkr_u32;
#endif

#define PICKER_MAX_SLOTS  12U
#define PICKER_MAX_OS     4U
#define PICKER_MIN_W      1600U
#define PICKER_MIN_H      900U
#define PICKER_BAND_H     76U /* >= PICKER_FONT_HEIGHT (65) + 8 px vertical padding */

enum picker_slot_kind { PICKER_SLOT_OS = 0, PICKER_SLOT_UTIL = 1, PICKER_SLOT_LANG = 2 };
enum picker_tap_act   { PICKER_TAP_NONE = 0, PICKER_TAP_SELECT = 1, PICKER_TAP_ACTIVATE = 2, PICKER_TAP_LANG = 3 };
enum picker_cfm_act   { PICKER_CFM_CANCEL = 0, PICKER_CFM_PREV = 1, PICKER_CFM_NEXT = 2, PICKER_CFM_OK = 3 };

struct picker_slot {
    pkr_u32 x, y, w, h;
    pkr_u8  kind, entry_idx;
};

struct picker_layout {
    pkr_u32            w, h, top_h, notice_y, status_y, hint_y;
    pkr_u32            count, os_count, lang_slot;
    struct picker_slot slots[PICKER_MAX_SLOTS];
};

static inline int picker_compute_layout(pkr_u32 w, pkr_u32 h, pkr_u32 entry_count,
    pkr_u32 util_mask, struct picker_layout *out)
{
    if (!out || w < PICKER_MIN_W || h < PICKER_MIN_H || w < h ||
        entry_count == 0U || entry_count >= PICKER_MAX_SLOTS)
        return 0;

    pkr_u32 os_n = 0U, ut_n = 0U;
    for (pkr_u32 i = 0U; i < entry_count; ++i)
        if ((util_mask & (1U << i)) != 0U)
            ++ut_n;
        else
            ++os_n;
    if (os_n == 0U || os_n > PICKER_MAX_OS)
        return 0;

    pkr_u32 hi_h     = (h >= 1600U);
    pkr_u32 hi_w     = (w >= 2400U);
    pkr_u32 top_h    = hi_h ? 104U : 84U;
    pkr_u32 card_h   = hi_h ? 500U : 310U;
    pkr_u32 card_gap = hi_w ? 64U : 32U;
    pkr_u32 card_w   = hi_w ? 540U : 340U;
    pkr_u32 max_cw   = (w - 160U - (os_n - 1U) * card_gap) / os_n;
    if (card_w > max_cw)
        card_w = max_cw;

    pkr_u32 pills_n  = ut_n + 1U;
    pkr_u32 pill_h   = 84U;
    pkr_u32 pill_gap = hi_w ? 36U : 24U;
    pkr_u32 pill_w   = 290U;
    pkr_u32 max_pw   = (w - 160U - (pills_n - 1U) * pill_gap) / pills_n;
    if (pill_w > max_pw)
        pill_w = max_pw;
    if (card_w < 240U || pill_w < 270U)
        return 0;

    pkr_u32 notice_y = top_h + 12U;
    pkr_u32 card_y   = (h - card_h) / 2U - (hi_h ? 140U : 85U);
    pkr_u32 status_y = card_y + card_h + (hi_h ? 72U : 20U);
    pkr_u32 pill_y   = status_y + (hi_h ? 112U : 84U);
    pkr_u32 hint_y   = h - 84U;
    if (notice_y + PICKER_BAND_H > card_y || status_y + PICKER_BAND_H > pill_y ||
        pill_y + pill_h + 20U > hint_y || hint_y + PICKER_BAND_H > h)
        return 0;

    *out = (struct picker_layout){
        .w = w, .h = h, .top_h = top_h, .notice_y = notice_y, .status_y = status_y,
        .hint_y = hint_y, .count = entry_count + 1U, .os_count = os_n, .lang_slot = entry_count
    };
    pkr_u32 os_x = (w - (os_n * card_w + (os_n - 1U) * card_gap)) / 2U;
    pkr_u32 ut_x = (w - (pills_n * pill_w + (pills_n - 1U) * pill_gap)) / 2U;
    pkr_u32 oi = 0U, ui = 0U;
    for (pkr_u32 i = 0U; i < entry_count; ++i) {
        if ((util_mask & (1U << i)) != 0U)
            out->slots[i] = (struct picker_slot){
                ut_x + ui++ * (pill_w + pill_gap), pill_y, pill_w, pill_h, PICKER_SLOT_UTIL, (pkr_u8)i
            };
        else
            out->slots[i] = (struct picker_slot){
                os_x + oi++ * (card_w + card_gap), card_y, card_w, card_h, PICKER_SLOT_OS, (pkr_u8)i
            };
    }
    out->slots[entry_count] = (struct picker_slot){
        ut_x + ui * (pill_w + pill_gap), pill_y, pill_w, pill_h, PICKER_SLOT_LANG, (pkr_u8)entry_count
    };
    return 1;
}

static inline int picker_hit_test(const struct picker_layout *l, pkr_u32 x, pkr_u32 y)
{
    if (!l)
        return -1;
    for (pkr_u32 i = 0U; i < l->count; ++i) {
        const struct picker_slot *s = &l->slots[i];
        if (x >= s->x && x < s->x + s->w && y >= s->y && y < s->y + s->h)
            return (int)i;
    }
    return -1;
}

static inline enum picker_tap_act picker_resolve_tap(pkr_u32 cur_slot, int hit_slot, pkr_u32 lang_slot)
{
    if (hit_slot < 0)
        return PICKER_TAP_NONE;
    if ((pkr_u32)hit_slot == lang_slot)
        return PICKER_TAP_LANG;
    return ((pkr_u32)hit_slot == cur_slot) ? PICKER_TAP_ACTIVATE : PICKER_TAP_SELECT;
}

static inline pkr_u32 picker_scale_coord(unsigned long long cur, unsigned long long lo,
    unsigned long long hi, pkr_u32 dim)
{
    if (dim == 0U || hi <= lo || cur <= lo)
        return 0U;
    if (cur >= hi)
        return dim - 1U;
    return (pkr_u32)(((cur - lo) * (unsigned long long)(dim - 1U)) / (hi - lo));
}

static inline enum picker_cfm_act picker_confirm_zone(pkr_u32 x, pkr_u32 width, int has_choices)
{
    if (width < 3U)
        return PICKER_CFM_CANCEL;
    pkr_u32 left = width / 3U;
    pkr_u32 right = (width * 2U) / 3U;
    if (x >= left && x < right)
        return PICKER_CFM_OK;
    if (!has_choices)
        return PICKER_CFM_CANCEL;
    return (x < left) ? PICKER_CFM_PREV : PICKER_CFM_NEXT;
}

#endif /* PICKER_LOGIC_H */
