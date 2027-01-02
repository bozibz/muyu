// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuDensePair.h"

// Load a trusted local .mlmodelc. Configure the DSP module separately.
MuyuDensePair *MuyuLoadEspresso(NSString *directory, NSError **error);

// Parse a bounded snapshot without reopening system cache paths.
MuyuDensePair *MuyuLoadEspressoData(NSData *network, NSData *shape, NSData *weightsData,
                                    NSString **inputName, NSString **outputName, NSError **error);
