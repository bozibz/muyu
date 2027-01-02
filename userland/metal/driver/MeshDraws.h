// SPDX-License-Identifier: BSD-2-Clause-Patent
// Draws with object and mesh functions, which run as compute functions in front of the pass. It then draws what they left in memory, with
// commands they wrote: see shader::MeshDraw.
#pragma once
#import "Arguments.h"

#include <span>

NS_ASSUME_NONNULL_BEGIN

// A function that runs as a compute function, as an encoder has it: what is bound for it, and the record of that which it last ran with.
struct KernelStage {
    StageArguments arguments;                          // that Metal 3 sets one by one, until a table is set
    BoundArguments bound{arguments};
    uint32_t threadgroupBytes[31] = {};
    const KernelFunction *_Nullable function = nullptr;
    shader::Grid grid = {};
    uint64_t record = 0;
};
struct MeshStages {
    KernelStage object, mesh;
};

struct MeshDraw {
    struct Run {
        VkPipeline _Nullable pipeline;                 // null for an object function that there is none of
        uint64_t record;
        adreno::Dispatch dispatch;                     // in the grid of the draw, for the first of the two
    };
    Run object, mesh;
    uint32_t threadgroups;                             // in that grid, unless its size is in memory
    uint32_t payloadBytes, corners;                    // as in the shader::MeshDraw
    bool shared;
    bool waits;                                        // for the functions of the draws before it
    Slice memory;                                      // a shader::MeshDraw
};

// Runs the functions of DRAWS, which can be drawn after that.
void runMeshes(Recording &recording, std::span<const MeshDraw> draws);

// What the mesh draws of one command buffer take their memory from, the CPU's share first: a shader::MeshHeap. How much the functions make
// is known only once they ran. If it is too much the command buffer fails, and those after it get more.
class MeshMemory {
public:
    explicit MeshMemory(AdrenoDevice *device);
    ~MeshMemory();
    MeshMemory(const MeshMemory &) = delete;
    bool make(Upkeep &upkeep);                         // false without memory

    uint64_t heap() const { return _heap.address; }
    uint64_t start() const { return _memory.address; }
    uint64_t take(uint64_t bytes);                     // for the GPU, or past the end
    NSString *_Nullable shortage();                    // of what was taken so far, by the GPU too once it is done

private:
    AdrenoDevice *__unsafe_unretained _device;
    adreno::Allocation _memory = {};
    uint64_t _bytes = 0, _taken = 0;
    Slice _heap = {};
};

NS_ASSUME_NONNULL_END
