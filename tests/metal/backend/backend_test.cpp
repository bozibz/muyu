// SPDX-License-Identifier: BSD-2-Clause-Patent
// The backend against the kernel of fake_kernel.h, with the machine code shaders.cpp wrote: what it asks of the kernel, and what its command
// streams tell the GPU.
#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numeric>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>

#include <mach/mach_time.h>
#include "darwin/backend/device.h"
#include "tu_image.h"
#include "tu_knl.h"
#include "tu_pipeline.h"
#include "tu_util.h"
#include "../../../drivers/common/include/SurfacePixels.h"
#include "streams.h"

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
            _exit(1); \
        } \
    } while (0)

using namespace adreno;
using namespace std::string_literals;

static Device *device;
static std::string shaders;

static std::vector<uint8_t> code(const char *name) {
    std::ifstream file(shaders + "/" + name, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

static Allocation allocation(VkDeviceSize bytes, Storage storage = Storage::Shared, VkDeviceSize alignment = 16) {
    Allocation result;
    CHECK(allocate(device, bytes, alignment, storage, &result));
    return result;
}

static VkCommandBuffer commands() {
    VkCommandBuffer result = begin(device, VK_COMMAND_BUFFER_LEVEL_PRIMARY, nullptr);
    CHECK(result);
    return result;
}

static uint64_t run(Queue *queue, VkCommandBuffer buffer) {
    CHECK(vkEndCommandBuffer(buffer) == VK_SUCCESS);
    return submit(device, queue, {&buffer, 1}, {}, {}, {});
}

// ---- memory

static bool zeroed(const Allocation &a) {
    const char *bytes = static_cast<const char *>(a.contents);
    return std::all_of(bytes, bytes + a.bytes, [](char c) { return !c; });
}

static void smallAllocationsShareMemory() {
    const unsigned before = fake::calls[GpuMethodBoCreate];
    const Allocation a = allocation(100), b = allocation(100, Storage::Private), c = allocation(100, Storage::Cached), d = allocation(100);
    CHECK(fake::calls[GpuMethodBoCreate] == before + 2);
    CHECK(a.memory == b.memory && a.memory == d.memory && a.memory != c.memory);
    CHECK(a.contents && !b.contents && zeroed(a) && zeroed(c));
    CHECK(a.address / 64 != d.address / 64 && a.address % 64 == 0);
    CHECK(fake::find(a.address)->iova + a.offset == a.address);
    CHECK(fake::find(c.address)->flags == GpuBoCached && !fake::find(a.address)->flags);
    CHECK(allocation(100, Storage::Shared, 4096).address % 4096 == 0);
    CHECK(setPurgeable(device, a, Purgeable::Empty) == Purgeable::Keep && fake::find(a.address)->state == GpuBoKeep);
    for (const Allocation &each : {a, b, c, d})
        free(device, each);
}

static void aRangeIsReusedOnceTheGpuIsDone(Queue *queue) {
    fake::finishAtOnce(false);
    const Allocation a = allocation(1000);
    memset(a.contents, 1, a.bytes);
    VkCommandBuffer buffer = commands();
    CHECK(run(queue, buffer));
    free(device, a);
    std::vector<Allocation> others;
    for (int i = 0; i < 200; i++) {
        others.push_back(allocation(1000));
        CHECK(others.back().address + 1000 <= a.address || others.back().address >= a.address + 1000);
    }
    fake::finish(1);
    bool reused = false;
    for (int i = 0; i < 300; i++) {
        others.push_back(allocation(1000));
        reused |= others.back().address == a.address && zeroed(others.back());
    }
    CHECK(reused);

    const size_t most = fake::live();
    for (const Allocation &each : others)
        free(device, each);
    free(device, allocation(1000));
    allocation(1000);
    CHECK(fake::live() < most);                        // blocks with nothing in them go back
    recycle(device, buffer);
    fake::finishAtOnce(true);
}

static void largeAllocationsAreTheKernels(Queue *queue) {
    const Allocation a = allocation(1 << 20, Storage::Private);
    const fake::Bo *bo = fake::find(a.address);
    CHECK(bo->iova == a.address && !a.offset && !a.contents && bo->flags == GpuBoNoCpu);
    CHECK(setPurgeable(device, a, Purgeable::Volatile) == Purgeable::Keep && bo->state == GpuBoVolatile);
    CHECK(setPurgeable(device, a, Purgeable::Keep) == Purgeable::Volatile);
    CHECK(setPurgeable(device, a, Purgeable::Empty) == Purgeable::Keep);
    fake::budget = fake::liveBytes();
    for (int i = 0; i < 2; i++)                        // no memory to come back to, and no harm in asking
        CHECK(setPurgeable(device, a, Purgeable::Keep) == Purgeable::Empty && bo->state == GpuBoEmpty);
    fake::budget = UINT64_MAX;
    CHECK(setPurgeable(device, a, Purgeable::Keep) == Purgeable::Empty && setPurgeable(device, a, Purgeable::Keep) == Purgeable::Keep);

    fake::finishAtOnce(false);
    VkCommandBuffer buffer = commands();
    CHECK(run(queue, buffer));
    free(device, a);
    CHECK(bo->closed && fake::find(a.address));        // closed at once, gone once the job is done
    fake::finish(1);
    CHECK(!fake::find(a.address));
    recycle(device, buffer);
    fake::finishAtOnce(true);

    fake::budget = 0;
    Allocation none;
    CHECK(!allocate(device, 1 << 20, 16, Storage::Shared, &none));
    fake::budget = UINT64_MAX;
}

static void importsKeepTheirIdentity() {
    Allocation surface, pages;
    CHECK(!importSurface(device, 42, &surface));
    const fake::Bo *bo = fake::find(surface.address);
    CHECK(bo->source == GpuBoSurface && bo->object == 42 && surface.bytes == bo->bytes && !surface.contents);
    void *memory = aligned_alloc(16384, 32768);
    CHECK(!importPages(device, memory, 32768, &pages));
    CHECK(pages.contents == memory && fake::find(pages.address)->object == reinterpret_cast<uintptr_t>(memory));
    free(device, surface);
    free(device, pages);
    CHECK(!fake::find(surface.address) && !fake::find(pages.address));
    ::free(memory);
}

// ---- the heap

static uint64_t slotAddress(uint64_t base, uint32_t slot) { return base + slot * uint64_t(shader::heapSlotBytes); }

static const uint32_t *descriptor(uint64_t base, uint32_t slot) {
    const fake::Bo *bo = fake::find(slotAddress(base, slot));
    CHECK(bo);
    return reinterpret_cast<const uint32_t *>(bo->memory + (slotAddress(base, slot) - bo->iova));
}

static shader::SamplerState linear(float lodMax) {
    return {.minFilter = VK_FILTER_LINEAR, .magFilter = VK_FILTER_LINEAR, .maxAnisotropy = 1, .mipmapped = 1, .lodMax = lodMax};
}

static void equalSamplersShareASlot() {
    const uint32_t a = reserveSampler(device, linear(1)), b = reserveSampler(device, linear(1)), c = reserveSampler(device, linear(2));
    CHECK(a && a == b && c && a != c);
    releaseSlot(device, a);
    CHECK(reserveSampler(device, linear(1)) == a);     // the other user still has it
    releaseSlot(device, a);
    releaseSlot(device, b);
    CHECK(reserveSampler(device, linear(3)) == a);     // with no user left the slot is anyone's
    releaseSlot(device, a);
    releaseSlot(device, c);
}

static void concurrentSamplersShareASlot() {
    constexpr int kThreads = 8;
    constexpr int kIters = 100;
    const shader::SamplerState state = linear(4.5f);
    std::vector<uint32_t> slots(kThreads, 0);
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; t++) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < kIters; i++) {
                const uint32_t s = reserveSampler(device, state);
                CHECK(s != 0);
                if (!slots[t]) slots[t] = s;
                CHECK(slots[t] == s);
                if (i + 1 < kIters) releaseSlot(device, s);
            }
        });
    }
    for (auto &w : workers) w.join();
    for (int t = 1; t < kThreads; t++) CHECK(slots[t] == slots[0]);
    for (int t = 0; t < kThreads; t++) releaseSlot(device, slots[t]);
}

static void perQueueWatermarksNoHolBlocking() {
    fake::finishAtOnce(false);
    Queue *slow = makeQueue(device);
    Queue *fast = makeQueue(device);
    CHECK(slow && fast);
    const VkCommandBuffer slowCmd = begin(device, VK_COMMAND_BUFFER_LEVEL_PRIMARY, nullptr);
    const VkCommandBuffer fastCmd = begin(device, VK_COMMAND_BUFFER_LEVEL_PRIMARY, nullptr);
    CHECK(vkEndCommandBuffer(slowCmd) == VK_SUCCESS && vkEndCommandBuffer(fastCmd) == VK_SUCCESS);
    const uint64_t slowVal = submit(device, slow, {&slowCmd, 1}, {}, {}, {});
    const uint64_t fastVal = submit(device, fast, {&fastCmd, 1}, {}, {}, {});
    CHECK(slowVal && fastVal);
    const uint64_t afterBoth = state(device).jobs.newest();
    // Finish fast queue's job while slow queue's job stays pending.
    const uint32_t fastSlot = fast->kernel.value_slot;
    fake::jobs.back().done = true;
    __atomic_store_n(&fake::page.slots[fastSlot], fastVal, __ATOMIC_RELEASE);
    const unsigned closeBefore = fake::calls[GpuMethodClose];
    freeQueue(device, fast);
    CHECK(fake::calls[GpuMethodClose] == closeBefore + 1);
    // Slow job is still unfinished so afterBoth is not done yet.
    CHECK(!state(device).jobs.done(afterBoth));
    // Now finish slow job; everything drains cleanly.
    fake::finish(fake::jobs.size());
    CHECK(state(device).jobs.done(afterBoth));
    freeQueue(device, slow);
    recycle(device, slowCmd);
    recycle(device, fastCmd);
    fake::finishAtOnce(true);
}

static uint64_t heapBase(const fake::Job &job, uint32_t base) {
    std::vector<uint64_t> bases;
    Streams streams([](const Packet &) {});
    streams.run(job);
    return (streams.registers[base] | uint64_t(streams.registers[base + 1]) << 32) & ~63ull;
}

// ---- pictures

struct Picture {
    VkImage image;
    VkImageView view;
    Allocation memory;
};

static VkImageAspectFlags aspects(VkFormat format) {
    switch (format) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_D32_SFLOAT: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_S8_UINT: return VK_IMAGE_ASPECT_STENCIL_BIT;
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

static Picture picture(uint32_t width, uint32_t height, VkFormat format = VK_FORMAT_B8G8R8A8_UNORM, bool memoryless = false,
                       VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT, const Allocation *memory = nullptr) {
    Picture p;
    const bool color = aspects(format) == VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageUsageFlags attachment = color ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    const VkImageUsageFlags usage = attachment | (memoryless ? VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT
                                                             : VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) |
                                    (color && !memoryless ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
    const VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = format,
                                    .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = samples, .usage = usage};
    CHECK(vkCreateImage(device->handle, &info, nullptr, &p.image) == VK_SUCCESS);
    VkMemoryRequirements needs;
    vkGetImageMemoryRequirements(device->handle, p.image, &needs);
    p.memory = memory ? *memory : allocation(needs.size, memoryless ? Storage::Memoryless : Storage::Private, needs.alignment);
    CHECK(vkBindImageMemory(device->handle, p.image, p.memory.memory, p.memory.offset) == VK_SUCCESS);
    const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = p.image, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                        .format = format, .subresourceRange = {aspects(format), 0, 1, 0, 1}};
    CHECK(vkCreateImageView(device->handle, &view, nullptr, &p.view) == VK_SUCCESS);
    return p;
}

static void destroy(const Picture &p) {
    vkDestroyImageView(device->handle, p.view, nullptr);
    vkDestroyImage(device->handle, p.image, nullptr);
    free(device, p.memory);
}

// With a format for depth or stencil: tests and writes them, and draws to nothing else.
static VkPipeline graphics(const char *fragment, bool blends = false, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT,
                           VkFormat depth = VK_FORMAT_UNDEFINED, VkFormat stencil = VK_FORMAT_UNDEFINED, const char *patches = nullptr,
                           bool withColor = false) {
    std::vector<std::pair<VkShaderStageFlagBits, std::string>> names = {{VK_SHADER_STAGE_FRAGMENT_BIT, fragment}};
    if (patches) names.insert(names.end(), {{VK_SHADER_STAGE_VERTEX_BIT, patches + " vertex"s},
                                            {VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, patches + " control"s},
                                            {VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, patches}});
    else names.push_back({VK_SHADER_STAGE_VERTEX_BIT, "vertex"});
    std::vector<ShaderCode *> stages;
    std::vector<ShaderLink> links;
    std::vector<VkPipelineShaderStageCreateInfo> infos;
    links.reserve(names.size());
    for (const auto &[stage, name] : names) {
        stages.push_back(loadShader(device, code(name.c_str())));
        CHECK(stages.back());
        links.push_back(link(stages.back()));
        infos.push_back({.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = &links.back(), .stage = stage, .pName = "main"});
    }
    const VkPipelineTessellationStateCreateInfo tessellation = {.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO,
                                                                .patchControlPoints = 1};
    const VkPipelineVertexInputStateCreateInfo input = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = patches ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    const VkPipelineViewportStateCreateInfo viewport = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
                                                        .scissorCount = 1};
    const VkPipelineRasterizationStateCreateInfo raster = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
    const VkPipelineMultisampleStateCreateInfo multisample = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                              .rasterizationSamples = samples};
    const VkPipelineColorBlendAttachmentState attachment = {
        blends, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD,
        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD, 0xf};
    const uint32_t colors = withColor || blends || (!depth && !stencil);
    const VkPipelineColorBlendStateCreateInfo blend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                       .logicOp = VK_LOGIC_OP_COPY, .attachmentCount = colors, .pAttachments = &attachment};
    const VkStencilOpState replaces = {.failOp = VK_STENCIL_OP_KEEP, .passOp = VK_STENCIL_OP_REPLACE, .depthFailOp = VK_STENCIL_OP_KEEP,
                                       .compareOp = VK_COMPARE_OP_ALWAYS, .compareMask = 0xff, .writeMask = 0xff, .reference = 1};
    const VkPipelineDepthStencilStateCreateInfo tests = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = depth != VK_FORMAT_UNDEFINED,
        .depthWriteEnable = depth != VK_FORMAT_UNDEFINED, .depthCompareOp = VK_COMPARE_OP_LESS,
        .stencilTestEnable = stencil != VK_FORMAT_UNDEFINED, .front = replaces, .back = replaces};
    const VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY};
    const VkPipelineDynamicStateCreateInfo dynamic = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 3,
                                                      .pDynamicStates = states};
    const VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    const VkPipelineRenderingCreateInfo rendering = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = colors,
                                                     .pColorAttachmentFormats = &format, .depthAttachmentFormat = depth,
                                                     .stencilAttachmentFormat = stencil};
    const VkGraphicsPipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rendering, .flags = VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT,
        .stageCount = uint32_t(infos.size()), .pStages = infos.data(), .pVertexInputState = &input, .pInputAssemblyState = &assembly,
        .pTessellationState = &tessellation, .pViewportState = &viewport,
        .pRasterizationState = &raster, .pMultisampleState = &multisample, .pDepthStencilState = &tests, .pColorBlendState = &blend,
        .pDynamicState = &dynamic,
        .layout = device->layout};
    VkPipeline pipeline;
    CHECK(vkCreateGraphicsPipelines(device->handle, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) == VK_SUCCESS);
    for (ShaderCode *stage : stages) freeShader(device, stage);            // the pipeline has its own reference
    return pipeline;
}

static VkPipeline compute(const char *name) {
    ShaderCode *shader = loadShader(device, code(name));
    CHECK(shader);
    const ShaderLink chained = link(shader);
    const VkComputePipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .flags = VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = &chained, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .pName = "main"},
        .layout = device->layout};
    VkPipeline pipeline;
    CHECK(vkCreateComputePipelines(device->handle, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) == VK_SUCCESS);
    freeShader(device, shader);
    return pipeline;
}

