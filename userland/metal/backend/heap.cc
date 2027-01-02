// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <algorithm>
#include <bit>
#include "device.h"
#include "util/hash_table.h"

namespace adreno {

// What an unbound texture is read and written through is a descriptor of zeroes, so these are never given to anyone.
constexpr uint32_t emptySlots = 1 + maxLevels, firstCapacity = 1024;

size_t SamplerHash::operator()(const shader::SamplerState &state) const {
    static_assert(std::is_trivially_copyable_v<shader::SamplerState> && sizeof(shader::SamplerState) == 24, "hashed as bytes");
    return _mesa_hash_data(&state, sizeof(state));
}

uint64_t heapAddress(Device *d) { return state(d).heap.address.load(std::memory_order_acquire); }

static void *descriptor(Heap &heap, uint32_t slot) {
    return static_cast<char *>(heap.memory.contents) + size_t(slot) * shader::heapSlotBytes;
}

static void *cachedDescriptor(Heap &heap, uint32_t slot) {
    return heap.shadow.data() + size_t(slot) * shader::heapSlotBytes;
}

static void publishSlot(Heap &heap, uint32_t slot) {
    memcpy(descriptor(heap, slot), cachedDescriptor(heap, slot), shader::heapSlotBytes);
}

static bool grow(Device *d, uint32_t needed) {
    Heap &heap = state(d).heap;
    const uint32_t capacity = std::max(std::bit_ceil(needed), firstCapacity);
    Allocation bigger;
    const Storage storage = coherentInternalEnabled(d->limits.cachedMemory) ? Storage::Cached : Storage::Shared;
    if (!allocate(d, VkDeviceSize(capacity) * shader::heapSlotBytes, shader::heapSlotBytes, storage, &bigger))
        return false;
    const Allocation old = heap.memory;
    heap.shadow.resize(size_t(capacity) * shader::heapSlotBytes, 0);
    if (heap.capacity)
        memcpy(bigger.contents, heap.shadow.data(), size_t(heap.touched) * shader::heapSlotBytes);
    heap.memory = bigger;
    heap.capacity = capacity;
    {
        // A job names the heap it was bound to until submit moves it to the present one, so the old one goes between two submissions.
        std::unique_lock lock(state(d).submitting);
        heap.address.store(bigger.address, std::memory_order_release);
    }
    if (old.memory)
        free(d, old);
    return true;
}

bool makeHeap(Device *d) {
    state(d).heap.touched = emptySlots;
    return grow(d, emptySlots);
}

static void reuse(Device *d) {
    Heap &heap = state(d).heap;
    while (!heap.freed.empty() && state(d).jobs.done(heap.freed.front().first)) {
        const uint32_t slot = heap.freed.front().second;
        if (const uint8_t count = heap.counts[slot]) heap.free[count].push_back(slot);
        else heap.freePools.emplace(heap.pools[slot], slot);
        heap.freed.pop_front();
    }
}

static uint32_t touch(Device *d, uint32_t count) {
    Heap &heap = state(d).heap;
    if (heap.touched + count > heap.capacity && !grow(d, heap.touched + count))
        return 0;
    const uint32_t slot = heap.touched;
    heap.touched += count;
    heap.counts.resize(heap.touched);
    return slot;
}

// COUNT slots in a row. They stay together, for the next one who wants as many.
static uint32_t reserve(Device *d, uint32_t count) {
    Heap &heap = state(d).heap;
    reuse(d);
    if (std::vector<uint32_t> &free = heap.free[count]; !free.empty()) {
        const uint32_t slot = free.back();
        free.pop_back();
        return slot;
    }
    const uint32_t slot = touch(d, count);
    if (slot) heap.counts[slot] = uint8_t(count);
    return slot;
}

uint32_t reserveTexture(Device *d, uint32_t writableLevels) {
    std::lock_guard lock(state(d).heap.mutex);
    return reserve(d, 1 + std::max(writableLevels, 1u));
}

uint32_t reservePool(Device *d, uint32_t count) {
    Heap &heap = state(d).heap;
    std::lock_guard lock(heap.mutex);
    reuse(d);
    const uint32_t slots = count * emptySlots;
    if (auto fits = heap.freePools.lower_bound(slots); fits != heap.freePools.end() && fits->first / 2 <= slots) {
        const uint32_t slot = fits->second;
        heap.freePools.erase(fits);
        memset(descriptor(heap, slot), 0, size_t(slots) * shader::heapSlotBytes);
        memset(cachedDescriptor(heap, slot), 0, size_t(slots) * shader::heapSlotBytes);
        return slot;
    }
    const uint32_t slot = touch(d, slots);             // which nobody wrote
    if (slot) heap.pools[slot] = slots;
    return slot;
}

static VkFilter filter(uint8_t filter) { return filter == shader::filterCubic ? VK_FILTER_CUBIC_EXT : VkFilter(filter); }

static bool writeSampler(Device *d, const shader::SamplerState &s, void *to) {
    const VkSamplerReductionModeCreateInfo reduction = {.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO,
                                                        .reductionMode = VkSamplerReductionMode(s.reduction)};
    const VkSamplerCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .pNext = &reduction,
        .magFilter = filter(s.magFilter),
        .minFilter = filter(s.minFilter),
        .mipmapMode = VkSamplerMipmapMode(s.mipmapMode),
        .addressModeU = VkSamplerAddressMode(s.addressU),
        .addressModeV = VkSamplerAddressMode(s.addressV),
        .addressModeW = VkSamplerAddressMode(s.addressW),
        .mipLodBias = s.lodBias,
        .anisotropyEnable = s.maxAnisotropy > 1,
        .maxAnisotropy = float(s.maxAnisotropy),
        .compareEnable = s.compareOp != VK_COMPARE_OP_NEVER,
        .compareOp = VkCompareOp(s.compareOp),
        // Vulkan's own recipe for one level: a level of detail above zero still has to choose minFilter.
        .minLod = s.mipmapped ? s.lodMin : 0,
        .maxLod = s.mipmapped ? s.lodMax : 0.25f,
        .borderColor = VkBorderColor(s.borderColor),
        .unnormalizedCoordinates = s.unnormalized,
    };
    VkSampler sampler;
    if (vkCreateSampler(d->handle, &info, nullptr, &sampler) != VK_SUCCESS)
        return false;
    const VkDescriptorGetInfoEXT get = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT, .type = VK_DESCRIPTOR_TYPE_SAMPLER,
                                        .data = {.pSampler = &sampler}};
    vkGetDescriptorEXT(d->handle, &get, shader::heapSlotBytes, to);
    vkDestroySampler(d->handle, sampler, nullptr);
    return true;
}

