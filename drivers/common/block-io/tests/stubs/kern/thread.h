// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

using wait_result_t = int;
struct HostThread;
using thread_t = HostThread *;
using thread_continue_t = void (*)(void *, wait_result_t);

kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
void thread_deallocate(thread_t);
void thread_set_thread_name(thread_t, const char *);
