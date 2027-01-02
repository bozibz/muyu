// SPDX-License-Identifier: BSD-2-Clause-Patent
// HEVC random-access admission (ref: erhai e91190e2, BSD-2-Clause-Patent).
// Single-rule Entry model: after an initial IRAP, a BLA, or a seek CRA (HandleCraAsBlaFlag),
// RASL pictures (types 8/9) refer to pictures before the entry point and are skipped without output.
// File name preserved per repository policy (no driver source renames).
#pragma once
#include <stdint.h>
#include "PianoVideoHEVC.h"

namespace pianovideo {
namespace hevc {

enum class RaAction : uint8_t {
  Decode = 0,
  PrependParamsAndDecode = 1,
  DropNoOutput = 2,
  RejectWaitIrap = 3,
};

enum class Admission : uint8_t {
  Decode = 0,
  Skip = 1,
  Refuse = 2,
};

// Single-rule random-access gate from erhai e91190e2: no POC tracking or state machine required.
struct Entry {
  bool open = false;
  bool begins = false;

  void reset() { open = false; begins = false; }

  Admission admit(uint32_t picture) {
    if (picture >= 16u) {
      begins = !open || picture != Cra;
      open = true;
    }
    if (!open) return Admission::Refuse;
    return begins && (picture == 8u || picture == 9u) ? Admission::Skip : Admission::Decode;
  }
};

struct RandomAccessState {
  Entry entry;
  uint32_t iraps = 0;
  uint32_t idrs = 0;
  uint32_t cras = 0;
  uint32_t droppedRasl = 0;
  uint32_t decodedRadl = 0;
  uint32_t prependedParams = 0;
  uint32_t resets = 0;

  void reset(bool isSeek = false)
  {
    entry.reset();
    if (isSeek) ++resets;
  }

  // H.265 8.1.3 (HandleCraAsBlaFlag): both an initial CRA (!entry.open) and a post-reset seek CRA
  // (restart == true) start a new CVS and must be rewritten to BLA_W_LP so firmware drops orphan RASL refs.
  bool shouldRewriteCraAsBla(const Picture &pic, bool restart) const
  {
    return (!entry.open || restart) && pic.cra;
  }

  RaAction classify(const Picture &pic, bool firstFrameInSession, bool restart = false)
  {
    // Derive effective HEVC NAL type even when unit-test fixtures set only boolean flags.
    uint32_t nalType = pic.nalType;
    if (!nalType) {
      if (pic.idr) nalType = 19u;
      else if (pic.bla) nalType = BlaWithLeading;
      else if (pic.cra) nalType = Cra;
      else if (pic.rasl) nalType = 8u;
      else if (pic.radl) nalType = 6u;
      else nalType = 1u;
    }
    const bool craAsBla = shouldRewriteCraAsBla(pic, restart);
    const uint32_t effectiveType = craAsBla ? BlaWithLeading : nalType;
    const bool wasBegins = entry.begins;
    const Admission adm = entry.admit(effectiveType);

    if (pic.idr || pic.cra || pic.bla) {
      ++iraps;
      if (pic.idr) ++idrs;
      if (pic.cra) ++cras;
      if (restart && pic.cra) ++resets;
      const bool needParams = !pic.hasAllParams() || entry.begins || firstFrameInSession;
      if (needParams) ++prependedParams;
      return needParams ? RaAction::PrependParamsAndDecode : RaAction::Decode;
    }

    if (adm == Admission::Refuse) {
      if (firstFrameInSession) return RaAction::RejectWaitIrap;
      ++droppedRasl;
      return RaAction::DropNoOutput;
    }

    if (adm == Admission::Skip) {
      ++droppedRasl;
      return RaAction::DropNoOutput;
    }

    if (pic.radl) {
      ++decodedRadl;
      return RaAction::Decode;
    }

    // Trailing / TSA / STSA picture closes the open-GOP leading-picture window.
    if (!pic.rasl && wasBegins) entry.begins = false;
    return RaAction::Decode;
  }
};

}  // namespace hevc
}  // namespace pianovideo
