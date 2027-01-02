namespace {
// An EDRAM tile's size in a target's pixels: 80x16 samples of 32 bits; 2x MSAA's samples are two
// rows of a pixel (80x8 pixels), 4x's two by two (40x8: Xenia's layout, as documentation). A 64-bit
// target's (16:16:16:16, fixed or float) samples take two 32-bit places each: half as wide.
bool wide_target(bool depth, u32 format) { return !depth && (format == 5 || format == 7 || format == 0xf); }

u32 tile_width(u32 msaa, bool wide) { return (msaa == 2 ? 40 : 80) >> (wide ? 1 : 0); }

u32 tile_height(u32 msaa) { return msaa ? 8 : 16; }
} // namespace

VkRenderPass xenos_renderer::colour_pass(VkFormat format, u32 msaa) {
    if (const auto found = colour_passes.find({format, msaa}); found != colour_passes.end()) return found->second;
    VkAttachmentDescription a{};
    a.format = format;
    a.samples = samples_of(msaa);
    a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &ref;
    // As pass_for's: after and before the attachments' other uses and copies.
    constexpr VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    constexpr VkAccessFlags access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkSubpassDependency dependencies[2]{};
    dependencies[0] = {VK_SUBPASS_EXTERNAL, 0, stages | VK_PIPELINE_STAGE_TRANSFER_BIT, stages, access | VK_ACCESS_TRANSFER_WRITE_BIT, access, 0};
    dependencies[1] = {0, VK_SUBPASS_EXTERNAL, stages, stages | VK_PIPELINE_STAGE_TRANSFER_BIT, access, access | VK_ACCESS_TRANSFER_READ_BIT, 0};
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &a;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &subpass;
    rpi.dependencyCount = 2;
    rpi.pDependencies = dependencies;
    VkRenderPass pass{};
    if (vkCreateRenderPass(device, &rpi, nullptr, &pass) != VK_SUCCESS) return VK_NULL_HANDLE;
    return colour_passes[{format, msaa}] = pass;
}

void xenos_renderer::copies_ahead() {
    if (test_env("XBOX360_COPIES_AHEAD") && test_env("XBOX360_COPIES_AHEAD")[0] == '0') return;
    const auto start = std::chrono::steady_clock::now();
    std::vector<VkFormat> colours;
    for (u32 format = 0; format < 16; ++format)
        if (const VkFormat host = color_format(format); std::ranges::find(colours, host) == colours.end()) colours.push_back(host);
    u32 made = 0;
    for (const u32 msaa : {0u, 1u, 2u})
        for (const bool source_ms : {false, true})
            for (const bool other_kind : {false, true}) {
                made += copy_pipeline(true, msaa, VK_FORMAT_UNDEFINED, source_ms, other_kind) != VK_NULL_HANDLE;
                if (stencil_by_bits) made += copy_pipeline(true, msaa, VK_FORMAT_UNDEFINED, source_ms, other_kind, true) != VK_NULL_HANDLE;
                for (const VkFormat colour : colours) made += copy_pipeline(false, msaa, colour, source_ms, other_kind) != VK_NULL_HANDLE;
            }
    for (const u32 msaa : {0u, 1u, 2u}) floor_pipeline(msaa);
    copy_pipelines_late = copy_pipelines_late_ns = 0;
    copies_made_ahead = true;
    job_now.copies = job_now.copies_ns = 0;
    std::fprintf(stderr, "[xenos] the %u pipelines that copy between targets built in %.0f ms\n", made,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
}

VkPipeline xenos_renderer::copy_pipeline(bool depth, u32 msaa, VkFormat format, bool source_ms, bool other_kind, bool stencil_bit) {
    const bool by_bits = depth && stencil_by_bits;
    const auto key = std::make_tuple(depth, msaa, depth ? VK_FORMAT_UNDEFINED : format, source_ms, other_kind, stencil_bit, by_bits);
    if (const auto found = copy_pipelines.find(key); found != copy_pipelines.end()) return found->second;
    const auto made_from = std::chrono::steady_clock::now();
    const VkRenderPass pass = depth ? pass_for(formats{}, msaa) : colour_pass(format, msaa);
    if (!pass) return VK_NULL_HANDLE;
    const bool ms = msaa != 0;
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, copy_modules[0], "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT,
                 copy_modules[1 + (by_bits ? (other_kind ? 20 : 16) : depth ? (other_kind ? 12 : 4) : other_kind ? 8 : 0) + (ms ? 2 : 0) + (source_ms ? 1 : 0)], "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    // Each sample its own invocation (the shader reads gl_SampleID): the source's same sample.
    VkPipelineMultisampleStateCreateInfo multisample = multisample_of(vk, msaa);
    multisample.sampleShadingEnable = ms ? VK_TRUE : VK_FALSE;
    multisample.minSampleShading = 1.0f;
    // Depth and stencil written as they come (the stencil exported), whatever is there.
    VkPipelineDepthStencilStateCreateInfo depth_stencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (depth) {
        depth_stencil.depthTestEnable = depth_stencil.depthWriteEnable = VK_TRUE;
        depth_stencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        depth_stencil.stencilTestEnable = VK_TRUE;
        depth_stencil.front = {VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_COMPARE_OP_ALWAYS, 0xff, 0xff, 0};
        // By bits: the depth's draw puts the stencil at 0 (the reference above); a bit's leaves the depth, its write mask set at the draw.
        if (by_bits && stencil_bit) depth_stencil.depthWriteEnable = VK_FALSE, depth_stencil.front.reference = 0xff;
        depth_stencil.back = depth_stencil.front;
    }
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = depth ? 0 : 1;
    blend.pAttachments = &attachment;
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = by_bits && stencil_bit ? 3 : 2;
    dynamic.pDynamicStates = dynamic_states;
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.stageCount = 2;
    gi.pStages = stages;
    gi.pVertexInputState = &vertex;
    gi.pInputAssemblyState = &assembly;
    gi.pViewportState = &viewport;
    gi.pRasterizationState = &raster;
    gi.pMultisampleState = &multisample;
    gi.pDepthStencilState = &depth_stencil;
    gi.pColorBlendState = &blend;
    gi.pDynamicState = &dynamic;
    gi.layout = copy_layout;
    gi.renderPass = pass;
    VkPipeline p{};
    // XBOX360_STENCIL_BY_BITS, a test: 2 takes the export's pipelines as refused, 3 as made but null.
    static const char refuse_export = test_env("XBOX360_STENCIL_BY_BITS") ? test_env("XBOX360_STENCIL_BY_BITS")[0] : '\0';
    const bool refuse = depth && !by_bits && (refuse_export == '2' || refuse_export == '3');
    const VkResult r = refuse ? refuse_export == '2' ? VK_ERROR_UNKNOWN : VK_SUCCESS : vkCreateGraphicsPipelines(device, pipeline_cache, 1, &gi, nullptr, &p);
    // (A success and no pipeline is a refusal too: by all signs what Intel's driver on Windows answers for the export's.)
    if (r != VK_SUCCESS || !p) {
        p = VK_NULL_HANDLE;
        std::fprintf(stderr, "[xenos renderer] a copy's pipeline refused (%d%s): %s, msaa %u, source %s, %s\n", static_cast<int>(r), r == VK_SUCCESS ? ", a null handle" : "",
                     depth ? by_bits ? "depth, its stencil by bits" : "depth, its stencil exported" : "colour", msaa, source_ms ? "multisampled" : "single",
                     other_kind ? "of the other kind" : "of its kind");
        // A device may list the export and refuse a pipeline with it (Intel's on Windows): by bits from here on (draw_copies
        // takes its pipelines anew).
        if (depth && !by_bits) stencil_by_bits = true;
    }
    const u64 took = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - made_from).count());
    ++copy_pipelines_late, copy_pipelines_late_ns += took;
    ++job_now.copies, job_now.copies_ns += took;
    // (One made at a copy after those made ahead, each said: there should be none.)
    if (copies_made_ahead)
        std::fprintf(stderr, "[xenos] a pipeline that copies between targets made at its copy, %.1f ms: %s, msaa %u, host format %u, source %s, %s%s\n", static_cast<double>(took) / 1e6,
                     depth ? "depth" : "colour", msaa, static_cast<unsigned>(format), source_ms ? "multisampled" : "single", other_kind ? "of the other kind" : "of its kind",
                     stencil_bit ? ", a stencil bit" : "");
    return copy_pipelines[key] = p;
}

VkPipeline xenos_renderer::floor_pipeline(u32 msaa) {
    if (floor_pipelines[msaa]) return floor_pipelines[msaa];
    const std::array<std::span<const u32>, 2> code{std::span<const u32>(xenos_floor_vs_spv), std::span<const u32>(xenos_floor_fs_spv)};
    VkPipelineShaderStageCreateInfo stages[2]{};
    for (u32 i = 0; i < 2; ++i) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code[i].size_bytes();
        mi.pCode = code[i].data();
        if (!floor_modules[i] && vkCreateShaderModule(device, &mi, nullptr, &floor_modules[i]) != VK_SUCCESS) return VK_NULL_HANDLE;
        stages[i] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT, floor_modules[i], "main", nullptr};
    }
    VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    const VkPipelineMultisampleStateCreateInfo multisample = multisample_of(vk, msaa);
    VkPipelineDepthStencilStateCreateInfo depth_stencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.blendEnable = VK_TRUE;
    attachment.srcColorBlendFactor = attachment.dstColorBlendFactor = attachment.srcAlphaBlendFactor = attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    attachment.colorBlendOp = attachment.alphaBlendOp = VK_BLEND_OP_MAX;
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamic_states;
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.stageCount = 2;
    gi.pStages = stages;
    gi.pVertexInputState = &vertex;
    gi.pInputAssemblyState = &assembly;
    gi.pViewportState = &viewport;
    gi.pRasterizationState = &raster;
    gi.pMultisampleState = &multisample;
    gi.pDepthStencilState = &depth_stencil;
    gi.pColorBlendState = &blend;
    gi.pDynamicState = &dynamic;
    gi.layout = copy_layout;
    gi.renderPass = colour_pass(color_format(3), msaa);
    if (!gi.renderPass || vkCreateGraphicsPipelines(device, pipeline_cache, 1, &gi, nullptr, &floor_pipelines[msaa]) != VK_SUCCESS) return floor_pipelines[msaa] = VK_NULL_HANDLE;
    return floor_pipelines[msaa];
}

