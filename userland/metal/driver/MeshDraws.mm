// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MeshDraws.h"
#import "Draws.h"

#include <algorithm>
#include <os/lock.h>

// ---- memory

namespace {

constexpr size_t heapsKept = 3;                        // as many command buffers as are on their way at once

os_unfair_lock heapLock = OS_UNFAIR_LOCK_INIT;
uint64_t heapBytes = 64 << 20;                         // of every heap from now on: some 10000 meshlets of 126 triangles
std::vector<adreno::Allocation> &heaps() {
    static auto *kept = new std::vector<adreno::Allocation>;
    return *kept;
}

}  // namespace

MeshMemory::MeshMemory(AdrenoDevice *device) : _device(device) {}

bool MeshMemory::make(Upkeep &upkeep) {
    os_unfair_lock_lock(&heapLock);
    _bytes = heapBytes;
    if (!heaps().empty()) {
        _memory = heaps().back();
        heaps().pop_back();
    }
    os_unfair_lock_unlock(&heapLock);
    if (!_memory.address && !adreno::allocate(_device->_gpu, _bytes, 4096, adreno::Storage::Private, &_memory)) return false;
    const shader::MeshHeap heap = {_memory.address, uint32_t(_bytes / shader::meshUnitBytes), 0};
    _heap = upkeep.copy(&heap, sizeof heap);
    return true;
}

MeshMemory::~MeshMemory() {
    if (!_memory.address) return;
    os_unfair_lock_lock(&heapLock);
    const bool keep = _bytes == heapBytes && heaps().size() < heapsKept;
    if (keep) heaps().push_back(_memory);
    os_unfair_lock_unlock(&heapLock);
    if (!keep) adreno::free(_device->_gpu, _memory);
}

uint64_t MeshMemory::take(uint64_t bytes) {
    const uint64_t place = _taken;
    _taken = std::min<uint64_t>(place + (bytes + shader::meshUnitBytes - 1) / shader::meshUnitBytes, UINT32_MAX);
    static_cast<shader::MeshHeap *>(_heap.contents)->used = uint32_t(_taken);
    return _memory.address + place * shader::meshUnitBytes;
}

NSString *MeshMemory::shortage() {
    const uint64_t used = uint64_t(static_cast<const shader::MeshHeap *>(_heap.contents)->used) * shader::meshUnitBytes;
    if (used <= _bytes) return nil;
    const uint64_t most = std::min(_device->_gpu->limits.workingSetBytes / 8, _device->_gpu->limits.maxBufferBytes);
    std::vector<adreno::Allocation> small;
    os_unfair_lock_lock(&heapLock);
    if (const uint64_t wanted = std::min(std::bit_ceil(used), most); wanted > heapBytes) {
        heapBytes = wanted;
        small.swap(heaps());
    }
    os_unfair_lock_unlock(&heapLock);
    for (const adreno::Allocation &one : small) adreno::free(_device->_gpu, one);
    return [NSString stringWithFormat:@"object and mesh functions that make %llu MB or more, with memory for %llu MB", used >> 20, _bytes >> 20];
}

// ---- in front of the pass

namespace {

uint64_t gridOf(const MeshDraw &draw, bool meshes) {
    return draw.memory.address + (meshes ? offsetof(shader::MeshDraw, meshes.grid) : offsetof(shader::MeshDraw, objects.grid));
}
const MeshDraw::Run &first(const MeshDraw &draw) { return draw.object.pipeline ? draw.object : draw.mesh; }
bool isInMemory(const MeshDraw &draw) { return first(draw).dispatch.indirect; }
// Whether it takes the GPU to know how many threadgroups of one of the functions there are.
bool isCounted(const MeshDraw &draw, bool meshes) { return draw.object.pipeline ? meshes || isInMemory(draw) : meshes && isInMemory(draw); }

void describe(const MeshDraw &draw, MeshMemory &memory) {
    using shader::Meshlet, shader::DrawCommand;
    shader::MeshDraw said = {.heap = memory.heap(), .memory = memory.start(), .payloadBytes = draw.payloadBytes, .corners = draw.corners,
                             .shared = draw.shared};
    if (draw.object.pipeline && !isInMemory(draw)) {
        said.objects.count = draw.threadgroups;
        said.objects.memory = memory.take(draw.threadgroups * uint64_t(sizeof(shader::MeshGrid) + draw.payloadBytes));
    } else if (!isInMemory(draw)) {
        const uint32_t draws = (draw.threadgroups - 1) / Meshlet::perDraw + 1, meshletBytes = draw.threadgroups * sizeof(Meshlet);
        said.meshes.count = draw.threadgroups;
        said.meshes.memory = memory.take(meshletBytes + draws * uint64_t(4 * DrawCommand::words));
        std::ranges::copy(std::array{draws, 1u, 1u}, said.draws);
        said.jump = shader::Jump::to(said.meshes.memory + meshletBytes, draws * DrawCommand::words);
    }
    memcpy(draw.memory.contents, &said, sizeof said);
}

void makeRoom(Recording &recording, const MeshDraw &draw, bool meshes) {
    const shader::MeshRoom room = {draw.memory.address, meshes, meshes && draw.object.pipeline};
    recording.step(adreno::Step::MakeMeshRoom, recording.upkeep.copy(&room, sizeof room).address, adreno::stepThreads, adreno::stepThreads);
}

void run(Recording &recording, const MeshDraw &draw, bool meshes) {
    const MeshDraw::Run &function = meshes ? draw.mesh : draw.object;
    const uint64_t constants[] = {function.record, draw.memory.address};
    static_assert(!shader::recordAddressOffset(shader::Stage::Mesh) && shader::meshDrawOffset == sizeof *constants);
    adreno::Dispatch dispatch = function.dispatch;
    if (isCounted(draw, meshes)) dispatch.indirect = gridOf(draw, meshes);
    VkCommandBuffer commands = recording.commands();
    recording.invalidateComputePipeline();
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, function.pipeline);
    vkCmdPushConstants(commands, recording.device->_gpu->layout, VK_SHADER_STAGE_ALL, 0, sizeof constants, constants);
    adreno::dispatch(commands, dispatch);
}