static void beginPass(VkCommandBuffer buffer, const Picture &target, VkRect2D area, VkRenderingFlags flags = 0,
                      VkAttachmentLoadOp load = VK_ATTACHMENT_LOAD_OP_LOAD, VkAttachmentStoreOp store = VK_ATTACHMENT_STORE_OP_STORE) {
    const VkRenderingAttachmentInfo color = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = target.view,
                                             .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = load, .storeOp = store};
    const VkRenderingInfo info = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .flags = flags, .renderArea = area, .layerCount = 1,
                                  .colorAttachmentCount = 1, .pColorAttachments = &color};
    vkCmdBeginRendering(buffer, &info);
}

static void draw(VkCommandBuffer buffer, VkPipeline pipeline, VkExtent2D size, uint32_t mark = 0) {
    const uint32_t constants[shader::pushConstantBytes(false) / 4] = {mark};
    const VkViewport viewport = {0, 0, float(size.width), float(size.height), 0, 1};
    const VkRect2D scissor = {{0, 0}, size};
    vkCmdBindPipeline(buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdSetViewport(buffer, 0, 1, &viewport);
    vkCmdSetScissor(buffer, 0, 1, &scissor);
    vkCmdSetPrimitiveTopology(buffer, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    vkCmdPushConstants(buffer, device->layout, VK_SHADER_STAGE_ALL, 0, sizeof(constants), constants);
    vkCmdDraw(buffer, 3, 1, 0, 0);
}

constexpr uint32_t graphicsHeap = REG_A7XX_SP_GFX_BINDLESS_BASE(0), computeHeap = REG_A7XX_SP_CS_BINDLESS_BASE(0);

// A shader that writes a texture not made for that writes through the slot behind the texture's own.
static void writesToATextureNotMadeForThemAreLost(Queue *queue) {
    const Picture target = picture(64, 64);
    const VkImageView view[] = {target.view};
    const uint32_t before = reserveTexture(device, 1);
    writeTexture(device, before, target.view, view);
    releaseSlot(device, before);                       // so that the next one finds a used slot
    const uint32_t readOnly = reserveTexture(device, 0), next = reserveTexture(device, 0);
    writeTexture(device, readOnly, target.view, {});
    writeTexture(device, next, target.view, {});
    VkPipeline kernel = compute("kernel");
    VkCommandBuffer buffer = commands();
    vkCmdBindPipeline(buffer, VK_PIPELINE_BIND_POINT_COMPUTE, kernel);
    dispatch(buffer, {.threadsPerThreadgroup = {32, 1, 1}, .threadgroups = {1, 1, 1}});
    CHECK(run(queue, buffer));
    const uint64_t base = heapBase(fake::jobs.back(), computeHeap);
    CHECK(*descriptor(base, readOnly) && *descriptor(base, next));
    CHECK(shader::writableSlot(readOnly) != next && !*descriptor(base, shader::writableSlot(readOnly)));
    recycle(device, buffer);
    releaseSlot(device, readOnly);
    releaseSlot(device, next);
    vkDestroyPipeline(device->handle, kernel, nullptr);
    destroy(target);
}

// COUNT views whose slots to sample lie side by side, in a heap that has to grow by more than its double for them.
static void aPoolIsAsLongAsItsSlotsLieApart(Queue *queue) {
    constexpr uint32_t count = 5000;
    const Picture target = picture(64, 64);
    const VkImageView levels[] = {target.view, target.view};
    const uint32_t texture = reserveTexture(device, 2), pool = reservePool(device, count), after = reserveTexture(device, 1);
    CHECK(pool && (after < pool || after >= pool + count * (1 + maxLevels)));
    writeTexture(device, texture, target.view, levels);
    copyTexture(device, {texture, 1}, {pool + count - 1, count}, 2);
    copyTexture(device, {pool + count - 1, count}, {after, 1}, 1);
    VkPipeline kernel = compute("kernel");
    const auto used = [&] {
        VkCommandBuffer buffer = commands();
        vkCmdBindPipeline(buffer, VK_PIPELINE_BIND_POINT_COMPUTE, kernel);
        dispatch(buffer, {.threadsPerThreadgroup = {32, 1, 1}, .threadgroups = {1, 1, 1}});
        CHECK(run(queue, buffer));
        recycle(device, buffer);
        return heapBase(fake::jobs.back(), computeHeap);
    };
    fake::finishAtOnce(false);
    const uint64_t base = used();
    for (uint32_t slot = 0; slot < count * (1 + maxLevels); slot++) {
        const uint32_t row = slot / count;
        CHECK(!*descriptor(base, pool + slot) == !(slot % count == count - 1 && row < 3));
        if (row < 3 && slot % count == count - 1) CHECK(!memcmp(descriptor(base, pool + slot), descriptor(base, texture + row), shader::heapSlotBytes));
    }
    CHECK(!memcmp(descriptor(base, after), descriptor(base, texture), 2 * shader::heapSlotBytes));
    releaseSlot(device, pool);
    const uint32_t meanwhile = reservePool(device, count);
    CHECK(meanwhile != pool);                          // the job may still read it
    fake::finish(1);
    CHECK(reservePool(device, count - 100) == pool);
    CHECK(!*descriptor(used(), pool + count - 1));     // and nothing is left of it
    fake::finish(1);
    fake::finishAtOnce(true);
    for (uint32_t slot : {texture, after, pool, meanwhile}) releaseSlot(device, slot);
    vkDestroyPipeline(device->handle, kernel, nullptr);
    destroy(target);
}

static void theHeapMovesUnderCommandsBeingRecorded(Queue *queue) {
    const Picture target = picture(64, 64);
    VkPipeline pipeline = graphics("fragment0"), kernel = compute("kernel");
    VkCommandBuffer first = commands();
    CHECK(run(queue, first));
    recycle(device, first);

    fake::finishAtOnce(false);
    const VkImageView levels[] = {target.view, target.view};
    const uint32_t before = reserveTexture(device, 2);
    writeTexture(device, before, target.view, levels);
    const VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    const VkCommandBufferInheritanceRenderingInfo inherited = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &format,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .pNext = &inherited};
    VkCommandBuffer child = begin(device, VK_COMMAND_BUFFER_LEVEL_SECONDARY, &inheritance);
    draw(child, pipeline, {64, 64});
    CHECK(vkEndCommandBuffer(child) == VK_SUCCESS);

    std::vector<uint32_t> slots;
    auto fill = [&](size_t count) {
        while (slots.size() < count) {
            slots.push_back(reserveTexture(device, 1));
            CHECK(slots.back());
        }
    };
    fill(2000);
    VkCommandBuffer buffer = commands();
    beginPass(buffer, target, {{0, 0}, {64, 64}}, VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT);
    vkCmdExecuteCommands(buffer, 1, &child);
    vkCmdEndRendering(buffer);
    vkCmdBindPipeline(buffer, VK_PIPELINE_BIND_POINT_COMPUTE, kernel);
    dispatch(buffer, {.threadsPerThreadgroup = {32, 1, 1}, .threadgroups = {1, 1, 1}});

    fill(9000);
    const uint32_t after = slots.back();
    writeTexture(device, after, target.view, {levels, 1});
    CHECK(run(queue, buffer));
    const uint64_t base = heapBase(fake::jobs.back(), graphicsHeap);
    CHECK(base == heapBase(fake::jobs.back(), computeHeap));
    // What was written before the heap moved and what was written after are both where the job looks.
    CHECK(!memcmp(descriptor(base, before), descriptor(base, after), 2 * shader::heapSlotBytes) && *descriptor(base, before));
    CHECK(*descriptor(base, shader::writableSlot(before)) && *descriptor(base, shader::writableSlot(before, 1)));
    for (uint32_t level = 0; level < maxLevels; level++)
        CHECK(!*descriptor(base, 0) && !*descriptor(base, shader::writableSlot(0, level)));

    releaseSlot(device, before);
    CHECK(reserveTexture(device, 2) != before);        // the job may still read it
    fake::finish(1);
    CHECK(reserveTexture(device, 1) != before && reserveTexture(device, 0) != before);     // of another size
    CHECK(reserveTexture(device, 2) == before);
    recycle(device, buffer);
    recycle(device, child);
    fake::finishAtOnce(true);
    vkDestroyPipeline(device->handle, pipeline, nullptr);
    vkDestroyPipeline(device->handle, kernel, nullptr);
    destroy(target);
}

// ---- drawing

struct Seen {
    std::vector<uint32_t> primMode;                    // GRAS_SC_CNTL.SINGLE_PRIM_MODE at each draw
    unsigned sysmemOnly = 0, tiles = 0, draws = 0;
};

static Seen look(const fake::Job &job) {
    Seen seen;
    Streams streams([&](const Packet &packet) {
        if (packet.opcode == CP_DRAW_INDX_OFFSET || packet.opcode == CP_DRAW_AUTO) {
            seen.draws++;
            const auto at = packet.registers.find(REG_A8XX_GRAS_SC_CNTL);
            seen.primMode.push_back(at == packet.registers.end() ? ~0u : (at->second & A8XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__MASK) >>
                                                                             A8XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__SHIFT);
        } else if (packet.opcode == CP_COND_REG_EXEC && (packet.payload[0] & CP_COND_REG_EXEC_0_SYSMEM) &&
                   !(packet.payload[0] & CP_COND_REG_EXEC_0_GMEM)) {
            seen.sysmemOnly++;
        } else if (packet.opcode == CP_SET_MARKER && (packet.payload[0] & A8XX_CP_SET_MARKER_0_MODE__MASK) == RM6_BIN_RENDER_START) {
            seen.tiles++;
        }
    });
    streams.run(job);
    return seen;
}

static void onlyShadersThatReadAttachmentsPayForOrder(Queue *queue) {
    const Picture target = picture(1024, 1024);
    VkPipeline plain = graphics("fragment0", true), fetches = graphics("fetch");
    auto pass = [&](VkPipeline pipeline) {
        VkCommandBuffer buffer = commands();
        beginPass(buffer, target, {{0, 0}, {1024, 1024}});
        for (uint32_t i = 0; i < 3; i++)
            draw(buffer, pipeline, {1024, 1024}, i);
        vkCmdEndRendering(buffer);
        CHECK(run(queue, buffer));
        const Seen seen = look(fake::jobs.back());
        recycle(device, buffer);
        return seen;
    };
    const Seen a = pass(plain), b = pass(fetches);
    CHECK(a.draws && b.draws);
    CHECK(std::all_of(a.primMode.begin(), a.primMode.end(), [](uint32_t mode) { return mode == NO_FLUSH; }));
    CHECK(std::any_of(b.primMode.begin(), b.primMode.end(), [](uint32_t mode) { return mode == FLUSH_PER_OVERLAP; }));
    CHECK(!a.sysmemOnly && b.sysmemOnly >= b.draws);
    vkDestroyPipeline(device->handle, plain, nullptr);
    vkDestroyPipeline(device->handle, fetches, nullptr);
    destroy(target);
}

// What the hardware is told at each draw of a pass: its registers and the packet.
struct DrawSeen {
    std::map<uint32_t, uint32_t> registers;
    std::vector<uint32_t> packet;
    bool operator==(const DrawSeen &) const = default;
};
static std::vector<DrawSeen> drawsOf(const fake::Job &job, uint32_t passes = CP_SET_DRAW_STATE__0_GMEM) {
    std::vector<DrawSeen> draws;
    Streams streams([&](const Packet &packet) {
        if (packet.opcode == CP_DRAW_INDX_OFFSET) draws.push_back({packet.registers, packet.payload});
    });
    streams.passes = passes;
    streams.run(job);
    return draws;
}

// Whether draws are the same except for what a command has of its own: the topology, the size of a vertex buffer and more push constants.
// Like an indirect draw it also drops the numbers that an earlier draw would have the vertex function told.
// The autotuner counts the samples of some passes and not of others.
static bool alike(DrawSeen a, DrawSeen b, bool indexed, uint32_t type) {
    std::vector<uint32_t> own = {REG_A8XX_PC_RESTART_INDEX, REG_A8XX_SP_UPDATE_CNTL, REG_A6XX_RB_SAMPLE_COUNTER_CNTL};
    for (uint32_t i = 4; i < shader::mostPushConstantBytes / 4; i++) own.push_back(REG_A8XX_SP_SHARED_CONSTANT_GFX(i));
    for (uint32_t i = 0; i < 3; i++) own.insert(own.end(), {REG_A6XX_VFD_VERTEX_BUFFER_SIZE(i), REG_A6XX_VFD_VERTEX_BUFFER_STRIDE(i)});
    for (uint32_t at : own) {
        a.registers.erase(at);
        b.registers.erase(at);
    }
    if (indexed) b.registers[REG_A8XX_PC_CNTL] = b.registers[REG_A8XX_VPC_PC_CNTL] = 0;
    const uint32_t kept = CP_DRAW_INDX_OFFSET_0_PRIM_TYPE__MASK | (indexed ? 0 : CP_DRAW_INDX_OFFSET_0_INDEX_SIZE__MASK);
    a.packet[0] = (a.packet[0] & ~kept) | (b.packet[0] & kept);
    for (const auto &[at, value] : a.registers)
        if (!b.registers.contains(at) || b.registers[at] != value)
            fprintf(stderr, "draw of type %u: register %#x is %#x, not %#x\n", type, at, b.registers[at], value);
    for (const auto &[at, value] : b.registers)
        if (!a.registers.contains(at)) fprintf(stderr, "draw of type %u: register %#x is %#x, and not written by the other\n", type, at, value);
    for (size_t i = 0; i < a.packet.size() && i < b.packet.size(); i++)
        if (a.packet[i] != b.packet[i]) fprintf(stderr, "draw of type %u: word %zu is %#x, not %#x\n", type, i, b.packet[i], a.packet[i]);
    return a == b;
}

static void drawsFromMemoryAreLikeOthers(Queue *queue) {
    const Picture target = picture(1024, 1024);
    VkPipeline pipeline = graphics("fragment0");
    const auto layoutWith = [](bool inheritsBuffers, bool setsStrides) {
        return shader::DrawCommand::layout(6, true, inheritsBuffers, 3, 2, setsStrides, false);
    };
    const shader::Commands commandsOf = layoutWith(false, false), withStrides = layoutWith(false, true), inheriting = layoutWith(true, true);
    CHECK(commandsOf.stride == 192 && withStrides.stride == 216 && inheriting.stride == 88 && !inheriting.work);
    const VkDeviceSize strides[] = {12, 16, 28};
    const auto strideOf = [](uint32_t command, uint32_t n) { return n == 1 ? shader::DrawCommand::pipelineStride : 4 * (command + n); };
    const Allocation memory = allocation(8192, Storage::Shared, 256), vertices = allocation(4096);
    const Allocation scratch = allocation(1024), range = allocation(8);

    // Each of these is drawn both ways. The index buffer is bound as large as the draw.
    const CommandDraw wanted[] = {{0, 5, 2, 7, 3}, {4, 9, 1, uint32_t(-2), 1, 2, vertices.address + 64}, {2, 6, 1, 0, 0, 4, vertices.address + 128}, {3, 12, 4, 1, 0, 4, vertices.address}};
    const auto pass = [&](auto body) {
        VkCommandBuffer buffer = commands();
        beginPass(buffer, target, {{0, 0}, {1024, 1024}});
        const Memory bound[] = {{vertices.address + 256, 3840}, {vertices.address + 512, 3584}, {vertices.address + 768, 3328}};
        bindVertexBuffers(buffer, 0, bound, strides);
        draw(buffer, pipeline, {1024, 1024}, 1);
        body(buffer);
        draw(buffer, pipeline, {1024, 1024}, 1);
        vkCmdEndRendering(buffer);
        CHECK(run(queue, buffer));
        std::vector<DrawSeen> draws = drawsOf(fake::jobs.back());
        recycle(device, buffer);
        return draws;
    };
    const std::vector<DrawSeen> plain = pass([&](VkCommandBuffer buffer) {
        for (const CommandDraw &one : wanted) {
            if (!one.indexBytes) {
                vkCmdDraw(buffer, one.count, one.instances, one.baseVertex, one.baseInstance);
                continue;
            }
            bindIndices(buffer, {one.indices, one.count * one.indexBytes}, one.indexBytes == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(buffer, one.count, one.instances, 0, int32_t(one.baseVertex), one.baseInstance);
        }
    });
    CHECK(plain.size() % 6 == 0 && plain.size());

    const auto fill = [&](const shader::Commands &layout) {
        clear(layout, memory.contents, memory.address);
        for (uint32_t i = 0; i < 4; i++) {
            void *command = static_cast<char *>(memory.contents) + sizeof layout + (i + 1) * layout.stride;
            if (layout.vertexBuffers) {
                for (uint32_t n = 0; n < 3; n++) setVertexBuffer(layout, command, n, vertices.address + 256 * (n + 1), strideOf(i + 1, n));
                setBuffer(command, layout.fragmentTable, 1, 0x123456789a00);
            }
            setDraw(layout, command, wanted[i]);
        }
    };
    for (const auto &layout : {commandsOf, withStrides, inheriting}) {
        fill(layout);
        const uint32_t ranges[][2] = {{0, 6}, {1, 4}, {3, 2}, {1, 0}};
        for (const auto &some : ranges) {
            const std::vector<DrawSeen> seen = pass([&](VkCommandBuffer buffer) {
                if (!some[0]) return adreno::draw(buffer, {memory.address, layout.stride, 0, 6});
                memcpy(range.contents, some, sizeof some);
                memset(scratch.contents, 0, scratch.bytes);
                adreno::draw(buffer, {memory.address, layout.stride, range.address, {scratch.contents, scratch.address}, layout.count});
            });
            const size_t skipped = some[0] ? some[0] - 1 : 0, each = std::min(some[1], 4u) + 2;
            CHECK(seen.size() == plain.size() / 6 * each);
            for (size_t i = 0; i < seen.size(); i++) {
                if (i % each == 0 || i % each + 1 == each) {
                    CHECK(alike(plain[i / each * 6 + (i % each ? 5 : 0)], seen[i], false, 3));
                    continue;
                }
                const size_t draw = i % each + skipped;
                const CommandDraw &one = wanted[draw - 1];
                CHECK(alike(plain[i / each * 6 + draw], seen[i], one.indexBytes, one.type));
                auto registers = seen[i].registers;
                const auto constant = [&](uint32_t n) { return registers[REG_A8XX_SP_SHARED_CONSTANT_GFX(n)] | uint64_t(registers[REG_A8XX_SP_SHARED_CONSTANT_GFX(n + 1)]) << 32; };
                CHECK(constant(8) == (one.baseVertex | uint64_t(one.baseInstance) << 32));
                CHECK(((seen[i].packet[0] & CP_DRAW_INDX_OFFSET_0_PRIM_TYPE__MASK) == std::array{DI_PT_POINTLIST, DI_PT_LINELIST, DI_PT_LINESTRIP, DI_PT_TRILIST, DI_PT_TRISTRIP}[one.type]));
                CHECK(registers[REG_A8XX_PC_CNTL] == (one.indexBytes && (one.type == 2 || one.type == 4)) && registers[REG_A8XX_PC_CNTL] == registers[REG_A8XX_VPC_PC_CNTL]);
                CHECK(!one.indexBytes || registers[REG_A8XX_PC_RESTART_INDEX] == (one.indexBytes == 2 ? 0xffff : ~0u));
                for (uint32_t n = 0; n < 3; n++) {
                    const bool own = layout.strides != layout.draw && n != 1;
                    CHECK(registers[REG_A6XX_VFD_VERTEX_BUFFER_STRIDE(n)] == (own ? strideOf(uint32_t(draw), n) : strides[n]));
                }
                if (!layout.vertexBuffers) continue;
                const uint64_t command = memory.address + sizeof layout + draw * layout.stride;
                CHECK(constant(4) == command + layout.fragmentTable && constant(6) == command + shader::DrawCommand::vertexTable);
                const uint64_t *table = reinterpret_cast<const uint64_t *>(fake::find(command)->memory + (constant(4) - fake::find(command)->iova));
                CHECK(!table[0] && table[2] == 0x123456789a00);
            }
        }
    }
    // The works alone, one behind the other, are what a mesh function leaves; a jump may also lead to none.
    fill(inheriting);
    constexpr size_t work = 4 * shader::DrawCommand::words;
    auto *jumps = static_cast<shader::Jump *>(scratch.contents);
    for (uint32_t i = 0; i < 4; i++)
        memcpy(static_cast<char *>(memory.contents) + 4096 + i * work, static_cast<char *>(memory.contents) + sizeof inheriting + (i + 1) * inheriting.stride, work);
    jumps[0] = shader::Jump::to(memory.address + 4096, 4 * shader::DrawCommand::words);
    for (uint32_t &word : jumps[1].words) word = shader::nothing;
    CHECK(pass([&](VkCommandBuffer buffer) { adreno::draw(buffer, {memory.address, inheriting.stride, 1, 4}); }) == pass([&](VkCommandBuffer buffer) {
        drawAt(buffer, scratch.address + sizeof(shader::Jump));
        drawAt(buffer, scratch.address);
    }));
    for (const Allocation &each : {memory, vertices, scratch, range}) free(device, each);
    vkDestroyPipeline(device->handle, pipeline, nullptr);
    destroy(target);
}

// More commands than one jump reaches. Those that draw, of so many vertices as they have numbers, lie where the jumps meet.
static void longRangesFromMemory(Queue *queue) {
    const Picture target = picture(64, 64);
    VkPipeline pipeline = graphics("fragment0");
    constexpr uint32_t count = 16384;
    const shader::Commands layout = shader::DrawCommand::layout(count, true, false, 31, 31, false, false);
    const uint32_t reached = (shader::Jump::most - 1) / (layout.stride / 4);
    CHECK(count > 2 * reached + 102);
    const Allocation memory = allocation(sizeof layout + size_t(count) * layout.stride, Storage::Shared, 256);
    const Allocation scratch = allocation(rangeScratchBytes(layout.stride, count)), range = allocation(8);
    clear(layout, memory.contents, memory.address);
    std::vector<uint32_t> drawing = {0, 1, 100};
    for (uint32_t start : {0u, 100u})
        for (uint32_t end : {reached, 2 * reached})
            for (uint32_t i = start + end - 1; i < start + end + 2; i++) drawing.push_back(i);
    drawing.push_back(count - 1);
    std::ranges::sort(drawing);
    char *const first = static_cast<char *>(memory.contents) + sizeof layout;
    for (uint32_t i : drawing) setDraw(layout, first + size_t(i) * layout.stride, {3, i + 1, 1, 0, 0});
    const uint32_t ranges[][2] = {{0, count}, {0, reached}, {0, reached - 1}, {100, reached + 1}, {100, 2 * reached}, {100, 2 * reached + 1},
                                  {count - 1, 1}, {count, 0}};
    for (const auto &some : ranges) {
        memcpy(range.contents, some, sizeof some);
        memset(scratch.contents, 0, scratch.bytes);
        VkCommandBuffer buffer = commands();
        beginPass(buffer, target, {{0, 0}, {64, 64}});
        draw(buffer, pipeline, {64, 64});
        adreno::draw(buffer, {memory.address, layout.stride, range.address, {scratch.contents, scratch.address}, count});
        vkCmdEndRendering(buffer);
        CHECK(run(queue, buffer));
        std::vector<uint32_t> wanted, seen;
        for (uint32_t i : drawing)
            if (i - some[0] < some[1]) wanted.push_back(i);
        for (const DrawSeen &each : drawsOf(fake::jobs.back()))
            if (each.packet[2] != 3) seen.push_back(each.packet[2] - 1);
        // Once in each pass over the draws.
        CHECK(wanted.empty() == seen.empty() && (wanted.empty() || seen.size() % wanted.size() == 0));
        for (size_t i = 0; i < seen.size(); i++) CHECK(seen[i] == wanted[i % wanted.size()]);
        recycle(device, buffer);
    }
    for (const Allocation &each : {memory, scratch, range}) free(device, each);
    vkDestroyPipeline(device->handle, pipeline, nullptr);
    destroy(target);
}

// Patches are drawn as the bound pipeline has them, of triangles or of quads, and with a pipeline of neither not at all.
static void patchesFromMemoryAreLikeOthers(Queue *queue) {
    const Picture target = picture(256, 256);
    const auto withPatches = [](const char *domain) {
        return graphics("fragment0", false, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, domain);
    };
    VkPipeline pipelines[] = {graphics("fragment0"), withPatches("triangles"), withPatches("quads")};
    const shader::Commands layout = shader::DrawCommand::layout(2, true, true, 0, 0, false, true);
    CHECK(layout.stride == 272 && layout.workWords == 66 && layout.patches);
    const Allocation memory = allocation(4096, Storage::Shared, 256), indices = allocation(256);
    const CommandDraw wanted[] = {{.count = 5, .instances = 2, .baseVertex = 7, .baseInstance = 3},
                                  {.count = 9, .instances = 1, .baseInstance = 1, .indexBytes = 4, .indices = indices.address + 64}};
    const shader::PatchConstants constants[] = {{0x123456780, 0, 24}, {0x223456780, 0x323456780, 0}};
    clear(layout, memory.contents, memory.address);
    for (uint32_t i = 0; i < 2; i++)
        setPatches(layout, static_cast<char *>(memory.contents) + sizeof layout + i * layout.stride, wanted[i], constants[i]);
    for (VkPipeline pipeline : pipelines) {
        const bool patched = pipeline != pipelines[0];
        const auto pass = [&](bool fromMemory) {
            VkCommandBuffer buffer = commands();
            beginPass(buffer, target, {{0, 0}, {256, 256}});
            draw(buffer, pipelines[0], {256, 256});
            vkCmdBindPipeline(buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            if (patched) vkCmdSetPrimitiveTopology(buffer, VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
            if (fromMemory) {
                expectPatches(buffer);
                adreno::draw(buffer, {memory.address, layout.stride, 0, 2});
            } else if (patched) {
                vkCmdDraw(buffer, wanted[0].count, wanted[0].instances, wanted[0].baseVertex, wanted[0].baseInstance);
                bindIndices(buffer, {wanted[1].indices, wanted[1].count * 4}, VK_INDEX_TYPE_UINT32);
                vkCmdDrawIndexed(buffer, wanted[1].count, wanted[1].instances, 0, 0, wanted[1].baseInstance);
            }
            draw(buffer, pipelines[0], {256, 256});
            vkCmdEndRendering(buffer);
            CHECK(run(queue, buffer));
            std::vector<DrawSeen> seen = drawsOf(fake::jobs.back());
            recycle(device, buffer);
            return seen;
        };
        const std::vector<DrawSeen> plain = pass(false), seen = pass(true);
        const size_t each = patched ? 4 : 2;
        CHECK(plain.size() == seen.size() && plain.size() % each == 0 && plain.size());
        for (size_t i = 0; i < seen.size(); i++) {
            const size_t n = i % each;
            CHECK(alike(plain[i], seen[i], n == 2, 5));
            CHECK(!((plain[i].packet[0] ^ seen[i].packet[0]) & CP_DRAW_INDX_OFFSET_0_PRIM_TYPE__MASK));
            if (!patched || !n || n == 3) continue;
            uint32_t given[sizeof(shader::PatchConstants) / 4], at = REG_A8XX_SP_SHARED_CONSTANT_GFX(shader::patchOffset / 4);
            for (uint32_t &word : given) word = seen[i].registers.at(at++);
            CHECK(!memcmp(given, &constants[n - 1], sizeof given));
        }
    }
    for (const Allocation &each : {memory, indices}) free(device, each);
    for (VkPipeline pipeline : pipelines) vkDestroyPipeline(device->handle, pipeline, nullptr);
    destroy(target);
}

// Commands bring pipelines, in any order and more than once, with one bound that is none of theirs; and the encoder's comes back after them.
static void commandsBringPipelines(Queue *queue) {
    const Picture target = picture(256, 256);
    VkPipeline pipelines[] = {graphics("fragment0"), graphics("fragment1", true), graphics("fetch")};
    // They take the place of what a draw emits for these two, the first of which only tessellation has.
    static_assert(TU_DYNAMIC_STATE_PATCH_CONTROL_POINTS == TU_DYNAMIC_STATE_COUNT - 2);
    static_assert(TU_DYNAMIC_STATE_A7XX_FRAGMENT_SHADING_RATE == TU_DYNAMIC_STATE_COUNT - 1);
    for (VkPipeline each : pipelines) CHECK(tu_pipeline_from_handle(each)->set_state_mask >> TU_DYNAMIC_STATE_A7XX_FRAGMENT_SHADING_RATE & 1);
    const uint32_t record[] = {1, 2, 3, 4, 5}, strides[2][3] = {{12, 99, 20}, {12, 16, 20}};            // of the first pipeline the second is open
    Allocation chosen[2];
    for (int i = 0; i < 2; i++) {
        const std::span<const uint32_t> vertexRecord = i ? record : std::span<const uint32_t>();
        CHECK(makeRenderPipeline(device, {pipelines[i], vertexRecord, record, strides[i], i ? 7u : 5u, false}, &chosen[i]));
    }

    const shader::Commands layout = shader::DrawCommand::layout(6, false, true, 0, 0, false, false);
    CHECK(layout.stride == 120 && !layout.work && layout.draw == 32 && layout.workWords == 28);
    const Allocation memory = allocation(4096, Storage::Shared, 256);
    clear(layout, memory.contents, memory.address);
    const int order[] = {1, 1, 0, 1, 0, 0};
    for (uint32_t i = 0; i < 6; i++) {
        void *command = static_cast<char *>(memory.contents) + sizeof layout + i * layout.stride;
        CHECK(!hasPipeline(layout, command));
        setPipeline(layout, command, *static_cast<const shader::RenderPipeline *>(chosen[order[i]].contents));
        CHECK(hasPipeline(layout, command));
        setDraw(layout, command, {3, 3, 1, 0, 0});
    }
    const auto draws = [&](uint32_t passes, auto body) {
        VkCommandBuffer buffer = commands();
        beginPass(buffer, target, {{0, 0}, {256, 256}});
        draw(buffer, pipelines[1], {256, 256});
        body(buffer);
        draw(buffer, pipelines[1], {256, 256});
        vkCmdEndRendering(buffer);
        CHECK(run(queue, buffer));
        std::vector<DrawSeen> seen = drawsOf(fake::jobs.back(), passes);
        recycle(device, buffer);
        return seen;
    };
    for (uint32_t passes : {CP_SET_DRAW_STATE__0_BINNING, CP_SET_DRAW_STATE__0_GMEM, CP_SET_DRAW_STATE__0_SYSMEM}) {
        std::vector<DrawSeen> plain = draws(passes, [&](VkCommandBuffer buffer) { for (int i : order) draw(buffer, pipelines[i], {256, 256}); });
        std::vector<DrawSeen> seen = draws(passes, [&](VkCommandBuffer buffer) {
            for (uint32_t first : {0, 2}) {
                vkCmdBindPipeline(buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines[2]);
                expectPipelines(buffer);
                adreno::draw(buffer, {memory.address, layout.stride, first, first ? 4u : 2u});
            }
        });
        CHECK(plain.size() == seen.size() && plain.size() % 8 == 0 && plain.size());
        for (size_t i = 0; i < seen.size(); i++) {
            const size_t at = i % 8;
            auto &registers = seen[i].registers, &others = plain[i].registers;
            if (at && at < 7) {
                const auto constant = [&](uint32_t n) { return registers[REG_A8XX_SP_SHARED_CONSTANT_GFX(n)] | uint64_t(registers[REG_A8XX_SP_SHARED_CONSTANT_GFX(n + 1)]) << 32; };
                const auto is = [&](uint64_t address, uint32_t words) { return !memcmp(fake::find(address)->memory + (address - fake::find(address)->iova), record, 4 * words); };
                CHECK(is(constant(0), order[at - 1] ? 5 : 0) && is(constant(2), 5));
                for (uint32_t n = 0; n < 3; n++) CHECK(registers[REG_A6XX_VFD_VERTEX_BUFFER_STRIDE(n)] == strides[1][n]);
            }
            for (auto *of : {&registers, &others}) {
                of->erase(REG_A8XX_SP_UPDATE_CNTL);
                for (uint32_t n = 0; n < 10; n++) of->erase(REG_A8XX_SP_SHARED_CONSTANT_GFX(n));
                for (uint32_t n = 0; n < 3; n++) of->erase(REG_A6XX_VFD_VERTEX_BUFFER_STRIDE(n));
            }
            for (const auto &[number, value] : registers)
                if (!others.contains(number) || others[number] != value) fprintf(stderr, "pass %#x, draw %zu: register %#x is %#x, not %#x\n", passes, i, number, value, others[number]);
            CHECK(registers == others);
        }
    }
    for (const Allocation &each : {chosen[0], chosen[1], memory}) free(device, each);
    for (VkPipeline pipeline : pipelines) vkDestroyPipeline(device->handle, pipeline, nullptr);
    destroy(target);
}

// Metal's five and OpenGL's two, one of which Vulkan has no name for.
static void primitivesAreTheHardwares(Queue *queue) {
    const Picture target = picture(64, 64);
    VkPipeline pipeline = graphics("fragment0");
    const VkPrimitiveTopology topologies[] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, lineLoop, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN};
    VkCommandBuffer buffer = commands();
    beginPass(buffer, target, {{0, 0}, {64, 64}});
    draw(buffer, pipeline, {64, 64});
    for (VkPrimitiveTopology topology : topologies) {
        vkCmdSetPrimitiveTopology(buffer, topology);
        vkCmdDraw(buffer, 6, 1, 0, 0);
    }
    vkCmdEndRendering(buffer);
    CHECK(run(queue, buffer));
    const std::vector<DrawSeen> draws = drawsOf(fake::jobs.back());
    CHECK(draws.size() >= 8 && draws.size() % 8 == 0);
    for (size_t i = 0; i < draws.size(); i++)
        if (i % 8) CHECK((draws[i].packet[0] & CP_DRAW_INDX_OFFSET_0_PRIM_TYPE__MASK) == (shader::DrawCommand::primitives >> 4 * (i % 8 - 1) & 15));
    recycle(device, buffer);
    vkDestroyPipeline(device->handle, pipeline, nullptr);
    destroy(target);
}

// An encoder's draws are recorded before the pass around them, and may still say which of its attachments their colours are.
static void aSecondaryMapsAttachments(Queue *queue) {
    const VkFormat formats[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};
    const Picture targets[] = {picture(64, 64, formats[0]), picture(64, 64, formats[1])};
    const VkCommandBufferInheritanceRenderingInfo inherited = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO, .colorAttachmentCount = 2, .pColorAttachmentFormats = formats,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .pNext = &inherited};
    VkPipeline pipeline = graphics("fetch");
    VkCommandBuffer child = begin(device, VK_COMMAND_BUFFER_LEVEL_SECONDARY, &inheritance), buffer = commands();
    const auto map = [&](uint32_t first, uint32_t second) {
        const uint32_t colors[] = {first, second};
        const VkRenderingAttachmentLocationInfo written = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO,
                                                           .colorAttachmentCount = 2, .pColorAttachmentLocations = colors};
        const VkRenderingInputAttachmentIndexInfo read = {.sType = VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO,
                                                          .colorAttachmentCount = 2, .pColorAttachmentInputIndices = colors};
        vkCmdSetRenderingAttachmentLocations(child, &written);
        vkCmdSetRenderingInputAttachmentIndices(child, &read);
    };
    draw(child, pipeline, {64, 64}, 0);
    map(VK_ATTACHMENT_UNUSED, 0);
    draw(child, pipeline, {64, 64}, 1);
    map(0, 1);
    draw(child, pipeline, {64, 64}, 2);
    CHECK(vkEndCommandBuffer(child) == VK_SUCCESS);

    VkRenderingAttachmentInfo colors[2];
    for (int i = 0; i < 2; i++)
        colors[i] = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = targets[i].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                     .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    const VkRenderingInfo info = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT,
                                  .renderArea = {{0, 0}, {64, 64}}, .layerCount = 1, .colorAttachmentCount = 2, .pColorAttachments = colors};
    vkCmdBeginRendering(buffer, &info);
    vkCmdExecuteCommands(buffer, 1, &child);
    vkCmdEndRendering(buffer);
    CHECK(run(queue, buffer));

    // The colour I that a draw writes, and the one it reads.
    using Registers = std::map<uint32_t, uint32_t>;
    const auto written = [](const Registers &registers, uint32_t i) {
        std::vector<uint32_t> values;
        for (uint32_t reg : {REG_A6XX_RB_MRT_BASE(i), REG_A6XX_RB_MRT_BASE(i) + 1, REG_A6XX_RB_MRT_BASE_GMEM(i), REG_A6XX_SP_PS_MRT_REG(i)})
            values.push_back(registers.at(reg));
        values.push_back(registers.at(REG_A6XX_RB_SRGB_CNTL) >> i & 1);
        values.push_back(registers.at(REG_A6XX_SP_SRGB_CNTL) >> i & 1);
        return values;
    };
    const auto read = [](const Registers &registers, uint32_t i) {
        const uint64_t table = registers.at(REG_A6XX_SP_PS_TEXMEMOBJ_BASE) | uint64_t(registers.at(REG_A6XX_SP_PS_TEXMEMOBJ_BASE + 1)) << 32;
        const fake::Bo *bo = fake::find(table);
        CHECK(bo);
        const uint32_t *words = reinterpret_cast<const uint32_t *>(bo->memory + (table - bo->iova)) + 2 * (i + 1) * FDL6_TEX_CONST_DWORDS;
        return std::vector<uint32_t>(words, words + FDL6_TEX_CONST_DWORDS);        // two for each attachment, after those of depth
    };
    const std::vector<DrawSeen> draws = drawsOf(fake::jobs.back());
    CHECK(draws.size() && draws.size() % 3 == 0);
    for (size_t i = 0; i < draws.size(); i += 3) {
        const Registers &plain = draws[i].registers, &mapped = draws[i + 1].registers, &again = draws[i + 2].registers;
        CHECK(written(plain, 0) != written(plain, 1) && read(plain, 0) != read(plain, 1));
        CHECK(written(mapped, 0) == written(plain, 1) && read(mapped, 0) == read(plain, 1));
        CHECK(!mapped.at(REG_A6XX_SP_PS_MRT_REG(1)));
        for (uint32_t color : {0, 1})
            CHECK(written(again, color) == written(plain, color) && read(again, color) == read(plain, color));
    }
    recycle(device, buffer);
    recycle(device, child);
    vkDestroyPipeline(device->handle, pipeline, nullptr);
    for (const Picture &target : targets)
        destroy(target);
}

