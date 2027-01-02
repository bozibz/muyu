// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuImagePorts.h"

int MuyuImageChild(MuyuImageGraph *graph, NSData *header);
BOOL MuyuImageParent(char **argv, IOSurface *input, NSArray<IOSurface *> *outputs, uint64_t *calls);
