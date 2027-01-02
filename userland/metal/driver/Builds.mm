// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Builds.h"
#import "Heap.h"

#include <algorithm>

namespace {

constexpr Units computes = bit(UnitCompute);
constexpr uint64_t convertedAlignment = 64;
constexpr uint64_t mostPrimitives = 1 << 24;           // Vulkan's limit, which the scratch offsets in Mesa's builders rely on

constexpr uint64_t alignUp(uint64_t value, uint64_t alignment) { return (value + alignment - 1) & ~(alignment - 1); }

template <typename Class> Class *as(id object) { return [object isKindOfClass:[Class class]] ? (Class *)object : nil; }

}  // namespace

// ---- descriptors

uint64_t Plan::input(Place place) {
    inputs.push_back(place);
    return place.address;
}

template <typename Descriptor> void Plan::readTriangles(Descriptor descriptor, Place vertices, Place indices, Place matrix) {
    const MTLAttributeFormat metal = descriptor.vertexFormat;
    const VkFormat format = metal == MTLAttributeFormatFloatRGB9E5 ? VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 : format::vertex(MTLVertexFormat(metal), true);
    const uint32_t bytes = adreno::positionBytes(format);
    if (!bytes) problem = [NSString stringWithFormat:@"vertices of format %lu", metal];
    const bool indexed = indices.address, columns = matrix.address && descriptor.transformationMatrixLayout == MTLMatrixLayoutColumnMajor;
    columnMatrices.push_back(columns ? matrix.address : 0);
    primitives.push_back(uint32_t(descriptor.triangleCount));
    geometries.push_back({
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
        .geometry = {.triangles = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
            .vertexFormat = format,
            .vertexData = {input(vertices)},
            .vertexStride = descriptor.vertexStride ?: bytes,
            .maxVertex = UINT32_MAX - 1,
            .indexType = !indexed ? VK_INDEX_TYPE_NONE_KHR : descriptor.indexType == MTLIndexTypeUInt16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32,
            .indexData = {indexed ? input(indices) : 0},
            .transformData = {matrix.address ? input(matrix) : 0},
        }},
    });
}

template <typename Descriptor> void Plan::readBoxes(Descriptor descriptor, Place boxes) {
    static_assert(sizeof(MTLAxisAlignedBoundingBox) == sizeof(VkAabbPositionsKHR));
    columnMatrices.push_back(0);
    primitives.push_back(uint32_t(descriptor.boundingBoxCount));
    geometries.push_back({
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_AABBS_KHR,
        .geometry = {.aabbs = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR,
            .data = {input(boxes)},
            .stride = descriptor.boundingBoxStride,
        }},
    });
}

template <typename Descriptor> void Plan::readCommon(Descriptor descriptor, Place from) {
    if (records.records.size() == geometries.size()) {
        problem = [NSString stringWithFormat:@"a %@", descriptor.class];               // which was none of those above: it moves, or is of curves
        return;
    }
    VkAccelerationStructureGeometryKHR &geometry = geometries.back();
    geometry.flags = (descriptor.opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0) |
                     (descriptor.allowDuplicateIntersectionFunctionInvocation ? 0 : VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR);
    if (geometry.geometryType != geometries[0].geometryType) problem = @"triangles and boxes in one structure";
    const NSUInteger bytes = descriptor.primitiveDataElementSize, stride = descriptor.primitiveDataStride ?: bytes;
    if (bytes % 4 || stride % 4 || stride < bytes) problem = [NSString stringWithFormat:@"primitive data of %lu bytes, %lu apart", bytes, stride];
    records.records.push_back({.dataStride = uint32_t(bytes), .functionOffset = uint32_t(descriptor.intersectionFunctionTableOffset)});
    data.push_back({from, uint32_t(stride)});
}

