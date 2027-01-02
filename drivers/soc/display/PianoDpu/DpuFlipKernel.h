// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDpu B1b in the kernel (DpuFlip.cpp).
#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>
#include <string.h>
#include <LogLine.h>
#include "DpuSurvey.h"

class IOService;
class OSSymbol;
struct PianoDpuScanoutRequest;
struct PianoDpuScanoutDiagnostics;

namespace pianodpu {

namespace flip { struct Stats; struct CleanQualification; }

// One driver log line, in pieces of the console's 254 characters, each after the first starting with "PianoDpu: + "
// (drivers/common/log/LogLine.h).
inline void vlog(const char *fmt, va_list ap) { erhai_log::vlogf("PianoDpu: ", fmt, ap); }

// piano-dpu=2: B1b's ladder (piano-dpu-flip=N) on the calling thread, after the survey s and m
// (smmuLevel: piano-dpu-smmu, 3 lets a bank the boot loader translates be walked and taken over). Step 4 does not return while
// it serves: the thread then watches the surface on the panel (piano-dpu-watch) and logs the summaries.
void flipRun(IOService *owner, const Survey &s, const SmmuSurvey &m, uint32_t smmuLevel);

// PianoDpu::callPlatformFunction: true when name is "PianoDpuFlip" (PianoDpuFlipClient.h), with *result set.
bool flipFunction(const OSSymbol *name, void *request, void *handoff, IOReturn *result);
bool vsyncFunction(const OSSymbol *name, void *request, IOReturn *result);
bool flipStatsSnapshot(flip::Stats &stats, flip::CleanQualification &clean);
IOReturn scanoutRead(PianoDpuScanoutRequest *request, PianoDpuScanoutDiagnostics *diagnostics);

// Serializes timing and PCC transactions with flips.
IOLock *flipTransactionLock();
void flipInvalidateCleanEpochs();   // caller holds flipTransactionLock()
bool flipDisplayRateVote(unsigned hz);      // update the active display client, never release it
uint32_t flipUnderrunEpoch();               // monotonically counts IRQ reports, even after a flip drains sticky
uint32_t flipPendingUnderruns(bool clear);   // underruns acknowledged by the interrupt handler

// The panel worker calls these as a pair after the flip ladder has finished.
bool flipPanelBegin();
void flipPanelEnd(bool paused, bool woke = false);

// Idle refresh activity kinds signaled from DpuFlip.cpp into DpuSlices.cpp.
enum DpuIdleEventKind : unsigned {
  kDpuIdleDirtyFrame = 1u,
  kDpuIdleInput = 2u,
  kDpuIdleCursor = 3u,
};
void dpuSlicesIdleEvent(unsigned kind);

}  // namespace pianodpu
