// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>

#import <IOSurface/IOSurfaceObjC.h>
#define MUYU_ESPRESSO_SERVICE @"org.muyu.aned.espresso"

@protocol MuyuEspressoRPC
- (void)bindProgram:(uint64_t)program
              input:(IOSurface *)input
             output:(IOSurface *)output
          withReply:(void (^)(NSUUID *))reply;
- (void)bind:(NSUUID *)handle
        input:(IOSurface *)input
       output:(IOSurface *)output
    withReply:(void (^)(uint64_t))reply;
- (void)frameCalls:(NSUUID *)handle withReply:(void (^)(uint64_t))reply;
- (void)loadWithReply:(void (^)(NSUUID *, NSError *))reply;
- (void)evaluate:(NSUUID *)handle
           input:(IOSurface *)input
          output:(IOSurface *)output
       withReply:(void (^)(uint64_t, NSError *))reply;
- (void)unload:(NSUUID *)handle withReply:(void (^)(BOOL))reply;
@end

#ifdef __cplusplus
extern "C"
#endif
    int MuyuServeEspresso(NSString *directory, BOOL models);