void Plan::read(MTLAccelerationStructureGeometryDescriptor *descriptor) {
    if (auto *triangles = as<MTLAccelerationStructureTriangleGeometryDescriptor>(descriptor))
        readTriangles(triangles, {triangles.vertexBuffer, triangles.vertexBufferOffset}, {triangles.indexBuffer, triangles.indexBufferOffset},
                      {triangles.transformationMatrixBuffer, triangles.transformationMatrixBufferOffset});
    else if (auto *boxes = as<MTLAccelerationStructureBoundingBoxGeometryDescriptor>(descriptor))
        readBoxes(boxes, {boxes.boundingBoxBuffer, boxes.boundingBoxBufferOffset});
    readCommon(descriptor, {descriptor.primitiveDataBuffer, descriptor.primitiveDataBufferOffset});
}
void Plan::read(MTL4AccelerationStructureGeometryDescriptor *descriptor) {
    if (auto *triangles = as<MTL4AccelerationStructureTriangleGeometryDescriptor>(descriptor))
        readTriangles(triangles, triangles.vertexBuffer, triangles.indexBuffer, triangles.transformationMatrixBuffer);
    else if (auto *boxes = as<MTL4AccelerationStructureBoundingBoxGeometryDescriptor>(descriptor))
        readBoxes(boxes, boxes.boundingBoxBuffer);
    readCommon(descriptor, descriptor.primitiveDataBuffer);
}

template <typename Descriptor> void Plan::readPrimitives(Descriptor descriptor) {
    if (descriptor.motionKeyframeCount > 1) problem = @"primitives that move";
    for (id geometry in descriptor.geometryDescriptors) {
        if (problem) return;
        read((decltype(descriptor.geometryDescriptors.firstObject))geometry);
    }
    if (geometries.empty()) problem = @"no geometry";
    records.primitives = primitives;
    records.bytes = records.records.size() * sizeof(shader::GeometryRecord);
    for (size_t i = 0; i < records.records.size(); i++) {
        shader::GeometryRecord &record = records.records[i];
        if (!record.dataStride) continue;
        records.bytes = alignUp(records.bytes, 16);
        record.dataOffset = shader::geometryRecords + records.bytes;
        records.bytes += uint64_t(record.dataStride) * primitives[i];
    }
}

template <typename Descriptor> void Plan::readInstances(Descriptor descriptor, NSUInteger most, Place descriptors) {
    static_assert(offsetof(MTLAccelerationStructureUserIDInstanceDescriptor, userID) == 16 * 4 && offsetof(MTLIndirectAccelerationStructureInstanceDescriptor, userID) == 15 * 4);
    const MTLAccelerationStructureInstanceDescriptorType type = descriptor.instanceDescriptorType;
    NSUInteger bytes;
    switch (type) {
    case MTLAccelerationStructureInstanceDescriptorTypeDefault: bytes = sizeof(MTLAccelerationStructureInstanceDescriptor); break;
    case MTLAccelerationStructureInstanceDescriptorTypeUserID: bytes = sizeof(MTLAccelerationStructureUserIDInstanceDescriptor); instances.userWord = 16; break;
    case MTLAccelerationStructureInstanceDescriptorTypeIndirect: bytes = sizeof(MTLIndirectAccelerationStructureInstanceDescriptor); instances.userWord = 15; break;
    default: return void(problem = @"instances that move");
    }
    if (type != MTLAccelerationStructureInstanceDescriptorTypeIndirect)
        structures = as<MTLInstanceAccelerationStructureDescriptor>(descriptor).instancedAccelerationStructures ?: @[];
    instances.descriptors = input(descriptors);
    instances.bytesPerDescriptor = uint32_t(descriptor.instanceDescriptorStride ?: bytes);
    instances.most = uint32_t(most);
    instances.rowMajor = descriptor.instanceTransformationMatrixLayout == MTLMatrixLayoutRowMajor;
    primitives.push_back(uint32_t(most));
    geometries.push_back({
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
        .geometry = {.instances = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR}},
    });
}