// A draw that blends and writes depth needs what is behind it: draws after it may no longer reject early what those before it draw.
static void aBlendedDrawStopsOnlyWhatFollows(Queue *queue) {
    constexpr VkFormat D32 = VK_FORMAT_D32_SFLOAT, color = VK_FORMAT_B8G8R8A8_UNORM;
    constexpr VkExtent2D size = {1024, 1024};
    const Picture target = picture(size.width, size.height), behind = picture(size.width, size.height, D32);
    VkPipeline plain = graphics("fragment0", false, VK_SAMPLE_COUNT_1_BIT, D32), blended = graphics("fragment0", true, VK_SAMPLE_COUNT_1_BIT, D32);
    const VkCommandBufferInheritanceRenderingInfo inherited = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &color,
        .depthAttachmentFormat = D32, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .pNext = &inherited};
    VkCommandBuffer buffer = commands(), encoders[2];
    for (VkCommandBuffer &encoder : encoders) {
        encoder = begin(device, VK_COMMAND_BUFFER_LEVEL_SECONDARY, &inheritance);
        draw(encoder, plain, size);
        if (&encoder == encoders) draw(encoder, blended, size), draw(encoder, plain, size);
        CHECK(vkEndCommandBuffer(encoder) == VK_SUCCESS);
    }
    VkRenderingAttachmentInfo attachments[2];
    for (int i = 0; i < 2; i++)
        attachments[i] = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = (i ? behind : target).view,
                          .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    const VkRenderingInfo info = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT,
                                  .renderArea = {{0, 0}, size}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &attachments[0],
                                  .pDepthAttachment = &attachments[1]};
    vkCmdBeginRendering(buffer, &info);
    vkCmdExecuteCommands(buffer, 2, encoders);
    vkCmdEndRendering(buffer);
    CHECK(run(queue, buffer));

    struct Seen { bool feeds, stopped; };              // by its own state, and by a command since the draw before it
    std::vector<Seen> draws;
    bool stopped = false;
    Streams streams([&](const Packet &packet) {
        if (packet.opcode == CP_REG_RMW && (packet.payload[0] & CP_REG_RMW_0_DST_REG__MASK) == REG_A8XX_GRAS_SC_BIN_CNTL)
            stopped |= packet.payload[2] & A8XX_GRAS_SC_BIN_CNTL_FORCE_LRZ_WRITE_DIS;
        if (packet.opcode == CP_DRAW_INDX_OFFSET)
            draws.push_back({bool(packet.registers.at(REG_A8XX_GRAS_LRZ_CNTL) & A8XX_GRAS_LRZ_CNTL_LRZ_WRITE), std::exchange(stopped, false)});
    });
    streams.run(fake::jobs.back());
    CHECK(draws.size() && draws.size() % 4 == 0);
    for (size_t i = 0; i < draws.size(); i += 4) {
        CHECK(draws[i].feeds && !draws[i].stopped);
        for (size_t after : {1, 2}) CHECK(!draws[i + after].feeds && !draws[i + after].stopped);
        CHECK(draws[i + 3].stopped);
    }
    recycle(device, buffer);
    for (VkCommandBuffer encoder : encoders) recycle(device, encoder);
    for (VkPipeline pipeline : {plain, blended}) vkDestroyPipeline(device->handle, pipeline, nullptr);
    for (const Picture &each : {target, behind}) destroy(each);
}

