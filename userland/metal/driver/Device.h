// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "Formats.h"
#include "../backend/adreno.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>

NS_ASSUME_NONNULL_BEGIN

@class AdrenoBuffer, AdrenoMemory, AdrenoTexture;
class Submissions;

// The one Metal device of a process.
@interface AdrenoDevice : _MTLDevice <MTLDeviceSPI> {
@public
    adreno::Device *_gpu;
    std::atomic<uint64_t> _allocatedBytes;
    std::mutex _sparseLock;                            // of where the tiles of all sparse resources are, in the order of their changes
}
- (nullable instancetype)initWithAccelerator:(io_service_t)accelerator;
@property (nonatomic, readonly) uint64_t registryID;

// The memory of SURFACE; the same object for as long as one is in use, so everything made of it is one resource.
- (nullable AdrenoMemory *)memoryOfSurface:(IOSurfaceRef)surface;
// Schedules an idle TTL prune of cached whole BOs so memory returns to the kernel promptly when idle.
- (void)scheduleBoCacheTrim;

// Memory for a memoryless texture. What is in it ends with the pass, so once its texture is gone another can have it at once, with the GPU
// yet to run either's: it is one resource to hazard tracking. Core Animation makes such a texture for every surface of every frame.
@property (nonatomic, readonly) AdrenoMemory *noMemory;
- (nullable AdrenoMemory *)takeMemoryless:(MTLSizeAndAlign)size;
- (void)giveMemoryless:(AdrenoMemory *)memory;

// A texture that is a copy or holds codes takes an encoder more than its slot. Its ID says so, and finds it for as long as it lives.
- (MTLResourceID)resourceIDOfSpecial:(AdrenoTexture *)texture;
- (nullable AdrenoTexture *)specialTextureAt:(MTLResourceID)resource;   // null for any other

// What the unfinished work of the device's queues uses.
- (void)add:(const std::shared_ptr<Submissions> &)queue;
- (bool)isUsing:(AdrenoMemory *)memory;
- (void)waitForUseOf:(AdrenoMemory *)memory;

// Records work outside any command buffer, runs it and waits for it: false when the GPU failed.
- (bool)run:(const std::function<void(VkCommandBuffer)> &)record on:(AdrenoMemory *)memory;
@end

// Capabilities.mm: every answer about what the device can do.
@interface AdrenoDevice (Capabilities)
@end

// Compiler.mm: how functions get compiled.
@interface AdrenoDevice (Compiler)
- (nullable MTLCompiler *)newCompilerWithFlags:(uint64_t)flags;
@end

void logRefusal(NSString *what);                       // once per text and process, to the unified log
void startThread(const char *name, std::function<void()> run);              // with the priority of what a user waits for

// Methods that have nothing behind them: a command, which fails its command buffer naming itself, and one that makes an object, which
// makes none. tests/metal/driver_contract.py knows them by their section.
#define REFUSAL __attribute__((section("__TEXT,__refused,regular,pure_instructions")))
#define REFUSED(...) - (void)__VA_ARGS__ REFUSAL { [self refuse:_cmd]; }
#define REFUSED_OBJECT(...) - (id)__VA_ARGS__ REFUSAL { logRefusal(NSStringFromSelector(_cmd)); return nil; }

NSError *driverError(NSString *text);

NS_ASSUME_NONNULL_END
