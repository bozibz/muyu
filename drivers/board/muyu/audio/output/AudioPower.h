// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Bounded sleep-contract1 audio drain and PM ack budgets (matches s8e PianoAudio/AudioDsp). */
#define MUYU_AUDIO_SLEEP_DRAIN_MS 8000u
#define MUYU_AUDIO_WAKE_DRAIN_MS 500u
#define MUYU_AUDIO_PM_TIMEOUT_US 12000000u

static inline const char *muyu_audio_sleep_cancel_reason(int dev_rc, int transport_rc)
{
    if (dev_rc != 0) return "audio device reader barrier timed out; DMA retained";
    if (transport_rc != 0) return "unsafe or timed-out Audio drain; DMA retained";
    return 0;
}

/* Called only by the PM worker. Hardware work stays on the live owner. */
int piano_audio_power_request(int sleep);
void piano_audio_power_ready(void);
/* Park/reanchor existing HAL readers without changing client running intent,
 * UIDs, controls, mappings or services. Bounded and safe with StopIO/StartIO. */
int piano_audio_devices_power(int sleep);
void piano_audio_producer_trace(uint32_t frames, uint32_t late_us, uint64_t sample, uint64_t host, uint64_t write_end);
#ifdef __cplusplus
}
#endif
