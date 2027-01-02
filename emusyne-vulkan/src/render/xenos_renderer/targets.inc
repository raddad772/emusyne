VkRenderPass xenos_renderer::pass_for(const formats &color, u32 msaa) {
    if (const auto found = passes.find({color, msaa}); found != passes.end()) return found->second;
    std::array<VkAttachmentDescription, 5> attachments{};
    std::array<VkAttachmentReference, 4> color_refs{};
    u32 count = 0, refs = 0;
    for (u32 i = 0; i < 4; ++i) {
        color_refs[i] = {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
        if (color[i] == VK_FORMAT_UNDEFINED) continue;
        VkAttachmentDescription &a = attachments[count];
        a.format = color[i];
        a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color_refs[i] = {count++, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        refs = i + 1;
    }
    attachments[count].format = depth_format;
    attachments[count].initialLayout = attachments[count].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    const VkAttachmentReference depth_ref{count++, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    for (u32 i = 0; i < count; ++i) {
        VkAttachmentDescription &a = attachments[i];
        a.samples = samples_of(msaa);
        a.loadOp = a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        a.storeOp = a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = refs;
    subpass.pColorAttachments = color_refs.data();
    subpass.pDepthStencilAttachment = &depth_ref;
    constexpr VkPipelineStageFlags attachment_stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                                       VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                                       VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    constexpr VkAccessFlags attachment_access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    VkSubpassDependency dependencies[2]{};
    dependencies[0] = {VK_SUBPASS_EXTERNAL, 0, attachment_stages | VK_PIPELINE_STAGE_TRANSFER_BIT, attachment_stages,
                       attachment_access | VK_ACCESS_TRANSFER_WRITE_BIT, attachment_access, 0};
    dependencies[1] = {0, VK_SUBPASS_EXTERNAL, attachment_stages, attachment_stages | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       attachment_access, attachment_access | VK_ACCESS_TRANSFER_READ_BIT, 0};
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = count;
    rpi.pAttachments = attachments.data();
    rpi.subpassCount = 1;
    rpi.pSubpasses = &subpass;
    rpi.dependencyCount = 2;
    rpi.pDependencies = dependencies;
    VkRenderPass pass{};
    if (vkCreateRenderPass(device, &rpi, nullptr, &pass) != VK_SUCCESS) return VK_NULL_HANDLE;
    return passes[{color, msaa}] = pass;
}

bool xenos_renderer::blendable(VkFormat color) {
    if (const auto found = blend_support.find(color); found != blend_support.end()) return found->second;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(vk->phys, color, &fp);
    return blend_support[color] = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0;
}

// A colour target's tiles into another's where EDRAM's same bits mean other values: 2:10:10:10
// unsigned normalised (format 2, the host's 10:10:10:2) and 7e3 (3, 0xC, half floats here). The code
// the copy's draw takes (xenos_edram_copy.frag): the source's encoding in bits 0-3, the
// destination's in 4-7 (1 unsigned normalised, 2 7e3); 0 where none is needed. An 8:8:8:8 gamma target
// (format 1) holds EDRAM's own bytes (encoded as the pixel shader writes them, xenos_linear_to_gamma):
// 8:8:8:8's kind of word. Rise of the Tomb Raider clears its 8:8:8:8 gamma light buffer by writing depth
// over its EDRAM (at 640x360, 4x MSAA); not carried over, each frame's lights went onto the last's and
// the room behind its menus burned out within seconds.
u32 xenos_renderer::word_kind(const target &t) {
    if (t.depth) return 0;
    const u32 k = t.format == 2 ? 1 : t.format == 3 || t.format == 0xc ? 2 : t.format == 0 ? 3 : t.format == 1 ? (gamma_as_linear ? 6 : 3)
                : t.format == 6 ? 4 : t.format == 0xe ? 5 : 0;
    return k && t.img.format == color_format(t.format) ? k : 0;
}

u32 xenos_renderer::colour_recode(const target &from, const target &to) {
    const u32 a = word_kind(from), b = word_kind(to);
    if (!a || !b || a == b || (from.samples != to.samples && !vk->sample_rate_shading)) return 0;
    return a | b << 4;
}

VkFormat xenos_renderer::color_format(u32 format) {
    // Xenia's ColorRenderTargetFormat numbering: 0 k_8_8_8_8, 0xE k_32_FLOAT; 2 k_2_10_10_10 (unsigned
    // normalised) as the host's 10:10:10:2; 3 k_2_10_10_10_FLOAT and 0xC (as 16:16:16:16) (7e3, which no
    // host has), 6 k_16_16_FLOAT and 7 k_16_16_16_16_FLOAT as half floats; 4 k_16_16 and 5
    // k_16_16_16_16 (fixed point, -32 to 32 in 16 bits) as 32-bit floats where the device can
    // (fixed_as_float32), else half floats. Each four components but 0xE's one and 0xF's
    // (k_32_32_FLOAT) two.
    return format == 0xe                             ? VK_FORMAT_R32_SFLOAT
           : format == 0xf                           ? VK_FORMAT_R32G32_SFLOAT
           : format == 2                             ? PACKED10_FORMAT
           : format == 1 && gamma_as_linear          ? VK_FORMAT_R16G16B16A16_UNORM
           : (format == 4 || format == 5) && fixed_as_float32 ? VK_FORMAT_R32G32B32A32_SFLOAT
           : format == 3 || format == 4 || format == 5 || format == 6 || format == 7 || format == 0xc ? VK_FORMAT_R16G16B16A16_SFLOAT
                                                       : TARGET_FORMAT;
}

// XBOX360_EXTENT_USE=mask (a bisecting aid): where a draw's screen extent bounds it: 1 its target's
// rows, 2 its EDRAM sync, 4 its pass's area, 8 its scissor. All by default.
static u32 extent_use() {
    static const u32 m = test_env("XBOX360_EXTENT_USE") ? static_cast<u32>(std::strtoul(test_env("XBOX360_EXTENT_USE"), nullptr, 0)) : 15u;
    return m;
}

xenos_renderer::target *xenos_renderer::target_for(bool depth, u32 base, u32 pitch, u32 msaa, u32 format, u32 rows, std::string &error) {
    rows = std::clamp((rows + 15) & ~15u, 16u, 16384u);
    // XBOX360_DEBUG_MIN_TARGET_ROWS=n (a test of live's history in a replay): every target at least n rows tall, as
    // a live run's are where an earlier, taller frame made them (Far Cry 3's 720-row menus before its 704-row scenes).
    static const u32 min_rows = test_env("XBOX360_DEBUG_MIN_TARGET_ROWS") ? static_cast<u32>(std::atoi(test_env("XBOX360_DEBUG_MIN_TARGET_ROWS"))) : 0;
    rows = std::max(rows, std::min((min_rows + 15) & ~15u, 16384u));
    if (depth) format = 0;
    // 2:10:10:10 float by its two names (3, and 0xC "as 16:16:16:16", which only blends at another precision): the same bits
    // in EDRAM, so one image. Apart, a game that draws its scene as one and its blended draws as the other had the whole
    // target copied at each change (Red Dead Redemption: ~25 times in three pictures). XBOX360_ONE_FLOAT10=0: apart.
    static const bool one_float10 = !(test_env("XBOX360_ONE_FLOAT10") && test_env("XBOX360_ONE_FLOAT10")[0] == '0');
    if (format == 0xc && one_float10) format = 3;
    const u64 key = target_key(depth, base, pitch, msaa, format);
    auto found = targets.find(key);
    if (found != targets.end() && found->second.height >= rows) return &found->second;
    // Making or growing one frees what batches in flight may still read: they retire first.
    complete(true);
    ++targets_made;
    target made;
    made.width = pitch;
    made.height = rows;
    made.samples = samples_of(msaa);
    made.depth = depth;
    made.format = format;
    made.key = key;
    made.base = base;
    made.pitch = pitch;
    made.msaa = msaa;
    const VkImageUsageFlags usage = (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
                                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!make_image(pitch, rows, depth ? depth_format : color_format(format), made.samples, usage, made.img)) {
        error = "xenos renderer: a render target's image could not be made";
        return nullptr;
    }
    const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageLayout kept = depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAccessFlags kept_access = depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                            : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    const VkPipelineStageFlags kept_stage = depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                                                  : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    // After the batches before it (the rows a grown target keeps are theirs).
    submit_drain();
    VkCommandBuffer cb = vk->begin_oneshot();
    target_barrier(cb, made, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkImageSubresourceRange all{aspect, 0, 1, 0, 1};
    if (depth) {
        const VkClearDepthStencilValue zero{};
        vkCmdClearDepthStencilImage(cb, made.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
    } else {
        const VkClearColorValue zero{};
        vkCmdClearColorImage(cb, made.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
    }
    if (found != targets.end()) {
        // Grown: the rows it had, kept.
        target &old = found->second;
        target_barrier(cb, old, kept, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept_access, VK_ACCESS_TRANSFER_READ_BIT, kept_stage,
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        // After the clear above: both write the image (the synchronization layer's find).
        target_barrier(cb, made, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageCopy region{};
        region.srcSubresource = region.dstSubresource = {aspect, 0, 0, 1};
        region.extent = {old.width, old.height, 1};
        made.below_x0 = old.below_x0, made.below_y0 = old.below_y0, made.below_x1 = old.below_x1, made.below_y1 = old.below_y1;
        vkCmdCopyImage(cb, old.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, made.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &region);
    } else {
        report_unmodelled("xenos renderer", depth ? "EDRAM's depth and stencil before anything is drawn into them: zeros (no source gives its power-on contents)"
                                                  : "EDRAM before anything is drawn into it: zeros (no source gives its power-on contents)");
    }
    target_barrier(cb, made, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kept, VK_ACCESS_TRANSFER_WRITE_BIT, kept_access,
            VK_PIPELINE_STAGE_TRANSFER_BIT, kept_stage);
    end_oneshot(cb);
    if (found != targets.end()) {
        // Its framebuffers, stencil view and image: freed now, or, where a batch is being recorded
        // (a target grown in the middle of one), with that batch, which may already use them (a
        // driver that encodes at submission, as MoltenVK does, would read them freed: Halo 3's
        // crash in MVKCommandEncoder::endRenderpass).
        const VkImage gone = found->second.img.handle;
        for (auto it = framebuffers.begin(); it != framebuffers.end();) {
            if (std::find(it->first.begin(), it->first.end(), gone) != it->first.end()) {
                if (recording_made) recording_made->framebuffers.push_back(it->second);
                else vkDestroyFramebuffer(device, it->second, nullptr);
                it = framebuffers.erase(it);
            } else {
                ++it;
            }
        }
        if (const auto view = stencil_views.find(gone); view != stencil_views.end()) {
            if (recording_made) recording_made->views.push_back(view->second);
            else vkDestroyImageView(device, view->second, nullptr);
            stencil_views.erase(view);
        }
        if (recording_made) recording_made->images.push_back(found->second.img);
        else free_image(found->second.img);
        targets.erase(found);
    }
    return &(targets[key] = made);
}

VkFramebuffer xenos_renderer::framebuffer_for(const colors &color, const target &depth, VkExtent2D &extent, std::string &error) {
    extent = {depth.width, depth.height};
    std::array<VkImage, 5> key{};
    std::array<VkImageView, 5> views{};
    u32 count = 0, msaa = depth.msaa;
    for (u32 i = 0; i < 4; ++i) {
        if (!color[i]) continue;
        extent = {std::min(extent.width, color[i]->width), std::min(extent.height, color[i]->height)};
        key[i] = color[i]->img.handle;
        views[count++] = color[i]->img.view;
        msaa = color[i]->msaa;
    }
    key[4] = depth.img.handle;
    views[count++] = depth.img.view;
    if (const auto found = framebuffers.find(key); found != framebuffers.end()) return found->second;
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = pass_for(formats_of(color), msaa);
    if (!fi.renderPass) {
        error = "xenos renderer: a render pass could not be made";
        return VK_NULL_HANDLE;
    }
    fi.attachmentCount = count;
    fi.pAttachments = views.data();
    fi.width = extent.width;
    fi.height = extent.height;
    fi.layers = 1;
    VkFramebuffer f{};
    if (vkCreateFramebuffer(device, &fi, nullptr, &f) != VK_SUCCESS) {
        error = "xenos renderer: a render target's framebuffer could not be made";
        return VK_NULL_HANDLE;
    }
    return framebuffers[key] = f;
}

// A target's layout change (its colour, or its depth and stencil).
//
// AMD keeps depth as planes over 8x8 blocks, and its texture units read them so, at the standard sample
// positions, whatever a pipeline placed: 2x depth read back came half a pixel off wherever a block was
// still a plane, and the 1x passes that test against it failed there (Mass Effect: people drawn black
// in 8x8 blocks). The driver unpacks depth only for a queue that cannot read planes; so such depth,
// before it is read, is handed to another queue family and taken back (unpack_family).
void xenos_renderer::target_barrier(VkCommandBuffer cb, const target &t, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
                                    VkAccessFlags dst_access, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) const {
    if (!t.depth) return image_barrier(cb, t.img.handle, from, to, src_access, dst_access, src_stage, dst_stage);
    const bool placed = vk->sample_locations_2x && t.samples == VK_SAMPLE_COUNT_2_BIT;
    if (placed && unpack_family != VK_QUEUE_FAMILY_IGNORED && from == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
        to != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
        constexpr VkImageLayout between = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        depth_barrier(cb, t.img.handle, placed, from, between, src_access, 0, src_stage, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, vk->queue_family, unpack_family);
        depth_barrier(cb, t.img.handle, placed, between, to, 0, dst_access, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, dst_stage, unpack_family, vk->queue_family);
        return;
    }
    depth_barrier(cb, t.img.handle, placed, from, to, src_access, dst_access, src_stage, dst_stage);
}
