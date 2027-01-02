// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#include <dlfcn.h>

#define MUYU_MODEL_SERVICE @"org.muyu.aned.models"

// Only used for type checking. The XPC interface and its allowed classes
// come from AppleNeuralEngine on the running OS.
@protocol MuyuModelObject
+ (instancetype)modelAtURL:(NSURL *)url key:(id)key;
@property(readonly) NSURL *modelURL;
@property uint64_t programHandle;
@end

typedef void (^MuyuLoadReply)(BOOL, NSDictionary *, uint64_t, uint64_t, int8_t, uint32_t, uint32_t,
                              NSString *, NSError *);
@protocol MuyuModelMethods
- (void)compileModel:(id)model
    sandboxExtension:(id)ext
             options:(id)options
                 qos:(unsigned)qos
           withReply:(void (^)(BOOL, NSDictionary *, NSString *, NSError *))reply;
- (void)loadModel:(id)model
    sandboxExtension:(id)ext
             options:(id)options
                 qos:(unsigned)qos
           withReply:(MuyuLoadReply)reply;
- (void)loadModelNewInstance:(id)model
                     options:(id)options
             modelInstParams:(id)params
                         qos:(unsigned)qos
                   withReply:(MuyuLoadReply)reply;
- (void)unloadModel:(id)model
            options:(id)options
                qos:(unsigned)qos
          withReply:(void (^)(BOOL, NSError *))reply;
@end

static inline NSXPCInterface *MuyuModelInterface(void) {
    static NSXPCInterface *iface;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *framework = dlopen(
            "/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW);
        if (!framework)
            return;
        NSXPCInterface *(*factory)(void) = dlsym(framework, "_ANEDaemonInterface");
        if (factory)
            iface = factory();
    });
    return iface;
}
