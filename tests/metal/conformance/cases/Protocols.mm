// SPDX-License-Identifier: BSD-2-Clause-Patent
// Whether every object answers every method of its protocol. A driver's classes inherit from Metal's, which answer some methods only
// by raising; and a driver may stand one function in for many methods it has not got. Neither shows until an application calls one.
#import "../Gpu.h"
#include <dlfcn.h>
#include <map>
#include <objc/runtime.h>
#include <ptrauth.h>
#include <set>
#include <signal.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

namespace {

struct Subject {
    NSString *name;
    id object;
    Protocol *protocol;
};

void collect(Protocol *protocol, bool required, std::set<SEL> &selectors) {
    if (protocol_isEqual(protocol, @protocol(NSObject))) return;
    unsigned count = 0;
    objc_method_description *methods = protocol_copyMethodDescriptionList(protocol, required, true, &count);
    for (unsigned i = 0; i < count; i++) selectors.insert(methods[i].name);
    free(methods);
    Protocol *__unsafe_unretained *parents = protocol_copyProtocolList(protocol, &count);
    for (unsigned i = 0; i < count; i++) collect(parents[i], required, selectors);
    free(parents);
}

bool isMetals(IMP method) {
    Dl_info info;
    return dladdr(ptrauth_strip(reinterpret_cast<void *>(method), ptrauth_key_function_pointer), &info) &&
           [@(info.dli_fname) containsString:@"/Metal.framework/"];
}

constexpr int raised = 42;
pid_t tester;
void unrecognized(id self, SEL, SEL method) {
    if (getpid() != tester) _exit(raised);
    fail(@"-[%s %s] is not there", object_getClassName(self), sel_getName(method));
}

// Whether the method only raises, found by calling it with zeros in a copy of this process. One that does anything else may well
// crash on zeros, which is no matter here.
bool onlyRaises(id object, SEL selector, IMP method) {
    pid_t child = fork();
    if (!child) {
        for (int problem : {SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGABRT, SIGALRM}) signal(problem, [](int) { _exit(0); });
        alarm(1);
        using Method = void (*)(id, SEL, void *, void *, void *, void *, void *, void *);
        reinterpret_cast<Method>(method)(object, selector, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
        _exit(0);
    }
    int status = 0;
    waitpid(child, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == raised;
}

void inspect(const Subject &subject) {
    require(subject.object, @"there is no %@ to look at", subject.name);
    std::set<SEL> required, all;
    collect(subject.protocol, true, required);
    all = required;
    collect(subject.protocol, false, all);
    Class type = object_getClass(subject.object);
    IMP forwarding = class_getMethodImplementation(type, sel_registerName("noObjectHasThisMethod:"));
    std::map<IMP, std::vector<SEL>> own;
    std::vector<std::string> missing, raising, shared;
    for (SEL selector : all) {
        IMP method = class_getMethodImplementation(type, selector);
        if (method == forwarding || !class_getInstanceMethod(type, selector)) {
            if (required.count(selector)) missing.push_back(sel_getName(selector));
        } else if (isMetals(method)) {
            if (required.count(selector) && onlyRaises(subject.object, selector, method)) raising.push_back(sel_getName(selector));
        } else {
            own[method].push_back(selector);
        }
    }
    for (auto &[method, selectors] : own)
        if (selectors.size() > 1)
            for (SEL selector : selectors) shared.push_back(sel_getName(selector));
    auto report = [&](const std::vector<std::string> &names, const char *what) {
        std::string list;
        for (const std::string &name : names) list += " " + name;
        if (!names.empty()) mismatch(@"%@ (%s): %zu methods %s:%s", subject.name, class_getName(type), names.size(), what, list.c_str());
    };
    report(missing, "missing");
    report(raising, "only raise");
    report(shared, "share a function with another method");
}

void inspectAll(std::initializer_list<Subject> subjects) {
    tester = getpid();
    class_replaceMethod(NSObject.class, @selector(doesNotRecognizeSelector:), reinterpret_cast<IMP>(unrecognized), "v24@0:8:16");
    for (const Subject &subject : subjects) inspect(subject);
}

id<MTLRenderPipelineState> anyRenderPipeline() {
    return pipeline(@"vertex float4 v(uint id [[vertex_id]]) { return cover(id); }\nfragment float4 f() { return 1; }\n");
}

}  // namespace

CASE("protocol.device-and-queue", 240) {
    inspectAll({{@"device", device, @protocol(MTLDevice)}, {@"queue", queue, @protocol(MTLCommandQueue)},
                {@"command buffer", [queue commandBuffer], @protocol(MTLCommandBuffer)}});
}

CASE("protocol.encoders", 240) {
    id<MTLCommandEncoder> render = [[queue commandBuffer] renderCommandEncoderWithDescriptor:passTo(target(4, 4))];
    id<MTLCommandEncoder> compute = [[queue commandBuffer] computeCommandEncoder], blit = [[queue commandBuffer] blitCommandEncoder];
    id<MTLCommandEncoder> parallel = [[queue commandBuffer] parallelRenderCommandEncoderWithDescriptor:passTo(target(4, 4))];
    inspectAll({{@"render encoder", render, @protocol(MTLRenderCommandEncoder)},
                {@"compute encoder", compute, @protocol(MTLComputeCommandEncoder)},
                {@"blit encoder", blit, @protocol(MTLBlitCommandEncoder)},
                {@"parallel encoder", parallel, @protocol(MTLParallelRenderCommandEncoder)}});
    for (id<MTLCommandEncoder> encoder in @[render, compute, blit, parallel]) [encoder endEncoding];   // or Metal aborts when it goes
}

CASE("protocol.resources", 240) {
    MTLHeapDescriptor *heapDescriptor = [MTLHeapDescriptor new];
    heapDescriptor.size = 1 << 20;
    MTLIndirectCommandBufferDescriptor *indirect = [MTLIndirectCommandBufferDescriptor new];
    indirect.commandTypes = MTLIndirectCommandTypeDraw;
    MTLIndirectCommandBufferDescriptor *dispatching = [MTLIndirectCommandBufferDescriptor new];
    dispatching.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
    id<MTLIndirectCommandBuffer> draws = [device newIndirectCommandBufferWithDescriptor:indirect maxCommandCount:1 options:0];
    id<MTLIndirectCommandBuffer> dispatches = [device newIndirectCommandBufferWithDescriptor:dispatching maxCommandCount:1 options:0];
    inspectAll({{@"buffer", buffer(16), @protocol(MTLBuffer)},
                {@"texture", target(4, 4), @protocol(MTLTexture)},
                {@"heap", [device newHeapWithDescriptor:heapDescriptor], @protocol(MTLHeap)},
                {@"indirect command buffer", draws, @protocol(MTLIndirectCommandBuffer)},
                {@"indirect render command", [draws indirectRenderCommandAtIndex:0], @protocol(MTLIndirectRenderCommand)},
                {@"indirect compute command", [dispatches indirectComputeCommandAtIndex:0], @protocol(MTLIndirectComputeCommand)},
                {@"residency set", [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil], @protocol(MTLResidencySet)}});
}

CASE("protocol.states-and-events", 240) {
    id<MTLLibrary> functions = library(@R"metal(
struct Arguments { texture2d<float> image; };
kernel void run(constant Arguments &given [[buffer(0)]], device float *out [[buffer(1)]]) { *out = given.image.read(uint2(0)).x; }
)metal");
    id<MTLFunction> made = function(functions, @"run");
    inspectAll({{@"library", functions, @protocol(MTLLibrary)},
                {@"function", made, @protocol(MTLFunction)},
                {@"argument encoder", [made newArgumentEncoderWithBufferIndex:0], @protocol(MTLArgumentEncoder)},
                {@"compute pipeline", kernel(functions), @protocol(MTLComputePipelineState)},
                {@"render pipeline", anyRenderPipeline(), @protocol(MTLRenderPipelineState)},
                {@"sampler", [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]], @protocol(MTLSamplerState)},
                {@"depth state", [device newDepthStencilStateWithDescriptor:[MTLDepthStencilDescriptor new]], @protocol(MTLDepthStencilState)},
                {@"event", [device newEvent], @protocol(MTLEvent)},
                {@"shared event", [device newSharedEvent], @protocol(MTLSharedEvent)},
                {@"fence", [device newFence], @protocol(MTLFence)}});
}
