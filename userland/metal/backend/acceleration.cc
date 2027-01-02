// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mesa records what builds an acceleration structure and asks vk_meta.h for the pipelines of its steps by their keys. builtin_shaders.cc
// compiled them, and what is here answers.
#include "device.h"
#include "bvh/tu_bvh_defines.h"
#include "tu_acceleration_structure.h"
#include "tu_cmd_buffer.h"
#include "vk_meta.h"
#include TU_BUILTIN_SHADERS

namespace adreno {

static VkPipelineLayout layout;                        // of the only device there is, since Mesa asks without ours
static VkPipeline builders[std::size(adreno_builders)];

static bool makeBuilders(Device *d) {
    std::lock_guard lock(state(d).stepsMutex);
    layout = d->layout;
    for (size_t i = 0; i < std::size(builders); i++)
        if (!builders[i] && !(builders[i] = makeBuiltin(d, {adreno_builders[i].data, adreno_builders[i].size})))
            return false;
    return true;
}

static vk_acceleration_structure structureAt(uint64_t address, vk_buffer *buffer = nullptr) {
    return {.base = {.type = VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR}, .buffer = buffer, .addr = address};
}

// What Vulkan calls a build, to be used as long as this exists.
struct BuildInfo {
    tu_acceleration_structure_user_data userData;
    VkAccelerationStructureBuildGeometryInfoKHR info;

    explicit BuildInfo(const Build &build)
        : userData{.sType = TU_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_USER_DATA, .size = build.userBytes},
          info{.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, .pNext = &userData,
               .type = build.geometries[0].geometryType == VK_GEOMETRY_TYPE_INSTANCES_KHR ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR
                                                                                         : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
               .flags = build.flags, .geometryCount = uint32_t(build.geometries.size()), .pGeometries = build.geometries.data()} {}
    BuildInfo(const BuildInfo &) = delete;
};

uint32_t positionBytes(VkFormat format) { return vk_acceleration_struct_vtx_format_supported(format) ? vk_format_get_blocksize(format) : 0; }

constexpr uint64_t scratchAlignment = 128;             // minAccelerationStructureScratchOffsetAlignment, which Metal does not know

BuildSizes sizes(Device *d, const Build &build) {
    const BuildInfo info(build);
    VkAccelerationStructureBuildSizesInfoKHR sizes = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(d->handle, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info.info, build.primitives, &sizes);
    return {sizes.accelerationStructureSize, sizes.buildScratchSize + scratchAlignment - 1, sizes.updateScratchSize + scratchAlignment - 1};
}

bool build(Device *d, VkCommandBuffer commands, const Build &build, uint64_t structure, uint64_t scratch) {
    if (!makeBuilders(d))
        return false;
    BuildInfo info(build);
    vk_acceleration_structure built = structureAt(structure);
    info.info.dstAccelerationStructure = info.info.srcAccelerationStructure = vk_acceleration_structure_to_handle(&built);
    if (build.refits) info.info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
    info.info.scratchData.deviceAddress = align64(scratch, scratchAlignment);
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges(build.geometries.size());
    for (size_t i = 0; i < ranges.size(); i++)
        ranges[i].primitiveCount = build.primitives[i];
    const VkAccelerationStructureBuildRangeInfoKHR *const all = ranges.data();
    vkCmdBuildAccelerationStructuresKHR(commands, 1, &info.info, &all);
    tu_flush_buffer_write_cp(commands);                // the header comes from the CP
    return true;
}

bool copyStructure(Device *d, VkCommandBuffer commands, uint64_t from, uint64_t to) {
    if (!makeBuilders(d))
        return false;
    BufferAt source(from, sizeof(tu_accel_struct_header));
    vk_acceleration_structure original = structureAt(from, &source.vk), copy = structureAt(to);
    const VkCopyAccelerationStructureInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR,
        .src = vk_acceleration_structure_to_handle(&original), .dst = vk_acceleration_structure_to_handle(&copy),
        .mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR,
    };
    vkCmdCopyAccelerationStructureKHR(commands, &info);
    return true;
}

static_assert(userBytesOffset == sizeof(tu_accel_struct_header) && compactedSizeOffset == offsetof(tu_accel_struct_header, compacted_size));

}  // namespace adreno

// ---- the part of vk_meta.h that Mesa's builders use

uint64_t vk_meta_lookup_object(vk_meta_device *, VkObjectType, const void *key, size_t size) {
    for (size_t i = 0; i < std::size(adreno_builders); i++)
        if (adreno_builders[i].keySize == size && !memcmp(adreno_builders[i].key, key, size))
            return uint64_t(adreno::builders[i]);
    return 0;
}

VkResult vk_meta_get_pipeline_layout(vk_device *, vk_meta_device *, const VkDescriptorSetLayoutCreateInfo *, const VkPushConstantRange *,
                                     const void *, size_t, VkPipelineLayout *layout) {
    *layout = adreno::layout;
    return VK_SUCCESS;
}

// For a step that is not in adreno_builders. The command buffer then fails.
VkResult vk_meta_create_compute_pipeline(vk_device *, vk_meta_device *, const VkComputePipelineCreateInfo *, const void *, size_t, VkPipeline *) {
    return VK_PIPELINE_COMPILE_REQUIRED;
}
