void xenos_renderer::unready_plan(const X::command_list &commands, std::vector<u8> &may_leave) {
    ++batches_drawn;
    if (!leave_out_unready) {
        // Off, it costs nothing; turned on, it knows a surface again after REMADE_TIMES resolves.
        if (!resolved_to.empty()) resolved_to.clear(), target_remade.clear();
        return;
    }
    // Bounded: a game that streams its surfaces' addresses would grow it (those of old batches are no use).
    if (resolved_to.size() > 4096) std::erase_if(resolved_to, [&](const auto &r) { return batches_drawn - r.second.batch > REMADE_WITHIN; });
    const auto target_of = [](const X::command_note &c) { return c.source == 4 ? (c.depth & 0xfff) | 0x10000 : c.colors[c.source & 3] & 0xfffu; };
    std::vector<u8> goes_to(commands.size(), 0);
    for (size_t n = 0; n < commands.size(); ++n) {
        const auto &c = commands.note(n);
        if (!c.copies) continue;
        remade &r = resolved_to[commands[n].reg(CTX::RB_COPY_DEST_BASE)];
        const bool often = r.times >= REMADE_TIMES && batches_drawn - r.batch <= REMADE_WITHIN;
        r.times = batches_drawn - r.batch <= REMADE_WITHIN ? r.times + 1 : 1;
        r.batch = batches_drawn;
        goes_to[n] = often;
        target_remade[target_of(c)] = often;
    }
    if (batches_drawn <= LEAVE_OUT_AFTER) return;
    may_leave.assign(commands.size(), 0);
    // From the end: each target's next resolve after a draw.
    std::unordered_map<u32, bool> next;
    const auto remade_target = [&](u32 target, bool unknown) {
        if (const auto f = next.find(target); f != next.end()) return f->second;
        const auto last = target_remade.find(target);
        return last == target_remade.end() ? unknown : last->second;
    };
    for (size_t n = commands.size(); n-- > 0;) {
        const auto &c = commands.note(n);
        if (c.what == X::render_command::kind::resolve) {
            if (c.copies) next[target_of(c)] = goes_to[n];
        } else if (c.draws()) {
            // (A depth target never resolved is this picture's own; a colour target never seen resolved is not known.)
            bool may = remade_target((c.depth & 0xfff) | 0x10000, true);
            for (u32 i = 0; i < 4 && may; ++i)
                if (c.targets >> i & 1) may = remade_target(c.colors[i] & 0xfff, false);
            may_leave[n] = may;
        }
    }
}