// Whichever allocation the kernel refuses, the work it was for fails by itself, and nothing after that.
static void anyAllocationMayBeRefused(Queue *queue) {
    const Picture tiled = picture(3392, 2400, VK_FORMAT_B8G8R8A8_UNORM, true, VK_SAMPLE_COUNT_4_BIT), tuned = picture(1024, 1024);
    VkPipeline plain = graphics("fragment0", true), multisampled = graphics("fragment0", false, VK_SAMPLE_COUNT_4_BIT), kernel = compute("kernel");
    const VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    const VkCommandBufferInheritanceRenderingInfo inherited = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &format,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .pNext = &inherited};
    std::vector<VkCommandBuffer> used;                 // kept, so that each round needs memory of its own
    bool accepted = false;
    unsigned refused = 0;
    for (uint64_t room = 0; !accepted; room += 16384, refused += !accepted) {
        fake::budget = fake::liveBytes() + room;
        VkCommandBuffer child = begin(device, VK_COMMAND_BUFFER_LEVEL_SECONDARY, &inheritance), buffer = commands();
        for (uint32_t i = 0; i < 3; i++)
            draw(child, plain, {1024, 1024}, i);
        const bool drawn = vkEndCommandBuffer(child) == VK_SUCCESS;
        if (drawn) {
            beginPass(buffer, tuned, {{0, 0}, {1024, 1024}}, VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT);
            vkCmdExecuteCommands(buffer, 1, &child);
            vkCmdEndRendering(buffer);
        }
        beginPass(buffer, tiled, {{0, 0}, {3392, 2400}}, 0, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE);
        draw(buffer, multisampled, {3392, 2400});
        vkCmdEndRendering(buffer);
        vkCmdBindPipeline(buffer, VK_PIPELINE_BIND_POINT_COMPUTE, kernel);
        dispatch(buffer, {.threadsPerThreadgroup = {32, 1, 1}, .threadgroups = {1, 1, 1}});
        accepted = vkEndCommandBuffer(buffer) == VK_SUCCESS && drawn && submit(device, queue, {&buffer, 1}, {}, {}, {});
        used.insert(used.end(), {child, buffer});
    }
    CHECK(refused > 5 && look(fake::jobs.back()).draws >= 4);
    fake::budget = UINT64_MAX;
    for (VkCommandBuffer buffer : used)
        recycle(device, buffer);
    VkCommandBuffer again = commands();                // one of those that failed
    CHECK(run(queue, again));
    recycle(device, again);
    for (VkPipeline pipeline : {plain, multisampled, kernel})
        vkDestroyPipeline(device->handle, pipeline, nullptr);
    destroy(tiled);
    destroy(tuned);
}

static void memorylessPicturesTakeNoMemory(Queue *queue) {
    const Picture target = picture(1024, 1024, VK_FORMAT_B8G8R8A8_UNORM, true, VK_SAMPLE_COUNT_4_BIT);
    CHECK(fake::find(target.memory.address)->state == GpuBoEmpty && !target.memory.contents);
    VkPipeline pipeline = graphics("fragment0", false, VK_SAMPLE_COUNT_4_BIT);
    VkCommandBuffer buffer = commands();
    beginPass(buffer, target, {{0, 0}, {1024, 1024}}, 0, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE);
    draw(buffer, pipeline, {1024, 1024});
    vkCmdEndRendering(buffer);
    CHECK(run(queue, buffer));
    CHECK(look(fake::jobs.back()).tiles && fake::find(target.memory.address)->state == GpuBoEmpty);
    recycle(device, buffer);
    vkDestroyPipeline(device->handle, pipeline, nullptr);
    destroy(target);
    CHECK(!fake::find(target.memory.address));
}

static void memorylessMemoryGetsItsPagesOnce(Queue *queue) {
    // Two pictures in the same memory, each in a pass that stores it.
    const Picture first = picture(256, 256, VK_FORMAT_B8G8R8A8_UNORM, true);
    const Picture second = picture(256, 256, VK_FORMAT_B8G8R8A8_UNORM, true, VK_SAMPLE_COUNT_1_BIT, &first.memory);
    const unsigned before = fake::calls[GpuMethodBoState];
    for (const Picture &target : {first, second}) {
        VkCommandBuffer buffer = commands();
        beginPass(buffer, target, {{0, 0}, {256, 256}}, 0, VK_ATTACHMENT_LOAD_OP_CLEAR);
        vkCmdEndRendering(buffer);
        CHECK(run(queue, buffer));
        recycle(device, buffer);
        CHECK(fake::find(first.memory.address)->state == GpuBoKeep && fake::calls[GpuMethodBoState] == before + 1);
    }
    vkDestroyImageView(device->handle, second.view, nullptr);
    vkDestroyImage(device->handle, second.image, nullptr);
    destroy(first);
}

// What a pass drew can be read back as a texture, anywhere in it, only outside of tile memory. A barrier in front of the fragment
// functions alone does not tell; one in front of the vertex functions too does, see textureBarrier.
static void aBarrierForVertexFunctionsLeavesTileMemory(Queue *queue) {
    const Picture target = picture(1024, 1024, VK_FORMAT_B8G8R8A8_UNORM, true, VK_SAMPLE_COUNT_4_BIT);
    VkPipeline pipeline = graphics("fragment0", false, VK_SAMPLE_COUNT_4_BIT);
    auto tiles = [&](VkPipelineStageFlags2 readers) {
        VkCommandBuffer buffer = commands();
        beginPass(buffer, target, {{0, 0}, {1024, 1024}}, 0, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE);
        draw(buffer, pipeline, {1024, 1024});
        const VkMemoryBarrier2 written = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, .dstStageMask = readers, .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT};
        const VkDependencyInfo barrier = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
                                          .memoryBarrierCount = 1, .pMemoryBarriers = &written};
        vkCmdPipelineBarrier2(buffer, &barrier);
        draw(buffer, pipeline, {1024, 1024});
        vkCmdEndRendering(buffer);
        CHECK(run(queue, buffer));
        recycle(device, buffer);
        return look(fake::jobs.back()).tiles;
    };
    CHECK(tiles(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT));
    CHECK(!tiles(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_PRE_RASTERIZATION_SHADERS_BIT));
    vkDestroyPipeline(device->handle, pipeline, nullptr);
    destroy(target);
}

