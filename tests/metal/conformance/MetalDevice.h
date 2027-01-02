// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import <Metal/Metal.h>

// The system's default device, or, given a driver bundle, that driver's device in this process only. Null with a problem otherwise.
id<MTLDevice> openMetalDevice(NSString *bundlePath, NSString **problem);
