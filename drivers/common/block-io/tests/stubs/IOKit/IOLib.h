// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstddef>
#include <cstdint>

using IOReturn = int;
using UInt64 = uint64_t;
using kern_return_t = int;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnNotReady = -1;
constexpr IOReturn kIOReturnNoMemory = -2;
constexpr kern_return_t KERN_SUCCESS = 0;
constexpr int THREAD_UNINT = 0;

struct IOLock;
IOLock *IOLockAlloc();
void IOLockFree(IOLock *);
void IOLockLock(IOLock *);
void IOLockUnlock(IOLock *);
void IOLockSleep(IOLock *, void *, int);
void IOLockWakeup(IOLock *, void *, bool);
void *IOMalloc(size_t);
void *IOMallocZero(size_t);
void IOFree(void *, size_t);
