// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cstdlib>
#include <cstring>
#include "device.h"

namespace adreno {

static bool isWindowServerProcess() {
#if defined(__APPLE__)
    const char *prog = getprogname();
    return prog && std::strcmp(prog, "WindowServer") == 0;
#else
    return false;
#endif
}

static bool makeDevice(Device *d) {
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_4};
    const VkInstanceCreateInfo instanceInfo = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance;
    if (tu_CreateInstance(&instanceInfo, nullptr, &instance) != VK_SUCCESS)
        return false;

    uint32_t count = 1;
    auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(tu_GetInstanceProcAddr(instance, "vkEnumeratePhysicalDevices"));
    if (enumerate(instance, &count, &d->physical) != VK_SUCCESS || !count)
        return false;

    // Without robustness: Metal has none, and it costs a bounds check for each access.
    const bool rayTracing = tu_physical_device_from_handle(d->physical)->vk.supported_extensions.KHR_acceleration_structure;
    VkPhysicalDeviceAccelerationStructureFeaturesKHR structures = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceImageCompressionControlFeaturesEXT imageCompressionControl = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_FEATURES_EXT,
        .pNext = rayTracing ? &structures : nullptr,
        .imageCompressionControl = VK_TRUE,
    };
    VkPhysicalDeviceDescriptorBufferFeaturesEXT descriptorBuffer = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT,
        .pNext = &imageCompressionControl,
    };
    VkPhysicalDeviceVulkan14Features v14 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES, .pNext = &descriptorBuffer};
    VkPhysicalDeviceVulkan13Features v13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &v14};
    VkPhysicalDeviceVulkan12Features v12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &v13};
    VkPhysicalDeviceVulkan11Features v11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &v12};
    VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &v11};
    vkGetPhysicalDeviceFeatures2(d->physical, &features);
    features.features.robustBufferAccess = v13.robustImageAccess = v14.pipelineRobustness = false;
    imageCompressionControl.imageCompressionControl = VK_TRUE;

    std::vector<const char *> extensions = {
        VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME,
        VK_EXT_IMAGE_COMPRESSION_CONTROL_EXTENSION_NAME,
    };
    if (rayTracing)
        extensions.insert(extensions.end(), {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME});
    // No Vulkan queue: each Queue has its own.
    const VkDeviceCreateInfo deviceInfo = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &features,
                                           .enabledExtensionCount = uint32_t(extensions.size()), .ppEnabledExtensionNames = extensions.data()};
    return vkCreateDevice(d->physical, &deviceInfo, nullptr, &d->handle) == VK_SUCCESS;
}

static bool makeLayout(Device *d) {
    // Set 0 is the process-wide heap; shaders index it freely, so the count says nothing.
    const VkDescriptorSetLayoutBinding heap = {.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .descriptorCount = 1,
                                               .stageFlags = VK_SHADER_STAGE_ALL};
    const VkDescriptorSetLayoutCreateInfo setInfo = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                     .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT,
                                                     .bindingCount = 1, .pBindings = &heap};
    // Set 1 (shader::attachmentSet == TU_ATTACHMENTS_SET) is reserved for tile-function colour attachments.
    const VkDescriptorSetLayoutBinding attachments = {.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 8,
                                                      .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    const VkDescriptorSetLayoutCreateInfo attachmentsInfo = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                             .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT,
                                                             .bindingCount = 1, .pBindings = &attachments};
    // Set 2 (shader::directPrefetchSet) holds direct constant-index fragment texture/sampler descriptors for SP_FS_PREFETCH.
    const VkDescriptorSetLayoutBinding direct = {.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                                 .descriptorCount = shader::directDescriptorCount,
                                                 .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
    const VkDescriptorSetLayoutCreateInfo directInfo = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT,
                                                        .bindingCount = 1, .pBindings = &direct};
    static_assert(shader::attachmentSet == 1 && shader::directPrefetchSet == 2);
    VkDescriptorSetLayout sets[3] = {};
    if (vkCreateDescriptorSetLayout(d->handle, &setInfo, nullptr, &sets[0]) != VK_SUCCESS)
        return false;
    if (vkCreateDescriptorSetLayout(d->handle, &attachmentsInfo, nullptr, &sets[1]) != VK_SUCCESS) {
        vkDestroyDescriptorSetLayout(d->handle, sets[0], nullptr);
        return false;
    }
    if (vkCreateDescriptorSetLayout(d->handle, &directInfo, nullptr, &sets[2]) != VK_SUCCESS) {
        vkDestroyDescriptorSetLayout(d->handle, sets[1], nullptr);
        vkDestroyDescriptorSetLayout(d->handle, sets[0], nullptr);
        return false;
    }
    const VkPushConstantRange constants = {VK_SHADER_STAGE_ALL, 0, shader::mostPushConstantBytes};
    const VkPipelineLayoutCreateInfo info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 3, .pSetLayouts = sets,
                                             .pushConstantRangeCount = 1, .pPushConstantRanges = &constants};
    const bool made = vkCreatePipelineLayout(d->handle, &info, nullptr, &d->layout) == VK_SUCCESS;
    for (VkDescriptorSetLayout set : sets) vkDestroyDescriptorSetLayout(d->handle, set, nullptr);
    return made;
}

static State *make(io_service_t accelerator) {
    if (!kernel::connect(accelerator))
        return nullptr;
    auto *d = new State;
    if (!makeDevice(d) || !makeLayout(d))
        return nullptr;
    d->tu = tu_device_from_handle(d->handle);
    const GpuInfo &info = kernel::info();
    d->limits = {
        .workingSetBytes = info.budget_bytes,
        .maxBufferBytes = std::min(info.max_bo_bytes, uint64_t(1) << 32),   // shaders add 32-bit offsets
        .cores = info.cores ? info.cores : 3u,
        .linearTextureAlignment = 64,                  // fdl6_layout_image, explicit_layout
        .cachedMemory = bool(info.flags & GpuInfoCached),
        .rayTracing = tu_physical_device_from_handle(d->physical)->vk.supported_extensions.KHR_acceleration_structure,
        .sparse = bool(info.flags & GpuInfoSparse),
    };
    d->boCache.configure(BoCache<Allocation, VkDeviceMemory>::policyFor(
        info.budget_bytes, isWindowServerProcess(), std::getenv("TURNIP_METAL_BOCACHE_MAX_MB")));
    const VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                          .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    if (vkCreateCommandPool(d->handle, &pool, nullptr, &d->commands) != VK_SUCCESS || !makeHeap(d))
        return nullptr;
    return d;
}

Device *open(io_service_t accelerator) {
    static State *const device = make(accelerator);
    return device;
}

uint64_t hostTime(const Device *, uint64_t timestamp) {
    mach_timebase_info_data_t host;
    mach_timebase_info(&host);
    return kernel::page()->clock_zero + GpuTicksToNs(timestamp) * host.denom / host.numer;
}

uint64_t nanoseconds(uint64_t timestamp) { return timestamp == UINT64_MAX ? timestamp : GpuTicksToNs(timestamp); }

uint64_t gpuTime(const Device *, uint64_t hostTime) {
    mach_timebase_info_data_t host;
    mach_timebase_info(&host);
    return (hostTime - kernel::page()->clock_zero) * host.numer / host.denom;
}

bool lost(const Device *) { return kernel::lost(); }

}  // namespace adreno
