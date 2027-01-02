// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 xiaomipad7pro-macos contributors.
//
// Bounds-checked AW88261 aw882xx_acf.bin multi-profile slot selector (slots 0..11)
// with safe fallback on missing/invalid slots or incomplete chip survey.
#ifndef MUYU_AUDIO_ACF_H
#define MUYU_AUDIO_ACF_H

#include <stdint.h>
#include "MuyuAudio.h"

namespace muyuaudio {

constexpr unsigned kAcfSlotCount = 12u;
constexpr unsigned kAcfChannelCount = 4u;
constexpr unsigned kAcfProfilesPerChannel = 3u;

struct AcfSlotSelection {
  const Profile *profile = nullptr;
  unsigned slot = 0u;
  uint8_t channel = 0u;
  uint8_t profileId = 0u;
  bool valid = false;
  bool usedFallback = false;
};

inline bool isKnownAcfProfileId(uint8_t id) {
  return id == 0u || id == 6u || id == 10u;
}

inline unsigned clampAcfSlot(unsigned requestedSlot) {
  return requestedSlot < kAcfSlotCount ? requestedSlot : 0u;
}

inline bool isValidAcfSlotEntry(const Bank &bank, unsigned slot) {
  if (slot >= kAcfSlotCount) return false;
  const Profile &p = bank.profiles[slot];
  return p.channel < kAcfChannelCount && isKnownAcfProfileId(p.id);
}

// Selects an ACF profile directly by slot index [0..11].
// Strictly requires a complete 4-amp AW88261 survey match (0x0f).
// If `requestedSlot` is out of range or invalid, safely falls back to `fallbackSlot`.
inline AcfSlotSelection selectAcfProfileSlot(const Bank &bank, const Survey &s,
                                             unsigned requestedSlot, unsigned fallbackSlot = 0u) {
  AcfSlotSelection out{};
  out.slot = requestedSlot;
  if (s.responded != 0xfu || s.matched != 0xfu) {
    out.usedFallback = true;
    return out;
  }
  if (isValidAcfSlotEntry(bank, requestedSlot)) {
    const Profile &p = bank.profiles[requestedSlot];
    out.profile = &p;
    out.slot = requestedSlot;
    out.channel = p.channel;
    out.profileId = p.id;
    out.valid = true;
    out.usedFallback = false;
    return out;
  }
  out.usedFallback = true;
  if (isValidAcfSlotEntry(bank, fallbackSlot)) {
    const Profile &p = bank.profiles[fallbackSlot];
    out.profile = &p;
    out.slot = fallbackSlot;
    out.channel = p.channel;
    out.profileId = p.id;
    out.valid = true;
  }
  return out;
}

// Selects an ACF profile for `channel` (0..3) and `requestedProfileId`, falling back
// safely to profile ID 0 on the same channel if the requested profile is absent/invalid.
inline AcfSlotSelection selectAcfChannelProfile(const Bank &bank, const Survey &s,
                                                unsigned channel, unsigned requestedProfileId) {
  AcfSlotSelection out{};
  if (s.responded != 0xfu || s.matched != 0xfu || channel >= kAcfChannelCount) {
    out.usedFallback = true;
    return out;
  }
  for (unsigned slot = 0u; slot < kAcfSlotCount; ++slot) {
    const Profile &p = bank.profiles[slot];
    if (p.channel == channel && p.id == requestedProfileId && isKnownAcfProfileId(p.id)) {
      out.profile = &p;
      out.slot = slot;
      out.channel = p.channel;
      out.profileId = p.id;
      out.valid = true;
      out.usedFallback = false;
      return out;
    }
  }
  out.usedFallback = true;
  for (unsigned slot = 0u; slot < kAcfSlotCount; ++slot) {
    const Profile &p = bank.profiles[slot];
    if (p.channel == channel && p.id == 0u) {
      out.profile = &p;
      out.slot = slot;
      out.channel = p.channel;
      out.profileId = p.id;
      out.valid = true;
      return out;
    }
  }
  return out;
}

}  // namespace muyuaudio

#endif  // MUYU_AUDIO_ACF_H
