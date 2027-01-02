// SPDX-License-Identifier: BSD-2-Clause-Patent
// Acceleration structures in the making: what a descriptor asks for, and the builds and copies of one encoder, of either Metal.
#pragma once
#import "AccelerationStructure.h"
#import "Recording.h"

#include <vector>

NS_ASSUME_NONNULL_BEGIN

@class AdrenoHeap;

// What the GPU reads or writes; the resource is null when all that is known is an address.
struct Place {
    AdrenoResource *_Nullable resource = nil;
    uint64_t address = 0;
    Place(AdrenoResource *resource, uint64_t address) : resource(resource), address(address) {}
    Place(MTL4BufferRange range) : address(range.bufferAddress) {}
    Place(id<MTLBuffer> _Nullable buffer, NSUInteger offset)
        : resource((AdrenoBuffer *)buffer), address(buffer ? ((AdrenoBuffer *)buffer)->_address + offset : 0) {}
};

// What a descriptor of either Metal asks for. It may lack the buffers where only sizes are wanted.
struct Plan {
    Plan(MTLAccelerationStructureDescriptor *descriptor, AdrenoDevice *device);

    NSString *_Nullable problem = nil;                 // why there is no such structure

    std::vector<VkAccelerationStructureGeometryKHR> geometries;
    std::vector<uint32_t> primitives;                  // of each
    VkBuildAccelerationStructureFlagsKHR flags = 0;
    std::vector<Place> inputs;                         // that the build reads

    GeometryRecords records;
    struct Data { Place from; uint32_t stride; };
    std::vector<Data> data;                            // of the primitives, for each geometry
    std::vector<uint64_t> columnMatrices;              // addresses for each geometry, zero where Vulkan can take the matrix as it is

    adreno::InstanceRows instances = {};               // when it is of instances: their descriptors
    NSArray<id<MTLAccelerationStructure>> *_Nullable structures = nil;     // that those have an index of
    bool refits = false;

    bool isOfInstances() const { return instances.bytesPerDescriptor; }
    // The scratch memory is first the driver's, for the instances or matrices as Vulkan wants them, and then Turnip's.
    uint64_t convertedBytes() const {
        return isOfInstances() ? primitives[0] * sizeof(VkAccelerationStructureInstanceKHR) : columnMatrices.size() * sizeof(VkTransformMatrixKHR);
    }
    adreno::Build build() const { return {geometries, primitives.data(), flags, records.bytes, refits}; }
    adreno::BuildSizes sizes() const;

private:
    void read(MTLAccelerationStructureGeometryDescriptor *descriptor);
    void read(MTL4AccelerationStructureGeometryDescriptor *descriptor);
    template <typename Descriptor> void readTriangles(Descriptor descriptor, Place vertices, Place indices, Place matrix);
    template <typename Descriptor> void readBoxes(Descriptor descriptor, Place boxes);
    template <typename Descriptor> void readCommon(Descriptor descriptor, Place data);
    template <typename Descriptor> void readPrimitives(Descriptor descriptor);
    template <typename Descriptor> void readInstances(Descriptor descriptor, NSUInteger most, Place descriptors);
    uint64_t input(Place place);

    AdrenoDevice *__unsafe_unretained _device;
};

// Who does the work. A copy asks the original how much there is of it.
constexpr Units buildUnits = bit(UnitCompute) | bit(UnitCommand);
constexpr MTLAccelerationStructureRefitOptions refitsEverything = MTLAccelerationStructureRefitOptionVertexData | MTLAccelerationStructureRefitOptionPerPrimitiveData;

class Builds {
public:
    // A serial encoder's commands wait for each other where they have to.
    Builds(Recording &recording, bool serial) : _recording(recording), _serial(serial) {}

    void build(AdrenoAccelerationStructure *structure, MTLAccelerationStructureDescriptor *descriptor, Place scratch);
    // Moves the nodes of primitives, whose tree stays as it is. Instances get a new one: Turnip has no other way for them.
    void refit(AdrenoAccelerationStructure *source, MTLAccelerationStructureDescriptor *descriptor, AdrenoAccelerationStructure *_Nullable destination,
               Place scratch, MTLAccelerationStructureRefitOptions options);
    void copy(AdrenoAccelerationStructure *source, AdrenoAccelerationStructure *destination);              // as small as it can be
    void use(AdrenoResource *_Nullable resource, bool written);          // that builds reach without being given it
    void use(AdrenoHeap *_Nullable heap);
    void writeCompactedSize(AdrenoAccelerationStructure *structure, Place size, bool in64Bits);

private:
    void build(AdrenoAccelerationStructure *structure, Plan &plan, Place scratch);
    void recordBuild(AdrenoAccelerationStructure *structure, Plan &plan, Place scratch);
    void begin();
    void next();
    void reach(AdrenoResource *_Nullable resource, Units reads, Units writes);
    template <typename Rows> void step(adreno::Step step, const Rows &rows, uint32_t width, uint32_t height) {
        _recording.step(step, _recording.upkeep.copy(&rows, sizeof rows).address, width, height);
    }
    void copyRows(adreno::CopiedRows rows, uint32_t words, uint32_t count);
    void writeData(AdrenoAccelerationStructure *structure, const Plan &plan);

    Recording &_recording;
    const bool _serial;
    Accesses _indirect;                                // what the client says its builds use
};

NS_ASSUME_NONNULL_END