void runTogether(Recording &recording, std::span<const MeshDraw> draws) {
    VkCommandBuffer commands = recording.commands();
    const auto wait = [&](Units from, Units to) {
        Barrier barrier;
        barrier.add(from, to);
        record(commands, barrier);
    };
    if (std::ranges::any_of(draws, isInMemory)) {
        for (const MeshDraw &draw : draws)
            if (const uint64_t grid = first(draw).dispatch.indirect) adreno::copyArguments(commands, grid, gridOf(draw, !draw.object.pipeline), 3);
        wait(bit(UnitTransfer), bit(UnitCompute));
    }
    for (bool meshes : {false, true}) {
        bool counts = false, runs = false;
        for (const MeshDraw &draw : draws) {
            if (!isCounted(draw, meshes)) continue;
            makeRoom(recording, draw, meshes);
            counts = true;
        }
        if (counts) wait(bit(UnitCompute), bit(UnitCommand) | bit(UnitCompute));
        for (const MeshDraw &draw : draws) {
            if (!meshes && !draw.object.pipeline) continue;
            run(recording, draw, meshes);
            runs = true;
        }
        if (runs) wait(bit(UnitCompute), bit(UnitCompute));
    }
}

}  // namespace

void runMeshes(Recording &recording, std::span<const MeshDraw> draws) {
    if (draws.empty()) return;
    if (!recording.meshMemory) {
        recording.meshMemory = std::make_unique<MeshMemory>(recording.device);
        if (!recording.meshMemory->make(recording.upkeep)) return recording.failWithoutMemoryFor(@"meshes");
    }
    for (const MeshDraw &draw : draws) describe(draw, *recording.meshMemory);
    if (NSString *shortage = recording.meshMemory->shortage())
        return recording.failWith(commandBufferError(MTLCommandBufferErrorOutOfMemory, shortage));
    for (size_t first = 0, last; first < draws.size(); first = last) {
        for (last = first + 1; last < draws.size() && !draws[last].waits;) last++;
        runTogether(recording, draws.subspan(first, last - first));
    }
    for (const MeshDraw &draw : draws) {
        const uint64_t said = draw.memory.address;
        recording.step(adreno::Step::MakeMeshletDraws, said, {.indirect = said + offsetof(shader::MeshDraw, draws)});
    }
    Barrier drawn;                                     // and what else they wrote is there for the fragments
    drawn.add(bit(UnitCompute), bit(UnitCommand) | bit(UnitVertex) | bit(UnitFragment));
    record(recording.commands(), drawn);
}

// ---- encoding

MeshStages &Draws::meshStages() {
    if (!_meshStages) _meshStages = std::make_unique<MeshStages>();
    return *_meshStages;
}

// Puts what a draw runs FUNCTION with into RUN, whose dispatch has the grid. False when it cannot run.
bool Draws::prepare(KernelStage &stage, const KernelFunction &function, MTLSize threads, const void *draw, MeshDraw::Run &run) {
    const NSUInteger count = threads.width * threads.height * threads.depth;
    const shader::Arguments &used = function.interface.arguments;
    if (!count || count > function.mostThreads) {
        _recording.fail([NSString stringWithFormat:@"a threadgroup of %lu threads, not of 1 to %u, in a render pass", count, function.mostThreads]);
        return false;
    }
    if (stage.bound->coded(used)) {
        _recording.fail(@"a texture of video or an extended range in an object, mesh or tile function");
        return false;
    }
    uint32_t places[std::extent_v<decltype(stage.threadgroupBytes)>];
    run.dispatch.threadgroupBytes = placeThreadgroupMemory(used, function.threadgroupBytes, stage.threadgroupBytes, places);
    const bool sameGrid = !used.readsGrid || !memcmp(run.dispatch.threadsPerGrid, stage.grid.threads, sizeof stage.grid.threads);
    if (stage.function != &function || stage.bound.changed() || !sameGrid || draw) {
        stage.bound->forEachMemory(used, [&](AdrenoMemory *__unsafe_unretained memory, bool written) { use(memory, bit(UnitCompute), written); });
        stage.bound->forEachCopy(used, [&](AdrenoTexture *__unsafe_unretained texture, bool written) { _part->copies.add(texture, written); });
        memcpy(stage.grid.threads, run.dispatch.threadsPerGrid, sizeof stage.grid.threads);
        stage.record = stage.bound->write(upkeep, function.interface, {&stage.grid, used.readsTiles ? _tileMemory : places, draw});
        stage.bound.written();
        stage.function = &function;
    }
    run.pipeline = function.pipeline;
    run.record = stage.record;
    const NSUInteger sides[] = {threads.width, threads.height, threads.depth};
    std::ranges::copy(sides, run.dispatch.threadsPerThreadgroup);
    return true;
}

