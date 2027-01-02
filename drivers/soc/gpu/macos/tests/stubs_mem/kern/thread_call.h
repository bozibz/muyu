// SPDX-License-Identifier: MIT
// Minimal host-test stub for <kern/thread_call.h>.
#pragma once
#include <mach/boolean.h>

typedef void *thread_call_t;
typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t param0, thread_call_param_t param1);

enum { THREAD_CALL_PRIORITY_USER = 2 };

extern "C" thread_call_t thread_call_allocate_with_priority(thread_call_func_t func, thread_call_param_t param0, int priority);
extern "C" void thread_call_free(thread_call_t call);
extern "C" boolean_t thread_call_enter1(thread_call_t call, thread_call_param_t param1);
extern "C" boolean_t thread_call_cancel_wait(thread_call_t call);
