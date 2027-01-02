// SPDX-License-Identifier: BSD-2-Clause-Patent
// Runs slow board hardware setup/teardown outside the ADSP GPR worker thread.
#include <kern/thread_call.h>
#include "AudioSequence.h"
#include "HardwareJobs.h"

namespace muyucapture {
namespace {

thread_call_t work;
IOLock *lock;
void (*notifyLocked)();
HardwareAction pending;
void *owner;
bool done;
int result;

void execute(thread_call_param_t, thread_call_param_t)
{
    if (!lock) return;
    IOLockLock(lock);
    HardwareAction action = pending;
    void *context = owner;
    IOLockUnlock(lock);
    if (!action) return;
    const int rc = action(context);
    IOLockLock(lock);
    result = rc;
    done = true;
    if (notifyLocked) notifyLocked();
    IOLockUnlock(lock);
}

} // namespace

bool initializeHardwareJobs(IOLock *sharedLock, void (*notify)())
{
    lock = sharedLock;
    notifyLocked = notify;
    work = thread_call_allocate_with_options(execute, nullptr, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    return work != nullptr;
}

bool hasHardwareAction(HardwareAction action)
{
    if (!lock) return false;
    IOLockLock(lock);
    const bool ours = pending == action;
    IOLockUnlock(lock);
    return ours;
}

int runHardwareAction(HardwareAction action, void *context)
{
    if (!work || !lock) return action(context);
    IOLockLock(lock);
    if (pending) {
        int rc = ArLocalPending;
        if (pending == action && done) {
            rc = result;
            pending = nullptr;
            done = false;
        }
        IOLockUnlock(lock);
        return rc;
    }
    pending = action;
    owner = context;
    done = false;
    IOLockUnlock(lock);
    thread_call_enter(work);
    return ArLocalPending;
}

void cancelHardwareJobs()
{
    if (work) thread_call_cancel_wait(work);
    if (!lock) return;
    IOLockLock(lock);
    pending = nullptr;
    owner = nullptr;
    done = false;
    IOLockUnlock(lock);
}

} // namespace muyucapture
