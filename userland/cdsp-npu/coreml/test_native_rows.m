// SPDX-License-Identifier: BSD-2-Clause-Patent
// Direct system ANE execution of a rank-two FP16 MIL file, independent
// of the placement policy used by MLModel.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceObjC.h>
#include <unistd.h>

BOOL MuyuNativeImage(NSString *, NSString *, IOSurface *, NSArray<IOSurface *> *, NSError **);

static IOSurface *matrix(unsigned rows, unsigned cols) {
    return [[IOSurface alloc] initWithProperties:@{
        IOSurfacePropertyKeyWidth:@(cols), IOSurfacePropertyKeyHeight:@(rows),
        IOSurfacePropertyKeyBytesPerElement:@2, IOSurfacePropertyKeyBytesPerRow:@(2*cols),
        IOSurfacePropertyKeyPixelFormat:@0
    }];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (!geteuid() || argc!=4) return 64;
        NSData *x=[NSData dataWithContentsOfFile:@(argv[2])];
        NSData *reference=[NSData dataWithContentsOfFile:@(argv[3])];
        if (x.length!=64*256*2 || reference.length!=64*128*2) return 2;
        IOSurface *input=matrix(64,256), *output=matrix(64,128);
        if (input.allocationSize<(NSInteger)x.length || output.allocationSize<(NSInteger)reference.length ||
            [input lockWithOptions:0 seed:NULL]) return 3;
        memcpy(input.baseAddress,x.bytes,x.length);
        if ([input unlockWithOptions:0 seed:NULL] || [output lockWithOptions:0 seed:NULL]) return 3;
        memset(output.baseAddress,0xff,reference.length);
        if ([output unlockWithOptions:0 seed:NULL]) return 3;
        NSError *error=nil;
        if (!MuyuNativeImage(nil,@(argv[1]),input,@[output],&error)) {
            NSLog(@"ANE failure: %@",error);
            return 4;
        }
        if ([output lockWithOptions:kIOSurfaceLockReadOnly seed:NULL]) return 3;
        const uint16_t *actual=output.baseAddress, *expected=reference.bytes;
        unsigned matches=0;
        for (unsigned i=0;i<8192;++i) matches+=actual[i]==expected[i] && (actual[i]&0x7c00)!=0x7c00;
        if ([output unlockWithOptions:kIOSurfaceLockReadOnly seed:NULL]) return 3;
        if (matches==8192) puts("scores=8192/8192 max_delta=0 native=1");
        else fprintf(stderr,"native rows matched=%u/8192\n",matches);
        return matches==8192 ? 0 : 5;
    }
}
