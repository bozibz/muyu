/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The part of IOKit and Mach that the backend calls, for a host without them. kernel.cpp implements it. */
#ifndef TEST_IOKITLIB_H
#define TEST_IOKITLIB_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
typedef int kern_return_t;
typedef uint32_t mach_port_t, io_service_t, io_connect_t, task_port_t;
enum { KERN_SUCCESS = 0, MACH_PORT_NULL = 0 };
#define kIOReturnBadArgument ((kern_return_t) 0xe00002c2)
#define kIOReturnNoMemory ((kern_return_t) 0xe00002bd)
#define kIOReturnAborted ((kern_return_t) 0xe00002eb)
#define kIOReturnTimeout ((kern_return_t) 0xe00002d6)
#define kIOReturnBadMessageID ((kern_return_t) 0xe00002d9)

task_port_t mach_task_self(void);
kern_return_t IOServiceOpen(io_service_t service, task_port_t task, uint32_t type, io_connect_t *connection);
kern_return_t IOServiceClose(io_connect_t connection);
kern_return_t IOConnectCallMethod(io_connect_t connection, uint32_t selector, const uint64_t *scalars, uint32_t scalarCount, const void *in,
                                  size_t inBytes, uint64_t *scalarsOut, uint32_t *scalarOutCount, void *out, size_t *outBytes);
#ifdef __cplusplus
}
#endif
#endif