static void onlyTilesOfTheRenderAreaAreDrawn(Queue *queue) {
    const Picture target = picture(3392, 2400, VK_FORMAT_B8G8R8A8_UNORM, true, VK_SAMPLE_COUNT_4_BIT);
    VkPipeline pipeline = graphics("fragment0", false, VK_SAMPLE_COUNT_4_BIT);
    auto tiles = [&](VkRect2D area) {
        VkCommandBuffer buffer = commands();
        beginPass(buffer, target, area, 0, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE);
        draw(buffer, pipeline, {3392, 2400});
        vkCmdEndRendering(buffer);
        CHECK(run(queue, buffer));
        recycle(device, buffer);
        return look(fake::jobs.back()).tiles;
    };
    const unsigned all = tiles({{0, 0}, {3392, 2400}}), corner = tiles({{3000, 2000}, {100, 100}});
    CHECK(all > 2 && corner && corner <= all / 2);
    vkDestroyPipeline(device->handle, pipeline, nullptr);
    destroy(target);
}

// ---- depth and stencil

// Both of them, in one picture or in two, and a letter for the plane of each.
struct DepthStencil {
    struct Plane {
        char letter;
        uint64_t first, bytes;
    };
    Picture depth, stencil;                            // the same one for a format that has both
    VkFormat formats[2];                               // VK_FORMAT_UNDEFINED: not there
    std::vector<Plane> planes;
};

static DepthStencil depthStencil(VkExtent2D size, VkFormat depth, VkFormat stencil, VkSampleCountFlagBits samples, const char *letters) {
    DepthStencil made = {.formats = {depth, stencil}};
    if (depth) made.depth = picture(size.width, size.height, depth, false, samples);
    if (stencil) made.stencil = depth == stencil ? made.depth : picture(size.width, size.height, stencil, false, samples);
    const auto name = [&](char letter, const Picture &of, VkImageAspectFlags aspect) {
        if (!of.image) return;
        const VkImageSubresource subresource = {.aspectMask = aspect};
        VkSubresourceLayout layout;
        vkGetImageSubresourceLayout(device->handle, of.image, &subresource, &layout);
        made.planes.push_back({letter, of.memory.address + layout.offset, layout.size});
    };
    name(letters[0], made.depth, VK_IMAGE_ASPECT_DEPTH_BIT);
    name(letters[1], made.stencil, VK_IMAGE_ASPECT_STENCIL_BIT);
    return made;
}

static void destroy(const DepthStencil &both) {
    if (both.formats[0]) destroy(both.depth);
    if (both.formats[1] && both.formats[1] != both.formats[0]) destroy(both.stencil);
}

struct Actions {
    VkAttachmentLoadOp load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    VkAttachmentStoreOp store = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    bool resolves = false;
};

// Everything that moves depth or stencil in a pass with one draw, a line for each and in order. An address is the letter of the plane it is in
// and how far, an offset in tile memory follows an @, and the numbers are what else tells the GPU how to go about it.
static std::string moves(Queue *queue, VkPipeline pipeline, const DepthStencil &target, const DepthStencil &resolved, VkExtent2D size,
                         VkSampleCountFlagBits samples, Actions depth, Actions stencil) {
    const auto attachment = [](const Picture &picture, const Picture &target, Actions actions, VkClearDepthStencilValue clear) {
        VkRenderingAttachmentInfo info = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = picture.view,
                                          .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = actions.load, .storeOp = actions.store,
                                          .clearValue = {.depthStencil = clear}};
        if (actions.resolves) {
            info.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            info.resolveImageView = target.view;
            info.resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL;
        }
        return info;
    };
    const VkCommandBufferInheritanceRenderingInfo inherited = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO, .depthAttachmentFormat = target.formats[0],
        .stencilAttachmentFormat = target.formats[1], .rasterizationSamples = samples};
    const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .pNext = &inherited};
    VkCommandBuffer child = begin(device, VK_COMMAND_BUFFER_LEVEL_SECONDARY, &inheritance);
    draw(child, pipeline, size);
    CHECK(vkEndCommandBuffer(child) == VK_SUCCESS);

    const VkRenderingAttachmentInfo infos[] = {attachment(target.depth, resolved.depth, depth, {.depth = 0.75f}),
                                               attachment(target.stencil, resolved.stencil, stencil, {.stencil = 5})};
    const VkRenderingInfo info = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT,
                                  .renderArea = {{0, 0}, size}, .layerCount = 1, .pDepthAttachment = target.formats[0] ? &infos[0] : nullptr,
                                  .pStencilAttachment = target.formats[1] ? &infos[1] : nullptr};
    VkCommandBuffer buffer = commands();
    vkCmdBeginRendering(buffer, &info);
    vkCmdExecuteCommands(buffer, 1, &child);
    vkCmdEndRendering(buffer);
    CHECK(run(queue, buffer));

    std::string seen;
    Streams streams([&](const Packet &packet) {
        const auto word = [&](uint32_t reg) { return packet.registers.count(reg) ? packet.registers.at(reg) : 0; };
        const auto line = [&](const char *what, std::initializer_list<uint32_t> registers, uint32_t address, uint32_t tileMemory = 0) {
            seen += what;
            for (uint32_t reg : registers) seen += " " + std::to_string(word(reg));
            if (tileMemory) seen += " @" + std::to_string(word(tileMemory));
            const uint64_t at = word(address) | uint64_t(word(address + 1)) << 32;
            for (const auto &planes : {target.planes, resolved.planes})
                for (const auto &[letter, first, bytes] : planes)
                    if (address && at >= first && at < first + bytes) seen += std::string(" ") + letter + "+" + std::to_string(at - first);
            seen += "\n";
        };
        if (packet.opcode == CP_DRAW_INDX_OFFSET || packet.opcode == CP_DRAW_AUTO) {
            line("draw", {REG_A6XX_RB_DEPTH_CNTL, REG_A6XX_RB_STENCIL_CNTL, REG_A6XX_RB_DEPTH_PLANE_CNTL, REG_A8XX_GRAS_LRZ_CNTL}, 0);
            line("depth", {REG_A7XX_RB_DEPTH_BUFFER_INFO, REG_A6XX_RB_DEPTH_BUFFER_PITCH}, REG_A6XX_RB_DEPTH_BUFFER_BASE,
                 REG_A6XX_RB_DEPTH_GMEM_BASE);
            line("stencil", {REG_A7XX_RB_STENCIL_BUFFER_INFO, REG_A6XX_RB_STENCIL_BUFFER_PITCH}, REG_A6XX_RB_STENCIL_BUFFER_BASE,
                 REG_A6XX_RB_STENCIL_GMEM_BASE);
            line("color", {REG_A6XX_RB_MRT(0) + 2, REG_A6XX_RB_MRT_PITCH(0)}, REG_A6XX_RB_MRT_BASE(0));      // to clear or to copy
        } else if (packet.opcode == CP_EVENT_WRITE7 && (packet.payload[0] & CP_EVENT_WRITE7_0_EVENT__MASK) == CCU_RESOLVE) {
            const uint32_t type = word(REG_A6XX_RB_RESOLVE_OPERATION) & A6XX_RB_RESOLVE_OPERATION_TYPE__MASK;
            const bool clears = type == BLIT_EVENT_CLEAR || type == BLIT_EVENT_STORE_AND_CLEAR;
            line("tile memory", {REG_A6XX_RB_RESOLVE_OPERATION, clears ? REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW0 : 0,
                                 REG_A6XX_RB_RESOLVE_GMEM_BUFFER_INFO, REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO,
                                 REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_PITCH},
                 REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_BASE, REG_A6XX_RB_RESOLVE_GMEM_BUFFER_BASE);
        } else if (packet.opcode == CP_BLIT) {
            line("from", {REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO, REG_A7XX_TPL1_A2D_SRC_TEXTURE_PITCH}, REG_A8XX_TPL1_A2D_SRC_TEXTURE_BASE);
            const bool clears = word(REG_A6XX_RB_A2D_BLT_CNTL) & A6XX_RB_A2D_BLT_CNTL_SOLID_COLOR;
            line("to", {REG_A6XX_RB_A2D_DEST_BUFFER_INFO, REG_A6XX_RB_A2D_DEST_BUFFER_PITCH, clears ? REG_A6XX_RB_A2D_CLEAR_COLOR_DW0 : 0},
                 REG_A6XX_RB_A2D_DEST_BUFFER_BASE);
        }
    });
    streams.run(fake::jobs.back());
    recycle(device, buffer);
    recycle(device, child);
    return seen;
}

// The different lines about a plane, wherever in tile memory it is.
static std::set<std::string> about(char letter, const std::string &seen) {
    std::set<std::string> found;
    std::istringstream lines(seen);
    for (std::string line; std::getline(lines, line);)
        if (line.find(std::string(" ") + letter + "+") != std::string::npos) found.insert(std::regex_replace(line, std::regex(" @[0-9]+"), ""));
    return found;
}

constexpr uint64_t tileMemory = TU_DEBUG_GMEM, exactly = TU_DEBUG_GMEM | TU_DEBUG_UNALIGNED_STORE, noTileMemory = TU_DEBUG_SYSMEM;

// The commands for two pictures are those for one that has both, but for the addresses.
static void depthAndStencilMayBeTwoPictures(Queue *queue) {
    constexpr VkFormat D32 = VK_FORMAT_D32_SFLOAT, S8 = VK_FORMAT_S8_UINT, D32S8 = VK_FORMAT_D32_SFLOAT_S8_UINT;
    constexpr VkExtent2D size = {1000, 700};
    const VkAttachmentLoadOp loads[] = {VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_DONT_CARE};
    const VkAttachmentStoreOp stores[] = {VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_STORE_OP_DONT_CARE};
    for (const VkSampleCountFlagBits samples : {VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT}) {
        VkPipeline draws = graphics("fragment0", false, samples, D32S8, D32S8), drawsToTwo = graphics("fragment0", false, samples, D32, S8);
        const DepthStencil one = depthStencil(size, D32S8, D32S8, samples, "ds"), two = depthStencil(size, D32, S8, samples, "ds");
        const DepthStencil other = depthStencil(size, D32S8, D32S8, samples, "xs");
        DepthStencil mixed = one;                      // the depth of one and the stencil of the other
        mixed.stencil = other.stencil;
        mixed.planes[1] = other.planes[1];
        const DepthStencil resolvedOne = depthStencil(size, D32S8, D32S8, VK_SAMPLE_COUNT_1_BIT, "DS");
        const DepthStencil resolvedTwo = depthStencil(size, D32, S8, VK_SAMPLE_COUNT_1_BIT, "DS");
        for (const uint64_t mode : {tileMemory, exactly, noTileMemory})
            for (unsigned each = 0; each < 36 * (samples > 1 ? 4 : 1); each++) {
                const Actions depth = {loads[each % 3], stores[each / 3 % 2], each / 36 % 2 == 1};
                const Actions stencil = {loads[each / 6 % 3], stores[each / 18 % 2], each / 72 == 1};
                tu_env.debug = mode;
                const std::string expected = moves(queue, draws, one, resolvedOne, size, samples, depth, stencil);
                CHECK(!about('d', expected).empty() && !about('s', expected).empty());
                CHECK(about('D', expected).empty() != depth.resolves && about('S', expected).empty() != stencil.resolves);
                CHECK(moves(queue, drawsToTwo, two, resolvedTwo, size, samples, depth, stencil) == expected);
                CHECK(moves(queue, draws, mixed, resolvedTwo, size, samples, depth, stencil) == expected);
            }
        for (const DepthStencil &each : {one, two, other, resolvedOne, resolvedTwo}) destroy(each);
        vkDestroyPipeline(device->handle, draws, nullptr);
        vkDestroyPipeline(device->handle, drawsToTwo, nullptr);
    }
    tu_env.debug = 0;
}

// The edge of the smaller one is not that of the other, where a move of whole blocks would go too far.
static void aLargerStencilKeepsItsEdges(Queue *queue) {
    constexpr VkFormat D32 = VK_FORMAT_D32_SFLOAT, S8 = VK_FORMAT_S8_UINT;
    constexpr VkExtent2D size = {1000, 700};
    VkPipeline draws = graphics("fragment0", false, VK_SAMPLE_COUNT_1_BIT, D32, S8);
    const Actions stored = {VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE};
    tu_env.debug = tileMemory;
    for (const bool larger : {false, true}) {
        DepthStencil target = depthStencil(size, D32, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT, "ds");
        const DepthStencil stencil = depthStencil(larger ? VkExtent2D{1024, 1024} : size, VK_FORMAT_UNDEFINED, S8, VK_SAMPLE_COUNT_1_BIT, "ds");
        target.stencil = stencil.stencil;
        target.formats[1] = S8;
        target.planes.push_back(stencil.planes[0]);
        bool blocks = false;
        for (const std::string &line : about('s', moves(queue, draws, target, {}, size, VK_SAMPLE_COUNT_1_BIT, stored, stored)))
            blocks |= line.starts_with("tile memory");
        CHECK(blocks == !larger);
        destroy(target);
    }
    tu_env.debug = 0;
    vkDestroyPipeline(device->handle, draws, nullptr);
}

static void memorylessStencilTakesNoMemory(Queue *queue) {
    constexpr VkFormat D32 = VK_FORMAT_D32_SFLOAT, S8 = VK_FORMAT_S8_UINT;
    VkPipeline draws = graphics("fragment0", false, VK_SAMPLE_COUNT_4_BIT, D32, S8);
    const Actions cleared = {VK_ATTACHMENT_LOAD_OP_CLEAR};
    DepthStencil target = {.formats = {D32, S8}};
    target.depth = picture(1024, 1024, D32, true, VK_SAMPLE_COUNT_4_BIT);
    target.stencil = picture(1024, 1024, S8, true, VK_SAMPLE_COUNT_4_BIT);
    for (const bool tiles : {true, false}) {
        tu_env.debug = tiles ? tileMemory : noTileMemory;
        moves(queue, draws, target, {}, {1024, 1024}, VK_SAMPLE_COUNT_4_BIT, cleared, cleared);
        CHECK(fake::find(target.stencil.memory.address)->state == (tiles ? GpuBoEmpty : GpuBoKeep));
    }
    CHECK(fake::find(target.depth.memory.address)->state == GpuBoKeep);
    tu_env.debug = 0;
    destroy(target);
    vkDestroyPipeline(device->handle, draws, nullptr);
}

// ---- memory by page

static const fake::Bo *kernels(const Allocation &a) { return fake::byHandle(tu_darwin_handle(tu_device_memory_from_handle(a.memory)->bo)); }

