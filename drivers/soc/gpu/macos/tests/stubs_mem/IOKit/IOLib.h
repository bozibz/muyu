// SPDX-License-Identifier: MIT
// Minimal host-test stub for <IOKit/IOLib.h> with hookable IOLog.
#pragma once
#include <IOKit/IOReturn.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

static inline void IODelay(unsigned int microseconds) { (void)microseconds; }
static inline void IOSleep(unsigned int milliseconds) { (void)milliseconds; }
extern "C" void IOLog(const char *fmt, ...);

#define IONewData(T, count) static_cast<T *>(::calloc(size_t(count) ? size_t(count) : 1u, sizeof(T)))
#define IODeleteData(ptr, T, count) do { (void)sizeof(T); (void)(count); ::free(ptr); } while (0)
static inline void *IOMallocZero(size_t bytes) { return ::calloc(bytes ? bytes : 1u, 1u); }
static inline void IOFree(void *ptr, size_t bytes) { (void)bytes; ::free(ptr); }
