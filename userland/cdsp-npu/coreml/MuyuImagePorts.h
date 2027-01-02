// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuImageSurfaces.h"
#include "MuyuAneProgram.h"

// Consumes the job's send rights on success and failure. The caller owns
// program selection and must supply a graph bound to that program.
MuyuAneResult MuyuConsumeImageJob(MuyuAneImageJob *job, uint64_t program, MuyuImageGraph *graph,
                                  NSData *metadata, struct MuyuNpuBatch **batch, NSError **error, BOOL (^beginWrite)(void));

// Derive the bounded registration geometry only after checking all HWX
// buffer commands against the graph. This does not bind model weights.
BOOL MuyuDescribeImage(MuyuImageGraph *graph, NSData *metadata, MuyuAneImageLayout *layout);

MuyuImageGraph *MuyuLoadCachedImage(const MuyuAneAutoJob *request, NSData **metadata, NSError **error);
