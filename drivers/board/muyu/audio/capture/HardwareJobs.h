// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLocks.h>

namespace muyucapture {

using HardwareAction = int (*)(void *);

// Background thread helper so slow codec settling never stalls the GPR/PCM worker.
bool initializeHardwareJobs(IOLock *lock, void (*notifyLocked)());
int runHardwareAction(HardwareAction action, void *owner);
bool hasHardwareAction(HardwareAction action);
void cancelHardwareJobs();

} // namespace muyucapture
