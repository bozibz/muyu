// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

using thread_call_param_t = void *;
using thread_call_func_t = void (*)(thread_call_param_t, thread_call_param_t);
struct HostThreadCall;
using thread_call_t = HostThreadCall *;
constexpr int THREAD_CALL_PRIORITY_KERNEL = 0;

thread_call_t thread_call_allocate_with_priority(thread_call_func_t, thread_call_param_t, int);
void thread_call_enter(thread_call_t);
void thread_call_free(thread_call_t);
