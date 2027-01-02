// SPDX-License-Identifier: BSD-2-Clause-Patent
// For builtin_shaders.cc: the steps that build an acceleration structure, compiled as Mesa would on the phone. Mesa makes pipelines of
// them, so there is a device here that has no more than what that takes.
#pragma once
#include <functional>
#include <span>
#include "bvh/tu_bvh_defines.h"
#include "tu_device.h"
#include "tu_shader.h"
#include "vk_acceleration_structure.h"

namespace builders {

const uint32_t leaf[] = {
#include "bvh/leaf.spv.h"
}, mortonSort[] = {
#include "bvh/morton_sort_32.spv.h"
}, lbvhMain[] = {
#include "bvh/lbvh_main.spv.h"
}, lbvhGenerate[] = {
#include "bvh/lbvh_generate_ir.spv.h"
}, ploc[] = {
#include "bvh/ploc_internal.spv.h"
}, encodeNodes[] = {
#include "bvh/encode.spv.h"
}, updateNodes[] = {
#include "bvh/update.spv.h"
}, writeHeader[] = {
#include "bvh/header.spv.h"
}, copyStructure[] = {
#include "bvh/copy.spv.h"
};

// Takes each step: the key that Mesa will ask for it by, and its shader.
using Emit = std::function<void(std::span<const uint8_t> key, struct tu_shader *)>;

struct PrintedDevice : tu_device {
    const Emit *emit;
    std::span<const uint8_t> key;
    bool failed = false;
};

inline VKAPI_ATTR VkResult VKAPI_CALL makeLayout(VkDevice device, const VkPipelineLayoutCreateInfo *info, const VkAllocationCallbacks *,
                                                 VkPipelineLayout *out) {
    auto *layout = new tu_pipeline_layout{};
    vk_object_base_init(vk_device_from_handle(device), &layout->base, VK_OBJECT_TYPE_PIPELINE_LAYOUT);
    layout->push_constant_size = info->pPushConstantRanges[0].size;
    *out = tu_pipeline_layout_to_handle(layout);
    return VK_SUCCESS;
}

// As tu_compute_pipeline_create does it.
inline VKAPI_ATTR VkResult VKAPI_CALL makePipeline(VkDevice handle, VkPipelineCache, uint32_t, const VkComputePipelineCreateInfo *info,
                                                   const VkAllocationCallbacks *, VkPipeline *out) {
    auto *device = static_cast<PrintedDevice *>(tu_device_from_handle(handle));
    tu_compiler *compiler = &device->shader_compiler;
    tu_shader_key key = {};
    tu_shader_key_subgroup_size(&key, false, info->stage.flags & VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT,
                                vk_find_struct_const(&info->stage, PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO), compiler);
    ir3_shader_key hardwareKey = {};
    tu_shader_info lowered = {};
    tu_shader *shader = nullptr;
    void *memory = ralloc_context(nullptr);
    nir_shader *nir = tu_spirv_to_nir(device, memory, 0, &info->stage, &key);
    if (nir) {
        tu_lower_nir(compiler, nir, &key, &hardwareKey, &lowered);
        tu_shader_create(compiler, &shader, nir, &key, &lowered, &hardwareKey, nullptr, 0, tu_pipeline_layout_from_handle(info->layout), false);
    }
    ralloc_free(memory);
    if (!shader) {
        device->failed = true;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    (*device->emit)(device->key, shader);
    auto *pipeline = new vk_object_base{};
    vk_object_base_init(&device->vk, pipeline, VK_OBJECT_TYPE_PIPELINE);
    *out = VkPipeline(uintptr_t(pipeline));
    return VK_SUCCESS;
}

// A step of vk_acceleration_structure.c, as tu_CmdBuildAccelerationStructuresKHR has it compiled.
inline void compile(PrintedDevice &device, vk_meta_object_key_type type, std::span<const uint32_t> code, size_t constants, bool unaligned,
                    uint32_t flags = 0) {
    const vk_acceleration_structure_build_args args = {.subgroup_size = device.vk.physical->properties.subgroupSize,
                                                       .bvh_bounds_offset = offsetof(tu_accel_struct_header, aabb)};
    const struct { vk_meta_object_key_type type; uint32_t flags; } key = {type, flags};
    device.key = {reinterpret_cast<const uint8_t *>(&key), sizeof key};
    VkPipeline pipeline;
    if (vk_get_bvh_build_pipeline_spv(&device.vk, &device.meta, type, code.data(), code.size_bytes(), constants, &args, key.flags, &pipeline,
                                      unaligned) != VK_SUCCESS)
        device.failed = true;
}

// A step of tu_acceleration_structure.cc, which has them by name.
inline void compile(PrintedDevice &device, const char *name, std::span<const uint32_t> code, size_t constants) {
    device.key = {reinterpret_cast<const uint8_t *>(name), strlen(name)};
    const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, uint32_t(constants)};
    const VkPipelineLayoutCreateInfo layoutInfo = {.pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    const VkShaderModuleCreateInfo module = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code.size_bytes(), .pCode = code.data()};
    VkComputePipelineCreateInfo info = {
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = &module, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .pName = "main"},
    };
    VkPipeline pipeline;
    makeLayout(tu_device_to_handle(&device), &layoutInfo, nullptr, &info.layout);
    makePipeline(tu_device_to_handle(&device), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
}

inline bool compile(const tu_compiler &compiler, uint32_t threads, const Emit &emit) {
    auto &device = *new PrintedDevice{};
    auto *physical = new vk_physical_device{};
    auto *instance = physical->instance = new vk_instance{};
    instance->app_info.api_version = VK_API_VERSION_1_4;
    list_inithead(&instance->debug_utils.callbacks);
    list_inithead(&instance->debug_report.callbacks);
    vk_object_base_init(nullptr, &physical->base, VK_OBJECT_TYPE_PHYSICAL_DEVICE);
    vk_object_base_init(&device.vk, &device.vk.base, VK_OBJECT_TYPE_DEVICE);
    instance->base.client_visible = device.vk.base.client_visible = true;
    device.vk.physical = physical;
    device.vk.alloc = *vk_default_allocator();
    device.vk.dispatch_table.CreatePipelineLayout = makeLayout;
    device.vk.dispatch_table.CreateComputePipelines = makePipeline;
    device.shader_compiler = compiler;
    device.compiler = compiler.ir3;
    device.emit = &emit;
    memset(&physical->supported_features, true, sizeof physical->supported_features);      // what spirv_to_nir may take
    physical->properties.subgroupSupportedOperations = ~0u;
    physical->properties.shaderSignedZeroInfNanPreserveFloat32 = true;
    physical->properties.minSubgroupSize = threads;
    physical->properties.subgroupSize = physical->properties.maxSubgroupSize = threads * (compiler.double_threadsize ? 2 : 1);
    if (vk_meta_device_init(&device.vk, &device.meta) != VK_SUCCESS)
        return false;

    for (uint32_t flags : {0, VK_BUILD_FLAG_ALWAYS_ACTIVE})                            // what can be updated keeps all primitives
        compile(device, VK_META_OBJECT_KEY_LEAF, leaf, sizeof(leaf_args), true, flags);
    compile(device, VK_META_OBJECT_KEY_MORTON, mortonSort, sizeof(morton_sort_args), false);
    compile(device, VK_META_OBJECT_KEY_LBVH_MAIN, lbvhMain, sizeof(lbvh_main_args), true);
    compile(device, VK_META_OBJECT_KEY_LBVH_GENERATE_IR, lbvhGenerate, sizeof(lbvh_generate_ir_args), true);
    compile(device, VK_META_OBJECT_KEY_PLOC, ploc, sizeof(ploc_args), false);
    compile(device, "encode", encodeNodes, sizeof(encode_args));
    compile(device, "update", updateNodes, sizeof(update_args));
    compile(device, "header", writeHeader, sizeof(header_args));
    compile(device, "copy", copyStructure, sizeof(copy_args));
    return !device.failed;
}

}  // namespace builders
