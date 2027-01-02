// SPDX-License-Identifier: BSD-2-Clause-Patent
// Memory that addresses get page by page, and where the pages of an image's tiles are. Turnip binds tiles of 64 KB; Metal has three sizes.
#include <algorithm>
#include "device.h"
#include "tu_image.h"
#include "util/u_math.h"

namespace adreno {

static uint64_t handleOf(const Allocation &allocation) { return tu_darwin_handle(tu_device_memory_from_handle(allocation.memory)->bo); }

uint64_t bindPages(Device *d, Queue *queue, const Allocation &addresses, const Allocation *memory, std::vector<PageBinding> pages) {
    constexpr size_t most = (GpuMaxInput - sizeof(GpuBind)) / sizeof(GpuBindRange);
    struct { GpuBind bind; GpuBindRange ranges[most]; } request;
    request.bind = {.queue = queue->kernel.handle, .bo = handleOf(addresses), .memory = memory ? handleOf(*memory) : 0};
    const uint32_t first = memory ? memory->offset / pageBytes : 0;
    std::ranges::sort(pages, {}, &PageBinding::page);

    std::lock_guard lock(state(d).submitting);
    GpuSubmitted done = {};
    for (auto next = pages.begin(); next != pages.end();) {
        uint16_t count = 0;
        for (; next != pages.end(); ++next) {
            const uint32_t from = memory ? first + next->memory : 0;
            GpuBindRange *last = count ? &request.ranges[count - 1] : nullptr;
            if (last && last->page + last->pages == next->page && (!memory || last->memory_page + last->pages == from)) last->pages++;
            else if (count < most) request.ranges[count++] = {next->page, from, 1};
            else break;
        }
        request.bind.ranges = count;
        if (kernel::call(GpuMethodBind, &request, sizeof(GpuBind) + count * sizeof(GpuBindRange), &done, sizeof(done)) != KERN_SUCCESS)
            return 0;
        state(d).jobs.add(queue, done.value);
    }
    return done.value;
}

// ---- images

static const fdl_layout &layoutOf(VkImage image) { return tu_image_from_handle(image)->layout[0]; }

TileShape tileShape(uint32_t blockBytes, uint32_t tileBytes) {
    const uint32_t doublings = util_logbase2(tileBytes / blockBytes);
    return {1u << (doublings + 1) / 2, 1u << doublings / 2};
}

// Of one slice, or of all planes.
static uint64_t tailBytes(const fdl_layout &layout, uint32_t first) {
    const uint32_t last = layout.mip_levels - 1, planes = layout.layer_first ? 1 : u_minify(layout.depth0, last);
    return layout.slices[last].offset + uint64_t(layout.slices[last].size0) * planes - layout.slices[first].offset;
}

Tail tailOf(VkImage image, uint32_t tileBytes) {
    const fdl_layout &layout = layoutOf(image);
    const TileShape tile = tileShape(layout.cpp, tileBytes);
    const auto fits = [&](uint32_t level) {
        return util_format_get_nblocksx(layout.format, u_minify(layout.width0, level)) >= tile.width &&
               util_format_get_nblocksy(layout.format, u_minify(layout.height0, level)) >= tile.height;
    };
    uint32_t first = 0;
    while (first < layout.mip_levels && fits(first))
        first++;
    return {first, first == layout.mip_levels ? 0 : uint32_t(DIV_ROUND_UP(tailBytes(layout, first), tileBytes))};
}

void addPages(Device *d, VkImage image, uint32_t tileBytes, const Tile &tile, uint32_t memory, std::vector<PageBinding> *out) {
    const fdl_layout &layout = layoutOf(image);
    const fdl_ubwc_config &config = state(d).tu->physical_device->ubwc_config;
    const uint32_t pages = tileBytes / pageBytes, start = fdl_surface_offset(&layout, tile.level, tile.slice) / pageBytes;
    if (tile.level >= tailOf(image, tileBytes).firstLevel) {
        const uint32_t end = DIV_ROUND_UP(tailBytes(layout, tile.level), pageBytes);       // the next slice is right behind it
        for (uint32_t i = 0, page = tile.x * pages; i < pages && page + i < end; i++)
            out->push_back({start + page + i, memory + i});
        return;
    }
    // Each page is a macrotile, and rows of them follow each other, but for the swizzle: see tu_bind_sparse_image.
    uint32_t width, height;
    fdl6_get_ubwc_macrotile_size(&layout, &width, &height);
    const TileShape shape = tileShape(layout.cpp, tileBytes);
    const uint32_t pitch = fdl_pitch(&layout, tile.level) / (width * layout.cpp);
    const uint32_t rows = layout.slices[tile.level].size0 / (pitch * pageBytes);
    const uint32_t mask = fdl6_get_bank_mask(&layout, tile.level, &config), shift = fdl6_get_bank_shift(&config) - 12;
    const uint32_t across = shape.width / width, down = shape.height / height;
    for (uint32_t i = 0; i < pages; i++) {
        const uint32_t x = tile.x * across + i % across, y = tile.y * down + i / across;
        if (x < pitch && y < rows)                     // a tile at an edge may be larger than the image is there
            out->push_back({start + y * pitch + (x ^ (y & mask) << shift), memory + i});
    }
}

}  // namespace adreno