Plan::Plan(MTLAccelerationStructureDescriptor *descriptor, AdrenoDevice *device) : _device(device) {
    const MTLAccelerationStructureUsage usage = descriptor.usage;
    if (usage & MTLAccelerationStructureUsagePreferFastBuild) flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    else if (usage & MTLAccelerationStructureUsagePreferFastIntersection) flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    if (usage & MTLAccelerationStructureUsageMinimizeMemory) flags |= VK_BUILD_ACCELERATION_STRUCTURE_LOW_MEMORY_BIT_KHR;
    if (usage & MTLAccelerationStructureUsageRefit) flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;

    if (auto *primitive = as<MTLPrimitiveAccelerationStructureDescriptor>(descriptor)) readPrimitives(primitive);
    else if (auto *primitive = as<MTL4PrimitiveAccelerationStructureDescriptor>(descriptor)) readPrimitives(primitive);
    else if (auto *list = as<MTLInstanceAccelerationStructureDescriptor>(descriptor))
        readInstances(list, list.instanceCount, {list.instanceDescriptorBuffer, list.instanceDescriptorBufferOffset});
    else if (auto *list = as<MTL4InstanceAccelerationStructureDescriptor>(descriptor))
        readInstances(list, list.instanceCount, list.instanceDescriptorBuffer);
    else if (auto *list = as<MTLIndirectInstanceAccelerationStructureDescriptor>(descriptor)) {
        readInstances(list, list.maxInstanceCount, {list.instanceDescriptorBuffer, list.instanceDescriptorBufferOffset});
        instances.count = input({list.instanceCountBuffer, list.instanceCountBufferOffset});
    } else if (auto *list = as<MTL4IndirectInstanceAccelerationStructureDescriptor>(descriptor)) {
        readInstances(list, list.maxInstanceCount, list.instanceDescriptorBuffer);
        instances.count = input(list.instanceCountBuffer);
    } else problem = descriptor ? [NSString stringWithFormat:@"a %@", descriptor.class] : @"no descriptor";

    uint64_t all = 0;
    for (uint32_t count : primitives) all += count;
    if (!problem && all > mostPrimitives) problem = [NSString stringWithFormat:@"%llu primitives, of which there may be %llu", all, mostPrimitives];
    if (!problem && !device->_gpu->limits.rayTracing) problem = @"a GPU whose ray tracing unit is off";
    if (problem) problem = [@"an acceleration structure of " stringByAppendingString:problem];
}

adreno::BuildSizes Plan::sizes() const {
    adreno::BuildSizes sizes = adreno::sizes(_device->_gpu, build());
    if (const uint64_t converted = convertedBytes()) {
        sizes.scratch += converted + convertedAlignment - 1;
        sizes.refitScratch += converted + convertedAlignment - 1;
    }
    return sizes;
}

// ---- builds

void Builds::reach(AdrenoResource *resource, Units reads, Units writes) {
    if (!resource) return;
    _recording.upkeep.retain(resource);
    _recording.hazards.access(resource->_memory, reads, writes);
}

// Another scope of the same command.
void Builds::next() {
    _recording.hazards.beginScope();
    _recording.hazards.wait(computes, computes);
}

void Builds::use(AdrenoResource *resource, bool written) {
    if (!resource) return;
    _recording.upkeep.retain(resource);
    _indirect[resource->_memory] = {computes, written ? computes : Units(0)};
    if (written) _recording.markIndirectWrites(computes);
}
void Builds::use(AdrenoHeap *heap) {
    if (!heap) return;
    _recording.upkeep.retain(heap, heap->_retainer);
    _indirect[heap->_memory] = {computes, computes};
    _recording.markIndirectWrites(computes);
}

void Builds::begin() {
    if (_serial) _recording.hazards.beginScope();
}

void Builds::copyRows(adreno::CopiedRows rows, uint32_t words, uint32_t count) {
    for (uint32_t rowsNow; count; count -= rowsNow) {
        rowsNow = std::min(count, adreno::mostStepThreads);
        step(adreno::Step::Copy, rows, words, rowsNow);
        rows.from += uint64_t(rowsNow) * rows.bytesPerRowFrom;
        rows.to += uint64_t(rowsNow) * rows.bytesPerRowTo;
    }
}

