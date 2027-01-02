// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by backend_test.cpp. Real A735 Turnip command recording with a
// fake kernel. The fake GPU never draws; timestamps below are test inputs.
static void geometryOnMuyu(Queue *queue) {
    constexpr VkExtent2D extent{1024, 640};
    constexpr VkRect2D area{{0, 0}, extent};
    constexpr uint32_t indices = 160u * 160u * 6u;
    const Picture color = picture(extent.width, extent.height);
    const Picture z = picture(extent.width, extent.height, VK_FORMAT_D16_UNORM);
    const auto index = allocation(indices * 4u);
    const auto pipeline = graphics("fragment0", false, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_D16_UNORM,
                                   VK_FORMAT_UNDEFINED, nullptr, true);
    const auto makePass = [&](uint32_t count, VkIndexType type, bool load, bool mix) {
        VkCommandBuffer cb = commands();
        VkRenderingAttachmentInfo rt = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = color.view,
                                         .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                         .loadOp = load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR,
                                         .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingAttachmentInfo depth = rt;
        depth.imageView = z.view;
        depth.clearValue.depthStencil.depth = 1;
        VkRenderingInfo info = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = area, .layerCount = 1,
                                .colorAttachmentCount = 1, .pColorAttachments = &rt, .pDepthAttachment = &depth};
        vkCmdBeginRendering(cb, &info);
        const VkViewport vp = {0, 0, float(extent.width), float(extent.height), 0, 1};
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &area);
        vkCmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
        bindIndices(cb, {index.address, index.bytes}, type);
        for (uint32_t i = 0; i < 3; ++i) {
            const uint32_t push[shader::pushConstantBytes(false) / 4] = {i};
            vkCmdPushConstants(cb, device->layout, VK_SHADER_STAGE_ALL, 0, sizeof(push), push);
            if (mix && !i) vkCmdDraw(cb, 3, 1, 0, 0);
            else vkCmdDrawIndexed(cb, count, 1, 0, 0, 0);
        }
        vkCmdEndRendering(cb);
        CHECK(run(queue, cb));
        return cb;
    };
    const auto *tu = tu_device_from_handle(device->handle);
    const uint64_t fence = tu->global_bo->iova + gb_offset(autotune_fence);
    CHECK(tu->physical_device->gmem_size == 0x180000u);
    // Write only into fake kernel buffers. The inputs are deterministic
    // and cover both directions of the rendering-mode decision.
    auto store = [](uint64_t address, const auto &value) {
        const auto *bo = fake::find(address);
        CHECK(bo && bo->memory && address >= bo->iova && address - bo->iova + sizeof(value) <= bo->bytes);
        memcpy(bo->memory + (address - bo->iova), &value, sizeof(value));
    };
    struct SeenPass { unsigned tiles = 0, draws = 0, stamps = 0, dwords = 0; };
    auto sample = [&](uint32_t count, VkIndexType type, bool load = false, bool mix = false) {
        auto cb = makePass(count, type, load, mix);
        SeenPass seen;
        std::vector<uint64_t> stamps;
        uint32_t signal = 0;
        Streams streams([&](const Packet &pkt) {
            const auto &p = pkt.payload;
            if (pkt.opcode == CP_SET_MARKER && (p[0] & A6XX_CP_SET_MARKER_0_MODE__MASK) == RM6_BIN_RENDER_START)
                ++seen.tiles;
            if (pkt.opcode == CP_DRAW_INDX_OFFSET && p.size() == 7 && p[2] == count) {
                CHECK(p[1] == 1 && p[3] == 0 && (p[4] | uint64_t(p[5]) << 32) == index.address);
                ++seen.draws;
            }
            if (pkt.opcode == CP_REG_TO_MEM && p.size() == 3 && (p[0] & CP_REG_TO_MEM_0_IS_64B) &&
                (p[0] & CP_REG_TO_MEM_0_REG__MASK) == REG_A6XX_CP_ALWAYS_ON_COUNTER) {
                ++seen.stamps;
                stamps.push_back(p[1] | uint64_t(p[2]) << 32);
            }
            if (pkt.opcode == CP_EVENT_WRITE7 && p.size() == 4 && (p[1] | uint64_t(p[2]) << 32) == fence)
                signal = p[3];
        });
        const auto &job = fake::jobs.back();
        for (const auto &ib : job.ibs) seen.dwords += ib.dwords;
        streams.run(job);
        CHECK(seen.draws == (mix ? 2u : 3u) * (1u + seen.tiles));
        if (seen.stamps) {
            CHECK(signal && (seen.stamps == 2u || seen.stamps == 4u));
            // Fabricate a slower binning workload for 32-bit, the opposite
            // for 16-bit. The two histories must not contaminate one another.
            // For 16-bit indices BV and BR overlap for 100 ticks. The
            // tiled path costs 200 ticks, beating 240 ticks direct. Double
            // counting would select the wrong winner (300 versus 240).
            const uint64_t separate[] = {100u, 200u, 300u, 400u};
            const uint64_t concurrent[] = {100u, 250u, 150u, 300u};
            for (unsigned i = 0; i < seen.stamps; ++i) {
                const uint64_t t = type == VK_INDEX_TYPE_UINT32 ? separate[i] :
                                   seen.stamps == 2u && i == 1 ? 340u : concurrent[i];
                store(stamps[i], t);
            }
        }
        if (signal) store(fence, signal);
        recycle(device, cb);
        return seen;
    };
    const char *mode = std::getenv("TURNIP_METAL_GEOMETRY");
    if (!mode) mode = "auto";
    const bool adaptive = !std::strcmp(mode, "trace") || !std::strcmp(mode, "auto");
    const bool forcedDirect = !std::strcmp(mode, "sysmem");
    for (auto width : {VK_INDEX_TYPE_UINT32, VK_INDEX_TYPE_UINT16}) {
        unsigned probes = 0;
        for (unsigned i = 0; i < 20; ++i) {
            const auto p = sample(indices, width);
            if (p.stamps) ++probes;
            if (i == 0 || i == 1 || i == 19)
                printf("A735 synthetic %s bits=%u pass=%u tiles=%u indexed-packets=%u timestamps=%u top-level-words=%u\n",
                       mode, width == VK_INDEX_TYPE_UINT32 ? 32u : 16u, i, p.tiles, p.draws, p.stamps, p.dwords);
            if (adaptive) {
                if (i < 4) CHECK((p.tiles == 0) == (i == 1 || i == 2));
                if (i >= 14) {
                    CHECK(!p.stamps);
                    CHECK((p.tiles == 0) == (width == VK_INDEX_TYPE_UINT32));
                }
            } else {
                CHECK(!p.stamps && (p.tiles == 0) == forcedDirect);
            }
        }
        if (adaptive) CHECK(probes >= 10 && probes <= 14);
    }
    // Never override these, even with the explicit direct / tiled mode.
    const auto quad = sample(6, VK_INDEX_TYPE_UINT16);
    const auto load = sample(indices, VK_INDEX_TYPE_UINT32, true);
    const auto mixed = sample(indices, VK_INDEX_TYPE_UINT32, false, true);
    CHECK(!quad.stamps && !load.stamps && !mixed.stamps && quad.tiles && !load.tiles && mixed.tiles);
    vkDestroyPipeline(device->handle, pipeline, nullptr);
    free(device, index);
    destroy(z);
    destroy(color);
}
