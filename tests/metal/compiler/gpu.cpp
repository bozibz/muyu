// SPDX-License-Identifier: BSD-2-Clause-Patent
// Runs the compiler's NIR on Mesa's software Vulkan driver, for the tests: a C interface that Python loads. The driver executes in
// this process, so any host memory is a buffer and its pointer is its GPU address.
#include "../../../userland/metal/compiler/simdgroups.h"
#include "../../../userland/metal/shader_abi.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_serialize.h"
#include "util/blob.h"
#include "vk_internal_exts.h"
#include "vk_util.h"

#define EXPORT extern "C" __attribute__((visibility("default")))
extern "C" PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance, const char *);

namespace {

#define FUNCTIONS(X)                                                                                                                              \
    X(GetDeviceQueue) X(CreateDescriptorSetLayout) X(CreatePipelineLayout) X(CreateDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
    X(CreateCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(QueueSubmit) X(QueueWaitIdle) X(CreateImage)          \
    X(GetImageMemoryRequirements) X(AllocateMemory) X(BindImageMemory) X(CreateImageView) X(CreateSampler) X(CreateBuffer) X(CreateBufferView)       \
    X(GetBufferMemoryRequirements) X(BindBufferMemory) X(MapMemory) X(CreateComputePipelines) X(CreateGraphicsPipelines) X(DestroyPipeline)          \
    X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdDispatch) X(CmdDraw) X(CmdDrawIndexed) X(CmdBindIndexBuffer) X(CmdBeginRendering) X(CmdEndRendering)                \
    X(CmdBindVertexBuffers) X(CmdSetViewport) X(CmdSetScissor) X(CopyMemoryToImageEXT) X(CopyImageToMemoryEXT) X(TransitionImageLayoutEXT) X(CmdPipelineBarrier2)
#define DECLARE(name) PFN_vk##name name;
struct {
    FUNCTIONS(DECLARE)
} vk;

constexpr uint32_t slots = 256, attachments = 8;
VkPhysicalDevice physical;
VkDevice device;
VkQueue queue;
VkPipelineLayout layout;
VkDescriptorSet sets[2];
VkCommandBuffer commands;
uint32_t wave;                                         // threads of a subgroup

void check(VkResult result, const char *what) {
    if (result == VK_SUCCESS) return;
    fprintf(stderr, "%s failed: %d\n", what, result);
    abort();
}
#define CHECK(call) check(vk.call, #call)

// ---- the heap: one array per kind of descriptor that shader_abi.h's single heap holds

enum Kind { Sampled, Storage, Sampler, UniformTexels, StorageTexels, Attachments, Kinds };
constexpr VkDescriptorType kinds[Kinds] = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLER,
                                           VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
                                           VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};

struct Heap {
    std::map<std::pair<unsigned, const glsl_type *>, nir_variable *> variables;
};

nir_deref_instr *descriptor(nir_builder *b, Heap &heap, Kind kind, const glsl_type *type, nir_def *slot) {
    auto &variable = heap.variables[{kind, type}];
    if (!variable) {
        const bool image = kind == Storage || kind == StorageTexels || kind == Attachments;
        variable = nir_variable_create(b->shader, image ? nir_var_image : nir_var_uniform, glsl_array_type(type, slots, 0), "heap");
        variable->data.binding = kind;
        if (image) variable->data.image.format = PIPE_FORMAT_NONE;
    }
    return nir_build_deref_array(b, nir_build_deref_var(b, variable), slot);
}

bool useSets(nir_builder *b, nir_instr *instruction, void *data) {
    auto &heap = *static_cast<Heap *>(data);
    b->cursor = nir_before_instr(instruction);
    if (instruction->type == nir_instr_type_tex) {
        auto *tex = nir_instr_as_tex(instruction);
        bool progress = false;
        for (unsigned i = 0; i < tex->num_srcs; ++i) {
            auto &source = tex->src[i];
            const bool buffer = tex->sampler_dim == GLSL_SAMPLER_DIM_BUF;
            if (source.src_type == nir_tex_src_texture_heap_offset) {
                auto *type = glsl_texture_type(tex->sampler_dim, tex->is_array, nir_get_glsl_base_type_for_nir_type(tex->dest_type));
                nir_src_rewrite(&source.src, &descriptor(b, heap, buffer ? UniformTexels : Sampled, type, source.src.ssa)->def);
                source.src_type = nir_tex_src_texture_deref;
            } else if (source.src_type == nir_tex_src_sampler_heap_offset) {
                nir_src_rewrite(&source.src, &descriptor(b, heap, Sampler, glsl_bare_sampler_type(), source.src.ssa)->def);
                source.src_type = nir_tex_src_sampler_deref;
            } else continue;
            progress = true;
        }
        return progress;
    }
    if (instruction->type != nir_instr_type_intrinsic) return false;
    auto *op = nir_instr_as_intrinsic(instruction);
    if (op->intrinsic == nir_intrinsic_load_constant) {
        nir_def *address = nir_iadd(b, nir_imm_int64(b, uint64_t(b->shader->constant_data)), nir_u2u64(b, nir_iadd_imm(b, op->src[0].ssa, nir_intrinsic_base(op))));
        nir_def_replace(&op->def, nir_load_global(b, op->def.num_components, op->def.bit_size, address, .align_mul = op->def.bit_size / 8));
        return true;
    }
    static const std::map<nir_intrinsic_op, nir_intrinsic_op> images = {{nir_intrinsic_image_heap_load, nir_intrinsic_image_deref_load},
                                                                       {nir_intrinsic_image_load, nir_intrinsic_image_deref_load},
                                                                       {nir_intrinsic_image_store, nir_intrinsic_image_deref_store},
                                                                       {nir_intrinsic_image_heap_store, nir_intrinsic_image_deref_store},
                                                                       {nir_intrinsic_image_heap_atomic, nir_intrinsic_image_deref_atomic},
                                                                       {nir_intrinsic_image_heap_atomic_swap, nir_intrinsic_image_deref_atomic_swap}};
    auto it = images.find(op->intrinsic);
    if (it == images.end()) return false;
    const auto dim = nir_intrinsic_image_dim(op);
    auto base = nir_intrinsic_infos[op->intrinsic].has_dest && op->def.bit_size == 64 ? GLSL_TYPE_UINT64 : GLSL_TYPE_UINT;
    if (nir_intrinsic_has_dest_type(op)) base = nir_get_glsl_base_type_for_nir_type(nir_alu_type(nir_alu_type_get_base_type(nir_intrinsic_dest_type(op)) | 32));
    if (nir_intrinsic_has_src_type(op)) base = nir_get_glsl_base_type_for_nir_type(nir_alu_type(nir_alu_type_get_base_type(nir_intrinsic_src_type(op)) | 32));
    auto *type = glsl_image_type(dim, nir_intrinsic_image_array(op), base);
    const bool attachment = op->intrinsic == nir_intrinsic_image_load || op->intrinsic == nir_intrinsic_image_store;
    op->intrinsic = it->second;
    if (op->intrinsic == nir_intrinsic_image_deref_store && nir_src_bit_size(op->src[3]) == 16) {         // the software driver takes 32 bits
        nir_def *x = op->src[3].ssa;
        nir_src_rewrite(&op->src[3], base == GLSL_TYPE_FLOAT ? nir_f2f32(b, x) : base == GLSL_TYPE_INT ? nir_i2i32(b, x) : nir_u2u32(b, x));
        nir_intrinsic_set_src_type(op, nir_alu_type(nir_alu_type_get_base_type(nir_intrinsic_src_type(op)) | 32));
    }
    if (attachment) {                                  // of the pass that a tile function runs in
        nir_src_rewrite(&op->src[0], &descriptor(b, heap, Attachments, type, op->src[0].ssa)->def);
        return true;
    }
    // The compiler names a texture's writable view, which here has the texture's own index in another array.
    nir_def *slot = nir_iadd_imm(b, op->src[0].ssa, -int64_t(shader::writableSlot(0)));
    nir_src_rewrite(&op->src[0], &descriptor(b, heap, dim == GLSL_SAMPLER_DIM_BUF ? StorageTexels : Storage, type, slot)->def);
    return true;
}

// Operations that the compiler's options introduce for ir3 and the software driver does not have.
bool useCommonOperations(nir_builder *b, nir_alu_instr *alu, void *) {
    b->cursor = nir_before_instr(&alu->instr);
    b->fp_math_ctrl = alu->fp_math_ctrl;
    auto x = [&](unsigned i) { return nir_ssa_for_alu_src(b, alu, i); };
    nir_def *result;
    switch (alu->op) {
    case nir_op_ffma: result = nir_ffma_weak(b, x(0), x(1), x(2)); break;
    case nir_op_fmulz: result = nir_fmul(b, x(0), x(1)); break;
    case nir_op_ubfe: result = nir_ubitfield_extract(b, x(0), x(1), x(2)); break;
    case nir_op_ibfe: result = nir_ibitfield_extract(b, x(0), x(1), x(2)); break;
    case nir_op_ufind_msb_rev: {
        nir_def *found = nir_ufind_msb(b, x(0));
        result = nir_bcsel(b, nir_ieq_imm(b, x(0), 0), found, nir_isub_imm(b, 31, found));
        break;
    }
    default: return false;
    }
    nir_def_replace(&alu->def, result);
    return true;
}

// The software driver has no 16-bit colour outputs.
bool widenOutput(nir_builder *b, nir_intrinsic_instr *store, void *) {
    if (store->intrinsic != nir_intrinsic_store_deref || nir_src_bit_size(store->src[1]) != 16) return false;
    auto *d = nir_src_as_deref(store->src[0]);
    if (!nir_deref_mode_is(d, nir_var_shader_out)) return false;
    auto *wide = glsl_vector_type(GLSL_TYPE_FLOAT, glsl_get_vector_elements(d->type));
    nir_deref_instr_get_variable(d)->type = d->type = wide;
    b->cursor = nir_before_instr(&store->instr);
    nir_src_rewrite(&store->src[1], nir_f2f32(b, store->src[1].ssa));
    return true;
}

// The driver's waves are shorter than Metal's simdgroups of 32 and the GPU's waves of 64. For those, what threads exchange goes through
// threadgroup memory from base on, between barriers. That does where every thread runs: in matrices, which exchange within quads and at
// constant distances, in reductions and in ballots.
struct Exchange {
    unsigned base, threads;
};
bool exchangeInMemory(nir_builder *b, nir_intrinsic_instr *op, void *data) {
    const auto [base, threads] = *static_cast<Exchange *>(data);
    b->cursor = nir_before_instr(&op->instr);
    nir_def *thread = nir_load_local_invocation_index(b), *lane = nir_iand_imm(b, thread, threads - 1), *first = nir_isub(b, thread, lane), *other;
    auto place = [&, base = base](nir_def *n) { return nir_iadd_imm(b, nir_ishl_imm(b, n, 4), base); };
    auto wait = [&] { nir_barrier(b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP, .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared); };
    switch (op->intrinsic) {
    case nir_intrinsic_load_subgroup_invocation: return nir_def_replace(&op->def, lane), true;
    case nir_intrinsic_load_subgroup_size: return nir_def_replace(&op->def, nir_imm_int(b, threads)), true;
    case nir_intrinsic_ballot: {
        nir_store_shared(b, nir_b2i32(b, op->src[0].ssa), place(thread), .align_mul = 16);
        wait();
        nir_def *words[4] = {nir_imm_int(b, 0), nir_imm_int(b, 0), nir_imm_int(b, 0), nir_imm_int(b, 0)};
        for (unsigned n = 0; n < threads; ++n)
            words[n / 32] = nir_ior(b, words[n / 32], nir_ishl_imm(b, nir_load_shared(b, 1, 32, place(nir_iadd_imm(b, first, n)), .align_mul = 16), n % 32));
        wait();
        return nir_def_replace(&op->def, nir_vec(b, words, 4)), true;
    }
    case nir_intrinsic_quad_swap_horizontal: other = nir_ixor(b, thread, nir_imm_int(b, 1)); break;
    case nir_intrinsic_shuffle_xor: other = nir_ixor(b, thread, op->src[1].ssa); break;
    case nir_intrinsic_shuffle_down: other = nir_iadd(b, first, nir_iand_imm(b, nir_iadd(b, lane, op->src[1].ssa), threads - 1)); break;
    case nir_intrinsic_shuffle_up: other = nir_iadd(b, first, nir_iand_imm(b, nir_isub(b, lane, op->src[1].ssa), threads - 1)); break;
    default: return false;
    }
    nir_store_shared(b, op->src[0].ssa, place(thread), .align_mul = 16);
    wait();
    nir_def *received = nir_load_shared(b, op->def.num_components, op->def.bit_size, place(other), .align_mul = 16);
    wait();
    nir_def_replace(&op->def, received);
    return true;
}

}  // namespace
bool intersectInSoftware(nir_builder *, nir_intrinsic_instr *, void *);        // rays.cpp
namespace {

nir_shader *loadOne(const void *bytes, size_t size, unsigned simdgroup) {
    static const nir_shader_compiler_options options{};
    blob_reader reader;
    blob_reader_init(&reader, bytes, size);
    nir_shader *nir = nir_deserialize(nullptr, &options, &reader);
    // Turnip's arithmetic on addresses.
    nir_convert_address_format(nir, nir_var_mem_global, nir_address_format_64bit_global, nir_address_format_64bit_global_32bit_offset);
    nir_lower_explicit_io(nir, nir_var_mem_global, nir_address_format_64bit_global_32bit_offset);
    Heap heap;
    nir_shader_instructions_pass(nir, useSets, nir_metadata_control_flow, &heap);
    nir_shader_intrinsics_pass(nir, intersectInSoftware, nir_metadata_control_flow, nullptr);
    nir_shader_alu_pass(nir, useCommonOperations, nir_metadata_control_flow, nullptr);
    nir_shader_intrinsics_pass(nir, widenOutput, nir_metadata_control_flow, nullptr);
    nir_foreach_variable_with_modes(v, nir, nir_var_image)
        if (glsl_type_is_image(v->type)) v->data.descriptor_set = 1, v->data.binding = v->data.index;      // an attachment
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    nir_validate_shader(nir, "after the heap became descriptor sets");
    if (simdgroup <= wave) compiler::splitWaves(nir, wave, simdgroup);         // as the GPU's are
    return nir;
}

// The stages translate() wrote, each behind its size.
std::vector<nir_shader *> load(const void *bytes, size_t size, unsigned simdgroup = 4) {
    std::vector<nir_shader *> stages;
    auto *at = static_cast<const uint8_t *>(bytes), *end = at + size;
    for (uint64_t length; at < end; at += length) {
        memcpy(&length, at, sizeof length);
        at += sizeof length;
        stages.push_back(loadOne(at, length, simdgroup));
    }
    return stages;
}

// ---- images

struct Texture {
    VkImage image;
    VkImageView view, attachment;
    VkFormat format;
    VkExtent3D extent;
    uint32_t layers, levels, samples, texelBytes;
};
std::vector<Texture> textures(slots);

VkBuffer bufferOf(const void *data, uint64_t bytes, VkBufferUsageFlags usage, void **mapped) {
    VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = usage};
    VkBuffer buffer;
    CHECK(CreateBuffer(device, &bci, nullptr, &buffer));
    VkMemoryRequirements need;
    vk.GetBufferMemoryRequirements(device, buffer, &need);
    VkMemoryAllocateInfo mai{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size};
    VkDeviceMemory memory;
    CHECK(AllocateMemory(device, &mai, nullptr, &memory));
    CHECK(BindBufferMemory(device, buffer, memory, 0));
    CHECK(MapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, mapped));
    memcpy(*mapped, data, bytes);
    return buffer;
}