static void addressesGetMemoryPageByPage(Queue *queue) {
    const uint64_t before = fake::liveBytes();
    const Allocation sparse = allocation(64 << 20, Storage::Sparse), small = allocation(3 * pageBytes, Storage::Private, pageBytes),
                     large = allocation(8 << 20, Storage::Private);
    CHECK(sparse.address && !sparse.contents && !sparse.offset && sparse.bytes == 64 << 20);
    CHECK(fake::liveBytes() <= before + (64 << 20) && fake::liveBytes() >= before + (8 << 20));
    const auto &bound = kernels(sparse)->bound;
    const auto memoryOf = [](const Allocation &a, uint32_t page) { return kernels(a)->memory + a.offset + page * pageBytes; };

    fake::finishAtOnce(false);
    const size_t job = fake::jobs.size();
    const uint64_t first = bindPages(device, queue, sparse, &small, {{9, 2}, {4, 0}, {5, 1}});
    CHECK(first && fake::jobs.size() == job + 1 && fake::jobs[job].ranges.size() == 2 && fake::jobs[job].ranges[0].pages == 2 && bound.empty());
    CHECK(bindPages(device, queue, sparse, nullptr, {{5, 0}}) == first + 1);
    fake::finish(1);
    CHECK(bound.size() == 3 && bound.at(4) == memoryOf(small, 0) && bound.at(5) == memoryOf(small, 1) && bound.at(9) == memoryOf(small, 2));
    fake::finish(1);
    CHECK(bound.size() == 2 && !bound.count(5));
    fake::finishAtOnce(true);

    std::vector<PageBinding> scattered;                // more than a message holds
    for (uint32_t i = 0; i < 1000; i++)
        scattered.push_back({16000 - 3 * i, i});
    const size_t jobs = fake::jobs.size();
    CHECK(bindPages(device, queue, sparse, &large, scattered) && fake::jobs.size() == jobs + 3 && bound.size() == 1002);
    for (const PageBinding &each : scattered)
        CHECK(bound.at(each.page) == memoryOf(large, each.memory));
    CHECK(bindPages(device, queue, sparse, nullptr, scattered) && bound.size() == 2);

    fake::refuseSubmit = true;
    CHECK(!bindPages(device, queue, sparse, &large, {{0, 0}}));
    fake::refuseSubmit = false;
    for (const Allocation &each : {sparse, small, large})
        free(device, each);
}

static VkImage sparseImage(VkFormat format, VkExtent3D size, uint32_t levels, uint32_t layers, VkSampleCountFlagBits samples) {
    const bool depth = aspects(format) != VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT,
        .imageType = size.depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, .format = format, .extent = size, .mipLevels = levels,
        .arrayLayers = layers, .samples = samples, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : 0u)};
    VkImage image;
    CHECK(vkCreateImage(device->handle, &info, nullptr, &image) == VK_SUCCESS);
    return image;
}

// Against Mesa's copies by the CPU, which know where the hardware looks for each texel.
static void tilesHaveTheirTexels(const fdl_layout &layout, Tile where, uint32_t tileBytes, const std::vector<PageBinding> &pages) {
    static const std::vector<char> ones(pageBytes, char(0xff));
    static std::vector<char> image;
    const uint32_t bytes = layout.slices[where.level].size0, start = fdl_surface_offset(&layout, where.level, where.slice) / pageBytes;
    if (image.size() < bytes)
        image.resize(bytes);
    uint32_t width, height;
    fdl6_get_ubwc_macrotile_size(&layout, &width, &height);
    const TileShape tile = tileShape(layout.cpp, tileBytes);
    for (const PageBinding &each : pages) {
        const uint32_t across = tile.width / width, left = where.x * tile.width + each.memory % across * width,
                       top = where.y * tile.height + each.memory / across * height;
        fdl6_memcpy_linear_to_tiled(left, top, width, height, image.data(), ones.data(), &layout, where.level, width * layout.cpp,
                                    &state(device).tu->physical_device->ubwc_config);
        char *page = image.data() + uint64_t(each.page - start) * pageBytes;
        CHECK(page + pageBytes <= image.data() + bytes && !memcmp(page, ones.data(), pageBytes));
        memset(page, 0, pageBytes);
    }
}

static void tilesAreWhereTheHardwareLooks() {
    const struct { VkFormat format; VkSampleCountFlagBits samples; bool copied; } formats[] = {
        {VK_FORMAT_R8_UNORM, VK_SAMPLE_COUNT_1_BIT, true},       {VK_FORMAT_R16_UNORM, VK_SAMPLE_COUNT_1_BIT, true},
        {VK_FORMAT_R8G8_UNORM, VK_SAMPLE_COUNT_1_BIT, false},    {VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, true},
        {VK_FORMAT_R16G16B16A16_UINT, VK_SAMPLE_COUNT_1_BIT, true}, {VK_FORMAT_R32G32B32A32_SFLOAT, VK_SAMPLE_COUNT_1_BIT, true},
        {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_SAMPLE_COUNT_1_BIT, true}, {VK_FORMAT_ASTC_6x5_UNORM_BLOCK, VK_SAMPLE_COUNT_1_BIT, true},
        {VK_FORMAT_D32_SFLOAT, VK_SAMPLE_COUNT_1_BIT, true},     {VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_4_BIT, false}};
    const VkExtent3D sizes[] = {{1000, 777, 1}, {4096, 4096, 1}, {600, 520, 9}, {90, 1500, 1}, {40, 30, 1}};
    for (const auto &[format, samples, copied] : formats)
        for (const VkExtent3D &size : sizes) {
            if (size.depth > 1 && (samples > 1 || format == VK_FORMAT_D32_SFLOAT))
                continue;
            const uint32_t layers = size.depth > 1 ? 1 : 2, levels = samples > 1 ? 1 : util_logbase2(std::max(size.width, size.height)) + 1;
            const VkImage image = sparseImage(format, size, levels, layers, samples);
            const fdl_layout &layout = tu_image_from_handle(image)->layout[0];
            CHECK(!tu_image_from_handle(image)->lrz_layout.lrz_total_size && !layout.ubwc);
            for (const uint32_t tileBytes : {16384, 65536, 262144}) {
                const TileShape tile = tileShape(layout.cpp, tileBytes);
                CHECK(tile.width * tile.height * layout.cpp == tileBytes && (tile.width == tile.height || tile.width == 2 * tile.height));
                const Tail tail = tailOf(image, tileBytes);
                std::vector<bool> taken(tu_image_from_handle(image)->total_size / pageBytes);
                const auto tilePages = [&](Tile where) {
                    std::vector<PageBinding> pages;
                    addPages(device, image, tileBytes, where, 0, &pages);
                    for (const PageBinding &each : pages) {
                        CHECK(each.page < taken.size() && !taken[each.page] && each.memory < tileBytes / pageBytes);
                        taken[each.page] = true;
                    }
                    return pages;
                };
                for (uint32_t level = 0; level < std::min(tail.firstLevel, levels); level++) {
                    const uint32_t columns = util_format_get_nblocksx(layout.format, u_minify(size.width, level)),
                                   rows = util_format_get_nblocksy(layout.format, u_minify(size.height, level));
                    CHECK(columns >= tile.width && rows >= tile.height);
                    for (uint32_t slice = 0; slice < (size.depth > 1 ? u_minify(size.depth, level) : layers); slice++)
                        for (uint32_t y = 0; y * tile.height < rows; y++)
                            for (uint32_t x = 0; x * tile.width < columns; x++) {
                                const std::vector<PageBinding> pages = tilePages({level, slice, x, y});
                                const bool whole = (x + 1) * tile.width <= columns && (y + 1) * tile.height <= rows;
                                CHECK(whole ? pages.size() == tileBytes / pageBytes : !pages.empty());
                                if (copied && slice)
                                    tilesHaveTheirTexels(layout, {level, slice, x, y}, tileBytes, pages);
                            }
                }
                CHECK((tail.firstLevel == levels) == !tail.tiles);
                for (uint32_t slice = 0; tail.tiles && slice < layers; slice++) {
                    for (uint32_t x = 0; x < tail.tiles; x++)
                        CHECK(!tilePages({tail.firstLevel, slice, x, 0}).empty());
                    for (uint32_t level = tail.firstLevel; level < levels; level++) {
                        const uint64_t bytes = uint64_t(layout.slices[level].size0) * (size.depth > 1 ? u_minify(size.depth, level) : 1);
                        const uint64_t from = fdl_surface_offset(&layout, level, slice);
                        for (uint64_t page = from / pageBytes; page * pageBytes < from + bytes; page++)
                            CHECK(taken[page]);
                    }
                }
            }
            vkDestroyImage(device->handle, image, nullptr);
        }
}

// A picture of WIDTH x HEIGHT in the compression that the display reads too, as Texture.mm makes them: over a surface when LAYOUT places it
// there.
static VkImage compressedImage(uint32_t width, uint32_t height, const VkSubresourceLayout *layout) {
    const VkImageDrmFormatModifierExplicitCreateInfoEXT placed = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, .drmFormatModifier = 5ull << 56 | 1,
        .drmFormatModifierPlaneCount = 1, .pPlaneLayouts = layout};
    const VkFormat twins[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};
    const VkImageFormatListCreateInfo list = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, .pNext = layout ? &placed : nullptr,
                                              .viewFormatCount = 2, .pViewFormats = twins};
    const VkImageCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &list, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
        .imageType = VK_IMAGE_TYPE_2D, .format = twins[0], .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = layout ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VkImage image;
    CHECK(vkCreateImage(device->handle, &info, nullptr, &image) == VK_SUCCESS);
    return image;
}

static SurfacePixels compressedPixels(uint64_t offset, uint32_t width, uint32_t height, uint64_t surfaceBytes) {
    const SurfacePixels pixels = surfacePixels({.offset = offset, .width = width, .height = height, .bytesPerElement = 1024, .elementPixels = 256,
                                                .compressionType = SurfaceCompressionUniversal, .planes = 1, .surfaceBytes = surfaceBytes});
    CHECK(pixels.flagsBytesPerRow);
    return pixels;
}

static void aCompressedSurfaceIsDrawnAsTheDisplayReadsIt(Queue *queue) {
    // gop-shot lays the display's bytes under a private texture of its size.
    VkMemoryRequirements needs;
    const VkImage screen = compressedImage(3392, 2400, nullptr);
    vkGetImageMemoryRequirements(device->handle, screen, &needs);
    vkDestroyImage(device->handle, screen, nullptr);
    CHECK(needs.size == 32718848 && needs.size == compressedPixels(0, 3392, 2400, needs.size).flagsBytes + 13568ull * 2400);

    constexpr uint32_t width = 330, height = 201;
    Allocation surface;
    CHECK(!importSurface(device, 42, &surface));
    const SurfacePixels pixels = compressedPixels(8192, width, height, surface.bytes);
    const VkSubresourceLayout layout = {.offset = pixels.offset - pixels.flagsBytes, .rowPitch = pixels.bytesPerRow};
    Picture target = {.image = compressedImage(width, height, &layout), .memory = surface};
    CHECK(vkBindImageMemory(device->handle, target.image, surface.memory, 0) == VK_SUCCESS);

    VkPipeline pipeline = graphics("fragment0");
    for (const VkFormat format : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB}) {
        const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = target.image,
                                            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
                                            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        CHECK(vkCreateImageView(device->handle, &view, nullptr, &target.view) == VK_SUCCESS);
        VkCommandBuffer buffer = commands();
        beginPass(buffer, target, {{0, 0}, {width, height}});
        draw(buffer, pipeline, {width, height});
        vkCmdEndRendering(buffer);
        CHECK(run(queue, buffer));
        bool drawn = false;
        Streams streams([&](const Packet &packet) {
            if (packet.opcode != CP_DRAW_INDX_OFFSET && packet.opcode != CP_DRAW_AUTO) return;
            const auto word = [&](uint32_t reg) { return uint64_t(packet.registers.count(reg) ? packet.registers.at(reg) : 0); };
            const auto address = [&](uint32_t reg) { return word(reg) | word(reg + 1) << 32; };
            const uint32_t info = word(REG_A6XX_RB_MRT(0) + 2), pitches = word(REG_A6XX_RB_COLOR_FLAG_BUFFER_PITCH(0));
            CHECK((info & A7XX_RB_MRT_BUF_INFO_COLOR_FORMAT__MASK) >> A7XX_RB_MRT_BUF_INFO_COLOR_FORMAT__SHIFT == FMT6_8_8_8_8_UNORM);
            CHECK((info & A7XX_RB_MRT_BUF_INFO_COLOR_SWAP__MASK) >> A7XX_RB_MRT_BUF_INFO_COLOR_SWAP__SHIFT == WZYX);     // R, G, B, A
            CHECK((info & (A7XX_RB_MRT_BUF_INFO_LOSSLESSCOMPEN | A7XX_RB_MRT_BUF_INFO_MUTABLEEN)) == A7XX_RB_MRT_BUF_INFO_LOSSLESSCOMPEN);
            CHECK(address(REG_A6XX_RB_MRT_BASE(0)) == surface.address + pixels.offset);
            CHECK(address(REG_A6XX_RB_COLOR_FLAG_BUFFER_ADDR(0)) == surface.address + pixels.offset - pixels.flagsBytes);
            CHECK(word(REG_A6XX_RB_MRT_PITCH(0)) << 6 == pixels.bytesPerRow);
            CHECK((pitches & A6XX_RB_COLOR_FLAG_BUFFER_PITCH_PITCH__MASK) << 6 == pixels.flagsBytesPerRow);
            drawn = true;
        });
        streams.run(fake::jobs.back());
        CHECK(drawn);
        recycle(device, buffer);
        vkDestroyImageView(device->handle, target.view, nullptr);
    }
    vkDestroyPipeline(device->handle, pipeline, nullptr);
    vkDestroyImage(device->handle, target.image, nullptr);
    free(device, surface);
}

// ---- dispatching

struct Launch {
    std::map<uint32_t, uint32_t> registers;
    std::vector<uint32_t> payload;
    uint32_t opcode;
};

static Launch launch(Queue *queue, VkPipeline pipeline, const Dispatch &work) {
    VkCommandBuffer buffer = commands();
    vkCmdBindPipeline(buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    dispatch(buffer, work);
    CHECK(run(queue, buffer));
    Launch seen = {};
    Streams streams([&](const Packet &packet) {
        if (packet.opcode == CP_EXEC_CS || packet.opcode == CP_EXEC_CS_INDIRECT)
            seen = {packet.registers, packet.payload, packet.opcode};
    });
    streams.run(fake::jobs.back());
    recycle(device, buffer);
    CHECK(seen.opcode);
    return seen;
}

static uint32_t field(uint32_t value, unsigned low, unsigned bits) { return value >> low & ((1u << bits) - 1); }

// A dispatch in a pass goes to every tile of it once, whether the hardware renders all at a time or some, and finds the attachment where the
// draws beside it do. Those are over before it reads, and wait until it has written.
static void aTileFunctionRunsForEveryTile(Queue *queue) {
    constexpr VkExtent2D size = {2000, 1900}, tile = {32, 32};         // more than fits into tile memory
    const Picture target = picture(size.width, size.height);
    VkPipeline draws = graphics("fragment0"), halves = compute("tile");
    const Allocation memory = allocation(sizeof(shader::Tiles));
    const VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    const VkCommandBufferInheritanceRenderingInfo inherited = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &format,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .pNext = &inherited};
    for (const uint64_t mode : {tileMemory, noTileMemory}) {
        tu_env.debug = mode;
        VkCommandBuffer child = begin(device, VK_COMMAND_BUFFER_LEVEL_SECONDARY, &inheritance), buffer = commands();
        draw(child, draws, size);
        vkCmdBindPipeline(child, VK_PIPELINE_BIND_POINT_COMPUTE, halves);
        vkCmdPushConstants(child, device->layout, VK_SHADER_STAGE_ALL, 0, sizeof memory.address, &memory.address);
        dispatchTiles(child, memory.address, {tile.width, tile.height}, 0);
        draw(child, draws, size, 1);
        CHECK(vkEndCommandBuffer(child) == VK_SUCCESS);
        expectTileFunctions(buffer, {&memory.address, 1}, tile);
        beginPass(buffer, target, {{0, 0}, size}, VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT);
        vkCmdExecuteCommands(buffer, 1, &child);
        vkCmdEndRendering(buffer);
        CHECK(run(queue, buffer));

        constexpr uint32_t across = DIV_ROUND_UP(size.width, tile.width), down = DIV_ROUND_UP(size.height, tile.height);
        std::vector<int> reached(across * down);
        unsigned dispatches = 0, drawn = 0, condition = 0;
        bool flushed = false, waited = false, dispatched = false;
        Streams streams([&](const Packet &packet) {
            const auto &p = packet.payload;
            const auto word = [&](uint32_t reg) { return packet.registers.at(reg); };
            if (packet.opcode == CP_COND_REG_EXEC) condition = p[0];
            if (packet.opcode == CP_EVENT_WRITE7 && (p[0] & CP_EVENT_WRITE7_0_EVENT__MASK) == CCU_CLEAN_COLOR) flushed = true, waited = false;
            if (packet.opcode == CP_WAIT_FOR_IDLE) waited = true, dispatched = false;
            if (packet.opcode == CP_DRAW_INDX_OFFSET) {
                CHECK(!dispatched);
                drawn++;
                flushed = false;
            }
            if (packet.opcode != CP_EXEC_CS_INDIRECT) return;
            CHECK(flushed && waited && (p[1] | uint64_t(p[2]) << 32) == memory.address);
            CHECK((condition & CP_COND_REG_EXEC_0_GMEM) && (condition & CP_COND_REG_EXEC_0_SYSMEM) && !(condition & CP_COND_REG_EXEC_0_BINNING));
            CHECK(field(p[3], 2, 10) == tile.width - 1 && field(p[3], 12, 10) == tile.height - 1);
            dispatched = true;
            dispatches++;
            shader::Tiles tiles;
            memcpy(&tiles, memory.contents, sizeof tiles);
            CHECK(tiles.threadgroups[2] == 1 && tiles.first[0] + tiles.threadgroups[0] <= across && tiles.first[1] + tiles.threadgroups[1] <= down);
            for (uint32_t y = 0; y < tiles.threadgroups[1]; y++)
                for (uint32_t x = 0; x < tiles.threadgroups[0]; x++) reached[(tiles.first[1] + y) * across + tiles.first[0] + x]++;

            // Like the attachment of the draws: at an offset in tile memory, or where the picture is.
            const uint64_t set = (word(computeHeap + 2) | uint64_t(word(computeHeap + 3)) << 32) & ~63ull;
            const uint64_t surface = word(REG_A6XX_RB_MRT_BASE(0)) | uint64_t(word(REG_A6XX_RB_MRT_BASE(0) + 1)) << 32;
            CHECK(tu_desc_get_addr<A8XX>(const_cast<uint32_t *>(descriptor(set, 0))) ==
                  (mode == tileMemory ? word(REG_A6XX_RB_MRT_BASE_GMEM(0)) : surface));
        });
        streams.run(fake::jobs.back());
        CHECK(dispatches && std::ranges::all_of(reached, [](int times) { return times == 1; }));
        CHECK((dispatches > 1) == (mode == tileMemory) && drawn >= 2 * dispatches);
        recycle(device, buffer);
        recycle(device, child);
    }
    tu_env.debug = 0;
    free(device, memory);
    for (VkPipeline pipeline : {draws, halves}) vkDestroyPipeline(device->handle, pipeline, nullptr);
    destroy(target);
}

