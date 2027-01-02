// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace muyuadsp {

// Serialized by the ADSP worker. The remote signal, acceptance by XNU, and
// release of the two boot votes are three separate events.
struct RailHandover {
  enum class Operation : uint8_t { none, clear, accept, release };
  struct Attempt {
    Operation op;
    uint32_t generation;
  };

  uint32_t generation = 1;
  bool signalled = false;
  bool accepted = false;
  bool pendingClear = false;
  // Also covers a start transaction with an uncertain/partial result.
  bool releaseOwed = false;
  unsigned failures = 0;
  int lastError = 0;
  uint64_t retryAt = 0;
  static constexpr unsigned kAttempts = 4;

  bool settled() const
  {
    return signalled && accepted && !pendingClear && !releaseOwed;
  }

  void invalidate()
  {
    ++generation;
    pendingClear = pendingClear || accepted;
    signalled = accepted = false;
    resetBudget();
  }

  void signal()
  {
    if (signalled) return;
    signalled = true;
    if (!pendingClear) resetBudget();
  }

  Attempt next(uint64_t now) const
  {
    if (failures >= kAttempts || now < retryAt) return {Operation::none, generation};
    if (pendingClear) return {Operation::clear, generation};
    if (signalled && !accepted) return {Operation::accept, generation};
    if (signalled && accepted && releaseOwed) return {Operation::release, generation};
    return {Operation::none, generation};
  }

  // Ignore a result if the worker has already moved on to another epoch.
  bool complete(Attempt action, int rc, uint64_t now)
  {
    if (action.generation != generation || action.op == Operation::none || next(now).op != action.op) return false;
    if (rc) {
      lastError = rc;
      ++failures;
      retryAt = failures < kAttempts ? now + (10ULL << (failures - 1u)) : 0;
      return false;
    }
    if (action.op == Operation::clear) pendingClear = false;
    if (action.op == Operation::accept) accepted = true;
    if (action.op == Operation::release) releaseOwed = false;
    resetBudget();
    return true;
  }

  // Only for the existing abort / final teardown path, after the DSP is stopped.
  void recordCleanup(int rc)
  {
    lastError = rc;
    if (!rc) releaseOwed = false;
  }

 private:
  void resetBudget()
  {
    retryAt = 0;
    lastError = 0;
    failures = 0;
  }
};

} // namespace muyuadsp