// XBOX360_TARGET_DUMP=folder,n,...: a draw's single-sampled depth target as its depth (floats) and
// stencil, and its first colour target if 8:8:8:8, copied out before it draws.
template <typename F>
void xenos_renderer::dump_targets(VkCommandBuffer cb, in_flight &slot, u32 draw, target *colour, target *zt, F &&end_pass) {
    in_flight::target_dump d;
    d.draw = draw;
    end_pass();
    const VkAccessFlags ds = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    const VkPipelineStageFlags tests = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    if (zt && zt->samples == VK_SAMPLE_COUNT_1_BIT && depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT &&
        make_buffer(VkDeviceSize{4} * zt->width * zt->height, VK_BUFFER_USAGE_TRANSFER_DST_BIT, d.depth) &&
        make_buffer((VkDeviceSize{zt->width} * zt->height + 3) & ~VkDeviceSize{3}, VK_BUFFER_USAGE_TRANSFER_DST_BIT, d.stencil)) {
        d.width = zt->width, d.height = zt->height;
        target_barrier(cb, *zt, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ds,
                      VK_ACCESS_TRANSFER_READ_BIT, tests, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy r{};
        r.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
        r.imageExtent = {zt->width, zt->height, 1};
        vkCmdCopyImageToBuffer(cb, zt->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.depth.handle, 1, &r);
        r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        vkCmdCopyImageToBuffer(cb, zt->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.stencil.handle, 1, &r);
        target_barrier(cb, *zt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                      VK_ACCESS_TRANSFER_READ_BIT, ds, VK_PIPELINE_STAGE_TRANSFER_BIT, tests);
    }
    const bool half = colour && colour->img.format == VK_FORMAT_R16G16B16A16_SFLOAT;
    const bool f32 = colour && colour->img.format == VK_FORMAT_R32G32B32A32_SFLOAT;
    const bool unorm16 = colour && colour->img.format == VK_FORMAT_R16G16B16A16_UNORM;
    if (colour && colour->samples == VK_SAMPLE_COUNT_1_BIT && (colour->img.format == TARGET_FORMAT || colour->img.format == PACKED10_FORMAT || half || f32 || unorm16) &&
        make_buffer(VkDeviceSize{f32 ? 16u : half || unorm16 ? 8u : 4u} * colour->width * colour->height, VK_BUFFER_USAGE_TRANSFER_DST_BIT, d.colour)) {
        d.colour_width = colour->width, d.colour_height = colour->height, d.colour_half = half, d.colour_f32 = f32;
        d.colour_gamma16 = unorm16;
        d.colour_packed10 = colour->img.format == PACKED10_FORMAT;
        const VkAccessFlags ca = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        image_barrier(cb, colour->img.handle, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ca,
                      VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy r{};
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageExtent = {colour->width, colour->height, 1};
        vkCmdCopyImageToBuffer(cb, colour->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.colour.handle, 1, &r);
        image_barrier(cb, colour->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                      VK_ACCESS_TRANSFER_READ_BIT, ca, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    }
    slot.dumps.push_back(std::move(d));
}

bool xenos_renderer::draw(X::command_list &commands, std::vector<X::ram_store> &stores, std::string &error) {
    render_jitter();
    stores.clear();
    // The device lost: nothing more is drawn (the machine stops at its next vertical blank: renderer_port::lost).
    if (vk->device_lost.load(std::memory_order_relaxed)) {
        error = "xenos renderer: " + vk->lost_message();
        return false;
    }
    if (!deferred_error.empty()) {
        error = std::move(deferred_error);
        deferred_error.clear();
        return false;
    }
    const auto t0 = job_times::clock::now();
    if (commands.size() > MAX_COMMANDS) {
        error = "xenos renderer: a batch of more commands than a batch holds";
        return false;
    }
    // A command's colour targets (each it uses: RB_COLOR_INFO, RB_COLOR1_INFO-RB_COLOR3_INFO) and
    // depth target (RB_DEPTH_INFO), made as tall as it needs, all alike.
    // (Most commands use the last one's: found once.)
    struct {
        u64 made{~u64{}};
        u32 surface{}, used{}, depth_info{}, rows{};
        std::array<u16, 4> infos{};
        colors color{};
        target *depth{};
    } last;
    const auto targets_of = [&](const X::command_note &c, colors &color, target *&depth) {
        const u32 pitch = c.surface & 0x3fff, msaa = (c.surface >> 16) & 3;
        const bool drawn = c.draws();
        const u32 rows = drawn && c.extent_y1 && (extent_use() & 1) ? std::min(c.rows, c.extent_y1) : c.rows;
        if (drawn && last.made == targets_made && last.surface == c.surface && last.used == c.targets && rows <= last.rows && !((last.depth_info ^ c.depth) & 0xfff) &&
            last.infos == c.colors) {
            color = last.color, depth = last.depth;
            depth->depth_format = (c.depth >> 16) & 1;
            return true;
        }
        color = {};
        u32 height = ~0u;
        for (u32 i = 0; i < 4; ++i) {
            if (!((c.targets >> i) & 1)) continue;
            // A resolve of an 8:8:8:8 gamma target reads its 8:8:8:8 alias: EDRAM's bytes, the linear values
            // a gamma target holds (gamma_as_linear) encoded on their way there (edram_sync), as a resolve
            // copies them (the 8:8:8:8 paths). (Xenia's notes have the chip's resolve of a gamma source decode
            // it to linear instead; the games seen so far re-alias their gamma targets as 8:8:8:8 to resolve.)
            const u32 base = c.colors[i] & 0xfff, format = c.colors[i] >> 12;
            const bool alias = c.what == X::render_command::kind::resolve && format == 1 && i == c.source;
            color[i] = target_for(false, base, pitch, msaa, alias ? 0 : format, rows, error);
            if (!color[i]) return false;
            height = std::min(height, color[i]->height);
        }
        depth = target_for(true, c.depth & 0xfff, pitch, msaa, 0, height, error);
        if (depth) depth->depth_format = (c.depth >> 16) & 1;
        if (drawn && depth) last = {targets_made, c.surface, c.targets, c.depth, rows, c.colors, color, depth};
        else last.made = ~u64{};
        return depth != nullptr;
    };
    // The draws counted for occlusion queries (render_command::count), whose writes stand beside the commands.
    std::vector<X::query_write> &zpd_writes = commands.queries;
    std::vector<std::pair<u64, u64>> encodes_wanted; // kind::encode's ranges, given theirs at the batch's end
    // What the batch holds, for those below who had each gone over the commands for it.
    u32 counted = 0, draws = 0, copying = 0;
    u64 retired_seen = 0;
    bool reads_exports = false;
    // The render targets first: making or growing one waits on its own submission.
    {
        size_t kept = 0;
        auto w = zpd_writes.begin();
        for (size_t n = 0; n < commands.size(); ++n) {
            for (; w != zpd_writes.end() && w->before <= n; ++w) w->before = static_cast<u32>(kept);
            const auto &c = commands.note(n);
            if (c.what == X::render_command::kind::encode) {
                encodes_wanted.emplace_back(commands[n].export_begin, u64{commands[n].export_begin} + commands[n].export_bytes);
                continue;
            }
            counted += c.count, draws += c.draws(), copying += c.copies;
            retired_seen = std::max(retired_seen, c.retired_seen);
            reads_exports |= c.reads_exports;
            colors color{};
            target *depth = nullptr;
            if (!targets_of(c, color, depth)) return false;
            if (kept != n) commands.swap_places(kept, n);
            ++kept;
        }
        for (; w != zpd_writes.end(); ++w) w->before = static_cast<u32>(kept);
        commands.cut(kept);
    }
    // The draws' new pipelines to the compile threads, the first draw's first.
    // (Those there already: known to the draws below, not looked for again.)
    // (Looked for beside this thread while the textures are, no pipeline made meanwhile: those not there are asked for after.)
    std::vector<VkPipeline> ahead(commands.size());
    struct beside_done {
        side_thread &beside;
        ~beside_done() { beside.wait(); }
    } beside_waited{beside};
    if (pack)
        beside.run([this, &commands, &ahead] {
            for (size_t n = 0; n < ahead.size(); ++n)
                if (std::as_const(commands).note(n).draws()) ahead[n] = pipeline_there(std::as_const(commands)[n]);
        });

    // The slot: free once the batch that used it last has retired.
    in_flight &slot = slots[next_slot];
    if (slot.used) retire(slot);
    if (!helpers) {
        const char *n = test_env("XBOX360_DECODE_THREADS");
        helpers = std::make_shared<texel_helpers>(n ? std::min<u32>(static_cast<u32>(std::strtoul(n, nullptr, 10)), 8) : std::thread::hardware_concurrency() >= 8 ? 2 : 0);
    }
    const auto t1 = job_times::clock::now();
    batch_resources &made = slot.made;
    // Textures this batch decoded into the cache: dropped again unless the batch completes.
    std::vector<u64> fresh_textures;
    bool batch_done = false;
    // Its further parts submitted so far (INTERP_BOUND); its interpreted draws' cost, in the part being recorded and in all.
    u32 parts = 0;
    u64 interp_cost = 0, interp_cost_all = 0, interp_cost_quads = 0;
    // XBOX360_OBJECTS_WAIT=1 (tests'): an object past the batch's bound waits for its halves like a quad.
    static const bool objects_wait = test_env("XBOX360_OBJECTS_WAIT") != nullptr;
    // What its draws may still wait for pipelines not to be left out (left_out_wait_ms).
    u32 left_wait_ms = left_out_wait_ms;
    std::vector<u8> may_leave;
    note_scene(commands);
    machine_draws = true;
    build_ahead();
    unready_plan(commands, may_leave);
    // On a failure before the submission: what the batch made, freed now.
    const auto release = [&] {
        drop_batch();
        // (Its parts submitted draw from it: done first.)
        if (parts) queue_idle();
        helpers->finish(); // they write into what is freed here
        for (VkImageView v : made.views) destroy_view(v);
        made.views.clear();
        for (VkFramebuffer f : made.framebuffers) vkDestroyFramebuffer(device, f, nullptr);
        made.framebuffers.clear();
        for (auto &b : made.buffers) free_buffer(b);
        free_slices(made);
        for (auto &i : made.images) free_image(i);
        made.buffers.clear();
        made.images.clear();
        if (!batch_done)
            for (u64 key : fresh_textures)
                if (auto it = texture_cache.find(key); it != texture_cache.end()) {
                    texture_cache_bytes -= it->second.bytes;
                    free_image(it->second.img);
                    texture_cache.erase(it);
                }
    };
    ++batch_number;
    vkResetDescriptorPool(device, slot.pool, 0);
    VkCommandBuffer cb = begin_batch(slot);
    if (full_barriers()) {
        VkMemoryBarrier all{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &all, 0, nullptr, 0, nullptr);
    }
    recording_makeup.fill(0);
    // The batch's occlusion queries: a pool as large as it needs (the slot's batch before it retired).
    slot.zpd.clear();
    if (counted > slot.samples_capacity) {
        if (slot.samples) vkDestroyQueryPool(device, slot.samples, nullptr);
        slot.samples = VK_NULL_HANDLE;
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_OCCLUSION;
        qi.queryCount = std::max({counted, slot.samples_capacity * 2, 64u});
        slot.samples_capacity = vkCreateQueryPool(device, &qi, nullptr, &slot.samples) == VK_SUCCESS ? qi.queryCount : 0;
        if (!slot.samples_capacity) report_unmodelled("xenos renderer", "an occlusion query pool could not be made: the batch's queries end visible");
    }
    if (counted && slot.samples) vkCmdResetQueryPool(cb, slot.samples, 0, std::min(counted, slot.samples_capacity));
    u32 next_query = 0;
    u32 samples_known = 0, samples_kind = 0; // the draw's, where it is a clear whose count is checked (XBOX360_COUNTED_FILLS=2): its MSAA mode, bit 2 cut by the scissor
    size_t next_write = 0;
    // The query writes before command n (all of them past the last), in order with its query.
    const auto writes_before = [&](size_t n) {
        for (; next_write < zpd_writes.size() && zpd_writes[next_write].before <= n; ++next_write) {
            const X::query_write &w = zpd_writes[next_write];
            slot.zpd.push_back({true, 0, w.at, w.endian, w.extra, w.frame, w.compare, w.earlier, w.was, {}});
        }
    };
    if (times.on && !slot.queries) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = times.phases ? PHASE_QUERIES + 2 : MAX_COMMANDS + 2;
        vkCreateQueryPool(device, &qi, nullptr, &slot.queries);
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(vk->phys, &props);
        times.period = props.limits.timestampPeriod;
    }
    const VkQueryPool queries = slot.queries;
    if (queries) {
        vkCmdResetQueryPool(cb, queries, 0, times.phases ? PHASE_QUERIES + 2 : static_cast<u32>(commands.size()) + 2);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, 0);
    }
    phase_cb = cb;
    phase_pool = times.phases ? queries : VK_NULL_HANDLE;
    recording_pool = slot.pool;
    recording_made = &made;
    phase_notes.clear();
    phase_now = {};

    // Textures: each draw's, untiled into an image before the passes.
    struct bound_textures {
        std::array<VkDescriptorImageInfo, TEXTURE_BINDINGS> images; // (`used` of them; a memory export's all)
        std::array<u32, 32> binding;
        u32 used;
    };
    const std::unique_ptr<bound_textures[]> textures(new bound_textures[commands.size()]); // (each set as its command is come to)
    // The batch's texture sets, by what they hold.
    struct texture_set {
        std::array<VkDescriptorImageInfo, TEXTURE_BINDINGS> images;
        u32 used;
        VkDescriptorSet set;
    };
    std::vector<texture_set> texture_sets;
    // Each set's index there, by a hash of what it holds (each draw had looked through them all, newest first, for one
    // holding its textures: ~3% of the render worker's thread in Red Dead Redemption's town).
    std::unordered_map<u64, size_t> texture_set_at;
    texture_set_at.rehash(256);
    // The draws' constants blocks, BLOCK_STRIDE apart in one buffer for the batch's draws (each draw's had been a buffer
    // of its own), bound by a dynamic offset; and the draws' sets (the vertex buffer, the constants' buffer) kept by that
    // pair, so a draw whose vertices are a kept buffer an earlier draw bound binds that draw's set (each draw had allocated
    // and written its own: ~6% of the render worker's thread in Red Dead Redemption's town, MoltenVK's). The buffer's
    // blocks a power of two (the buffer pool's sizes), at least the batch's draws.
    const u32 chunk_blocks = std::bit_ceil(std::max<u32>(1, draws));
    buffer constants_chunk{};
    u32 chunk_used = chunk_blocks;
    struct draw_set {
        VkBuffer vertices{}, constants{};
        VkDescriptorSet set{};
    };
    std::unordered_map<u64, draw_set> draw_sets;
    draw_sets.rehash(256);
    const auto images_key = [](const std::array<VkDescriptorImageInfo, TEXTURE_BINDINGS> &images, u32 used) {
        u64 words[3 * TEXTURE_BINDINGS];
        for (u32 i = 0; i < used; ++i) {
            words[3 * i] = reinterpret_cast<u64>(images[i].sampler);
            words[3 * i + 1] = reinterpret_cast<u64>(images[i].imageView);
            words[3 * i + 2] = images[i].imageLayout;
        }
        return XXH3_64bits_withSeed(words, 24 * size_t{used}, used);
    };
    VkSampler dummy_sampler = vk->sampler_nearest;
    // The textures the command processor dropped with a command, once that command's are bound
    // (a later one naming the key again brought its bytes): freed when the batch retires.
    const auto drop = [&](const X::render_command &c) {
        for (u64 key : c.rare().drop_textures)
            if (const auto it = texture_cache.find(key); it != texture_cache.end()) {
                texture_cache_bytes -= it->second.bytes;
                made.images.push_back(it->second.img);
                texture_cache.erase(it);
            }
    };
    // The pictures this batch's resolves keep, made in command order as the draws are bound below
    // (a draw after a resolve in the same batch may read its picture, one before it the picture
    // before). Each resolve's own (resolve_pictures, by command): two resolves at one address of
    // different sizes in one batch each write their own, and a draw between them reads the first's.
    // (They had all been made first, the last one's replacing the others: a draw between them bound
    // the last's picture, before any copy into it, and the command loop made the pictures anew, so
    // nothing ever wrote the one it bound: Deus Ex's full-screen colour flashes, 2026-12-12.)
    struct resolve_picture {
        VkImage img{};
        bool fresh{};
        VkImageView view{};
        VkFormat format{};
        VkImage whole{}; // its surface's, where it is a strip of one (render_command::strip_of)
        u32 at{}, x{}, y{}; // the picture's address (pictures), and where the resolve's destination begins in it: past its origin for a strip_only
    };
    std::vector<resolve_picture> resolve_pictures(commands.size());
    // The textures read from a resolve destination's GPU copy (texture_pending): each decoded there
    // from the copy as this batch's resolves before the first draw that binds it leave it. Found by
    // walking the copies through the batch as the command loop will change them (encode_resolve):
    // the newest copy holding the texture's address is the pending one. Decoded as soon as that copy
    // is final for the draw, right after the resolve that last wrote it (or before the batch's first
    // command): where no render pass is open, so none is broken for it.
    struct pending_decode {
        image img;
        // A linked texture cut from its picture (crop_from), crop_w x crop_h from the origin, into img: no decode.
        VkImage crop_from{};
        u32 crop_w{}, crop_h{};
        // An earlier decode of the same texture brought up to date: `parts` of it alone, its image already shader-readable.
        bool again{};
        std::vector<VkRect2D> parts;
        buffer texels;
        bool direct{}; // written into the image by the compute pass itself (direct_decodes), no staging buffer
        // Planned right after a resolve that is taken to write the image itself (`done` then); where it does not, decoded here.
        bool by_resolve{}, done{};
        u32 at_x{}, at_y{}; // the resolve's destination's origin in it
        VkImageView words{}; // (cached_decode::words, where it holds the bytes' words as they are)
        u32 base{};
        u64 written{};
        untile_push push{};
        u32 rows{};
        // A texture running past its copy's pending range, or over several copies
        // (texture_overlay_begin): its captured bytes, each copy's [from, + bytes) laid over them at
        // `to` (the newest last); decoded from these.
        buffer seed;
        struct lay {
            u32 base{}, from{}, to{}, bytes{};
            u64 written{};
        };
        std::vector<lay> lays;
    };
    std::vector<std::vector<pending_decode>> decodes(commands.size() + 1); // (the last: after the last command)
    struct walked_memory {
        u32 size{};
        u64 written{};
        size_t made_at = SIZE_MAX; // the resolve of this batch that last wrote it
    };
    std::map<u32, walked_memory> walked;
    // (walked_reach: the largest copy's size, never less than any in `walked`: a copy holding an address begins within
    // that of it, so a search for one walks back from the address only so far.)
    u64 walked_reach = 0;
    for (const auto &[base, m] : memories) walked[base] = {m.size, m.written}, walked_reach = std::max<u64>(walked_reach, m.size);
    // The newest copy holding an address, as last found, until `walked` next changes (walked_version): the same pending
    // textures are looked for by draw after draw between resolves.
    struct walked_hit {
        u32 from{};
        u64 version = ~0ull;
        const walked_memory *home{};
        u32 base{};
    };
    std::array<walked_hit, 64> walked_hits{};
    u64 walked_version = 0;
    u64 walked_writes = memory_writes;
    std::vector<std::pair<u32, walked_memory>> walked_joined;
    // Decoded already this batch: by the copy, its write, the address and the layout.
    std::map<std::tuple<u32, u64, u32, u64>, std::pair<VkImageView, VkFormat>> decoded;
    // The last resolve of this batch into each picture so far (a linked texture cut from it after that), and the cuts
    // made: by the picture's address, the texture's view word and the resolve it follows.
    std::unordered_map<u32, size_t> picture_at;
    std::map<std::tuple<u32, u32, size_t>, VkImageView> crops;
    // XBOX360_PARTIAL_DECODES=0: a kept decode written over in part is made anew whole, as before.
    static const bool partial_decodes = !(test_env("XBOX360_PARTIAL_DECODES") && test_env("XBOX360_PARTIAL_DECODES")[0] == '0');
    // The decodes kept from earlier batches: those whose copy has been written again (or is gone) dropped, then the
    // least recently used past the budget, freed with this batch.
    if (!decode_cache.empty()) {
        for (auto it = decode_cache.begin(); it != decode_cache.end();) {
            const auto m = memories.find(std::get<0>(it->first));
            static const bool range_keys = [] {
                const char *v = test_env("XBOX360_RANGE_KEYS");
                return !v || v[0] != '0';
            }();
            // (Only the writes since it was last looked at: every batch looks at every decode kept.)
            bool written = false;
            if (range_keys) {
                cached_decode &d = it->second;
                const u64 made_at = std::get<1>(it->first);
                const size_t fresh = static_cast<size_t>(std::min<u64>(range_writes_ever - d.looked, range_writes.size()));
                for (auto w = range_writes.end() - static_cast<std::ptrdiff_t>(fresh); w != range_writes.end() && !written; ++w)
                    written = w->begin < d.end && w->end > d.begin && w->serial > made_at;
                written |= range_floor > made_at;
                d.looked = range_writes_ever;
            }
            // (One written over is kept while it is read now and then: brought up to date in part when next read.)
            it->second.stale |= written;
            const bool updatable = partial_decodes && (it->second.img.usage & VK_IMAGE_USAGE_STORAGE_BIT) && batch_number - it->second.used <= 64;
            if (m == memories.end() || (range_keys ? it->second.stale && !updatable : m->second.written != std::get<1>(it->first))) {
                let_go_decoded(it->second, made);
                decode_cache_bytes -= it->second.bytes;
                it = decode_cache.erase(it);
            } else {
                ++it;
            }
        }
        while (decode_cache_bytes > decode_cache_budget && !decode_cache.empty()) {
            auto oldest = decode_cache.begin();
            for (auto it = decode_cache.begin(); it != decode_cache.end(); ++it)
                if (it->second.used < oldest->second.used) oldest = it;
            let_go_decoded(oldest->second, made);
            decode_cache_bytes -= oldest->second.bytes;
            decode_cache.erase(oldest);
        }
    }
    // Whether a kept resolve's bytes are never read: the very next command, another kept resolve, writes the same texels of the same
    // surface, and no texture is decoded from the copies between the two. (Far Cry 3 resolves its 7e3 scene into 2:10:10:10 by value and,
    // at once, by its bits, into one address.) XBOX360_DEAD_RESOLVES=0: converted.
    const auto overwritten_next = [&](size_t n) {
        static const bool on = !(test_env("XBOX360_DEAD_RESOLVES") && test_env("XBOX360_DEAD_RESOLVES")[0] == '0');
        if (!on || n + 1 >= commands.size() || !decodes[n + 1].empty()) return false;
        const auto &a = commands[n], &b = commands[n + 1];
        const u32 info = a.reg(CTX::RB_COPY_DEST_INFO), next = b.reg(CTX::RB_COPY_DEST_INFO);
        const u32 pitch = a.reg(CTX::RB_COPY_DEST_PITCH);
        return b.what == X::render_command::kind::resolve && a.copy && b.copy && a.keep && b.keep && a.gpu_memory && b.gpu_memory && !a.keep_picture && !b.traced &&
               a.reg(CTX::RB_COPY_DEST_BASE) == b.reg(CTX::RB_COPY_DEST_BASE) && !((pitch ^ b.reg(CTX::RB_COPY_DEST_PITCH)) & 0x3fff) && !((info | next) & 8) &&
               X::texel_bytes_log2((info >> 7) & 0x3f) == X::texel_bytes_log2((next >> 7) & 0x3f) && a.rect_x >= b.rect_x && a.rect_y >= b.rect_y &&
               a.rect_x + a.rect_w <= b.rect_x + b.rect_w && a.rect_y + a.rect_h <= b.rect_y + b.rect_h && a.dest_extent <= b.dest_extent;
    };
    const auto tr0 = job_times::clock::now();
    for (size_t n = 0; n < commands.size(); ++n) {
        auto &bound = textures[n];
        bound.used = 0;
        bound.binding.fill(0);
        const auto &c = commands[n];
        const auto &note = commands.note(n);
        const auto what = note.what;
        commands.look_ahead_textures(n);
        if (what == X::render_command::kind::memory_export) bound.images.fill({dummy_sampler, dummy_texture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
        if (note.drops)
            for (const auto &[from, to] : c.rare().drop_kept)
                if (std::erase_if(walked, [&](const auto &w) { return w.first >= from && u64{w.first} + w.second.size <= to; })) ++walked_version;
        if (note.copies && c.gpu_memory && !c.memory.empty()) {
            ++walked_version;
            // The image of the texture its destination was last decoded for, where a draw read that since a resolve last wrote it: this
            // one may write it itself (by_resolve). A texture of the same surface, its pitch, texel size and byte order, tiled, 2D,
            // the rectangle within it, from a target of more bits a component than 8 (the others' textures are linked to pictures).
            // More than one there (another exponent or signs): none, the bytes serve them all.
            // A depth resolve's is an 8:8:8:8 texture, its words as they are; it may write a strip of it (render_command::strip_of).
            auto written_too = decode_cache.end();
            u32 surface = c.memory[0].address, surface_x = 0, surface_y = 0; // the texture's address, and the destination's origin in it
            u64 version_before = 0;
            if (decoded_resolves && partial_decodes && !resolve_general(c) && (c.keep_picture == c.depth_resolve()) && !c.traced && c.rare().taken_pages.empty() && !overwritten_next(n)) {
                const u32 dest = c.reg(CTX::RB_COPY_DEST_BASE), info = c.reg(CTX::RB_COPY_DEST_INFO), to = (info >> 7) & 0x3f;
                const u32 from = c.depth_resolve() ? 0 : (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf;
                const u32 pitch = ((c.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff) + 31) & ~31u, log2 = X::texel_bytes_log2(to);
                if (c.depth_resolve() && c.strip_of) surface = c.strip_of - 1, surface_x = c.strip_x, surface_y = c.strip_y;
                // (One 32-bit float, 0xe, goes by the bytes: no game at hand resolves one so, and it has not been seen right.)
                if ((c.depth_resolve() || (from >= 2 && from <= 7) || from == 0xc || from == 0xf) && log2 >= 2 && !(info & 8) && dest == c.memory[0].address) {
                    u32 found = 0;
                    for (auto it = decode_cache.begin(); it != decode_cache.end(); ++it) {
                        const cached_decode &d = it->second;
                        if (std::get<2>(it->first) != surface || !d.read || !d.form.flat || d.form.pitch != pitch || d.form.texel_log2 != log2 || d.form.endian != (info & 3) ||
                            surface_x + c.rect_x + c.rect_w > d.form.width || surface_y + c.rect_y + c.rect_h > d.form.height ||
                            (c.depth_resolve() && (d.form.kind || d.form.image_format)))
                            continue;
                        ++found, written_too = it;
                    }
                    if (found > 1) ++textures_twice, written_too = decode_cache.end();
                    if (written_too != decode_cache.end()) version_before = range_version(written_too->second.begin, written_too->second.end);
                }
            }
            const auto [lo, hi] = place_resolve(walked, c.memory[0].address, c.dest_extent, c.chain, walked_joined);
            walked[static_cast<u32>(lo)] = {static_cast<u32>(hi - lo), ++walked_writes, n};
            walked_reach = std::max<u64>(walked_reach, hi - lo);
            // Its write over the copy: its own range where it goes on in place, else the whole copy (made from the
            // captured bytes and the joined copies').
            const bool in_place = c.chain && walked_joined.size() == 1 && walked_joined[0].first == lo && walked_joined[0].second.size == hi - lo;
            if (in_place) {
                range_write w{.begin = c.memory[0].address, .end = c.memory[0].address + c.dest_extent, .serial = walked_writes};
                // (Not where pages the CPU had taken back go in with it, nor into a 3D texture's slice.)
                if (const u32 info = c.reg(CTX::RB_COPY_DEST_INFO); c.rare().taken_pages.empty() && !(info & 8)) {
                    w.pitch = ((c.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff) + 31) & ~31u, w.texel_log2 = X::texel_bytes_log2((info >> 7) & 0x3f);
                    w.x = c.rect_x, w.y = c.rect_y, w.w = c.rect_w, w.h = c.rect_h;
                }
                note_range_write(w);
            } else note_range_write({.begin = static_cast<u32>(lo), .end = static_cast<u32>(std::min<u64>(hi, 0xffffffffu)), .serial = walked_writes});
            // Up to date but for this resolve's own texels, or all of it written, by this one or by strips one after another with nothing
            // else written over it between them: its key is this write's. Else a strip from its origin begins one: the image has those
            // texels, the entry stays as old as it was.
            if (written_too != decode_cache.end() && static_cast<u32>(lo) <= surface) {
                cached_decode &old = written_too->second;
                const auto f = old.form;
                const VkRect2D own{{static_cast<i32>(surface_x + c.rect_x), static_cast<i32>(surface_y + c.rect_y)}, {c.rect_w, c.rect_h}};
                const auto whole = [&](const VkRect2D &r) { return !r.offset.x && !r.offset.y && r.extent.width == f.width && r.extent.height == f.height; };
                bool current = whole(own) || (in_place && std::get<1>(written_too->first) == version_before), part = false;
                if (!current) {
                    VkRect2D filled = own;
                    if (in_place && old.filled_at && old.filled_at == version_before) {
                        // (From the origin, and this one goes on at its right or lower edge.)
                        const VkExtent2D done = old.filled.extent;
                        if (!own.offset.y && own.offset.x == static_cast<i32>(done.width) && own.extent.height == done.height)
                            filled = {{0, 0}, {done.width + own.extent.width, done.height}}, part = true;
                        else if (!own.offset.x && own.offset.y == static_cast<i32>(done.height) && own.extent.width == done.width)
                            filled = {{0, 0}, {done.width, done.height + own.extent.height}}, part = true;
                    }
                    if (!part && !own.offset.x && !own.offset.y && old.begun < 2) part = true, ++old.begun;
                    current = part && whole(filled);
                    if (part && !current) old.filled = filled, old.filled_at = range_version(old.begin, old.end), old.used = batch_number;
                    else old.filled_at = 0;
                }
                current &= u64{old.end} <= hi;
                if (current || part) {
                    // Its image as whole numbers, where its texels are the bytes' words (floats).
                    if (const VkFormat as = words_format(old.img.format); as != VK_FORMAT_UNDEFINED && !old.words && (f.kind == 4 || (f.kind == 0 && f.image_format == 1))) {
                        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                        vi.image = old.img.handle, vi.viewType = VK_IMAGE_VIEW_TYPE_2D, vi.format = as;
                        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                        if (vkCreateImageView(device, &vi, nullptr, &old.words) != VK_SUCCESS) old.words = VK_NULL_HANDLE;
                    }
                    const VkImageView words = old.words;
                    image img = old.img;
                    if (current) {
                        auto node = decode_cache.extract(written_too);
                        std::get<0>(node.key()) = static_cast<u32>(lo);
                        std::get<1>(node.key()) = range_version(node.mapped().begin, node.mapped().end);
                        cached_decode &kept = decode_cache.insert(std::move(node)).position->second;
                        kept.used = batch_number, kept.looked = range_writes_ever, kept.stale = false, kept.read = false;
                        kept.filled_at = 0, kept.begun = 0;
                    }
                    pending_decode d;
                    d.img = img;
                    d.direct = d.again = d.by_resolve = true;
                    d.base = static_cast<u32>(lo), d.written = walked_writes, d.rows = f.height;
                    d.push = {surface - static_cast<u32>(lo), f.width, f.height, f.pitch, 1, 0, 1, f.endian, f.kind, f.texel_log2, f.signs, static_cast<u32>(hi - lo), f.scale,
                              f.image_format, 0, 0};
                    d.parts.assign(1, own);
                    d.at_x = surface_x, d.at_y = surface_y, d.words = words;
                    decodes[n + 1].push_back(std::move(d));
                }
            }
        }
        if (what == X::render_command::kind::memory_export && c.keep) {
            ++walked_version;
            const auto [lo, hi] = place_resolve(walked, c.export_begin, c.export_bytes, true, walked_joined);
            walked[static_cast<u32>(lo)] = {static_cast<u32>(hi - lo), ++walked_writes, n};
            walked_reach = std::max<u64>(walked_reach, hi - lo);
            const bool in_place = walked_joined.size() == 1 && walked_joined[0].first == lo && walked_joined[0].second.size == hi - lo;
            note_range_write({.begin = in_place ? c.export_begin : static_cast<u32>(lo),
                              .end = in_place ? c.export_begin + c.export_bytes : static_cast<u32>(std::min<u64>(hi, 0xffffffffu)), .serial = walked_writes});
        }
        // (A memory export's that takes over the copies within its destination: run_export frees them.)
        if (note.drops && !c.rare().export_over.empty() &&
            std::erase_if(walked, [&](const auto &w) { return w.first >= c.export_begin && u64{w.first} + w.second.size <= u64{c.export_begin} + c.export_bytes; }))
            ++walked_version;
        // (And cuts off one that ends within it.)
        if (note.drops && !c.rare().export_over.empty())
            for (auto &[b, w] : walked)
                if (export_cuts(c, b, w.size)) w.size = c.export_begin - b, ++walked_version;
        if (note.copies && c.keep_picture && c.strip_only) {
            // Into its surface's picture, at its place there. None that fits (not expected: said): no picture, its bytes from the target.
            const bool depth = c.depth_resolve();
            const u32 sf = depth ? 0 : (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf;
            const bool swap = !depth && ((c.reg(CTX::RB_COPY_DEST_INFO) >> 24) & 1);
            const auto whole = pictures.find(c.strip_of - 1);
            if (whole != pictures.end() && whole->second.written && whole->second.swap == swap && whole->second.storage == depth &&
                whole->second.img.format == (depth ? VK_FORMAT_R32_SFLOAT : color_format(sf == 1 ? 0 : sf)) &&
                c.strip_x + c.rect_x + c.rect_w <= whole->second.img.width && c.strip_y + c.rect_y + c.rect_h <= whole->second.img.height) {
                resolve_pictures[n] = {whole->second.img.handle, false, whole->second.img.view, whole->second.img.format, VK_NULL_HANDLE, c.strip_of - 1, c.strip_x, c.strip_y};
                picture_at[c.strip_of - 1] = n;
                ++strips_alone;
            } else {
                report_unmodelled("xenos renderer", "a strip's resolve with no picture of its surface: the surface's shows the pixels before");
                ++strips_unplaced;
            }
            // (One of its own from before: its pixels are not its destination's any more.)
            if (const auto own = pictures.find(c.reg(CTX::RB_COPY_DEST_BASE)); own != pictures.end()) let_go_picture(own->second, made), pictures.erase(own);
        } else if (note.copies && c.keep_picture) {
            const u32 dest = c.reg(CTX::RB_COPY_DEST_BASE);
            const u32 surface = c.reg(CTX::RB_COPY_DEST_PITCH);
            // (A depth resolve's: one float a texel, its red and blue swap in the values its conversion writes.)
            const bool depth = c.depth_resolve();
            const u32 sf = depth ? 0 : (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf;
            const bool swap = !depth && ((c.reg(CTX::RB_COPY_DEST_INFO) >> 24) & 1);
            // One made again for its usage alone (view_dests) keeps its pixels: this resolve may write a part of them, and the
            // command processor counts on the parts resolved before (pending_surface::rects).
            const bool by_view = !depth && view_dests.contains(dest);
            const auto before = pictures.find(dest);
            const image old = by_view && before != pictures.end() && before->second.written && !before->second.by_view && !before->second.storage && before->second.swap == swap
                                  ? before->second.img : image{};
            if (!picture_for(dest, surface & 0x3fff, (surface >> 16) & 0x3fff, depth ? VK_FORMAT_R32_SFLOAT : color_format(sf == 1 ? 0 : sf), swap, made, depth, by_view)) {
                error = "xenos renderer: a resolve's picture could not be made";
                release();
                vkEndCommandBuffer(cb);
                return false;
            }
            picture &kept = pictures[dest];
            if (old.handle && kept.img.handle != old.handle && kept.img.width == old.width && kept.img.height == old.height && kept.img.format == old.format) {
                image_barrier(cb, old.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_TRANSFER_READ_BIT, SAMPLING_STAGES | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                image_barrier(cb, kept.img.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                const VkImageCopy region{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {old.width, old.height, 1}};
                vkCmdCopyImage(cb, old.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kept.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                // (The old one may be read yet: by this batch's draws before the resolve, by an encode put off.)
                image_barrier(cb, old.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                              VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, SAMPLING_STAGES);
                image_barrier(cb, kept.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, SAMPLING_STAGES);
                kept.written = true;
            }
            picture_at[dest] = n;
            resolve_pictures[n] = {kept.img.handle, !kept.written, kept.img.view, kept.img.format, VK_NULL_HANDLE, dest, 0, 0};
            kept.written = true;
            kept.swap = swap;
            if (c.strip_of) {
                const auto whole = pictures.find(c.strip_of - 1);
                if (whole != pictures.end() && whole->second.written && whole->second.swap == swap && whole->second.img.format == kept.img.format &&
                    c.strip_x + c.rect_x + c.rect_w <= whole->second.img.width && c.strip_y + c.rect_y + c.rect_h <= whole->second.img.height) {
                    resolve_pictures[n].whole = whole->second.img.handle;
                    picture_at[c.strip_of - 1] = n;
                } else {
                    report_unmodelled("xenos renderer", "a strip's resolve with no picture of its surface: the surface's shows the pixels before");
                }
            }
        }
        const bool export_textured = what == X::render_command::kind::memory_export && std::ranges::any_of(c.vs->program.steps, [](const auto &st) {
            return st.what == X::UCODE::step::kind::texture_fetch;
        });
        if (what != X::render_command::kind::draw && !export_textured) {
            if (note.drops) drop(c);
            continue;
        }
        u32 &used = bound.used;
        // The view a slot was bound, in the order its fetch constant gives, where the shader leaves that to it.
        const auto in_order = [&](u32 slot, u32 at) {
            const u32 *w = &c.fetch[6 * slot];
            bound.images[at].imageView = ordered_view(bound.images[at].imageView, fetch_order(w));
            return at;
        };
        // Two rounds: the slots with bytes (and links) first, then those that only name a key, which
        // may be one an earlier slot of this draw brought.
        for (u32 round = 0, left = c.texture_slots; round < 2; left = left ? left : ++round < 2 ? c.texture_slots : 0) {
            if (!left) break;
            const u32 slot = static_cast<u32>(std::countr_zero(left));
            left &= left - 1;
            const bool key_only = c.textures[slot] < 0 && c.texture_keys[slot] && !c.texture_links[slot];
            if (key_only != (round == 1)) continue;
            if (c.texture_pending[slot] && used < TEXTURE_BINDINGS) {
                // Its bytes in a pending resolve's destination: decoded from the GPU copy (as the
                // bytes path below decodes them from RAM).
                const u32 address = c.texture_pending[slot] - 1;
                const bool overlay = c.texture_overlay_end[slot] > c.texture_overlay_begin[slot] && c.textures[slot] >= 0;
                // Gathered: its parts in the copies, the bytes captured those between them.
                const auto part_first = std::ranges::find(c.gathered, slot, &X::command_slots::gathered_part::slot);
                const auto part_last = std::find_if(part_first, c.gathered.end(), [&](const auto &p) { return p.slot != slot; });
                const bool gathered = overlay && part_first != part_last;
                const u32 from = gathered ? part_first->begin : overlay ? c.texture_overlay_begin[slot] : address;
                const walked_memory *home = nullptr;
                u32 home_base = 0;
                // The newest copy holding `from`: back from the first that begins past it, as far as one could reach it (every
                // copy from the first had been walked for each such texture of each draw: 6.5% of the render worker's
                // thread in Red Dead Redemption's town).
                walked_hit &hit = walked_hits[(from ^ from >> 12) & 63];
                if (hit.version == walked_version && hit.from == from) {
                    home = hit.home, home_base = hit.base;
                } else {
                    for (auto it = walked.upper_bound(from); it != walked.begin();) {
                        --it;
                        const auto &[b, m] = *it;
                        if (u64{b} + walked_reach <= from) break;
                        if (u64{from} < u64{b} + m.size && (!home || m.written > home->written)) home = &m, home_base = b;
                    }
                    hit = {from, walked_version, home, home_base};
                }
                if (!home) {
                    report_unmodelled("xenos renderer", "a texture read from a resolve's GPU copy the renderer does not hold: black", address);
                    continue;
                }
                const u32 *f = &c.fetch[6 * slot];
                // Its shape, as the bytes path finds it.
                const bool volume = ((f[5] >> 9) & 3) == 2;
                const u32 pitch = ((f[0] >> 22) & 0x1ff) * 32;
                const u32 width = volume ? (f[2] & 0x7ff) + 1 : (f[2] & 0x1fff) + 1;
                const u32 height = volume ? ((f[2] >> 11) & 0x7ff) + 1 : ((f[2] >> 13) & 0x1fff) + 1;
                const bool tiled = f[0] >> 31;
                const bool cube = ((f[5] >> 9) & 3) == 3;
                const bool stacked = ((f[5] >> 9) & 3) == 1 && ((f[1] >> 10) & 1);
                const u32 faces = cube ? 6 : volume ? ((f[2] >> 22) & 0x3ff) + 1 : stacked ? ((f[2] >> 26) & 0x3f) + 1 : 1, rows = height * faces;
                const u32 stride = faces <= 1 ? 0 : volume ? X::volume_stride(f[1] & 0x3f, pitch, height, tiled)
                                                           : X::slice_stride(f[1] & 0x3f, pitch, height, tiled);
                const u32 tf = f[1] & 0x3f, texel_log2 = X::texel_bytes_log2(tf);
                const bool ten = X::texture_ten_words(f), signed_bytes = X::texture_signed_bytes(f);
                const VkFormat words16 = sixteen_words(f);
                const int kind = ten ? 0 : words16 ? 4 : X::texture_gpu_kind(tf);
                // A tiled 3D texture of 32-bit texels in 32x32 slices: its texels by the 3D layout (xenos_untile.comp
                // tiled 2; xenos_tiling.h tiled_offset_3d_32), as the bytes path retiles it. Rise of the Tomb Raider's
                // colour-grading LUT, decoded from its resolves' GPU copy: read slice by slice as 2D, it came out
                // scrambled and the menus green.
                const bool volume3d = volume && tiled && texel_log2 == 2 && !X::texture_compressed(tf) && pitch == 32 && width <= 32 && height <= 32;
                const bool float_vector = X::texture_float_vector(tf), normalised16 = X::texture_normalised16(tf),
                           packed10 = X::texture_packed_word(tf) && !ten;
                const VkFormat host = ten ? PACKED10_FORMAT : words16 ? words16 : X::texture_as16(tf) ? as16_format() : tf == X::TF_16 || tf == X::TF_32 ? VK_FORMAT_R32_SFLOAT : tf == X::TF_16_16 || tf == X::TF_32_32 ? VK_FORMAT_R32G32_SFLOAT
                                      : tf == X::TF_16_16_16_16 || tf == X::TF_32_32_32_32 || packed10 ? VK_FORMAT_R32G32B32A32_SFLOAT
                                      : X::texture_half_single(tf)     ? VK_FORMAT_R32_SFLOAT
                                      : tf == X::TF_16_16_FLOAT || tf == X::TF_16_16_EXPAND ? VK_FORMAT_R16G16_SFLOAT
                                      : tf == X::TF_16_16_16_16_FLOAT || tf == X::TF_16_16_16_16_EXPAND ? VK_FORMAT_R16G16B16A16_SFLOAT
                                      : tf == X::TF_32_32_FLOAT        ? VK_FORMAT_R32G32_SFLOAT
                                      : tf == X::TF_32_32_32_32_FLOAT  ? VK_FORMAT_R32G32B32A32_SFLOAT
                                      : X::texture_float_texels(tf)    ? VK_FORMAT_R32_SFLOAT
                                      : signed_bytes                   ? VK_FORMAT_R8G8B8A8_SNORM
                                                                       : TARGET_FORMAT;
                const size_t texel_bytes = X::texture_as16(tf) || words16 ? 8 : X::texture_half_single(tf) ? 4 : float_vector ? size_t{1} << texel_log2 : normalised16 ? size_t{2} << texel_log2 : packed10 ? 16 : 4;
                if (kind < 0) {
                    report_unmodelled("xenos renderer", "a texture read from a resolve's GPU copy in a format not decoded there: black", tf);
                    continue;
                }
                const u64 layout_words[3] = {u64{f[1] & 0xff} | u64{pitch} << 8 | u64{tiled} << 40 | u64{faces} << 41,
                                             u64{width} << 32 | height, stride | X::texture_decode_bits(f) << 32};
                // Keyed by the newest write over its own bytes (range_version), not its copy's.
                const u32 texture_end = static_cast<u32>(std::min<u64>(
                    u64{address} + (faces > 1 ? u64{stride} * faces : X::surface_bytes(tf, pitch, height, tiled)), 0xffffffffu));
                // The whole texture in that copy: a texture whose bytes run past the copy holding its first one would read
                // past its end (another copy's bytes, or none).
                if (!gathered && u64{overlay ? c.texture_overlay_end[slot] : texture_end} > u64{home_base} + home->size) {
                    static u32 said = 0;
                    if (said < 40) {
                        ++said;
                        u32 others = 0;
                        for (const auto &[b, m] : walked)
                            if (u64{b} < texture_end && u64{b} + m.size > u64{home_base} + home->size) ++others;
                        std::fprintf(stderr, "[xenos renderer] a texture at %08x-%08x (format %u %ux%u) decoded from a GPU copy at %08x-%08llx that "
                                             "ends before it; %u other copies hold its rest\n",
                                     address, texture_end, tf, width, height, home_base, static_cast<unsigned long long>(u64{home_base} + home->size), others);
                    }
                    report_unmodelled("xenos renderer", "a texture read from a resolve's GPU copy that ends before the texture does", address);
                }
                // XBOX360_RANGE_KEYS=0: by the copy's write serial, as before.
                static const bool range_keys = [] {
                    const char *v = test_env("XBOX360_RANGE_KEYS");
                    return !v || v[0] != '0';
                }();
                const auto key = std::make_tuple(home_base, range_keys ? range_version(address, texture_end) : home->written, address,
                                                 XXH3_64bits(layout_words, sizeof layout_words) ^ (f[0] & ~0x7fc00u)); // (its wrap modes, bits 10-18, are the sampler's)
                if (const auto hit = decoded.find(key); !overlay && hit != decoded.end()) {
                    bound.images[used] = {sampler(f, !filterable(hit->second.second)), hit->second.first, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    bound.binding[slot] = in_order(slot, used++);
                    continue;
                }
                // Decoded by an earlier batch from the copy as it still is (its write serial the same): that image.
                if (const auto kept = decode_cache.find(key); !overlay && kept != decode_cache.end()) {
                    kept->second.used = batch_number, kept->second.read = true, kept->second.begun = 0;
                    ++decode_cache_hits;
                    decoded[key] = {kept->second.img.view, kept->second.host};
                    bound.images[used] = {sampler(f, !filterable(kept->second.host)), kept->second.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    bound.binding[slot] = in_order(slot, used++);
                    continue;
                }
                pending_decode d;
                u32 image_format = 0;
                const auto push_of = [&]() -> untile_push {
                    return {address - home_base, width, height, pitch, faces, stride, tiled ? (volume3d ? 2u : 1u) : 0u, (f[1] >> 6) & 3,
                            static_cast<u32>(kind == 8 && host != VK_FORMAT_R16G16B16A16_UNORM ? 9 : kind), texel_log2, (f[0] & ~3u) | (f[3] & 1), home->size,
                            decode_scale(f), image_format, 0, 0};
                };
                // Decoded before, and written over since: the parts written decoded again into that image (the draws reading
                // it as it was come before the resolves that wrote them), or all of it. Red Dead Redemption resolves its
                // surfaces in two strips and reads each surface after either: every read had decoded all of it anew.
                if (partial_decodes && range_keys && !overlay && tiled && faces == 1 && !volume && texture_end <= u64{home_base} + home->size) {
                    auto last = decode_cache.end();
                    for (auto it = decode_cache.begin(); it != decode_cache.end(); ++it)
                        if (std::get<2>(it->first) == address && std::get<3>(it->first) == std::get<3>(key) &&
                            (last == decode_cache.end() || std::get<1>(it->first) > std::get<1>(last->first)))
                            last = it;
                    if (last != decode_cache.end() && (last->second.img.usage & VK_IMAGE_USAGE_STORAGE_BIT) && last->second.host == host && storable(host, image_format)) {
                        if (!parts_written(std::get<1>(last->first), address, texture_end, pitch, texel_log2, width, height, d.parts))
                            d.parts.assign(1, VkRect2D{{0, 0}, {width, rows}});
                        else ++decode_cache_parts;
                        auto node = decode_cache.extract(last);
                        node.key() = key;
                        cached_decode &kept = decode_cache.insert(std::move(node)).position->second;
                        kept.used = batch_number, kept.looked = range_writes_ever, kept.stale = false, kept.read = true;
                        d.img = kept.img;
                        d.direct = d.again = true;
                        d.base = home_base, d.written = home->written, d.rows = rows, d.push = push_of();
                        decoded[key] = {kept.img.view, host};
                        bound.images[used] = {sampler(f, !filterable(host)), kept.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                        bound.binding[slot] = in_order(slot, used++);
                        if (times.phases && !d.parts.empty()) ++times.decode_shapes[{tf, d.parts[0].extent.width, d.parts[0].extent.height, 1u}];
                        if (!d.parts.empty()) decodes[home->made_at == SIZE_MAX ? 0 : home->made_at + 1].push_back(std::move(d));
                        continue;
                    }
                }
                // (XBOX360_DECODE_DUMP reads the staging buffer.)
                static const bool dumping = test_env("XBOX360_DECODE_DUMP") != nullptr;
                d.direct = direct_decodes && !dumping && storable(host, image_format);
                if (!make_image(width, rows, host, VK_SAMPLE_COUNT_1_BIT,
                                VK_IMAGE_USAGE_SAMPLED_BIT | (d.direct ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_TRANSFER_DST_BIT) |
                                    (decoded_check ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0), d.img) ||
                    (!d.direct && !make_buffer(VkDeviceSize{width} * rows * texel_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, d.texels))) {
                    error = "xenos renderer: a texture's image could not be made";
                    made.images.push_back(d.img);
                    made.buffers.push_back(d.texels);
                    release();
                    vkEndCommandBuffer(cb);
                    return false;
                }
                // Kept across batches where it can be (a whole texture from one copy), else freed with this batch. An
                // overlay the command processor keyed (its bytes, the resolves over it): kept under that key as a
                // texture is (texture_cache), bound by it from then on, freed when the command processor drops it.
                const bool keep_decode = !overlay && decode_cache_budget;
                const bool keyed_overlay = overlay && c.texture_keys[slot];
                if (keyed_overlay) {
                    const size_t bytes = size_t{width} * rows * host_bytes(host);
                    if (const auto old = texture_cache.find(c.texture_keys[slot]); old != texture_cache.end()) {
                        texture_cache_bytes -= old->second.bytes;
                        made.images.push_back(old->second.img);
                    }
                    texture_cache[c.texture_keys[slot]] = {d.img, batch_number, bytes};
                    texture_cache_bytes += bytes;
                } else if (!keep_decode) {
                    made.images.push_back(d.img);
                }
                if (d.texels.handle) made.buffers.push_back(d.texels);
                if (overlay) {
                    const auto &bytes = c.memory[static_cast<size_t>(c.textures[slot])].bytes;
                    const size_t whole = gathered ? c.texture_overlay_end[slot] - address : bytes.size();
                    if (!make_buffer(std::max<VkDeviceSize>((whole + 3) & ~size_t{3}, 4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, d.seed)) {
                        error = "xenos renderer: a texture's buffer could not be made";
                        release();
                        vkEndCommandBuffer(cb);
                        return false;
                    }
                    made.buffers.push_back(d.seed);
                    if (gathered) {
                        u8 *const to = static_cast<u8 *>(d.seed.mapped);
                        const u8 *rest = bytes.data();
                        u32 at = address;
                        const auto ram_part = [&](u32 end) {
                            std::memcpy(to + (at - address), rest, end - at);
                            rest += end - at;
                        };
                        for (auto p = part_first; p != part_last; ++p) ram_part(p->begin), at = p->end;
                        ram_part(c.texture_overlay_end[slot]);
                    } else
                        std::memcpy(d.seed.mapped, bytes.data(), bytes.size());
                    vmaFlushAllocation(vk->allocator, d.seed.allocation, 0, VK_WHOLE_SIZE);
                    // Every copy over the range (each part of it, where gathered), the newest last; decoded after the last of them made.
                    size_t after = home->made_at == SIZE_MAX ? 0 : home->made_at + 1;
                    const auto lay_range = [&](u32 ob, u32 oe) {
                        for (const auto &[b, m] : walked) {
                            if (b >= oe) break;
                            if (u64{b} + m.size <= ob) continue;
                            const u32 at = std::max(ob, b), end = static_cast<u32>(std::min<u64>(oe, u64{b} + m.size));
                            if (at - address >= whole) continue;
                            const u32 n = std::min<u32>(end - at, static_cast<u32>(whole) - (at - address));
                            if (!n) continue;
                            d.lays.push_back({b, at - b, at - address, n, m.written});
                            if (m.made_at != SIZE_MAX) after = std::max(after, m.made_at + 1);
                        }
                    };
                    if (gathered)
                        for (auto p = part_first; p != part_last; ++p) lay_range(p->begin, p->end);
                    else lay_range(c.texture_overlay_begin[slot], c.texture_overlay_end[slot]);
                    std::sort(d.lays.begin(), d.lays.end(), [](const auto &x, const auto &y) { return x.written < y.written; });
                    d.base = home_base;
                    d.written = home->written;
                    d.rows = rows;
                    d.push = {0u, width, height, pitch, faces, stride, tiled ? (volume3d ? 2u : 1u) : 0u, (f[1] >> 6) & 3, static_cast<u32>(kind == 8 && host != VK_FORMAT_R16G16B16A16_UNORM ? 9 : kind), texel_log2, (f[0] & ~3u) | (f[3] & 1),
                              home->size, decode_scale(f), image_format, 0, 0};
                    bound.images[used] = {sampler(f, !filterable(host)), d.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    bound.binding[slot] = in_order(slot, used++);
                    decodes[after].push_back(std::move(d));
                    continue;
                }
                d.base = home_base;
                d.written = home->written;
                d.rows = rows;
                d.push = push_of();
                if (overlay) d.push.offset = 0;
                if (!overlay) decoded[key] = {d.img.view, host};
                if (keep_decode) {
                    const u64 bytes = u64{width} * rows * host_bytes(host);
                    cached_decode &kept = decode_cache[key];
                    kept = {d.img, host, bytes, batch_number, address, texture_end, range_writes_ever};
                    kept.form = {width, height, pitch, d.push.endian, d.push.kind, texel_log2, d.push.signs, image_format, d.push.scale, d.direct && tiled && faces == 1 && !volume};
                    kept.read = true;
                    decode_cache_bytes += bytes;
                    ++decode_cache_made;
                }
                if (times.phases) {
                    const u64 kw[4] = {home_base, home->written, address, std::get<3>(key)};
                    times.note_decode(XXH3_64bits(kw, sizeof kw));
                    ++times.decode_shapes[{tf, width, height, tiled ? 1u : 0u}];
                }
                bound.images[used] = {sampler(f, !filterable(host)), d.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                bound.binding[slot] = in_order(slot, used++);
                decodes[home->made_at == SIZE_MAX ? 0 : home->made_at + 1].push_back(d);
                // XBOX360_DECODE_LOG=address (a debugging aid): each decode of the texture there from a GPU copy, as planned.
                if (static const char *log_at = test_env("XBOX360_DECODE_LOG"); log_at && std::strtoul(log_at, nullptr, 16) == address)
                    std::fprintf(stderr, "[xenos decode log] batch %llu: command %zu reads %08x (format %u %ux%u endian %u) from the copy at %08x+%x "
                                         "written %llu, decoded before command %zu\n",
                                 static_cast<unsigned long long>(batch_number), n, address, tf, width, height, (f[1] >> 6) & 3, home_base, home->size,
                                 static_cast<unsigned long long>(home->written), home->made_at == SIZE_MAX ? size_t{0} : home->made_at + 1);
                continue;
            }
            if (c.texture_links[slot] && used < TEXTURE_BINDINGS) {
                // A resolve's surface not in RAM yet: the picture the renderer kept of it.
                const auto found = pictures.find(c.texture_links[slot] - 1);
                if (found == pictures.end()) {
                    report_unmodelled("xenos renderer", "a texture linked to a resolve with no picture kept: black");
                    continue;
                }
                picture &pic = found->second;
                const bool float_picture = pic.img.format == VK_FORMAT_R32_SFLOAT;
                ++links_bound;
                if (pic.storage) ++links_bound_depth;
                else if (float_picture) ++links_bound_float;
                if ((c.fetch[6 * slot + 1] & 0x3f) == X::TF_8_8_8_8_AS_16_16_16_16) ++links_bound_as16;
                // The texels it reads: the picture whole, or cut from its origin where the texture is smaller (copied after
                // the batch's last resolve into it before this draw); its components reversed where it reads the bytes in
                // the other order of 32.
                const u32 lv = c.texture_link_view[slot], lw = lv & 0x3fff, lh = (lv >> 14) & 0x3fff;
                const bool reverse = (lv >> 31) != 0;
                VkImageView view = pic.swap ? pic.swapped : pic.img.view;
                if (lw && lh && (lw != pic.img.width || lh != pic.img.height)) {
                    const u32 dest = c.texture_links[slot] - 1;
                    const auto at = picture_at.find(dest);
                    const size_t after = at == picture_at.end() ? 0 : at->second + 1;
                    const auto key = std::make_tuple(dest, lv, after);
                    if (const auto hit = crops.find(key); hit != crops.end()) {
                        view = hit->second;
                    } else {
                        pending_decode d;
                        if (lw > pic.img.width || lh > pic.img.height ||
                            !make_image(lw, lh, pic.img.format, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, d.img)) {
                            made.images.push_back(d.img);
                            report_unmodelled("xenos renderer", "a linked texture larger than its picture, or its cut not made: black");
                            continue;
                        }
                        made.images.push_back(d.img);
                        view = d.img.view;
                        if (pic.swap || reverse) {
                            view = picture_view(d.img.handle, d.img.format, pic.swap, reverse);
                            if (!view) {
                                report_unmodelled("xenos renderer", "a linked texture's view not made: black");
                                continue;
                            }
                            made.views.push_back(view);
                        }
                        d.crop_from = pic.img.handle;
                        d.crop_w = lw, d.crop_h = lh;
                        decodes[after].push_back(std::move(d));
                        crops[key] = view;
                        ++links_cropped;
                        if (reverse) ++links_reversed;
                    }
                } else if (reverse) {
                    VkImageView &r = pic.reversed[pic.swap ? 1 : 0];
                    if (!r) r = picture_view(pic.img.handle, pic.img.format, pic.swap, true);
                    if (!r) {
                        report_unmodelled("xenos renderer", "a linked texture's view not made: black");
                        continue;
                    }
                    view = r;
                    ++links_reversed;
                }
                bound.images[used] = {sampler(&c.fetch[6 * slot], float_picture && !float_filterable()), view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                bound.binding[slot] = in_order(slot, used++);
                continue;
            }
            if (c.textures[slot] < 0 && c.texture_keys[slot] && used < TEXTURE_BINDINGS) {
                // Not copied: the command processor counts it as held here (texture_index).
                const u32 *f = &c.fetch[6 * slot];
                const auto hit = texture_cache.find(c.texture_keys[slot]);
                if (hit == texture_cache.end()) {
                    report_unmodelled("xenos renderer", "a texture the command processor counts as cached is not: black");
                    continue;
                }
                hit->second.used = batch_number;
                bound.images[used] = {sampler(f, !filterable(hit->second.img.format)), hit->second.img.view,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                bound.binding[slot] = in_order(slot, used++);
                continue;
            }
            if (c.textures[slot] < 0) continue;
            if (used == TEXTURE_BINDINGS) {
                error = "xenos renderer: a draw reads more than 32 textures";
                release();
                vkEndCommandBuffer(cb);
                return false;
            }
            const u32 *f = &c.fetch[6 * slot];
            const auto &bytes = c.memory[static_cast<size_t>(c.textures[slot])].bytes;
            // A 3D texture's size: 11, 11 and 10 bits (width, height, depth); 2D and cube: 13 and 13.
            const bool volume = ((f[5] >> 9) & 3) == 2;
            const u32 pitch = ((f[0] >> 22) & 0x1ff) * 32;
            const u32 width = volume ? (f[2] & 0x7ff) + 1 : (f[2] & 0x1fff) + 1;
            const u32 height = volume ? ((f[2] >> 11) & 0x7ff) + 1 : ((f[2] >> 13) & 0x1fff) + 1;
            const u32 endian = (f[1] >> 6) & 3;
            const bool tiled = f[0] >> 31;
            // A cube map: its six faces stacked in one image, face n in rows n h to (n + 1) h - 1
            // (xenos_ops.glsl's xenos_texture_cube), each decoded from its own stride in memory; a 3D
            // texture's slices the same way (xenos_texture_3d; each read as a 2D surface: xenos_draw).
            const bool cube = ((f[5] >> 9) & 3) == 3;
            // A stacked texture's layers (dword 1 bit 10, 6 bits of depth) the same way.
            const bool stacked = ((f[5] >> 9) & 3) == 1 && ((f[1] >> 10) & 1);
            const u32 faces = cube ? 6 : volume ? ((f[2] >> 22) & 0x3ff) + 1 : stacked ? ((f[2] >> 26) & 0x3f) + 1 : 1, rows = height * faces;
            const u32 stride = faces <= 1 ? 0 : volume ? X::volume_stride(f[1] & 0x3f, pitch, height, tiled)
                                                       : X::slice_stride(f[1] & 0x3f, pitch, height, tiled);
            // 32-bit float (k_32_FLOAT): its words as they are, one red float a texel; 16:16 and
            // 16:16:16:16 float, 32:32 and 32:32:32:32 float the same in the host's format of that
            // layout; the rest as RGBA8.
            const u32 tf = f[1] & 0x3f, texel_log2 = X::texel_bytes_log2(tf);
            const bool float_vector = X::texture_float_vector(tf), normalised16 = X::texture_normalised16(tf),
                       ten = X::texture_ten_words(f), packed10 = X::texture_packed_word(tf) && !ten, signed_bytes = X::texture_signed_bytes(f);
            const VkFormat words16 = sixteen_words(f);
            const VkFormat unpacked = ten ? PACKED10_FORMAT : words16 ? words16
                                  : tf == X::TF_8 ? (signed_bytes ? VK_FORMAT_R8_SNORM : VK_FORMAT_R8_UNORM)
                                  : tf == X::TF_8_8 ? (signed_bytes ? VK_FORMAT_R8G8_SNORM : VK_FORMAT_R8G8_UNORM)
                                  : X::texture_as16(tf) ? as16_format() : tf == X::TF_16 || tf == X::TF_32 ? VK_FORMAT_R32_SFLOAT : tf == X::TF_16_16 || tf == X::TF_32_32 ? VK_FORMAT_R32G32_SFLOAT
                                  : tf == X::TF_16_16_16_16 || tf == X::TF_32_32_32_32 || packed10 ? VK_FORMAT_R32G32B32A32_SFLOAT
                                  : X::texture_half_single(tf)     ? VK_FORMAT_R32_SFLOAT
                                  : tf == X::TF_16_16_FLOAT || tf == X::TF_16_16_EXPAND ? VK_FORMAT_R16G16_SFLOAT
                                  : tf == X::TF_16_16_16_16_FLOAT || tf == X::TF_16_16_16_16_EXPAND ? VK_FORMAT_R16G16B16A16_SFLOAT
                                  : tf == X::TF_32_32_FLOAT        ? VK_FORMAT_R32G32_SFLOAT
                                  : tf == X::TF_32_32_32_32_FLOAT  ? VK_FORMAT_R32G32B32A32_SFLOAT
                                  : X::texture_float_texels(tf)    ? VK_FORMAT_R32_SFLOAT
                                  : signed_bytes                   ? VK_FORMAT_R8G8B8A8_SNORM
                                                                   : TARGET_FORMAT;
            const size_t texel_bytes = X::texture_sixteen_words(f) && !words16 ? X::host_texel_bytes(tf) : X::host_texel_bytes(f);
            // Decoded before where the same bytes had the same layout: the cached image.
            const u64 layout_words[3] = {u64{f[1] & 0xff} | u64{pitch} << 8 | u64{tiled} << 40 | u64{faces} << 41,
                                         u64{width} << 32 | height, stride | X::texture_decode_bits(f) << 32};
            const u64 key = c.texture_keys[slot] ? c.texture_keys[slot]
                                                 : XXH3_64bits_withSeed(bytes.data(), bytes.size(), XXH3_64bits(layout_words, sizeof layout_words));
            if (const auto hit = texture_cache.find(key); hit != texture_cache.end()) {
                hit->second.used = batch_number;
                bound.images[used] = {sampler(f, !filterable(hit->second.img.format)), hit->second.img.view,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                bound.binding[slot] = in_order(slot, used++);
                continue;
            }
            // Its mip levels the CP copied (a 2D texture's stored on their own: xenos_texture.h
            // mip_levels), each in the staging buffer after the base.
            X::mip_level mips[X::MAX_MIP_LEVELS];
            u32 mip_count = 0;
            const std::vector<u8> *mip_bytes = nullptr;
            std::array<size_t, X::MAX_MIP_LEVELS> mip_staging{};
            // A cube's or stacked texture's levels: each its faces or layers stacked as the base's are,
            // so only those levels whose faces are whole rows of the image's own level (its height
            // halved that many times without a remainder).
            if (c.texture_mips[slot] >= 0 && !volume) {
                mip_bytes = &c.memory[static_cast<size_t>(c.texture_mips[slot])].bytes;
                mip_count = X::mip_levels(f[1] & 0x3f, width, height, tiled, (f[5] >> 11) & 1, (f[4] >> 6) & 0xf, mips, faces);
                if (faces > 1) mip_count = std::min<u32>(mip_count, static_cast<u32>(std::countr_zero(height)));
            }
            // As the host's blocks, where every face stacked on the first starts at a block's row, in every level.
            const u32 bc = block_textures ? X::texture_bc(tf) : 0;
            bool as_blocks = bc != 0;
            if (faces > 1) {
                as_blocks &= height % 4 == 0;
                for (u32 level = 0; level < mip_count; ++level) as_blocks &= mips[level].height % 4 == 0;
            }
            const VkFormat host = !as_blocks ? unpacked : !signed_bytes ? BLOCK_FORMATS[bc] : bc == 4 ? VK_FORMAT_BC4_SNORM_BLOCK : VK_FORMAT_BC5_SNORM_BLOCK;
            const auto surface_bytes = [as_blocks, texel_bytes, log2 = as_blocks ? X::block_bytes_log2(tf) : 0](u32 w, u32 h) {
                return as_blocks ? (size_t{(w + 3) / 4} * ((h + 3) / 4)) << log2 : size_t{w} * h * texel_bytes;
            };
            size_t staging_bytes = surface_bytes(width, height) * faces;
            for (u32 level = 0; level < mip_count; ++level) {
                mip_staging[level] = staging_bytes;
                staging_bytes += surface_bytes(mips[level].width, mips[level].height) * faces;
            }
            image img;
            buffer staging;
            if (!make_image(width, rows, host, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, img,
                            1 + mip_count) ||
                !make_buffer(staging_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, staging)) {
                error = "xenos renderer: a texture's image could not be made";
                made.images.push_back(img);
                made.buffers.push_back(staging);
                release();
                vkEndCommandBuffer(cb);
                return false;
            }
            texture_cache[key] = {img, batch_number, staging_bytes};
            texture_cache_bytes += staging_bytes;
            fresh_textures.push_back(key);
            made.buffers.push_back(staging);
            // 8:8:8:8, x in the low byte of the word the GPU reads (after the constant's swap): the
            // image's R8G8B8A8 bytes in memory order. 8 (format 2): one byte, read from its 32-bit
            // word after the swap, as red (Xenia's R8 for k_8: 0 green and blue, 1 alpha). 8:8 (format
            // 10): its 16 bits from their word after the swap, x red and y green (Xenia's R8G8).
            const bool eight = (f[1] & 0x3f) == X::TF_8, eight_eight = (f[1] & 0x3f) == X::TF_8_8;
            const u32 packed16 = X::texture_packed16(f[1] & 0x3f) ? f[1] & 0x3f : 0;
            // 24:8 and 24:8 float: a depth target's words, their depth (bits 8-31) made a float.
            const u32 depth_texels = X::texture_depth(f[1] & 0x3f) ? f[1] & 0x3f : 0;
            // One 2D surface (a face, a slice or a mip level) decoded into `dst`: its bytes, its row pitch
            // and size in texels.
            // (By value, this and decode_at: a helper runs them, the render thread gone on.)
            const auto decode_surface = [=](const u8 *data, size_t size, u32 pitch, u32 width, u32 height, u8 *dst) {
            auto *out = reinterpret_cast<u32 *>(dst);
            if (X::texture_as16(tf)) {
                // "As 16:16:16:16": 16 bits a component (RGBA16, red in the low half), filtered at that:
                // 8:8:8:8's bytes widened exactly (times 257), DXT's palettes computed at 16 bits; as
                // halves where the device cannot filter 16-bit unsigned normalised.
                auto *texels = reinterpret_cast<u64 *>(dst);
                if (tf == X::TF_8_8_8_8_AS_16_16_16_16) {
                    for (u32 y = 0; y < height; ++y)
                        for (u32 x = 0; x < width; ++x) {
                            const size_t at = 4 * (tiled ? X::tiled_offset_2d(x, y, pitch, 2) : size_t{y} * pitch + x);
                            u32 word = 0;
                            if (at + 4 <= size) std::memcpy(&word, data + at, 4);
                            word = gpu_swap(word, endian);
                            u64 v = 0;
                            for (u32 k = 0; k < 4; ++k) v |= u64{((word >> (8 * k)) & 0xff) * 257} << (16 * k);
                            texels[size_t{y} * width + x] = v;
                        }
                } else {
                    X::decode_compressed16(tf, data, size, pitch, width, height, endian, tiled, texels);
                }
                if (host != VK_FORMAT_R16G16B16A16_UNORM)
                    for (size_t i = 0; i < size_t{width} * height; ++i) {
                        u64 h = 0;
                        for (u32 k = 0; k < 4; ++k)
                            h |= u64{float_to_half(static_cast<float>((texels[i] >> (16 * k)) & 0xffff) / 65535.0f)} << (16 * k);
                        texels[i] = h;
                    }
            } else if (X::texture_compressed(f[1] & 0x3f)) {
                // DXT: its blocks decoded to RGBA8 here (xenos_texture.h).
                X::decode_compressed(f[1] & 0x3f, data, size, pitch, width, height, endian, tiled, out, signed_bytes);
            } else if (tf == X::TF_16) {
                // One 16-bit component (its two bytes within the swapped word, as 16-bit float's) by its
                // sign, times 2^(the exponent adjust), as one 32-bit float.
                const float scale = decode_scale(f);
                const u32 s = (f[0] >> 2) & 3;
                const bool integer = f[3] & 1;
                auto *texels = reinterpret_cast<float *>(dst);
                for (u32 y = 0; y < height; ++y)
                    for (u32 x = 0; x < width; ++x) {
                        const size_t at = 2 * (tiled ? X::tiled_offset_2d(x, y, pitch, 1) : size_t{y} * pitch + x);
                        u32 word = 0;
                        if ((at & ~size_t{3}) + 4 <= size) std::memcpy(&word, data + (at & ~size_t{3}), 4);
                        const u32 v = (gpu_swap(word, endian) >> (8 * (at & 2))) & 0xffff;
                        const float n = integer ? (s == 1 ? static_cast<float>(static_cast<i16>(v)) : static_cast<float>(v))
                                        : s == 1 ? std::max(-1.0f, static_cast<float>(static_cast<i16>(v)) / 32767.0f)
                                        : s == 2 ? static_cast<float>(v) / 65535.0f * 2.0f - 1.0f
                                                 : static_cast<float>(v) / 65535.0f;
                        texels[size_t{y} * width + x] = n * scale;
                    }
            } else if (X::texture_normalised32(tf)) {
                X::decode_number32(tf, data, size, pitch, width, height, endian, tiled, (f[0] >> 2) & 0xff, f[3] & 1, decode_scale(f), reinterpret_cast<float *>(dst));
            } else if (normalised16 && !words16) {
                // Each 16-bit component (x the low half of the first word after the swap) by its sign
                // (unsigned, signed, biased; gamma read as unsigned), times 2^(the exponent adjust).
                const u32 words = 1u << (texel_log2 - 2), count = 2 * words;
                const float scale = decode_scale(f);
                u32 sign[4];
                for (u32 k = 0; k < 4; ++k) sign[k] = (f[0] >> (2 + 2 * k)) & 3;
                const bool integer = f[3] & 1;
                auto *texels = reinterpret_cast<float *>(dst);
                for (u32 y = 0; y < height; ++y)
                    for (u32 x = 0; x < width; ++x) {
                        const size_t at = (size_t{4} << (texel_log2 - 2)) * (tiled ? X::tiled_offset_2d(x, y, pitch, texel_log2) : size_t{y} * pitch + x);
                        float *texel = texels + (size_t{y} * width + x) * count;
                        for (u32 k = 0; k < words; ++k) {
                            u32 word = 0;
                            if (at + 4 * k + 4 <= size) std::memcpy(&word, data + at + 4 * k, 4);
                            word = gpu_swap(word, endian);
                            for (u32 h = 0; h < 2; ++h) {
                                const u32 v = (word >> (16 * h)) & 0xffff, s = sign[2 * k + h];
                                const float n = integer ? (s == 1 ? static_cast<float>(static_cast<i16>(v)) : static_cast<float>(v))
                                                : s == 1 ? std::max(-1.0f, static_cast<float>(static_cast<i16>(v)) / 32767.0f)
                                                : s == 2 ? static_cast<float>(v) / 65535.0f * 2.0f - 1.0f
                                                         : static_cast<float>(v) / 65535.0f;
                                texel[2 * k + h] = n * scale;
                            }
                        }
                    }
            } else if (packed10) {
                // 2:10:10:10 (x in bits 0-9, y 10-19, z 20-29, w 30-31 of the word after the swap), 10:11:11
                // or 11:11:10 (w 1): each by its sign as the 16-bit formats', times 2^(the exponent adjust).
                const float scale = decode_scale(f);
                const bool integer = f[3] & 1;
                auto *texels = reinterpret_cast<float *>(dst);
                for (u32 y = 0; y < height; ++y)
                    for (u32 x = 0; x < width; ++x) {
                        const size_t at = 4 * (tiled ? X::tiled_offset_2d(x, y, pitch, 2) : size_t{y} * pitch + x);
                        u32 word = 0;
                        if (at + 4 <= size) std::memcpy(&word, data + at, 4);
                        word = gpu_swap(word, endian);
                        float *texel = texels + (size_t{y} * width + x) * 4;
                        for (u32 k = 0, shift = 0; k < 4; ++k) {
                            const u32 bits = X::packed_word_bits(tf, k);
                            if (!bits) {
                                texel[k] = 1.0f;
                                continue;
                            }
                            const u32 max = (1u << bits) - 1, v = (word >> shift) & max, s = (f[0] >> (2 + 2 * k)) & 3;
                            shift += bits;
                            const i32 as_signed = static_cast<i32>(v << (32 - bits)) >> (32 - bits);
                            const float n = integer ? (s == 1 ? static_cast<float>(as_signed) : static_cast<float>(v))
                                            : s == 1 ? std::max(-1.0f, static_cast<float>(as_signed) / static_cast<float>(max >> 1))
                                            : s == 2 ? static_cast<float>(v) / static_cast<float>(max) * 2.0f - 1.0f
                                                     : static_cast<float>(v) / static_cast<float>(max);
                            texel[k] = n * scale;
                        }
                    }
            } else if (X::texture_half_single(tf)) {
                // 16-bit float: the half at the texel's byte offset within its swapped 32-bit word,
                // widened to one 32-bit float (the host's R32).
                auto *texels = reinterpret_cast<float *>(dst);
                for (u32 y = 0; y < height; ++y)
                    for (u32 x = 0; x < width; ++x) {
                        const size_t at = 2 * (tiled ? X::tiled_offset_2d(x, y, pitch, 1) : size_t{y} * pitch + x);
                        u32 word = 0;
                        if ((at & ~size_t{3}) + 4 <= size) std::memcpy(&word, data + (at & ~size_t{3}), 4);
                        texels[size_t{y} * width + x] = half_to_float(static_cast<u16>(gpu_swap(word, endian) >> (8 * (at & 2))));
                    }
            } else if (float_vector || words16) {
                // 8 or 16 bytes a texel: each 32-bit word after the swap, in memory order.
                const u32 words = static_cast<u32>(texel_bytes / 4);
                auto *texels = reinterpret_cast<u32 *>(dst);
                for (u32 y = 0; y < height; ++y)
                    for (u32 x = 0; x < width; ++x) {
                        const size_t at = texel_bytes * (tiled ? X::tiled_offset_2d(x, y, pitch, texel_log2) : size_t{y} * pitch + x);
                        for (u32 k = 0; k < words; ++k) {
                            u32 word = 0;
                            if (at + 4 * k + 4 <= size) std::memcpy(&word, data + at + 4 * k, 4);
                            texels[(size_t{y} * width + x) * words + k] = gpu_swap(word, endian);
                        }
                    }
            } else if (packed16) {
                X::decode_packed16(packed16, data, size, pitch, width, height, endian, tiled, out);
            } else {
                // By 32x32 macro tiles: a texel's place is its tile's (the tile origin's) plus
                // one that depends on its place in the tile alone (tested against
                // tiled_offset_2d over every texel of many pitches and sizes), from a table.
                // Each texel's own address arithmetic had been ~11% of this thread at
                // BioShock Infinite's title screen (its video's planes, 8-bit, each frame).
                static const auto in_tile = [] {
                    std::array<std::array<u32, 1024>, 3> t{};
                    for (u32 b = 0; b < 3; ++b)
                        for (u32 y = 0; y < 32; ++y)
                            for (u32 x = 0; x < 32; ++x) t[b][y * 32 + x] = X::tiled_offset_2d(x, y, 32, b);
                    return t;
                }();
                // Each texel's place (in texels from the base) to `put`, with its number in the surface.
                const auto each_texel = [&](u32 log2b, auto &&put) {
                    if (!tiled) {
                        for (u32 y = 0; y < height; ++y)
                            for (u32 x = 0; x < width; ++x) put(size_t{y} * width + x, y * pitch + x);
                        return;
                    }
                    const u32 *table = in_tile[log2b].data();
                    for (u32 ty = 0; ty < height; ty += 32)
                        for (u32 tx = 0; tx < width; tx += 32) {
                            const u32 base = X::tiled_offset_2d(tx, ty, pitch, log2b);
                            const u32 y_end = std::min(height, ty + 32), x_end = std::min(width, tx + 32);
                            for (u32 y = ty; y < y_end; ++y) {
                                const u32 *row = table + (y & 31) * 32;
                                for (u32 x = tx; x < x_end; ++x) put(size_t{y} * width + x, base + row[x & 31]);
                            }
                        }
                };
                if (eight || eight_eight) {
                    // Their bytes alone, each from its place in the word before the swap.
                    const u32 swap = endian == 1 ? 1 : endian == 2 ? 3 : endian == 3 ? 2 : 0;
                    const auto byte = [&](u32 at) -> u8 { return (at | 3u) < size ? data[at ^ swap] : 0; };
                    if (eight) return each_texel(0, [&](size_t to, u32 at) { dst[to] = byte(at); });
                    return each_texel(1, [&](size_t to, u32 at) { dst[2 * to] = byte(2 * at), dst[2 * to + 1] = byte(2 * at + 1); });
                }
                // A texel from its place (in texels from the base): a 32-bit word.
                const auto texel = [&](u32 at) -> u32 {
                    at *= 4;
                    u32 word = 0;
                    if (at + 4 <= size) std::memcpy(&word, data + at, 4);
                    word = gpu_swap(word, endian);
                    if (depth_texels) {
                        const u32 d = word >> 8;
                        word = std::bit_cast<u32>(depth_texels == X::TF_24_8_FLOAT ? from_20e4(d) : static_cast<float>(d) / 16777215.0f);
                    }
                    return word;
                };
                each_texel(2, [&](size_t to, u32 at) { out[to] = texel(at); });
            }
            };
            // A surface decoded from its place in the stored one (a packed tail's: x, y in texels): the
            // region up to it decoded, then its rectangle kept.
            const auto decode_at = [=](const u8 *data, size_t size, u32 pitch_at, u32 x, u32 y, u32 w, u32 h, u8 *dst) {
                if (as_blocks) return X::untile_blocks(tf, data, size, pitch_at, x, y, w, h, endian, tiled, dst);
                if (!x && !y) return decode_surface(data, size, pitch_at, w, h, dst);
                std::vector<u8> region(size_t{x + w} * (y + h) * texel_bytes);
                decode_surface(data, size, pitch_at, x + w, y + h, region.data());
                for (u32 r = 0; r < h; ++r)
                    std::memcpy(dst + size_t{r} * w * texel_bytes, region.data() + (size_t{y + r} * (x + w) + x) * texel_bytes, size_t{w} * texel_bytes);
            };
            // A small texture with a packed tail: its base at its place there (the capture's).
            u32 base_x = 0, base_y = 0;
            if (!volume && ((f[5] >> 11) & 1)) X::packed_place(width, height, 0, X::texture_compressed(f[1] & 0x3f) ? 4 : 1, base_x, base_y);
            // A tiled 3D texture of 32-bit texels in 32x32 slices: its texels moved from the 3D layout
            // (xenos_tiling.h tiled_offset_3d_32) to each slice's place as a 2D tiled surface, which the
            // decode reads. Far Cry 3's colour-grading LUT.
            std::vector<u8> retiled;
            const std::vector<u8> *source = &bytes;
            size_t face_stride_used = stride;
            if (volume && tiled && texel_log2 == 2 && !X::texture_compressed(tf) && pitch == 32 && width <= 32 && height <= 32) {
                retiled.assign(size_t{faces} * 4096, 0);
                for (u32 z = 0; z < faces; ++z)
                    for (u32 y = 0; y < 32; ++y)
                        for (u32 x = 0; x < 32; ++x) {
                            const size_t from = size_t{X::tiled_offset_3d_32(x, y, z)} * 4, to = size_t{z} * 4096 + size_t{X::tiled_offset_2d(x, y, 32, 2)} * 4;
                            if (from + 4 <= bytes.size()) std::memcpy(retiled.data() + to, bytes.data() + from, 4);
                        }
                source = &retiled;
                face_stride_used = 4096;
            }
            // Its mip levels (stored on their own: xenos_texture.h mip_levels) come each after the last in the staging buffer, from
            // the mip bytes the CP copied.
            const auto fill = [=, own = source == &retiled, retiled = std::move(retiled), from_ram = &bytes, to = static_cast<u8 *>(staging.mapped),
                               allocator = vk->allocator, filled = staging.allocation] {
                const std::vector<u8> &base = own ? retiled : *from_ram;
                for (u32 face = 0; face < faces; ++face) {
                    const size_t from = size_t{face} * face_stride_used;
                    decode_at(base.data() + std::min(from, base.size()), base.size() > from ? base.size() - from : 0, pitch, base_x, base_y, width, height,
                              to + face * surface_bytes(width, height));
                }
                for (u32 level = 0; level < mip_count; ++level) {
                    const X::mip_level &m = mips[level];
                    const size_t avail = mip_bytes ? mip_bytes->size() : 0;
                    for (u32 face = 0; face < faces; ++face) {
                        const size_t from = m.offset + size_t{face} * m.bytes;
                        decode_at(mip_bytes->data() + std::min(from, avail), avail > from ? avail - from : 0, m.pitch, m.x, m.y, m.width, m.height,
                                  to + mip_staging[level] + face * surface_bytes(m.width, m.height));
                    }
                }
                vmaFlushAllocation(allocator, filled, 0, VK_WHOLE_SIZE);
            };
            // (The debugging aids below read the texels: made at once for them.)
            static const bool looked_at = test_env("XBOX360_TEXTURE_DUMP") || test_env("XBOX360_MIP_CHECK");
            if (looked_at) fill();
            else helpers->put(fill);
            // XBOX360_TEXTURE_DUMP=address[,address...] (a debugging aid): that texture's decoded base
            // (its faces or slices stacked), its host texels as they are, written to
            // texture_<address>_<width>x<rows>_<bytes a texel>.raw in the current folder; `cubes`
            // among them: every cube map, each time it is decoded.
            if (static const char *dump = test_env("XBOX360_TEXTURE_DUMP"); dump) {
                char name[96];
                std::snprintf(name, sizeof name, "%08x", f[1] & ~0xfffu);
                if (std::strstr(dump, name) || (cube && std::strstr(dump, "cubes"))) {
                    std::snprintf(name, sizeof name, "texture_%08x_%ux%u_%zu.raw", f[1] & ~0xfffu, width, rows, texel_bytes);
                    if (FILE *file = std::fopen(name, "wb")) {
                        std::fwrite(staging.mapped, 1, size_t{width} * rows * texel_bytes, file);
                        std::fclose(file);
                        std::fprintf(stderr, "[xenos renderer] XBOX360_TEXTURE_DUMP: %s\n", name);
                    }
                }
            }
            // XBOX360_MIP_CHECK=1: a small texture whose base sits in its packed tail, its level 1 there (the
            // same surface) against a 2x2 box of the base at its place (the first 30).
            if (static const bool mip_check = test_env("XBOX360_MIP_CHECK") != nullptr;
                mip_check && (base_x || base_y) && ((f[4] >> 6) & 0xf) >= 1 && host == VK_FORMAT_R8G8B8A8_UNORM && faces == 1) {
                static u32 checked = 0;
                u32 x1 = 0, y1 = 0;
                const u32 block = X::texture_compressed(f[1] & 0x3f) ? 4 : 1;
                if (checked++ < 30 && X::packed_place(width, height, 1, block, x1, y1)) {
                    const u32 w1 = std::max(width >> 1, 1u), h1 = std::max(height >> 1, 1u);
                    std::vector<u8> one(size_t{w1} * h1 * 4);
                    decode_at(bytes.data(), bytes.size(), pitch, x1, y1, w1, h1, one.data());
                    const u8 *b0 = static_cast<const u8 *>(staging.mapped);
                    double sum = 0;
                    for (u32 y = 0; y < h1; ++y)
                        for (u32 x = 0; x < w1; ++x)
                            for (u32 ch = 0; ch < 4; ++ch) {
                                u32 total = 0;
                                for (u32 dy = 0; dy < 2; ++dy)
                                    for (u32 dx = 0; dx < 2; ++dx)
                                        total += b0[(size_t{std::min(height - 1, y * 2 + dy)} * width + std::min(width - 1, x * 2 + dx)) * 4 + ch];
                                sum += std::abs(total / 4.0 - one[(size_t{y} * w1 + x) * 4 + ch]);
                            }
                    std::fprintf(stderr, "[xenos renderer] XBOX360_MIP_CHECK small %08x format %u %ux%u base at (%u,%u), level 1 at (%u,%u): %.1f\n",
                                 f[1] & ~0xfffu, f[1] & 0x3f, width, height, base_x, base_y, x1, y1, sum / (double(w1) * h1 * 4));
                }
            }
            // XBOX360_MIP_CHECK=1 (a debugging aid): each R8G8B8A8 texture's levels against a 2x2 box of the
            // level before, as a mean difference a channel (0-255), the first 60 textures with levels:
            // a level read from the wrong place (another level, or none) differs far more than a
            // filtered one.
            if (static const bool mip_check = test_env("XBOX360_MIP_CHECK") != nullptr; mip_check && mip_count && host == VK_FORMAT_R8G8B8A8_UNORM) {
                static u32 checked = 0, layered = 0;
                if (const u32 k = faces > 1 ? 0 : checked++; faces > 1 ? layered++ < 30 : k < 40 || (k >= 1000 && k < 1030) || (k >= 3000 && k < 3030)) {
                    std::string line;
                    u32 pw = width, ph = height;
                    const u8 *prev = static_cast<const u8 *>(staging.mapped);
                    for (u32 level = 0; level < mip_count; ++level) {
                        const X::mip_level &m = mips[level];
                        const u8 *cur = static_cast<const u8 *>(staging.mapped) + mip_staging[level];
                        double sum = 0;
                        for (u32 y = 0; y < m.height; ++y)
                            for (u32 x = 0; x < m.width; ++x)
                                for (u32 ch = 0; ch < 4; ++ch) {
                                    u32 total = 0, n = 0;
                                    for (u32 dy = 0; dy < 2; ++dy)
                                        for (u32 dx = 0; dx < 2; ++dx) {
                                            const u32 sx = std::min(pw - 1, x * 2 + dx), sy = std::min(ph - 1, y * 2 + dy);
                                            total += prev[(size_t{sy} * pw + sx) * 4 + ch], ++n;
                                        }
                                    sum += std::abs(double(total) / n - cur[(size_t{y} * m.width + x) * 4 + ch]);
                                }
                        char part[96];
                        const double mean = sum / (double(m.width) * m.height * 4);
                        std::snprintf(part, sizeof part, " %u:%ux%u%s %.1f", level + 1, m.width, m.height, m.x || m.y ? "t" : "", mean);
                        line += part;
                        // A packed level far off: where in its tail surface (up to 128 texels square) the
                        // box of the level before matches best.
                        if (mean > 6 && (m.x || m.y) && mip_bytes) {
                            const u32 tw = std::min(m.pitch, 128u), th = std::min(m.rows, 128u), step = X::texture_compressed(f[1] & 0x3f) ? 4 : 1;
                            std::vector<u8> tail(size_t{tw} * th * 4);
                            const size_t avail = mip_bytes->size();
                            decode_surface(mip_bytes->data() + std::min<size_t>(m.offset, avail), avail > m.offset ? avail - m.offset : 0, m.pitch, tw, th,
                                           tail.data());
                            double best = 1e9;
                            u32 bx = 0, by = 0;
                            for (u32 oy = 0; oy + m.height <= th; oy += step)
                                for (u32 ox = 0; ox + m.width <= tw; ox += step) {
                                    double d = 0;
                                    for (u32 y = 0; y < m.height; ++y)
                                        for (u32 x = 0; x < m.width; ++x)
                                            for (u32 ch = 0; ch < 4; ++ch) {
                                                u32 total = 0;
                                                for (u32 dy = 0; dy < 2; ++dy)
                                                    for (u32 dx = 0; dx < 2; ++dx)
                                                        total += prev[(size_t{std::min(ph - 1, y * 2 + dy)} * pw + std::min(pw - 1, x * 2 + dx)) * 4 + ch];
                                                d += std::abs(total / 4.0 - tail[(size_t{oy + y} * tw + ox + x) * 4 + ch]);
                                            }
                                    d /= double(m.width) * m.height * 4;
                                    if (d < best) best = d, bx = ox, by = oy;
                                }
                            std::snprintf(part, sizeof part, " [at (%u,%u), best (%u,%u) %.1f]", m.x, m.y, bx, by, best);
                            line += part;
                        }
                        prev = cur, pw = m.width, ph = m.height;
                    }
                    std::fprintf(stderr, "[xenos renderer] XBOX360_MIP_CHECK %08x format %u %ux%u%s%s levels %u-%u:%s\n", f[1] & ~0xfffu, f[1] & 0x3f, width,
                                 height, cube ? " cube" : stacked ? " stacked" : "", (f[5] >> 11) & 1 ? " packed" : "", (f[4] >> 2) & 0xf, (f[4] >> 6) & 0xf,
                                 line.c_str());
                }
            }
            if (times.phases) phase(PHASE_UPLOAD); // a texture from RAM uploaded (XBOX360_RENDER_TIMES=5's uploads)
            image_barrier(cb, img.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            std::array<VkBufferImageCopy, 1 + X::MAX_MIP_LEVELS> copies{};
            copies[0].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copies[0].imageExtent = {width, rows, 1};
            for (u32 level = 0; level < mip_count; ++level) {
                VkBufferImageCopy &m = copies[1 + level];
                m.bufferOffset = mip_staging[level];
                m.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level + 1, 0, 1};
                m.imageExtent = {mips[level].width, mips[level].height * faces, 1};
            }
            vkCmdCopyBufferToImage(cb, staging.handle, img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1 + mip_count, copies.data());
            ++recording_makeup[7];
            image_barrier(cb, img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          SAMPLING_STAGES);
            if (times.phases) phase(PHASE_OTHER);
            bound.images[used] = {sampler(f, !filterable(host)), img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            bound.binding[slot] = in_order(slot, used++);
        }
        if (used > texture_bindings) {
            // More than the device binds: each texture (with its sampler) once, whichever slots name it.
            std::array<u32, TEXTURE_BINDINGS> to{};
            u32 kept = 0;
            for (u32 i = 0; i < used; ++i) {
                u32 at = 0;
                while (at < kept && (bound.images[at].sampler != bound.images[i].sampler || bound.images[at].imageView != bound.images[i].imageView)) ++at;
                if (at == kept) bound.images[kept++] = bound.images[i];
                to[i] = at;
            }
            if (kept > texture_bindings) {
                report_unmodelled("xenos renderer", "a draw reads more textures than the device's shaders do: those past its number black");
                kept = texture_bindings;
                bound.images[kept - 1] = {dummy_sampler, dummy_texture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            }
            for (u32 &at : bound.binding) at = std::min(to[at], kept - 1);
            used = kept;
        }
        if (note.drops) drop(c);
    }
    const auto tr1 = job_times::clock::now();

    struct pending_resolve {
        size_t command{};
        buffer readback;
        bool float32{}; // the target's pixels four 32-bit floats
        bool pair32{};  // two (a 32:32 float target's)
        buffer stencil; // a depth resolve's
        // The destination's bytes over the rectangle's macro tiles as the GPU encoded them (from
        // byte encoded_from of the destination): retire copies the rectangle's own into RAM.
        buffer encoded;
        u32 encoded_from{};
    };
    std::vector<pending_resolve> resolves;
    // The resolves' encoded tiles to read back, copied at the batch's end in one transfer (each had
    // been its own, between the resolve's compute pass and the next render pass; Metal changes
    // encoder for each). A later resolve over the same tiles in the batch may have written them by
    // then: retire stores each rectangle in order, the last one's texels last, as before.
    struct readback_copy {
        VkBuffer from, to;
        VkBufferCopy region;
    };
    std::vector<readback_copy> readback_copies;
    VkFramebuffer current = VK_NULL_HANDLE;
    // The open draw pass's targets, size and colour formats.
    colors current_ts{};
    const target *current_zt = nullptr;
    VkExtent2D current_extent{};
    formats current_formats{};
    if (queries) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
    const auto fail = [&](const char *what) {
        if (error.empty()) error = what;
        if (current) vkCmdEndRenderPass(cb);
        vkEndCommandBuffer(cb);
        drop_batch(); // (its constants may be being written)
        release();
        for (auto &r : resolves) free_buffer(r.readback), free_buffer(r.stencil), free_buffer(r.encoded);
        return false;
    };
    // A memory dependency over every buffer: the earlier stages' writes before the later's accesses.
    const auto memory_barrier = [&](VkPipelineStageFlags from, VkAccessFlags from_access, VkPipelineStageFlags to, VkAccessFlags to_access) {
        widen(from, to, from_access, to_access);
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = from_access;
        mb.dstAccessMask = to_access;
        vkCmdPipelineBarrier(cb, from, to, 0, 1, &mb, 0, nullptr, 0, nullptr);
    };
    // Writes the host reads once the batch is done (exports into RAM, depth resolves' readbacks, occlusion results):
    // made visible to it by one barrier at the batch's end. MoltenVK applies a barrier to the host stage to every
    // resource the device holds; one each had cost the submit thread ~a third of its encoding (Red Dead Redemption).
    // (Where that walk is all the driver does for it, none: host_barriers, in setup.)
    bool host_reads = false;
    // A compute pass's descriptor set: its storage buffers at bindings 0 on.
    // (`last_at`, `last_bytes`: the last one's part bound.)
    const auto compute_set = [&](VkDescriptorSetLayout set_layout_of, std::initializer_list<VkBuffer> buffers, VkDeviceSize last_at = 0,
                                 VkDeviceSize last_bytes = VK_WHOLE_SIZE) -> VkDescriptorSet {
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = slot.pool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &set_layout_of;
        VkDescriptorSet set{};
        if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
        VkDescriptorBufferInfo infos[4]{};
        VkWriteDescriptorSet writes[4]{};
        u32 i = 0;
        for (VkBuffer b : buffers) {
            infos[i] = {b, 0, VK_WHOLE_SIZE};
            if (i + 1 == buffers.size()) infos[i].offset = last_at, infos[i].range = last_bytes;
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &infos[i], nullptr};
            ++i;
        }
        vkUpdateDescriptorSets(device, i, writes, 0, nullptr);
        return set;
    };
    // A set of a layout, its descriptors the caller's to write.
    const auto direct_set = [&](VkDescriptorSetLayout set_layout_of, std::initializer_list<VkWriteDescriptorSet> writes) -> VkDescriptorSet {
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = slot.pool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &set_layout_of;
        VkDescriptorSet set{};
        if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
        if (writes.size()) vkUpdateDescriptorSets(device, static_cast<u32>(writes.size()), writes.begin(), 0, nullptr);
        return set;
    };
    // The target a resolve's conversion reads itself (direct_resolves), in a layout a compute pass reads.
    struct direct_source {
        VkImageView view{}, stencil{};
        VkImageLayout layout{};
        u32 pipeline{}; // resolve_direct_pipelines': 0 colour, 1 multisampled, 2 depth, 3 multisampled
        u32 source{};   // resolve_push::source
        // The view is the destination's picture (the resolve's pixels there once the caller has copied them, after the
        // encode is recorded or put off): the encode may be put off, reading it when it runs.
        bool put_off{};
        // Nothing is converted: the next command writes all its bytes (overwritten_next).
        bool dead{};
        // The view is a texture's image the resolve writes itself (by_resolve): its texels back into the destination's words by this.
        bool decoded{};
        u32 decoded_kind{}, decoded_flags{};
        float decoded_scale{1.0f};
        VkImageView words{}; // its image as whole numbers: the words as they are (xenos_words.comp), decoded_kind their texel's size
        u32 picture_at{}; // resolve_push::picture_at, where the view is a picture
    };
    // How a texture a resolve has written gives the destination's words back exactly (direct_source's decoded_ fields): its bits, where
    // they are the words (floats); 8:8:8:8 as it is; unsigned 2:10:10:10, 10:11:11, 11:11:10 and 16 bits a component, n / (2^bits - 1)
    // times a power of two in 32-bit floats. False: not known to.
    const auto gives_back = [](const pending_decode &d, direct_source &from) {
        const untile_push &t = d.push;
        const bool plain = !(t.signs & 0x3fdu); // unsigned, normalised
        from.decoded = true, from.view = d.img.view, from.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (d.words) {
            from.words = d.words, from.decoded_kind = t.texel_log2;
            return true;
        }
        if (t.kind == 0 && t.image_format == 0) return true;
        if (t.kind == 0 && t.image_format == 7) {
            from.source = 1, from.decoded_kind = 4, from.decoded_flags = 8, from.decoded_scale = 1.0f; // (as a 2:10:10:10 target's own)
            return true;
        }
        if (t.kind == 4 && (t.image_format == 6 || t.image_format == 8)) { // (16:16:16:16 as it is: n / (2^16 - 1), or signed / (2^15 - 1))
            from.source = 3, from.decoded_flags = 64, from.decoded_scale = 1.0f, from.decoded_kind = t.image_format == 8 ? 2 : 1;
            return true;
        }
        if (!plain || !(t.image_format == 3 || (t.image_format == 2 && t.kind == 3 && t.texel_log2 == 2)) || !((t.kind >= 5 && t.kind <= 7) || (t.kind == 3 && t.texel_log2 >= 2))) return false;
        from.source = 3, from.decoded_flags = 64, from.decoded_scale = 1.0f / t.scale;
        from.decoded_kind = t.kind == 5 ? 4 : t.kind == 6 ? 8 : t.kind == 7 ? 9 : 1;
        if (t.kind == 3 && t.texel_log2 == 2) from.decoded_flags |= 16;
        return true;
    };
    // A copy just made or carried on for a resolve or a kept memory export, as [base, base + size): pages the CPU had taken back
    // from the ones it carries on, RAM's bytes over the copy's (after everything before it in the batch that reads the copy).
    const auto lay_taken = [&](const X::render_command &c, const gpu_memory &m, u32 base, u32 size) {
        if (c.rare().taken_pages.empty()) return;
        memory_barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        for (const auto &p : c.rare().taken_pages) {
            const u64 b = std::max<u64>(p.address, base), e = std::min<u64>(u64{p.address} + p.bytes.size(), u64{base} + size) & ~u64{3};
            if (e > b) vkCmdUpdateBuffer(cb, m.bytes.handle, b - base, e - b, p.bytes.data() + (b - p.address));
        }
        memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    };
    // Its pages' record, for take_back: the joined copies' carried over (their bytes in the new copy once this batch is done),
    // the written range's own pages new.
    const auto note_copy = [&](u64 serial, const gpu_memory &m, const std::vector<std::pair<u32, gpu_memory>> &joined, u32 base, u32 size, u32 dest, u32 need) {
        const std::lock_guard held(kept_lock);
        kept_copy k;
        k.size = size;
        k.bytes = m.bytes;
        const size_t pages = ((u64{base} + size - 1) >> 12) - (base >> 12) + 1;
        const bool in_place = joined.size() == 1 && joined[0].second.bytes.handle == m.bytes.handle;
        // Written where it lay, over the same range: its record stands but for the written range's pages (made anew, page by
        // page, for each resolve into a large copy: 4% of the render worker's time in Far Cry 3 on a Steam Deck).
        if (const auto was = in_place && joined[0].first == base ? kept_copies.find(base) : kept_copies.end(); was != kept_copies.end() && was->second.pages.size() == pages) {
            k.pages = std::move(was->second.pages);
            kept_copies.erase(was);
        }
        k.pages.resize(pages);
        for (const auto &[b, old] : joined)
            if (const auto was = kept_copies.find(b); was != kept_copies.end()) {
                for (size_t i = 0; i < was->second.pages.size(); ++i) {
                    const auto &from = was->second.pages[i];
                    auto &to = k.pages[(b >> 12) - (base >> 12) + i];
                    to.serial = std::max(to.serial, from.serial);
                    to.ready = in_place ? from.ready : m.writer;
                    to.taken |= from.taken;
                }
                kept_copies.erase(was);
            }
        kept_copies.erase(base);
        if (m.kept && size) {
            const u64 end = std::min<u64>(u64{dest} + std::max(need, 1u), u64{base} + size);
            for (u64 page = dest >> 12; page <= (end - 1) >> 12; ++page)
                k.pages[page - (base >> 12)] = {serial, m.writer, false};
            kept_copies.emplace(base, std::move(k));
        }
    };
    // A resolve's conversion as xenos_resolve.comp takes it: its rectangle, the destination's layout and what is done to a pixel (not
    // where it is read from, nor where the destination lies in a copy or an image). `float32`: the target's pixels four 32-bit floats.
    const auto conversion_of = [&](const X::render_command &c, bool float32, bool depth) {
        const u32 info = c.reg(CTX::RB_COPY_DEST_INFO);
        resolve_push push{};
        push.rect_x = c.rect_x;
        push.rect_y = c.rect_y;
        push.rect_w = c.rect_w;
        push.rect_h = c.rect_h;
        push.pitch = c.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff;
        push.mode = info & 3;
        push.flags = (info >> 24) & 1;
        push.scale = std::ldexp(1.0f, static_cast<i32>(info << 10) >> 26);
        const u32 sf = (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf;
        if (resolve_general(c)) {
            // Any other pair of formats (xenos_resolve_texel.h): the destination's in flags bits 8-13, the number type 14-16, raw 17, the
            // host's pixel 20-23 (as `source` says it), the target's format 24-27; mode the endian swap, its 64- and 128-bit ones too.
            push.kind = 15;
            push.mode = info & 7;
            push.flags |= ((info >> 7) & 0x3f) << 8 | ((info >> 13) & 7) << 14 | (((c.reg(CTX::RB_COPY_CONTROL) >> 20) & 3) ? 0u : 1u << 17) |
                          resolve_host_pixel(sf, float32) << 20 | sf << 24;
        } else if (depth) {
            push.kind = 5;
            push.flags |= (depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ? 2u : 0u) | (((c.reg(CTX::RB_DEPTH_INFO) >> 16) & 1) ? 4u : 0u);
        } else if (sf == 0xe && ((info >> 7) & 0x3f) == 30) {
            push.kind = 6;
        } else if (sf == 0xf) {
            push.kind = 14; // 32:32 float into 32:32, 32 or 16:16 float (the format in flags bits 8-13)
            push.flags |= ((info >> 7) & 0x3f) << 8;
        } else if ((sf == 0 || sf == 1) && (((info >> 7) & 0x3f) == 3 || ((info >> 7) & 0x3f) == 4 || ((info >> 7) & 0x3f) == 5 ||
                                            ((info >> 7) & 0x3f) == 10 || ((info >> 7) & 0x3f) == 15 || ((info >> 7) & 0x3f) == 7)) {
            push.kind = 12; // 8:8:8:8 into a 16-bit packed format or 2:10:10:10 (the format in flags bits 8-13)
            push.flags |= ((info >> 7) & 0x3f) << 8;
        } else if ((sf == 0 || sf == 1) && ((info >> 7) & 0x3f) == 2) {
            push.kind = 13; // 8:8:8:8 into 8 (its red byte)
        } else if ((info & 8) && (sf == 0 || sf == 1 || sf == 0xe)) {
            // Into a 3D texture's slice (xenos_draw.cpp): the word as it is, by the 3D layout from the
            // group's base, the slice in the group in flags bits 14-15.
            push.flags |= 0x10000u | ((info >> 4) & 3u) << 14 | ((info >> 6) & 1u) << 17;
        } else if (sf == 2 || sf == 3 || sf == 4 || sf == 5 || sf == 6 || sf == 7 || sf == 0xc) {
            const u32 format = (info >> 7) & 0x3f, number = (info >> 13) & 7;
            push.kind = format == 7 ? 4 : format == 6 ? 7 : format == 16 ? 8 : format == 17 ? 9 : format == 32 || format == 31 || format == 30 ? 3
                      : number == 3 ? 11 : number == 2 ? 10 : number == 1 ? 2 : 1;
            if (format == 25 || format == 31) push.flags |= 16u; // two components, 32 bits a texel
            if (format == 30 || format == 24) push.flags |= 32u; // red alone, 16 bits a texel
            if (sf == 2) push.flags |= 8u; // its pixels 10:10:10:2 words, not halves
            if (float32) push.flags |= 64u; // its pixels four 32-bit floats
            if (push.kind == 4 || (push.kind >= 7 && push.kind <= 9)) push.flags |= (number & 3) << 8;
        }
        return push;
    };
    // A resolve's rectangle encoded into its destination's GPU copy (made from the captured bytes,
    // or carried on from the pending resolves' before it: render_command::chain), as retire writes
    // it into RAM. After its readback's copy, which it reads.
    // `picture_out`: a depth resolve's picture (in GENERAL), written with the bytes: encoded at once.
    const auto encode_resolve = [&](const X::render_command &c, pending_resolve &r, bool depth, const direct_source *direct = nullptr,
                                    VkImageView picture_out = VK_NULL_HANDLE, u32 picture_out_at = 0) -> bool {
        const u32 dest = c.memory[0].address, need = c.dest_extent;
        std::vector<std::pair<u32, gpu_memory>> joined;
        const auto [lo, hi] = place_resolve(memories, dest, need, c.chain, joined);
        const u32 base = static_cast<u32>(lo), size = static_cast<u32>(hi - lo);
        // XBOX360_ENCODE_LOG=address (a debugging aid): each resolve into that destination, how its GPU copy is placed.
        if (static const char *log_at = test_env("XBOX360_ENCODE_LOG"); log_at && std::strtoul(log_at, nullptr, 16) == dest) {
            std::fprintf(stderr, "[xenos encode log] batch %llu: resolve into %08x (%u bytes, captured %zu, depth %d, info %08x): chain %d keep %d; copy %08x+%x written %llu; joined:",
                         static_cast<unsigned long long>(batch_number), dest, need, c.memory.empty() ? size_t{0} : c.memory[0].bytes.size(), int(depth),
                         c.reg(CTX::RB_COPY_DEST_INFO), int(c.chain), int(c.keep), base, size, static_cast<unsigned long long>(memory_writes + 1));
            for (const auto &[b, old] : joined)
                std::fprintf(stderr, " %08x+%x (kept %d, put off %zu)", b, old.size, int(old.kept), old.pending.size());
            std::fprintf(stderr, "\n");
        }
        // (By name: filled in by position, a field added in the middle had turned `kept` off, and the boot's check E74.)
        gpu_memory m{.size = size, .written = ++memory_writes, .serial = c.serial, .recorded = c.recorded_tick, .kept = c.keep};
        for (const auto &[b, old] : joined)
            if (old.recorded && (!m.recorded || old.recorded < m.recorded)) m.recorded = old.recorded;
        if (c.chain && joined.size() == 1 && joined[0].first == base && joined[0].second.size == size) {
            // Within the one copy it carries on: written in place.
            dest_left_in_place += c.dest_left;
            m.bytes = joined[0].second.bytes;
            m.serial = std::max(m.serial, joined[0].second.serial);
            m.kept |= joined[0].second.kept;
            m.pending = std::move(joined[0].second.pending);
        } else {
            // A new copy: the captured bytes, the joined copies' own over them (the newest last);
            // those it replaces freed once this batch (and so every one before) retires.
            if (!make_buffer(std::max<VkDeviceSize>(size, 4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, m.bytes)) {
                for (auto &[b, old] : joined) memories[b] = std::move(old);
                return false;
            }
            // (The capture and the joined copies together cover the union: each overlaps it.) None
            // captured where the rectangle covers it all.
            if (c.memory[0].bytes.size() == need) {
                std::memcpy(static_cast<u8 *>(m.bytes.mapped) + (dest - base), c.memory[0].bytes.data(), need);
                vmaFlushAllocation(vk->allocator, m.bytes.allocation, 0, VK_WHOLE_SIZE);
            } else if (c.dest_left && memory && memory->ram && u64{dest} + need <= memory->ram_size) {
                // Left by the command processor for an in-place write, and this is a new copy: RAM's bytes now (the
                // destination's pages are kept from the CPU). Not expected often: said, and counted.
                if (dest_left_read++ < 8)
                    std::fprintf(stderr, "xenos renderer: a resolve into %08x+%x was left to its copy and makes a new one (%08x+%x of %zu joined): its "
                                         "old bytes read from RAM\n", dest, need, base, static_cast<u32>(size), joined.size());
                std::memcpy(static_cast<u8 *>(m.bytes.mapped) + (dest - base), memory->ram + dest, need);
                vmaFlushAllocation(vk->allocator, m.bytes.allocation, 0, VK_WHOLE_SIZE);
            }
            // The joined copies' put-off encodes run first (their bytes are copied below). Carried on (chain): all their
            // bytes over the captured ones. Not carried on: its own extent is the capture's (or, where none was captured,
            // the rectangle's alone), but the union reaches past it where a joined copy was larger, and those bytes are the
            // joined copies' still: carried over outside its extent, their encodes run, not dropped. (Far Cry 3: its
            // two 1280x720 surfaces at 147c0000 and 14b58000 had been joined end to end into one copy; the depth resolved
            // into the first, 704 rows, no longer reaches the second, so a resolve into the second went on unchained and
            // dropped the copy, the depth's put-off encodes with it: the post passes read zeros for depth.)
            // Not those whose bytes do not outlive this resolve: one writing only within its own extent (not carried on:
            // none of those bytes are carried over), or (carried on) one this resolve writes every texel of.
            const u64 own_lo = dest, own_hi = u64{dest} + need;
            const u32 own_info = c.reg(CTX::RB_COPY_DEST_INFO), own_pitch = c.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff;
            for (auto &[b, old] : joined) {
                std::erase_if(old.pending, [&](deferred_encode &e) {
                    const bool dead = c.chain ? e.dest == dest && e.pitch == own_pitch && e.info == own_info && e.rect_x >= c.rect_x && e.rect_y >= c.rect_y &&
                                                    e.rect_x + e.rect_w <= c.rect_x + c.rect_w && e.rect_y + e.rect_h <= c.rect_y + c.rect_h
                                              : e.extent && e.dest >= own_lo && u64{e.dest} + e.extent <= own_hi;
                    if (dead) {
                        if (e.pixels.handle) made.buffers.push_back(e.pixels);
                        if (e.stencil.handle) made.buffers.push_back(e.stencil);
                        ++encodes_dropped;
                    }
                    return dead;
                });
                if (!flush_encodes(cb, slot.pool, made, old, false)) return false;
            }
            if (!joined.empty())
                memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            for (size_t k = 0; k < joined.size(); ++k) {
                auto &[b, old] = joined[k];
                // Later copies over earlier ones where they overlap: one copy a time, ordered.
                if (k) memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                if (c.chain) {
                    const VkBufferCopy region{0, b - base, old.size};
                    vkCmdCopyBuffer(cb, old.bytes.handle, m.bytes.handle, 1, &region);
                } else {
                    // Its parts before and after the resolve's own extent.
                    VkBufferCopy parts[2];
                    u32 count = 0;
                    const u64 ob = b, oe = u64{b} + old.size;
                    if (ob < own_lo) parts[count++] = {0, ob - base, std::min(oe, own_lo) - ob};
                    if (oe > own_hi) {
                        const u64 from = std::max(ob, own_hi);
                        parts[count++] = {from - ob, from - base, oe - from};
                    }
                    // Each within the new copy (place_resolve's region holds every joined copy): checked, as a copy past a
                    // buffer's end faults the GPU on Metal.
                    for (u32 i = 0; i < count; ++i)
                        if (parts[i].dstOffset + parts[i].size > size || parts[i].srcOffset + parts[i].size > old.size) {
                            std::fprintf(stderr, "xenos renderer: a resolve's carried-over bytes (%08x+%x of a copy at %08x+%x) lie outside its new copy %08x+%x\n",
                                         static_cast<u32>(base + parts[i].dstOffset), static_cast<u32>(parts[i].size), b, old.size, base, size);
                            return false;
                        }
                    if (count) vkCmdCopyBuffer(cb, old.bytes.handle, m.bytes.handle, count, parts);
                }
                m.serial = std::max(m.serial, old.serial);
                m.kept |= old.kept;
                made.buffers.push_back(old.bytes);
            }
        }
        m.writer = submissions + 1; // the batch being recorded
        memories[base] = m;
        lay_taken(c, m, base, size);
        note_copy(c.serial, m, joined, base, size, dest, need);
        const u32 info = c.reg(CTX::RB_COPY_DEST_INFO);
        resolve_push push = conversion_of(c, r.float32, depth);
        push.memory_bytes = need;
        push.dest_offset = dest - base;
        push.picture_at = picture_out ? picture_out_at : direct ? direct->picture_at : 0;
        if (direct && direct->decoded) push.kind = direct->decoded_kind, push.flags = direct->decoded_flags, push.scale = direct->decoded_scale;
        // XBOX360_DECODE_DUMP's address: a depth resolve into it, its read-out depth (as floats or words) dumped too
        // (numbered from 901000000), with the destination copy's bytes there before the encode (902000000+).
        if (static const char *dd = test_env("XBOX360_DECODE_DUMP"); dd && depth && std::strtoul(dd, nullptr, 16) == dest) {
            static u32 depth_dumps = 0;
            const std::string trigger = [&] {
                const std::string a(dd);
                const size_t one = a.find(','), two = one == std::string::npos ? one : a.find(',', one + 1);
                return one == std::string::npos ? std::string() : a.substr(one + 1, two == std::string::npos ? std::string::npos : two - one - 1);
            }();
            bool armed = trigger.empty();
            if (!armed) if (FILE *t = std::fopen(trigger.c_str(), "rb")) std::fclose(t), armed = true;
            if (armed && depth_dumps < 6 && r.readback.handle && r.readback.size >= VkDeviceSize{4} * c.rect_w * c.rect_h) {
                in_flight::target_dump t;
                t.draw = 901000000 + depth_dumps;
                if (make_buffer(VkDeviceSize{4} * c.rect_w * c.rect_h, VK_BUFFER_USAGE_TRANSFER_DST_BIT, t.colour)) {
                    t.colour_width = c.rect_w, t.colour_height = c.rect_h, t.colour_f32 = false;
                    memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                    const VkBufferCopy all{0, 0, VkDeviceSize{4} * c.rect_w * c.rect_h};
                    vkCmdCopyBuffer(cb, r.readback.handle, t.colour.handle, 1, &all);
                    std::fprintf(stderr, "[xenos renderer] depth resolve dump %u: into %08x, rect %u,%u %ux%u, host float %d, batch %llu, command serial %llu\n",
                                 t.draw, dest, c.rect_x, c.rect_y, c.rect_w, c.rect_h, int(depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT),
                                 static_cast<unsigned long long>(batch_number), static_cast<unsigned long long>(c.serial));
                    slot.dumps.push_back(std::move(t));
                    ++depth_dumps;
                }
            }
        }
        gpu_memory &mem = memories[base];
        // A put-off encode all of whose bytes this resolve writes is dropped: one into the same destination with the same
        // pitch and texel size (the same texels at the same bytes, whatever the formats), its rectangle within this one's
        // (of a 3D texture, the same slice too: the four slices of a group share the destination's address, the slice
        // in RB_COPY_DEST_INFO bits 4-6);
        // or one wholly within the 32x32 tiles this resolve fills (a tiled surface's tiles run row by row from its
        // start: `full` bytes where the rectangle is the surface's whole width from its origin). Tiles of 16-bit texels
        // lie two to a 4 KB block, each in alternate KBs of it, and of 8-bit texels four to a block: whole blocks only.
        const u32 own_log2 = X::texel_bytes_log2((info >> 7) & 0x3f);
        const u64 own_tiles = u64{c.rect_h / 32} * (push.pitch / 32);
        const u64 full = !(info & 8) && !c.rect_x && !c.rect_y && !(push.pitch & 31) && c.rect_w == push.pitch && !(own_tiles & ((4u >> std::min(own_log2, 2u)) - 1))
                             ? (own_tiles * 1024) << own_log2
                             : 0;
        std::erase_if(mem.pending, [&](deferred_encode &e) {
            const bool covered = (e.dest == dest && e.pitch == push.pitch && !((e.info ^ info) & 0x78) && X::texel_bytes_log2((e.info >> 7) & 0x3f) == own_log2 &&
                                  e.rect_x >= c.rect_x && e.rect_y >= c.rect_y && e.rect_x + e.rect_w <= c.rect_x + c.rect_w && e.rect_y + e.rect_h <= c.rect_y + c.rect_h) ||
                                 (full && e.extent && e.dest >= dest && u64{e.dest} + e.extent <= u64{dest} + full);
            if (covered) {
                if (e.pixels.handle) made.buffers.push_back(e.pixels);
                if (e.stencil.handle) made.buffers.push_back(e.stencil);
                ++encodes_dropped;
            }
            return covered;
        });
        // Of those it writes over in part the tiles it writes whole are dropped (drop_pages). A 2D surface of 32-bit texels or wider
        // from a page's start: each tile is whole pages of its own.
        const bool paged = own_log2 >= 2 && !(info & 8) && !(dest & 0xfff) && c.rect_w && c.rect_h;
        page_ranges written_whole, written;
        if (paged) {
            const u64 across = (push.pitch + 31) / 32, each = u64{1} << (own_log2 - 2);
            const u32 x0 = c.rect_x / 32, x1 = (c.rect_x + c.rect_w + 31) / 32, f0 = (c.rect_x + 31) / 32, f1 = std::max(f0, (c.rect_x + c.rect_w) / 32);
            const auto add = [](page_ranges &to, u64 first, u64 last) {
                if (first >= last) return;
                if (!to.empty() && to.back().second == first) to.back().second = last;
                else to.emplace_back(first, last);
            };
            for (u32 y = c.rect_y / 32; y * 32 < c.rect_y + c.rect_h; ++y) {
                const u64 row = (dest >> 12) + y * across * each;
                add(written, row + x0 * each, row + x1 * each);
                if (y * 32 >= c.rect_y && y * 32 + 32 <= c.rect_y + c.rect_h) add(written_whole, row + f0 * each, row + f1 * each);
            }
        } else if (full && !(dest & 0xfff)) written_whole.emplace_back(dest >> 12, (u64{dest} + full) >> 12);
        drop_pages(mem, written_whole);
        if (direct && direct->dead) {
            ++resolves_dead;
            return true;
        }
        if ((!direct || direct->put_off) && !picture_out && lazy_encodes && c.keep && !c.encode_now && !c.traced && !verify_encode) {
            // Kept: put off until something reads the copy. Past 8 on one copy that hold pixels of their own meanwhile (a
            // buffer, or a picture since remade) they run; one that reads its destination's picture as it is holds nothing.
            // One left that reads this destination's picture runs before this resolve's pixels go into the picture (the
            // callers copy them there after this).
            // (The same layout: none. What it reads of this resolve's pixels it writes where this resolve's own encode
            // writes them after it. Another slice of a 3D texture is another layout: the picture is the group's.)
            const VkImageView own_picture = direct ? direct->view : VK_NULL_HANDLE;
            const bool reads_picture = own_picture && std::ranges::any_of(mem.pending, [&](const deferred_encode &e) {
                return e.picture == own_picture && (e.pitch != push.pitch || X::texel_bytes_log2((e.info >> 7) & 0x3f) != own_log2 || ((e.info ^ info) & 0x78));
            });
            if (reads_picture && !flush_encodes(cb, slot.pool, made, mem, false, dest, u64{dest} + need)) return false;
            // XBOX360_ENCODES_HELD=n (a test's): past n of any kind.
            static const size_t most = test_env("XBOX360_ENCODES_HELD") ? std::strtoul(test_env("XBOX360_ENCODES_HELD"), nullptr, 0) : 0;
            // (The parts of one count once.)
            const auto holds = [&](const deferred_encode &e) {
                if (&e != mem.pending.data() && e.picture && (&e - 1)->picture == e.picture) return false;
                return e.pixels.handle || std::ranges::any_of(parked_pictures, [&](const picture &p) { return p.img.view == e.picture; });
            };
            const size_t holding = most ? mem.pending.size() : static_cast<size_t>(std::ranges::count_if(mem.pending, holds));
            if ((holding >= (most ? most : 8) || mem.pending.size() >= 128) && !flush_encodes(cb, slot.pool, made, mem, false)) return false;
            deferred_encode e;
            e.general = push.kind == 15;
            e.pixels = r.readback;
            e.stencil = r.stencil;
            r.readback = {};
            r.stencil = {};
            if (direct) e.picture = direct->view, e.words = direct->words, push.source = direct->source, ++encodes_pictured;
            e.as_is = e.picture && !e.words && !push.kind && !push.source && !(push.flags & ~1u), e.swapped = push.flags & 1u;
            std::memcpy(e.push.data(), &push, sizeof push);
            e.groups_x = (c.rect_w + 7) / 8;
            e.groups_y = (c.rect_h + 7) / 8;
            e.dest = dest;
            e.extent = need;
            e.pitch = push.pitch;
            e.info = info;
            e.rect_x = c.rect_x, e.rect_y = c.rect_y, e.rect_w = c.rect_w, e.rect_h = c.rect_h;
            e.picture_x = push.picture_at & 0xffff, e.picture_y = push.picture_at >> 16;
            mem.pending.push_back(std::move(e));
            ++encodes_deferred;
            // Its pages' bytes are not there until it runs (after any flush above, which readies the pages before it).
            const std::lock_guard held(kept_lock);
            if (const auto k = kept_copies.find(base); k != kept_copies.end())
                mark_put_off(mem, k->second, base, dest >> 12, ((u64{dest} + std::max(need, 1u) - 1) >> 12) + 1);
            return true;
        }
        // Encoded now: after the copy's put-off ones that write its pages (whole pages: theirs are marked as there with
        // this batch).
        // (Where its tiles are pages: those it writes alone. What it writes whole has been dropped, but for what cannot be cut. The
        // others in its extent stay put off, and marked so.)
        if (!paged) written.emplace_back(dest >> 12, (u64{dest} + need + 0xfff) >> 12);
        for (const auto &[first, last] : written)
            if (!flush_encodes(cb, slot.pool, made, mem, false, first << 12, last << 12)) return false;
        if (paged && !mem.pending.empty()) {
            const std::lock_guard held(kept_lock);
            if (const auto k = kept_copies.find(base); k != kept_copies.end())
                mark_put_off(mem, k->second, base, dest >> 12, ((u64{dest} + std::max(need, 1u) - 1) >> 12) + 1);
        }
        VkDescriptorSet set = VK_NULL_HANDLE;
        const VkDescriptorImageInfo picture_image{VK_NULL_HANDLE, picture_out, VK_IMAGE_LAYOUT_GENERAL};
        if (direct) {
            set = direct_set(picture_out ? resolve_picture_set_layout : resolve_direct_set_layout, {});
            if (!set) return false;
            const VkDescriptorImageInfo images[2] = {{vk->sampler_nearest, direct->view, direct->layout},
                                                     {vk->sampler_nearest, direct->stencil ? direct->stencil : direct->view, direct->layout}};
            const VkDescriptorBufferInfo bytes{memories[base].bytes.handle, 0, VK_WHOLE_SIZE};
            const VkWriteDescriptorSet writes[4] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &images[0], nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &images[1], nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bytes, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &picture_image, nullptr, nullptr}};
            vkUpdateDescriptorSets(device, picture_out ? 4 : 3, writes, 0, nullptr);
            push.source = direct->source;
        } else if (picture_out) {
            set = direct_set(resolve_buffers_picture_set_layout, {});
            if (!set) return false;
            const VkDescriptorBufferInfo buffers[3] = {{r.readback.handle, 0, VK_WHOLE_SIZE},
                                                       {r.stencil.handle ? r.stencil.handle : dummy_vertices.handle, 0, VK_WHOLE_SIZE},
                                                       {memories[base].bytes.handle, 0, VK_WHOLE_SIZE}};
            const VkWriteDescriptorSet writes[4] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffers[0], nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffers[1], nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffers[2], nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &picture_image, nullptr, nullptr}};
            vkUpdateDescriptorSets(device, 4, writes, 0, nullptr);
        } else {
            set = compute_set(resolve_set_layout, {r.readback.handle, r.stencil.handle ? r.stencil.handle : dummy_vertices.handle, memories[base].bytes.handle});
            if (!set) return false;
        }
        memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        // (A picture's: a depth resolve's, `direct->pipeline` 2 or 3.)
        const VkPipelineLayout own_layout = picture_out ? (direct ? resolve_picture_layout : resolve_buffers_picture_layout)
                                                        : direct ? resolve_direct_layout : resolve_layout;
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE,
                          picture_out ? (direct ? resolve_picture_pipelines[direct->pipeline & 1] : resolve_buffers_picture_pipeline)
                                      : direct ? resolve_direct_pipelines[direct->pipeline] : push.kind == 15 ? general_resolves() : resolve_pipeline);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, own_layout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cb, own_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
        vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
        ++recording_makeup[6];
        if (picture_out) ++depth_pictures_written;
        if (encode_census) {
            ++census_encodes;
            if (c.keep) {
                ++census_kept;
                const encode_mark mark{dest + need, push.pitch, info, c.rect_x, c.rect_y, c.rect_w, c.rect_h, false};
                const auto old = encode_marks.find(dest);
                if (old != encode_marks.end() && !old->second.read && old->second.end == mark.end && old->second.pitch == mark.pitch &&
                    old->second.info == mark.info && old->second.rx == mark.rx && old->second.ry == mark.ry && old->second.rw == mark.rw &&
                    old->second.rh == mark.rh)
                    ++census_dead;
                encode_marks[dest] = mark;
            } else {
                encode_marks.erase(dest);
            }
        }
        // The bytes of the macro tiles the rectangle reaches (each 32x32 texels, contiguous, in
        // row-major order: xenos_tiling.h), read back for retire, which then converts nothing (a
        // traced resolve's pictures come from its pixels: the CPU's path).
        if (!c.traced && encoded_readback && !c.keep) {
            // The destination format's texel, as store_encoded writes them (two bytes the 16-bit
            // formats, one the 8-bit, eight 16:16:16:16 and 32:32). It had been taken from the
            // encoding's kind (eight for kinds 1-3, else four), which is not the destination's for
            // 16:16 and 16 float (kind 3), the packed 16-bit formats (12), 8 (13), 32:32 (14) or
            // 16:16 (1, 2): the range read back missed macro tiles of the rectangle, which kept
            // their old bytes in RAM (Deus Ex's full-screen colour flashes, 2026-12-12).
            const u32 log2b = X::texel_bytes_log2((info >> 7) & 0x3f), tile = 1024u << log2b;
            const u32 per_row = ((push.pitch + 31) & ~31u) >> 5;
            // Of texels under 32 bits a tile's rows 16-31 lie 2 KB on, among its neighbours' (tiled_bytes_2d): all from its band's start to
            // the surface's end, read as its tiles alone those rows kept old bytes in RAM. And the whole group of four that a 3D texture's
            // slice lies in (info bit 3): a slice's texels are all over its 16 KB.
            const bool spread = log2b < 2 || (info & 8);
            const u32 lo = info & 8 ? 0 : spread ? ((c.rect_y >> 5) * per_row * tile) & ~0xfffu : ((c.rect_x >> 5) + (c.rect_y >> 5) * per_row) * tile;
            const u32 hi = spread ? need : std::min(need, (((c.rect_x + c.rect_w - 1) >> 5) + ((c.rect_y + c.rect_h - 1) >> 5) * per_row + 1) * tile);
            if (c.rect_w && c.rect_h && hi > lo && make_buffer(hi - lo, VK_BUFFER_USAGE_TRANSFER_DST_BIT, r.encoded)) {
                const VkBufferCopy region{dest - base + lo, 0, hi - lo};
                if (verify_encode) {
                    // Compared with the CPU's conversion of this resolve's own pixels: read now.
                    memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                    vkCmdCopyBuffer(cb, memories[base].bytes.handle, r.encoded.handle, 1, &region);
                } else {
                    readback_copies.push_back({memories[base].bytes.handle, r.encoded.handle, region});
                }
                r.encoded_from = lo;
            }
        }
        return true;
    };
    // XBOX360_DECODED_RESOLVES=2 (decoded_check): a texture a resolve has just written, its bytes made from the target beside it.
    const auto check_texture = [&](const X::render_command &c, const pending_decode &d, const direct_source *back) -> bool {
        const bool exact = back != nullptr;
        const auto home = memories.find(d.base);
        if (home == memories.end()) return true;
        const gpu_memory &m = home->second;
        const u32 need = c.dest_extent;
        const VkDeviceSize texels = VkDeviceSize{c.rect_w} * c.rect_h * host_bytes(d.img.format);
        struct {
            buffer bytes, back, texture, decoded;
        } b;
        image again;
        constexpr VkBufferUsageFlags COPIED = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (!make_buffer(need, COPIED, b.bytes) || !make_buffer(need, COPIED | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, b.back) || !make_buffer(texels, COPIED, b.texture) ||
            !make_buffer(texels, COPIED, b.decoded) ||
            !make_image(d.push.width, d.rows, d.img.format, VK_SAMPLE_COUNT_1_BIT,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, again))
            return false;
        made.images.push_back(again);
        constexpr VkPipelineStageFlags COMPUTE = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, TRANSFER = VK_PIPELINE_STAGE_TRANSFER_BIT;
        memory_barrier(COMPUTE, VK_ACCESS_SHADER_WRITE_BIT, COMPUTE | TRANSFER, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
        const VkBufferCopy all{c.memory[0].address - d.base, 0, need};
        const u32 x = d.at_x + c.rect_x, y = d.at_y + c.rect_y; // the rectangle's place in the texture
        vkCmdCopyBuffer(cb, m.bytes.handle, b.bytes.handle, 1, &all);
        vkCmdCopyBuffer(cb, m.bytes.handle, b.back.handle, 1, &all);
        memory_barrier(TRANSFER, VK_ACCESS_TRANSFER_WRITE_BIT, COMPUTE, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        if (exact) {
            // As the encode put off would (flush_encodes), over a copy of the same bytes.
            resolve_push push = conversion_of(c, false, false);
            push.memory_bytes = need, push.source = back->source, push.picture_at = d.at_x | d.at_y << 16;
            push.kind = back->decoded_kind, push.flags = back->decoded_flags, push.scale = back->decoded_scale;
            const VkDescriptorSet set = direct_set(resolve_direct_set_layout, {});
            if (!set) return false;
            const VkDescriptorImageInfo from{vk->sampler_nearest, d.words ? d.words : d.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            const VkDescriptorBufferInfo to{b.back.handle, 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet writes[3]{};
            for (u32 i = 0; i < 3; ++i)
                writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                             i < 2 ? &from : nullptr, i < 2 ? nullptr : &to, nullptr};
            vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, d.words ? words_pipeline : resolve_direct_pipelines[0]);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, resolve_direct_layout, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(cb, resolve_direct_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
            vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
        }
        {
            // As a decode of the bytes would (decode_textures).
            untile_push push = d.push;
            push.memory_bytes = m.size, push.origin_x = x, push.origin_y = y;
            const VkDescriptorSet set = direct_set(untile_direct_set_layout, {});
            if (!set) return false;
            const VkDescriptorBufferInfo from{m.bytes.handle, 0, VK_WHOLE_SIZE};
            const VkDescriptorImageInfo to{VK_NULL_HANDLE, again.view, VK_IMAGE_LAYOUT_GENERAL};
            const VkWriteDescriptorSet writes[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &from, nullptr},
                                                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &to, nullptr, nullptr}};
            vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
            image_barrier(cb, again.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, COMPUTE);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, untile_direct_pipeline);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, untile_direct_layout, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(cb, untile_direct_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
            vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
            image_barrier(cb, again.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, COMPUTE, TRANSFER);
        }
        image_barrier(cb, d.img.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                      SAMPLING_STAGES, TRANSFER);
        const VkBufferImageCopy rect{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {static_cast<i32>(x), static_cast<i32>(y), 0}, {c.rect_w, c.rect_h, 1}};
        vkCmdCopyImageToBuffer(cb, d.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.texture.handle, 1, &rect);
        vkCmdCopyImageToBuffer(cb, again.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.decoded.handle, 1, &rect);
        image_barrier(cb, d.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, TRANSFER,
                      SAMPLING_STAGES);
        memory_barrier(COMPUTE | TRANSFER, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
        slot.on_retire.push_back([this, b, need, texels, exact, dest = c.memory[0].address, info = c.reg(CTX::RB_COPY_DEST_INFO), kind = d.push.kind, step = host_bytes(d.img.format)]() mutable {
            size_t first = 0; // where the last comparison's first difference lies
            const auto differ = [&](const buffer &x, const buffer &y, size_t bytes, size_t unit) {
                vmaInvalidateAllocation(vk->allocator, x.allocation, 0, VK_WHOLE_SIZE);
                vmaInvalidateAllocation(vk->allocator, y.allocation, 0, VK_WHOLE_SIZE);
                const u8 *p = static_cast<const u8 *>(x.mapped), *q = static_cast<const u8 *>(y.mapped);
                u64 n = 0;
                for (size_t i = 0; i + unit <= bytes; i += unit)
                    if (std::memcmp(p + i, q + i, unit) && !n++) first = i;
                return n;
            };
            const u64 words = exact ? differ(b.bytes, b.back, need, 4) : 0, wrong = differ(b.texture, b.decoded, static_cast<size_t>(texels), step);
            if (exact) checked_words += need / 4, checked_words_wrong += words;
            checked_texels += texels / step, checked_texels_wrong += wrong;
            if (static u32 said = 0; (words || wrong) && said++ < 20) {
                u32 own[4]{}, usual[4]{};
                if (wrong) std::memcpy(own, static_cast<const u8 *>(b.texture.mapped) + first, std::min<size_t>(step, 16)), std::memcpy(usual, static_cast<const u8 *>(b.decoded.mapped) + first, std::min<size_t>(step, 16));
                std::fprintf(stderr, "[xenos renderer] a texture written by a resolve into %08x (info %08x, decode %u): %llu words of its bytes and %llu texels differ from the usual ones; "
                                     "the first texel %08x %08x %08x %08x, usually %08x %08x %08x %08x\n",
                             dest, info, kind, static_cast<unsigned long long>(words), static_cast<unsigned long long>(wrong), own[0], own[1], own[2], own[3], usual[0], usual[1], usual[2], usual[3]);
            }
            for (buffer *f : {&b.bytes, &b.back, &b.texture, &b.decoded}) free_buffer(*f);
        });
        return true;
    };
    // A draw's pending textures decoded from their GPU copies into their images (outside a pass).
    const auto decode_textures = [&](std::vector<pending_decode> &list) -> bool {
        std::erase_if(list, [&](const pending_decode &d) {
            textures_by_resolve_left += d.by_resolve && !d.done;
            return d.done;
        });
        // Linked textures cut from their pictures: copied (no decode).
        bool any_decode = false;
        for (auto &d : list) {
            if (!d.crop_from) {
                any_decode = true;
                continue;
            }
            image_barrier(cb, d.crop_from, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_TRANSFER_READ_BIT, SAMPLING_STAGES | VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT);
            image_barrier(cb, d.img.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkImageCopy region{};
            region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.extent = {d.crop_w, d.crop_h, 1};
            vkCmdCopyImage(cb, d.crop_from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            image_barrier(cb, d.crop_from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                          VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, SAMPLING_STAGES);
            image_barrier(cb, d.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, SAMPLING_STAGES);
        }
        if (!any_decode) return true;
        // The copies read: their put-off encodes first.
        for (auto &d : list) {
            if (d.crop_from) continue;
            if (const auto m = memories.find(d.base); m != memories.end()) {
                // (What the decode reads of the copy: its surfaces' whole tiles, each face a stride on. All of it for one
                // read another way: a volume's, or from a seed.)
                const bool all = d.seed.handle || d.push.tiled == 2;
                const u64 from = u64{d.base} + d.push.offset;
                const u64 bytes = u64{std::max(d.push.faces, 1u) - 1} * d.push.stride + ((u64{(d.push.pitch + 31) & ~31u} * ((d.rows + 31) & ~31u)) << d.push.texel_log2);
                // (One brought up to date in part: the tiles of its parts alone, row by row.)
                if (!all && d.again && d.push.faces <= 1 && d.push.texel_log2 >= 2 && !d.parts.empty()) {
                    const u64 tile = u64{1024} << d.push.texel_log2, across = (d.push.pitch + 31) / 32;
                    for (const VkRect2D &p : d.parts) {
                        const u64 x = static_cast<u32>(p.offset.x) / 32, wide = (static_cast<u32>(p.offset.x) + p.extent.width + 31) / 32 - x;
                        const u64 y0 = static_cast<u32>(p.offset.y) / 32, y1 = (static_cast<u32>(p.offset.y) + p.extent.height + 31) / 32, step = wide >= across ? y1 - y0 : 1;
                        for (u64 y = y0; y < y1; y += step)
                            if (const u64 at = from + (y * across + x) * tile; !flush_encodes(cb, slot.pool, made, m->second, true, at, at + (step > 1 ? step * across : wide) * tile)) return false;
                    }
                } else if (!flush_encodes(cb, slot.pool, made, m->second, true, all ? 0 : from, all ? ~0ull : from + bytes)) return false;
            }
            for (const auto &l : d.lays)
                if (const auto m = memories.find(l.base); m != memories.end() && !flush_encodes(cb, slot.pool, made, m->second, true)) return false;
        }
        memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
        // The copies' bytes over the captured ones first, where a texture runs past them or over
        // several (one after another where they may overlap: the newest last).
        bool laid = false;
        for (auto &d : list) {
            if (d.crop_from || !d.seed.handle) continue;
            for (size_t k = 0; k < d.lays.size(); ++k) {
                const auto &l = d.lays[k];
                const auto m = memories.find(l.base);
                if (m == memories.end() || l.from >= m->second.size) {
                    report_unmodelled("xenos renderer", "a pending texture's GPU copy gone before its decode: RAM's bytes there", l.base);
                    continue;
                }
                const VkBufferCopy region{l.from, l.to, std::min(l.bytes, m->second.size - l.from)};
                if (!region.size) continue;
                if (laid && k) memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                vkCmdCopyBuffer(cb, m->second.bytes.handle, d.seed.handle, 1, &region);
                laid = true;
            }
        }
        if (laid) memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        VkPipeline bound_untile = VK_NULL_HANDLE;
        bool any_staged = false;
        for (auto &d : list) {
            if (d.crop_from) continue;
            if (const VkPipeline own = d.direct ? untile_direct_pipeline : untile_pipeline; own != bound_untile)
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, bound_untile = own);
            any_staged |= !d.direct;
            const auto m = memories.find(d.base);
            if (m == memories.end() || m->second.written != d.written) {
                report_unmodelled("xenos renderer", "a pending texture's GPU copy changed from the one its decode was planned for (decoded from it as it is)", d.base);
                if (m == memories.end()) return false;
            }
            if (encode_census) {
                if (d.seed.handle) {
                    for (const auto &l : d.lays) census_read(l.base + l.from, l.base + l.from + l.bytes, census_reads_decode);
                } else {
                    const u64 bytes = (u64{(d.push.pitch + 31) & ~31u} * ((d.rows + 31) & ~31u) * std::max(d.push.faces, 1u)) << d.push.texel_log2;
                    census_read(d.base + d.push.offset, static_cast<u32>(std::min<u64>(u64{d.base} + d.push.offset + bytes, 0xffffffffu)), census_reads_decode);
                }
            }
            const VkBuffer from = d.seed.handle ? d.seed.handle : m->second.bytes.handle;
            VkDescriptorSet set = VK_NULL_HANDLE;
            if (d.direct) {
                set = direct_set(untile_direct_set_layout, {});
                if (!set) return false;
                const VkDescriptorBufferInfo bytes{from, 0, VK_WHOLE_SIZE};
                const VkDescriptorImageInfo image{VK_NULL_HANDLE, d.img.view, VK_IMAGE_LAYOUT_GENERAL};
                const VkWriteDescriptorSet writes[2] = {
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bytes, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &image, nullptr, nullptr}};
                vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
                image_barrier(cb, d.img.handle, d.again ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                              d.again ? VK_ACCESS_SHADER_READ_BIT : 0, VK_ACCESS_SHADER_WRITE_BIT, d.again ? SAMPLING_STAGES : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            } else {
                set = compute_set(untile_set_layout, {from, d.texels.handle});
                if (!set) return false;
            }
            d.push.memory_bytes = d.seed.handle ? static_cast<u32>(d.seed.size) : m->second.size;
            const VkPipelineLayout own_layout = d.direct ? untile_direct_layout : untile_layout;
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, own_layout, 0, 1, &set, 0, nullptr);
            for (const VkRect2D &part : d.parts) {
                d.push.origin_x = static_cast<u32>(part.offset.x), d.push.origin_y = static_cast<u32>(part.offset.y);
                vkCmdPushConstants(cb, own_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof d.push, &d.push);
                vkCmdDispatch(cb, (part.extent.width + 7) / 8, (part.extent.height + 7) / 8, 1);
            }
            if (!d.again) {
                vkCmdPushConstants(cb, own_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof d.push, &d.push);
                vkCmdDispatch(cb, (d.push.width + 7) / 8, (d.push.height + 7) / 8, d.push.faces);
            }
            ++recording_makeup[5];
        }
        for (auto &d : list)
            if (!d.crop_from && d.direct)
                image_barrier(cb, d.img.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, SAMPLING_STAGES);
        if (any_staged) memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        // XBOX360_DECODE_DUMP=address,trigger,count (a debugging aid): once the trigger file appears, the next `count`
        // decodes from a GPU copy of the texture at that address (4-byte texels) written as the target dumps' colour
        // files (XBOX360_TARGET_DUMP's folder), numbered from 900000000, each logged with its batch.
        static struct decode_dump_config {
            u32 address{}, count{};
            std::string trigger;
            bool armed{};
        } decode_dump = [] {
            decode_dump_config c;
            if (const char *v = test_env("XBOX360_DECODE_DUMP")) {
                const std::string a(v);
                const size_t one = a.find(','), two = one == std::string::npos ? one : a.find(',', one + 1);
                c.address = static_cast<u32>(std::strtoul(a.c_str(), nullptr, 16));
                if (one != std::string::npos) c.trigger = a.substr(one + 1, two == std::string::npos ? std::string::npos : two - one - 1);
                c.count = two == std::string::npos ? 20 : static_cast<u32>(std::strtoul(a.c_str() + two + 1, nullptr, 10));
            }
            return c;
        }();
        static u32 decode_dumps_made = 0;
        if (decode_dump.address && decode_dumps_made < decode_dump.count) {
            if (!decode_dump.armed && !decode_dump.trigger.empty())
                if (FILE *t = std::fopen(decode_dump.trigger.c_str(), "rb")) std::fclose(t), decode_dump.armed = true;
            for (auto &d : list) {
                if (d.crop_from || !decode_dump.armed || decode_dumps_made >= decode_dump.count) continue;
                if ((decode_dump.address != 1 && d.base + d.push.offset != decode_dump.address) || d.texels.size < VkDeviceSize{4} * d.push.width * d.rows)
                    continue; // (address 1: every texture's)
                in_flight::target_dump t;
                t.draw = 900000000 + decode_dumps_made;
                if (!make_buffer(VkDeviceSize{4} * d.push.width * d.rows, VK_BUFFER_USAGE_TRANSFER_DST_BIT, t.colour)) continue;
                t.colour_width = d.push.width, t.colour_height = d.rows;
                const VkBufferCopy region{0, 0, VkDeviceSize{4} * d.push.width * d.rows};
                vkCmdCopyBuffer(cb, d.texels.handle, t.colour.handle, 1, &region);
                std::fprintf(stderr, "[xenos renderer] decode dump %u: %08x %ux%u kind %u endian %u from the copy at %08x+%x (written %llu), batch %llu\n",
                             t.draw, d.base + d.push.offset, d.push.width, d.rows, d.push.kind, d.push.endian, d.base, d.push.memory_bytes,
                             static_cast<unsigned long long>(d.written), static_cast<unsigned long long>(batch_number));
                ++decode_dumps_made;
                slot.dumps.push_back(std::move(t));
                // And the copy's raw bytes it decoded from (as the dump numbered +500000: 4 bytes a "pixel", as many rows).
                if (const auto mem = memories.find(d.base); mem != memories.end() && !d.seed.handle) {
                    in_flight::target_dump raw;
                    raw.draw = 900500000 + decode_dumps_made - 1;
                    const VkDeviceSize take = std::min<VkDeviceSize>(VkDeviceSize{4} * d.push.width * d.rows, mem->second.size - d.push.offset);
                    if (take >= 4 * VkDeviceSize{d.push.width} && make_buffer(take, VK_BUFFER_USAGE_TRANSFER_DST_BIT, raw.colour)) {
                        raw.colour_width = d.push.width, raw.colour_height = static_cast<u32>(take / (4 * VkDeviceSize{d.push.width}));
                        const VkBufferCopy from_copy{d.push.offset, 0, VkDeviceSize{4} * raw.colour_width * raw.colour_height};
                        vkCmdCopyBuffer(cb, mem->second.bytes.handle, raw.colour.handle, 1, &from_copy);
                        slot.dumps.push_back(std::move(raw));
                    }
                }
            }
        }
        for (auto &d : list) {
            if (d.crop_from || d.direct) continue;
            image_barrier(cb, d.img.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {d.push.width, d.rows, 1};
            vkCmdCopyBufferToImage(cb, d.texels.handle, d.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            image_barrier(cb, d.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          SAMPLING_STAGES);
        }
        return true;
    };
    // A vertex shader's memory exports (kind::memory_export): its compute pipeline (the program in
    // xenos_export.comp), the vertex streams and constants as a draw has them, the vertices' indices,
    // and a copy of the destination from the captured bytes, put into RAM when the batch retires.
    std::string export_error;
    // What a stream (slot) or an export's destination (-1) holds of earlier exports still to land, laid over its bytes in `to`,
    // whose first word of slot s is at word placed_at(s). Outside any pass.
    const auto lay_exports = [&](const X::render_command &c, bool destination, VkBuffer to, const auto &placed_at) {
        bool any = false;
        for (const auto &r : c.rare().export_reads) {
            if ((r.slot < 0) != destination) continue;
            const auto o = std::find_if(export_outputs.begin(), export_outputs.end(), [&](const export_output &e) { return e.serial == r.serial; });
            if (o == export_outputs.end() || r.address < o->begin || u64{r.address} + r.bytes > u64{o->begin} + o->bytes) {
                ++export_copies_lacking;
                report_unmodelled("xenos renderer", "a memory export's result named by a later draw, which the renderer lacks: RAM's older bytes");
                continue;
            }
            if (!any)
                memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            any = true;
            ++export_copies;
            const VkBufferCopy region{r.address - o->begin, VkDeviceSize{4} * placed_at(r.slot) + r.to, r.bytes & ~3u};
            vkCmdCopyBuffer(cb, o->data.handle, to, 1, &region);
            // Two over one range: the later one's last.
            memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, SAMPLING_STAGES | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        }
    };
    // A memory export's destination that stays on the GPU (render_command::keep): in the copy it carries on, or one new over the
    // union of those it overlaps or touches, as encode_resolve places a resolve's; its old bytes there for what it does not write.
    const auto place_export = [&](const X::render_command &c, const std::vector<u8> &captured, buffer &dest, u32 &base) -> bool {
        const u32 begin = c.export_begin, bytes = c.export_bytes;
        std::vector<std::pair<u32, gpu_memory>> joined;
        const auto [lo, hi] = place_resolve(memories, begin, bytes, true, joined);
        base = static_cast<u32>(lo);
        const u32 size = static_cast<u32>(hi - lo);
        gpu_memory m{.size = size, .written = ++memory_writes, .serial = c.serial, .recorded = c.recorded_tick, .kept = true};
        for (const auto &[b, old] : joined) {
            m.serial = std::max(m.serial, old.serial);
            if (old.recorded && (!m.recorded || old.recorded < m.recorded)) m.recorded = old.recorded;
        }
        const auto put_back = [&] {
            for (auto &[b, old] : joined) memories[b] = std::move(old);
            return false;
        };
        if (joined.size() == 1 && joined[0].first == base && joined[0].second.size == size) {
            m.bytes = joined[0].second.bytes;
            m.pending = std::move(joined[0].second.pending);
            // Its put-off encodes that write there first (the rest stay put off).
            if (!flush_encodes(cb, slot.pool, made, m, false, begin, u64{begin} + bytes)) return false;
            memory_barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        } else {
            if (!make_buffer(std::max<VkDeviceSize>(size, 4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, m.bytes)) return put_back();
            if (captured.size() == bytes) std::memcpy(static_cast<u8 *>(m.bytes.mapped) + (begin - base), captured.data(), bytes);
            else if (memory && memory->ram && u64{begin} + bytes <= memory->ram_size) std::memcpy(static_cast<u8 *>(m.bytes.mapped) + (begin - base), memory->ram + begin, bytes);
            vmaFlushAllocation(vk->allocator, m.bytes.allocation, 0, VK_WHOLE_SIZE);
            for (auto &[b, old] : joined)
                if (!flush_encodes(cb, slot.pool, made, old, false)) return false;
            memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            for (size_t k = 0; k < joined.size(); ++k) {
                auto &[b, old] = joined[k];
                if (k) memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                const VkBufferCopy region{0, b - base, old.size};
                vkCmdCopyBuffer(cb, old.bytes.handle, m.bytes.handle, 1, &region);
                made.buffers.push_back(old.bytes);
            }
            memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        }
        m.writer = submissions + 1; // the batch being recorded
        lay_taken(c, m, base, size);
        note_copy(c.serial, m, joined, base, size, begin, bytes);
        dest = m.bytes;
        memories[base] = std::move(m);
        return true;
    };
    const auto run_export = [&](const X::render_command &c, const bound_textures &sampled) -> bool {
        const VkPipeline pipeline_of = export_pipeline(*c.vs, export_error);
        if (!pipeline_of || c.export_memory < 0 || c.rare().export_indices.empty()) return false;
        std::array<u32, 96> vertex_base{};
        std::vector<i32> placed(c.memory.size(), -1);
        u32 words = 0;
        for (u32 slot_index = 0; slot_index < 96; ++slot_index) {
            const i32 m = c.vertices[slot_index];
            if (m < 0) continue;
            if (placed[static_cast<size_t>(m)] < 0) {
                placed[static_cast<size_t>(m)] = static_cast<i32>(words);
                words += static_cast<u32>(c.memory[static_cast<size_t>(m)].bytes.size() / 4);
            }
            vertex_base[slot_index] = static_cast<u32>(placed[static_cast<size_t>(m)]) - c.vertex_skip[slot_index];
        }
        buffer vertices = dummy_vertices, constants, indices, dest;
        // Streams the GPU holds the newest of (export_streams): from the copies of kept resolves that hold them, their
        // put-off encodes first. One copy holding every stream: bound as it is; else each copied beside the rest.
        struct held_stream {
            u32 slot_index, offset, bytes, placed;
            VkBuffer from;
        };
        std::vector<held_stream> held;
        for (const auto &[slot_index, address] : c.rare().export_streams) {
            const u32 bytes = c.vertex_bytes[slot_index];
            gpu_memory *home = nullptr;
            u32 base = 0;
            for (auto &[b, m] : memories)
                if (b <= address && u64{address} + bytes <= u64{b} + m.size && (!home || m.written > home->written)) home = &m, base = b;
            if (!home) {
                export_error = "xenos renderer: a memory export's stream in a copy of kept resolves the renderer does not hold";
                return false;
            }
            if (!flush_encodes(cb, slot.pool, made, *home, true)) return false;
            held.push_back({slot_index, address - base, bytes, words, home->bytes.handle});
            words += bytes / 4;
        }
        const bool bound_whole = !held.empty() && held[0].placed == 0 && std::all_of(held.begin(), held.end(), [&](const held_stream &h) { return h.from == held[0].from; });
        for (const auto &h : held) vertex_base[h.slot_index] = (bound_whole ? h.offset / 4 : h.placed) - c.vertex_skip[h.slot_index];
        if (!held.empty())
            memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
        if (bound_whole) vertices.handle = held[0].from;
        else if (words) {
            if (!make_buffer(VkDeviceSize{words} * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, vertices)) return false;
            made.buffers.push_back(vertices);
            for (const auto &h : held) {
                const VkBufferCopy region{h.offset, VkDeviceSize{4} * h.placed, h.bytes};
                vkCmdCopyBuffer(cb, h.from, vertices.handle, 1, &region);
            }
            if (!held.empty())
                memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
            for (size_t m = 0; m < placed.size(); ++m)
                if (placed[m] >= 0)
                    std::memcpy(static_cast<u8 *>(vertices.mapped) + 4 * static_cast<size_t>(placed[m]), c.memory[m].bytes.data(),
                                c.memory[m].bytes.size() & ~size_t{3});
            vmaFlushAllocation(vk->allocator, vertices.allocation, 0, VK_WHOLE_SIZE);
            lay_exports(c, false, vertices.handle, [&](i32 s) { return static_cast<u32>(placed[static_cast<size_t>(c.vertices[static_cast<size_t>(s)])]); });
        }
        if (!make_buffer(CONSTANT_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, constants)) return false;
        made.buffers.push_back(constants);
        auto *k = static_cast<u8 *>(constants.mapped);
        std::memset(k, 0, CONSTANT_BYTES);
        c.put_constants(k);
        std::memcpy(k + FETCH_AT, c.fetch.data(), 192 * 4);
        fetch_fast_of(c.fetch.data(), k + FETCH_FAST_AT, (c.vs ? c.vs->fetch_slots : 0) | (c.ps ? c.ps->fetch_slots : 0), ~0u); // (its skeleton moves them on every GPU)
        std::memcpy(k + VERTEX_BASE_AT, vertex_base.data(), 96 * 4);
        std::memcpy(k + TEXTURE_BINDING_AT, sampled.binding.data(), 32 * 4);
        const u32 met[2] = {static_cast<u32>(c.vs_met), 0}, met_hi[2] = {static_cast<u32>(c.vs_met >> 32), 0};
        std::memcpy(k + GUARDS_AT, met, sizeof met);
        std::memcpy(k + GUARDS_HI_AT, met_hi, sizeof met_hi);
        std::memcpy(k + LOOPS_AT, c.loops.data(), sizeof c.loops);
        vmaFlushAllocation(vk->allocator, constants.allocation, 0, VK_WHOLE_SIZE);
        if (!make_buffer(VkDeviceSize{c.rare().export_indices.size()} * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, indices)) return false;
        made.buffers.push_back(indices);
        std::memcpy(indices.mapped, c.rare().export_indices.data(), c.rare().export_indices.size() * 4);
        vmaFlushAllocation(vk->allocator, indices.allocation, 0, VK_WHOLE_SIZE);
        const auto &captured = c.memory[static_cast<size_t>(c.export_memory)].bytes;
        VkDeviceSize dest_at = 0;
        if (c.keep) {
            u32 base = 0;
            if (!place_export(c, captured, dest, base)) return false;
            dest_at = c.export_begin - base;
        }
        // The destination's copy: the readback's, freed when the batch retires.
        else if (!make_buffer((VkDeviceSize{c.export_bytes} + 3) & ~VkDeviceSize{3},
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, dest))
            return false;
        if (!c.keep) {
            std::memcpy(dest.mapped, captured.data(), std::min<size_t>(captured.size(), c.export_bytes));
            vmaFlushAllocation(vk->allocator, dest.allocation, 0, VK_WHOLE_SIZE);
            readback rb;
            rb.data = dest;
            rb.address = c.export_begin;
            rb.extent = c.export_bytes;
            rb.serial = c.serial;
            rb.exported = true;
            rb.export_verify = c.export_verify;
            if (c.export_verify) rb.export_expected = c.rare().export_expected;
            else rb.export_base.assign(captured.begin(), captured.begin() + std::min<size_t>(captured.size(), c.export_bytes));
            rb.export_vs = c.vs->hash;
            for (const auto &r : c.rare().export_reads)
                if (r.slot < 0)
                    for (const auto &o : export_outputs)
                        if (o.serial == r.serial && r.address >= o.begin) rb.export_starts.push_back({static_cast<const u8 *>(o.data.mapped) + (r.address - o.begin), r.to, r.bytes});
            slot.readbacks.push_back(std::move(rb));
        }
        // Kept resolves there let go by the command processor (export_over): their bytes from their copies over the captured
        // ones, and the copies with nothing outside the destination freed with this batch.
        if (!c.rare().export_over.empty()) {
            const u64 dest_end = u64{c.export_begin} + c.export_bytes;
            for (const auto &[lo, hi] : c.rare().export_over)
                for (auto &[b, m] : memories) {
                    const u64 from = std::max<u64>(lo, b), to = std::min<u64>(hi, u64{b} + m.size);
                    if (from >= to) continue;
                    // (Of one cut off, those that write what is taken over: the rest stay put off.)
                    if (export_cuts(c, b, m.size) ? !flush_encodes(cb, slot.pool, made, m, true, c.export_begin, dest_end) : !flush_encodes(cb, slot.pool, made, m, true)) return false;
                    memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
                    const VkBufferCopy region{from - b, from - c.export_begin, to - from};
                    vkCmdCopyBuffer(cb, m.bytes.handle, dest.handle, 1, &region);
                }
            memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
            const std::lock_guard held_lock(kept_lock);
            for (auto it = memories.begin(); it != memories.end();) {
                const bool within = it->second.kept && it->first >= c.export_begin && u64{it->first} + it->second.size <= dest_end &&
                                    std::none_of(held.begin(), held.end(), [&](const held_stream &h) { return h.from == it->second.bytes.handle; });
                if (!within) {
                    if (export_cuts(c, it->first, it->second.size)) {
                        it->second.size = c.export_begin - it->first;
                        if (const auto k = kept_copies.find(it->first); k != kept_copies.end())
                            k->second.size = it->second.size, k->second.pages.resize(((c.export_begin - 1) >> 12) - (it->first >> 12) + 1);
                    } else if (const auto k = kept_copies.find(it->first); k != kept_copies.end()) {
                        // One that goes on past the destination, or whose stream a draw is held for: the pages taken over are not
                        // its any more (as those the CPU took back).
                        for (const auto &[lo, hi] : c.rare().export_over)
                            for (u64 page = std::max<u64>(lo, it->first) >> 12; page << 12 < std::min<u64>(hi, u64{it->first} + it->second.size); ++page)
                                k->second.pages[page - (it->first >> 12)].taken = true;
                    }
                    ++it;
                    continue;
                }
                made.buffers.push_back(it->second.bytes);
                kept_copies.erase(it->first);
                it = memories.erase(it);
            }
        }
        lay_exports(c, true, dest.handle, [](i32) { return 0u; });
        const VkDescriptorSet set = compute_set(export_set_layout, {vertices.handle, constants.handle, indices.handle, dest.handle}, dest_at, c.keep ? c.export_bytes : VK_WHOLE_SIZE);
        if (!set) return false;
        VkDescriptorSet sets[2]{set, VK_NULL_HANDLE};
        {
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dai.descriptorPool = slot.pool;
            dai.descriptorSetCount = 1;
            dai.pSetLayouts = &export_texture_set_layout;
            if (vkAllocateDescriptorSets(device, &dai, &sets[1]) != VK_SUCCESS) return false;
            w.dstSet = sets[1];
            w.descriptorCount = texture_bindings;
            w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w.pImageInfo = sampled.images.data();
            vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
        }
        const export_push push{static_cast<u32>(c.rare().export_indices.size()), c.export_begin, c.export_bytes, 0};
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_of);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, export_layout, 0, 2, sets, 0, nullptr);
        vkCmdPushConstants(cb, export_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
        vkCmdDispatch(cb, (push.count + 63) / 64, 1, 1);
        if (c.keep) {
            memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            return true;
        }
        host_reads = true;
        if (!c.export_verify) export_outputs.push_back({c.serial, c.export_begin, c.export_bytes, dest});
        return true;
    };
    // The draws that read exports' results: each one's streams gathered and the results laid over them right after the last
    // such export of this batch (else before its first command), where no pass is open, so none is broken for it.
    struct gathered {
        buffer vertices;
        std::array<u32, 96> base{};
    };
    std::unordered_map<size_t, gathered> gathered_draws;
    // A draw whose constants an export wrote (constant_reads): its block among others' in one buffer, the results laid into all
    // of them at once there too; the rest of it written as the draw is recorded.
    struct laid_block {
        buffer blocks;
        VkDeviceSize at{};
    };
    std::unordered_map<size_t, laid_block> laid_blocks;
    std::vector<std::vector<size_t>> gather_after; // by command + 1; 0: before the first
    if (reads_exports) {
        std::vector<std::pair<u64, size_t>> exports; // this batch's, by serial
        for (size_t n = 0; n < commands.size(); ++n) {
            if (!commands.note(n).reads_exports) continue;
            const auto &c = commands[n];
            if (c.what == X::render_command::kind::memory_export) exports.emplace_back(c.serial, n);
            if (c.what != X::render_command::kind::draw || (c.rare().export_reads.empty() && c.rare().constant_reads.empty())) continue;
            if (gather_after.empty()) gather_after.resize(commands.size() + 1);
            size_t after = 0;
            for (const auto &[serial, m] : exports)
                if (std::ranges::any_of(c.rare().export_reads, [&](const auto &r) { return r.serial == serial; }) ||
                    std::ranges::any_of(c.rare().constant_reads, [&](const auto &r) { return r.serial == serial; }))
                    after = std::max(after, m + 1);
            gather_after[after].push_back(n);
        }
    }
    const auto lay_constants = [&](const std::vector<size_t> &draws) -> bool {
        constexpr VkDeviceSize STRIDE = BLOCK_STRIDE;
        struct entry {
            u64 serial;
            u32 from, to, words;
        };
        std::vector<entry> entries;
        u32 blocks = 0;
        for (const size_t n : draws) {
            const auto &reads = std::as_const(commands)[n].rare().constant_reads;
            if (reads.empty()) continue;
            for (const auto &r : reads) entries.push_back({r.serial, r.address, static_cast<u32>(STRIDE / 4) * blocks + r.to, r.words});
            laid_blocks[n].at = STRIDE * blocks++;
        }
        if (entries.empty()) return true;
        buffer all, plan;
        if (!make_buffer(STRIDE * std::bit_ceil(blocks), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, all)) return false;
        made.buffers.push_back(all);
        if (!make_buffer(VkDeviceSize{16} * std::bit_ceil(entries.size()), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, plan)) return false;
        made.buffers.push_back(plan);
        for (const size_t n : draws)
            if (const auto b = laid_blocks.find(n); b != laid_blocks.end()) b->second.blocks = all;
        std::ranges::stable_sort(entries, {}, &entry::serial);
        auto *to = static_cast<u32 *>(plan.mapped);
        memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, lay_pipeline);
        for (size_t first = 0; first < entries.size();) {
            size_t last = first;
            while (last < entries.size() && entries[last].serial == entries[first].serial) ++last;
            const auto o = std::find_if(export_outputs.begin(), export_outputs.end(), [&](const export_output &e) { return e.serial == entries[first].serial; });
            if (o == export_outputs.end()) {
                ++export_copies_lacking;
                report_unmodelled("xenos renderer", "a memory export's result named by a later draw, which the renderer lacks: RAM's older bytes");
                first = last;
                continue;
            }
            for (size_t k = first; k < last; ++k) {
                const u32 words[4] = {(entries[k].from - o->begin) / 4, entries[k].to, entries[k].words, 0};
                std::memcpy(to + 4 * k, words, sizeof words);
            }
            const VkDescriptorSet set = compute_set(lay_set_layout, {plan.handle, o->data.handle, all.handle});
            if (!set) return false;
            const lay_push push{static_cast<u32>(first), static_cast<u32>(last - first), 2};
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, lay_layout, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(cb, lay_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
            vkCmdDispatch(cb, (push.count + 63) / 64, 1, 1);
            first = last;
        }
        vmaFlushAllocation(vk->allocator, plan.allocation, 0, VK_WHOLE_SIZE);
        memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, SAMPLING_STAGES, VK_ACCESS_SHADER_READ_BIT);
        export_constants += blocks;
        return true;
    };
    const auto gather_draws = [&](size_t after) -> bool {
        if (gather_after.empty()) return true;
        if (!lay_constants(gather_after[after])) return false;
        for (const size_t n : gather_after[after]) {
            const auto &c = commands[n];
            if (c.rare().export_reads.empty()) continue;
            gathered g;
            std::vector<u32> placed(c.memory.size(), ~0u);
            u32 words = 0;
            for (u32 s = 0; s < 96; ++s)
                if (const i32 m = c.vertices[s]; m >= 0) {
                    if (placed[static_cast<size_t>(m)] == ~0u) placed[static_cast<size_t>(m)] = words, words += static_cast<u32>(c.memory[static_cast<size_t>(m)].bytes.size() / 4);
                    g.base[s] = placed[static_cast<size_t>(m)] - c.vertex_skip[s];
                }
            if (!words) continue;
            if (!make_buffer(VkDeviceSize{words} * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, g.vertices)) return false;
            made.buffers.push_back(g.vertices);
            for (size_t m = 0; m < placed.size(); ++m)
                if (placed[m] != ~0u) std::memcpy(static_cast<u8 *>(g.vertices.mapped) + 4 * size_t{placed[m]}, c.memory[m].bytes.data(), c.memory[m].bytes.size() & ~size_t{3});
            vmaFlushAllocation(vk->allocator, g.vertices.allocation, 0, VK_WHOLE_SIZE);
            lay_exports(c, false, g.vertices.handle, [&](i32 s) { return placed[static_cast<size_t>(c.vertices[static_cast<size_t>(s)])]; });
            gathered_draws.emplace(n, g);
        }
        return true;
    };
    if (!gather_draws(0)) return fail("xenos renderer: a draw's vertex buffer over a memory export's result");
    // A draw's indices from memory as the host draws them: swapped as VGT_DMA_SIZE says, 24 bits used (VGT_INDX_OFFSET is
    // added in xenos.vert); the reset index (VGT_MULTI_PRIM_IB_RESET_INDX, compared as stored) restarts the strip where
    // enabled: Vulkan's all-ones index.
    const auto converted_indices = [](const X::render_command &c, u32 *out) {
        const auto &bytes = c.memory[static_cast<size_t>(c.indices)].bytes;
        const u32 count = c.initiator >> 16;
        const bool restart = ((c.reg(CTX::PA_SU_SC_MODE_CNTL) >> 21) & 1) != 0;
        const u32 reset = c.reg(CTX::VGT_MULTI_PRIM_IB_RESET_INDX) & 0xffffff;
        const u32 reset_as = restart ? reset : 0xffffffffu;
        switch (c.index_endian & 3) {
            case 1: convert_indices<1>(bytes.data(), bytes.size(), c.index_32, count, reset_as, out); break;
            case 2: convert_indices<2>(bytes.data(), bytes.size(), c.index_32, count, reset_as, out); break;
            case 3: convert_indices<3>(bytes.data(), bytes.size(), c.index_32, count, reset_as, out); break;
            default: convert_indices<0>(bytes.data(), bytes.size(), c.index_32, count, reset_as, out); break;
        }
    };
    // The kept buffers the command processor dropped with a command, once that command is recorded
    // (a later one naming the key again brought its bytes): freed when the batch retires.
    const auto drop_kept = [&](const X::render_command &c) {
        for (u64 key : c.rare().drop_buffers)
            if (const auto *k = kept_buffers.find(key)) {
                for (const auto &o : k->also) made.slices.emplace_back(o.arena, o.slice);
                if (k->arena >= 0) made.slices.emplace_back(static_cast<u32>(k->arena), k->slice);
                else made.buffers.push_back(k->b);
                kept_buffers.erase(key);
            } else if (const auto *index = kept_index_buffers.find(key)) {
                made.buffers.push_back(index->b);
                kept_index_buffers.erase(key);
            }
    };
    struct drops_after {
        const decltype(drop_kept) &drop;
        const X::command_list &commands;
        size_t n{};
        ~drops_after() {
            if (n) drop(commands[n - 1]);
        }
    } last_drops{drop_kept, commands};
    beside.wait();
    batch_builds = pack_builds();
    if (fast_linking) link_commands += commands.size(), say_links();
    if (pack) {
        const auto looked_from = std::chrono::steady_clock::now();
        const u64 asked = ahead_queued;
        for (size_t n = commands.size(); n-- > 0;)
            if (!ahead[n] && commands.note(n).draws()) ahead[n] = pack_ahead(commands[n]);
        if (ahead_queued != asked) look_further();
        job_now.ahead_ns += ns_since(looked_from);
        // (Not with the player's choice that nothing waits for a pipeline: leave_out_unready.)
        if (quick_asked && !leave_out_unready) pack_settle();
        quick_asked = false;
    }
    const auto tr2 = job_times::clock::now();
    for (size_t n = 0; n < commands.size(); ++n) {
        commands.look_ahead(n);
        if (n + 2 < commands.size()) {
            const auto &soon = commands[n + 2];
            for (u32 w = 0; w < 3; ++w)
                if (soon.vertex_slots[w]) kept_buffers.ahead(soon.vertex_keys[32 * w + static_cast<u32>(std::countr_zero(soon.vertex_slots[w]))]);
            kept_index_buffers.ahead(soon.index_key);
        }
        if (n && commands.note(n - 1).drops) drop_kept(commands[n - 1]);
        last_drops.n = n + 1;
        struct stamp_after {
            VkCommandBuffer cb;
            VkQueryPool queries;
            u32 index;
            ~stamp_after() {
                if (queries && !times.whole) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, index);
            }
        } stamp{cb, queries, static_cast<u32>(n) + 2};
        const auto &c = commands[n];
        const auto &note = commands.note(n);
        // Kept copies nothing needs any more (drop_kept): gone with this batch, its earlier draws and those in flight still theirs.
        if (note.drops && !c.rare().drop_kept.empty()) {
            const std::lock_guard held_lock(kept_lock);
            for (const auto &[from, to] : c.rare().drop_kept)
                for (auto it = memories.begin(); it != memories.end();) {
                    if (!it->second.kept || it->first < from || u64{it->first} + it->second.size > to) {
                        ++it;
                        continue;
                    }
                    drop_encodes(made, it->second);
                    made.buffers.push_back(it->second.bytes);
                    kept_copies.erase(it->first);
                    it = memories.erase(it);
                    ++kept_dropped;
                }
        }
        writes_before(n);
        // The textures whose copies the resolve before made final (or the batch's start), outside
        // any pass (none is open after a resolve).
        if (!decodes[n].empty()) {
            if (current) {
                vkCmdEndRenderPass(cb);
                current = VK_NULL_HANDLE;
                phase(PHASE_OTHER);
                ++times.pass_ends[1];
            }
            phase(PHASE_DECODE);
            if (!decode_textures(decodes[n])) return fail("xenos renderer: a pending texture's decode");
            phase(PHASE_OTHER);
        }
        if (note.what == X::render_command::kind::memory_export) {
            if (current) {
                vkCmdEndRenderPass(cb);
                current = VK_NULL_HANDLE;
                phase(PHASE_OTHER);
                ++times.pass_ends[0];
            }
            if (!run_export(c, textures[n])) return fail(export_error.empty() ? "xenos renderer: a memory export" : export_error.c_str());
            if (!gather_draws(n + 1)) return fail("xenos renderer: a draw's vertex buffer over a memory export's result");
            continue;
        }
        colors ts{};
        target *zt = nullptr;
        if (!targets_of(commands.note(n), ts, zt)) return fail("xenos renderer: a render target");
        // A resolve's source (none for a depth resolve: its depth target); a draw's target 0.
        target *t = c.depth_resolve() ? nullptr : ts[c.what == X::render_command::kind::resolve ? c.resolve_source() : 0];
        if (note.what == X::render_command::kind::resolve) {
            if (current) {
                vkCmdEndRenderPass(cb);
                current = VK_NULL_HANDLE;
                phase(PHASE_OTHER);
                ++times.pass_ends[0];
            }
            if (t && t->below_x1) floor_target(cb, *t);
            // A resolve through a view: the one other colour target that wrote all the rectangle's tiles last and holds them at
            // the same places as the surface resolved (the same base and tiles a row, neither 64-bit: a 640x360 4x surface over a
            // 1280x720 one's EDRAM, or the same samples as another format's words). The resolve only reads, so the tiles stay that
            // target's: taken by the surface, the next draw into the owner copied the whole of them back.
            // `through`: a resolve kept on the GPU reads the owner itself (xenos_resolve.comp), nothing carried into the surface
            // first. Not where the surface's picture is kept (made from the surface's image); samples of another format averaged
            // are left to the copy (the average's rounding rests on the values held).
            // XBOX360_RESOLVE_VIEWS=0: none (resolve_views); XBOX360_RESOLVE_THROUGH=0: every one carried into its surface.
            target *through = nullptr, *view_of = nullptr;
            bool view_picture = false;
            u32 view_code = 0;
            bool view_rounds = false;
            // The owner's image holds more than EDRAM's words (7e3 as half floats, 8:8:8:8 gamma as 16 bits linear): the trip into the
            // surface and back, which leaves it EDRAM's words, is owed (edram_owed). XBOX360_VIEWS_UNROUNDED=1, a test: not made at
            // all, and the owner keeps what its image holds.
            static const bool unrounded = test_env("XBOX360_VIEWS_UNROUNDED") != nullptr;
            static const bool through_on = !(test_env("XBOX360_RESOLVE_THROUGH") && test_env("XBOX360_RESOLVE_THROUGH")[0] == '0');
            static const bool through_unkept = test_env("XBOX360_DIRECT_RESOLVES") && test_env("XBOX360_DIRECT_RESOLVES")[0] == '3';
            view_tiles.clear();
            if (resolve_views && t && c.copy && !c.clear_color && !wide_target(false, t->format) && c.rect_w && c.rect_h && c.rect_x + c.rect_w <= t->width &&
                c.rect_y + c.rect_h <= t->height) {
                const u32 tw = tile_width(t->msaa, false), th = tile_height(t->msaa), per_row = (t->pitch + tw - 1) / tw;
                u64 owner = 0;
                bool one = per_row && (c.rect_x + c.rect_w + tw - 1) / tw <= per_row;
                for (u32 ty = c.rect_y / th; one && ty * th < c.rect_y + c.rect_h; ++ty)
                    for (u32 tx = c.rect_x / tw; tx * tw < c.rect_x + c.rect_w; ++tx) {
                        const u32 k = (t->base + ty * per_row + tx) % EDRAM_TILES;
                        const u64 from = edram_owner[k];
                        if (!from || from == FILLED || from == t->key || (owner && from != owner)) {
                            one = false;
                            break;
                        }
                        owner = from;
                        view_tiles.push_back(k);
                    }
                if (const auto found = one ? targets.find(owner) : targets.end(); found != targets.end()) {
                    target &u = found->second;
                    if (u.below_x1) floor_target(cb, u);
                    const u32 utw = tile_width(u.msaa, false);
                    const u32 sx = t->msaa == 2 ? 2 : 1, sy = t->msaa ? 2 : 1, usx = u.msaa == 2 ? 2 : 1, usy = u.msaa ? 2 : 1;
                    if (!u.depth && !wide_target(false, u.format) && u.base % EDRAM_TILES == t->base % EDRAM_TILES && (u.pitch + utw - 1) / utw == per_row &&
                        (c.rect_x + c.rect_w) * sx <= u.width * usx && (c.rect_y + c.rect_h) * sy <= u.height * usy)
                        view_of = &u;
                }
                // How the view reads its owner's words (colour_recode). One of its owner's own kind of word over tiles owed a trip
                // (edram_owed): of 7e3 as half floats, all of them owed one, the resolve's shader rounds each sample to its word
                // itself (view_rounds), and the tiles stay owed. Else it is no view: the trip is made, and the surface has the tile
                // from it. XBOX360_VIEW_ROUNDS=0: always.
                if (view_of) {
                    view_code = colour_recode(*view_of, *t);
                    if (!view_code && edram_owed_tiles && std::any_of(view_tiles.begin(), view_tiles.end(), [&](u32 k) { return edram_owed[k] != 0; })) {
                        static const bool rounds_on = !(test_env("XBOX360_VIEW_ROUNDS") && test_env("XBOX360_VIEW_ROUNDS")[0] == '0');
                        view_rounds = rounds_on && word_kind(*view_of) == 2 && word_kind(*t) == 2 &&
                                      std::all_of(view_tiles.begin(), view_tiles.end(), [&](u32 k) { return edram_owed[k] != 0; });
                        if (view_rounds) view_code = 2u | 2u << 4;
                        else view_of = nullptr, ++owed_not_viewed;
                    }
                }
                // One with a picture: where the owner's pixels are its own as they are (the same format, one sample each), which
                // go into the picture from the owner. XBOX360_PICTURE_THROUGH=0: none, the view brought up to date first.
                static const bool picture_through = !(test_env("XBOX360_PICTURE_THROUGH") && test_env("XBOX360_PICTURE_THROUGH")[0] == '0');
                const bool own_picture = c.keep_picture && resolve_pictures[n].img;
                if (view_of && through_on && direct_resolves && c.gpu_memory && (c.keep || (through_unkept && encoded_readback)) && !c.traced && !verify_encode && !resolve_general(c) &&
                    (!own_picture || (picture_through && view_of->img.format == t->img.format && view_of->samples == VK_SAMPLE_COUNT_1_BIT &&
                                      t->samples == VK_SAMPLE_COUNT_1_BIT && !view_code))) {
                    const VkFormat f = t->img.format;
                    const bool held = f == TARGET_FORMAT || f == PACKED10_FORMAT || f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_R32G32B32A32_SFLOAT ||
                                      f == VK_FORMAT_R32_SFLOAT || f == VK_FORMAT_R32G32_SFLOAT;
                    const u32 select = (c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7;
                    const bool multisampled = t->samples != VK_SAMPLE_COUNT_1_BIT;
                    const bool average = multisampled && (select == 6 || (t->samples == VK_SAMPLE_COUNT_2_BIT && select == 4));
                    static const bool no_average = test_env("XBOX360_DIRECT_RESOLVES") && test_env("XBOX360_DIRECT_RESOLVES")[0] == '2';
                    if (held && !(average && no_average) && (view_code ? !average || view_rounds : view_of->img.format == f)) through = view_of;
                }
                // One whose picture a compute pass writes: the picture from the owner, the bytes from the picture (view_pictures).
                // (Samples averaged: four of 8:8:8:8, which the pass averages as the host's resolve does, where that is known
                // (view_averages); the bytes are then the picture's, as an encode put off makes them. One made at once is of
                // the samples, a step of 255 apart in some ties: that resolve is carried into its surface, as are others' averages.)
                if (view_pictures && view_of && own_picture && c.gpu_memory && (c.keep || (through_unkept && encoded_readback)) && !c.traced && !verify_encode &&
                    (t->img.format == TARGET_FORMAT || t->img.format == PACKED10_FORMAT) && resolve_pictures[n].format == t->img.format && word_kind(*view_of) &&
                    word_kind(*t)) {
                    const u32 select = (c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7;
                    const bool average = t->samples != VK_SAMPLE_COUNT_1_BIT && (select == 6 || (t->samples == VK_SAMPLE_COUNT_2_BIT && select == 4));
                    const auto held_now = pictures.find(resolve_pictures[n].at);
                    const bool put_off = held_now != pictures.end() && held_now->second.img.handle == resolve_pictures[n].img && picture_encodes &&
                                         picture_encodes != 2 && lazy_encodes && c.keep && !c.encode_now;
                    if (!average || (t->samples == VK_SAMPLE_COUNT_4_BIT && t->img.format == TARGET_FORMAT && view_averages && (put_off || averaged_from_picture))) {
                        // (Its picture not a storage image yet: this destination's next one is, view_dests.)
                        if (held_now != pictures.end() && held_now->second.img.handle == resolve_pictures[n].img && held_now->second.by_view)
                            through = view_of, view_picture = true;
                        else
                            view_dests.insert(resolve_pictures[n].at);
                    }
                }
                if (view_rounds && !through) view_of = nullptr, view_code = 0, view_rounds = false, ++owed_not_viewed; // (not read by the shader: the trip)
                views_rounded += view_rounds;
            }
            {
                // What it reads and clears, from the targets that last wrote those tiles of EDRAM.
                const i32 rx0 = static_cast<i32>(c.rect_x), ry0 = static_cast<i32>(c.rect_y);
                const i32 rx1 = rx0 + static_cast<i32>(c.rect_w), ry1 = ry0 + static_cast<i32>(c.rect_h);
                // A target only cleared (not read by the copy) needs none of the tiles the clear covers.
                sync_cause = c.copy ? 1 : 2;
                const pixel_rect cleared{rx0, ry0, rx1, ry1};
                // (A view resolved again with its owner not readied since: the surface holds the rectangle already.)
                const bool mirrored = view_of && t->mirror_of == view_of->key && t->mirror_at == view_of->readied && t->mirror_generation == edram_generation &&
                                      rx0 >= t->mirror_x0 && ry0 >= t->mirror_y0 && rx1 <= t->mirror_x1 && ry1 <= t->mirror_y1;
                if (t && (c.copy || c.clear_color) && !through && !mirrored) {
                    edram_sync(cb, *t, rx0, ry0, rx1, ry1, [] {}, c.copy ? pixel_rect{} : cleared);
                    if (view_of) {
                        // Read only: the tiles are their owner's again (the surface holds what they held, till the owner draws on).
                        for (const u32 k : view_tiles) edram_owner[k] = view_of->key;
                        t->synced_at = 0;
                        t->mirror_of = view_of->key, t->mirror_at = view_of->readied, t->mirror_generation = edram_generation;
                        t->mirror_x0 = rx0, t->mirror_y0 = ry0, t->mirror_x1 = rx1, t->mirror_y1 = ry1;
                    }
                }
                // (The surface holds them where they were carried in; read through, or by a picture, it does not.)
                if (view_of && !mirrored && !unrounded && view_code && !view_rounds && finer_than_edram(*view_of))
                    owe_tiles(*t, *view_of, pixel_rect{rx0, ry0, rx1, ry1}, !through);
                if (view_of) ++(view_picture ? views_pictured : through ? views_through : mirrored ? views_mirrored : views_copied);
                sync_cause = c.copy && !t ? 3 : 4;
                if (c.clear_depth || (c.copy && !t)) edram_sync(cb, *zt, rx0, ry0, rx1, ry1, [] {}, c.copy && !t ? pixel_rect{} : cleared);
                if (c.clear_depth && zt->words()) words_cleared(*zt, rx0, ry0, rx1, ry1);
            }
            if (!c.copy) goto clears;
            if (!t) {
                // A depth resolve: the rectangle's depth and stencil read out, made into the guest's
                // words when the batch retires.
                pending_resolve r{n, {}, {}};
                const VkDeviceSize pixels = VkDeviceSize{c.rect_w} * c.rect_h;
                const bool multisampled = zt->samples != VK_SAMPLE_COUNT_1_BIT;
                constexpr VkAccessFlags ds_access = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                constexpr VkPipelineStageFlags ds_stages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                // Its picture (render_command::keep_picture: made as the batch's draws were bound), written by the
                // conversion itself with the bytes; a storage image's layout around that.
                const VkImage depth_picture = c.keep_picture ? resolve_pictures[n].img : VK_NULL_HANDLE;
                const VkImageView depth_picture_view = depth_picture ? resolve_pictures[n].view : VK_NULL_HANDLE;
                const u32 depth_picture_at = resolve_pictures[n].x | resolve_pictures[n].y << 16;
                const auto picture_open = [&] {
                    if (!depth_picture) return;
                    const bool fresh = resolve_pictures[n].fresh;
                    image_barrier(cb, depth_picture, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                                  fresh ? 0 : VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT, fresh ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : SAMPLING_STAGES,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                };
                const auto picture_close = [&] {
                    if (!depth_picture) return;
                    image_barrier(cb, depth_picture, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
                                  VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, SAMPLING_STAGES);
                };
                // (XBOX360_DIRECT_RESOLVES=3, a test for replays, which keep none on the GPU: one not kept is read from its target too, the
                // bytes the GPU made of it brought back.)
                static const bool depth_unkept_too = test_env("XBOX360_DIRECT_RESOLVES") && test_env("XBOX360_DIRECT_RESOLVES")[0] == '3';
                if (direct_resolves && c.gpu_memory && (c.keep || (depth_unkept_too && encoded_readback)) && !c.traced && !verify_encode &&
                    depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT)
                    if (const VkImageView stencil = stencil_view(*zt)) {
                        // Kept on the GPU: converted from the depth target itself, no copies of it made first.
                        const VkImageLayout readable = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                        target_barrier(cb, *zt, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, readable, ds_access, VK_ACCESS_SHADER_READ_BIT,
                                      ds_stages, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                        phase(PHASE_ENCODE);
                        picture_open();
                        const u32 select = ((c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7) << 8;
                        // Read as an 8:8:8:8 texture too (by_resolve): its words into that texture's image with the picture, and the bytes put off,
                        // read back from there (stencil and all). Not where they are made at once: the texture is decoded from them then.
                        pending_decode *into = nullptr;
                        if (depth_picture)
                            for (pending_decode &d : decodes[n + 1])
                                if (d.by_resolve) into = &d;
                        const bool put_off = into && picture_encodes && picture_encodes != 2 && lazy_encodes && c.keep && !c.encode_now && !decoded_check;
                        direct_source from{zt->img.view, stencil, readable, multisampled ? 3u : 2u, select};
                        if (put_off)
                            from = {into->img.view, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0u, 0u}, from.put_off = from.decoded = true,
                            from.picture_at = into->at_x | into->at_y << 16;
                        const bool encoded = put_off ? encode_resolve(c, r, true, &from) : encode_resolve(c, r, true, &from, depth_picture_view, depth_picture_at);
                        resolves.push_back(r);
                        if (!encoded) return fail("xenos renderer: a depth resolve's GPU copy");
                        if (into && (put_off || decoded_check)) {
                            phase(PHASE_DECODE);
                            resolve_texture_push push{conversion_of(c, false, true), into->push.kind, into->push.signs, into->push.image_format, into->push.scale,
                                                      into->at_x | into->at_y << 16};
                            push.to.source = select, push.to.picture_at = depth_picture_at;
                            const VkDescriptorSet set = direct_set(depth_texture_set_layout, {});
                            if (!set) return fail("xenos renderer: a depth resolve into a texture");
                            const VkDescriptorImageInfo read[2] = {{vk->sampler_nearest, zt->img.view, readable}, {vk->sampler_nearest, stencil, readable}};
                            const VkDescriptorImageInfo written[2] = {{VK_NULL_HANDLE, into->img.view, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, depth_picture_view, VK_IMAGE_LAYOUT_GENERAL}};
                            VkWriteDescriptorSet writes[4]{};
                            for (u32 i = 0; i < 4; ++i)
                                writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1,
                                             i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, i < 2 ? &read[i] : &written[i - 2], nullptr, nullptr};
                            vkUpdateDescriptorSets(device, 4, writes, 0, nullptr);
                            if (decoded_check) memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
                            image_barrier(cb, into->img.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                                          SAMPLING_STAGES, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, depth_texture_pipelines[multisampled ? 1 : 0]);
                            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, depth_texture_layout, 0, 1, &set, 0, nullptr);
                            vkCmdPushConstants(cb, depth_texture_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
                            vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
                            image_barrier(cb, into->img.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, SAMPLING_STAGES);
                            into->done = true;
                            ++textures_by_resolve, textures_by_resolve_put_off += put_off;
                            if (put_off) ++depth_pictures_written;
                            if (direct_source back{}; decoded_check && !check_texture(c, *into, gives_back(*into, back) ? &back : nullptr)) return fail("xenos renderer: a texture's check");
                        }
                        picture_close();
                        target_barrier(cb, *zt, readable, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, ds_access,
                                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ds_stages);
                        phase(PHASE_OTHER);
                        goto clears;
                    }
                const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                                 (c.gpu_memory || multisampled ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0);
                if (!make_buffer(pixels * 4, usage, r.readback) || !make_buffer((pixels + 3) & ~VkDeviceSize{3}, usage, r.stencil)) {
                    free_buffer(r.readback);
                    return fail("xenos renderer: a depth resolve's readback buffers could not be made");
                }
                phase(PHASE_READBACK);
                if (multisampled) {
                    // One sample of each pixel (the capture's select: xenos_draw.cpp), read by a compute
                    // pass (a multisampled image is not copied to a buffer), as a copy would leave it.
                    const VkImageView stencil = stencil_view(*zt);
                    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                    dai.descriptorPool = recording_pool;
                    dai.descriptorSetCount = 1;
                    dai.pSetLayouts = &depth_sample_set_layout;
                    VkDescriptorSet set{};
                    if (!stencil || vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) {
                        free_buffer(r.readback);
                        free_buffer(r.stencil);
                        return fail("xenos renderer: a multisampled depth resolve's descriptors");
                    }
                    const VkImageLayout readable = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                    const VkDescriptorImageInfo images[2] = {{vk->sampler_nearest, zt->img.view, readable}, {vk->sampler_nearest, stencil, readable}};
                    const VkDescriptorBufferInfo buffers[2] = {{r.readback.handle, 0, VK_WHOLE_SIZE}, {r.stencil.handle, 0, VK_WHOLE_SIZE}};
                    VkWriteDescriptorSet writes[4]{};
                    for (u32 i = 0; i < 4; ++i) {
                        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                        writes[i].dstSet = set;
                        writes[i].dstBinding = i;
                        writes[i].descriptorCount = 1;
                        writes[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                        if (i < 2) writes[i].pImageInfo = &images[i];
                        else writes[i].pBufferInfo = &buffers[i - 2];
                    }
                    vkUpdateDescriptorSets(device, 4, writes, 0, nullptr);
                    vkCmdFillBuffer(cb, r.stencil.handle, 0, VK_WHOLE_SIZE, 0);
                    memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
                    target_barrier(cb, *zt, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, readable, ds_access,
                                  VK_ACCESS_SHADER_READ_BIT, ds_stages, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    const depth_sample_push push{c.rect_x, c.rect_y, c.rect_w, c.rect_h, (c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7,
                                                 depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ? 1u : 0u};
                    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, depth_sample_pipeline);
                    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, depth_sample_layout, 0, 1, &set, 0, nullptr);
                    vkCmdPushConstants(cb, depth_sample_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
                    vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
                    target_barrier(cb, *zt, readable, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                                  ds_access, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ds_stages);
                    memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
                    host_reads = true;
                    phase(PHASE_ENCODE);
                    picture_open();
                    const bool encoded = !c.gpu_memory || encode_resolve(c, r, true, nullptr, depth_picture_view, depth_picture_at);
                    resolves.push_back(r);
                    if (!encoded) return fail("xenos renderer: a depth resolve's GPU copy");
                    picture_close();
                    phase(PHASE_OTHER);
                    goto clears;
                }
                target_barrier(cb, *zt, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              ds_access, VK_ACCESS_TRANSFER_READ_BIT, ds_stages, VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkBufferImageCopy copy{};
                copy.imageOffset = {static_cast<i32>(c.rect_x), static_cast<i32>(c.rect_y), 0};
                copy.imageExtent = {c.rect_w, c.rect_h, 1};
                copy.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
                vkCmdCopyImageToBuffer(cb, zt->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.readback.handle, 1, &copy);
                copy.imageSubresource = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1};
                vkCmdCopyImageToBuffer(cb, zt->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.stencil.handle, 1, &copy);
                target_barrier(cb, *zt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                              VK_ACCESS_TRANSFER_READ_BIT, ds_access, VK_PIPELINE_STAGE_TRANSFER_BIT, ds_stages);
                phase(PHASE_ENCODE);
                picture_open();
                const bool encoded = !c.gpu_memory || encode_resolve(c, r, true, nullptr, depth_picture_view, depth_picture_at);
                resolves.push_back(r);
                if (!encoded) return fail("xenos renderer: a depth resolve's GPU copy");
                picture_close();
                phase(PHASE_OTHER);
                goto clears;
            }
            {
            pending_resolve r{n, {}};
            const VkDeviceSize pixel_bytes = host_bytes(t->img.format);
            r.float32 = t->img.format == VK_FORMAT_R32G32B32A32_SFLOAT;
            r.pair32 = t->img.format == VK_FORMAT_R32G32_SFLOAT;
            // Its picture kept for draws that read the destination before it is in RAM (made as the batch's draws were bound:
            // resolve_pictures), from `from` in TRANSFER_SRC, its samples averaged where it is multisampled.
            const auto to_picture = [&](VkImage from, VkOffset3D from_at, bool average) {
                struct {
                    VkImage handle;
                } pic{resolve_pictures[n].img};
                const bool fresh = resolve_pictures[n].fresh;
                if (const auto k = pictures.find(resolve_pictures[n].at); k != pictures.end() && k->second.img.handle == pic.handle) k->second.filled_owner = 0;
                image_barrier(cb, pic.handle, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, fresh ? 0 : VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                              fresh ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                    : SAMPLING_STAGES,
                              VK_PIPELINE_STAGE_TRANSFER_BIT);
                const VkImageSubresourceLayers whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                const VkOffset3D to_at{static_cast<i32>(resolve_pictures[n].x + c.rect_x), static_cast<i32>(resolve_pictures[n].y + c.rect_y), 0}; // at its place in the surface
                if (average) {
                    const VkImageResolve region{whole, from_at, whole, to_at, {c.rect_w, c.rect_h, 1}};
                    vkCmdResolveImage(cb, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pic.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                } else {
                    const VkImageCopy region{whole, from_at, whole, to_at, {c.rect_w, c.rect_h, 1}};
                    vkCmdCopyImage(cb, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pic.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                }
                image_barrier(cb, pic.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              SAMPLING_STAGES);
            };
            const bool pictured = c.keep_picture && resolve_pictures[n].img;
            if (view_picture) {
                // (`through` is the owner: nothing was carried into the surface.)
                const target &owner = *view_of;
                const u32 select = (c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7;
                const bool multisampled = t->samples != VK_SAMPLE_COUNT_1_BIT;
                const bool average = multisampled && (select == 6 || (t->samples == VK_SAMPLE_COUNT_2_BIT && select == 4));
                const u32 ka = word_kind(owner), kb = word_kind(*t);
                const u32 words = t->img.format == TARGET_FORMAT ? 0u : 1u;
                const u32 source = words | (average ? static_cast<u32>(t->samples) << 4 : 0u) | (multisampled && !average ? select << 8 : 0u) | 1u << 24 |
                                   (t->msaa == 2 ? 1u << 12 : 0u) | (t->msaa ? 1u << 13 : 0u) | (owner.msaa == 2 ? 1u << 14 : 0u) | (owner.msaa ? 1u << 15 : 0u) |
                                   (ka == kb ? 0u : (ka | kb << 4) << 16);
                const u32 in_x = resolve_pictures[n].x + c.rect_x, in_y = resolve_pictures[n].y + c.rect_y; // its place in the picture
                const auto pic_now = pictures.find(resolve_pictures[n].at);
                picture *const kept = pic_now != pictures.end() && pic_now->second.img.handle == resolve_pictures[n].img ? &pic_now->second : nullptr;
                const bool same = kept && kept->filled_owner == owner.key && kept->filled_at == owner.readied && kept->filled_surface == t->key && kept->filled_x == in_x &&
                                  kept->filled_y == in_y && kept->filled_w == c.rect_w && kept->filled_h == c.rect_h && kept->filled_source == source;
                // Its bytes from the picture: put off where the picture stays this destination's (one replaced later in this batch
                // goes with the batch).
                const bool at_once = !kept || !picture_encodes || picture_encodes == 2 || !(lazy_encodes && c.keep && !c.encode_now);
                direct_source from{resolve_pictures[n].view, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0u, words};
                from.put_off = !at_once, from.picture_at = resolve_pictures[n].x | resolve_pictures[n].y << 16;
                const auto fill = [&]() -> bool {
                    if (same) {
                        ++view_pictures_same;
                        return true;
                    }
                    const VkDescriptorSet set = direct_set(view_picture_set_layout, {});
                    if (!set) return false;
                    const VkDescriptorImageInfo read{vk->sampler_nearest, owner.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    const VkDescriptorImageInfo written{VK_NULL_HANDLE, resolve_pictures[n].view, VK_IMAGE_LAYOUT_GENERAL};
                    const VkWriteDescriptorSet writes[2] = {
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &read, nullptr, nullptr},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &written, nullptr, nullptr}};
                    vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
                    phase(PHASE_READBACK);
                    image_barrier(cb, owner.img.handle, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                  VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    const bool fresh = resolve_pictures[n].fresh;
                    image_barrier(cb, resolve_pictures[n].img, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                                  fresh ? 0 : VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT, fresh ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : SAMPLING_STAGES,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    resolve_push push{};
                    push.rect_x = c.rect_x, push.rect_y = c.rect_y, push.rect_w = c.rect_w, push.rect_h = c.rect_h;
                    push.source = source, push.picture_at = from.picture_at;
                    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, view_picture_pipelines[owner.samples != VK_SAMPLE_COUNT_1_BIT ? 1 : 0]);
                    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, view_picture_layout, 0, 1, &set, 0, nullptr);
                    vkCmdPushConstants(cb, view_picture_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
                    vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
                    image_barrier(cb, resolve_pictures[n].img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
                                  VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, SAMPLING_STAGES);
                    image_barrier(cb, owner.img.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                                  VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                    ++view_pictures_made;
                    if (kept) {
                        kept->filled_owner = owner.key, kept->filled_at = owner.readied, kept->filled_surface = t->key;
                        kept->filled_x = in_x, kept->filled_y = in_y, kept->filled_w = c.rect_w, kept->filled_h = c.rect_h, kept->filled_source = source;
                    }
                    return true;
                };
                // (At once: those that read the picture's old pixels first. Put off: encode_resolve runs or drops them.)
                if (at_once && (!flush_picture_readers(cb, slot.pool, made, from.view, in_x, in_y, c.rect_w, c.rect_h) || !fill())) return fail("xenos renderer: a view's picture");
                phase(PHASE_ENCODE);
                const bool encoded = encode_resolve(c, r, false, &from);
                resolves.push_back(r);
                if (!encoded) return fail("xenos renderer: a resolve's GPU copy");
                if (!at_once && !fill()) return fail("xenos renderer: a view's picture");
                phase(PHASE_OTHER);
                goto clears;
            }
            // (XBOX360_DIRECT_RESOLVES=3, a test for replays, which keep none on the GPU: one not kept is read from its target too, the
            // bytes the GPU made of it brought back.)
            static const bool unkept_too = test_env("XBOX360_DIRECT_RESOLVES") && test_env("XBOX360_DIRECT_RESOLVES")[0] == '3';
            // (A pair of formats by general_resolves: from the target's copy in a buffer.)
            if (direct_resolves && c.gpu_memory && (c.keep || (unkept_too && encoded_readback)) && !c.traced && !verify_encode && !resolve_general(c)) {
                // Kept on the GPU: converted from the target itself, no copy of it made first.
                const u32 select = (c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7;
                const bool multisampled = t->samples != VK_SAMPLE_COUNT_1_BIT;
                const bool pair = t->samples == VK_SAMPLE_COUNT_4_BIT && (select == 4 || select == 5); // (samples 0 and 1, or 2 and 3)
                const bool average = multisampled && (select == 6 || (t->samples == VK_SAMPLE_COUNT_2_BIT && select == 4));
                const u32 samples_read = average ? static_cast<u32>(t->samples) << 4 : pair ? 2u << 4 | (select - 4) * 2 << 8 : multisampled ? select << 8 : 0u;
                const VkFormat f = t->img.format;
                const u32 words = f == TARGET_FORMAT ? 0 : f == PACKED10_FORMAT ? 1 : f == VK_FORMAT_R16G16B16A16_SFLOAT ? 2
                                : f == VK_FORMAT_R32G32B32A32_SFLOAT ? 3 : f == VK_FORMAT_R32_SFLOAT ? 4 : f == VK_FORMAT_R32G32_SFLOAT ? 5 : ~0u;
                // (One sample's picture: the path below makes it.)
                // XBOX360_DIRECT_RESOLVES=2 (a test): averaged samples left to the host's own resolve, whose rounding differs.
                static const bool no_average = test_env("XBOX360_DIRECT_RESOLVES") && test_env("XBOX360_DIRECT_RESOLVES")[0] == '2';
                if (words != ~0u && !pictured && overwritten_next(n)) {
                    direct_source none{};
                    none.dead = true;
                    const bool placed = encode_resolve(c, r, false, &none);
                    resolves.push_back(r);
                    if (!placed) return fail("xenos renderer: a resolve's GPU copy");
                    goto clears;
                }
                // Into the image of the texture that reads its destination too (by_resolve: planned as the batch's draws were bound), from the
                // target, no decode after it. Its bytes: put off, and read back from that image, where its texels hold the destination's
                // words exactly (gives_back); from the target at once else.
                pending_decode *into = nullptr;
                if (words != ~0u && !pictured && !(average && no_average))
                    for (pending_decode &d : decodes[n + 1])
                        if (d.by_resolve) into = &d;
                if (into) {
                    const target &read = through ? *through : *t;
                    const u32 view = !through ? 0u
                                              : 1u << 24 | (t->msaa == 2 ? 1u << 12 : 0u) | (t->msaa ? 1u << 13 : 0u) | (read.msaa == 2 ? 1u << 14 : 0u) |
                                                    (read.msaa ? 1u << 15 : 0u) | view_code << 16;
                    const u32 source = words | samples_read | view;
                    resolve_texture_push push{conversion_of(c, r.float32, false), into->push.kind, into->push.signs, into->push.image_format, into->push.scale, 0};
                    push.to.source = source;
                    direct_source back{};
                    const bool exact = gives_back(*into, back);
                    const bool put_off = exact && picture_encodes && picture_encodes != 2 && lazy_encodes && c.keep && !c.encode_now && !decoded_check;
                    // (One whose bytes are made at once: those put off that read the image's old texels run before.)
                    if (!put_off && !flush_picture_readers(cb, slot.pool, made, into->img.view, c.rect_x, c.rect_y, c.rect_w, c.rect_h))
                        return fail("xenos renderer: a texture's put-off encodes");
                    image_barrier(cb, read.img.handle, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                  VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    phase(PHASE_ENCODE);
                    direct_source from{};
                    if (put_off) from = back, from.put_off = true;
                    else from.view = read.img.view, from.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, from.pipeline = read.samples != VK_SAMPLE_COUNT_1_BIT ? 1u : 0u, from.source = source;
                    const bool encoded = encode_resolve(c, r, false, &from);
                    resolves.push_back(r);
                    if (!encoded) return fail("xenos renderer: a resolve's GPU copy");
                    phase(PHASE_DECODE);
                    const VkDescriptorSet set = direct_set(resolve_texture_set_layout, {});
                    if (!set) return fail("xenos renderer: a resolve into a texture");
                    const VkDescriptorImageInfo from_target{vk->sampler_nearest, read.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    const VkDescriptorImageInfo to_texture{VK_NULL_HANDLE, into->words ? into->words : into->img.view, VK_IMAGE_LAYOUT_GENERAL};
                    const VkWriteDescriptorSet writes[2] = {
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &from_target, nullptr, nullptr},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &to_texture, nullptr, nullptr}};
                    vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
                    image_barrier(cb, into->img.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                                  SAMPLING_STAGES, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, resolve_texture_pipelines[(read.samples != VK_SAMPLE_COUNT_1_BIT ? 1 : 0) | (into->words ? 2 : 0)]);
                    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, resolve_texture_layout, 0, 1, &set, 0, nullptr);
                    vkCmdPushConstants(cb, resolve_texture_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
                    vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
                    image_barrier(cb, into->img.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, SAMPLING_STAGES);
                    image_barrier(cb, read.img.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                                  VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                    into->done = true;
                    ++textures_by_resolve, textures_by_resolve_put_off += put_off;
                    if (decoded_check && !check_texture(c, *into, exact ? &back : nullptr)) return fail("xenos renderer: a texture's check");
                    phase(PHASE_OTHER);
                    goto clears;
                }
                if (words != ~0u && !(pictured && multisampled && !average) && !(average && no_average)) {
                    // Its picture (single-sampled: copied as it is, the same pixels at the same place): the conversion reads
                    // the picture, put off until something reads the bytes.
                    const auto pic_now = pictured ? pictures.find(resolve_pictures[n].at) : pictures.end();
                    // (Through its tiles' owner: the owner's pixels are its own, above.)
                    const target &pixels = through ? *through : *t;
                    // (Samples averaged: the picture is the host's own resolve of them, whose rounding is the host's, and an encode
                    // put off converts the picture. One made here converts the samples: a step of 255 from the picture's in about
                    // a fifth of the ties. XBOX360_AVERAGED_FROM_PICTURE=1, a test: this one from the picture too.)
                    const bool from_picture = picture_encodes && pictured && (!multisampled || (average && averaged_from_picture && !through)) && pic_now != pictures.end() &&
                                              pic_now->second.img.handle == resolve_pictures[n].img && pic_now->second.img.format == f;
                    const auto picture_copy = [&](VkImageLayout now, VkAccessFlags access, VkPipelineStageFlags stage) {
                        phase(PHASE_READBACK);
                        image_barrier(cb, pixels.img.handle, now, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, access, VK_ACCESS_TRANSFER_READ_BIT, stage, VK_PIPELINE_STAGE_TRANSFER_BIT);
                        to_picture(pixels.img.handle, {static_cast<i32>(c.rect_x), static_cast<i32>(c.rect_y), 0}, average);
                        image_barrier(cb, pixels.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                                      VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                    };
                    if (from_picture) {
                        const bool at_once = picture_encodes == 2 || !(lazy_encodes && c.keep && !c.encode_now);
                        direct_source from{pic_now->second.img.view, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0u, words};
                        from.put_off = !at_once, from.picture_at = resolve_pictures[n].x | resolve_pictures[n].y << 16;
                        if (at_once) {
                            ++encodes_pictured_now;
                            // (At once: the picture's pixels first, those reading its old ones run before.)
                            if (!flush_picture_readers(cb, slot.pool, made, from.view, resolve_pictures[n].x + c.rect_x, resolve_pictures[n].y + c.rect_y, c.rect_w, c.rect_h))
                                return fail("xenos renderer: a picture's put-off encodes");
                            picture_copy(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                        }
                        phase(PHASE_ENCODE);
                        const bool encoded = encode_resolve(c, r, false, &from);
                        resolves.push_back(r);
                        if (!encoded) return fail("xenos renderer: a resolve's GPU copy");
                        if (!at_once)
                            picture_copy(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                        phase(PHASE_OTHER);
                        goto clears;
                    }
                    // (Read through the target that owns its tiles: `through`, above.)
                    const target &read = through ? *through : *t;
                    const u32 recode = through ? view_code : 0;
                    const u32 view = !through ? 0u
                                              : 1u << 24 | (t->msaa == 2 ? 1u << 12 : 0u) | (t->msaa ? 1u << 13 : 0u) | (read.msaa == 2 ? 1u << 14 : 0u) |
                                                    (read.msaa ? 1u << 15 : 0u) | recode << 16;
                    image_barrier(cb, read.img.handle, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    phase(PHASE_ENCODE);
                    const direct_source from{read.img.view, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, read.samples != VK_SAMPLE_COUNT_1_BIT ? 1u : 0u,
                                             words | samples_read | view};
                    // (Converted first: an encode put off that reads the picture's old pixels runs before it; then its own pixels into the picture.)
                    const bool encoded = encode_resolve(c, r, false, &from);
                    resolves.push_back(r);
                    if (!encoded) return fail("xenos renderer: a resolve's GPU copy");
                    if (pictured) {
                        picture_copy(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    } else {
                        image_barrier(cb, read.img.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                                      VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                    }
                    phase(PHASE_OTHER);
                    goto clears;
                }
            }
            if (through) return fail("xenos renderer: a resolve read through its tiles' owner left the direct path");
            if (!make_buffer(VkDeviceSize{c.rect_w} * c.rect_h * pixel_bytes,
                             VK_BUFFER_USAGE_TRANSFER_DST_BIT | (c.gpu_memory ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0), r.readback))
                return fail("xenos renderer: a resolve's readback buffer could not be made");
            phase(PHASE_READBACK);
            image_barrier(cb, t->img.handle, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkImage source = t->img.handle;
            VkOffset3D at{static_cast<i32>(c.rect_x), static_cast<i32>(c.rect_y), 0};
            if (t->samples != VK_SAMPLE_COUNT_1_BIT) {
                // The samples averaged (copy_sample_select 6; the capture refused the rest).
                image single;
                if (!make_image(c.rect_w, c.rect_h, t->img.format, VK_SAMPLE_COUNT_1_BIT,
                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, single)) {
                    made.images.push_back(single);
                    return fail("xenos renderer: a resolve's single-sample image could not be made");
                }
                made.images.push_back(single);
                image_barrier(cb, single.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                // copy_sample_select: 6 the samples averaged (4 on a 2x target, its two), else one
                // sample, or a 4x target's pair averaged (4 and 5): read by a compute pass into a
                // buffer, copied into the single-sampled image as the averaging would leave it.
                const u32 select = (c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7;
                if (select == 6 || (t->samples == VK_SAMPLE_COUNT_2_BIT && select == 4)) {
                    VkImageResolve region{};
                    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    region.srcOffset = at;
                    region.extent = {c.rect_w, c.rect_h, 1};
                    vkCmdResolveImage(cb, t->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, single.handle,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                } else {
                    const VkFormat f = t->img.format;
                    const u32 format = f == TARGET_FORMAT ? 0 : f == PACKED10_FORMAT ? 1 : f == VK_FORMAT_R16G16B16A16_SFLOAT ? 2
                                     : f == VK_FORMAT_R32G32B32A32_SFLOAT ? 3 : f == VK_FORMAT_R32_SFLOAT ? 4
                                     : f == VK_FORMAT_R32G32_SFLOAT ? 5 : ~0u;
                    if (format == ~0u) return fail("xenos renderer: one sample of a multisampled target in a host format the sample pass does not write");
                    buffer samples;
                    if (!make_buffer(VkDeviceSize{c.rect_w} * c.rect_h * pixel_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, samples))
                        return fail("xenos renderer: a one-sample resolve's buffer could not be made");
                    made.buffers.push_back(samples);
                    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                    dai.descriptorPool = recording_pool;
                    dai.descriptorSetCount = 1;
                    dai.pSetLayouts = &colour_sample_set_layout;
                    VkDescriptorSet set{};
                    if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) return fail("xenos renderer: a one-sample resolve's descriptors");
                    const VkDescriptorImageInfo image_info{vk->sampler_nearest, t->img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    const VkDescriptorBufferInfo buffer_info{samples.handle, 0, VK_WHOLE_SIZE};
                    VkWriteDescriptorSet writes[2]{};
                    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &image_info, nullptr, nullptr};
                    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffer_info, nullptr};
                    vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
                    image_barrier(cb, t->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    const colour_sample_push push{c.rect_x, c.rect_y, c.rect_w, c.rect_h, select, format};
                    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, colour_sample_pipeline);
                    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, colour_sample_layout, 0, 1, &set, 0, nullptr);
                    vkCmdPushConstants(cb, colour_sample_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
                    vkCmdDispatch(cb, (c.rect_w + 7) / 8, (c.rect_h + 7) / 8, 1);
                    image_barrier(cb, t->img.handle, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT);
                    memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_ACCESS_TRANSFER_READ_BIT);
                    VkBufferImageCopy from{};
                    from.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    from.imageExtent = {c.rect_w, c.rect_h, 1};
                    vkCmdCopyBufferToImage(cb, samples.handle, single.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &from);
                }
                image_barrier(cb, single.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT);
                source = single.handle;
                at = {};
            }
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageOffset = at;
            copy.imageExtent = {c.rect_w, c.rect_h, 1};
            vkCmdCopyImageToBuffer(cb, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.readback.handle, 1, &copy);
            // Converted (or put off) first: an encode put off that reads the picture's old pixels runs before its own go in.
            phase(PHASE_ENCODE);
            if (pictured && !c.gpu_memory)
                if (const auto pic_now = pictures.find(resolve_pictures[n].at);
                    pic_now != pictures.end() && !flush_picture_readers(cb, slot.pool, made, pic_now->second.img.view, resolve_pictures[n].x + c.rect_x,
                                                                        resolve_pictures[n].y + c.rect_y, c.rect_w, c.rect_h))
                    return fail("xenos renderer: a picture's put-off encodes");
            const bool encoded = !c.gpu_memory || encode_resolve(c, r, false);
            resolves.push_back(r);
            if (!encoded) return fail("xenos renderer: a resolve's GPU copy");
            if (pictured) phase(PHASE_READBACK), to_picture(source, at, false);
            image_barrier(cb, t->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
            phase(PHASE_OTHER);
            }
        clears:
            if (const VkImage whole = resolve_pictures[n].whole) {
                const VkImage strip = resolve_pictures[n].img;
                phase(PHASE_READBACK);
                image_barrier(cb, strip, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_TRANSFER_READ_BIT, SAMPLING_STAGES | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                image_barrier(cb, whole, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                              SAMPLING_STAGES, VK_PIPELINE_STAGE_TRANSFER_BIT);
                const VkImageCopy region{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {static_cast<i32>(c.rect_x), static_cast<i32>(c.rect_y), 0},
                                         {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {static_cast<i32>(c.strip_x + c.rect_x), static_cast<i32>(c.strip_y + c.rect_y), 0},
                                         {c.rect_w, c.rect_h, 1}};
                vkCmdCopyImage(cb, strip, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, whole, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                image_barrier(cb, strip, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, SAMPLING_STAGES);
                image_barrier(cb, whole, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, SAMPLING_STAGES);
                phase(PHASE_OTHER);
                ++strips_joined;
            }
            if (c.clear_color || c.clear_depth) {
                // The rectangle cleared afterwards, in a pass of its own: the targets' raw bits,
                // R in the colour's low byte; D24S8's depth in bits 8-31, stencil 0-7.
                VkExtent2D extent{};
                const colors only{t};
                const VkFramebuffer fb = framebuffer_for(only, *zt, extent, error);
                if (!fb) return fail("xenos renderer: a framebuffer");
                VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
                rbi.renderPass = pass_for(formats_of(only), zt->msaa);
                rbi.framebuffer = fb;
                // Over the rectangle alone (from the origin: what a tiled GPU loads and stores).
                rbi.renderArea = {{0, 0},
                                  {std::clamp(c.rect_x + c.rect_w, 1u, extent.width), std::clamp(c.rect_y + c.rect_h, 1u, extent.height)}};
                phase(phase_note{PHASE_CLEAR, static_cast<u8>(zt->samples), static_cast<u16>(extent.width), static_cast<u16>(extent.height), 1,
                                 static_cast<u32>((t ? t->img.format & 0xff : 0) | (zt->img.format & 0xff) << 24)});
                vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
                {
                    const target *two[2] = {t, zt};
                    census_pass(1, extent, two, 2);
                }
                ++recording_makeup[2];
                VkClearAttachment clears[2]{};
                u32 count = 0;
                if (c.clear_color) {
                    const u32 v = c.reg(CTX::RB_COLOR_CLEAR);
                    clears[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                    clears[count].colorAttachment = 0;
                    if (t->img.format == VK_FORMAT_R32_SFLOAT) {
                        clears[count].clearValue.color.float32[0] = std::bit_cast<float>(v); // the raw 32 bits
                    } else if (t->img.format == VK_FORMAT_R32G32_SFLOAT) {
                        // 32:32 float: red RB_COLOR_CLEAR_LO's 32 bits, green RB_COLOR_CLEAR's (the
                        // 64-bit targets' order, inferred).
                        clears[count].clearValue.color.float32[0] = std::bit_cast<float>(c.reg(CTX::RB_COLOR_CLEAR_LO));
                        clears[count].clearValue.color.float32[1] = std::bit_cast<float>(v);
                        report_unmodelled("xenos renderer", "a 32:32 float target's clear: red RB_COLOR_CLEAR_LO, green RB_COLOR_CLEAR "
                                                            "(the order inferred; only equal words are sure)", v ^ c.reg(CTX::RB_COLOR_CLEAR_LO));
                    } else if (const u32 g = (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf; g == 2 || g == 3 || g == 0xc) {
                        // 2:10:10:10: red, green and blue (bits 0-9, 10-19, 20-29) 7e3, or unsigned
                        // normalised (2); alpha 2 bits.
                        for (u32 i = 0; i < 3; ++i)
                            clears[count].clearValue.color.float32[i] =
                                g == 2 ? static_cast<float>((v >> (10 * i)) & 0x3ff) / 1023.0f : from_7e3((v >> (10 * i)) & 0x3ff);
                        clears[count].clearValue.color.float32[3] = static_cast<float>(v >> 30) / 3.0f;
                    } else if (const u32 g16 = (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf; g16 == 4 || g16 == 6) {
                        // 16:16 (32 bits): red bits 0-15, green 16-31; half floats, or fixed point
                        // over -32 to 32 (inferred from the 64-bit targets' order).
                        for (u32 i = 0; i < 2; ++i) {
                            const u16 h = static_cast<u16>(v >> (16 * i));
                            clears[count].clearValue.color.float32[i] = g16 == 4 ? std::max(-1.0f, static_cast<i16>(h) / 32767.0f) * 32.0f : half_to_float(h);
                        }
                        clears[count].clearValue.color.float32[2] = clears[count].clearValue.color.float32[3] = 0.0f;
                        report_unmodelled("xenos renderer", "a 16:16 target's clear: red bits 0-15, green 16-31 of RB_COLOR_CLEAR (inferred)");
                    } else if (t->img.format == VK_FORMAT_R16G16B16A16_SFLOAT || t->img.format == VK_FORMAT_R32G32B32A32_SFLOAT) {
                        // 64 bits: RB_COLOR_CLEAR_LO red (bits 0-15) and green, RB_COLOR_CLEAR blue and
                        // alpha; half floats, or fixed point over -32 to 32.
                        const u64 v64 = u64{v} << 32 | c.reg(CTX::RB_COLOR_CLEAR_LO);
                        const bool fixed = ((c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf) == 5;
                        for (u32 i = 0; i < 4; ++i) {
                            const u16 h = static_cast<u16>(v64 >> (16 * i));
                            clears[count].clearValue.color.float32[i] = fixed ? std::max(-1.0f, static_cast<i16>(h) / 32767.0f) * 32.0f : half_to_float(h);
                        }
                        report_unmodelled("xenos renderer", "a 64-bit target's clear: red and green from RB_COLOR_CLEAR_LO, blue and alpha from "
                                                            "RB_COLOR_CLEAR (the halves' order a guess; only equal halves are sure)", v ^ c.reg(CTX::RB_COLOR_CLEAR_LO));
                    } else
                        for (u32 i = 0; i < 4; ++i) clears[count].clearValue.color.float32[i] = static_cast<float>((v >> (8 * i)) & 0xff) / 255.0f;
                    ++count;
                }
                if (c.clear_depth) {
                    const u32 v = c.reg(CTX::RB_DEPTH_CLEAR);
                    clears[count].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
                    // D24FS8 (RB_DEPTH_INFO bit 16): bits 8-31 a 20e4 float.
                    const float d = ((c.reg(CTX::RB_DEPTH_INFO) >> 16) & 1) ? std::min(1.0f, from_20e4(v >> 8))
                                                                             : static_cast<float>(v >> 8) / 16777215.0f;
                    clears[count].clearValue.depthStencil = {d, v & 0xff};
                    ++count;
                }
                const VkClearRect rect{{{static_cast<i32>(c.rect_x), static_cast<i32>(c.rect_y)},
                                        {std::min(c.rect_w, extent.width - std::min(c.rect_x, extent.width)),
                                         std::min(c.rect_h, extent.height - std::min(c.rect_y, extent.height))}},
                                       0, 1};
                if (rect.rect.extent.width && rect.rect.extent.height) vkCmdClearAttachments(cb, count, clears, 1, &rect);
                vkCmdEndRenderPass(cb);
                phase(PHASE_OTHER);
            }
            continue;
        }

        // A draw.
        // The kept vertex buffers it brings the bytes of (vertex_keys with a copy): made once, first,
        // whether or not it is drawn (a later command names them without their bytes).
        std::array<u8, 96> streams;
        u32 stream_count = 0;
        for (u32 w = 0; w < 3; ++w)
            for (u32 left = c.vertex_slots[w]; left; left &= left - 1) streams[stream_count++] = static_cast<u8>(32 * w + static_cast<u32>(std::countr_zero(left)));
        for (u32 s = 0; s < stream_count; ++s) {
            const u32 slot = streams[s];
            const u64 key = c.vertex_keys[slot];
            const i32 m = c.vertices[slot];
            if (!key || m < 0 || kept_buffers.find(key)) continue;
            const auto &bytes = c.memory[static_cast<size_t>(m)].bytes;
            kept_buffer k;
            k.bytes = static_cast<u32>(bytes.size() & ~size_t{3});
            if (!make_slice(std::max<u32>(k.bytes, 4), k) && !make_buffer(std::max<VkDeviceSize>(k.bytes, 4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, k.b))
                return fail("xenos renderer: a kept vertex buffer could not be made");
            std::memcpy(k.b.mapped, bytes.data(), k.bytes);
            vmaFlushAllocation(vk->allocator, k.b.allocation, k.offset, k.arena >= 0 ? VkDeviceSize{k.bytes} : VK_WHOLE_SIZE);
            kept_buffers.put(key, std::move(k));
            ++kept_made;
        }
        // And the kept indices it brings the bytes of (index_key with a copy), as early: a draw left out below (its
        // pipeline not built yet) must still leave them for the draws that name them after. A draw's own buffer of
        // them, converted each time, had been ~170,000 buffers a second in Red Dead Redemption's town.
        if (c.index_key && c.indices >= 0 && !kept_index_buffers.find(c.index_key)) {
            kept_buffer k;
            k.bytes = (c.initiator >> 16) * 4;
            if (!make_buffer(std::max<VkDeviceSize>(k.bytes, 4), VK_BUFFER_USAGE_INDEX_BUFFER_BIT, k.b))
                return fail("xenos renderer: a kept index buffer could not be made");
            converted_indices(c, static_cast<u32 *>(k.b.mapped));
            vmaFlushAllocation(vk->allocator, k.b.allocation, 0, VK_WHOLE_SIZE);
            kept_index_buffers.put(c.index_key, std::move(k));
            ++index_made;
        }
        // Its shaders, its pipeline: one not built yet (async_pipelines) queued, the draw left out.
        u32 interpolators, param_gen;
        draw_inputs(c, interpolators, param_gen);
        pipeline_async = true;
        pipeline_not_ready = false;
        leaving_out = !may_leave.empty() && may_leave[n];
        open_given = mixed_given = whole_given = false; // (pipeline() says so of what it gives; not of `ahead`'s)
        bool rounds = depth_rounds(c, zt);
        VkPipeline own_pipeline = interp_mode == 2 ? VK_NULL_HANDLE : ahead[n] && !rounds ? ahead[n] : pipeline(c, interpolators, param_gen, error, nullptr, rounds);
        pipeline_async = false;
        // Not built yet (or XBOX360_SHADER_INTERP=all): drawn by the shader interpreter where it can
        // run the draw's shaders, its own pipeline still being built for the next time.
        bool interpreted = false, interp_kills = true, waited_linked = false;
        u32 interp_steps_of[4]{}, interp_weights[2]{};
        if (!own_pipeline && (pipeline_not_ready || interp_mode == 2) && interp_mode &&
            interp_program(*c.vs, interp_steps_of[0], interp_steps_of[1], interp_weights[0], c.loops.data()) &&
            interp_program(*c.ps, interp_steps_of[2], interp_steps_of[3], interp_weights[1], c.loops.data())) {
            // Its state's pipeline built here when the compile threads do not have it yet, the draw
            // drawn by it, not left out (XBOX360_INTERP_LEAVE_OUT=1: left out while they build it, as
            // before). A boot with an empty pack (a game's first) left the boot animation's first
            // draws out, both their own pipelines and the interpreter's still compiling, and half a
            // second later it declared the GPU hung and halted every processor (Deus Ex, about one
            // boot in 8-16 of fresh packs). The interpreter's states are few (by colour format,
            // blend, write mask and sample count): ~110 ms each the first time, ~1 ms after (Metal's
            // own cache).
            static const bool leave_out = INTERP_BUILT_AHEAD || test_env("XBOX360_INTERP_LEAVE_OUT") != nullptr;
            bool interp_waiting = false;
            own_pipeline = interp_pipeline(c, interp_kills, error, nullptr, (interp_mode == 2 || !leave_out) ? nullptr : &interp_waiting, rounds);
            if (!own_pipeline && !interp_waiting) return fail(error.c_str());
            interpreted = own_pipeline != VK_NULL_HANDLE;
            if (interpreted) {
                if (pixels_idle(interp_state, c)) interp_weights[1] = 0; // (none of its pixel steps run)
                // Its cost at most (INTERP_BOUND): the window scissor no wider than the surface, nor more than the
                // EDRAM's 2,621,440 samples.
                const u32 tl = c.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), br = c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR);
                const u64 across = std::min<u64>((br & 0x7fff) > (tl & 0x7fff) ? (br & 0x7fff) - (tl & 0x7fff) : 0, c.reg(CTX::RB_SURFACE_INFO) & 0x3fff);
                const u64 down = ((br >> 16) & 0x7fff) > ((tl >> 16) & 0x7fff) ? ((br >> 16) & 0x7fff) - ((tl >> 16) & 0x7fff) : 0;
                const u64 cost = (std::min<u64>(across * down, 2621440) * interp_weights[1] * INTERP_SHARE[1][interp_state_sizes[1]] +
                                  u64{c.initiator >> 16} * interp_weights[0] * INTERP_SHARE[0][interp_state_sizes[0]]) / 32;
                const u32 depth_control = c.reg(CTX::RB_DEPTHCONTROL); // (bit 1: tested, 2: written)
                const u32 fewest = !(depth_control & 2) ? INTERP_PASS_VERTICES : !(depth_control & 4) ? INTERP_VOLUME_VERTICES : INTERP_OBJECT_VERTICES;
                const bool object = fast_linking && (c.initiator & 0x3f) != 8 && (c.initiator >> 16) > fewest && !objects_wait;
                static const u64 bound = [] {
                    const char *e = test_env("XBOX360_INTERP_BOUND");
                    return e ? std::strtoull(e, nullptr, 0) : INTERP_BOUND;
                }();
                if (leaving_out && interp_cost + cost > INTERP_BOUND_UNREADY) {
                    // (Its own pipeline is queued already: pipeline() above.)
                    interpreted = false;
                    own_pipeline = VK_NULL_HANDLE;
                    pipeline_not_ready = true;
                } else if (const VkPipeline linked_now = !object && fast_linking && interp_mode == 1 && interp_cost_quads + cost > INTERP_BATCH_LINKED
                                                             ? linked_waited(c, interpolators, param_gen, nullptr, rounds, std::max<u64>(cost * INTERP_UNIT_NS, 1))
                                                             : VK_NULL_HANDLE) {
                    interpreted = false;
                    own_pipeline = linked_now;
                    waited_linked = true;
                } else if (bound && cost > 4 * bound * (object ? INTERP_OBJECT_PART : 1)) {
                    // Alone four times the bound: not the interpreter's. Its own pipeline is built here, or waited for where a
                    // compile thread has begun it.
                    const auto from = std::chrono::steady_clock::now();
                    interpreted = false;
                    own_pipeline = general_waited(c, interpolators, param_gen, rounds);
                    if (!own_pipeline) own_pipeline = pipeline(c, interpolators, param_gen, error, nullptr, rounds);
                    if (!own_pipeline) return fail(error.c_str());
                    ++job_now.costly;
                    if (++interp_costly <= 20) {
                        char stamp[16];
                        wall_stamp(stamp);
                        const u32 surface = c.reg(CTX::RB_SURFACE_INFO), colour = c.reg(CTX::color_info(0));
                        std::fprintf(stderr, "[xenos] %s a draw too costly for the shader interpreter (%llu, the bound %llu) waited %.1f ms for its own pipeline "
                                     "(pixel shader %016llx of %u steps over %llux%llu, %u vertices; surface pitch %u, MSAA %u, colour targets %x, the first's "
                                     "format %u at tile %u, depth at %u)\n",
                                     stamp, static_cast<unsigned long long>(cost), static_cast<unsigned long long>(bound),
                                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count(),
                                     static_cast<unsigned long long>(c.ps->hash), interp_steps_of[3], static_cast<unsigned long long>(across),
                                     static_cast<unsigned long long>(down), c.initiator >> 16, surface & 0x3fff, (surface >> 16) & 3, c.color_targets(),
                                     (colour >> 16) & 0xf, colour & 0xfff, c.reg(CTX::RB_DEPTH_INFO) & 0xfff);
                    }
                } else {
                    ++interp_draws;
                    ++job_now.interpreted, job_now.cost += cost;
                    if (pack && !fast_linking) {
                        const recipe own = recipe_of(c, interpolators, param_gen, nullptr, rounds);
                        const u64 likely = interp_estimate(c, !pixels_idle(own, c));
                        batch_interpreted[(general_for(own, c) ? general_at(own) : own).key()] += likely;
                    }
                    if (times.each) was_interpreted.resize(std::max(was_interpreted.size(), n + 1)), was_interpreted[n] = 1;
                    // Over the bound with those before it: they are submitted, and this draw is the first of a further part.
                    if (bound && interp_cost && interp_cost + cost > bound) {
                        if (current) {
                            vkCmdEndRenderPass(cb);
                            current = VK_NULL_HANDLE;
                            phase(PHASE_OTHER);
                            ++times.pass_ends[5];
                        }
                        vkEndCommandBuffer(cb);
                        helpers_finish(); // the textures' texels, all in their staging buffers
                        static const bool paced = !test_env("XBOX360_INTERP_PACED") || test_env("XBOX360_INTERP_PACED")[0] != '0';
                        const u32 mine = parts & 1;
                        if (paced) part_done(mine); // (an earlier batch's)
                        if (!submit(cb, paced ? part_fences[mine] : VK_NULL_HANDLE, error)) {
                            release();
                            for (auto &r : resolves) free_buffer(r.readback), free_buffer(r.stencil), free_buffer(r.encoded);
                            return false;
                        }
                        part_fence_used[mine] = paced, part_handed[mine] = handed;
                        // The GPU is let come to the last but one part before more is recorded (part_fences). (And every further
                        // command buffer used: the GPU done with them, then the first again.)
                        if (paced) part_done(mine ^ 1);
                        else if (parts && parts % in_flight::MORE == 0) queue_idle();
                        cb = begin_batch(slot, 1 + parts % in_flight::MORE);
                        ++parts;
                        phase_cb = stamp.cb = cb;
                        interp_cost = 0;
                        ++interp_parts;
                        ++job_now.parts;
                    }
                    interp_cost += cost, interp_cost_all += cost;
                    if (!object) interp_cost_quads += cost;
                }
            }
        }
        if (!own_pipeline && interp_mode == 2 && !pipeline_not_ready) own_pipeline = pipeline(c, interpolators, param_gen, error, nullptr, rounds);
        if (!own_pipeline && pipeline_not_ready && left_wait_ms && !leaving_out) own_pipeline = pipeline_waited(c, interpolators, param_gen, nullptr, left_wait_ms, rounds);
        if (!own_pipeline && pipeline_not_ready) {
            ++draws_left_out;
            ++job_now.left_out;
            // Inside an occlusion query, the draw left out is counted visible (1,000 samples, as one
            // past the pool's queries): it had added none, so the game read its object hidden and
            // left it undrawn (Unreal Engine 3's culling: Mass Effect's Normandy walk drawn as space
            // and a floor panel or two while its pipelines were built).
            if (c.count && slot.samples) slot.zpd.push_back({true, ~0u, 0, 0, 1000});
            if (left_out_lines < 200) {
                ++left_out_lines;
                char stamp[16];
                wall_stamp(stamp);
                std::fprintf(stderr, "[xenos] %s a draw left out: its pipeline is being built (%llu left out so far)\n", stamp,
                             static_cast<unsigned long long>(draws_left_out));
            }
            continue;
        }
        if (!own_pipeline) return fail("xenos renderer: a draw's shaders or pipeline");

        // Its vertex buffers (the kept ones it brings were made above, before its pipeline); where every
        // stream it reads is in one kept buffer, that buffer bound as it is (the common case: no copy at
        // all); else its streams one after another in a buffer of its own.
        std::array<u32, 96> vertex_base{};
        u64 one_key = 0;
        bool one_kept = true, any_stream = false;
        for (u32 s = 0; s < stream_count && one_kept; ++s) {
            const u32 slot = streams[s];
            if (c.vertices[slot] < 0 && !c.vertex_keys[slot]) continue;
            any_stream = true;
            const u64 key = c.vertex_keys[slot];
            if (!key || (one_key && key != one_key)) one_kept = false;
            else one_key = key;
        }
        buffer vertices = dummy_vertices, constants;
        const kept_buffer *const kept_one = one_kept && any_stream ? kept_buffers.find(one_key) : nullptr;
        if (const auto g = gathered_draws.find(n); g != gathered_draws.end()) {
            vertices = g->second.vertices;
            vertex_base = g->second.base;
        } else if (kept_one) {
            vertices = kept_one->b;
            // (Its place in its arena: 0 for a buffer of its own.)
            const u32 at = kept_one->offset / 4;
            for (u32 s = 0; s < stream_count; ++s)
                if (const u32 slot = streams[s]; c.vertex_keys[slot]) vertex_base[slot] = at - c.vertex_skip[slot];
            ++kept_binds;
        } else if (any_stream) {
            // Each stream's bytes: its copy, or a kept buffer's (which the batch's earlier commands made).
            struct source {
                const u8 *bytes;
                size_t size;
                u32 placed;
                kept_buffer *kept{};
                u32 offset{}; // in the arena
            };
            std::vector<std::pair<std::pair<i32, u64>, source>> sources;
            u32 words = 0;
            for (u32 s = 0; s < stream_count; ++s) {
                const u32 slot = streams[s];
                const i32 m = c.vertices[slot];
                const u64 key = c.vertex_keys[slot];
                if (m < 0 && !key) continue;
                const std::pair<i32, u64> id{m >= 0 ? m : -1, m >= 0 ? 0 : key};
                auto it = std::find_if(sources.begin(), sources.end(), [&](const auto &e) { return e.first == id; });
                if (it == sources.end()) {
                    source src{};
                    if (m >= 0) {
                        src.bytes = c.memory[static_cast<size_t>(m)].bytes.data();
                        src.size = c.memory[static_cast<size_t>(m)].bytes.size() & ~size_t{3};
                    } else if (kept_buffer *const k = kept_buffers.find(key)) {
                        src.bytes = static_cast<const u8 *>(k->b.mapped);
                        src.size = k->bytes;
                        src.kept = k;
                    } else {
                        // The command processor counts it held and this cache lacks it: never expected.
                        if (kept_missing++ < 8)
                            std::fprintf(stderr, "xenos renderer: a draw named kept vertex buffer %016llx, which the renderer lacks: drawn from zeros\n",
                                         static_cast<unsigned long long>(key));
                        src.bytes = nullptr;
                        src.size = std::max<size_t>(4, size_t{c.vertex_bytes[slot]} & ~size_t{3});
                    }
                    src.placed = words;
                    words += static_cast<u32>(src.size / 4);
                    sources.push_back({id, src});
                    it = sources.end() - 1;
                }
                // Moved back by the words the capture left out: the shader's word addresses wrap.
                vertex_base[slot] = it->second.placed - c.vertex_skip[slot];
            }
            // Read where they are, all in one arena: the one that holds the most of them, a kept buffer it lacks put there too, to
            // stay; bytes of the draw's own in a slice let go with the batch. Only where no arena has the room are they copied
            // into a buffer for the draw. (Every draw over two kept buffers had been: 92 GB of vertices in Rise of the Tomb
            // Raider's first ten minutes, a sixth of this thread's time.) XBOX360_ARENA_DRAWS=0 (a test switch): so still.
            static const bool arena_draws = !(test_env("XBOX360_ARENA_DRAWS") && test_env("XBOX360_ARENA_DRAWS")[0] == '0');
            i32 bound_arena = -1;
            if (arena_draws && words && !vertex_arenas.empty()) {
                const u32 arenas = static_cast<u32>(std::min<size_t>(vertex_arenas.size(), 32));
                std::array<u64, 32> holds{};
                for (const auto &[id, src] : sources)
                    if (src.kept) {
                        if (src.kept->arena >= 0 && src.kept->arena < 32) holds[static_cast<u32>(src.kept->arena)] += src.size;
                        for (const auto &o : src.kept->also)
                            if (o.arena < 32) holds[o.arena] += src.size;
                    }
                std::array<u32, 32> order;
                for (u32 a = 0; a < arenas; ++a) order[a] = arenas - 1 - a;
                std::stable_sort(order.begin(), order.begin() + arenas, [&](u32 a, u32 b) { return holds[a] > holds[b]; });
                for (u32 n_arena = 0; n_arena < arenas && bound_arena < 0; ++n_arena) {
                    const u32 a = order[n_arena];
                    const buffer &arena = vertex_arenas[a].b;
                    bool all = true;
                    for (auto &[id, src] : sources) {
                        if (src.kept) {
                            if (src.kept->arena == static_cast<i32>(a)) {
                                src.offset = src.kept->offset;
                                continue;
                            }
                            if (const auto o = std::ranges::find(src.kept->also, a, &kept_buffer::place::arena); o != src.kept->also.end()) {
                                src.offset = o->offset;
                                continue;
                            }
                        }
                        VmaVirtualAllocation slice{};
                        if (!slice_in(a, static_cast<u32>(src.size), src.offset, slice)) {
                            all = false;
                            break;
                        }
                        u8 *const to = static_cast<u8 *>(arena.mapped) + src.offset;
                        if (src.bytes) std::memcpy(to, src.bytes, src.size);
                        else std::memset(to, 0, src.size);
                        vmaFlushAllocation(vk->allocator, arena.allocation, src.offset, src.size);
                        if (src.kept) src.kept->also.push_back({a, src.offset, slice}), ++kept_again;
                        else made.slices.emplace_back(a, slice);
                    }
                    if (all) bound_arena = static_cast<i32>(a);
                }
            }
            if (bound_arena >= 0) {
                vertices = vertex_arenas[static_cast<u32>(bound_arena)].b;
                for (u32 s = 0; s < stream_count; ++s) {
                    const u32 slot = streams[s];
                    const i32 m = c.vertices[slot];
                    const u64 key = c.vertex_keys[slot];
                    if (m < 0 && !key) continue;
                    const std::pair<i32, u64> id{m >= 0 ? m : -1, m >= 0 ? 0 : key};
                    const auto it = std::find_if(sources.begin(), sources.end(), [&](const auto &e) { return e.first == id; });
                    vertex_base[slot] = it->second.offset / 4 - c.vertex_skip[slot];
                }
                ++kept_spread;
            } else if (words) {
                if (!make_buffer(VkDeviceSize{words} * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, vertices))
                    return fail("xenos renderer: a draw's vertex buffer could not be made");
                made.buffers.push_back(vertices);
                for (const auto &[id, src] : sources) {
                    u8 *to = static_cast<u8 *>(vertices.mapped) + 4 * size_t{src.placed};
                    if (src.bytes) std::memcpy(to, src.bytes, src.size);
                    else std::memset(to, 0, src.size);
                }
                vmaFlushAllocation(vk->allocator, vertices.allocation, 0, VK_WHOLE_SIZE);
            }
            if (bound_arena < 0) ++kept_gathered;
        }
        VkDeviceSize constants_at = 0;
        if (const auto b = laid_blocks.find(n); b != laid_blocks.end()) {
            constants = b->second.blocks;
            constants_at = b->second.at;
        } else {
            if (chunk_used == chunk_blocks) {
                if (!make_buffer(VkDeviceSize{BLOCK_STRIDE} * chunk_blocks, WRITTEN_ONCE, constants_chunk))
                    return fail("xenos renderer: a buffer of draws' constants could not be made");
                made.buffers.push_back(constants_chunk);
                chunk_used = 0;
            }
            constants = constants_chunk;
            constants_at = VkDeviceSize{BLOCK_STRIDE} * chunk_used++;
        }
        auto *k = static_cast<u8 *>(constants.mapped) + constants_at;
        // By the thread that makes the batch's commands, where the batch is kept for it.
        if (recorder && recorder->recording() && batch_owner.get() == &commands) {
            if (kept_for_batch.empty()) kept_for_batch.push_back(batch_owner);
            const u32 *base = recorder->keep(vertex_base.data(), vertex_base.size()), *binding = recorder->keep(textures[n].binding.data(), 32);
            const X::render_command *const soon = n + 2 < commands.size() ? &commands[n + 2] : nullptr, *const later = n + 5 < commands.size() ? &commands[n + 5] : nullptr;
            recorder->put([k, base, binding, from = &c, soon, later, gamma = gamma_as_linear, nudged = nudged_reads, layouts = open_layouts, allocator = vk->allocator, allocation = constants.allocation, constants_at](VkCommandBuffer) {
                if (later) later->ahead_of_block();
                if (soon) soon->ahead_constants();
                write_constants(k, *from, base, binding, gamma, nudged, layouts);
                vmaFlushAllocation(allocator, allocation, constants_at, CONSTANT_BYTES);
            });
        } else {
            write_constants(k, c, vertex_base.data(), textures[n].binding.data(), gamma_as_linear, nudged_reads, open_layouts);
            vmaFlushAllocation(vk->allocator, constants.allocation, constants_at, CONSTANT_BYTES);
        }

        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = slot.pool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &set_layout;
        VkDescriptorSet sets[2]{};
        const u32 constants_offset = static_cast<u32>(constants_at);
        const u64 set_key = (reinterpret_cast<u64>(vertices.handle) * 0x9e3779b97f4a7c15ull) ^ reinterpret_cast<u64>(constants.handle);
        const auto known = draw_sets.find(set_key);
        const bool set_known = known != draw_sets.end() && known->second.vertices == vertices.handle && known->second.constants == constants.handle;
        if (set_known) sets[0] = known->second.set, ++draw_sets_reused;
        else if (vkAllocateDescriptorSets(device, &dai, &sets[0]) != VK_SUCCESS) return fail("xenos renderer: a draw's descriptor set");
        else draw_sets[set_key] = {vertices.handle, constants.handle, sets[0]}, ++draw_sets_made;
        const VkDescriptorBufferInfo vertex_info{vertices.handle, 0, VK_WHOLE_SIZE}, constant_info{constants.handle, 0, CONSTANT_BYTES};
        VkWriteDescriptorSet writes[3]{};
        for (auto &w : writes) {
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = sets[0];
        }
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[0].pBufferInfo = &vertex_info;
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
        writes[1].pBufferInfo = &constant_info;
        u32 write_count = 2;
        auto &images = textures[n].images;
        const u32 images_used = textures[n].used;
        const auto same = [&images, images_used](const texture_set &of) {
            const auto &held = of.images;
            if (of.used != images_used) return false;
            for (u32 i = 0; i < images_used; ++i)
                if (held[i].sampler != images[i].sampler || held[i].imageView != images[i].imageView ||
                    held[i].imageLayout != images[i].imageLayout)
                    return false;
            return true;
        };
        const u64 images_hash = images_key(images, images_used);
        if (const auto at = texture_set_at.find(images_hash); at != texture_set_at.end() && same(texture_sets[at->second]))
            sets[1] = texture_sets[at->second].set;
        if (!sets[1]) {
            dai.pSetLayouts = &texture_set_layout;
            if (vkAllocateDescriptorSets(device, &dai, &sets[1]) != VK_SUCCESS)
                return fail("xenos renderer: a draw's texture descriptor set");
            texture_set_at[images_hash] = texture_sets.size();
            // (The bindings none of its textures takes: black.)
            std::fill(images.begin() + images_used, images.end(), VkDescriptorImageInfo{dummy_sampler, dummy_texture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
            texture_sets.push_back({images, images_used, sets[1]});
            writes[2].dstSet = sets[1];
            writes[2].dstBinding = 0;
            writes[2].descriptorCount = texture_bindings;
            writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[2].pImageInfo = images.data();
            write_count = 3;
        }
        // A known set's two writes left out: the texture set's alone where it is new.
        if (const u32 skip = set_known ? 2u : 0u; write_count > skip) vkUpdateDescriptorSets(device, write_count - skip, writes + skip, 0, nullptr);

        {
            // The pixels it may write (the window scissor, moved by the window offset unless its bit
            // 31 says not), brought up to date from the targets that last wrote those tiles of EDRAM.
            const u32 off = c.reg(CTX::PA_SC_WINDOW_OFFSET), tl = c.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), br = c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR);
            const i32 ox = (tl >> 31) ? 0 : signed15(off), oy = (tl >> 31) ? 0 : signed15(off >> 16);
            const i32 sx0 = static_cast<i32>(tl & 0x7fff) + ox, sy0 = static_cast<i32>((tl >> 16) & 0x7fff) + oy;
            i32 sx1 = static_cast<i32>(br & 0x7fff) + ox, sy1 = static_cast<i32>((br >> 16) & 0x7fff) + oy;
            // A screen-space draw's own extent where the CP found it (render_command::extent_x1).
            if (c.extent_x1 && (extent_use() & 2)) sx1 = std::min(sx1, static_cast<i32>(c.extent_x1)), sy1 = std::min(sy1, static_cast<i32>(c.extent_y1));
            const auto end_pass = [&] {
                if (current) {
                    vkCmdEndRenderPass(cb);
                    current = VK_NULL_HANDLE;
                    phase(PHASE_OTHER);
                    ++times.pass_ends[2];
                }
            };
            // The pixels a single rectangle reaches, where it reaches none outside its cover (render_command::cover_exact): only
            // their tiles are readied for it, not all the scissor's (a strip 8 rows tall drawn into a 640x368 target had every
            // tile of the target carried over from the one that wrote them last). XBOX360_COVER_BOUND=0: the scissor's.
            static const bool bound_off = test_env("XBOX360_COVER_BOUND") && test_env("XBOX360_COVER_BOUND")[0] == '0';
            const bool bounded = !bound_off && c.cover_exact && c.cover_x1 > c.cover_x0 && c.cover_y1 > c.cover_y0;
            const i32 rx0 = bounded ? std::max(sx0, c.cover_x0) : sx0, ry0 = bounded ? std::max(sy0, c.cover_y0) : sy0;
            const i32 rx1 = bounded ? std::min(sx1, c.cover_x1) : sx1, ry1 = bounded ? std::min(sy1, c.cover_y1) : sy1;
            // What it writes over whole: a screen-space rectangle (render_command::cover_x0: Direct3D's clears) whose every
            // pixel passes, and no colour blended or masked; its tiles' old bytes are brought from no other target.
            // XBOX360_COVERED=0: brought, as before 2026-12-16.
            static const bool covered_off = test_env("XBOX360_COVERED") && test_env("XBOX360_COVERED")[0] == '0';
            const u32 dc = c.reg(CTX::RB_DEPTHCONTROL), colorcontrol = c.reg(CTX::RB_COLORCONTROL), mode = c.reg(CTX::RB_MODECONTROL) & 7;
            const bool z_passes = !(dc & 2) || ((dc >> 4) & 7) == 7, stencil_passes = !(dc & 1) || (!(dc & 0x80) && ((dc >> 8) & 7) == 7);
            // A rectangle that can change nothing is left out. Grand Theft Auto IV draws such ones, their depth test never passing, through
            // the 4x view of its depth, which was carried over into that view for them and back after.
            // XBOX360_NOTHING=0 (a test's): drawn.
            static const bool nothing_off = test_env("XBOX360_NOTHING") && test_env("XBOX360_NOTHING")[0] == '0';
            if (c.cover_x1 > c.cover_x0 && !c.dump && !nothing_off &&
                X::changes_nothing(dc, mode, c.reg(CTX::RB_COLOR_MASK), c.count, c.ps && c.ps->program.memory_export)) {
                ++nothing_draws;
                continue;
            }
            for (u32 left = c.color_targets(); left; left &= left - 1) {
                const u32 i = static_cast<u32>(std::countr_zero(left));
                if (target *const to = ts[i]; to && (to->format == 3 || to->format == 0xc) && below_zero(c.reg(CTX::blend_control(i)))) {
                    const bool none = !to->below_x1;
                    to->below_x0 = none ? rx0 : std::min(to->below_x0, rx0), to->below_y0 = none ? ry0 : std::min(to->below_y0, ry0);
                    to->below_x1 = std::max(to->below_x1, rx1), to->below_y1 = std::max(to->below_y1, ry1);
                }
            }
            const bool every_pixel = !covered_off && c.cover_x1 > c.cover_x0 && z_passes && stencil_passes && !(c.reg(CTX::PA_SU_SC_MODE_CNTL) & 3) &&
                                     ((c.reg(CTX::PA_CL_CLIP_CNTL) >> 16 & 1) || vk->depth_clamp) && !(c.ps && mode != 5 && c.ps->kills) && !(colorcontrol & 0x18) &&
                                     !interpreted;
            const pixel_rect covered = every_pixel ? pixel_rect{std::max(c.cover_x0, sx0), std::max(c.cover_y0, sy0), std::min(c.cover_x1, sx1), std::min(c.cover_y1, sy1)}
                                                   : pixel_rect{};
            // A clear of whole tiles is not drawn: they hold its value (edram_fills) until a target uses them. (Direct3D clears
            // through a 4x multisampled view of half the size, four samples a pixel: drawn there, then carried over sample by
            // sample into the target the game goes on with. In Rise of the Tomb Raider ~19 a picture, an eighth of the GPU's
            // time; and a depth target drawn whole that way is not one the GPU knows as cleared: it compared every pixel's depth
            // after, where it skips blocks of them at once.) XBOX360_FILLS=0 (a test switch): drawn.
            // Not the depth of a multisampled target in the 20e4 format: cleared so it is held compressed, and AMD's Vega gives such
            // depths back a last bit apart, not the same ones each run, which that format's steps are fine enough to show where two
            // surfaces all but meet (Red Dead Redemption's town, 2x). Known by the next draw there that is no clear, or by
            // one before.
            static const bool fills_on = !(test_env("XBOX360_FILLS") && test_env("XBOX360_FILLS")[0] == '0') && !test_env("XBOX360_DUMP");
            const u32 z_op = (dc >> 14) & 7;
            zt->drawn |= !c.flat;
            if (zt->words() && (dc & 6) == 6 && (c.flat & X::render_command::FLAT_DEPTH)) words_cleared(*zt, covered.x0, covered.y0, covered.x1, covered.y1);
            const bool writes_z = (dc & 6) == 6, stencils = dc & 1,
                       z_fills = writes_z && stencils && (z_op == 1 || z_op == 2) && ((c.reg(CTX::RB_STENCILREFMASK) >> 16) & 0xff) == 0xff && (c.flat & X::render_command::FLAT_DEPTH);
            // XBOX360_FILL_LOG=n (a debugging aid): the first n single rectangles drawn all the same, with what they are.
            static long fill_log = test_env("XBOX360_FILL_LOG") ? std::atol(test_env("XBOX360_FILL_LOG")) : 0;
            const auto drawn = [&](const char *how) {
                if (fill_log <= 0 || c.cover_x1 <= c.cover_x0) return;
                --fill_log;
                std::fprintf(stderr, "[xenos fill] drawn (%s): flat %u every pixel %d rect %d,%d-%d,%d depth control %08x stencil %08x z %g base %u pitch %u msaa %u format %u; colour mask "
                                     "%08x mode %u format %u base %u pitch %u %g %g %g %g blend %08x; ps %016llx vs %016llx\n",
                             how, c.flat, every_pixel, c.cover_x0, c.cover_y0, c.cover_x1, c.cover_y1, dc, c.reg(CTX::RB_STENCILREFMASK), c.flat_z, zt->base, zt->pitch, zt->msaa,
                             (c.reg(CTX::RB_DEPTH_INFO) >> 16) & 1, c.reg(CTX::RB_COLOR_MASK), mode, ts[0] ? ts[0]->format : 99, ts[0] ? ts[0]->base : 0, ts[0] ? ts[0]->pitch : 0,
                             c.flat_color[0], c.flat_color[1], c.flat_color[2], c.flat_color[3], c.reg(CTX::blend_control(0)), static_cast<unsigned long long>(c.ps->hash),
                             static_cast<unsigned long long>(c.vs->hash));
            };
            const auto exact_depth = [&] {
                for (size_t m = n + 1; m < commands.size(); ++m) {
                    const auto &next = commands.note(m);
                    if (!next.draws() || next.flat || (next.depth & 0xfff) != zt->base) continue;
                    return ((next.surface >> 16) & 3) && ((next.depth >> 16) & 1);
                }
                return std::ranges::any_of(targets, [&](const auto &e) {
                    const target &t = e.second;
                    return t.depth && t.drawn && t.depth_format && t.samples != VK_SAMPLE_COUNT_1_BIT && t.base == zt->base;
                });
            };
            // Counted by an occlusion query, a clear still need not be drawn: every sample of its rectangle passes, a number known here.
            // XBOX360_COUNTED_FILLS=0: drawn. 2 (a test's, not with XBOX360_ZPD_ON_GPU=1): drawn, the query's result held against the number.
            static const char counted_fills = test_env("XBOX360_COUNTED_FILLS") ? test_env("XBOX360_COUNTED_FILLS")[0] : '1';
            const u32 fill_samples = !c.count ? 0u
                                              : static_cast<u32>(std::max(std::min(covered.x1, static_cast<i32>(zt->width)) - covered.x0, 0)) *
                                                    static_cast<u32>(std::max(std::min(covered.y1, static_cast<i32>(zt->height)) - covered.y0, 0)) * static_cast<u32>(zt->samples);
            const bool countable = !c.count || (counted_fills == '1' && c.cover_exact);
            const auto count_fill = [&] {
                if (!c.count) return;
                if (slot.samples && fill_samples) slot.zpd.push_back({true, ~0u, 0, 0, fill_samples});
                ++fills_counted;
            };
            // XBOX360_DEPTH_FILLS=0 (a test's): a clear of the depth alone drawn.
            static const bool depth_fills_on = !(test_env("XBOX360_DEPTH_FILLS") && test_env("XBOX360_DEPTH_FILLS")[0] == '0');
            const auto half_fill = [&] { // the depth and stencil a flat one leaves
                edram_fill f;
                f.depth = true, f.z = c.flat_z;
                f.stencil = z_op == 2 ? c.reg(CTX::RB_STENCILREFMASK) & 0xff : 0;
                const u32 d = zt->depth_format ? float_to_20e4(c.flat_z) : static_cast<u32>(std::nearbyint(static_cast<double>(c.flat_z) * 16777215.0));
                f.raw[0] = f.raw[1] = d << 8 | f.stencil;
                return f;
            };
            // The colours a flat one writes, as fills (colours_fill: each target it writes takes one), and their tiles filled.
            std::array<edram_fill, 4> colours;
            u32 colours_written = 0;
            const auto colours_fill = [&] {
                for (u32 i = 0; i < 4; ++i) {
                    const u32 mask = (c.reg(CTX::RB_COLOR_MASK) >> (4 * i)) & 0xf;
                    if (!ts[i] || !mask || mode != 4) continue;
                    const float scale = std::ldexp(1.0f, static_cast<i32>(c.reg(CTX::color_info(i)) << 6) >> 26);
                    std::array<float, 4> v = c.flat_color;
                    for (float &x : v) x *= scale;
                    if (i || mask != 0xf || (c.reg(CTX::blend_control(i)) & 0x1fff1fff) != 0x00010001 || !(c.flat & X::render_command::FLAT_COLOR) ||
                        !whole_tiles(*ts[i], covered) || !colour_fill(ts[i]->format, v, colours[i]))
                        return false;
                    colours_written |= 1u << i;
                }
                return true;
            };
            const auto fill_colours = [&] {
                for (u32 i = 0; i < 4; ++i)
                    if ((colours_written >> i) & 1) fill_tiles(*ts[i], covered, colours[i]);
            };
            samples_known = counted_fills == '2' && c.cover_exact && fills_on && every_pixel && ((c.flat && z_fills) || (!c.cover_transformed && stencils && !writes_z)) ? fill_samples : 0;
            samples_kind = (zt->msaa & 3) | (covered.x0 > c.cover_x0 || covered.y0 > c.cover_y0 || covered.x1 < c.cover_x1 || covered.y1 < c.cover_y1 ? 4u : 0u);
            if (fills_on && c.flat && every_pixel && countable && !c.dump && covered.x1 > covered.x0 && covered.y1 > covered.y0 &&
                (z_fills ? !exact_depth() : !(writes_z || stencils))) {
                if ((!z_fills || whole_tiles(*zt, covered)) && colours_fill()) {
                    fill_colours();
                    if (z_fills) fill_tiles(*zt, covered, half_fill());
                    ++flat_draws;
                    count_fill();
                    continue;
                }
                drawn("part of a tile, or a target's state");
            } else if (fills_on && every_pixel && !c.cover_transformed && countable && !c.dump && covered.x1 > covered.x0 && covered.y1 > covered.y0 && stencils && !writes_z && (z_op == 1 || z_op == 2) &&
                       ((c.reg(CTX::RB_STENCILREFMASK) >> 16) & 0xff) == 0xff && (mode == 5 || !(c.reg(CTX::RB_COLOR_MASK) & 0xffff)) &&
                       fill_half(cb, *zt, covered, VK_IMAGE_ASPECT_STENCIL_BIT, half_fill(), end_pass)) {
                // The stencil alone cleared (between a scene's lights, through that same 4x view: the whole depth had been carried
                // over sample by sample, and back into the scene's target after. Red Dead Redemption's town: 5 ms of a picture.)
                count_fill();
                continue;
            } else if (fills_on && every_pixel && countable && !c.dump && covered.x1 > covered.x0 && covered.y1 > covered.y0 && writes_z && !stencils && (c.flat & X::render_command::FLAT_DEPTH) &&
                       depth_fills_on && !exact_depth() && colours_fill() &&
                       fill_half(cb, *zt, covered, VK_IMAGE_ASPECT_DEPTH_BIT, half_fill(), end_pass)) {
                // The depth, the stencil under it left (Saints Row: Gat out of Hell and IV, each of their shadow maps: a 1040x1040
                // one carried over into the 4x view of half its size and back), and any colour with it (Hydro Thunder Hurricane's
                // shadow maps, a 32-bit float beside the depth, six a picture).
                fill_colours();
                count_fill();
                continue;
            } else drawn("not a clear");
            // A draw that writes no colour to a target (a Z pass) leaves that target's tiles to
            // whoever wrote them last: it may share EDRAM with the depth.
            for (u32 i = 0; i < 4; ++i)
                if (ts[i] && ((c.reg(CTX::RB_COLOR_MASK) >> (4 * i)) & 0xf)) {
                    sync_cause = 5;
                    const bool whole = mode == 4 && ((c.reg(CTX::RB_COLOR_MASK) >> (4 * i)) & 0xf) == 0xf && (c.reg(CTX::blend_control(i)) & 0x1fff1fff) == 0x00010001;
                    edram_sync(cb, *ts[i], rx0, ry0, rx1, ry1, end_pass, whole ? covered : pixel_rect{});
                }
            // So with one that neither tests depth nor stencil (it neither reads nor writes them).
            sync_cause = 6;
            sync_command = &c;
            // (Depth and stencil share their tiles' words: both written, the stencil zeroed or replaced under a whole mask.)
            const u32 zpass = (dc >> 14) & 7;
            const bool depth_whole = (dc & 7) == 7 && (zpass == 1 || zpass == 2) && ((c.reg(CTX::RB_STENCILREFMASK) >> 16) & 0xff) == 0xff;
            if (dc & 3) edram_sync(cb, *zt, rx0, ry0, rx1, ry1, end_pass, depth_whole ? covered : pixel_rect{});
            sync_command = nullptr;
            if (c.dump) {
                // XBOX360_TARGET_DUMP_MRT=k: its k-th colour target instead of the first (a G-buffer's others).
                static const u32 dump_mrt = test_env("XBOX360_TARGET_DUMP_MRT") ? std::atoi(test_env("XBOX360_TARGET_DUMP_MRT")) & 3 : 0;
                dump_targets(cb, slot, c.dump - 1, ts[dump_mrt], zt, end_pass);
                dump_recorded = true;
                if (test_env("XBOX360_SYNC_AFTER_DUMP"))
                    std::fprintf(stderr, "[edram sync] -- draw d%u recorded (depth base %u pitch %u msaa %u)\n", c.dump - 1, zt ? zt->base : 0,
                                 zt ? zt->pitch : 0, zt ? zt->msaa : 0);
            }
        }
        // A draw writing no colour to a target needs it not bound: it stays in the pass open where
        // its depth target and the colour targets it writes are that pass's, and the pass covers it
        // (a light's stencil mark between its draws into two targets; shadow depth between colour
        // targets it does not write).
        const formats own_formats = formats_of(ts);
        // Its viewport, scissor and window transform are its own targets' size either way (so it
        // rasterises as in a pass of its own).
        bool stays = current && current_zt == zt;
        VkExtent2D own{zt->width, zt->height};
        for (u32 i = 0; i < 4; ++i)
            if (ts[i]) {
                own = {std::min(own.width, ts[i]->width), std::min(own.height, ts[i]->height)};
                if ((c.reg(CTX::RB_COLOR_MASK) >> (4 * i)) & 0xf) stays &= current_ts[i] == ts[i];
            }
        stays &= current_extent.width >= own.width && current_extent.height >= own.height;
        if (stays && ts != current_ts) {
            static long stay_log = test_env("XBOX360_PASS_LOG") ? std::atol(test_env("XBOX360_PASS_LOG")) : 0;
            if (stay_log > 0) {
                --stay_log;
                std::fprintf(stderr, "[xenos pass] stays command %zu:", n);
                for (u32 i = 0; i < 4; ++i)
                    if (ts[i] != current_ts[i])
                        std::fprintf(stderr, " c%u %d/%d -> pass %d/%d", i, ts[i] ? static_cast<int>(ts[i]->base) : -1, ts[i] ? static_cast<int>(ts[i]->pitch) : -1,
                                     current_ts[i] ? static_cast<int>(current_ts[i]->base) : -1, current_ts[i] ? static_cast<int>(current_ts[i]->pitch) : -1);
                std::fprintf(stderr, "; colour mask %08x targets %x depth %08x\n", c.reg(CTX::RB_COLOR_MASK), c.color_targets(), c.reg(CTX::RB_DEPTHCONTROL));
            }
        }
        VkExtent2D extent = own;
        VkFramebuffer fb = current;
        if (!stays) {
            fb = framebuffer_for(ts, *zt, extent, error);
            if (!fb) return fail("xenos renderer: a framebuffer");
        }
        if (current != fb) {
            // XBOX360_PASS_LOG=n: the first n passes begun, each's targets (by EDRAM base, pitch,
            // MSAA mode and format), and whether the one before ended for them.
            static long pass_log = test_env("XBOX360_PASS_LOG") ? std::atol(test_env("XBOX360_PASS_LOG")) : 0;
            if (pass_log > 0) {
                --pass_log;
                std::fprintf(stderr, "[xenos pass] %s command %zu:", current ? "after other targets" : "new", n);
                for (u32 i = 0; i < 4; ++i)
                    if (ts[i]) std::fprintf(stderr, " c%u %u/%u/%u/%u", i, ts[i]->base, ts[i]->pitch, ts[i]->msaa, ts[i]->format);
                std::fprintf(stderr, " z %u/%u/%u; colour mask %08x depth %08x\n", zt->base, zt->pitch, zt->msaa, c.reg(CTX::RB_COLOR_MASK),
                             c.reg(CTX::RB_DEPTHCONTROL));
            }
            if (current) {
                vkCmdEndRenderPass(cb);
                phase(PHASE_OTHER);
                ++times.pass_ends[3];
            }
            VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            rbi.renderPass = pass_for(formats_of(ts), t->msaa);
            rbi.framebuffer = fb;
            {
                // Its render area: from the origin to the farthest corner of the scissors of the
                // draws that may share it (those after it to the next command that is not a draw, a
                // texture decode or other depth): a tiled GPU loads and stores the attachments over
                // that alone (MoltenVK sizes Metal's render target to it). The shadow targets are
                // 8192 rows tall, and their passes had loaded and stored every row (~1,700 of ~3,900
                // passes a second at BioShock Infinite's title screen).
                i32 ax = 0, ay = 0;
                for (size_t m = n; m < commands.size(); ++m) {
                    const auto &d = commands.note(m);
                    if (!d.draws() || (m > n && !decodes[m].empty()) || d.depth != note.depth || d.surface != note.surface) break;
                    const u32 dtl = d.scissor_tl, dbr = d.scissor_br, doff = d.offset;
                    const i32 dx = (dtl >> 31) ? 0 : signed15(doff), dy = (dtl >> 31) ? 0 : signed15(doff >> 16);
                    const bool use = extent_use() & 4;
                    ax = std::max(ax, std::min(static_cast<i32>(dbr & 0x7fff) + dx, d.extent_x1 && use ? static_cast<i32>(d.extent_x1) : 1 << 30));
                    ay = std::max(ay, std::min(static_cast<i32>((dbr >> 16) & 0x7fff) + dy, d.extent_y1 && use ? static_cast<i32>(d.extent_y1) : 1 << 30));
                }
                // XBOX360_TALL_LOG=n: the first n passes over targets 4096 rows or more, with what
                // bounds their draws (window and screen scissors, viewport, VTE and clipping).
                static long tall_log = test_env("XBOX360_TALL_LOG") ? std::atol(test_env("XBOX360_TALL_LOG")) : 0;
                if (tall_log > 0 && extent.height >= 4096) {
                    --tall_log;
                    const auto f = [&](u32 r) { return std::bit_cast<float>(c.reg(r)); };
                    std::fprintf(stderr, "[xenos tall] %ux%u area to (%d,%d): window %08x-%08x offset %08x screen %08x-%08x vport x %g+%g y %g+%g vte %08x clip %08x count %u\n",
                                 extent.width, extent.height, ax, ay, c.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR),
                                 c.reg(CTX::PA_SC_WINDOW_OFFSET), c.reg(CTX::PA_SC_SCREEN_SCISSOR_TL), c.reg(CTX::PA_SC_SCREEN_SCISSOR_TL + 1), f(CTX::PA_CL_VPORT_XSCALE), f(CTX::PA_CL_VPORT_XSCALE + 1),
                                 f(CTX::PA_CL_VPORT_XSCALE + 2), f(CTX::PA_CL_VPORT_XSCALE + 3), c.reg(CTX::PA_CL_VTE_CNTL), c.reg(CTX::PA_CL_CLIP_CNTL),
                                 c.initiator >> 16);
                }
                static const bool whole = test_env("XBOX360_WHOLE_PASSES") != nullptr;
                const u32 aw = whole ? extent.width : static_cast<u32>(std::clamp(ax, 1, static_cast<i32>(extent.width)));
                const u32 ah = whole ? extent.height : static_cast<u32>(std::clamp(ay, 1, static_cast<i32>(extent.height)));
                rbi.renderArea = {{0, 0}, {aw, ah}};
            }
            if (phase_pool) {
                u32 formats = (zt->img.format & 0xffu) << 24;
                for (u32 i = 0; i < 3; ++i)
                    if (ts[i]) formats |= (ts[i]->img.format & 0xffu) << (8 * i);
                phase(phase_note{PHASE_PASS, static_cast<u8>(t->samples), static_cast<u16>(extent.width), static_cast<u16>(extent.height), 0, formats});
            }
            vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            {
                const target *all[5] = {ts[0], ts[1], ts[2], ts[3], zt};
                census_pass(2, rbi.renderArea.extent, all, 5);
            }
            ++recording_makeup[2];
            current = fb;
            current_ts = ts;
            current_zt = zt;
            current_extent = extent;
            current_formats = own_formats;
        }
        bool kills_here = interp_kills;
        VkPipeline p = own_pipeline;
        // The first draw after its depth came back from EDRAM's words (edram_sync, just above): its rounding pipeline where that
        // one is at hand; else this once as it is.
        if (!rounds && !interpreted && depth_rounds(c, zt)) {
            pipeline_async = true;
            const bool open = open_given, mixed = mixed_given, whole = whole_given;
            const recipe state = open ? open_state : recipe{};
            if (const VkPipeline q = pipeline(c, interpolators, param_gen, error, nullptr, true)) p = own_pipeline = q, rounds = true;
            else if (open) open_given = true, mixed_given = mixed, whole_given = whole, open_state = state;
            pipeline_async = false;
        } else if (!rounds && interpreted && depth_rounds(c, zt)) {
            bool waiting = false;
            if (const VkPipeline q = interp_pipeline(c, kills_here, error, nullptr, INTERP_BUILT_AHEAD && interp_mode != 2 ? &waiting : nullptr, true)) p = own_pipeline = q, rounds = true;
        }
        rounded_draws += rounds;
        if (const u32 dc = c.reg(CTX::RB_DEPTHCONTROL), test = (dc >> 4) & 7; zt && zt->words() && (dc & 2) && !c.flat) {
            if (test == 2 || test == 5) zt->words_equal_at = batch_number;
            if ((dc & 4) && !rounds) zt->unrounded_at = ++words_clock;
        }
        if (current_formats != own_formats) {
            bool waiting = false;
            if (interpreted) {
                p = interp_pipeline(c, kills_here, error, &current_formats, INTERP_BUILT_AHEAD && interp_mode != 2 ? &waiting : nullptr, rounds);
            } else {
                // For the pass's formats: built by the pack's threads as the draw's own is, the draw left out till
                // then. Built here, the draw waiting, the original Deus Ex's lab once stood 8.5 s on one, and the
                // game, its GPU still, wrote to a register of the GPU's not modelled (+0x3200) and stopped.
                pipeline_async = true;
                p = pipeline(c, interpolators, param_gen, error, &current_formats, rounds);
                pipeline_async = false;
                waiting = pipeline_not_ready;
                // (One that waited for its own halves, above, waits for this pass's too: not left out.)
                if (!p && waiting && waited_linked) p = linked_waited(c, interpolators, param_gen, &current_formats, rounds);
                // The interpreter draws it meanwhile, here too. (It stood its second for this, and was left out all the same.)
                if (!p && waiting && !waited_linked && interp_mode && !leaving_out &&
                    interp_program(*c.vs, interp_steps_of[0], interp_steps_of[1], interp_weights[0], c.loops.data()) &&
                    interp_program(*c.ps, interp_steps_of[2], interp_steps_of[3], interp_weights[1], c.loops.data())) {
                    bool state_waits = false;
                    p = interp_pipeline(c, kills_here, error, &current_formats, INTERP_BUILT_AHEAD ? &state_waits : nullptr, rounds);
                    if (p) {
                        interpreted = true, open_given = mixed_given = whole_given = false;
                        const u64 cost = interp_estimate(c, !pixels_idle(interp_state, c));
                        ++interp_draws, ++job_now.interpreted, job_now.cost += cost, interp_cost += cost, interp_cost_all += cost;
                    }
                }
                if (!p && waiting && left_wait_ms && !leaving_out) p = pipeline_waited(c, interpolators, param_gen, &current_formats, left_wait_ms, rounds);
            }
            if (!p && waiting) {
                ++draws_left_out;
                ++job_now.left_out;
                if (c.count && slot.samples) slot.zpd.push_back({true, ~0u, 0, 0, 1000});
                if (left_out_lines < 200) {
                    ++left_out_lines;
                    char stamp[16];
                    wall_stamp(stamp);
                    std::fprintf(stderr, "[xenos] %s a draw left out: its pipeline for a pass of other targets is being built (%llu left out so far)\n",
                                 stamp, static_cast<unsigned long long>(draws_left_out));
                }
                continue;
            }
        }
        if (!p) return fail("xenos renderer: a draw's pipeline in a pass of other targets");
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        if (open_given && !interpreted) set_state(cb, open_state, !whole_given && vk->dynamic_samples);
        if (interpreted) {
            if (interp_dynamic) set_state(cb, interp_state, false);
            // The interpreter's layout: the draw's two sets, the steps (set 2).
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, interp_layout, 0, 2, sets, 1, &constants_offset);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, interp_layout, 2, 1, &interp_set, 0, nullptr);
        } else if (open_given) {
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, whole_given && !general_mixed ? layout : open_layout(), 0, 2, sets, 1, &constants_offset);
            if (mixed_given) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, interp_layout, 2, 1, &interp_set, 0, nullptr);
        } else {
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 2, sets, 1, &constants_offset);
        }
        if (phase_now.kind == PHASE_PASS) ++phase_now.count;
        // The window transform's inputs (xenos.vert's main).
        const u32 offset = c.reg(CTX::PA_SC_WINDOW_OFFSET);
        const float wx = static_cast<float>(signed15(offset)), wy = static_cast<float>(signed15(offset >> 16));
        push_block push{};
        // The window transform's frame (xenos_vertex_main.glsl: a window position over it to clip space, the viewport
        // back): one size for every draw, not the framebuffer's extent. The extent is the least of the pass's targets,
        // and a target is as tall as the tallest draw it has had: a depth-only pass over a target made taller by an
        // earlier scene and the pass that draws again over it with its 704-row colour targets had different frames,
        // and the same vertex came out a hair apart in each, its depth too: Far Cry 3's terrain, drawn in its depth
        // pre-pass and again with GEQUAL, lost half its pixels in hatching and whole patches, which the deferred
        // pass lit as white (its cage scene, live only: a replay's targets were all one height). A power of two (the
        // division exact) at least as large as any target (16,384 rows at most), as large as the device allows.
        static const float frame = [&] {
            const u32 most = std::min(vk->props.limits.maxViewportDimensions[0], vk->props.limits.maxViewportDimensions[1]);
            u32 f = 1;
            while (f * 2 <= most && f < 16384) f *= 2;
            return static_cast<float>(f);
        }();
        const float frame_w = std::max(frame, static_cast<float>(extent.width)), frame_h = std::max(frame, static_cast<float>(extent.height));
        push.target[0] = frame_w;
        push.target[1] = frame_h;
        push.target[2] = wx;
        push.target[3] = wy;
        for (u32 i = 0; i < 3; ++i) {
            push.scale[i] = std::bit_cast<float>(c.reg(CTX::PA_CL_VPORT_XSCALE + 2 * i));
            push.offset[i] = std::bit_cast<float>(c.reg(CTX::PA_CL_VPORT_XSCALE + 2 * i + 1));
        }
        push.control[0] = c.reg(CTX::PA_CL_VTE_CNTL);
        // The polygon offset: PA_SU_SC_MODE_CNTL bit 11 the front faces', bit 12 the back's, bit 13 points' and lines'
        // (the front's values), each a scale of the depth's steepest slope (in sixteenths: Direct3D's 1.0 is written 16)
        // and an offset in depth itself. The slope's is Vulkan's; its constant factor is in units of the depth format
        // (a float's, by the primitive's own depth), so the offset goes into the window transform's, exact. Games draw
        // their shadow maps with both: without them every sunlit surface shadowed itself in a fine hatching (Red Dead
        // Redemption's Armadillo). XBOX360_POLY_OFFSET=0: none, as before 2026-12-16.
        {
            const u32 dc_here = c.reg(CTX::RB_DEPTHCONTROL);
            static const bool offsets = !test_env("XBOX360_POLY_OFFSET") || test_env("XBOX360_POLY_OFFSET")[0] != '0';
            const u32 su = c.reg(CTX::PA_SU_SC_MODE_CNTL), prim = c.initiator & 0x3f;
            const bool polygons = prim >= 4 && prim != 8;
            const bool front = polygons && (su >> 11 & 1) && !(su & 1), behind = polygons && (su >> 12 & 1) && !(su & 2);
            const auto value = [&](u32 n) { return std::bit_cast<float>(c.reg(CTX::PA_SU_POLY_OFFSET_FRONT_SCALE + n)); };
            float slope = 0.0f, constant = 0.0f;
            if (offsets && (front || (!polygons && (su >> 13 & 1)))) slope = value(0), constant = value(1);
            else if (offsets && behind) slope = value(2), constant = value(3);
            // One of the two faces drawn offset, or each its own: the front's for both.
            if (offsets && polygons && !(su & 3) && (front != behind || (front && (value(0) != value(2) || value(1) != value(3)))))
                report_unmodelled("xenos renderer", "a polygon offset not the same for the front and back faces drawn: one for both");
            if (constant != 0.0f) {
                push.offset[2] = ((push.control[0] & 0x20) ? push.offset[2] : 0.0f) + constant;
                push.control[0] |= 0x20;
            }
            // A nearer (or farther) test against depths that came back from EDRAM's words, the draw's own not rounded as those are
            // (depth_rounds: that would take its tests early away): half a step of theirs, so that a surface meets itself as on the
            // chip, there or not there whole; not for one that writes, which would leave its depth moved. In units of a float's last
            // place at the primitive's depth: a step of the 20e4 format's is eight; of 24-bit unsigned normalised depth's a fixed 2^-24.
            float half_step = 0.0f;
            if (zt->words() && !rounds && (dc_here & 2) && !(dc_here & 4) && zt->samples == VK_SAMPLE_COUNT_1_BIT) {
                const u32 test = (dc_here >> 4) & 7;
                const float way = test == 1 || test == 6 ? 1.0f : test == 3 || test == 4 ? -1.0f : 0.0f;
                if (zt->depth_format) half_step = 4.0f * way;
                else if (way != 0.0f) push.offset[2] = ((push.control[0] & 0x20) ? push.offset[2] : 0.0f) + way * 0x1p-25f, push.control[0] |= 0x20;
            }
            vkCmdSetDepthBias(cb, half_step, 0.0f, slope / 16.0f);
        }
        // Bit 2: PA_CL_CLIP_CNTL's CLIP_DISABLE (bit 16) on a device without depth clamp: the vertex's
        // depth clamped in the shader instead (exact for flat primitives; the pipeline's clamp else).
        // Bits 8-12: PA_SU_VTX_CNTL's ROUND_MODE (8-9) and QUANT_MODE (10-12), the grid its vertices snap to.
        push.control[1] = ((c.reg(CTX::PA_SU_VTX_CNTL) & 1) ? 0u : 1u) | ((c.reg(CTX::PA_SU_SC_MODE_CNTL) >> 16 & 1) ? 2u : 0u) |
                          ((c.reg(CTX::PA_CL_CLIP_CNTL) >> 16 & 1) && !vk->depth_clamp ? 4u : 0u) | (c.reg(CTX::PA_SU_VTX_CNTL) >> 1 & 0x1fu) << 8;
        const bool rectangles = (c.initiator & 0x3f) == 8;
        push.control[2] = rectangles ? 1u : 0u;
        push.control[3] = c.reg(CTX::VGT_INDX_OFFSET);
        if (interpreted) {
            interp_push_block ip{};
            ip.draw = push;
            for (u32 i = 0; i < 4; ++i) ip.program[i] = interp_steps_of[i];
            if (pixels_idle(interp_state, c)) ip.program[3] = 0, ++interp_idle;
            // (No input past the registers the program has of its own.)
            const xenos_interpreter::shape &vs = interp_programs[c.vs->hash].shape, &ps = interp_programs[c.ps->hash].shape;
            ip.inputs[0] = std::min(interpolators, ps.registers);
            ip.inputs[1] = param_gen < ps.registers ? param_gen : 64;
            ip.inputs[2] = (kills_here ? 1u : 0u) | vs.exports << 8;
            ip.inputs[3] = ps.first;
            vkCmdPushConstants(cb, interp_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof ip, &ip);
        } else if (open_given && !(whole_given && !general_mixed) && interp_layout) {
            interp_push_block ip{};
            ip.draw = push;
            u32 weight;
            if (mixed_given && interp_program(*c.vs, ip.program[0], ip.program[1], weight)) ip.inputs[2] = interp_programs[c.vs->hash].shape.exports << 8;
            vkCmdPushConstants(cb, interp_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof ip, &ip);
        } else {
            vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof push, &push);
        }
        // RB_STENCILREFMASK: the reference 0-7, the compare mask 8-15, the write mask 16-23; the back
        // faces' own (RB_STENCILREFMASK_BF) where RB_DEPTHCONTROL bit 7 gives them their own stencil.
        const u32 stencil = c.reg(CTX::RB_STENCILREFMASK);
        const u32 back = (c.reg(CTX::RB_DEPTHCONTROL) & 0x80) ? c.reg(CTX::RB_STENCILREFMASK_BF) : stencil;
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_BIT, stencil & 0xff);
        {
            // The constant blend colour, RB_BLEND_RED-ALPHA (0x2105-0x2108, floats), for the constant factors.
            float constants[4];
            for (u32 i = 0; i < 4; ++i) constants[i] = std::bit_cast<float>(c.reg(CTX::RB_BLEND_RED + i));
            vkCmdSetBlendConstants(cb, constants);
        }
        vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_BIT, (stencil >> 8) & 0xff);
        vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_BIT, (stencil >> 16) & 0xff);
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_BACK_BIT, back & 0xff);
        vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_BACK_BIT, (back >> 8) & 0xff);
        vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_BACK_BIT, (back >> 16) & 0xff);
        // Over the window transform's frame (push.target), as the vertex shader maps positions over it.
        const VkViewport viewport{0.0f, 0.0f, frame_w, frame_h, 0.0f, 1.0f};
        vkCmdSetViewport(cb, 0, 1, &viewport);
        // The window scissor, moved by the window offset unless its bit 31 says not.
        const u32 tl = c.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), br = c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR);
        i32 x0 = static_cast<i32>(tl & 0x7fff), y0 = static_cast<i32>((tl >> 16) & 0x7fff);
        i32 x1 = static_cast<i32>(br & 0x7fff), y1 = static_cast<i32>((br >> 16) & 0x7fff);
        if (!(tl >> 31)) {
            x0 += static_cast<i32>(wx);
            x1 += static_cast<i32>(wx);
            y0 += static_cast<i32>(wy);
            y1 += static_cast<i32>(wy);
        }
        if (c.extent_x1 && (extent_use() & 8)) x1 = std::min(x1, static_cast<i32>(c.extent_x1)), y1 = std::min(y1, static_cast<i32>(c.extent_y1));
        x0 = std::clamp(x0, 0, static_cast<i32>(extent.width));
        x1 = std::clamp(x1, x0, static_cast<i32>(extent.width));
        y0 = std::clamp(y0, 0, static_cast<i32>(extent.height));
        y1 = std::clamp(y1, y0, static_cast<i32>(extent.height));
        const VkRect2D scissor{{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
        vkCmdSetScissor(cb, 0, 1, &scissor);
        const u32 count = c.initiator >> 16;
        // Inside an occlusion query (render_command::count): its samples that pass the depth and
        // stencil tests counted (settle_samples), the query ended once it is drawn.
        struct query_end {
            VkCommandBuffer cb;
            VkQueryPool pool;
            u32 index;
            bool on;
            ~query_end() {
                if (on) vkCmdEndQuery(cb, pool, index);
            }
        } counting{cb, slot.samples, next_query, false};
        if (c.count && slot.samples) {
            static long each_draw = test_env("XBOX360_ZPD_EACH") ? std::atol(test_env("XBOX360_ZPD_EACH")) : 0;
            if (each_draw > 0) {
                --each_draw;
                std::fprintf(stderr, "[xenos zpd each] draw for query %u: prim %u count %u, scissor %d,%d %ux%u, pass %ux%u msaa %u, depth %08x\n", next_query,
                             c.initiator & 0x3f, c.initiator >> 16, scissor.offset.x, scissor.offset.y, scissor.extent.width, scissor.extent.height,
                             extent.width, extent.height, zt ? zt->msaa : 9, c.reg(CTX::RB_DEPTHCONTROL));
            }
            if (next_query < slot.samples_capacity) {
                vkCmdBeginQuery(cb, slot.samples, next_query, vk->occlusion_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
                slot.zpd.push_back({false, next_query, 0, samples_kind, samples_known});
                counting.on = true;
                ++next_query;
            } else {
                slot.zpd.push_back({true, ~0u, 0, 0, 1000}); // past the pool: 1,000 more (visible)
            }
        }
        // A quad list (13, Xenia's kQuadList) is drawn as two triangles a quad, 0 1 2 and 0 2 3, by
        // indices made here (the capture took whole quads only).
        const bool quads = (c.initiator & 0x3f) == 13;
        const auto quad_indices = [&](const u32 *from, u32 n) -> bool {
            static constexpr u32 corner[6] = {0, 1, 2, 0, 2, 3};
            if (!from) { // their vertices in order: the same for every such draw, kept
                if (n / 4 > quads_in_order_count) {
                    if (quads_in_order.handle) made.buffers.push_back(std::exchange(quads_in_order, {}));
                    const u32 quads_made = std::bit_ceil(std::max<u32>(n / 4, 4096));
                    quads_in_order_count = 0;
                    if (!make_buffer(VkDeviceSize{quads_made} * 6 * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, quads_in_order)) return false;
                    auto *to = static_cast<u32 *>(quads_in_order.mapped);
                    for (u32 q = 0; q < quads_made; ++q)
                        for (u32 k = 0; k < 6; ++k) to[6 * q + k] = 4 * q + corner[k];
                    vmaFlushAllocation(vk->allocator, quads_in_order.allocation, 0, VK_WHOLE_SIZE);
                    quads_in_order_count = quads_made;
                }
                vkCmdBindIndexBuffer(cb, quads_in_order.handle, 0, VK_INDEX_TYPE_UINT32);
                vkCmdDrawIndexed(cb, n / 4 * 6, 1, 0, 0, 0);
                return true;
            }
            buffer expanded;
            if (!make_buffer(VkDeviceSize{n / 4 * 6} * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, expanded)) return false;
            made.buffers.push_back(expanded);
            auto *to = static_cast<u32 *>(expanded.mapped);
            for (u32 q = 0; q < n / 4; ++q)
                for (u32 k = 0; k < 6; ++k) to[6 * q + k] = from[4 * q + corner[k]];
            vmaFlushAllocation(vk->allocator, expanded.allocation, 0, VK_WHOLE_SIZE);
            vkCmdBindIndexBuffer(cb, expanded.handle, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cb, n / 4 * 6, 1, 0, 0, 0);
            return true;
        };
        // Kept indices (index_key): their buffer (made above, from the command that brought their bytes) bound.
        const kept_buffer *const kept_indices = c.index_key ? kept_index_buffers.find(c.index_key) : nullptr;
        if (kept_indices) {
            ++index_binds;
            vkCmdBindIndexBuffer(cb, kept_indices->b.handle, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cb, count, 1, 0, 0, 0);
        } else if (c.index_key && c.indices < 0) {
            // The command processor counts them held and this cache lacks them: never expected. Not drawn.
            if (index_missing++ < 8)
                std::fprintf(stderr, "xenos renderer: a draw named kept index buffer %016llx, which the renderer lacks: not drawn\n",
                             static_cast<unsigned long long>(c.index_key));
        } else if (c.indices >= 0) {
            buffer indices;
            if (!make_buffer(VkDeviceSize{count} * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, indices))
                return fail("xenos renderer: a draw's index buffer could not be made");
            made.buffers.push_back(indices);
            auto *out = static_cast<u32 *>(indices.mapped);
            converted_indices(c, out);
            if (quads) {
                if (!quad_indices(out, count)) return fail("xenos renderer: a quad list's index buffer could not be made");
                continue;
            }
            vmaFlushAllocation(vk->allocator, indices.allocation, 0, VK_WHOLE_SIZE);
            vkCmdBindIndexBuffer(cb, indices.handle, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cb, count, 1, 0, 0, 0);
        } else if (quads) {
            if (!quad_indices(nullptr, count)) return fail("xenos renderer: a quad list's index buffer could not be made");
        } else {
            // Generated indices: VGT_INDX_OFFSET and up (xenos.vert adds it); a rectangle's three
            // vertices drawn as six.
            vkCmdDraw(cb, rectangles ? count / 3 * 6 : count, 1, 0, 0);
        }
    }
    const auto tr3 = job_times::clock::now();
    if (current) {
        vkCmdEndRenderPass(cb);
        phase(PHASE_OTHER);
        ++times.pass_ends[4];
    }
    writes_before(~size_t{0});
    // (A texture the last command's resolve was to write itself and did not.)
    if (!decodes[commands.size()].empty()) {
        phase(PHASE_DECODE);
        if (!decode_textures(decodes[commands.size()])) return fail("xenos renderer: a pending texture's decode");
        phase(PHASE_OTHER);
    }
    // A readback's copy reads its copy's bytes: put-off encodes into it (a kept resolve after it in the batch) first. And
    // those asked for (kind::encode).
    for (auto &[base, m] : memories)
        if (!m.pending.empty() &&
            (std::any_of(readback_copies.begin(), readback_copies.end(), [&](const readback_copy &rc) { return rc.from == m.bytes.handle; }) ||
             std::any_of(encodes_wanted.begin(), encodes_wanted.end(), [&](const auto &r) { return r.first < u64{base} + m.size && r.second > base; })) &&
            !flush_encodes(cb, slot.pool, made, m, true))
            return fail("xenos renderer: a put-off encode before a readback");
    if (!readback_copies.empty()) {
        phase(PHASE_READBACK);
        memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        for (const auto &copy : readback_copies) vkCmdCopyBuffer(cb, copy.from, copy.to, 1, &copy.region);
        phase(PHASE_OTHER);
    }
    // The batch's occlusion query blocks, written by the GPU after its draws, as the Xenos writes
    // them (shaders/xenos_zpd.comp): the counted draws' results copied out, then one invocation
    // walking the batch's steps in the CP's order into guest RAM, the running count carried in
    // zpd_running from batch to batch. The guest sees them as the batch completes, with no readback
    // and no retirement between (settle_samples has nothing left).
    slot.zpd_on_gpu = false;
    // (The CP's words still to go into one of this batch's blocks, as the batch before retires: no change of the game's.)
    if (!counts_on_gpu && !later_writes.empty())
        for (auto &z : slot.zpd)
            for (const later_write &w : later_writes)
                if (z.write && z.query != ~0u && w.at >= z.at && w.at < z.at + 32) z.marks.emplace_back((w.at - z.at) >> 2, w.stored);
    static const char *const reuse = test_env("XBOX360_ZPD_REUSE"); // (xenos_zpd_reuse.h: a test's)
    if (reuse && !slot.zpd.empty() && memory && memory->ram) {
        if (!zpd_reuse) {
            char *end = nullptr;
            const u32 every = static_cast<u32>(std::strtoul(reuse, &end, 10));
            zpd_reuse = std::make_shared<zpd_reuse_test>(every, *end == ',' ? static_cast<u32>(std::strtoul(end + 1, nullptr, 10)) : 0u, ZPD_MARK);
        }
        for (auto &z : slot.zpd)
            if (z.write && z.query != ~0u && z.compare && u64{z.at} + 32 <= memory->ram_size) z.reused = zpd_reuse->queue(memory->ram + z.at, z.was);
    }
    // (Once on, every batch with steps: the running count is the GPU's alone.)
    if (counts_on_gpu && !slot.zpd.empty() && import_ram()) {
        u32 queries = 0, blocks = 0;
        for (const auto &s : slot.zpd) {
            if (!s.write) queries = std::max(queries, s.query + 1);
            else if (s.query != ~0u) ++blocks;
        }
        // Words still waiting to be written into one of this batch's blocks (write_after: the CP's
        // memory writes, made on the CPU as the batch before them retires) written now, before the
        // GPU writes the block: else one could land after it. Direct3D marks a query's end block
        // (its pass counts 0xFFFFFEED, by the GPU's own MEM_WRITE, then a WAIT_REG_MEM for the mark)
        // just before its EVENT_WRITE_ZPD; the GPU here wrote the counts as this batch ran, and
        // the retirement of the batch before, taken later, wrote the marks back over them: the
        // query read unfinished for ever (Mirror's Edge after its opening film, block 0x122A68C0,
        // thread 3 in Direct3D's GetData, 2026-12-11).
        if (!later_writes.empty() && blocks) {
            size_t kept = 0;
            for (size_t i = 0; i < later_writes.size(); ++i) {
                const later_write &w = later_writes[i];
                bool in_block = false;
                for (auto &s : slot.zpd)
                    if (s.write && s.query != ~0u && w.at >= s.at && w.at < s.at + 32) {
                        in_block = true;
                        s.was[(w.at - s.at) >> 2] = w.stored; // (its own mark, not the game's use of it)
                    }
                if (in_block) {
                    write_now(w.at, w.stored);
                    ++zpd_marks_early;
                } else {
                    later_writes[kept++] = w;
                }
            }
            later_writes.resize(kept);
        }
        {
            buffer steps, results;
            // The steps, then the words of the blocks to be compared, each two of a step's size.
            const auto compared = static_cast<size_t>(std::count_if(slot.zpd.begin(), slot.zpd.end(), [](const auto &s) { return s.compare && !s.earlier; }));
            if (!make_buffer(VkDeviceSize{16} * (slot.zpd.size() + 2 * compared), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, steps))
                return fail("xenos renderer: the query blocks' steps could not be made");
            made.buffers.push_back(steps);
            auto *st = static_cast<u32 *>(steps.mapped);
            u32 words_at = static_cast<u32>(slot.zpd.size());
            for (const auto &s : slot.zpd) {
                const u32 kind = !s.write ? 0u : s.query == ~0u ? 1u : 2u;
                st[0] = kind;
                st[1] = kind == 0 ? s.query : kind == 1 ? s.extra : s.at;
                st[2] = s.endian & 3;
                if (kind == 2 && s.compare && !s.earlier) {
                    std::memcpy(static_cast<u8 *>(steps.mapped) + size_t{16} * words_at, s.was.data(), 32);
                    st[2] |= words_at << 2; // (never 0: after the steps)
                    words_at += 2;
                }
                st[3] = s.extra;
                st += 4;
            }
            vmaFlushAllocation(vk->allocator, steps.allocation, 0, VK_WHOLE_SIZE);
            if (!make_buffer(VkDeviceSize{8} * (std::max<u32>(queries, 1) + std::max<u32>(blocks, 1)),
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, results))
                return fail("xenos renderer: the query results' buffer could not be made");
            made.buffers.push_back(results);
            slot.zpd_results = results;
            slot.zpd_queries = queries;
            if (queries && !slot.samples) {
                // No pool (settle_samples's unreadable results): 1,000 samples each, visible.
                report_unmodelled("xenos renderer", "a batch's occlusion queries had no pool: its draws counted 1,000 samples each (visible)");
                auto *r = static_cast<u64 *>(results.mapped);
                for (u32 q = 0; q < queries; ++q) r[q] = 1000;
                vmaFlushAllocation(vk->allocator, results.allocation, 0, VK_WHOLE_SIZE);
            }
            if (queries && slot.samples) {
                vkCmdCopyQueryPoolResults(cb, slot.samples, 0, queries, results.handle, 0, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
                memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
            }
            VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dai.descriptorPool = slot.pool;
            dai.descriptorSetCount = 1;
            dai.pSetLayouts = &zpd_set_layout;
            VkDescriptorSet set{};
            if (vkAllocateDescriptorSets(device, &dai, &set) != VK_SUCCESS) return fail("xenos renderer: the query blocks' descriptor set");
            const VkDescriptorBufferInfo infos[4] = {{steps.handle, 0, VK_WHOLE_SIZE},
                                                     {results.handle, 0, VK_WHOLE_SIZE},
                                                     {zpd_running.handle, 0, VK_WHOLE_SIZE},
                                                     {ram_import.buffer, 0, ram_import.size}};
            VkWriteDescriptorSet writes_of[4]{};
            for (u32 i = 0; i < 4; ++i)
                writes_of[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &infos[i], nullptr};
            vkUpdateDescriptorSets(device, 4, writes_of, 0, nullptr);
            const zpd_push push{static_cast<u32>(slot.zpd.size()), 0, static_cast<u32>(ram_import.size / 4), std::max<u32>(queries, 1)};
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, zpd_pipeline);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, zpd_layout, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(cb, zpd_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
            vkCmdDispatch(cb, 1, 1, 1);
            host_reads = true;
            slot.zpd_on_gpu = true;
        }
    }
    if (phase_pool) {
        // The last interval's, then the batch's end at the stamp after the phases'.
        phase_notes.push_back(phase_now);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, static_cast<u32>(phase_notes.size()) + 1);
    } else if (queries && times.whole)
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, static_cast<u32>(commands.size()) + 1);
    if (host_reads && host_barriers)
        memory_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    else if (host_reads)
        ++host_barriers_left;
    vkEndCommandBuffer(cb);
    {
        // The copies whose every resolve the command processor counted retired when it recorded
        // this batch: no later draw reads them (freed once this batch retires).
        std::erase_if(export_outputs, [&](export_output &o) {
            if (o.serial > retired_seen) return false;
            made.buffers.push_back(o.data);
            return true;
        });
        // (Kept on the GPU, a copy goes only at release_kept.)
        std::erase_if(memories, [&](auto &entry) {
            if (entry.second.kept || !entry.second.serial || entry.second.serial > retired_seen) return false;
            drop_encodes(made, entry.second);
            made.buffers.push_back(entry.second.bytes);
            return true;
        });
    }
    if (times.empty) {
        const auto e0 = job_times::clock::now();
        VkSubmitInfo none{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit_drain();
        VkResult r;
        {
            const std::lock_guard queue_held(queue_lock);
            r = vkQueueSubmit(vk->queue, 1, &none, slot.fence);
        }
        if (r == VK_SUCCESS) wait_fence(slot.fence);
        else vk->lost(r, "vkQueueSubmit");
        fences->let_go(slot.fence);
        vkResetFences(device, 1, &slot.fence);
        times.empty_ms += job_times::ms(e0, job_times::clock::now());
    }
    helpers_finish(); // the textures' texels, all in their staging buffers
    const auto t2 = job_times::clock::now();
    if (!submit(cb, slot.fence, error)) {
        release();
        for (auto &r : resolves) free_buffer(r.readback), free_buffer(r.stencil), free_buffer(r.encoded);
        return false;
    }
    const auto t3 = job_times::clock::now();
    // In flight: its resolves' destinations kept for its retirement.
    slot.used = true;
    slot.handed = handed;
    slot.number = ++submissions;
    next_slot = (next_slot + 1) % in_flight_most;
    for (auto &r : resolves) {
        auto &c = commands[r.command];
        readback b;
        b.data = r.readback;
        b.extent = c.dest_extent;
        b.recorded = c.recorded_tick;
        b.ram_then = std::move(c.rare_to_set().ram_then);
        b.address = c.memory[0].address;
        b.info = c.reg(CTX::RB_COPY_DEST_INFO);
        b.pitch = c.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff;
        b.rect_x = c.rect_x;
        b.rect_y = c.rect_y;
        b.rect_w = c.rect_w;
        b.rect_h = c.rect_h;
        b.traced = c.traced;
        b.is_float = !c.depth_resolve() && ((c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf) == 0xe;
        b.depth = c.depth_resolve();
        b.float_depth = (c.reg(CTX::RB_DEPTH_INFO) >> 16) & 1;
        b.stencil = r.stencil;
        b.encoded = r.encoded;
        b.encoded_from = r.encoded_from;
        b.serial = c.serial;
        b.kept = c.keep;
        b.float32 = r.float32;
        b.pair32 = r.pair32;
        b.general = resolve_general(c);
        b.control = c.reg(CTX::RB_COPY_CONTROL);
        b.source_format = (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf;
        if (const u32 sf = (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf; !b.depth && (sf == 2 || sf == 3 || sf == 4 || sf == 5 || sf == 6 || sf == 7 || sf == 0xc)) {
            b.wide = true;
            b.packed10 = sf == 2;
        }
        slot.readbacks.push_back(std::move(b));
    }
    slot.kinds.clear();
    slot.traced = false;
    slot.makeup = recording_makeup;
    slot.parts = parts, slot.interp_cost = interp_cost_all;
    pack_weigh();
    job_now.commands += static_cast<u32>(commands.size());
    slot.phases.clear();
    if (phase_pool) slot.phases.swap(phase_notes);
    slot.makeup[0] += draws, slot.makeup[1] += copying;
    slot.draw_keys.clear();
    if (queries)
        for (size_t at = 0; const auto &c : commands) {
            const bool interpreted = at < was_interpreted.size() && was_interpreted[at];
            ++at;
            slot.kinds.push_back(c.what != X::render_command::kind::resolve ? 0 : c.copy ? 1 : 2);
            slot.traced |= c.traced;
            if (times.each)
                slot.draw_keys.push_back(c.what == X::render_command::kind::draw && c.ps && c.vs
                                             ? decltype(slot.draw_keys)::value_type{c.ps->hash, c.vs->hash, static_cast<u32>(c.ps->words.size()) | (interpreted ? 1u << 31 : 0u)}
                                             : decltype(slot.draw_keys)::value_type{});
        }
    was_interpreted.clear();
    batch_done = true;
    // What the cache keeps is the command processor's choice (texture_index, drop_textures):
    // trim_textures is not used while it keeps count.
    {
        const auto ns = [](auto from, auto to) { return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count()); };
        job_now.before_ns += ns(t0, t1), job_now.textures_ns += ns(tr0, tr1), job_now.draws_ns += ns(tr2, tr3);
    }
    if (times.on) {
        times.targets += job_times::ms(t0, t1);
        times.record += job_times::ms(t1, t2);
        times.rec_textures += job_times::ms(tr0, tr1);
        times.rec_draws += job_times::ms(tr2, tr3);
        times.gpu += job_times::ms(t2, t3);
        times.commands += commands.size();
        times.resolves += resolves.size();
        if (++times.jobs % 500 == 0 && !times.quiet) {
            if (encode_census) {
                times.census_on = true;
                times.census_counts = {census_encodes, census_kept, census_dead, census_reads_decode, census_reads_display, census_reads_release};
                census_encodes = census_kept = census_dead = census_reads_decode = census_reads_display = census_reads_release = 0;
            }
            if (times.phases) {
                // The draws a stand-in drew for since the last (a general variant, or one with no pixel stage), and the interpreter's.
                static u64 stood{}, bare{}, mixed{}, slow{};
                std::fprintf(stderr, "[xenos phases] draws since the last with a stand-in: %llu (%llu of them with no pixel stage, %llu with the interpreter's vertices); the interpreter's: %llu\n",
                             (unsigned long long)(general_draws + open_draws - stood), (unsigned long long)(stageless_draws - bare), (unsigned long long)(mixed_draws - mixed),
                             (unsigned long long)(interp_draws - slow));
                stood = general_draws + open_draws, bare = stageless_draws, mixed = mixed_draws, slow = interp_draws;
            }
            times.print();
        }
    }
    return true;
}