// The records and what they point to, which the build leaves alone.
void Builds::writeData(AdrenoAccelerationStructure *structure, const Plan &plan) {
    const auto &records = plan.records.records;
    if (plan.data.empty()) return;
    const size_t bytes = records.size() * sizeof records[0];
    copyRows({.from = _recording.upkeep.copy(records.data(), bytes).address, .to = structure->_address + shader::geometryRecords,
              .bytesPerRowFrom = sizeof records[0], .bytesPerRowTo = sizeof records[0]}, sizeof records[0] / 4, uint32_t(records.size()));
    for (size_t i = 0; i < plan.data.size(); i++) {
        if (!records[i].dataStride || !plan.primitives[i]) continue;
        copyRows({.from = plan.data[i].from.address, .to = structure->_address + records[i].dataOffset,
                  .bytesPerRowFrom = plan.data[i].stride, .bytesPerRowTo = records[i].dataStride}, records[i].dataStride / 4, plan.primitives[i]);
    }
}

void Builds::build(AdrenoAccelerationStructure *structure, Plan &plan, Place scratch) {
    if (plan.problem) return _recording.fail(plan.problem);
    if (plan.sizes().structure > structure->_size)
        return _recording.fail([NSString stringWithFormat:@"an acceleration structure of %llu bytes in %lu", plan.sizes().structure, structure->_size]);
    begin();
    recordBuild(structure, plan, scratch);
}

void Builds::recordBuild(AdrenoAccelerationStructure *structure, Plan &plan, Place scratch) {
    if (!scratch.address || std::ranges::any_of(plan.inputs, [](const Place &place) { return !place.address; }))
        return _recording.fail(@"an acceleration structure without a buffer that it is built from or in");
    if (plan.structures && !plan.structures.count && plan.primitives[0])
        return _recording.fail(@"instances of structures by their index in a list that is empty");
    const auto reachAll = [&] {
        for (const Place &place : plan.inputs) reach(place.resource, computes, 0);
        for (const Plan::Data &data : plan.data) reach(data.from.resource, computes, 0);
        for (id<MTLAccelerationStructure> one in plan.structures) reach((AdrenoAccelerationStructure *)one, computes, 0);
        _recording.hazards.access(_indirect);
        reach(scratch.resource, computes, computes);
        reach(structure, computes, computes);
        _recording.recordBarrier();
    };
    reachAll();
    writeData(structure, plan);

    const uint64_t bytes = plan.convertedBytes(), converted = bytes ? alignUp(scratch.address, convertedAlignment) : scratch.address;
    bool converts = plan.isOfInstances();
    if (converts) {
        std::vector<uint64_t> addresses;
        for (id<MTLAccelerationStructure> one in plan.structures) addresses.push_back(((AdrenoAccelerationStructure *)one)->_address);
        adreno::InstanceRows rows = plan.instances;
        rows.structures = plan.structures ? _recording.upkeep.copy(addresses.data(), addresses.size() * sizeof addresses[0]).address : 0;
        rows.structure = structure->_address;
        plan.geometries[0].geometry.instances.data.deviceAddress = rows.instances = converted;
        for (; rows.first < rows.most; rows.first += adreno::mostStepThreads)
            step(adreno::Step::Instances, rows, std::min(rows.most - rows.first, adreno::mostStepThreads), 1);
    }
    for (size_t i = 0; i < plan.columnMatrices.size(); i++) {
        if (!plan.columnMatrices[i]) continue;
        converts = true;
        const uint64_t rows = plan.geometries[i].geometry.triangles.transformData.deviceAddress = converted + i * sizeof(VkTransformMatrixKHR);
        copyRows({.from = plan.columnMatrices[i], .to = rows, .bytesPerRowFrom = 4, .bytesPerRowTo = 16, .bytesPerWordFrom = 12}, 4, 3);
    }
    if (converts) {
        next();
        reachAll();
    }
    _recording.invalidateComputePipeline();
    if (!adreno::build(_recording.device->_gpu, _recording.commands(), plan.build(), structure->_address, converted + bytes))
        _recording.failWithoutMemoryFor(@"a pipeline");
    structure->_records = std::move(plan.records);
}

void Builds::build(AdrenoAccelerationStructure *structure, MTLAccelerationStructureDescriptor *descriptor, Place scratch) {
    Plan plan(descriptor, _recording.device);
    build(structure, plan, scratch);
}

