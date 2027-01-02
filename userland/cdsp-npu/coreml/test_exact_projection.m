// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline test adapter. Feed one compiled Espresso child or original MIL
// model a packed binary16 tensor. Only the transport and tile are simulated.
#ifndef MUYU_CDSP_HOST_MOCK
#error "Use the host tile backend"
#endif
#import "MuyuEspresso.h"
#import "MuyuMIL.h"
#include <stdio.h>

extern unsigned host_mapped_graphs, host_mapped_rpcs, host_inline_sessions;

static int run(NSString *directory, NSError **error) {
    [MuyuDensePair configureModule:@"/host/simulated"];
    NSString *mil = [directory stringByAppendingPathComponent:@"model.mil"];
    MuyuDensePair *model = [NSFileManager.defaultManager fileExistsAtPath:mil] ?
        MuyuLoadMILData([NSData dataWithContentsOfFile:mil],
            [NSData dataWithContentsOfFile:[directory stringByAppendingPathComponent:@"weights/weight.bin"]], error) :
        MuyuLoadEspresso(directory, error);
    if (!model) return 1;
    size_t bytes = 2ull * model.inputHeight * model.inputWidth * model.inputCount;
    NSMutableData *input = [NSMutableData dataWithLength:bytes];
    if (fread(input.mutableBytes,1,bytes,stdin) != bytes || fgetc(stdin) != EOF || ferror(stdin))
        return 2;
    struct MuyuNpuBatch *batch = NULL;
    NSData *output = [model evaluatePacked:input batch:&batch error:error];
    if (!output || MuyuDensePair.completedEvaluations != 1 ||
        host_inline_sessions + host_mapped_graphs != 1)
        return 3;
    fprintf(stderr,"simulated products=%llu mapped=%u mapped_rpcs=%u inline=%u\n",
            (unsigned long long)MuyuDensePair.hmxCalls, host_mapped_graphs, host_mapped_rpcs, host_inline_sessions);
    if (fwrite(output.bytes,1,output.length,stdout) != output.length || fflush(stdout)) return 4;
    return 0;
}

int main(int argc, char **argv) {
    if (argc!=2) return 64;
    @autoreleasepool {
        NSError *error = nil;
        int rc = run(@(argv[1]), &error);
        if (rc) fprintf(stderr,"projection failed %d %s\n",rc,error.description.UTF8String ?: "");
        return rc;
    }
}