// A draw of THREADGROUPS in the grid of FIRST, which is of the object function if there is one.
void Draws::drawMeshes(const adreno::Dispatch &first, uint64_t threadgroups, MTLSize object, MTLSize mesh) {
    if (!_pipeline || !_pipeline->_mesh.pipeline) return _recording.fail(@"a mesh draw without a mesh pipeline");
    if (_drawsBeforeMeshes) return _recording.fail(@"object and mesh functions that wait for draws of their own pass");
    if (!first.indirect && !threadgroups) return;
    if (threadgroups > shader::MeshDraw::mostMeshes) return _recording.fail(@"a mesh draw of so many threadgroups");
    const AdrenoRenderPipeline *pipeline = _pipeline;
    const bool launches = pipeline->_object.pipeline;
    MeshDraw draw = {.threadgroups = uint32_t(threadgroups), .payloadBytes = (pipeline->_payloadBytes + 15) & ~15u,
                     .corners = pipeline->_corners, .shared = pipeline->_sharesVertices};
    (launches ? draw.object : draw.mesh).dispatch = first;
    MeshStages &stages = meshStages();
    if (launches && !prepare(stages.object, pipeline->_object, object, nullptr, draw.object)) return;
    if (!prepare(stages.mesh, pipeline->_mesh, mesh, nullptr, draw.mesh)) return;
    static constexpr MTLPrimitiveType types[] = {MTLPrimitiveTypePoint, MTLPrimitiveTypeLine, MTLPrimitiveTypeTriangle};
    if (!prepare(topologies[types[pipeline->_corners - 1]], true)) return;

    draw.memory = upkeep.allocate(sizeof(shader::MeshDraw));
    draw.waits = std::exchange(_meshesWait, false);
    vkCmdPushConstants(_commands, _recording.device->_gpu->layout, VK_SHADER_STAGE_ALL, shader::recordAddressOffset(shader::Stage::Vertex),
                       sizeof draw.memory.address, &draw.memory.address);
    adreno::drawAt(_commands, draw.memory.address + offsetof(shader::MeshDraw, jump));
    _part->readsArguments |= first.indirect != 0;
    _part->meshes.push_back(draw);
}

void Draws::drawMeshThreadgroups(MTLSize grid, MTLSize object, MTLSize mesh) {
    const adreno::Dispatch dispatch = {.threadgroups = {uint32_t(grid.width), uint32_t(grid.height), uint32_t(grid.depth)}};
    drawMeshes(dispatch, uint64_t(grid.width) * grid.height * grid.depth, object, mesh);
}
void Draws::drawMeshThreads(MTLSize grid, MTLSize object, MTLSize mesh) {
    const bool launches = _pipeline && _pipeline->_object.pipeline;
    const MTLSize size = launches ? object : mesh;
    if (!size.width || !size.height || !size.depth) return drawMeshThreadgroups(grid, object, mesh);       // which says what is wrong
    // Only object threadgroups may be cut short by the end of the grid.
    const MTLSize whole = {grid.width / size.width, grid.height / size.height, grid.depth / size.depth};
    if (!launches || (whole.width * size.width == grid.width && whole.height * size.height == grid.height && whole.depth * size.depth == grid.depth))
        return drawMeshThreadgroups(whole, object, mesh);
    const auto some = [](NSUInteger threads, NSUInteger each) { return uint64_t(threads + each - 1) / each; };
    drawMeshes({.threadsPerGrid = {uint32_t(grid.width), uint32_t(grid.height), uint32_t(grid.depth)}},
               some(grid.width, size.width) * some(grid.height, size.height) * some(grid.depth, size.depth), object, mesh);
}
void Draws::drawMeshIndirect(uint64_t threadgroups, MTLSize object, MTLSize mesh) {
    static_assert(sizeof(MTLDispatchThreadgroupsIndirectArguments) == sizeof(shader::MeshThreadgroups::grid));
    drawMeshes({.indirect = threadgroups}, 0, object, mesh);
}
