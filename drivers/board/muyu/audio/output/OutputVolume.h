/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ERHAI_AUDIO_OUTPUT_VOLUME_H
#define ERHAI_AUDIO_OUTPUT_VOLUME_H

#include <stdint.h>

/* Built-in speaker output matches Xiaomi Pad 7 Pro (muyu) Android stock
 * DEFAULT_DEVICE_CATEGORY_SPEAKER_VOLUME_CURVE (default_volume_tables.xml):
 *   0 = exact silence; 1 -> -58 dB; 20 -> -40 dB; 60 -> -17 dB; 100 -> 0 dB
 * (piecewise linear in dB as Q15, 32767 = 0 dB). */
#define ERHAI_OUTPUT_VOLUME_FLOOR_DB (-58)
#define ERHAI_OUTPUT_VOLUME_STEPS 100
#define ERHAI_OUTPUT_VOLUME_Q15_ONE 32767
/* kAudioLevelControlTranferFunctionLinear (0): gain[101] directly encodes the
 * exact Android XML speaker curve without double-warping. */
#define ERHAI_OUTPUT_VOLUME_TRANSFER 0

static inline int32_t erhai_output_volume_q15(int percent)
{
    static const int16_t gain[101] = {
        0, 41, 46, 51, 57, 64, 71, 79, 89, 99,
        110, 123, 137, 153, 170, 190, 212, 236, 263, 294,
        328, 350, 374, 400, 427, 456, 487, 521, 556, 595,
        635, 679, 725, 775, 828, 884, 945, 1010, 1079, 1153,
        1232, 1316, 1406, 1502, 1605, 1715, 1832, 1957, 2091, 2235,
        2387, 2551, 2725, 2912, 3111, 3324, 3552, 3795, 4054, 4332,
        4628, 4861, 5104, 5360, 5629, 5911, 6208, 6519, 6846, 7189,
        7550, 7928, 8326, 8744, 9182, 9642, 10126, 10634, 11167, 11727,
        12315, 12933, 13581, 14262, 14977, 15728, 16517, 17345, 18215, 19129,
        20088, 21095, 22153, 23264, 24431, 25656, 26942, 28294, 29712, 31202,
        32767
    };
    if (percent <= 0)
        return 0;
    if (percent >= ERHAI_OUTPUT_VOLUME_STEPS)
        return ERHAI_OUTPUT_VOLUME_Q15_ONE;
    return gain[percent];
}

static inline int16_t erhai_output_scale_sample(int16_t sample, int32_t gain_q15)
{
    const int32_t product = (int32_t)sample * gain_q15;
    const int32_t half = ERHAI_OUTPUT_VOLUME_Q15_ONE / 2;
    return (int16_t)((product + (product < 0 ? -half : half)) / ERHAI_OUTPUT_VOLUME_Q15_ONE);
}

#ifdef __cplusplus
template <class Dictionary, class Array, class SetNumber>
static bool erhai_output_level_dictionary(Dictionary *d, uint32_t value, SetNumber number, uint32_t channels = 2)
{
    Dictionary *range = Dictionary::withCapacity(4);
    Array *map = Array::withCapacity(1);
    if (!range || !map) {
        if (range)
            range->release();
        if (map)
            map->release();
        return false;
    }
    number(range, "start int value", 0, 32);
    number(range, "start db value", uint64_t((int64_t)ERHAI_OUTPUT_VOLUME_FLOOR_DB) << 32, 64);
    number(range, "integer steps", ERHAI_OUTPUT_VOLUME_STEPS, 32);
    /* Round down to 24 fractional bits so Float32 endpoints stay <= 0 dB. */
    const uint64_t stepDb = (((uint64_t)(uint32_t)(-ERHAI_OUTPUT_VOLUME_FLOOR_DB) << 24) / ERHAI_OUTPUT_VOLUME_STEPS) << 8;
    number(range, "db per step", stepDb, 64);
    map->setObject(range);
    d->setObject("range map", map);
    range->release();
    map->release();
    number(d, "minimum value", 0, 32);
    number(d, "maximum value", ERHAI_OUTPUT_VOLUME_STEPS, 32);
    number(d, "transfer function", ERHAI_OUTPUT_VOLUME_TRANSFER, 32);
    number(d, "left value", value, 32);
    number(d, "center value", value, 32);
    number(d, "right value", value, 32);
    number(d, "left channel", 1, 32);
    number(d, "right channel", channels == 1 ? 1 : 2, 32);
    return true;
}
#endif

#endif