VkImageSubresourceRange everything() { return {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}; }

void describe(uint32_t set, uint32_t binding, uint32_t element, VkDescriptorType type, const VkDescriptorImageInfo *image, const VkBufferView *texels = nullptr) {
    VkWriteDescriptorSet w{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[set], .dstBinding = binding, .dstArrayElement = element, .descriptorCount = 1,
                           .descriptorType = type, .pImageInfo = image, .pTexelBufferView = texels};
    vk.UpdateDescriptorSets(device, 1, &w, 0, nullptr);
}

VkPipelineShaderStageCreateInfo stageInfo(nir_shader *nir, VkShaderStageFlagBits stage, VkPipelineShaderStageNirCreateInfoMESA *chain) {
    nir->options = nullptr;                            // the driver sets its own
    *chain = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA, .nir = nir};
    return {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = chain, .stage = stage, .pName = "main"};
}

void begin(VkPipelineBindPoint point, VkPipeline pipeline, const uint64_t constants[8]) {
    VkCommandBufferBeginInfo info{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(BeginCommandBuffer(commands, &info));
    vk.CmdBindPipeline(commands, point, pipeline);
    vk.CmdBindDescriptorSets(commands, point, layout, 0, 2, sets, 0, nullptr);
    vk.CmdPushConstants(commands, layout, VK_SHADER_STAGE_ALL, 0, shader::mostPushConstantBytes, constants);
}

void finish() {
    CHECK(EndCommandBuffer(commands));
    VkSubmitInfo submit{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands};
    CHECK(QueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
    CHECK(QueueWaitIdle(queue));
}

}  // namespace

EXPORT void gpu_open() {
    VkInstance instance;
    VkApplicationInfo app{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_4};
    VkInstanceCreateInfo ici{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    check(reinterpret_cast<PFN_vkCreateInstance>(vk_icdGetInstanceProcAddr(nullptr, "vkCreateInstance"))(&ici, nullptr, &instance), "vkCreateInstance");
#define INSTANCE(name) auto name = reinterpret_cast<PFN_vk##name>(vk_icdGetInstanceProcAddr(instance, "vk" #name))
    INSTANCE(EnumeratePhysicalDevices);
    INSTANCE(GetPhysicalDeviceFeatures2);
    INSTANCE(GetPhysicalDeviceProperties2);
    INSTANCE(CreateDevice);
    INSTANCE(GetDeviceProcAddr);
    uint32_t one = 1;
    EnumeratePhysicalDevices(instance, &one, &physical);
    VkPhysicalDeviceVulkan11Properties limits{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &limits};
    GetPhysicalDeviceProperties2(physical, &properties);
    wave = limits.subgroupSize;
    VkPhysicalDeviceShaderAtomicFloat2FeaturesEXT atomics2{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_2_FEATURES_EXT};
    VkPhysicalDeviceShaderAtomicFloatFeaturesEXT atomics{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT, .pNext = &atomics2};
    VkPhysicalDeviceVulkan14Features f14{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES, .pNext = &atomics};
    VkPhysicalDeviceVulkan13Features f13{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &f14};
    VkPhysicalDeviceVulkan12Features f12{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13};
    VkPhysicalDeviceVulkan11Features f11{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12};
    VkPhysicalDeviceFeatures2 features{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11};
    GetPhysicalDeviceFeatures2(physical, &features);
    features.features.robustBufferAccess = false;
    f13.robustImageAccess = f14.pipelineRobustness = false;
    float priority = 1;
    VkDeviceQueueCreateInfo qci{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
    const char *extensions[] = {VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME, VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME, VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME};
    VkDeviceCreateInfo dci{.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &features, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci, .enabledExtensionCount = 3, .ppEnabledExtensionNames = extensions};
    check(CreateDevice(physical, &dci, nullptr, &device), "vkCreateDevice");
#define RESOLVE(name) vk.name = reinterpret_cast<PFN_vk##name>(GetDeviceProcAddr(device, "vk" #name));
    FUNCTIONS(RESOLVE)
    vk.GetDeviceQueue(device, 0, 0, &queue);

    VkDescriptorSetLayout setLayouts[2];
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    std::vector<VkDescriptorPoolSize> sizes;
    for (uint32_t i = 0; i < Kinds; ++i) {
        bindings.push_back({i, kinds[i], slots, VK_SHADER_STAGE_ALL, nullptr});
        sizes.push_back({kinds[i], slots});
    }
    sizes.push_back({VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, attachments});
    std::vector<VkDescriptorBindingFlags> flags(Kinds, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT);
    VkDescriptorSetLayoutBindingFlagsCreateInfo flagInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, .bindingCount = Kinds, .pBindingFlags = flags.data()};
    VkDescriptorSetLayoutCreateInfo li{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pNext = &flagInfo, .bindingCount = Kinds, .pBindings = bindings.data()};
    CHECK(CreateDescriptorSetLayout(device, &li, nullptr, &setLayouts[0]));
    bindings.clear();
    for (uint32_t i = 0; i < attachments; ++i) bindings.push_back({i, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
    li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = attachments, .pBindings = bindings.data()};
    CHECK(CreateDescriptorSetLayout(device, &li, nullptr, &setLayouts[1]));
    VkPushConstantRange range{VK_SHADER_STAGE_ALL, 0, shader::mostPushConstantBytes};
    VkPipelineLayoutCreateInfo pli{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 2, .pSetLayouts = setLayouts, .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    CHECK(CreatePipelineLayout(device, &pli, nullptr, &layout));
    VkDescriptorPool pool;
    VkDescriptorPoolCreateInfo dpi{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 2, .poolSizeCount = uint32_t(sizes.size()), .pPoolSizes = sizes.data()};
    CHECK(CreateDescriptorPool(device, &dpi, nullptr, &pool));
    VkDescriptorSetAllocateInfo dai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 2, .pSetLayouts = setLayouts};
    CHECK(AllocateDescriptorSets(device, &dai, sets));
    VkCommandPool commandPool;
    VkCommandPoolCreateInfo cpi{.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    CHECK(CreateCommandPool(device, &cpi, nullptr, &commandPool));
    VkCommandBufferAllocateInfo cai{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = commandPool, .commandBufferCount = 1};
    CHECK(AllocateCommandBuffers(device, &cai, &commands));
}

// A texture of VkImageViewType view at this slot, which also serves as an attachment. Its other slots lie APART.
EXPORT void gpu_texture(uint32_t slot, uint32_t apart, uint32_t view, uint32_t format, uint32_t width, uint32_t height, uint32_t depth, uint32_t layers, uint32_t levels, uint32_t samples, uint32_t texelBytes) {
    Texture &t = textures.at(slot);
    t = {.format = VkFormat(format), .extent = {width, height, depth}, .layers = layers, .levels = levels, .samples = samples, .texelBytes = texelBytes};
    const bool depthFormat = format == VK_FORMAT_D32_SFLOAT || format == VK_FORMAT_D16_UNORM;
    const auto type = view == VK_IMAGE_VIEW_TYPE_1D || view == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? VK_IMAGE_TYPE_1D : view == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    const bool cube = view == VK_IMAGE_VIEW_TYPE_CUBE || view == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_HOST_TRANSFER_BIT;
    if (depthFormat) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else usage |= VK_IMAGE_USAGE_STORAGE_BIT | (type == VK_IMAGE_TYPE_2D ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0);
    VkImageCreateInfo ici{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : VkImageCreateFlags(0), .imageType = type, .format = t.format, .extent = t.extent,
                          .mipLevels = levels, .arrayLayers = layers, .samples = VkSampleCountFlagBits(samples), .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
    CHECK(CreateImage(device, &ici, nullptr, &t.image));
    VkMemoryRequirements need;
    vk.GetImageMemoryRequirements(device, t.image, &need);
    VkMemoryAllocateInfo mai{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size};
    VkDeviceMemory memory;
    CHECK(AllocateMemory(device, &mai, nullptr, &memory));
    CHECK(BindImageMemory(device, t.image, memory, 0));
    auto range = everything();
    if (depthFormat) range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    VkHostImageLayoutTransitionInfoEXT transition{.sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO_EXT, .image = t.image, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .subresourceRange = range};
    CHECK(TransitionImageLayoutEXT(device, 1, &transition));
    VkImageViewCreateInfo vci{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t.image, .viewType = VkImageViewType(view), .format = t.format, .subresourceRange = range};
    CHECK(CreateImageView(device, &vci, nullptr, &t.view));
    VkDescriptorImageInfo info{VK_NULL_HANDLE, t.view, VK_IMAGE_LAYOUT_GENERAL};
    describe(0, Sampled, slot, kinds[Sampled], &info);
    if (depthFormat) return;
    vci.subresourceRange.levelCount = 1;
    if (cube) vci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    CHECK(CreateImageView(device, &vci, nullptr, &t.attachment));
    for (; vci.subresourceRange.baseMipLevel < levels; ++vci.subresourceRange.baseMipLevel) {
        CHECK(CreateImageView(device, &vci, nullptr, &info.imageView));
        describe(0, Storage, shader::writableSlot(slot, vci.subresourceRange.baseMipLevel, apart) - shader::writableSlot(0), kinds[Storage], &info);
    }
}

EXPORT void gpu_texel_buffer(uint32_t slot, uint32_t format, const void *data, uint64_t bytes, void **mapped) {
    VkBuffer buffer = bufferOf(data, bytes, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT, mapped);
    VkBufferViewCreateInfo vci{.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = buffer, .format = VkFormat(format), .range = VK_WHOLE_SIZE};
    VkBufferView view;
    CHECK(CreateBufferView(device, &vci, nullptr, &view));
    describe(0, UniformTexels, slot, kinds[UniformTexels], nullptr, &view);
    describe(0, StorageTexels, slot, kinds[StorageTexels], nullptr, &view);
}

// Tightly packed texels of one level and layer (of all samples in turn, for a multisampled texture).
EXPORT void gpu_copy(uint32_t slot, uint32_t level, uint32_t layer, void *texels, bool fromTexture) {
    Texture &t = textures.at(slot);
    const bool depthFormat = t.format == VK_FORMAT_D32_SFLOAT || t.format == VK_FORMAT_D16_UNORM;
    auto at = [&](uint32_t n) { return std::max(1u, n >> level); };
    VkImageSubresourceLayers where{VkImageAspectFlags(depthFormat ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), level, layer, 1};
    VkExtent3D extent{at(t.extent.width), at(t.extent.height), at(t.extent.depth)};
    if (fromTexture) {
        VkImageToMemoryCopyEXT region{.sType = VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY_EXT, .pHostPointer = texels, .imageSubresource = where, .imageExtent = extent};
        VkCopyImageToMemoryInfoEXT info{.sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO_EXT, .srcImage = t.image, .srcImageLayout = VK_IMAGE_LAYOUT_GENERAL, .regionCount = 1, .pRegions = &region};
        CHECK(CopyImageToMemoryEXT(device, &info));
    } else {
        VkMemoryToImageCopyEXT region{.sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY_EXT, .pHostPointer = texels, .imageSubresource = where, .imageExtent = extent};
        VkCopyMemoryToImageInfoEXT info{.sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO_EXT, .dstImage = t.image, .dstImageLayout = VK_IMAGE_LAYOUT_GENERAL, .regionCount = 1, .pRegions = &region};
        CHECK(CopyMemoryToImageEXT(device, &info));
    }
}

EXPORT void gpu_sampler(uint32_t slot, const shader::SamplerState *s) {
    VkSamplerReductionModeCreateInfo reduction{.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO, .reductionMode = VkSamplerReductionMode(s->reduction)};
    VkSamplerCreateInfo info{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .pNext = &reduction, .magFilter = VkFilter(s->magFilter), .minFilter = VkFilter(s->minFilter), .mipmapMode = VkSamplerMipmapMode(s->mipmapMode),
                             .addressModeU = VkSamplerAddressMode(s->addressU), .addressModeV = VkSamplerAddressMode(s->addressV), .addressModeW = VkSamplerAddressMode(s->addressW), .mipLodBias = s->lodBias,
                             .anisotropyEnable = s->maxAnisotropy > 1, .maxAnisotropy = float(s->maxAnisotropy), .compareEnable = s->compareOp != VK_COMPARE_OP_NEVER, .compareOp = VkCompareOp(s->compareOp),
                             .minLod = s->mipmapped ? s->lodMin : 0, .maxLod = s->mipmapped ? s->lodMax : 0.25f, .borderColor = VkBorderColor(s->borderColor), .unnormalizedCoordinates = s->unnormalized};
    VkSampler sampler;
    CHECK(CreateSampler(device, &info, nullptr, &sampler));
    VkDescriptorImageInfo image{sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
    describe(0, Sampler, slot, kinds[Sampler], &image);
}

// What a tile function finds as colour attachment INDEX.
EXPORT void gpu_attach(uint32_t index, uint32_t slot) {
    const VkDescriptorImageInfo info{VK_NULL_HANDLE, textures.at(slot).attachment, VK_IMAGE_LAYOUT_GENERAL};
    describe(0, Attachments, index, kinds[Attachments], &info);
}

EXPORT void gpu_dispatch(const void *nir, size_t size, const uint64_t constants[8], const uint32_t threads[3],
                         const uint32_t groups[3], uint32_t threadgroupBytes, uint32_t simdgroup) {
    nir_shader *s = load(nir, size, simdgroup).at(0);
    if (s->info.workgroup_size_variable)
        for (int i = 0; i < 3; ++i) s->info.workgroup_size[i] = threads[i];
    s->info.workgroup_size_variable = false;
    s->info.shared_size = std::max(s->info.shared_size, threadgroupBytes);
    if (simdgroup > wave) {
        Exchange exchange{align(s->info.shared_size, 16), simdgroup};
        s->info.shared_size = exchange.base + 16 * s->info.workgroup_size[0] * s->info.workgroup_size[1] * s->info.workgroup_size[2];
        nir_shader_intrinsics_pass(s, exchangeInMemory, nir_metadata_control_flow, &exchange);
    }
    VkPipelineShaderStageNirCreateInfoMESA chain;
    VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = stageInfo(s, VK_SHADER_STAGE_COMPUTE_BIT, &chain), .layout = layout};
    VkPipeline pipeline;
    CHECK(CreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline));
    begin(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline, constants);
    vk.CmdDispatch(commands, groups[0], groups[1], groups[2]);
    finish();
    vk.DestroyPipeline(device, pipeline, nullptr);
    ralloc_free(s);
}

// What a draw needs beyond its shaders. Attachments keep what they hold; attribute n is read at offsets[n] of each vertex's data.
struct Draw {
    uint64_t constants[8];                             // the push constants
    uint32_t vertices, instances, topology;            // VkPrimitiveTopology
    uint32_t width, height, layers, samples;
    int32_t colours[attachments], depth;               // texture slots, or -1
    uint32_t depthCompare;                             // VkCompareOp
    uint32_t attributes, stride;
    uint32_t formats[31], offsets[31];
    const void *vertexData;
    uint64_t vertexBytes;
    const uint32_t *indices;                           // one per vertex, or null
};

EXPORT void gpu_draw(const void *vertex, size_t vertexSize, const void *fragment, size_t fragmentSize, const Draw *d) {
    auto shaders = load(vertex, vertexSize);
    const bool tessellates = shaders.size() > 1;
    shaders.push_back(load(fragment, fragmentSize).at(0));
    VkPipelineShaderStageNirCreateInfoMESA chain[4];
    VkPipelineShaderStageCreateInfo stages[4];
    for (unsigned i = 0; i < shaders.size(); ++i) stages[i] = stageInfo(shaders[i], VkShaderStageFlagBits(mesa_to_vk_shader_stage(shaders[i]->info.stage)), &chain[i]);
    std::vector<VkVertexInputAttributeDescription> attributes;
    for (uint32_t i = 0; i < 31; ++i)
        if (d->attributes >> i & 1) attributes.push_back({i, 0, VkFormat(d->formats[i]), d->offsets[i]});
    VkVertexInputBindingDescription binding{0, d->stride, VK_VERTEX_INPUT_RATE_VERTEX};
    VkPipelineVertexInputStateCreateInfo input{.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .vertexBindingDescriptionCount = attributes.empty() ? 0u : 1u, .pVertexBindingDescriptions = &binding,
                                               .vertexAttributeDescriptionCount = uint32_t(attributes.size()), .pVertexAttributeDescriptions = attributes.data()};
    VkPipelineInputAssemblyStateCreateInfo assembly{.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VkPrimitiveTopology(d->topology)};
    if (tessellates) assembly.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
    VkPipelineTessellationStateCreateInfo patches{.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, .patchControlPoints = 1};
    VkPipelineViewportStateCreateInfo viewports{.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo raster{.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .frontFace = VK_FRONT_FACE_CLOCKWISE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo multisample{.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VkSampleCountFlagBits(d->samples)};
    VkPipelineDepthStencilStateCreateInfo depthStencil{.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = d->depth >= 0, .depthWriteEnable = d->depth >= 0, .depthCompareOp = VkCompareOp(d->depthCompare)};
    std::vector<VkPipelineColorBlendAttachmentState> blends(attachments);
    std::vector<VkFormat> formats(attachments, VK_FORMAT_UNDEFINED);
    std::vector<VkRenderingAttachmentInfo> colours(attachments, {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO});
    for (uint32_t i = 0; i < attachments; ++i) {
        blends[i] = {.colorWriteMask = 15};
        if (d->colours[i] < 0) continue;
        Texture &t = textures.at(d->colours[i]);
        formats[i] = t.format;
        colours[i] = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = t.attachment, .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkDescriptorImageInfo image{VK_NULL_HANDLE, t.attachment, VK_IMAGE_LAYOUT_GENERAL};
        describe(1, i, 0, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, &image);
    }
    VkPipelineColorBlendStateCreateInfo blend{.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = attachments, .pAttachments = blends.data()};
    VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dynamicStates};
    VkPipelineRenderingCreateInfo rendering{.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = attachments, .pColorAttachmentFormats = formats.data(),
                                            .depthAttachmentFormat = d->depth >= 0 ? textures.at(d->depth).format : VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rendering, .stageCount = uint32_t(shaders.size()), .pStages = stages, .pVertexInputState = &input,
                                      .pInputAssemblyState = &assembly, .pTessellationState = tessellates ? &patches : nullptr,
                                      .pViewportState = &viewports, .pRasterizationState = &raster, .pMultisampleState = &multisample, .pDepthStencilState = &depthStencil, .pColorBlendState = &blend,
                                      .pDynamicState = &dynamic, .layout = layout};
    VkPipeline pipeline;
    CHECK(CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline));

    void *mapped;
    VkBuffer vertices = d->vertexBytes ? bufferOf(d->vertexData, d->vertexBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &mapped) : VK_NULL_HANDLE;
    VkBuffer indices = d->indices ? bufferOf(d->indices, d->vertices * sizeof *d->indices, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &mapped) : VK_NULL_HANDLE;
    begin(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline, d->constants);
    VkRenderingAttachmentInfo depth{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    if (d->depth >= 0) depth.imageView = textures.at(d->depth).view;
    VkRenderingInfo pass{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {d->width, d->height}}, .layerCount = d->layers, .colorAttachmentCount = attachments, .pColorAttachments = colours.data(),
                         .pDepthAttachment = d->depth >= 0 ? &depth : nullptr};
    vk.CmdBeginRendering(commands, &pass);
    VkViewport viewport{0, float(d->height), float(d->width), -float(d->height), 0, 1};           // Metal's y points up
    VkRect2D scissor{{0, 0}, {d->width, d->height}};
    vk.CmdSetViewport(commands, 0, 1, &viewport);
    vk.CmdSetScissor(commands, 0, 1, &scissor);
    VkDeviceSize zero = 0;
    if (vertices) vk.CmdBindVertexBuffers(commands, 0, 1, &vertices, &zero);
    if (indices) {
        vk.CmdBindIndexBuffer(commands, indices, 0, VK_INDEX_TYPE_UINT32);
        vk.CmdDrawIndexed(commands, d->vertices, d->instances, 0, 0, 0);
    } else vk.CmdDraw(commands, d->vertices, d->instances, 0, 0);
    vk.CmdEndRendering(commands);
    finish();
    vk.DestroyPipeline(device, pipeline, nullptr);
    for (auto *s : shaders) ralloc_free(s);
}
