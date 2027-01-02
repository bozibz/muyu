// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host model of XNU's IOMemoryDescriptor::prepare() read-only latch rule (for gop_host.cpp).
#pragma once
#include <stdint.h>
#include "../PianoDpuFlipClient.h"

struct PrepareModel {
  unsigned wired = 0;
  bool readOnly = false;
  bool broken = false;
  unsigned refusals = 0;

  bool prepare(bool asReadOnly)
  {
    if (broken) {
      ++refusals;
      return false;
    }
    if (wired == 0) {
      readOnly = asReadOnly;
      ++wired;
      return true;
    }
    if (readOnly && !asReadOnly) {
      ++refusals;
      return false;
    }
    ++wired;
    return true;
  }

  PianoPrepared prepareShared()
  {
    return pianoPrepareSurface([this](bool ro) { return prepare(ro); });
  }

  void complete()
  {
    if (wired > 0 && --wired == 0)
      readOnly = false;
  }
};