void xenos_renderer::floor_target(VkCommandBuffer cb, target &t) {
    const i32 x0 = std::max(t.below_x0, 0), y0 = std::max(t.below_y0, 0), x1 = std::min(t.below_x1, static_cast<i32>(t.width)), y1 = std::min(t.below_y1, static_cast<i32>(t.height));
    t.below_x0 = t.below_y0 = t.below_x1 = t.below_y1 = 0;
    if (x1 <= x0 || y1 <= y0) return;
    VkExtent2D extent{t.width, t.height};
    const VkPipeline p = floor_pipeline(t.msaa);
    const VkFramebuffer fb = p ? own_framebuffer(t, extent) : VK_NULL_HANDLE;
    if (!fb) {
        report_unmodelled("xenos renderer", "a 2:10:10:10 float target that may hold less than 0 after blending: read as it is (nothing could be drawn over it here)");
        return;
    }
    ++floored;
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = colour_pass(t.img.format, t.msaa);
    rbi.framebuffer = fb;
    rbi.renderArea = {{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport viewport{static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(x1 - x0), static_cast<float>(y1 - y0), 0.0f, 1.0f};
    vkCmdSetViewport(cb, 0, 1, &viewport);
    vkCmdSetScissor(cb, 0, 1, &rbi.renderArea);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    command_recording::forget_state(cb);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);
    phase(PHASE_OTHER);
}

VkImageView xenos_renderer::stencil_view(const target &t) {
    if (const auto found = stencil_views.find(t.img.handle); found != stencil_views.end()) return found->second;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = t.img.handle;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = t.img.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
    VkImageView view{};
    if (vkCreateImageView(device, &vi, nullptr, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
    return stencil_views[t.img.handle] = view;
}

void xenos_renderer::phase(phase_note next) {
    if (!phase_pool || 2 + phase_notes.size() >= PHASE_QUERIES) return;
    vkCmdWriteTimestamp(phase_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, phase_pool, static_cast<u32>(2 + phase_notes.size()));
    phase_notes.push_back(phase_now);
    phase_now = next;
}

bool xenos_renderer::whole_tiles(const target &t, const pixel_rect &area) {
    const i32 tw = static_cast<i32>(tile_width(t.msaa, wide_target(t.depth, t.format))), th = static_cast<i32>(tile_height(t.msaa));
    if (area.x0 < 0 || area.y0 < 0 || area.x1 <= area.x0 || area.y1 <= area.y0) return false;
    return !(area.x0 % tw) && !(area.y0 % th) && (!(area.x1 % tw) || area.x1 >= static_cast<i32>(t.width)) && (!(area.y1 % th) || area.y1 >= static_cast<i32>(t.height));
}

void xenos_renderer::fill_tiles(const target &t, const pixel_rect &area, const edram_fill &f) {
    const u32 tw = tile_width(t.msaa, wide_target(t.depth, t.format)), th = tile_height(t.msaa), per_row = (t.pitch + tw - 1) / tw;
    const u32 x1 = std::min(static_cast<u32>(area.x1), t.width), y1 = std::min(static_cast<u32>(area.y1), t.height);
    u64 marked = 0;
    target *loser = nullptr;
    for (u32 ty = static_cast<u32>(area.y0) / th; ty * th < y1; ++ty)
        for (u32 tx = static_cast<u32>(area.x0) / tw; tx * tw < x1 && tx < per_row; ++tx) {
            const u32 k = (t.base + ty * per_row + tx) % EDRAM_TILES;
            const u64 from = edram_owner[k];
            if (from && from != FILLED && from != marked) {
                if (const auto lost = targets.find(from); lost != targets.end()) lost->second.synced_at = 0, loser = &lost->second;
                else loser = nullptr;
                marked = from;
            }
            if (loser && from == marked && loser->words_tiles) loser->word_tile(k, false);
            edram_owner[k] = FILLED;
            edram_fills[k] = f;
            forget_owed(k);
        }
}

template <typename F>
bool xenos_renderer::fill_half(VkCommandBuffer cb, const target &t, const pixel_rect &area, VkImageAspectFlags aspect, const edram_fill &half, F &&end_pass) {
    const bool depth = aspect == VK_IMAGE_ASPECT_DEPTH_BIT;
    const u32 kept_bits = depth ? 0xffu : ~0xffu;
    if (!whole_tiles(t, area)) return false;
    const u32 tw = tile_width(t.msaa, false), th = tile_height(t.msaa), per_row = (t.pitch + tw - 1) / tw;
    const u32 x1 = std::min(static_cast<u32>(area.x1), t.width), y1 = std::min(static_cast<u32>(area.y1), t.height);
    const auto each = [&](const auto &f) {
        for (u32 ty = static_cast<u32>(area.y0) / th; ty * th < y1; ++ty)
            for (u32 tx = static_cast<u32>(area.x0) / tw; tx * tw < x1 && tx < per_row; ++tx)
                if (!f((t.base + ty * per_row + tx) % EDRAM_TILES)) return false;
        return true;
    };
    u64 known = 0;
    if (!each([&](u32 k) {
            const u64 from = edram_owner[k];
            if (from == FILLED) return edram_fills[k].depth;
            if (from == known) return from != 0;
            const auto it = targets.find(from);
            if (it == targets.end() || !it->second.depth) return false;
            known = from;
            return true;
        }))
        return false;
    std::map<u64, std::vector<VkRect2D>> rects;
    each([&](u32 k) {
        const u64 from = edram_owner[k];
        if (from == FILLED) {
            edram_fill &f = edram_fills[k];
            if (depth) f.z = half.z;
            else f.stencil = half.stencil;
            f.raw[0] = f.raw[1] = (f.raw[0] & kept_bits) | (half.raw[0] & ~kept_bits);
            return true;
        }
        target &u = targets.find(from)->second;
        if (depth && u.words_tiles) u.word_tile(k, false);
        const u32 utw = tile_width(u.msaa, false), uth = tile_height(u.msaa), u_row = (u.pitch + utw - 1) / utw, at = (k + EDRAM_TILES - u.base % EDRAM_TILES) % EDRAM_TILES;
        const u32 ux = at % u_row * utw, uy = at / u_row * uth;
        if (ux >= u.width || uy >= u.height) return true;
        const VkRect2D r{{static_cast<i32>(ux), static_cast<i32>(uy)}, {std::min(utw, u.width - ux), std::min(uth, u.height - uy)}};
        auto &list = rects[from];
        if (!list.empty() && list.back().offset.y == r.offset.y && list.back().offset.x + static_cast<i32>(list.back().extent.width) == r.offset.x)
            list.back().extent.width += r.extent.width;
        else list.push_back(r);
        return true;
    });
    for (auto &[key, list] : rects) {
        target &u = targets.find(key)->second;
        std::vector<VkClearRect> at; // (rows of one span joined)
        for (const VkRect2D &r : list) {
            const auto above = std::find_if(at.begin(), at.end(), [&](const VkClearRect &p) {
                return p.rect.offset.x == r.offset.x && p.rect.extent.width == r.extent.width && p.rect.offset.y + static_cast<i32>(p.rect.extent.height) == r.offset.y;
            });
            if (above != at.end()) above->rect.extent.height += r.extent.height;
            else at.push_back({r, 0, 1});
        }
        VkExtent2D extent{u.width, u.height};
        const VkFramebuffer fb = own_framebuffer(u, extent);
        if (!fb) {
            report_unmodelled("xenos renderer", "a depth target's own framebuffer could not be made: its depth or stencil not cleared");
            continue;
        }
        end_pass();
        phase(phase_note{PHASE_CLEAR, static_cast<u8>(u.samples), static_cast<u16>(u.width), static_cast<u16>(u.height), static_cast<u32>(at.size()), u.img.format});
        VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rbi.renderPass = pass_for(formats{}, u.msaa);
        rbi.framebuffer = fb;
        rbi.renderArea = {{0, 0}, extent};
        vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        VkClearAttachment a{aspect, 0, {}};
        fill_value(u, half, a.clearValue);
        if (depth && u.depth_format != t.depth_format) { // (the same word, read in this one's format)
            const u32 d = half.raw[0] >> 8;
            a.clearValue.depthStencil.depth = u.depth_format ? std::min(1.0f, from_20e4(d)) : static_cast<float>(d) / 16777215.0f;
        }
        vkCmdClearAttachments(cb, 1, &a, static_cast<u32>(at.size()), at.data());
        vkCmdEndRenderPass(cb);
        phase(PHASE_OTHER);
    }
    ++(depth ? depth_fills : stencil_fills);
    return true;
}

bool xenos_renderer::colour_fill(u32 format, const std::array<float, 4> &v, edram_fill &f) const {
    f = {};
    f.format = format;
    const auto clamped = [](float x, float lo, float hi) { return std::isnan(x) ? 0.0f : std::clamp(x, lo, hi); };
    const auto unorm = [&](float x, float most) { return static_cast<u32>(std::nearbyint(clamped(x, 0.0f, 1.0f) * most)); };
    const auto each = [&](auto &&of) { for (u32 i = 0; i < 4; ++i) f.v[i] = of(v[i]); };
    switch (format) {
        case 0:
            each([&](float x) { return clamped(x, 0.0f, 1.0f); });
            for (u32 i = 0; i < 4; ++i) f.raw[0] |= unorm(v[i], 255.0f) << (8 * i);
            break;
        case 1: // gamma: its curve's two ends alone
            for (u32 i = 0; i < 3; ++i)
                if (v[i] != 0.0f && v[i] != 1.0f) return false;
            each([&](float x) { return clamped(x, 0.0f, 1.0f); });
            for (u32 i = 0; i < 4; ++i) f.raw[0] |= unorm(v[i], 255.0f) << (8 * i);
            break;
        case 2:
            each([&](float x) { return clamped(x, 0.0f, 1.0f); });
            f.raw[0] = unorm(v[0], 1023.0f) | unorm(v[1], 1023.0f) << 10 | unorm(v[2], 1023.0f) << 20 | unorm(v[3], 3.0f) << 30;
            break;
        case 3: case 0xc:
            each([&](float x) { return clamped(x, 0.0f, 31.875f); });
            for (u32 i = 0; i < 3; ++i) {
                u32 bits = 0;
                while (bits < 1023 && from_7e3(bits) < f.v[i]) ++bits;
                if (from_7e3(bits) != f.v[i]) return false; // (a value of its steps only)
                f.raw[0] |= bits << (10 * i);
            }
            f.raw[0] |= unorm(v[3], 3.0f) << 30;
            break;
        case 4: case 5: {
            each([&](float x) { return clamped(x, -32.0f, 32.0f); });
            u16 h[4];
            for (u32 i = 0; i < 4; ++i) h[i] = static_cast<u16>(static_cast<i16>(std::nearbyint(f.v[i] / 32.0f * 32767.0f)));
            f.raw = {h[0] | u32{h[1]} << 16, h[2] | u32{h[3]} << 16};
        } break;
        case 6: case 7: {
            f.v = v;
            u32 h[4];
            for (u32 i = 0; i < 4; ++i) h[i] = float_to_half(v[i]);
            f.raw = {h[0] | h[1] << 16, h[2] | h[3] << 16};
        } break;
        case 0xe: f.v = v, f.raw[0] = std::bit_cast<u32>(v[0]); break;
        case 0xf: f.v = v, f.raw = {std::bit_cast<u32>(v[0]), std::bit_cast<u32>(v[1])}; break;
        default: return false;
    }
    if (!wide_target(false, format)) f.raw[1] = f.raw[0];
    return true;
}

bool xenos_renderer::fill_value(const target &t, const edram_fill &f, VkClearValue &value) const {
    value = {};
    if (t.depth && f.depth) {
        value.depthStencil = {f.z, f.stencil};
        return true;
    }
    if (!t.depth && !f.depth && t.format == f.format) {
        std::copy(f.v.begin(), f.v.end(), value.color.float32);
        return true;
    }
    if (!(wide_target(t.depth, t.format)) && f.raw[0] != f.raw[1]) return false; // (its two words by turns)
    const u32 lo = f.raw[0], hi = f.raw[1];
    if (t.depth) {
        value.depthStencil = {t.depth_format ? std::min(1.0f, from_20e4(lo >> 8)) : static_cast<float>(lo >> 8) / 16777215.0f, lo & 0xff};
        return true;
    }
    float *const v = value.color.float32;
    switch (t.format) {
        case 0:
            for (u32 i = 0; i < 4; ++i) v[i] = static_cast<float>((lo >> (8 * i)) & 0xff) / 255.0f;
            return true;
        case 1:
            for (u32 i = 0; i < 4; ++i) {
                const float g = static_cast<float>((lo >> (8 * i)) & 0xff);
                // (xenos_gamma_to_linear's curve, for a target that holds linear values.)
                v[i] = i == 3 || !gamma_as_linear ? g / 255.0f : g < 64.0f ? g / 1024.0f : g < 96.0f ? (g - 32.0f) / 512.0f : g < 192.0f ? (g - 64.0f) / 256.0f : (g - 128.0f) / 128.0f;
            }
            return true;
        case 2: case 3: case 0xc:
            for (u32 i = 0; i < 3; ++i) v[i] = t.format == 2 ? static_cast<float>((lo >> (10 * i)) & 0x3ff) / 1023.0f : from_7e3((lo >> (10 * i)) & 0x3ff);
            v[3] = static_cast<float>(lo >> 30) / 3.0f;
            return true;
        case 4: case 5:
            for (u32 i = 0; i < 4; ++i) v[i] = std::max(-1.0f, static_cast<i16>((i < 2 ? lo : hi) >> (16 * (i & 1))) / 32767.0f) * 32.0f;
            return true;
        case 6: case 7:
            for (u32 i = 0; i < 4; ++i) v[i] = half_to_float(static_cast<u16>((i < 2 ? lo : hi) >> (16 * (i & 1))));
            return true;
        case 0xe: v[0] = std::bit_cast<float>(lo); return true;
        case 0xf: v[0] = std::bit_cast<float>(lo), v[1] = std::bit_cast<float>(hi); return true;
        default: return false;
    }
}

VkRenderPass xenos_renderer::clearing_pass(const target &t) {
    const std::pair key{t.depth ? VK_FORMAT_UNDEFINED : t.img.format, t.msaa};
    if (const auto found = clearing_passes.find(key); found != clearing_passes.end()) return found->second;
    const VkImageLayout layout = t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentDescription a{};
    a.format = t.depth ? depth_format : t.img.format;
    a.samples = t.samples;
    a.loadOp = a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    a.storeOp = a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.initialLayout = a.finalLayout = layout;
    const VkAttachmentReference ref{0, layout};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (t.depth) subpass.pDepthStencilAttachment = &ref;
    else subpass.colorAttachmentCount = 1, subpass.pColorAttachments = &ref;
    constexpr VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    constexpr VkAccessFlags access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    const VkSubpassDependency dependencies[2] = {
        {VK_SUBPASS_EXTERNAL, 0, stages | VK_PIPELINE_STAGE_TRANSFER_BIT, stages, access | VK_ACCESS_TRANSFER_WRITE_BIT, access, 0},
        {0, VK_SUBPASS_EXTERNAL, stages, stages | VK_PIPELINE_STAGE_TRANSFER_BIT, access, access | VK_ACCESS_TRANSFER_READ_BIT, 0}};
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &a;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &subpass;
    rpi.dependencyCount = 2;
    rpi.pDependencies = dependencies;
    VkRenderPass pass{};
    if (vkCreateRenderPass(device, &rpi, nullptr, &pass) != VK_SUCCESS) return VK_NULL_HANDLE;
    return clearing_passes[key] = pass;
}

bool xenos_renderer::clear_filled(VkCommandBuffer cb, const target &t, const std::vector<std::pair<edram_fill, std::vector<VkRect2D>>> &fills) {
    const VkImageLayout kept = t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAccessFlags kept_access = t.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                              : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    const VkPipelineStageFlags kept_stage = t.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                    : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkImageAspectFlags aspect = t.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkClearValue value{};
    // The whole image: a clear of it (a GPU with compressed targets marks it so and writes no pixel), or the pass below
    // (fill_in_pass).
    bool whole = false;
    if (fills.size() == 1 && fills[0].second.size() == 1) {
        const VkRect2D &r = fills[0].second[0];
        whole = !r.offset.x && !r.offset.y && r.extent.width >= t.width && r.extent.height >= t.height;
        if (whole && !fill_in_pass) {
            if (!fill_value(t, fills[0].first, value)) return false;
            target_barrier(cb, t, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_WRITE_BIT, kept_stage,
                    VK_PIPELINE_STAGE_TRANSFER_BIT);
            const VkImageSubresourceRange all{aspect, 0, 1, 0, 1};
            if (t.depth) vkCmdClearDepthStencilImage(cb, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value.depthStencil, 1, &all);
            else vkCmdClearColorImage(cb, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value.color, 1, &all);
            target_barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept, VK_ACCESS_TRANSFER_WRITE_BIT, kept_access, VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
            ++fill_clears_whole;
            return true;
        }
    }
    VkExtent2D extent{t.width, t.height};
    const VkFramebuffer fb = own_framebuffer(t, extent);
    if (!fb) return false;
    i32 x0 = static_cast<i32>(t.width), y0 = static_cast<i32>(t.height), x1 = 0, y1 = 0;
    for (const auto &[f, rects] : fills)
        for (const VkRect2D &r : rects) {
            x0 = std::min(x0, r.offset.x), y0 = std::min(y0, r.offset.y);
            x1 = std::max(x1, r.offset.x + static_cast<i32>(r.extent.width)), y1 = std::max(y1, r.offset.y + static_cast<i32>(r.extent.height));
        }
    // (A whole fill's rectangle may reach past the target.)
    if (whole) x0 = y0 = 0, x1 = static_cast<i32>(t.width), y1 = static_cast<i32>(t.height);
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = t.depth ? pass_for(formats{}, t.msaa) : colour_pass(t.img.format, t.msaa);
    rbi.framebuffer = fb;
    rbi.renderArea = {{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
    // XBOX360_LOAD_CLEAR=0 (a test's): a whole one by a rectangle within the pass too.
    static const bool by_load = !(test_env("XBOX360_LOAD_CLEAR") && test_env("XBOX360_LOAD_CLEAR")[0] == '0');
    if (const VkRenderPass clearing = whole && by_load ? clearing_pass(t) : VK_NULL_HANDLE; clearing && extent.width == t.width && extent.height == t.height) {
        if (!fill_value(t, fills[0].first, value)) return false;
        rbi.renderPass = clearing;
        rbi.clearValueCount = 1;
        rbi.pClearValues = &value;
        vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdEndRenderPass(cb);
        ++fill_clears_whole;
        return true;
    }
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    bool all_held = true;
    for (const auto &[f, rects] : fills) {
        VkClearAttachment a{aspect, 0, {}};
        if (!fill_value(t, f, a.clearValue)) {
            all_held = false;
            continue;
        }
        std::vector<VkClearRect> at;
        for (const VkRect2D &r : rects) at.push_back({r, 0, 1});
        if (whole) at = {{{{0, 0}, {t.width, t.height}}, 0, 1}};
        vkCmdClearAttachments(cb, 1, &a, static_cast<u32>(at.size()), at.data());
    }
    vkCmdEndRenderPass(cb);
    ++(whole ? fill_clears_whole : fill_clears);
    return all_held;
}

VkFramebuffer xenos_renderer::own_framebuffer(const target &t, VkExtent2D &extent) {
    if (t.depth) {
        std::string error;
        return framebuffer_for(colors{}, t, extent, error);
    }
    // The colour target alone (no depth target of its size is at hand).
    std::array<VkImage, 5> key{};
    key[0] = t.img.handle;
    if (const auto found = framebuffers.find(key); found != framebuffers.end()) return found->second;
    const VkRenderPass pass = colour_pass(t.img.format, t.msaa);
    if (!pass) return VK_NULL_HANDLE;
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = pass;
    fi.attachmentCount = 1;
    fi.pAttachments = &t.img.view;
    fi.width = t.width;
    fi.height = t.height;
    fi.layers = 1;
    VkFramebuffer fb{};
    if (vkCreateFramebuffer(device, &fi, nullptr, &fb) != VK_SUCCESS) return VK_NULL_HANDLE;
    return framebuffers[key] = fb;
}

void xenos_renderer::owe_tiles(target &surface, target &owner, const pixel_rect &r, bool held) {
    for (const u32 k : view_tiles) {
        if (!edram_owed[k]) ++edram_owed_tiles;
        edram_owed[k] = surface.key;
        edram_owed_held[k] = held;
    }
    const auto [at, fresh] = owed_rects.try_emplace(surface.key, r);
    if (!fresh) at->second = {std::min(at->second.x0, r.x0), std::min(at->second.y0, r.y0), std::max(at->second.x1, r.x1), std::max(at->second.y1, r.y1)};
    // (Neither's next sync by its synced rectangle alone: the owner's meets the tiles, the surface's does not hold them.)
    owner.synced_at = 0;
    surface.synced_at = 0;
    ++owed_marked;
}

// The trip a view's resolve left owed (edram_owed): the surface takes its owed tiles, by the copy the resolve would have
// made (those it holds already, as they are), and whoever needs them next has them from it.
template <typename F>
void xenos_renderer::settle_owed(VkCommandBuffer cb, u64 surface, F &&end_pass) {
    const auto found = targets.find(surface);
    const auto rect = owed_rects.find(surface);
    if (found == targets.end() || rect == owed_rects.end()) {
        for (u32 k = 0; k < EDRAM_TILES; ++k)
            if (edram_owed[k] == surface) forget_owed(k);
        if (rect != owed_rects.end()) owed_rects.erase(rect);
        return;
    }
    target &s = found->second;
    const pixel_rect r = rect->second;
    owed_rects.erase(rect);
    const u32 tw = tile_width(s.msaa, wide_target(s.depth, s.format)), th = tile_height(s.msaa), per_row = (s.pitch + tw - 1) / tw;
    if (!per_row) return;
    // The rectangle's other tiles are not the surface's to take: its own for the walk, then their owners' again.
    std::vector<std::pair<u32, u64>> aside;
    bool carry = false;
    u64 marked = 0;
    for (u32 ty = static_cast<u32>(r.y0) / th; ty * th < static_cast<u32>(r.y1); ++ty)
        for (u32 tx = static_cast<u32>(r.x0) / tw; tx * tw < static_cast<u32>(r.x1) && tx < per_row; ++tx) {
            const u32 k = (s.base + ty * per_row + tx) % EDRAM_TILES;
            const u64 from = edram_owner[k];
            if (edram_owed[k] != surface) {
                if (from != s.key) aside.emplace_back(k, from), edram_owner[k] = s.key;
                continue;
            }
            forget_owed(k);
            if (from == s.key) continue;
            if (!edram_owed_held[k]) {
                carry = true;
                continue;
            }
            if (from && from != FILLED && from != marked) {
                if (const auto lost = targets.find(from); lost != targets.end()) lost->second.synced_at = 0;
                marked = from;
            }
            edram_owner[k] = s.key;
        }
    if (carry) {
        const u32 cause = sync_cause;
        sync_cause = 7;
        settling_owed = true;
        s.synced_at = 0;
        edram_sync(cb, s, r.x0, r.y0, r.x1, r.y1, end_pass, pixel_rect{});
        settling_owed = false;
        sync_cause = cause;
        ++owed_carried;
    }
    for (const auto &[k, owner] : aside) edram_owner[k] = owner;
    s.synced_at = 0;
    s.mirror_of = 0;
    ++owed_settled;
}

template <typename F>
void xenos_renderer::edram_sync(VkCommandBuffer cb, target &t, i32 x0, i32 y0, i32 x1, i32 y1, F &&end_pass, pixel_rect over) {
    const u32 tw = tile_width(t.msaa, wide_target(t.depth, t.format)), th = tile_height(t.msaa), per_row = (t.pitch + tw - 1) / tw;
    t.readied = ++readies;
    t.mirror_of = 0;
    x0 = std::clamp(x0, 0, static_cast<i32>(t.width));
    x1 = std::clamp(x1, x0, static_cast<i32>(t.width));
    y0 = std::clamp(y0, 0, static_cast<i32>(t.height));
    y1 = std::clamp(y1, y0, static_cast<i32>(t.height));
    if (x1 <= x0 || y1 <= y0 || !per_row) return;
    // Every tile its own already (none of its tiles taken since it synced a rectangle holding this
    // one: a target that takes a tile marks the one it took it from): nothing to copy. Walking the
    // tiles each draw had been ~9% of the render thread at BioShock Infinite's title screen (its
    // shadow targets 8192 rows tall, 7,000 tiles a draw).
    // XBOX360_DEBUG_FULL_SYNC=1 (a debugging aid): every sync walks its tiles.
    static const bool full_sync = test_env("XBOX360_DEBUG_FULL_SYNC") != nullptr;
    if (!full_sync && t.synced_at == edram_generation && x0 >= t.synced_x0 && y0 >= t.synced_y0 && x1 <= t.synced_x1 && y1 <= t.synced_y1) return;
    // Tiles owed a trip through a view's surface (edram_owed): one written whole here owes nothing; else the trip first.
    if (edram_owed_tiles && !settling_owed) {
        std::vector<u64> surfaces;
        for (u32 ty = static_cast<u32>(y0) / th; ty * th < static_cast<u32>(y1); ++ty)
            for (u32 tx = static_cast<u32>(x0) / tw; tx * tw < static_cast<u32>(x1) && tx < per_row; ++tx) {
                const u32 k = (t.base + ty * per_row + tx) % EDRAM_TILES;
                const u64 s = edram_owed[k];
                if (!s) continue;
                if (static_cast<i32>(tx * tw) >= over.x0 && static_cast<i32>(ty * th) >= over.y0 &&
                    static_cast<i32>(std::min(tx * tw + tw, t.width)) <= over.x1 && static_cast<i32>(std::min(ty * th + th, t.height)) <= over.y1) {
                    forget_owed(k);
                    ++owed_written_over;
                    continue;
                }
                if (std::find(surfaces.begin(), surfaces.end(), s) == surfaces.end()) surfaces.push_back(s);
            }
        for (const u64 s : surfaces) settle_owed(cb, s, end_pass);
    }
    u64 marked = 0;
    // The copies, by the target they come from; those from targets of another MSAA mode.
    std::map<u64, std::vector<VkImageCopy>> copies;
    std::vector<std::pair<edram_fill, std::vector<VkRect2D>>> fills;
    std::set<u64> reinterpreted, from_depth;
    // Sources whose bits go into this target in another encoding: colour_recode's code.
    std::map<u64, u32> recoded;
    // XBOX360_SYNC_TILES=1: each sync's tiles by source, copied and not carried over.
    static const bool tiles_log = test_env("XBOX360_SYNC_TILES") != nullptr;
    std::map<u64, std::pair<u32, u32>> tile_counts;
    const VkImageAspectFlags aspect = t.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    for (u32 ty = static_cast<u32>(y0) / th; ty * th < static_cast<u32>(y1); ++ty)
        for (u32 tx = static_cast<u32>(x0) / tw; tx * tw < static_cast<u32>(x1) && tx < per_row; ++tx) {
            const u32 k = (t.base + ty * per_row + tx) % EDRAM_TILES;
            const u64 from = edram_owner[k];
            if (from == t.key) continue;
            edram_owner[k] = t.key;
            if (t.words_tiles) t.word_tile(k, false);
            if (!from) continue;
            if (from == FILLED) {
                if (static_cast<i32>(tx * tw) >= over.x0 && static_cast<i32>(ty * th) >= over.y0 &&
                    static_cast<i32>(std::min(tx * tw + tw, t.width)) <= over.x1 && static_cast<i32>(std::min(ty * th + th, t.height)) <= over.y1) {
                    ++tiles_written_over;
                    continue;
                }
                if (tx * tw >= t.width || ty * th >= t.height) continue;
                const edram_fill &f = edram_fills[k];
                if (fills.empty() || !(fills.back().first == f)) {
                    const auto have = std::find_if(fills.begin(), fills.end(), [&](const auto &e) { return e.first == f; });
                    if (have == fills.end()) fills.push_back({f, {}});
                    else if (have != fills.end() - 1) std::iter_swap(have, fills.end() - 1);
                }
                auto &rects = fills.back().second;
                const VkRect2D r{{static_cast<i32>(tx * tw), static_cast<i32>(ty * th)}, {std::min(tw, t.width - tx * tw), std::min(th, t.height - ty * th)}};
                if (!rects.empty() && rects.back().offset.y == r.offset.y && rects.back().offset.x + static_cast<i32>(rects.back().extent.width) == r.offset.x)
                    rects.back().extent.width += r.extent.width;
                else rects.push_back(r);
                continue;
            }
            if (from != marked) {
                // Its synced rectangle no longer all its own.
                if (const auto lost = targets.find(from); lost != targets.end()) lost->second.synced_at = 0;
                marked = from;
            }
            if (static_cast<i32>(tx * tw) >= over.x0 && static_cast<i32>(ty * th) >= over.y0 &&
                static_cast<i32>(std::min(tx * tw + tw, t.width)) <= over.x1 && static_cast<i32>(std::min(ty * th + th, t.height)) <= over.y1) {
                ++tiles_written_over;
                continue;
            }
            const auto found = targets.find(from);
            if (found == targets.end()) continue;
            const bool words_there = found->second.words_tile[k];
            if (words_there) found->second.word_tile(k, false); // (another's now)
            const target &u = found->second;
            // A depth target's samples into an 8:8:8:8 colour target: their bits, by drawing (Direct3D
            // clears a colour target by writing depth and stencil over its EDRAM: BioShock Infinite's
            // light masks, each light's).
            const bool depth_bits = u.depth && word_kind(t) && (u.samples == t.samples || vk->sample_rate_shading);
            // An 8:8:8:8 colour target's samples into a depth target: their bits as depth and stencil,
            // by drawing (the stencil exported). Far Cry 3 puts its depth and stencil back into EDRAM
            // so, drawing them as colour over the depth target's tiles, and its lighting draws only
            // where that stencil is 1; not carried over, the lighting drew nowhere and the cleared
            // EDRAM under it showed white from the cage scene on.
            const bool colour_bits = word_kind(u) && t.depth && (u.samples == t.samples || vk->sample_rate_shading);
            // (A 64-bit target's tiles hold half the samples a 32-bit one's do: between those the
            // bits would have to be reinterpreted, which is not modelled.)
            // Tiles of a colour target of another kind of word (another format, or MSAA mode too): carried
            // over as bits, by drawing (colour_recode).
            const u32 recode = colour_recode(u, t);
            if (!depth_bits && !colour_bits && !recode && (u.depth != t.depth || u.img.format != t.img.format || wide_target(u.depth, u.format) != wide_target(t.depth, t.format) ||
                                (u.samples != t.samples && !vk->sample_rate_shading))) {
                // Each kind of pair said once, always: the source's depth bit, format and MSAA mode, the
                // destination's the same from bit 8; with the first pair's places.
                const u64 pair_kind = u64{u.depth} | u64{u.format & 15} << 1 | u64{u.msaa & 3} << 5 | u64{t.depth} << 8 |
                                      u64{t.format & 15} << 9 | u64{t.msaa & 3} << 13;
                report_unmodelled("xenos renderer", "EDRAM tiles a target of another kind, format, bit width or MSAA mode wrote last: not carried "
                                                    "over (no reinterpretation of its bits modelled; the value: the source's depth bit, format << 1, "
                                                    "MSAA << 5, the destination's the same from bit 8)", pair_kind);
                static std::set<u64> told;
                if (told.insert(pair_kind).second)
                    std::fprintf(stderr, "[xenos sync] not carried over: %s base %u pitch %u msaa %u format %u %ux%u -> %s base %u pitch %u msaa %u format %u %ux%u\n",
                                 u.depth ? "depth" : "colour", u.base, u.pitch, u.msaa, u.format, u.width, u.height, t.depth ? "depth" : "colour",
                                 t.base, t.pitch, t.msaa, t.format, t.width, t.height);
                if (tiles_log) ++tile_counts[from].second;
                // XBOX360_SYNC_LOG: each pair of targets once, with the cause.
                static const bool log = test_env("XBOX360_SYNC_LOG") != nullptr;
                static std::set<std::pair<u64, u64>> logged;
                if (log && logged.emplace(from, t.key).second)
                    std::fprintf(stderr, "[xenos sync] not carried over (cause %u): %s base %u pitch %u msaa %u format %u %ux%u -> %s base %u pitch %u msaa %u format %u %ux%u\n",
                                 sync_cause, u.depth ? "depth" : "colour", u.base, u.pitch, u.msaa, u.format, u.width, u.height,
                                 t.depth ? "depth" : "colour", t.base, t.pitch, t.msaa, t.format, t.width, t.height);
                continue;
            }
            // The two 2:10:10:10 encodings: their 10-bit fields carried over as bits, not values
            // (Dishonored's distortion writes its 7e3 scene's bits back as 2:10:10:10 inside its
            // particles' stencil, then draws on as 7e3).
            if (recode) recoded[from] = recode;
            const u32 utw = tile_width(u.msaa, wide_target(u.depth, u.format)), uth = tile_height(u.msaa), u_row = (u.pitch + utw - 1) / utw;
            const u32 uk = (k + EDRAM_TILES - u.base % EDRAM_TILES) % EDRAM_TILES;
            const u32 ux = uk % u_row * utw, uy = uk / u_row * uth, dx = tx * tw, dy = ty * th;
            if (ux >= u.width || uy >= u.height || dx >= t.width || dy >= t.height) continue;
            VkImageCopy r{};
            r.srcSubresource = r.dstSubresource = {aspect, 0, 0, 1};
            r.dstOffset = {static_cast<i32>(dx), static_cast<i32>(dy), 0};
            if (u.samples == t.samples && !depth_bits && !colour_bits) {
                r.srcOffset = {static_cast<i32>(ux), static_cast<i32>(uy), 0};
                r.extent = {std::min({tw, u.width - ux, t.width - dx}), std::min({th, u.height - uy, t.height - dy}), 1};
            } else {
                // Another MSAA mode over the same tiles (a 4x surface of half the width and height is
                // a single-sampled one's samples, for one): copied by drawing, sample by sample (the
                // copy's draws: xenos_edram_copy.frag). srcOffset holds the sample-space offset, the
                // extent the destination's pixels. A depth source's bits into colour the same way.
                reinterpreted.insert(from);
                if (depth_bits || colour_bits) from_depth.insert(from);
                // Between depth and colour each tile's halves are exchanged (xenos_edram_copy.frag): where the source's
                // width ends inside this tile, the other half of it lies beyond the source's host image, whose EDRAM
                // samples the image does not hold (read clamped to its edge).
                if ((depth_bits || colour_bits) && ux + utw > u.width)
                    report_unmodelled("xenos renderer", "EDRAM depth and colour bits carried over from a tile the source's width ends inside: the "
                                                        "tile's other half (exchanged between depth and colour) lies beyond the source's image, its "
                                                        "samples not held (read clamped to the image's edge; the value: the source's width)", u.width);
                static const bool log = test_env("XBOX360_SYNC_LOG") != nullptr;
                static std::set<std::pair<u64, u64>> logged;
                if (log && logged.emplace(from, t.key).second)
                    std::fprintf(stderr, "[xenos sync] %s carried over (cause %u): %s base %u pitch %u msaa %u format %u %ux%u -> base %u pitch %u msaa %u format %u %ux%u\n",
                                 depth_bits ? "depth's bits into colour" : colour_bits ? "colour's bits into depth" : "another MSAA mode", sync_cause, u.depth ? "depth" : "colour", u.base, u.pitch, u.msaa, u.format, u.width, u.height, t.base, t.pitch,
                                 t.msaa, t.format, t.width, t.height);
                const i32 usx = u.msaa == 2 ? 2 : 1, usy = u.msaa ? 2 : 1, dsx = t.msaa == 2 ? 2 : 1, dsy = t.msaa ? 2 : 1;
                r.srcOffset = {static_cast<i32>(ux) * usx - static_cast<i32>(dx) * dsx, static_cast<i32>(uy) * usy - static_cast<i32>(dy) * dsy, 0};
                const u32 wx = std::min({tw * dsx, (u.width - ux) * usx, (t.width - dx) * dsx}), wy = std::min({th * dsy, (u.height - uy) * usy, (t.height - dy) * dsy});
                r.extent = {wx / dsx, wy / dsy, 1};
                if (!r.extent.width || !r.extent.height) continue;
            }
            if (tiles_log) ++tile_counts[from].first;
            if (t.depth && (colour_bits || words_there)) {
                t.words_at = ++words_clock;
                t.word_tile(k, true);
            }
            // Joined to the region before where both continue it along a row (the source's place
            // less the destination's the same).
            auto &list = copies[from];
            if (!list.empty()) {
                VkImageCopy &p = list.back();
                const bool same_offset = u.samples == t.samples && !depth_bits && !colour_bits ? p.srcOffset.x - p.dstOffset.x == r.srcOffset.x - r.dstOffset.x &&
                                                                     p.srcOffset.y - p.dstOffset.y == r.srcOffset.y - r.dstOffset.y
                                                               : p.srcOffset.x == r.srcOffset.x && p.srcOffset.y == r.srcOffset.y;
                if (same_offset && p.dstOffset.y == r.dstOffset.y && p.extent.height == r.extent.height &&
                    p.dstOffset.x + static_cast<i32>(p.extent.width) == r.dstOffset.x) {
                    p.extent.width += r.extent.width;
                    continue;
                }
            }
            list.push_back(r);
        }
    if (tiles_log)
        for (const auto &[from, n] : tile_counts) {
            const auto found = targets.find(from);
            const target *u = found != targets.end() ? &found->second : nullptr;
            std::fprintf(stderr, "[edram tiles] batch %llu cause %u: into %s fmt %u base %u pitch %u msaa %u rect %d,%d-%d,%d from %s fmt %u base %u pitch %u msaa %u: "
                                 "%u copied%s, %u not carried over\n",
                         static_cast<unsigned long long>(batch_number), sync_cause, t.depth ? "depth" : "colour", t.format, t.base, t.pitch, t.msaa, x0, y0, x1, y1,
                         u && u->depth ? "depth" : "colour", u ? u->format : 0, u ? u->base : 0, u ? u->pitch : 0, u ? u->msaa : 0, n.first,
                         recoded.count(from) ? " (recoded)" : "", n.second);
        }
    t.synced_at = edram_generation;
    t.synced_x0 = x0, t.synced_y0 = y0, t.synced_x1 = x1, t.synced_y1 = y1;
    if (!fills.empty()) {
        // Rows of the same span joined.
        for (auto &[f, rects] : fills) {
            std::vector<VkRect2D> joined;
            for (const VkRect2D &r : rects) {
                const auto above = std::find_if(joined.begin(), joined.end(), [&](const VkRect2D &p) {
                    return p.offset.x == r.offset.x && p.extent.width == r.extent.width && p.offset.y + static_cast<i32>(p.extent.height) == r.offset.y;
                });
                if (above != joined.end()) above->extent.height += r.extent.height;
                else joined.push_back(r);
            }
            rects = std::move(joined);
        }
        end_pass();
        phase(phase_note{PHASE_CLEAR, static_cast<u8>(t.samples), static_cast<u16>(t.width), static_cast<u16>(t.height), static_cast<u32>(fills.size()), t.img.format & 0xffu});
        if (!clear_filled(cb, t, fills))
            report_unmodelled("xenos renderer", "EDRAM tiles a clear filled, used by a target its value has no way known to be held in: left as they were", t.format);
        phase(PHASE_OTHER);
    }
    if (copies.empty()) return;
    // Rows of the same span joined where both continue the one above: a few rectangles, not a
    // region per tile (each region is a copy of its own on Metal).
    for (auto &[from, regions] : copies) {
        std::vector<VkImageCopy> joined;
        const bool other_mode = reinterpreted.count(from) != 0;
        for (const auto &r : regions) {
            bool merged = false;
            for (auto &p : joined)
                if (p.dstOffset.x == r.dstOffset.x && p.extent.width == r.extent.width &&
                    (other_mode ? p.srcOffset.x == r.srcOffset.x && p.srcOffset.y == r.srcOffset.y
                                : p.srcOffset.x == r.srcOffset.x && p.srcOffset.y + static_cast<i32>(p.extent.height) == r.srcOffset.y) &&
                    p.dstOffset.y + static_cast<i32>(p.extent.height) == r.dstOffset.y) {
                    p.extent.height += r.extent.height;
                    merged = true;
                    break;
                }
            if (!merged) joined.push_back(r);
        }
        regions = std::move(joined);
        times.edram_copies += regions.size();
        recording_makeup[3] += static_cast<u32>(regions.size());
        ++recording_makeup[4];
    }
    end_pass();
    {
        u32 regions = 0;
        for (const auto &[from, list] : copies) regions += static_cast<u32>(list.size());
        const u32 from_pitch = targets.find(copies.begin()->first)->second.pitch;
        // XBOX360_SYNC_LOG=n: the first n syncs of 64 regions or more, and the draws that made them.
        static long sync_log = test_env("XBOX360_SYNC_LOG") ? std::atol(test_env("XBOX360_SYNC_LOG")) : 0;
        // XBOX360_SYNC_AFTER_DUMP=n: every sync (of any size) once a draw marked for a target dump has
        // been recorded (XBOX360_TARGET_DUMP, XBOX360_DUMP_VS, XBOX360_ZPD_DUMP), the next n of them.
        static long after_dump = test_env("XBOX360_SYNC_AFTER_DUMP") ? std::atol(test_env("XBOX360_SYNC_AFTER_DUMP")) : 0;
        const bool after = after_dump > 0 && dump_recorded;
        if (after) --after_dump;
        if ((sync_log > 0 && regions >= 64) || after) {
            if (!after) --sync_log;
            std::fprintf(stderr, "[edram sync] into %s base %u pitch %u msaa %u rect %d,%d-%d,%d from pitch %u (base %u): %u regions, cause %u",
                         t.depth ? "depth" : "colour", t.base, t.pitch, t.msaa, x0, y0, x1, y1, from_pitch,
                         targets.find(copies.begin()->first)->second.base, regions, sync_cause);
            if (const X::render_command *c = sync_command) {
                std::fprintf(stderr, "; draw prim %u count %u depthcontrol %08x stencil %08x colour mask %08x vte %08x clip %08x vport %g %g %g %g "
                                     "mode %08x",
                             c->initiator & 0x3f, c->initiator >> 16, c->reg(CTX::RB_DEPTHCONTROL), c->reg(CTX::RB_STENCILREFMASK),
                             c->reg(CTX::RB_COLOR_MASK), c->reg(CTX::PA_CL_VTE_CNTL), c->reg(CTX::PA_CL_CLIP_CNTL),
                             std::bit_cast<float>(c->reg(CTX::PA_CL_VPORT_XSCALE)), std::bit_cast<float>(c->reg(CTX::PA_CL_VPORT_XSCALE + 1)),
                             std::bit_cast<float>(c->reg(CTX::PA_CL_VPORT_XSCALE + 2)), std::bit_cast<float>(c->reg(CTX::PA_CL_VPORT_XSCALE + 3)),
                             c->reg(CTX::RB_MODECONTROL));
            }
            std::fprintf(stderr, "\n");
        }
        phase_note note{PHASE_EDRAM, static_cast<u8>(t.samples), static_cast<u16>(t.width), static_cast<u16>(t.height), regions,
                        (t.img.format & 0xffu) | u32{sync_cause} << 16 | std::min(from_pitch / 16, 255u) << 24};
        phase(note);
    }
    report_unmodelled("xenos renderer", "EDRAM shared: a target's tiles another target at overlapping EDRAM wrote last, copied in before it is used");
    for (const auto &[from, regions] : copies)
        if (target &u = targets.find(from)->second; u.below_x1) floor_target(cb, u);
    const VkImageLayout kept = t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAccessFlags kept_access = t.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                              : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    const VkPipelineStageFlags kept_stage = t.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                    : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    // Many regions: drawn in one pass, each pixel (each sample) read from its source's place.
    // XBOX360_EDRAM_BLITS=1: copied a region at a time always.
    static const bool blits = test_env("XBOX360_EDRAM_BLITS") != nullptr;
    u32 total = 0;
    for (const auto &[from, regions] : copies) total += static_cast<u32>(regions.size());
    // (What it could not do is said, the first 20 times: "it could not be done" alone told nobody why, on Intel's driver for Windows.)
    const auto cannot = [&](const char *what) {
        static int told = 0;
        if (++told <= 20)
            std::fprintf(stderr, "[xenos sync] a copy into %s base %u pitch %u msaa %u host format %u could not be drawn: %s\n", t.depth ? "depth" : "colour", t.base, t.pitch, t.msaa,
                     static_cast<unsigned>(t.img.format), what);
        return false;
    };
    const auto draw_copies = [&]() -> bool {
        // A pipeline by whether the source's depth goes into colour, and whether it is multisampled.
        VkPipeline pipelines[2][2]{};
        const auto take_pipelines = [&]() -> const char * {
            for (auto &row : pipelines) row[0] = row[1] = VK_NULL_HANDLE;
            for (const auto &[from, regions] : copies) {
                const bool source_ms = targets.find(from)->second.msaa != 0, bits = from_depth.count(from) != 0;
                VkPipeline &p = pipelines[bits][source_ms];
                if (!p && !(p = copy_pipeline(t.depth, t.msaa, t.img.format, source_ms, bits))) return "no pipeline";
                if (t.depth && stencil_by_bits && !copy_pipeline(true, t.msaa, t.img.format, source_ms, bits, true)) return "no pipeline for the stencil's bits";
            }
            return nullptr;
        };
        const bool by_bits_before = stencil_by_bits;
        const char *refused = take_pipelines();
        if (refused && stencil_by_bits != by_bits_before) refused = take_pipelines();
        if (refused) return cannot(refused);
        VkExtent2D extent{t.width, t.height};
        const VkFramebuffer fb = own_framebuffer(t, extent);
        if (!fb) return cannot("no framebuffer");
        buffer list;
        if (!make_buffer(VkDeviceSize{total} * 32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, list)) return cannot("no buffer");
        recording_made->buffers.push_back(list);
        // A source's layouts and accesses as it is kept and as it is read (a depth source of a colour
        // target's: its own).
        const auto readable_of = [](const target &u) {
            return u.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        };
        // Each source's set and regions (instances first to first + count).
        struct source_draw {
            const target *u;
            VkDescriptorSet set;
            u32 first, count;
        };
        std::vector<source_draw> sources;
        i32 *words = static_cast<i32 *>(list.mapped);
        u32 at = 0;
        i32 bx0 = static_cast<i32>(t.width), by0 = static_cast<i32>(t.height), bx1 = 0, by1 = 0;
        for (const auto &[from, regions] : copies) {
            const target &u = targets.find(from)->second;
            VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dai.descriptorPool = recording_pool;
            dai.descriptorSetCount = 1;
            dai.pSetLayouts = &copy_set_layout;
            VkDescriptorSet set{};
            if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) return cannot("no descriptor set");
            const VkImageView second = u.depth ? stencil_view(u) : u.img.view;
            if (!second) return cannot("no view of the stencil");
            const VkImageLayout readable = readable_of(u);
            const VkDescriptorImageInfo images[2] = {{vk->sampler_nearest, u.img.view, readable}, {vk->sampler_nearest, second, readable}};
            const VkDescriptorBufferInfo regions_info{list.handle, 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet writes[3]{};
            for (u32 i = 0; i < 3; ++i) {
                writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                writes[i].dstSet = set;
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1;
                writes[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                if (i < 2) writes[i].pImageInfo = &images[i];
                else writes[i].pBufferInfo = &regions_info;
            }
            vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);
            sources.push_back({&u, set, at, static_cast<u32>(regions.size())});
            // The sample grids (xenos_edram_copy.vert): the source's scale, then the destination's.
            const i32 usx = u.msaa == 2 ? 2 : 1, usy = u.msaa ? 2 : 1, dsx = t.msaa == 2 ? 2 : 1, dsy = t.msaa ? 2 : 1;
            const bool other_mode = reinterpreted.count(from) != 0;
            for (const VkImageCopy &r : regions) {
                i32 *w = words + 8 * at++;
                w[0] = r.dstOffset.x;
                w[1] = r.dstOffset.y;
                w[2] = static_cast<i32>(r.extent.width);
                w[3] = static_cast<i32>(r.extent.height);
                // In sample space: the same mode's pixel offset times its grid.
                w[4] = other_mode ? r.srcOffset.x : (r.srcOffset.x - r.dstOffset.x) * dsx;
                w[5] = other_mode ? r.srcOffset.y : (r.srcOffset.y - r.dstOffset.y) * dsy;
                w[6] = usx | usy << 4 | dsx << 8 | dsy << 12;
                const auto code = recoded.find(from);
                // The depth's format: a depth source's (its bits into colour), or the destination's (a
                // colour source's bits into depth).
                // Above it, the colour side's kind of word (word_kind).
                w[7] = static_cast<i32>(u.depth ? u.depth_format | word_kind(t) << 4
                                                : t.depth ? t.depth_format | word_kind(u) << 4 : code != recoded.end() ? code->second : 0);
                bx0 = std::min(bx0, r.dstOffset.x);
                by0 = std::min(by0, r.dstOffset.y);
                bx1 = std::max(bx1, r.dstOffset.x + static_cast<i32>(r.extent.width));
                by1 = std::max(by1, r.dstOffset.y + static_cast<i32>(r.extent.height));
            }
        }
        const VkAccessFlags read_access = VK_ACCESS_SHADER_READ_BIT;
        const auto source_barrier = [&](const target &u, bool to_read) {
            const VkImageLayout u_kept = u.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            const VkAccessFlags u_access = u.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                                   : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            const VkPipelineStageFlags u_stage = u.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                         : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            if (to_read) target_barrier(cb, u, u_kept, readable_of(u), u_access, read_access, u_stage, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            else target_barrier(cb, u, readable_of(u), u_kept, read_access, u_access, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, u_stage);
        };
        for (const source_draw &d : sources) source_barrier(*d.u, true);
        const VkRect2D area{{bx0, by0}, {static_cast<u32>(bx1 - bx0), static_cast<u32>(by1 - by0)}};
        VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rbi.renderPass = t.depth ? pass_for(formats{}, t.msaa) : colour_pass(t.img.format, t.msaa);
        rbi.framebuffer = fb;
        rbi.renderArea = area;
        vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        {
            const target *one[1] = {&t};
            census_pass(0, extent, one, 1);
        }
        ++recording_makeup[2];
        const VkViewport viewport{0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f};
        vkCmdSetViewport(cb, 0, 1, &viewport);
        vkCmdSetScissor(cb, 0, 1, &area);
        const float size[2] = {static_cast<float>(extent.width), static_cast<float>(extent.height)};
        vkCmdPushConstants(cb, copy_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof size, size);
        for (const source_draw &d : sources) {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines[d.u->depth != t.depth][d.u->msaa != 0]);
            command_recording::forget_state(cb);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, copy_layout, 0, 1, &d.set, 0, nullptr);
            const auto bit_is = [&](i32 bit) { vkCmdPushConstants(cb, copy_layout, VK_SHADER_STAGE_FRAGMENT_BIT, sizeof size, sizeof bit, &bit); };
            if (t.depth && stencil_by_bits) bit_is(-1);
            vkCmdDraw(cb, 4, d.count, 0, d.first);
            if (t.depth && stencil_by_bits) {
                ++stencil_bit_copies;
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, copy_pipeline(true, t.msaa, t.img.format, d.u->msaa != 0, d.u->depth != t.depth, true));
                command_recording::forget_state(cb);
                for (i32 bit = 0; bit < 8; ++bit) {
                    vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 1u << bit);
                    bit_is(bit);
                    vkCmdDraw(cb, 4, d.count, 0, d.first);
                }
            }
        }
        vkCmdEndRenderPass(cb);
        for (const source_draw &d : sources) source_barrier(*d.u, false);
        return true;
    };
    // Copies from another MSAA mode can only be drawn: dropped (reported) where they cannot be.
    // Into a target of 32-bit floats too, where nothing else can carry them (a copy keeps any bits, a shader's output may not keep a
    // NaN's or a denormal's): Hydro Thunder Hurricane clears each of its shadow maps, such a target, as a 4x one of half the size.
    // Left out (to 2027-01-01), each map kept the last one's shapes wherever nothing was drawn: palms' and huts' shadows on open water.
    const bool floats = !t.depth && (t.img.format == VK_FORMAT_R32_SFLOAT || t.img.format == VK_FORMAT_R32G32_SFLOAT);
    const bool can_draw = recording_pool && (vk->sample_rate_shading || (!t.msaa && reinterpreted.empty()));
    if ((!reinterpreted.empty() || !recoded.empty() || (!blits && total >= 8 && !floats)) && can_draw && draw_copies()) {
        phase(PHASE_OTHER);
        return;
    }
    // The other encoding's tiles are another host format: they can only be drawn.
    for (const auto &[from, code] : recoded) {
        report_unmodelled("xenos renderer", "EDRAM tiles a colour target of another kind of word wrote last: not carried over "
                                            "(it can only be drawn here, and that could not be done)", code);
        copies.erase(from);
    }
    if (copies.empty()) {
        phase(PHASE_OTHER);
        return;
    }
    for (const u64 from : reinterpreted) {
        report_unmodelled("xenos renderer", "EDRAM tiles a target of another MSAA mode wrote last: not carried over (it can only be drawn here, and that could not be done)");
        copies.erase(from);
    }
    target_barrier(cb, t, kept, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_WRITE_BIT, kept_stage,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
    for (auto &[from, regions] : copies) {
        const target &u = targets.find(from)->second;
        target_barrier(cb, u, kept, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_READ_BIT, kept_stage,
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdCopyImage(cb, u.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       static_cast<u32>(regions.size()), regions.data());
        target_barrier(cb, u, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept, VK_ACCESS_TRANSFER_READ_BIT, kept_access,
                VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
    }
    target_barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept, VK_ACCESS_TRANSFER_WRITE_BIT, kept_access,
            VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
    phase(PHASE_OTHER);
}

namespace {
// A colour target's host bytes a pixel (its image's format); a depth target's depth aspect is 4.
u32 host_bytes(VkFormat format) {
    return format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16
           : format == VK_FORMAT_R16G16B16A16_SFLOAT || format == VK_FORMAT_R16G16B16A16_UNORM || format == VK_FORMAT_R32G32_SFLOAT ? 8 : 4;
}
} // namespace

// A dump's seeds (edram_seeds): every target holding EDRAM's latest contents somewhere, read back
// once every batch before is done. A multisampled holder's tiles go first to a single-sampled twin
// over the same tiles (a 4x target of pitch P: one of pitch 2P and twice the rows; 2x: pitch P, twice
// the rows), copied sample for sample by edram_sync's draws, the twin holding them from then on (the
// running game's next draw into the holder copies them back, exactly).
bool xenos_renderer::snapshot_edram(const std::string &path, std::string &error) {
    submit_drain();
    complete(true);
    const auto kept_of = [](const target &t) {
        return t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    };
    const auto access_of = [](const target &t) -> VkAccessFlags {
        return t.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                       : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    };
    const auto stage_of = [](const target &t) -> VkPipelineStageFlags {
        return t.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                       : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    };
    // (A tile owed a view's trip, edram_owed, goes into the seeds as its owner holds it: finer than EDRAM's words by what
    // the trip would have rounded off, so a replay may begin a step of the last bit from the run there.)
    std::vector<u64> multisampled;
    for (const u64 key : edram_owner)
        if (key && std::find(multisampled.begin(), multisampled.end(), key) == multisampled.end())
            if (const auto it = targets.find(key); it != targets.end() && it->second.msaa) multisampled.push_back(key);
    u32 twinned = 0, not_twinned = 0;
    if (!multisampled.empty()) {
        // The twins made first: making or growing one records and waits on a command buffer of its own.
        std::vector<std::pair<u64, u64>> twins;
        for (const u64 key : multisampled) {
            const target &u = targets.find(key)->second;
            if (!vk->sample_rate_shading) {
                report_unmodelled("xenos renderer", "a dump's seeds: a multisampled target this host cannot copy sample by sample (left out: its tiles start as zeros in the replay)");
                ++not_twinned;
                continue;
            }
            const bool depth = u.depth;
            const u32 base = u.base, pitch = u.msaa == 2 ? 2 * u.pitch : u.pitch, format = u.format, rows = 2 * u.height, z = u.depth_format;
            target *twin = target_for(depth, base, pitch, 0, format, rows, error);
            if (!twin) return false;
            twin->depth_format = z;
            twins.emplace_back(key, twin->key);
        }
        in_flight &slot = slots[next_slot]; // free: every batch has retired
        vkResetDescriptorPool(device, slot.pool, 0);
        recording_pool = slot.pool;
        recording_made = &slot.made;
        const VkQueryPool timing = phase_pool;
        phase_pool = VK_NULL_HANDLE;
        VkCommandBuffer cb = vk->begin_oneshot();
        for (const auto &[from, to] : twins) {
            target &twin = targets.find(to)->second;
            const u32 tw = tile_width(0, wide_target(twin.depth, twin.format)), per_row = (twin.pitch + tw - 1) / tw;
            const auto held = [&](u32 ty, u32 tx) { return edram_owner[(twin.base + ty * per_row + tx) % EDRAM_TILES] == from; };
            for (u32 ty = 0; per_row && ty * 16 < twin.height; ++ty)
                for (u32 tx = 0; tx < per_row;) {
                    if (!held(ty, tx)) {
                        ++tx;
                        continue;
                    }
                    u32 end = tx + 1;
                    while (end < per_row && held(ty, end)) ++end;
                    edram_sync(cb, twin, static_cast<i32>(tx * tw), static_cast<i32>(ty * 16), static_cast<i32>(end * tw),
                               static_cast<i32>(ty * 16 + 16), [] {}, pixel_rect{});
                    tx = end;
                }
            ++twinned;
        }
        end_oneshot(cb);
        free_made(slot.made);
        vkResetDescriptorPool(device, slot.pool, 0);
        recording_pool = VK_NULL_HANDLE;
        recording_made = nullptr;
        phase_pool = timing;
    }
    // Each holder now single-sampled: its rows down to its last tile held, and each tile's holder.
    X::edram_seeds seeds;
    seeds.host_depth_format = static_cast<u32>(depth_format);
    std::vector<u64> keys;
    std::map<u64, u32> index;
    u32 held_tiles = 0;
    for (u32 k = 0; k < EDRAM_TILES; ++k) {
        const u64 key = edram_owner[k];
        const auto it = key ? targets.find(key) : targets.end();
        if (it == targets.end() || it->second.msaa) continue;
        const target &t = it->second;
        const u32 tw = tile_width(0, wide_target(t.depth, t.format)), per_row = (t.pitch + tw - 1) / tw;
        if (!per_row) continue;
        const auto [at, made] = index.try_emplace(key, static_cast<u32>(seeds.targets.size()));
        if (made) {
            X::edram_seeds::target s;
            s.depth = t.depth;
            s.base = t.base, s.pitch = t.pitch, s.format = t.format, s.depth_format = t.depth_format, s.width = t.width;
            s.bytes_per_pixel = t.depth ? 4 : host_bytes(t.img.format);
            seeds.targets.push_back(std::move(s));
            keys.push_back(key);
        }
        X::edram_seeds::target &s = seeds.targets[at->second];
        const u32 rel = (k + EDRAM_TILES - t.base % EDRAM_TILES) % EDRAM_TILES;
        s.rows = std::max(s.rows, std::min((rel / per_row + 1) * 16, t.height));
        seeds.owner[k] = at->second + 1;
        ++held_tiles;
    }
    struct read {
        buffer pixels, stencil;
    };
    std::vector<read> reads(keys.size());
    const auto free_reads = [&] {
        for (auto &r : reads) free_buffer(r.pixels), free_buffer(r.stencil);
    };
    VkCommandBuffer cb = vk->begin_oneshot();
    for (size_t n = 0; n < keys.size(); ++n) {
        const target &t = targets.find(keys[n])->second;
        const X::edram_seeds::target &s = seeds.targets[n];
        const VkDeviceSize count = VkDeviceSize{t.width} * s.rows;
        if (!make_buffer(count * s.bytes_per_pixel, VK_BUFFER_USAGE_TRANSFER_DST_BIT, reads[n].pixels) ||
            (t.depth && !make_buffer((count + 3) & ~VkDeviceSize{3}, VK_BUFFER_USAGE_TRANSFER_DST_BIT, reads[n].stencil))) {
            end_oneshot(cb);
            free_reads();
            error = "xenos renderer: no memory to read EDRAM's targets back";
            return false;
        }
        target_barrier(cb, t, kept_of(t), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, access_of(t), VK_ACCESS_TRANSFER_READ_BIT, stage_of(t),
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy r{};
        r.imageSubresource = {t.depth ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT} : VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}, 0, 0, 1};
        r.imageExtent = {t.width, s.rows, 1};
        vkCmdCopyImageToBuffer(cb, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, reads[n].pixels.handle, 1, &r);
        if (t.depth) {
            r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            vkCmdCopyImageToBuffer(cb, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, reads[n].stencil.handle, 1, &r);
        }
        target_barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept_of(t), VK_ACCESS_TRANSFER_READ_BIT, access_of(t),
                VK_PIPELINE_STAGE_TRANSFER_BIT, stage_of(t));
    }
    end_oneshot(cb);
    size_t bytes = 0;
    for (size_t n = 0; n < keys.size(); ++n) {
        X::edram_seeds::target &s = seeds.targets[n];
        const size_t count = size_t{s.width} * s.rows;
        vmaInvalidateAllocation(vk->allocator, reads[n].pixels.allocation, 0, VK_WHOLE_SIZE);
        const u8 *p = static_cast<const u8 *>(reads[n].pixels.mapped);
        s.pixels.assign(p, p + count * s.bytes_per_pixel);
        if (s.depth) {
            vmaInvalidateAllocation(vk->allocator, reads[n].stencil.allocation, 0, VK_WHOLE_SIZE);
            const u8 *q = static_cast<const u8 *>(reads[n].stencil.mapped);
            s.stencil.assign(q, q + count);
        }
        bytes += s.pixels.size() + s.stencil.size();
    }
    free_reads();
    if (!seeds.save(path, error)) return false;
    std::fprintf(stderr, "[xenos seeds] %zu targets hold %u of EDRAM's tiles (%u multisampled ones copied into single-sampled twins, %u left out): "
                         "%.1f MB to %s\n",
                 seeds.targets.size(), held_tiles, twinned, not_twinned, static_cast<double>(bytes) / 1048576.0, path.c_str());
    return true;
}

// A replay's EDRAM from a dump's seeds: each target made and filled, each tile's holder set, and
// nothing counted synced (each target brings its tiles in from their holders when next used).
bool xenos_renderer::seed_edram(const X::edram_seeds &seeds, std::string &error) {
    submit_drain();
    complete(true);
    std::vector<u64> keys(seeds.targets.size());
    u32 left_out = 0;
    for (size_t n = 0; n < seeds.targets.size(); ++n) {
        const X::edram_seeds::target &s = seeds.targets[n];
        const size_t count = size_t{s.width} * s.rows;
        // An 8:8:8:8 gamma target's seed as its bytes (a dump from before gamma_as_linear, or from a host
        // without it) into its 8:8:8:8 alias: the gamma target takes them from there, decoded (edram_sync).
        const u32 format = !s.depth && s.format == 1 && s.bytes_per_pixel == 4 ? 0 : s.format;
        // (A 2:10:10:10 unsigned normalised target's seeds from before its host format was 10:10:10:2:
        // half floats, packed as they are put in.)
        const bool fits = s.rows && s.width == s.pitch && s.pixels.size() == count * s.bytes_per_pixel &&
                          (s.depth ? seeds.host_depth_format == static_cast<u32>(depth_format) && s.stencil.size() == count
                                   : host_bytes(color_format(format)) == s.bytes_per_pixel || (format == 2 && s.bytes_per_pixel == 8));
        if (!fits) {
            report_unmodelled("xenos renderer", "a dump's seed target this host cannot take (another depth format or pixel size): left out, its tiles zeros");
            ++left_out;
            continue;
        }
        target *t = target_for(s.depth, s.base, s.pitch, 0, format, s.rows, error);
        if (!t) return false;
        t->depth_format = s.depth_format;
        keys[n] = t->key;
    }
    std::vector<buffer> staging;
    const auto free_staging = [&] {
        for (auto &b : staging) free_buffer(b);
    };
    const auto upload = [&](const std::vector<u8> &bytes) -> VkBuffer {
        buffer b;
        if (!make_buffer(std::max<size_t>(bytes.size(), 4), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, b)) return VK_NULL_HANDLE;
        std::memcpy(b.mapped, bytes.data(), bytes.size());
        vmaFlushAllocation(vk->allocator, b.allocation, 0, VK_WHOLE_SIZE);
        staging.push_back(b);
        return b.handle;
    };
    VkCommandBuffer cb = vk->begin_oneshot();
    for (size_t n = 0; n < keys.size(); ++n) {
        if (!keys[n]) continue;
        const X::edram_seeds::target &s = seeds.targets[n];
        const target &t = targets.find(keys[n])->second;
        std::vector<u8> packed;
        if (!s.depth && t.img.format == PACKED10_FORMAT && s.bytes_per_pixel == 8) {
            packed.resize(s.pixels.size() / 2);
            const auto unorm = [](u16 h, float steps) {
                const float v = half_to_float(h);
                return static_cast<u32>(std::nearbyint(std::clamp(std::isnan(v) ? 0.0f : v, 0.0f, 1.0f) * steps));
            };
            for (size_t i = 0; i < packed.size() / 4; ++i) {
                u16 h[4];
                std::memcpy(h, s.pixels.data() + 8 * i, 8);
                const u32 word = unorm(h[0], 1023.0f) | unorm(h[1], 1023.0f) << 10 | unorm(h[2], 1023.0f) << 20 | unorm(h[3], 3.0f) << 30;
                std::memcpy(packed.data() + 4 * i, &word, 4);
            }
        }
        const VkBuffer pixels = upload(packed.empty() ? s.pixels : packed), stencil = s.depth ? upload(s.stencil) : VK_NULL_HANDLE;
        if (!pixels || (s.depth && !stencil)) {
            end_oneshot(cb);
            free_staging();
            error = "xenos renderer: no memory to seed EDRAM's targets";
            return false;
        }
        const VkImageLayout kept = t.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        const VkAccessFlags kept_access = t.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                                  : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        const VkPipelineStageFlags kept_stage = t.depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                        : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        target_barrier(cb, t, kept, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_WRITE_BIT, kept_stage,
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy r{};
        r.imageSubresource = {t.depth ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT} : VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}, 0, 0, 1};
        r.imageExtent = {s.width, s.rows, 1};
        vkCmdCopyBufferToImage(cb, pixels, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        if (t.depth) {
            r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            vkCmdCopyBufferToImage(cb, stencil, t.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        }
        target_barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept, VK_ACCESS_TRANSFER_WRITE_BIT, kept_access,
                VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
    }
    end_oneshot(cb);
    free_staging();
    u32 held = 0;
    for (u32 k = 0; k < EDRAM_TILES; ++k) {
        const u32 o = seeds.owner[k];
        edram_owner[k] = o && o <= keys.size() ? keys[o - 1] : 0;
        held += edram_owner[k] != 0;
    }
    edram_owed.fill(0);
    edram_owed_tiles = 0;
    owed_rects.clear();
    ++edram_generation;
    for (auto &[key, t] : targets) t.synced_at = 0;
    std::fprintf(stderr, "[xenos seeds] EDRAM seeded: %zu targets hold %u tiles (%u left out)\n", seeds.targets.size() - left_out, held, left_out);
    return true;
}
