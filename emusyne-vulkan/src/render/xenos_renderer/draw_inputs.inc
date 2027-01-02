namespace {
// xenos_ops.glsl's fetch_fast: each texture slot's fetch constant worked out once a draw rather than at
// each fetch (xenos_fetch_result, xenos_lod): y the scale its exponent adjust gives; z the LOD bias (dword 4 bits 12-21,
// signed, 1/32nds); w what else is to be done with a sample (fetch_code); x what its coordinates are moved by
// (fetch_nudge), 0 and not read but on NVIDIA's and Intel's GPUs.
// A set of formats (0-63) as a bit each: 32 slots a draw ask which sets theirs is in.
template <u32... FORMATS>
constexpr bool format_in(u32 format) { return ((u64{1} << FORMATS) | ...) >> (format & 63) & 1; }

// Whether the texels are decoded with their signs already, or carry a sign and value of their own; and the first with their exponent
// adjust too, but for those that stay as they are (X::texture_ten_words, texture_sixteen_words). (Signed bytes are texels of a
// signed format, the exponent adjust the shader's: X::texture_signed_bytes.)
bool fetch_decoded(u32 format) { return format_in<24, 25, 26, 33, 34, 35, 7, 54, 16, 17, 55, 56>(format); }

bool fetch_float(u32 format) { return format_in<22, 23, 27, 28, 29, 30, 31, 32, 36, 37, 38>(format); }

float fetch_scale(const u32 *w) {
    const i32 adjust = static_cast<i32>(w[3] << 13) >> 26;
    return !adjust || (fetch_decoded(w[1] & 0x3f) && !X::texture_ten_words(w) && !X::texture_sixteen_words(w)) ? 1.0f : std::ldexp(1.0f, adjust);
}

// What a decode multiplies by: the exponent adjust, where the shader is not the one to (fetch_scale).
float decode_scale(const u32 *w) { return X::texture_ten_words(w) || X::texture_sixteen_words(w) ? 1.0f : std::ldexp(1.0f, static_cast<i32>(w[3] << 13) >> 26); }

// Which of the image's components each of the format's four is.
std::array<u32, 4> fetch_channels(u32 format) {
    if (format <= 2 || format_in<8, 9, 22, 23, 24, 27, 30, 33, 36, 58, 59>(format)) return {0, 0, 0, 0};
    if (format_in<10, 25, 28, 31, 34, 37, 49, 60>(format)) return {0, 1, 1, 1};
    if (format_in<4, 5, 16, 17, 55, 56, 57>(format)) return {0, 1, 2, 2};
    return {0, 1, 2, 3};
}

// The constant's swizzle over the image's own components, three bits each: 0-3 a component, 4 zero, 5 one.
constexpr u32 ORDER_IDENTITY = 0 | 1 << 3 | 2 << 6 | 3 << 9;

u32 fetch_order(const u32 *w) {
    const auto channel = fetch_channels(w[1] & 0x3f);
    u32 order = 0;
    for (u32 i = 0; i < 4; ++i) {
        const u32 sel = (w[3] >> (1 + 3 * i)) & 7;
        order |= (sel < 4 ? channel[sel] : sel == 5 ? 5u : 4u) << (3 * i);
    }
    return order;
}

// What is left for the shader to do with a sample of what a slot's fetch constant `w` names, in its swizzle's order (the image
// view gives that: ordered_view): xenos_ops.glsl's xenos_texel_signs has the bits. 0: the scale alone.
u32 fetch_code(const u32 *w) {
    const u32 format = w[1] & 0x3f, order = fetch_order(w);
    const bool signless = fetch_decoded(format) || fetch_float(format) || X::texture_signed_bytes(w);
    u32 code = signless ? 0 : (w[3] & 1) << 8, fixed = 0, ones = 0;
    for (u32 i = 0; i < 4; ++i) {
        const u32 from = (order >> (3 * i)) & 7, sel = (w[3] >> (1 + 3 * i)) & 7;
        if (from >= 4) fixed |= 1u << (9 + i), ones |= from == 5;
        else if (!signless) code |= ((w[0] >> (2 + 2 * sel)) & 3) << (2 * i);
    }
    return !code && (!ones || fetch_scale(w) == 1.0f) ? 0 : code | fixed;
}

// Whether xenos_result_common has it: no integers, no component signed (1), none the swizzle makes 1 under a scale.
bool fetch_common(u32 code, const u32 *w) { return !(code & 0x100) && !(code & ~(code >> 1) & 0x55) && (!(code & 0x1e00) || fetch_scale(w) == 1.0f); }

// What a sample of it is at most (xenos_shader_generator's FETCH_ values; 0: not known): the formats the renderer holds as
// normalised texels or decodes to finite floats, depth, and half floats (the chip's have no infinity or NaN: the shader keeps
// them so). 32-bit floats may be anything.
u16 fetch_bound(const u32 *w) {
    const u32 format = w[1] & 0x3f;
    if ((static_cast<i32>(w[3] << 13) >> 26) > 0) return 0; // scaled up
    if (X::texture_depth(format)) return xenos_shader_generator::FETCH_UNIT;
    if (format_in<24, 25, 26, 27, 28, 29, 30, 31, 32>(format) && fetch_float(format)) return xenos_shader_generator::FETCH_HALF;
    if (fetch_float(format)) return 0;
    // Integer texels; and those decoded with their signs, which the shader is not told of.
    const bool signs = (fetch_decoded(format) && ((w[0] >> 2) & 0xff)) || X::texture_signed_bytes(w);
    return (w[3] & 1) || signs ? xenos_shader_generator::FETCH_FINITE : xenos_shader_generator::FETCH_UNIT;
}

// What a point-sampled texture's coordinates are moved by where the skeletons are the nudged ones (NVIDIA's and Intel's GPUs:
// setup): 1.5/1024 of a texel of its longer side (0 where it filters; a fetch's own filters are in the constant by then,
// apply_fetch_filters. A 32-bit float texture that a device cannot filter is sampled nearest and not moved). A pass that reads a
// surface one texel a pixel often asks exactly between two texels, and each GPU's own rounding of the coordinate chose one: an M4
// the later, a Quadro T2000 and an Intel UHD the earlier (Rise of the Tomb Raider's lights a texel off, dark lines along its
// edges). With this they take the later. The distance and the way are from Xenia's notes (Halo 3's lighting and an arcade game's
// logo blocky on NVIDIA's Pascal without it), less than the 1/256 of a texel a GPU's coordinates come in; what the console's chip
// does there has not been measured. The pixel shaders' not on every GPU: an addition a fetch, 0.3 percent of Rise's GPU time on a
// Steam Deck, and nothing wrong there. The memory exports' on every GPU: Rise works out each object's ambient light as a dot of a
// 40x40 surface and copies the dots into its table of constants so, and on AMD's GPUs the objects of columns 7, 14, 19, 23, 28, 33
// and 38 had their neighbours' light, others in each picture as the game's list changed: rocks and snow flickered between a few
// lights. The vertex shaders' on every GPU too, the interpreter's with them: Rise's lens flares each read whether their light is
// seen from a table a texel a light, by its number, and in one of 19 lights AMD's GPUs gave 3, 6, 7, 11, 12, 14 and 17 the answer
// of the light before: the sun shone through a cave's rock whenever one of its flares came after a seen one in the game's list.
// (The interpreter's pixel skeletons have no such move: on the GPUs whose pixel shaders have it a draw interpreted while its
// pipeline is built reads the other texel for that moment.)
float fetch_nudge(const u32 *w) {
    if (((w[3] >> 19) & 3) || ((w[3] >> 21) & 3)) return 0.0f;
    const u32 dimension = (w[5] >> 9) & 3;
    const u32 longer = dimension == 0 ? (w[2] & 0xffffff) + 1 : dimension == 2 ? std::max(w[2] & 0x7ff, (w[2] >> 11) & 0x7ff) + 1
                                                              : std::max(w[2] & 0x1fff, (w[2] >> 13) & 0x1fff) + 1;
    return 1.5f / 1024.0f / static_cast<float>(longer);
}

// (`nudged`: the slots whose shaders' skeleton moves them.)
void fetch_fast_of(const u32 *fetch, u8 *to, u32 slots, u32 nudged) {
    for (; slots; slots &= slots - 1) {
        const u32 slot = static_cast<u32>(std::countr_zero(slots));
        const u32 *w = fetch + 6 * slot;
        const float bias = static_cast<float>(static_cast<i32>(w[4] << 10) >> 22) / 32.0f;
        const u32 v[4] = {(nudged >> slot) & 1 ? std::bit_cast<u32>(fetch_nudge(w)) : 0, std::bit_cast<u32>(fetch_scale(w)), std::bit_cast<u32>(bias), fetch_code(w)};
        std::memcpy(to + 16 * slot, v, sizeof v);
    }
}

i32 signed15(u32 v) { return static_cast<i32>(v << 17) >> 17; }

// By RB_BLENDCONTROL: the draw's colour is added to all the target holds (ADD, the destination by ONE); and whether the sum can be below 0
// where the chip holds 0 (so, or a difference of the two).
constexpr bool adds(u32 blend) { return ((blend >> 5) & 7) == 0 && ((blend >> 8) & 0x1f) == 1; }
constexpr bool below_zero(u32 blend) { return adds(blend) || ((blend >> 5) & 7) == 1 || ((blend >> 5) & 7) == 4; }

// A draw's constants block, at `k` (mapped, write-combined: written once, in order, never read): what its shaders read of the
// constants, the fetch constants and what the renderer adds.
void write_constants(u8 *k, const X::render_command &c, const u32 *vertex_base, const u32 *binding, bool gamma_as_linear, bool nudged, bool open_layouts) {
    c.put_constants(k);
    for (u32 left = c.fetch_taken; left; left &= left - 1) {
        const u32 at = X::render_command::FETCH_PART * static_cast<u32>(std::countr_zero(left));
        std::memcpy(k + FETCH_AT + 4 * at, c.fetch.data() + at, 4 * X::render_command::FETCH_PART);
    }
    const u32 vertex_slots = c.vs ? c.vs->fetch_slots : 0, pixel_slots = c.ps ? c.ps->fetch_slots : 0;
    fetch_fast_of(c.fetch.data(), k + FETCH_FAST_AT, vertex_slots | pixel_slots, vertex_slots | (nudged ? pixel_slots : 0));
    // (Sixteen slots at a time, those its fetch constants' parts hold: two parts of sixteen vertex slots, six of sixteen textures.)
    for (u32 g = 0; g < 6; ++g)
        if ((c.fetch_taken >> (2 * g)) & 3) std::memcpy(k + VERTEX_BASE_AT + 64 * g, vertex_base + 16 * g, 64);
    for (u32 g = 0; g < 2; ++g)
        if ((c.fetch_taken >> (6 * g)) & 0x3f) std::memcpy(k + TEXTURE_BINDING_AT + 64 * g, binding + 16 * g, 64);
    // (Above the alpha test's bits the depth target's format, for a pixel shader that rounds: xenos_rounded.)
    const u32 alpha[2] = {(c.reg(CTX::RB_COLORCONTROL) & 0xf) | ((c.reg(CTX::RB_DEPTH_INFO) >> 16) & 1) << 4, c.reg(CTX::RB_ALPHA_REF)};
    std::memcpy(k + ALPHA_AT, alpha, sizeof alpha);
    if (open_layouts && c.vs && c.vs->layout.bound) {
        std::memcpy(k + OPEN_LAYOUT_AT, c.vs->layout.table.data(), c.vs->layout.table.size() * sizeof c.vs->layout.table[0]);
        std::memcpy(k + OPEN_OUTS_AT, c.vs->layout.outs.data(), X::UCODE::open_layout::OUTS);
    }
    // The guards met: each stage's first 32, then (at the block's end) its next 32.
    const u32 met[2] = {static_cast<u32>(c.vs_met), static_cast<u32>(c.ps_met)};
    std::memcpy(k + GUARDS_AT, met, sizeof met);
    const u32 met_hi[2] = {static_cast<u32>(c.vs_met >> 32), static_cast<u32>(c.ps_met >> 32)};
    std::memcpy(k + GUARDS_HI_AT, met_hi, sizeof met_hi);
    {
        static constexpr u32 window[2]{}; // (no longer read)
        const u32 prim = c.initiator & 0x3f, kind = prim == 1 ? 1u : (prim == 2 || prim == 3) ? 2u : 0u;
        std::memcpy(k + WINDOW_AT, window, sizeof window);
        std::memcpy(k + PRIMITIVE_AT, &kind, 4);
    }
    {
        // Each colour target's exponent bias (RB_COLORn_INFO bits 20-25, signed): its output times 2^bias.
        float scale[4];
        for (u32 i = 0; i < 4; ++i) scale[i] = std::ldexp(1.0f, static_cast<i32>(c.reg(CTX::color_info(i)) << 6) >> 26);
        std::memcpy(k + COLOR_SCALE_AT, scale, sizeof scale);
    }
    std::memcpy(k + LOOPS_AT, c.loops.data(), sizeof c.loops);
    {
        // The targets held as half floats whose own formats hold less (xenos.frag's xenos_held):
        // 2:10:10:10 unsigned normalised, 7e3 (2:10:10:10 float, and as 16:16:16:16), 16:16:16:16 fixed.
        u32 clamped = 0;
        for (u32 i = 0; i < 4; ++i) {
            const u32 g = (c.reg(CTX::color_info(i)) >> 16) & 0xf;
            // (An 8:8:8:8 gamma target held linear, gamma_as_linear: clamped as unsigned normalised, encoded
            // on its way into EDRAM's bytes.)
            // (A 7e3 target that a draw's colour is added to holds at least 0 after that, not the colour: Grand Theft Auto IV adds a
            // light's haze up to the back of a ball around it, then takes the haze up to its front away by adding a negative colour.
            // Held at 0, that took nothing, and the ball showed as a disc with a sharp edge. So -32 to 32, as the fixed-point ones.)
            const bool added = adds(c.reg(CTX::blend_control(i)));
            clamped |= (g == 2 || (g == 1 && gamma_as_linear) ? 1u : g == 3 || g == 0xc ? added ? 0x100u : 0x10u : g == 4 || g == 5 ? 0x100u : g == 1 ? 0x1000u : 0u) << i;
        }
        std::memcpy(k + CLAMP_AT, &clamped, 4);
    }
}

// xenos_colour_sample.comp's push constants.
struct colour_sample_push {
    u32 rect_x, rect_y, rect_w, rect_h, sample_index, format;
};

// xenos_depth_sample.comp's push constants.
struct depth_sample_push {
    u32 rect_x, rect_y, rect_w, rect_h;
    u32 sample_index, host_float;
};

// xenos_lay.comp's push constants.
struct lay_push {
    u32 first, count, endian;
};

// xenos_zpd.comp's Running: the count (two words), the results left out, those of them whose block was all zero, then the first
// ZPD_CASES of them: the block, its words as they were at the event, as they were found.
constexpr u32 ZPD_CASES = 20, ZPD_CASE_WORDS = 17;
constexpr VkDeviceSize ZPD_RUNNING_BYTES = 4 * (4 + ZPD_CASES * ZPD_CASE_WORDS);

// Direct3D's "not yet written" in a query's block, as its bytes lie in RAM: whoever marks one waits for a result.
constexpr u32 ZPD_MARK = 0xedfeffffu;

// xenos_zpd.comp's push constants.
struct zpd_push {
    u32 steps, window, words, counts_at;
};

// Where a texture is read: a draw's shaders, or a memory export's compute shader.
constexpr VkPipelineStageFlags SAMPLING_STAGES = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;

// xenos_export.comp's push constants.
struct export_push {
    u32 count, dest_begin, dest_bytes, unused;
};

// A resolve whose pair of formats has no path of its own (xenos_resolve_texel.h), and how its target's pixels lie in the host's words:
// 0 8:8:8:8, 1 10:10:10:2, 2 four halves, 3 four 32-bit floats, 4 one, 5 two.
bool resolve_general(const X::render_command &c) {
    return !(c.reg(CTX::RB_COPY_DEST_INFO) & 8) && X::resolve_goes_general(X::resolve_pair::of((c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf, c.depth_resolve(), c.reg(CTX::RB_COPY_CONTROL), c.reg(CTX::RB_COPY_DEST_INFO)));
}
u32 resolve_host_pixel(u32 format, bool float32) { return format <= 1 ? 0 : format == 2 ? 1 : format == 0xe ? 4 : format == 0xf ? 5 : float32 ? 3 : 2; }

// xenos_resolve.comp's and xenos_untile.comp's push constants.
struct resolve_push {
    u32 rect_x, rect_y, rect_w, rect_h;
    u32 pitch, kind, mode, flags;
    u32 memory_bytes; // the destination's extent, from dest_offset
    float scale;
    u32 dest_offset, source;
    u32 picture_at; // where the destination's origin lies in the picture read or written: x, y << 16
};

struct untile_push {
    u32 offset, width, height, pitch;
    u32 faces, stride, tiled, endian;
    u32 kind, texel_log2, signs, memory_bytes;
    float scale;
    u32 image_format, origin_x, origin_y;
};

// xenos_resolve.comp's with SOURCE 10 to 13: the texture's decode after them.
struct resolve_texture_push {
    resolve_push to;
    u32 kind, signs, image_format;
    float scale;
    u32 at; // where the destination's origin lies in the texture: x, y << 16
};
static_assert(sizeof(resolve_push) == 52 && sizeof(untile_push) == 64 && sizeof(resolve_texture_push) == 72);

// Where a resolve's destination [base, base + need) goes among the renderer's copies (the copies
// themselves, or draw()'s walk of them through a batch): carried on (chain), every copy it overlaps
// is taken out (into `joined`, oldest write first) and the region is their union with it; else a
// copy of its own from its base (one there before taken out too: the region reaches to its end, its
// bytes past the resolve's own extent carried over by encode_resolve). The region's [first, second).
template <typename V>
std::pair<u64, u64> place_resolve(std::map<u32, V> &copies, u32 base, u32 need, bool chain, std::vector<std::pair<u32, V>> &joined) {
    joined.clear();
    u64 lo = base, hi = u64{base} + need;
    for (auto it = copies.begin(); it != copies.end();) {
        // (Carried on, one that only touches its own range is joined too: capture's chain. Touching
        // the union grown from others does not join: no run of neighbours.)
        const u64 end = u64{it->first} + it->second.size;
        const bool overlaps = (it->first < hi && end > base) || (chain && (it->first == u64{base} + need || end == base));
        if ((chain && overlaps) || it->first == base) {
            // (Not carried on, a copy from the same base larger than the resolve: the region to its end too. Its tail is
            // carried over into the new copy, which had been only the resolve's size: the carry wrote past the buffer's
            // end and Metal lost the device, now and then, from Far Cry 3's menus on: 1280x704 depth over a 1280x720
            // picture, 160 KB beyond, 2026-12-14.)
            lo = std::min<u64>(lo, it->first), hi = std::max<u64>(hi, u64{it->first} + it->second.size);
            joined.emplace_back(it->first, std::move(it->second));
            it = copies.erase(it);
        } else ++it;
    }
    std::sort(joined.begin(), joined.end(), [](const auto &a, const auto &b) { return a.second.written < b.second.written; });
    return {lo, hi};
}

// Whether a memory export takes over the end of the kept copy at `base` (render_command::export_over): the copy goes on as what
// lies before the export's destination, which begins on a page of its own (core::leave_to_export).
bool export_cuts(const X::render_command &c, u32 base, u32 size) {
    const u64 end = u64{base} + size;
    return base < c.export_begin && end > c.export_begin && end <= u64{c.export_begin} + c.export_bytes &&
           std::ranges::any_of(c.rare().export_over, [&](const auto &o) { return o.first < end && o.second > c.export_begin; });
}

// XBOX360_RENDER_JITTER=permille,max_us,seed: random pauses on the render worker, before a batch is
// recorded and before one retires (as XBOX360_JITTER's in the CPU threads' turns), for timing hangs.
void render_jitter() {
    struct config {
        u32 permille{};
        u64 max_us{1};
        u64 state{1};
    };
    static config c = [] {
        config r;
        if (const char *j = test_env("XBOX360_RENDER_JITTER")) {
            char *end{};
            r.permille = static_cast<u32>(std::strtoul(j, &end, 10));
            r.max_us = std::max<u64>(1, *end == ',' ? std::strtoull(end + 1, &end, 10) : 2000);
            r.state = (*end == ',' ? std::strtoull(end + 1, nullptr, 10) : 1) * 0x9E3779B97F4A7C15ull | 1;
            std::fprintf(stderr, "[xenos renderer] jitter: %u in 1000 batches paused up to %llu us\n", r.permille,
                         static_cast<unsigned long long>(r.max_us));
        }
        return r;
    }();
    if (!c.permille) return;
    u64 &x = c.state; // the render worker's alone
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    if (x % 1000 >= c.permille) return;
    std::this_thread::sleep_for(std::chrono::microseconds((x >> 20) % c.max_us));
}

struct push_block {
    float target[4];
    float scale[4];
    float offset[4];
    u32 control[4];
};

u32 gpu_swap(u32 v, u32 mode) {
    switch (mode & 3) {
        case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
        case 2: return std::byteswap(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

template<u32 Mode>
u32 swap_as(u32 v) {
    if constexpr (Mode == 1) return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
    else if constexpr (Mode == 2) return std::byteswap(v);
    else if constexpr (Mode == 3) return (v << 16) | (v >> 16);
    else return v;
}

// A draw's indices from their capture: swapped as `Mode` (VGT_DMA_SIZE's), 24 bits kept, `reset`
// (where the strip restarts; all ones where it does not, which no 24-bit index equals) made
// Vulkan's all-ones. A mode a loop, so they vectorize: a call per index had been a few per cent of
// the render worker's thread. A 16-bit index is half of the 32-bit word the swap applies to (8-in-32
// moves the halves too): the low half after the swap is the first. Past the capture: zeros.
template<u32 Mode>
void convert_indices(const u8 *bytes, size_t size, bool index_32, u32 count, u32 reset, u32 *out) {
    const auto put = [reset](u32 v) {
        v &= 0xffffff;
        return v == reset ? 0xffffffffu : v;
    };
    u32 i = 0;
    if (index_32) {
        const u32 whole = static_cast<u32>(std::min<size_t>(count, size / 4));
        for (; i < whole; ++i) {
            u32 v;
            std::memcpy(&v, bytes + 4 * static_cast<size_t>(i), 4);
            out[i] = put(swap_as<Mode>(v));
        }
        for (; i < count; ++i) out[i] = put(0);
        return;
    }
    const u32 pairs = static_cast<u32>(std::min<size_t>(count / 2, size / 4));
    for (u32 j = 0; j < pairs; ++j) {
        u32 w;
        std::memcpy(&w, bytes + 4 * static_cast<size_t>(j), 4);
        w = swap_as<Mode>(w);
        out[2 * j] = put(w & 0xffff);
        out[2 * j + 1] = put(w >> 16);
    }
    for (i = 2 * pairs; i < count; ++i) {
        u32 w = 0;
        if (4 * size_t{i / 2} < size) std::memcpy(&w, bytes + 4 * size_t{i / 2}, std::min<size_t>(4, size - 4 * size_t{i / 2}));
        w = swap_as<Mode>(w);
        out[i] = put((i & 1) ? w >> 16 : w & 0xffff);
    }
}
} // namespace
