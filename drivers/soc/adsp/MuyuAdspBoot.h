// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <pexpert/pexpert.h>
#include <stdint.h>

namespace muyuadsp {
inline uint32_t adspBootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

inline uint32_t muyuAudioMode() { return adspBootArg("muyu-audio", 192u); }
inline bool muyuAudioMicTest() { return adspBootArg("muyu-audio-mic-test", 0) != 0; }
inline bool muyuAudioCore() { return !muyuAudioMicTest() && (muyuAudioMode() & 0x40u) != 0; }
inline bool muyuAudioCoreMic() { return !muyuAudioMicTest() && (muyuAudioMode() & 0x80u) != 0; }
inline bool muyuAudioStandalone() { return muyuAudioCore() || muyuAudioCoreMic() || muyuAudioMicTest(); }

}  // namespace muyuadsp
