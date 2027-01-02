// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "device.h"
#include "tu_shader.h"
#include TU_BUILTIN_SHADERS                            // which builtin_shaders.cc wrote

namespace adreno {

VkPipeline makeBuiltin(Device *d, std::span<const uint8_t> code) {
    ShaderCode *shader = loadShader(d, code);
    if (!shader)
        return VK_NULL_HANDLE;
    const ShaderLink stage = link(shader);
    const VkComputePipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .flags = VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = &stage, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .pName = "main"},
        .layout = d->layout,
    };
    VkPipeline pipeline = VK_NULL_HANDLE;
    vkCreateComputePipelines(d->handle, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    freeShader(d, shader);                             // the pipeline has its own reference
    return pipeline;
}

static VkPipeline pipeline(Device *d, Step step) {
    State &s = state(d);
    std::lock_guard lock(s.stepsMutex);
    const auto &code = adreno_steps[size_t(step)];
    VkPipeline &made = s.steps[size_t(step)];
    if (!made)
        made = makeBuiltin(d, {code.data, code.size});
    return made;
}

bool step(Device *d, VkCommandBuffer commands, Step step, uint64_t record, Dispatch grid) {
    const VkPipeline function = pipeline(d, step);
    if (!function)
        return false;
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, function);
    vkCmdPushConstants(commands, d->layout, VK_SHADER_STAGE_ALL, shader::recordAddressOffset(shader::Stage::Compute), sizeof record, &record);
    grid.threadsPerThreadgroup[0] = grid.threadsPerThreadgroup[1] = stepThreads;
    grid.threadsPerThreadgroup[2] = 1;
    dispatch(commands, grid);
    return true;
}

}  // namespace adreno
