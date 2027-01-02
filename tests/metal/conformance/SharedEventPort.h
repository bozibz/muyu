// SPDX-License-Identifier: BSD-2-Clause-Patent
// A shared event's handle travels in an XPC message only. These take the Mach port such a message would carry out of it, and make a
// handle of a port, for a process that is given ports without XPC.
#pragma once
#import <Metal/Metal.h>

mach_port_t sharedEventPort(MTLSharedEventHandle *handle);
MTLSharedEventHandle *sharedEventHandle(mach_port_t port);
