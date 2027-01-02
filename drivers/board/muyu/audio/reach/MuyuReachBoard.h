// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#define MUYU_AUDIO_SAMPLE_RATE 48000u
#define MUYU_AUDIO_TDM_SLOTS 4u
#define MUYU_AUDIO_SLOT_WIDTH 32u
#define MUYU_AUDIO_SMMU 0x15000000u
#define MUYU_AUDIO_SMMU_SIZE 0x100000u
#ifdef __cplusplus
// msm-audio-ion: 0x1001 mask 0x80 plus 0x1061.
constexpr unsigned muyu_audio_sids[] = {0x1001, 0x1081, 0x1061};
#endif