void Builds::refit(AdrenoAccelerationStructure *source, MTLAccelerationStructureDescriptor *descriptor, AdrenoAccelerationStructure *destination,
                   Place scratch, MTLAccelerationStructureRefitOptions options) {
    if (!destination) destination = source;
    Plan plan(descriptor, _recording.device);
    const bool newData = options & MTLAccelerationStructureRefitOptionPerPrimitiveData, newVertices = options & MTLAccelerationStructureRefitOptionVertexData;
    const GeometryRecords &built = source->_records;
    if (!plan.problem && (plan.records.primitives != built.primitives || (newData && plan.records.bytes != built.bytes)))
        plan.problem = @"a refit with other geometry than was built";
    if (plan.problem) return _recording.fail(plan.problem);
    if (plan.isOfInstances()) return build(destination, plan, scratch);
    if (destination == source) begin();
    else {
        copy(source, destination);
        next();
    }
    if (newVertices) {
        if (!newData) {                                // the descriptor need not have it
            plan.records = built;
            plan.data.clear();
        }
        plan.refits = true;
        return recordBuild(destination, plan, scratch);
    }
    if (!newData) return;
    for (const Plan::Data &data : plan.data) reach(data.from.resource, computes, 0);
    reach(destination, 0, computes);
    _recording.recordBarrier();
    writeData(destination, plan);
    destination->_records = std::move(plan.records);
}

void Builds::copy(AdrenoAccelerationStructure *source, AdrenoAccelerationStructure *destination) {
    begin();
    reach(source, buildUnits, 0);
    reach(destination, 0, computes);
    _recording.recordBarrier();
    _recording.invalidateComputePipeline();
    if (!adreno::copyStructure(_recording.device->_gpu, _recording.commands(), source->_address, destination->_address))
        _recording.failWithoutMemoryFor(@"a pipeline");
    destination->_records = source->_records;
}

void Builds::writeCompactedSize(AdrenoAccelerationStructure *structure, Place size, bool in64Bits) {
    begin();
    reach(structure, computes, 0);
    reach(size.resource, 0, computes);
    _recording.recordBarrier();
    copyRows({.from = structure->_address + adreno::compactedSizeOffset, .to = size.address}, in64Bits ? 2 : 1, 1);
}

// ---- the device's

@implementation AdrenoDevice (RayTracing)

static bool tell(const Plan &plan) {
    if (plan.problem) logRefusal(plan.problem);
    return !plan.problem;
}

- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor {
    const Plan plan(descriptor, self);
    if (!tell(plan)) return {};
    const adreno::BuildSizes sizes = plan.sizes();
    return {.accelerationStructureSize = sizes.structure, .buildScratchBufferSize = sizes.scratch, .refitScratchBufferSize = sizes.refitScratch};
}
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size {
    return {alignUp(size, adreno::structureAlignment), adreno::structureAlignment};
}
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor {
    return [self heapAccelerationStructureSizeAndAlignWithSize:[self accelerationStructureSizesWithDescriptor:descriptor].accelerationStructureSize];
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size {
    return [[AdrenoAccelerationStructure alloc] initWithDevice:self size:size];
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size resourceIndex:(NSUInteger)index {
    return [self newAccelerationStructureWithSize:size];
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size withDescriptor:(MTLAccelerationStructureDescriptor *)descriptor {
    return [self newAccelerationStructureWithSize:size];
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor {
    return [self newAccelerationStructureWithSize:[self accelerationStructureSizesWithDescriptor:descriptor].accelerationStructureSize];
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset {
    return [[AdrenoAccelerationStructure alloc] initWithBuffer:(AdrenoBuffer *)buffer offset:offset];
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset resourceIndex:(NSUInteger)index {
    return [self newAccelerationStructureWithBuffer:buffer offset:offset];
}

// Another device's form of a structure, or another version's, is not kept.
- (BOOL)isCompatibleWithAccelerationStructure:(MTLAccelerationStructureVersion)version { return NO; }

@end