static void theDispatchSetsTheThreadgroup(Queue *queue) {
    VkPipeline pipeline = compute("anysize");
    auto last = [](const Launch &l) { return l.registers.at(REG_A7XX_SP_CS_NDRANGE_7); };
    auto size = [](const Launch &l) { return l.registers.at(REG_A7XX_SP_CS_NDRANGE_0); };
    auto memory = [](const Launch &l) { return l.registers.at(REG_A6XX_SP_CS_CNTL_1) & A6XX_SP_CS_CNTL_1_SHARED_SIZE__MASK; };

    const Launch whole = launch(queue, pipeline, {.threadsPerThreadgroup = {16, 8, 2}, .threadgroups = {5, 6, 7}, .threadgroupBytes = 32768});
    CHECK(whole.opcode == CP_EXEC_CS && whole.payload[1] == 5 && whole.payload[2] == 6 && whole.payload[3] == 7);
    CHECK(field(size(whole), 2, 10) == 15 && field(size(whole), 12, 10) == 7 && field(size(whole), 22, 10) == 1);
    CHECK(whole.registers.at(REG_A7XX_SP_CS_NDRANGE_1) == 80 && whole.registers.at(REG_A7XX_SP_CS_NDRANGE_3) == 48);
    CHECK(field(last(whole), 2, 10) == 15 && field(last(whole), 12, 10) == 7 && field(last(whole), 22, 10) == 1);
    CHECK(memory(whole) == 31);

    const Launch edges = launch(queue, pipeline, {.threadsPerThreadgroup = {16, 8, 1}, .threadsPerGrid = {100, 17, 1}, .threadgroupBytes = 2048});
    CHECK(edges.payload[1] == 7 && edges.payload[2] == 3 && edges.payload[3] == 1);
    CHECK(edges.registers.at(REG_A7XX_SP_CS_NDRANGE_1) == 100 && edges.registers.at(REG_A7XX_SP_CS_NDRANGE_3) == 17);
    CHECK(field(size(edges), 2, 10) == 15 && field(last(edges), 2, 10) == 3 && field(last(edges), 12, 10) == 0);
    CHECK(memory(edges) == 1);

    const Allocation arguments = allocation(16);
    const Launch indirect = launch(queue, pipeline, {.threadsPerThreadgroup = {4, 4, 4}, .indirect = arguments.address, .threadgroupBytes = 0});
    CHECK(indirect.opcode == CP_EXEC_CS_INDIRECT && (indirect.payload[1] | uint64_t(indirect.payload[2]) << 32) == arguments.address);
    CHECK(field(indirect.payload[3], 2, 10) == 3 && field(indirect.payload[3], 12, 10) == 3 && memory(indirect) == 1);
    free(device, arguments);
    vkDestroyPipeline(device->handle, pipeline, nullptr);
}

// What load_workgroup_size and load_num_workgroups read: ir3_driver_params_cs, which the shader gets through a UBO.
static void theShaderSeesTheThreadgroup(Queue *queue) {
    VkPipeline pipeline = compute("anysize");
    VkCommandBuffer buffer = commands();
    vkCmdBindPipeline(buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    dispatch(buffer, {.threadsPerThreadgroup = {16, 8, 1}, .threadsPerGrid = {100, 17, 1}, .threadgroupBytes = 64});
    CHECK(run(queue, buffer));
    bool seen = false;
    Streams streams([&](const Packet &packet) {
        if (packet.opcode != CP_LOAD_STATE6_FRAG || packet.payload.size() != 5)
            return;
        const uint64_t address = packet.payload[3] | uint64_t(packet.payload[4] & 0x1ffff) << 32;
        const fake::Bo *bo = fake::find(address);
        if (!bo)
            return;
        const uint32_t *params = reinterpret_cast<const uint32_t *>(bo->memory + (address - bo->iova));
        seen |= params[0] == 7 && params[1] == 3 && params[2] == 1 && params[8] == 16 && params[9] == 8 && params[10] == 1;
    });
    streams.run(fake::jobs.back());
    CHECK(seen);
    recycle(device, buffer);
    vkDestroyPipeline(device->handle, pipeline, nullptr);
}

static void dispatchesFromMemoryAreLikeOthers(Queue *queue) {
    struct Wanted {
        int pipeline;
        uint32_t threads[3], size[3], bound;
        bool waits;
    };
    constexpr uint32_t declared = 2000;                // bytes of threadgroup memory
    const Wanted wanted[] = {{0, {80, 48, 14}, {16, 8, 2}, 0, false}, {1, {100, 17, 1}, {16, 8, 1}, 1100, true},
                             {0, {5, 1, 1}, {8, 8, 1}, 30000, true}, {1, {8, 8, 8}, {8, 8, 8}, 16, false}};
    const VkPipeline pipelines[] = {compute("commanded"), compute("commanded long")};
    const uint32_t record[] = {7, 8, 9};
    Allocation chosen[2];
    for (int i = 0; i < 2; i++) {
        CHECK(makeKernelPipeline(device, pipelines[i], declared, true, record, &chosen[i]));
        CHECK(!memcmp(static_cast<const shader::KernelPipeline *>(chosen[i].contents) + 1, record, sizeof record));
    }
    const Allocation memory = allocation(8192, Storage::Shared, 256), scratch = allocation(1024), range = allocation(8);

    struct Seen {
        Launch launch;
        bool waited;
    };
    const auto launches = [&](auto body) {
        VkCommandBuffer buffer = commands();
        body(buffer);
        CHECK(run(queue, buffer));
        std::vector<Seen> seen;
        bool waited = false;
        Streams streams([&](const Packet &packet) {
            waited |= packet.opcode == CP_WAIT_FOR_IDLE;
            if (packet.opcode == CP_EXEC_CS) seen.push_back({{packet.registers, packet.payload, packet.opcode}, std::exchange(waited, false)});
        });
        streams.run(fake::jobs.back());
        recycle(device, buffer);
        return seen;
    };
    const auto alike = [](Launch a, Launch b) {
        for (uint32_t i = 0; i < shader::mostPushConstantBytes / 4; i++) {
            a.registers.erase(REG_A8XX_SP_SHARED_CONSTANT_GFX(i));
            b.registers.erase(REG_A8XX_SP_SHARED_CONSTANT_GFX(i));
        }
        a.registers.erase(REG_A8XX_SP_UPDATE_CNTL), b.registers.erase(REG_A8XX_SP_UPDATE_CNTL);     // an event: what to load again
        if (!a.registers.contains(REG_A6XX_SP_PS_INSTR_SIZE)) b.registers.erase(REG_A6XX_SP_PS_INSTR_SIZE);     // a longer function's, before
        for (const auto &[one, other, name] : {std::tuple(&a, &b, "plain"), std::tuple(&b, &a, "from memory")}) {
            for (const auto &[at, value] : one->registers)
                if (!other->registers.contains(at) || other->registers[at] != value) fprintf(stderr, "dispatch %s: register %#x is %#x\n", name, at, value);
            if (one->payload != other->payload)
                for (size_t i = 0; i < one->payload.size(); i++) fprintf(stderr, "dispatch %s: word %zu is %#x\n", name, i, one->payload[i]);
        }
        return a.registers == b.registers && a.payload == b.payload;
    };
    const uint64_t encoders = 0x123456789a00;          // record
    for (const bool inheritsBuffers : {false, true})
        for (const bool inheritsPipeline : {false, true}) {
            const shader::Commands layout = shader::DispatchCommand::layout(6, inheritsBuffers, 3, 2);
            CHECK(layout.stride % 16 == 0 && layout.stride * 6 + sizeof layout < memory.bytes);
            clear(layout, memory.contents, memory.address);
            for (uint32_t i = 0; i < 4; i++) {
                char *const at = static_cast<char *>(memory.contents) + sizeof layout + (i + 1) * layout.stride;
                auto *command = reinterpret_cast<shader::DispatchCommand *>(at);
                const Wanted &one = wanted[i];
                if (!inheritsBuffers) setBuffer(command, layout.kernelTable, 2, 0xabcdef00);
                setThreadgroupMemory(*command, 1, 77);
                if (!inheritsPipeline) setPipeline(*command, *static_cast<const shader::KernelPipeline *>(chosen[one.pipeline].contents));
                setThreadgroupMemory(*command, 1, one.bound);
                setBarrier(*command, one.waits);
                setDispatch(*command, one.threads, one.size);
            }
            const uint32_t ranges[][2] = {{0, 6}, {1, 4}, {3, 2}, {1, 0}};
            for (const auto &some : ranges) {
                const auto *encoder = inheritsPipeline ? static_cast<const shader::KernelPipeline *>(chosen[0].contents) : nullptr;
                const std::vector<Seen> seen = launches([&](VkCommandBuffer buffer) {
                    vkCmdPushConstants(buffer, device->layout, VK_SHADER_STAGE_ALL, 0, sizeof encoders, &encoders);
                    if (!some[0]) return dispatch(buffer, {memory.address, layout.stride, 0, 6}, encoder);
                    memcpy(range.contents, some, sizeof some);
                    memset(scratch.contents, 0, scratch.bytes);
                    dispatch(buffer, {memory.address, layout.stride, range.address, {scratch.contents, scratch.address}, layout.count}, encoder);
                });
                const size_t skipped = some[0] ? some[0] - 1 : 0;
                CHECK(seen.size() == std::min(some[1], 4u));
                for (size_t i = 0; i < seen.size(); i++) {
                    const Wanted &one = wanted[skipped + i];
                    const int pipeline = inheritsPipeline ? 0 : one.pipeline;
                    const std::vector<Seen> plain = launches([&](VkCommandBuffer buffer) {
                        vkCmdBindPipeline(buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[pipeline]);
                        dispatch(buffer, {.threadsPerThreadgroup = {one.size[0], one.size[1], one.size[2]},
                                          .threadsPerGrid = {one.threads[0], one.threads[1], one.threads[2]},
                                          .threadgroupBytes = inheritsPipeline ? 32768 : declared + ((one.bound + 15) & ~15u)});
                    });
                    CHECK(plain.size() == 1 && alike(plain[0].launch, seen[i].launch));
                    CHECK(!i || seen[i].waited == one.waits);
                    const auto constant = [&](uint32_t n) {
                        const auto at = [&](uint32_t word) { return seen[i].launch.registers.at(REG_A8XX_SP_SHARED_CONSTANT_GFX(word)); };
                        return at(n) | uint64_t(at(n + 1)) << 32;
                    };
                    const uint64_t command = memory.address + sizeof layout + (skipped + i + 1) * layout.stride;
                    CHECK(constant(0) == (inheritsPipeline ? encoders : chosen[pipeline].address + sizeof(shader::KernelPipeline)));
                    CHECK(constant(2) == command + layout.grid && (inheritsBuffers || constant(4) == command + layout.kernelTable));
                }
            }
        }
    for (const Allocation &each : {memory, scratch, range, chosen[0], chosen[1]}) free(device, each);
    for (VkPipeline pipeline : pipelines) vkDestroyPipeline(device->handle, pipeline, nullptr);
}

// The command processor copies arguments, in front of what reads them and once what comes before is done.
static void argumentsAreCopied(Queue *queue) {
    const Allocation memory = allocation(256);
    auto *words = static_cast<uint32_t *>(memory.contents);
    std::iota(words, words + 6, 100);
    VkCommandBuffer buffer = commands();
    copyArguments(buffer, memory.address, memory.address + 128, 6);
    CHECK(run(queue, buffer));
    Streams streams([](const Packet &) {});
    streams.run(fake::jobs.back());
    CHECK(!memcmp(words, words + 32, 24) && !words[38]);
    recycle(device, buffer);
    free(device, memory);
}

static void stepsHaveAThreadForEveryTexel(Queue *queue) {
    const Allocation rows = allocation(sizeof(CodedRows));
    for (unsigned one = 0; one < unsigned(Step::Count); one++) {
        VkCommandBuffer buffer = commands();
        CHECK(step(device, buffer, Step(one), rows.address, {.threadsPerGrid = {37, 5, 1}}));
        CHECK(run(queue, buffer));
        unsigned dispatches = 0;
        Streams streams([&](const Packet &packet) {
            const auto width = packet.registers.find(REG_A7XX_SP_CS_NDRANGE_1), height = packet.registers.find(REG_A7XX_SP_CS_NDRANGE_3);
            if (packet.opcode != CP_EXEC_CS) return;
            dispatches++;
            CHECK(width != packet.registers.end() && width->second == 37 && height->second == 5);
        });
        streams.run(fake::jobs.back());
        CHECK(dispatches == 1);
        recycle(device, buffer);
    }
    free(device, rows);
}

// ---- acceleration structures

static VkAccelerationStructureGeometryKHR triangles(uint64_t vertices) {
    return {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
            .geometry = {.triangles = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                                       .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexData = {.deviceAddress = vertices}, .vertexStride = 12,
                                       .maxVertex = UINT32_MAX, .indexType = VK_INDEX_TYPE_NONE_KHR}}};
}
static VkAccelerationStructureGeometryKHR boxes(uint64_t data) {
    return {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_AABBS_KHR,
            .geometry = {.aabbs = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR, .data = {.deviceAddress = data}, .stride = 24}}};
}
static VkAccelerationStructureGeometryKHR instances(uint64_t data) {
    return {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
            .geometry = {.instances = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR, .data = {.deviceAddress = data}}}};
}

