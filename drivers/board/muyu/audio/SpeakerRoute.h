/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 4-way stereo speaker channel rotation for Xiaomi Pad 7 Pro (muyu, CSOT O81).
 * Ported from erhai SpeakerRoute.h (BSD-2-Clause-Patent) and mapped onto muyu's
 * device-verified TDM4 slot layout (boards/muyu/board.toml, slottest2 / muyu-audio=62):
 *   slot 0 -> ch 1 (0x35 bottom-left,  BL)
 *   slot 1 -> ch 2 (0x36 top-right,    TR)
 *   slot 2 -> ch 0 (0x34 top-left,     TL)
 *   slot 3 -> ch 3 (0x37 bottom-right, BR)
 *
 * Orientation follows macOS CGDisplayRotation degrees (0, 90, 180, 270):
 *   0   deg (landscape, front camera at top):      L = {BL, TL} (slots 0,2), R = {TR, BR} (slots 1,3)
 *   90  deg (tablet turned 90 CW, camera right):   L = {BL, BR} (slots 0,3), R = {TR, TL} (slots 1,2)
 *   180 deg (upside-down landscape, camera bottom):L = {TR, BR} (slots 1,3), R = {BL, TL} (slots 0,2)
 *   270 deg (tablet turned 90 CCW, camera left):   L = {TR, TL} (slots 1,2), R = {BL, BR} (slots 0,3)
 */
#ifndef MUYU_AUDIO_SPEAKER_ROUTE_H
#define MUYU_AUDIO_SPEAKER_ROUTE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline int muyu_speaker_rotation_valid(unsigned degrees)
{
    return degrees == 0u || degrees == 90u || degrees == 180u || degrees == 270u;
}

static inline unsigned muyu_speaker_normalize_rotation(unsigned degrees)
{
    return muyu_speaker_rotation_valid(degrees) ? degrees : 0u;
}

/* Route table indexed by (degrees / 90) * 4: 0 = left, 1 = right, in TDM4 slot order [BL, TR, TL, BR]. */
static inline const uint8_t *muyu_speaker_route_for(unsigned degrees)
{
    static const uint8_t kMuyuSpeakerRoutes[16] = {
        0u, 1u, 0u, 1u, /* 0 deg:   BL=L, TR=R, TL=L, BR=R */
        0u, 1u, 1u, 0u, /* 90 deg:  BL=L, TR=R, TL=R, BR=L */
        1u, 0u, 1u, 0u, /* 180 deg: BL=R, TR=L, TL=R, BR=L */
        1u, 0u, 0u, 1u, /* 270 deg: BL=R, TR=L, TL=L, BR=R */
    };
    return &kMuyuSpeakerRoutes[(muyu_speaker_normalize_rotation(degrees) / 90u) * 4u];
}

static inline void muyu_speaker_frame(int16_t *dst, int16_t left, int16_t right,
                                      const uint8_t *route, int swap_lr)
{
    const uint8_t flip = swap_lr ? 1u : 0u;
    dst[0] = (route[0] ^ flip) ? right : left;
    dst[1] = (route[1] ^ flip) ? right : left;
    dst[2] = (route[2] ^ flip) ? right : left;
    dst[3] = (route[3] ^ flip) ? right : left;
}

#ifdef __cplusplus
}
#endif

#endif