uint32_t reserveSampler(Device *d, const shader::SamplerState &wanted) {
    Heap &heap = state(d).heap;
    std::unique_lock lock(heap.mutex);
    if (auto found = heap.samplers.find(wanted); found != heap.samplers.end()) {
        found->second.uses++;
        return found->second.slot;
    }
    // Build the sampler descriptor outside heap.mutex so vkCreateSampler/vkGetDescriptorEXT/vkDestroySampler
    // do not block concurrent descriptor heap operations across threads.
    lock.unlock();
    alignas(16) uint8_t built[shader::heapSlotBytes] = {};
    if (!writeSampler(d, wanted, built))
        return 0;
    lock.lock();
    // Re-check after re-locking to prevent duplicate slot insertion if another thread raced on the same state.
    if (auto found = heap.samplers.find(wanted); found != heap.samplers.end()) {
        found->second.uses++;
        return found->second.slot;
    }
    const uint32_t slot = reserve(d, 1);
    if (!slot)
        return 0;
    memcpy(cachedDescriptor(heap, slot), built, shader::heapSlotBytes);
    publishSlot(heap, slot);
    heap.samplers[wanted] = {.slot = slot, .uses = 1};
    heap.samplerAt[slot] = wanted;
    return slot;
}

void releaseSlot(Device *d, uint32_t slot) {
    Heap &heap = state(d).heap;
    std::lock_guard lock(heap.mutex);
    if (auto sampler = heap.samplerAt.find(slot); sampler != heap.samplerAt.end()) {
        auto shared = heap.samplers.find(sampler->second);
        if (--shared->second.uses)
            return;
        heap.samplers.erase(shared);
        heap.samplerAt.erase(sampler);
    }
    heap.freed.push_back({state(d).jobs.newest(), slot});
}

static void write(Device *d, uint32_t slot, VkDescriptorType type, const VkDescriptorDataEXT &data) {
    Heap &heap = state(d).heap;
    const VkDescriptorGetInfoEXT get = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT, .type = type, .data = data};
    vkGetDescriptorEXT(d->handle, &get, shader::heapSlotBytes, cachedDescriptor(heap, slot));
    publishSlot(heap, slot);
}

void writeTexture(Device *d, uint32_t slot, VkImageView sampled, std::span<const VkImageView> writable) {
    const VkDescriptorImageInfo read = {.imageView = sampled};
    Heap &heap = state(d).heap;
    std::lock_guard lock(heap.mutex);
    write(d, slot, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, {.pSampledImage = &read});
    if (writable.empty()) {
        const uint32_t wslot = shader::writableSlot(slot);
        memset(cachedDescriptor(heap, wslot), 0, shader::heapSlotBytes);
        publishSlot(heap, wslot);
    }
    for (uint32_t level = 0; level < writable.size(); level++) {
        const VkDescriptorImageInfo written = {.imageView = writable[level]};
        write(d, shader::writableSlot(slot, level), VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, {.pStorageImage = &written});
    }
}

void copyTexture(Device *d, TextureSlots from, TextureSlots to, uint32_t writableLevels) {
    Heap &heap = state(d).heap;
    std::lock_guard lock(heap.mutex);
    memcpy(cachedDescriptor(heap, to.first), cachedDescriptor(heap, from.first), shader::heapSlotBytes);
    publishSlot(heap, to.first);
    for (uint32_t level = 0; level < writableLevels; level++) {
        const uint32_t dst = shader::writableSlot(to.first, level, to.apart);
        const uint32_t src = shader::writableSlot(from.first, level, from.apart);
        memcpy(cachedDescriptor(heap, dst), cachedDescriptor(heap, src), shader::heapSlotBytes);
        publishSlot(heap, dst);
    }
}

void copyDescriptors(Device *d, std::span<const uint32_t> slots, void *dst) {
    Heap &heap = state(d).heap;
    auto *out = static_cast<uint8_t *>(dst);
    std::lock_guard lock(heap.mutex);
    for (size_t i = 0; i < slots.size(); i++) {
        const uint32_t slot = slots[i];
        if (slot == UINT32_MAX) continue;
        uint8_t *target = out + i * shader::heapSlotBytes;
        if (!slot || slot >= heap.touched) memset(target, 0, shader::heapSlotBytes);
        else memcpy(target, cachedDescriptor(heap, slot), shader::heapSlotBytes);
    }
}

void writeTexelBuffer(Device *d, uint32_t slot, uint64_t address, VkDeviceSize bytes, VkFormat format) {
    const VkDescriptorAddressInfoEXT texels = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT, .address = address, .range = bytes,
                                               .format = format};
    std::lock_guard lock(state(d).heap.mutex);
    write(d, slot, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, {.pUniformTexelBuffer = &texels});
    write(d, shader::writableSlot(slot), VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, {.pStorageTexelBuffer = &texels});
}

}  // namespace adreno
