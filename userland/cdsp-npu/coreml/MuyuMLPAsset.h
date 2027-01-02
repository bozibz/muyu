// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import <Foundation/Foundation.h>

// Encode static Core ML model specifications for the validated three
// projection subset only. Neither operation reads examples or opens a DSP.
NSData *MuyuMLPAsset(NSString *source, NSString *target, NSArray<NSData *> *weights, BOOL split);
NSData *MuyuMLProgramSpec(NSString *source, NSString *target, NSArray<NSDictionary *> *operations);
