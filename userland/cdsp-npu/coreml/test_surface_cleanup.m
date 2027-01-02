// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise error paths without requiring a working accelerator or IOSurface service.
#import "MuyuImageSurfaces.h"
#include <assert.h>
#include <stdio.h>

static unsigned calls;
@interface FixtureCounter : NSObject
+ (uint64_t)hmxCalls;
@end
@implementation FixtureCounter
+ (uint64_t)hmxCalls { return calls; }
@end

#define MuyuDensePair FixtureCounter
#import "MuyuImageSurfaces.m"
#undef MuyuDensePair

@interface FixtureGraph : NSObject
@end
@implementation FixtureGraph
- (unsigned)width { return 16; }
- (unsigned)height { return 1; }
- (NSArray *)outputs { return @[@"a", @"b", @"c"]; }
- (NSArray *)outputShapes { return @[@[@1,@16,@1], @[@1,@16,@1], @[@1,@16,@1]]; }
- (BOOL)matchesHWXLayout:(NSData *)header { return header.length == 1; }
- (NSArray *)evaluateBGRA:(NSData *)image batch:(struct MuyuNpuBatch **)batch error:(NSError **)error {
    assert(image.length == 64 && !batch && !error);
    ++calls;
    NSData *v = [NSMutableData dataWithLength:32];
    return @[v, v, v];
}
@end

@interface FixtureSurface : NSObject {
@public
    uint8_t storage[64];
    unsigned token, locks, unlocks;
    BOOL failLock, failAddress, failUnlock, held;
}
@end
@implementation FixtureSurface
- (unsigned)surfaceID { return token; }
- (NSInteger)planeCount { return 0; }
- (NSInteger)width { return 16; }
- (NSInteger)height { return 1; }
- (NSInteger)bytesPerElement { return token == 1 ? 4 : 2; }
- (NSInteger)bytesPerRow { return 64; }
- (NSInteger)allocationSize { return 64; }
- (unsigned)pixelFormat { return 'BGRA'; }
- (void *)baseAddress { assert(held); return failAddress ? NULL : storage; }
- (int)lockWithOptions:(IOSurfaceLockOptions)flags seed:(uint32_t *)seed {
    assert(!held && !seed && flags == (token == 1 ? kIOSurfaceLockReadOnly : 0));
    if (failLock) return -1;
    ++locks;
    held = YES;
    return 0;
}
- (int)unlockWithOptions:(IOSurfaceLockOptions)flags seed:(uint32_t *)seed {
    assert(held && !seed && flags == (token == 1 ? kIOSurfaceLockReadOnly : 0));
    ++unlocks;
    held = NO;
    return failUnlock ? -1 : 0;
}
@end

int main(void) {
    @autoreleasepool {
        for (unsigned mode = 0; mode < 5; ++mode) {
            for (unsigned fault = 0; fault < 4; ++fault) {
                FixtureSurface *s[4];
                for (unsigned i = 0; i < 4; ++i) {
                    s[i] = [FixtureSurface new];
                    s[i]->token = i + 1;
                    memset(s[i]->storage, 0xa5, 64);
                }
                s[fault]->failLock = mode == 1;
                s[fault]->failAddress = mode == 2;
                s[fault]->failUnlock = mode == 3;
                __block unsigned checks = 0;
                FixtureSurface *a=s[1], *b=s[2], *c=s[3];
                BOOL ok = MuyuEvaluateImageSurfaces((id)[FixtureGraph new], [NSMutableData dataWithLength:1],
                    (id)s[0], (id)@[s[1], s[2], s[3]], NULL, NULL, ^BOOL{
                        assert(a->held && b->held && c->held);
                        ++checks;
                        return mode != 4;
                    });
                assert(checks == (mode == 0 || mode == 4 || (mode == 3 && fault)));
                assert(ok == (mode == 0));
                for (unsigned i = 0; i < 4; ++i) {
                    assert(!s[i]->held && s[i]->locks == s[i]->unlocks);
                    // A failed output unlock is reported after all writes.
                    BOOL written = i && (ok || (mode == 3 && fault));
                    for (unsigned j = 0; j < 64; ++j)
                        assert(s[i]->storage[j] == (written ? 0 : 0xa5));
                }
            }
        }
        puts("[PASS] all acquired surfaces released, no partial publication on lock or address failure");
    }
    return 0;
}
