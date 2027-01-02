// SPDX-License-Identifier: BSD-2-Clause-Patent
// The composed location-9 white-point matrix (True Tone and Night Shift) and independent brightness correction on 27.3.
// This opt-in path encodes macOS's matrix for the PCC and restores the captured base PCC on identity (#592).
#pragma once
#include "DpuPcc.h"

namespace pianodpu::pcc {

constexpr unsigned kPanelDspps = 0x3;

// Ported from yzddmr6/onepluspad-2pro-macos f16db37: require every active LM on the live CTL
// path to have a hardware DSPP (never tint only part of the panel, and never index past kDsppCount).
// Supports 2-LM (0x3), 3-LM (0x7 on SM8635 cliffs), and 4-LM (0xf when kDsppCount == 4).
inline bool validPanelDspps(const LivePath &p)
{
  constexpr unsigned kHwDsppMask = (1u << kDsppCount) - 1u;
  return p.ok && p.dspps != 0 && p.dspps == p.lms && (p.dspps & ~kHwDsppMask) == 0;
}

class NightShift {
 public:
  enum class Input { invalid, blank, accepted };

  Input setMatrix(const uint64_t raw[9])
  {
    const Decoded d = decodeS3132(raw, false);
    if (!d.ok) return Input::invalid;
    bool blank = true, identityInput = true;
    for (unsigned k = 0; k < 9; ++k) {
      blank &= raw[k] == 0;
      identityInput &= raw[k] == (k % 4 == 0 ? 1ull << 32 : 0);
    }
    // M1 observed zero matrices around display blanking. A zero matrix would black out the panel.
    if (blank) return Input::blank;
    // Live macOS corebrightnessd sends exact identity when True Tone (Harmony) and Night Shift (BLR)
    // are both OFF, and ramps location 9 during LoginWindow boot (#592). Apply the composed matrix
    // directly so neither a mid-ramp frame nor True Tone locks a wrong baseline.
    matrix_ = identityInput ? identity() : d.m;
    if (identityInput) correction_ = kOne;
    return Input::accepted;
  }

  void setCorrection(uint32_t gain) { correction_ = gain; }
  bool neutral() const { return isIdentity(matrix_) && correction_ == kOne; }

  Matrix corrected(const Matrix &base = identity()) const
  {
    // The base holds encoded values already. Encode macOS's linear-light matrix via row-sum Q16.16 gamma;
    // the limit is above the PCC's range so the clamp to +-4.0 happens after applying the gain.
    // SM8635 DPU 10.0.1 live PCC register readback under True Tone / Night Shift: 待对照 muyu 实时 FDT/厂商模块核实.
    Matrix m = multiply(base, encode(matrix_), 48 * kOne);
    for (auto &row : m.m)
      for (int32_t &q : row) {
        const int64_t scaled = int64_t(q) * correction_;
        const int64_t rounded = (scaled + (scaled >= 0 ? kOne / 2 : -kOne / 2)) / kOne;
        q = int32_t(rounded > 4 * kOne ? 4 * kOne : rounded < -4 * kOne ? -4 * kOne : rounded);
      }
    return m;
  }

 private:
  Matrix matrix_ = identity();
  uint32_t correction_ = kOne;
};

struct PanelPcc {
  unsigned dspps = 0;
  Program dspp[kDsppCount]{};
};

inline bool same(const PanelPcc &a, const PanelPcc &b)
{
  if (a.dspps != b.dspps) return false;
  for (unsigned d = 0; d < kDsppCount; ++d) {
    if (!((a.dspps >> d) & 1u)) continue;
    if (a.dspp[d].enabled != b.dspp[d].enabled) return false;
    for (unsigned o = 0; o < 3; ++o)
      for (unsigned i = 0; i < 3; ++i)
        if (a.dspp[d].words.w[o][i] != b.dspp[d].words.w[o][i]) return false;
  }
  return true;
}

template <class Io>
bool capturePanelPcc(Io &io, const LivePath &p, PanelPcc &base)
{
  if (!validPanelDspps(p)) return false;
  PanelPcc captured;
  captured.dspps = p.dspps;
  for (unsigned d = 0; d < kDsppCount; ++d) {
    if (!((p.dspps >> d) & 1u)) continue;
    Program &program = captured.dspp[d];
    program.enabled = io.rd(pccReg(d, 0)) & 1u;
    // Enabling PCC could activate offsets left in a bypassed block.
    if (!program.enabled && (io.rd(pccReg(d, 4)) || io.rd(pccReg(d, 8)) || io.rd(pccReg(d, 12)))) return false;
    for (unsigned o = 0; o < 3; ++o)
      for (unsigned i = 0; i < 3; ++i)
        program.words.w[o][i] = io.rd(pccReg(d, kPccCoef[o][i])) & kPccWordMask;
  }
  base = captured;
  return true;
}

inline PanelPcc nightShiftPrograms(const PanelPcc &base, const NightShift &state)
{
  if (state.neutral()) return base;
  PanelPcc result;
  result.dspps = base.dspps;
  for (unsigned d = 0; d < kDsppCount; ++d) {
    if (!((base.dspps >> d) & 1u)) continue;
    Matrix baseMatrix = identity();
    if (base.dspp[d].enabled) {
      for (unsigned o = 0; o < 3; ++o)
        for (unsigned i = 0; i < 3; ++i)
          baseMatrix.m[o][i] = pccSignedQ15(base.dspp[d].words.w[o][i]) * 2;
    }
    result.dspp[d] = {pccWords(state.corrected(baseMatrix), true), true};
  }
  return result;
}

struct NightShiftApply {
  Apply result;
  bool attempted = false, restored = false;
};

template <class Io>
NightShiftApply updateNightShift(Io &io, const LivePath &path, const PanelPcc &wanted, PanelPcc &last, bool replay)
{
  NightShiftApply update;
  if (!validPanelDspps(path) || wanted.dspps != path.dspps || last.dspps != path.dspps ||
      (!replay && same(wanted, last)))
    return update;
  update.attempted = true;
  update.result = applyPrograms(io, path, wanted.dspp);
  if (update.result.ok) last = wanted;
  else update.restored = applyPrograms(io, path, last.dspp).ok;
  return update;
}

}  // namespace pianodpu::pcc