// Mesa may choose other steps for few primitives, for many and for a fast build. A step without a compiled shader fails the command buffer.
static void structuresOfAnySizeAreBuiltAndCopied(Queue *queue) {
    CHECK(device->limits.rayTracing);
    const Allocation input = allocation(64);
    for (uint32_t count : {0u, 1u, 3u, 5u, 1000u, 100000u})
        for (const auto &geometry : {triangles(input.address), boxes(input.address), instances(input.address)})
            for (VkBuildAccelerationStructureFlagsKHR flags : {0, int(VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR),
                                                               int(VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR),
                                                               int(VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR),
                                                               int(VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR)}) {
                const VkAccelerationStructureGeometryKHR two[] = {geometry, geometry};
                const uint32_t primitives[] = {count, 7};
                Build build = {.geometries = {two, geometry.geometryType == VK_GEOMETRY_TYPE_INSTANCES_KHR ? 1u : 2u}, .primitives = primitives, .flags = flags};
                const uint64_t bare = sizes(device, build).structure;
                build.userBytes = 4096;
                const BuildSizes needed = sizes(device, build);
                CHECK(needed.structure == bare + 4096 && needed.scratch);

                const Allocation structure = allocation(needed.structure, Storage::Private, structureAlignment), scratch = allocation(needed.scratch);
                VkCommandBuffer buffer = commands();
                CHECK(adreno::build(device, buffer, build, structure.address, scratch.address + 4));
                if (flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR && build.geometries.size() == 2) {
                    CHECK(needed.refitScratch && needed.refitScratch < needed.scratch);
                    build.refits = true;
                    CHECK(adreno::build(device, buffer, build, structure.address, scratch.address + 4));
                }
                CHECK(copyStructure(device, buffer, structure.address, structure.address + needed.structure));
                CHECK(run(queue, buffer));
                unsigned headers = 0, copies = 0;
                Streams streams([&](const Packet &packet) {
                    const auto address = [&](size_t i) { return packet.payload[i] | uint64_t(packet.payload[i + 1]) << 32; };
                    if (packet.opcode == CP_MEM_WRITE && address(0) - structure.address < userBytesOffset) {
                        headers++;
                        CHECK(address((structure.address + 80 - address(0)) / 4 + 2) == structure.address);          // self_ptr
                    }
                    if (packet.opcode == CP_EXEC_CS_INDIRECT)
                        copies += address(1) == structure.address + 36;                                              // copy_dispatch_size
                });
                streams.run(fake::jobs.back());
                CHECK(headers == 1 && copies == 1);
                recycle(device, buffer);
                free(device, structure);
                free(device, scratch);
            }
    free(device, input);
}

// ---- running

static void aJobNamesWhatItTouches(Queue *queue) {
    Allocation a, b;
    CHECK(!importSurface(device, 1, &a) && !importSurface(device, 2, &b));
    Event *event = makeEvent(device, 5);
    VkCommandBuffer buffer = commands();
    CHECK(vkEndCommandBuffer(buffer) == VK_SUCCESS);
    const SurfaceUse uses[] = {{a.memory, false}, {b.memory, true}};
    const EventPoint waits[] = {{event, 5}}, signals[] = {{event, 9}};
    const uint64_t done = completed(queue);
    CHECK(submit(device, queue, {&buffer, 1}, uses, waits, signals) == done + 1);
    const fake::Job &job = fake::jobs.back();
    CHECK(job.surfaces.size() == 2 && job.surfaces[0].bo == fake::find(a.address)->handle && job.surfaces[0].access == GpuSurfaceRead);
    CHECK(job.surfaces[1].bo == fake::find(b.address)->handle && job.surfaces[1].access == (GpuSurfaceRead | GpuSurfaceWrite));
    CHECK(job.waits.size() == 1 && job.waits[0].value == 5 && job.signals.size() == 1 && value(event) == 9);
    recycle(device, buffer);
    freeEvent(device, event);
    free(device, a);
    free(device, b);
}

// A job holds 255 streams and names, and every one has to begin with a command buffer. The last one here is a pass that Turnip tunes, which
// puts a stream of its own behind it, on either side of that limit.
static void aJobEndsWhereACommandBufferDoes(Queue *queue) {
    const Picture target = picture(256, 256);
    VkPipeline pipeline = graphics("fragment0", true);
    Event *event = makeEvent(device, 0);
    for (size_t count = 245; count < 260; count++) {
        std::vector<VkCommandBuffer> buffers;
        while (buffers.size() < count)
            buffers.push_back(commands());
        beginPass(buffers.back(), target, {{0, 0}, {256, 256}});
        for (uint32_t i = 0; i < 6; i++)
            draw(buffers.back(), pipeline, {256, 256}, i);
        vkCmdEndRendering(buffers.back());
        for (VkCommandBuffer buffer : buffers)
            CHECK(vkEndCommandBuffer(buffer) == VK_SUCCESS);
        const EventPoint waits[] = {{event, 0}}, signals[] = {{event, count}};
        const size_t before = fake::jobs.size();
        CHECK(submit(device, queue, buffers, {}, waits, signals) == fake::jobs.back().value);
        size_t streams = 0, begins = 0;
        for (size_t i = before; i < fake::jobs.size(); i++) {
            const fake::Job &job = fake::jobs[i];
            streams += job.ibs.size();
            CHECK(job.waits.size() == (i == before) && job.signals.size() == (i == fake::jobs.size() - 1));
            const fake::Bo *bo = fake::find(job.ibs[0].iova);
            CHECK((*reinterpret_cast<uint32_t *>(bo->memory + (job.ibs[0].iova - bo->iova)) >> 16 & 0x7f) == CP_THREAD_CONTROL);
            begins += std::ranges::count(job.ibs, uint32_t(GpuIbBegins), &GpuIb::flags);
        }
        CHECK(streams > count && begins == count && fake::jobs.size() - before == (streams + 2 > 255 ? 2 : 1));
        for (VkCommandBuffer buffer : buffers)
            recycle(device, buffer);
    }
    freeEvent(device, event);
    vkDestroyPipeline(device->handle, pipeline, nullptr);
    destroy(target);
}

// Jobs without streams, in front of the commands' and behind it, take the names that one job has no room for.
static void aSubmissionNamesAnyNumberOfSurfaces(Queue *queue) {
    std::vector<Allocation> surfaces(600);
    std::vector<SurfaceUse> uses;
    for (Allocation &surface : surfaces) {
        CHECK(!importSurface(device, uint32_t(100 + uses.size()), &surface));
        uses.push_back({surface.memory, uses.size() % 3 == 0});
    }
    Event *event = makeEvent(device, 0);
    const EventPoint waits[] = {{event, 0}}, signals[] = {{event, 7}};
    const size_t before = fake::jobs.size();
    VkCommandBuffer buffer = commands();
    CHECK(vkEndCommandBuffer(buffer) == VK_SUCCESS);
    CHECK(submit(device, queue, {&buffer, 1}, uses, waits, signals) == fake::jobs.back().value);
    CHECK(fake::jobs.back().signals.size() == 1 && value(event) == 7);
    std::vector<GpuSurfaceUse> front, back;
    size_t waited = 0;
    bool ran = false;
    for (size_t i = before; i < fake::jobs.size(); i++) {
        const fake::Job &job = fake::jobs[i];
        waited += job.waits.size();
        if (!job.ibs.empty()) {
            CHECK(!ran && waited == 1 && front.size() == uses.size());
            ran = true;
        }
        auto &named = ran ? back : front;
        named.insert(named.end(), job.surfaces.begin(), job.surfaces.end());
    }
    CHECK(ran && waited == 1 && back.size() == uses.size());
    for (size_t i = 0; i < uses.size(); i++) {
        const uint64_t bo = fake::find(surfaces[i].address)->handle;
        CHECK(front[i].bo == bo && front[i].access == GpuSurfaceRead);
        CHECK(back[i].bo == bo && back[i].access == (i % 3 ? GpuSurfaceRead : GpuSurfaceRead | GpuSurfaceWrite));
    }
    recycle(device, buffer);
    freeEvent(device, event);
    for (const Allocation &surface : surfaces)
        free(device, surface);
}

static void waitingReadsMemoryFirst(Queue *queue) {
    VkCommandBuffer buffer = commands();
    const uint64_t done = run(queue, buffer);
    const unsigned before = fake::calls[GpuMethodWait];
    CHECK(wait(device, queue, done, UINT64_MAX) && fake::calls[GpuMethodWait] == before);
    recycle(device, buffer);

    fake::finishAtOnce(false);
    buffer = commands();
    const uint64_t next = run(queue, buffer);
    CHECK(completed(queue) == next - 1);
    CHECK(!wait(device, queue, next, mach_absolute_time() + 24000));
    std::thread other([] { usleep(5000); fake::fault(1); });
    CHECK(wait(device, queue, next, UINT64_MAX) && newestFault(queue) == next);
    other.join();
    recycle(device, buffer);

    fake::refuseSubmit = true;
    buffer = commands();
    CHECK(!run(queue, buffer));
    fake::refuseSubmit = false;
    recycle(device, buffer);
    fake::finishAtOnce(true);
}

static void withoutCommandsAJobIsItsWaits(Queue *queue) {
    Event *event = makeEvent(device, 0);
    const EventPoint waits[] = {{event, 4}}, signals[] = {{event, 5}};
    const uint64_t done = submit(device, queue, {}, {}, waits, signals);
    CHECK(done && fake::jobs.back().ibs.empty() && completed(queue) < done);
    CHECK(!wait(device, event, 5, mach_absolute_time() + 24000));
    signal(device, event, 4);
    CHECK(completed(queue) == done && wait(device, event, 5, UINT64_MAX));
    freeEvent(device, event);
}

static void eventsCrossProcesses() {
    Event *event = makeEvent(device, 3);
    const mach_port_t port = exportEvent(device, event);
    CHECK(port);
    Event *same = openEvent(device, port);
    CHECK(same && value(same) == 3);
    signal(device, same, 8);
    CHECK(value(event) == 8 && !openEvent(device, 0xdead));
    freeEvent(device, event);
    freeEvent(device, same);
}

static void oneOfSeveralEventsIsEnough() {
    Event *never = makeEvent(device, 0), *soon = makeEvent(device, 0);
    const EventPoint points[] = {{never, 1}, {soon, 3}};
    std::thread other([&] {
        usleep(5000);
        signal(device, soon, 2);
        signal(device, soon, 3);
    });
    CHECK(waitAny(device, points) && value(soon) == 3 && !value(never));
    other.join();
    freeEvent(device, never);
    freeEvent(device, soon);
}

static void aClosedQueueFinishesItsJobs() {
    fake::finishAtOnce(false);
    Queue *queue = makeQueue(device);
    VkCommandBuffer buffer = commands();
    const Allocation a = allocation(500);
    CHECK(run(queue, buffer));
    free(device, a);
    const unsigned before = fake::calls[GpuMethodClose];
    freeQueue(device, queue);
    CHECK(fake::calls[GpuMethodClose] == before);
    fake::finish(1);
    recycle(device, buffer);
    const unsigned recycled = fake::calls[GpuMethodClose];
    allocation(500);
    CHECK(fake::calls[GpuMethodClose] == recycled + 1);
    fake::finishAtOnce(true);
}

static void aCommandBufferIsUsedAgain(Queue *queue) {
    VkCommandBuffer buffer = commands();
    CHECK(run(queue, buffer));
    recycle(device, buffer);
    const unsigned before = fake::calls[GpuMethodBoCreate];
    CHECK(commands() == buffer && fake::calls[GpuMethodBoCreate] == before);
    recycle(device, buffer);
}

static size_t threads() { return std::distance(std::filesystem::directory_iterator("/proc/self/task"), {}); }

/* A thread that was joined may still be listed for a moment. */
static bool endsWith(size_t count) {
    for (int i = 0; i < 1000 && threads() != count; i++)
        usleep(1000);
    return threads() == count;
}

#include "a735_geometry.inc"

int main(int argc, char **arguments) {
    if (argc < 2) return 2;
    alarm(120);                                        // a deadlock is a failure
    shaders = arguments[1];
    if (argc == 3 && std::strcmp(arguments[2], "--a735-geometry") == 0) {
        fake::muyu = true;
        device = open(1);
        CHECK(device && !lost(device));
        Queue *queue = makeQueue(device);
        CHECK(queue);
        geometryOnMuyu(queue);
        freeQueue(device, queue);
        return 0;
    }
    const size_t alone = threads();
    device = open(1);
    CHECK(device && open(1) == device && !lost(device));
    CHECK(device->limits.workingSetBytes == 8ull << 30 && device->limits.cachedMemory);
    CHECK(hostTime(device, 0) == 5000 && hostTime(device, 19200000) == 24005000);    // a second of both
    CHECK(gpuTime(device, 5000) == 0 && gpuTime(device, 24005000) == 1000000000 && nanoseconds(19200000) == 1000000000);
    CHECK(nanoseconds(0) == 0 && nanoseconds(UINT64_MAX) == UINT64_MAX);
    fake::page.clock_zero = -24000000;                 // the GPU's counter began a second before the CPU's
    CHECK(hostTime(device, 38400000) == 24000000 && gpuTime(device, 24000000) == nanoseconds(38400000));
    fake::page.clock_zero = 5000;
    std::vector<uint8_t> broken = code("kernel");
    broken.resize(broken.size() / 2);
    CHECK(!loadShader(device, broken));

    Queue *queue = makeQueue(device);
    smallAllocationsShareMemory();
    aRangeIsReusedOnceTheGpuIsDone(queue);
    largeAllocationsAreTheKernels(queue);
    importsKeepTheirIdentity();
    addressesGetMemoryPageByPage(queue);
    tilesAreWhereTheHardwareLooks();
    equalSamplersShareASlot();
    concurrentSamplersShareASlot();
    perQueueWatermarksNoHolBlocking();
    writesToATextureNotMadeForThemAreLost(queue);
    anyAllocationMayBeRefused(queue);
    theHeapMovesUnderCommandsBeingRecorded(queue);
    aPoolIsAsLongAsItsSlotsLieApart(queue);
    onlyShadersThatReadAttachmentsPayForOrder(queue);
    drawsFromMemoryAreLikeOthers(queue);
    longRangesFromMemory(queue);
    patchesFromMemoryAreLikeOthers(queue);
    commandsBringPipelines(queue);
    primitivesAreTheHardwares(queue);
    aSecondaryMapsAttachments(queue);
    aBlendedDrawStopsOnlyWhatFollows(queue);
    memorylessPicturesTakeNoMemory(queue);
    memorylessMemoryGetsItsPagesOnce(queue);
    aBarrierForVertexFunctionsLeavesTileMemory(queue);
    onlyTilesOfTheRenderAreaAreDrawn(queue);
    depthAndStencilMayBeTwoPictures(queue);
    aLargerStencilKeepsItsEdges(queue);
    memorylessStencilTakesNoMemory(queue);
    aCompressedSurfaceIsDrawnAsTheDisplayReadsIt(queue);
    aTileFunctionRunsForEveryTile(queue);
    theDispatchSetsTheThreadgroup(queue);
    theShaderSeesTheThreadgroup(queue);
    dispatchesFromMemoryAreLikeOthers(queue);
    argumentsAreCopied(queue);
    stepsHaveAThreadForEveryTexel(queue);
    structuresOfAnySizeAreBuiltAndCopied(queue);
    aJobNamesWhatItTouches(queue);
    aJobEndsWhereACommandBufferDoes(queue);
    aSubmissionNamesAnyNumberOfSurfaces(queue);
    waitingReadsMemoryFirst(queue);
    withoutCommandsAJobIsItsWaits(queue);
    eventsCrossProcesses();
    oneOfSeveralEventsIsEnough();
    aClosedQueueFinishesItsJobs();
    aCommandBufferIsUsedAgain(queue);
    CHECK(endsWith(alone));
    fake::loseGpu();
    CHECK(lost(device));
    freeQueue(device, queue);
    printf("backend: all passed\n");
}
