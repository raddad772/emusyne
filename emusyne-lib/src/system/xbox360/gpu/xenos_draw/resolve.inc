namespace {
// A resolve: the rectangle is the corners its draw gives (a rectangle list of three vertices),
// read from its vertex buffer as Xenia reads them: the first fetch's two floats. It copies the
// rectangle of render target 0 to memory (RB_COPY_CONTROL's copy command), then clears it in the
// colour and depth targets where bits 8 and 9 say.
bool capture_resolve(const u8 *ram, u64 ram_size, render_command &out, bool &recorded, char *why, size_t why_size) {
    const u32 control = out.reg(CTX::RB_COPY_CONTROL), info = out.reg(CTX::RB_COPY_DEST_INFO);
    recorded = false;
    // Copy command 3 (Xenia's kNull; freedreno's Adreno 2xx RB_COPY_CONTROL has no such field): no
    // copy. The 1888 kernel's EDRAM training issues one after filling 1600x1632 pixels, with its
    // destination at physical 0, the hypervisor's own code, which a copy would overwrite while the
    // console goes on running it (inferred from that; the hypervisor's memory at 0 compared before
    // and after on hardware would settle it).
    out.copy = ((control >> 20) & 3) != 3;
    // XBOX360_DROP_RESOLVES=address[,address...] (a debugging aid): resolves into those destinations copy nothing.
    static const std::vector<u32> dropped = [] {
        std::vector<u32> v;
        for (const char *e = test_env("XBOX360_DROP_RESOLVES"); e && *e;) {
            char *end{};
            v.push_back(static_cast<u32>(std::strtoul(e, &end, 16)));
            if (end == e || *end != ',') break;
            e = end + 1;
        }
        return v;
    }();
    if (!dropped.empty() && std::find(dropped.begin(), dropped.end(), out.reg(CTX::RB_COPY_DEST_BASE)) != dropped.end()) {
        out.copy = false;
        if (!((control >> 8) & 3)) return true;
    }
    out.clear_color = (control >> 8) & 1;
    out.clear_depth = (control >> 9) & 1;
    if (!out.copy) {
        report_unmodelled("xenos draw", "a resolve's copy command 3 (null): no copy (inferred: its destination was RAM's start)");
        if (!out.clear_color && !out.clear_depth) return true;
    }
    if ((control & 7) > 4) return fail(why, why_size, "a resolve's source past the depth target", control);
    out.what = render_command::kind::resolve; // color_targets reads it
    const bool depth_source = out.depth_resolve();
    if (depth_source && out.clear_color) return fail(why, why_size, "a depth resolve clearing colour", control);
    if (out.clear_depth && ((out.reg(CTX::RB_DEPTH_INFO) >> 16) & 1))
        report_unmodelled("xenos draw", "a floating-point depth target (D24FS8) cleared: RB_DEPTH_CLEAR's bits 8-31 as 20e4 (Xenia's notes)");
    if ((out.initiator & 0x3f) != 8 || (out.initiator >> 16) != 3)
        return fail(why, why_size, "a resolve drawn other than as one rectangle", out.initiator);
    if (!target_known(out, why, why_size)) return false;
    const auto &steps = out.vs->program.steps;
    if (steps.empty() || steps[0].what != UCODE::step::kind::vertex_fetch || steps[0].guard >= 0 || steps[0].vfetch.format != VF_32_32_FLOAT)
        return fail(why, why_size, "a resolve whose vertex shader does not fetch two floats first", out.vs->words.empty() ? 0 : out.vs->words[0]);
    const auto &f = steps[0].vfetch;
    const u32 d0 = out.fetch[2 * f.slot], d1 = out.fetch[2 * f.slot + 1];
    float lo[2] = {INFINITY, INFINITY}, hi[2] = {-INFINITY, -INFINITY};
    for (u32 v = 0; v < 3; ++v) {
        const u32 at = (d0 & ~3u) + 4 * ((v + out.reg(CTX::VGT_INDX_OFFSET)) * f.stride + f.offset);
        if (u64{at} + 8 > ram_size) return fail(why, why_size, "a resolve's vertices outside RAM", at);
        note_read(at, 8);
        for (u32 i = 0; i < 2; ++i) {
            u32 le = 0;
            std::memcpy(&le, ram + at + 4 * i, 4);
            const float p = std::bit_cast<float>(swap(le, d1 & 3));
            lo[i] = std::min(lo[i], p);
            hi[i] = std::max(hi[i], p);
        }
    }
    // Pixel centres at whole coordinates (PA_SU_VTX_CNTL.pix_center 0, Direct3D's): the corners sit
    // half a pixel out.
    const float centre = (out.reg(CTX::PA_SU_VTX_CNTL) & 1) ? 0.0f : 0.5f;
    const float x0 = lo[0] + centre, y0 = lo[1] + centre, x1 = hi[0] + centre, y1 = hi[1] + centre;
    if (x0 < 0 || y0 < 0 || x0 != std::floor(x0) || y0 != std::floor(y0) || x1 != std::floor(x1) || y1 != std::floor(y1) || x1 <= x0 ||
        y1 <= y0)
        return fail(why, why_size, "a resolve rectangle not on whole pixels", std::bit_cast<u32>(lo[0]));
    // As Xenia's GetResolveInfo: moved by the window offset where vertices are
    // (PA_SU_SC_MODE_CNTL bit 16), clamped to the window scissor (itself moved unless its bit 31
    // says not), expanded to 8 pixels as Direct3D's resolve rounds, and kept within the surface's
    // pitch. The one rectangle is both the EDRAM's and the destination's: Direct3D's tiled
    // rendering sets the destination's base for the tile.
    const auto signed15 = [](u32 v) { return static_cast<i32>(v << 17) >> 17; };
    const u32 offset = out.reg(CTX::PA_SC_WINDOW_OFFSET);
    const i32 wx = signed15(offset), wy = signed15(offset >> 16);
    i32 rx0 = static_cast<i32>(x0), ry0 = static_cast<i32>(y0), rx1 = static_cast<i32>(x1), ry1 = static_cast<i32>(y1);
    if ((out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 16) & 1) {
        rx0 += wx;
        rx1 += wx;
        ry0 += wy;
        ry1 += wy;
    }
    const u32 tl = out.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), br = out.reg(CTX::PA_SC_WINDOW_SCISSOR_BR);
    i32 sx0 = static_cast<i32>(tl & 0x7fff), sy0 = static_cast<i32>((tl >> 16) & 0x7fff);
    i32 sx1 = static_cast<i32>(br & 0x7fff), sy1 = static_cast<i32>((br >> 16) & 0x7fff);
    if (!(tl >> 31)) {
        sx0 += wx;
        sx1 += wx;
        sy0 += wy;
        sy1 += wy;
    }
    sx0 = std::max(sx0, 0);
    sy0 = std::max(sy0, 0);
    rx0 = std::clamp(rx0, sx0, std::max(sx0, sx1));
    rx1 = std::clamp(rx1, sx0, std::max(sx0, sx1));
    ry0 = std::clamp(ry0, sy0, std::max(sy0, sy1));
    ry1 = std::clamp(ry1, sy0, std::max(sy0, sy1));
    const bool outside = rx1 <= rx0 || ry1 <= ry0;
    rx0 &= ~7;
    ry0 &= ~7;
    rx1 = (rx1 + 7) & ~7;
    ry1 = (ry1 + 7) & ~7;
    const i32 pitch_aligned = static_cast<i32>(out.reg(CTX::RB_SURFACE_INFO) & 0x3fff) & ~7;
    rx0 = std::min(rx0, pitch_aligned);
    rx1 = std::min(rx1, pitch_aligned);
    if (rx1 <= rx0 || ry1 <= ry0) {
        if (!outside) return fail(why, why_size, "a resolve rectangle left empty by its surface's pitch", out.reg(CTX::RB_SURFACE_INFO));
        // The scissor leaves none of its pixels: nothing is copied or cleared (inferred). Forza Horizon draws its picture in three strips and
        // in each the resolves of all three, not predicated on the bins: the scissor alone keeps a strip's own.
        report_unmodelled("xenos draw", "a resolve rectangle its scissor leaves nothing of: no copy, no clear (inferred)");
        return true;
    }
    out.rect_x = static_cast<u32>(rx0);
    out.rect_y = static_cast<u32>(ry0);
    out.rect_w = static_cast<u32>(rx1 - rx0);
    out.rect_h = static_cast<u32>(ry1 - ry0);
    out.memory.clear();
    bool general = false, two_of_four = false;
    if (out.copy) {
        // A multisampled target resolves its samples averaged: copy_sample_select 6 (Xenia's k0123),
        // or 4 (k01) on a 2x target, where samples 0 and 1 are all of them. One sample below.
        const u32 msaa = (out.reg(CTX::RB_SURFACE_INFO) >> 16) & 3, select = (control >> 4) & 7;
        // A multisampled depth target: one sample of each pixel (select 0-3, below its count), read
        // by the renderer's compute pass (xenos_depth_sample.comp); Mirror's Edge, Mass Effect 2 and Halo
        // 3 resolve sample 0. The guest's sample numbering taken as the host's.
        // Depth is not averaged (Xenia's notes): a select that averages takes the first sample of its set, 4 (samples 0
        // and 1) and 6 (all) sample 0, 5 (2 and 3) sample 2 on a 4x target; Crackdown resolves its 4x depth with 6. The
        // command's own select put to that sample, as the renderer reads it.
        if (depth_source && msaa) {
            u32 sample = select;
            if (select == 4 || select == 6 || (select == 5 && msaa == 1)) sample = 0;
            else if (select == 5) sample = 2;
            if (sample >= (msaa == 1 ? 2u : 4u)) return fail(why, why_size, "a multisampled depth target's resolve of a sample past its count", control);
            if (sample != select) {
                report_unmodelled("xenos draw", "a multisampled depth target's resolve averaging samples: the set's first sample, depth not averaged (Xenia's notes), by select", select);
                out.reg_of(CTX::RB_COPY_CONTROL) = (control & ~0x70u) | sample << 4;
            }
            report_unmodelled("xenos draw", "a multisampled depth target's resolve: one sample, the host's of that number", sample);
        }
        // One sample of a multisampled colour target (select 0-3, below its count; Just Cause's 2x
        // targets resolve sample 0): read by the renderer's compute pass (xenos_colour_sample.comp),
        // the guest's sample numbering taken as the host's. Two of a 4x target's: 4 samples 0 and 1, 5 samples 2 and 3, averaged.
        two_of_four = msaa == 2 && !depth_source && (select == 4 || select == 5);
        if (two_of_four) report_unmodelled("xenos draw", "a 4x target's resolve of two samples averaged: the host's 0 and 1, or 2 and 3, by select", select);
        else if (msaa && !depth_source && select != 6 && !(msaa == 1 && select == 4)) {
            if (select >= (msaa == 1 ? 2u : 4u)) return fail(why, why_size, "a multisampled colour target's resolve of samples past its count", control);
            report_unmodelled("xenos draw", "a multisampled colour target's resolve of one sample: the host's of that number", select);
        }
        // The copy command (bits 20-21): convert (1), or raw (0), the target's bits as they are: the
        // same bits for every source and destination allowed below (each the source's own 32-bit
        // layout), so long as a raw copy does not ask red and blue swapped.
        const u32 command = (control >> 20) & 3;
        if (command > 1) return fail(why, why_size, "a resolve's copy command other than convert or raw", control);
        // A pair of formats with no path of its own goes by the general conversion (xenos_resolve_texel.h), where it is known.
        const resolve_pair formats = resolve_pair::of(depth_source ? 0 : (out.reg(CTX::color_info(out.resolve_source())) >> 16) & 0xf, depth_source, control, info);
        general = resolve_goes_general(formats);
        if (general) {
            if (const char *unknown = resolve_pair_unknown(formats)) return fail(why, why_size, unknown, info);
            if (((info >> 24) & 3) > 1) return fail(why, why_size, "a resolve's swap", info);
            report_unmodelled("xenos draw", "a resolve between formats with no path of their own: the pixel's values times 2^bias, red and blue swapped where asked, each "
                                            "into its field by the number type, or EDRAM's bits raw (as the registers name it, unseen on a console), by RB_COPY_DEST_INFO", info);
            if (formats.source == 1) report_unmodelled("xenos draw", "such a resolve of a gamma target: its 8-bit codes as they are, not made linear (inferred)");
        }
        // Into a texture array's or 3D texture's slice (copy_dest_array, bit 3; the slice, bits 4-6:
        // Dead Space 2's first gameplay, slice 0): the slice laid out as a 2D tiled surface at its
        // stride from the destination's base, as the renderer reads an array's or 3D texture's slices
        // (the XDK's 3D tiling not modelled: the same bytes to the GPU, not as a console's CPU would
        // see them). The command's own registers moved to that slice, so every path after this one
        // takes it as a 2D resolve there.
        if (info & 0x78) {
            if (!(info & 8)) return fail(why, why_size, "a resolve's slice set without copy_dest_array", info);
            const u32 slice = (info >> 4) & 7, dest_pitch = out.reg(CTX::RB_COPY_DEST_PITCH);
            // Into a 3D texture of 32-bit texels in 32x32 slices (Rise of the Tomb Raider builds its
            // colour-grading LUT so, a slice a resolve, the base moved on by eight slices' 32 KB every
            // eight): its texels where the 3D layout puts them (xenos_tiling.h tiled_offset_3d_32, as
            // the renderer reads such a texture), from the base of the slice's group of four (16 KB);
            // the renderer told by copy_dest_array kept set with the slice in bits 4-6 (z bit 2, the
            // group's parity, turns the layout's crossed bit: a slice of an odd group written as if even
            // put Rise of the Tomb Raider's LUT slices 4-7 of each eight out of place, its menus green).
            const u32 df = (info >> 7) & 0x3f, sfmt = (out.reg(CTX::color_info(out.resolve_source())) >> 16) & 0xf;
            if (!depth_source && (sfmt == 0 || sfmt == 1 || sfmt == 0xe) && (df == 6 || df == 36) && (dest_pitch & 0x3fff) == 32 && ((dest_pitch >> 16) & 0x3fff) <= 32) {
                if (!resolve_has_own_path(formats)) return fail(why, why_size, "a resolve into a 3D texture's slice with a conversion", info);
                general = false;
                out.reg_of(CTX::RB_COPY_DEST_BASE) = out.reg(CTX::RB_COPY_DEST_BASE) + (slice >> 2) * 16384;
                out.reg_of(CTX::RB_COPY_DEST_INFO) = (info & ~0x78u) | 8u | slice << 4;
                report_unmodelled("xenos draw", "a resolve into a 3D texture's slice (32-bit texels, 32x32 slices): by the 3D layout, by slice", slice);
            } else {
            const u32 offset = slice ? slice_stride((info >> 7) & 0x3f, dest_pitch & 0x3fff, (dest_pitch >> 16) & 0x3fff, true) * slice : 0;
            out.reg_of(CTX::RB_COPY_DEST_BASE) = out.reg(CTX::RB_COPY_DEST_BASE) + offset;
            out.reg_of(CTX::RB_COPY_DEST_INFO) = info & ~0x78u;
            report_unmodelled("xenos draw",
                              "a resolve into an array or 3D texture's slice: a 2D tiled surface at the slice's stride (the XDK's 3D tiling not modelled), by slice",
                              slice);
            }
        }
        if (!general && command == 0) {
            if ((info >> 24) & 1) return fail(why, why_size, "a raw resolve swapping red and blue", info);
            report_unmodelled("xenos draw", "a raw resolve: copied as a conversion (the same bits for the formats allowed)");
        }
        // The destination's format (Xenia's ColorFormat numbering): an 8:8:8:8 target's 8:8:8:8 (6), a
        // 32-bit float target's 32-bit float (k_32_FLOAT, 36): the same bits either way.
        // A depth target's words go out as they are (8:8:8:8, its number type unsigned normalised or
        // integer): depth in bits 8-31 (24-bit unsigned normalised, or 20e4 for D24FS8), stencil 0-7.
        if (depth_source) {
            if (((info >> 7) & 0x3f) != 6 || (((info >> 13) & 7) != 0 && ((info >> 13) & 7) != 2))
                return fail(why, why_size, "a depth resolve's format other than 8:8:8:8", info);
            report_unmodelled("xenos draw", "a depth resolve: the depth target's words (depth bits 8-31, stencil 0-7) as 8:8:8:8");
        }
        const u32 source_format = depth_source ? 0 : (out.reg(CTX::color_info(out.resolve_source())) >> 16) & 0xf;
        const u32 dest_format = (info >> 7) & 0x3f, number = (info >> 13) & 7;
        // A target the renderer keeps as half floats (16:16:16:16, fixed point or float; 2:10:10:10
        // float): into 16:16:16:16 (26), unsigned or signed normalised, 16:16:16:16 float (32), or
        // 2:10:10:10 (7) unsigned normalised, each value times 2^(the exponent bias, bits 16-21,
        // signed) first: the renderer converts them at retirement. A 16:16 target (fixed point or
        // float) into 16:16 (25), normalised, or 16:16 float (31).
        const bool wide_source = source_format == 2 || source_format == 3 || source_format == 4 || source_format == 5 ||
                                 source_format == 6 || source_format == 7 || source_format == 0xc;
        const bool two_source = source_format == 4 || source_format == 6;
        // A 32:32 float target (0xF): into 32:32 float (37), 32-bit float (36, red alone) or 16:16
        // float (31, each rounded to a half), the float number type (7), no bias or swap; the
        // renderer converts them (its pixels two 32-bit floats).
        const bool pair_source = source_format == 0xf;
        if (!general && pair_source) {
            if (!((dest_format == 37 || dest_format == 36 || dest_format == 31) && number == 7))
                return fail(why, why_size, "a 32:32 float target resolved into a format other than 32:32, 32 or 16:16 float", info);
            if ((info >> 24) & 1) return fail(why, why_size, "a 32:32 float resolve swapping red and blue", info);
            if ((info >> 16) & 0x3f) return fail(why, why_size, "a 32:32 float resolve's exponent bias", info);
            if (command == 0 && dest_format != 37) return fail(why, why_size, "a raw resolve of a 32:32 float target into another format", info);
            if (dest_format != 37)
                report_unmodelled("xenos draw", "a 32:32 float target resolved into 32-bit float (red) or 16:16 float (rounded to nearest even), by format", dest_format);
        }
        if (general) {
        } else if (two_source) {
            // Or into 16-bit float (30) or 16 (24, normalised): red alone, two bytes a texel (Skyrim's; the train ride of Red
            // Dead Redemption's opening, which had stopped here).
            if (!(((dest_format == 25 || dest_format == 24) && number <= 1) || ((dest_format == 31 || dest_format == 30) && number == 7)))
                return fail(why, why_size, "a 16:16 target resolved into a format other than 16:16 or 16 (normalised) or their floats", info);
            if ((info >> 24) & 1) return fail(why, why_size, "a 16:16 resolve swapping red and blue", info);
            if (command == 0 && !(source_format == 6 && dest_format == 31 && !((info >> 16) & 0x3f)))
                return fail(why, why_size, "a raw resolve of a 16:16 target into another format", info);
            report_unmodelled("xenos draw", "a 16:16 target's resolve: from the renderer's floats, converted on the GPU or CPU", info);
        } else if (wide_source) {
            // Also into 8:8:8:8 (6, Fable II's), 10:11:11 and 11:11:10 (16, 17: BioShock 2's), and into 16:16 or 16 (25, 24)
            // and their floats (31, 30), its first two components or its first. As each number type: unsigned or signed
            // normalised, or (2, 3) integers, what a value is times 2^bias (Far Cry 3's 16:16:16:16; State of Decay's
            // 2:10:10:10 times 1024, where the machine had stopped as its world was first drawn).
            const bool floats = dest_format == 32 || dest_format == 31 || dest_format == 30;
            const bool numbers = dest_format == 26 || dest_format == 25 || dest_format == 24 || dest_format == 7 || dest_format == 6 ||
                                 dest_format == 16 || dest_format == 17;
            if (!((floats && number == 7) || (numbers && number <= 3)))
                return fail(why, why_size, "a 16:16:16:16 or 2:10:10:10 float target resolved into another format", info);
            // Red and blue swapped (bit 24, Halo 3's 2:10:10:10 into 2:10:10:10): as the renderer converts.
            if ((info >> 24) & 1)
                report_unmodelled("xenos draw", "a 16:16:16:16 or 2:10:10:10 resolve swapping red and blue: red and blue exchanged before "
                                                "the conversion", info);
            if (command == 0 && !(source_format == 7 && dest_format == 32 && !((info >> 16) & 0x3f)))
                return fail(why, why_size, "a raw resolve of a 16:16:16:16 target into another format", info);
            report_unmodelled("xenos draw", "a 16:16:16:16 or 2:10:10:10 float target's resolve: from the renderer's floats (32-bit for fixed point where the device can, else halves), converted on the GPU or CPU", info);
        }
        const bool float_target = source_format == 0xe;
        // A 32-bit float target into 16-bit float (k_16_FLOAT, 30): each value rounded to a half, two
        // bytes a texel (the renderer converts them).
        const bool half_dest = !general && float_target && dest_format == 30;
        if (half_dest) {
            if (command == 0) return fail(why, why_size, "a raw resolve of a 32-bit float target into 16-bit float", info);
            report_unmodelled("xenos draw", "a 32-bit float target resolved into 16-bit float: rounded to nearest even", info);
        }
        // An 8:8:8:8 target (or its gamma one) into a 16-bit packed format, unsigned normalised:
        // 1:5:5:5 (3), 5:6:5 (4), 6:5:5 (5), 8:8 (10) or 4:4:4:4 (15), each component rounded to its
        // bits, two bytes a texel (Red Dead Redemption's 4:4:4:4 and 5:6:5, red and blue swapped);
        // or into 8 (2): its red byte, one byte a texel (Red Dead Redemption's too).
        const bool four_dest = !general && !depth_source && !wide_source && (source_format == 0 || source_format == 1) &&
                               (dest_format == 3 || dest_format == 4 || dest_format == 5 || dest_format == 10 || dest_format == 15);
        const bool eight_dest = !general && !depth_source && !wide_source && (source_format == 0 || source_format == 1) && dest_format == 2;
        // Or into 2:10:10:10 (7), unsigned normalised: red, green and blue widened to 10 bits, alpha
        // narrowed to 2, one word a texel (Dragon's Dogma's, red and blue swapped).
        const bool ten_dest = !general && !depth_source && !wide_source && (source_format == 0 || source_format == 1) && dest_format == 7 && number == 0;
        if (ten_dest) {
            if (command == 0) return fail(why, why_size, "a raw resolve of an 8:8:8:8 target into 2:10:10:10", info);
            report_unmodelled("xenos draw", "an 8:8:8:8 target resolved into 2:10:10:10: each component rounded to its bits (inferred)", info);
        }
        if (four_dest || eight_dest) {
            if (command == 0) return fail(why, why_size, "a raw resolve of an 8:8:8:8 target into a 16-bit or 8-bit format", info);
            if (four_dest)
                report_unmodelled("xenos draw", "an 8:8:8:8 target resolved into a 16-bit packed format: each component rounded to nearest (no source gives the chip's rounding), by format", dest_format);
            else
                report_unmodelled("xenos draw", "an 8:8:8:8 target resolved into 8: its red byte (red after any red-blue swap; inferred)", info);
        }
        if (!general && !depth_source && !wide_source && !pair_source && !half_dest && !four_dest && !eight_dest && !ten_dest && dest_format != (float_target ? 36u : 6u))
            return fail(why, why_size, float_target ? "a 32-bit float target resolved into a format other than 32-bit float"
                                                    : "a resolve's format other than 8:8:8:8", info);
        if (!general && float_target && ((info >> 24) & 1)) return fail(why, why_size, "a 32-bit float resolve swapping red and blue", info);
        // The number type (bits 13-15): unsigned normalised (0) for 8:8:8:8, float (7) for 32-bit float.
        if (!general && !depth_source && !wide_source && !pair_source && number != (float_target ? 7u : 0u)) return fail(why, why_size, "a resolve's number type", info);
        if (!general && !wide_source && ((info >> 16) & 0x3f)) return fail(why, why_size, "a resolve's exponent bias", info);
        if (((info >> 24) & 3) > 1) return fail(why, why_size, "a resolve's swap", info);
        if (!general && (info & 7) > 3) return fail(why, why_size, "a resolve's 64- or 128-bit endian swap", info);
        const u32 pitch = out.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff, height = (out.reg(CTX::RB_COPY_DEST_PITCH) >> 16) & 0x3fff;
        // A rectangle past the destination's pitch: its texels go where the tiled layout puts them,
        // past the macro tiles of the rectangle's rows (x's macro tile counts on from the row's).
        // BioShock Infinite resolves 16x16 blocks from x = 32 of a 512x16 target into 16x16
        // textures (pitch 32): with the rectangle at the same place in the destination, the base
        // Direct3D gives puts the block one macro tile on (inferred: the texture's address a
        // later fetch reads would settle it). Past its height the same, bands on from the
        // surface's: Ridge Racer 6 resolves 32x32 blocks from (208,312) of a 1440-wide target
        // into 64x40 textures (Xenia's notes give the destination as the source's rectangle at the
        // same place, its address the tiled layout's from the base, its height no bound).
        const u32 aligned_pitch = (pitch + 31) & ~31u;
        const bool past_height = out.rect_y + out.rect_h > ((height + 31) & ~31u);
        if (past_height)
            report_unmodelled("xenos draw", "a resolve rectangle past its destination's height: its texels where the tiled layout puts them, "
                                            "bands on from the surface's (Xenia's notes)");
        // A base off a 4 KB boundary (Just Cause's, 2 KB on): added to each texel's tiled offset, as
        // the renderer and retirement write them (inferred: no source gives the chip's address
        // arithmetic; a texture's base is 4 KB-aligned, so a fetch reads the rectangle shifted).
        if (out.reg(CTX::RB_COPY_DEST_BASE) & 3)
            return fail(why, why_size, "a resolve destination not on a 4-byte boundary", out.reg(CTX::RB_COPY_DEST_BASE));
        if (out.reg(CTX::RB_COPY_DEST_BASE) & 0xfff)
            report_unmodelled("xenos draw", "a resolve destination off a 4 KB boundary: the base added to each texel's tiled offset (inferred), "
                                            "by its offset in the page", out.reg(CTX::RB_COPY_DEST_BASE) & 0xfff);
        // The destination as it is: the rectangle is written into it, the rest kept. Where a
        // pending resolve's store covers it, only a rectangle over the whole surface may go on
        // without it (nothing of the old surface is kept). Its extent: from the base to the end
        // of the rectangle's last 32-row band (each band's bytes follow the one before it), not
        // the surface's height. A tiled resolve gives the whole surface's height and moves the
        // base down by whole bands for each tile: the 17559 kernel resolves a 1280x720 front
        // buffer as three 240-row tiles at bases 224 and 480 rows on, the last at 1fc9d000 with
        // 720 rows from there running past 512 MB. Past the pitch, to its last macro tile.
        // Its texels' size: the destination format's (8 one byte, the 16-bit formats two, 16:16:16:16
        // and 32:32 eight, the rest four).
        const u32 dest_log2 = texel_bytes_log2(dest_format);
        u32 dest_bytes = tiled_bytes_2d(pitch, past_height ? out.rect_y + out.rect_h : std::min(height, out.rect_y + out.rect_h), dest_log2);
        if (out.rect_x + out.rect_w > aligned_pitch) {
            report_unmodelled("xenos draw", "a resolve rectangle past its destination's pitch: its texels where the tiled layout puts them, "
                                            "macro tiles on from its rows' (inferred)");
            const u32 last = ((out.rect_y + out.rect_h - 1) >> 5) * (aligned_pitch >> 5) + ((out.rect_x + out.rect_w - 1) >> 5);
            dest_bytes = std::max(dest_bytes, (last + 1) << (10 + dest_log2));
        } else if (dest_log2 >= 2 && !past_height) {
            // A strip's last band ends with its own last tile (from 4 bytes a texel on, each 32x32 tile's bytes lie together): the
            // whole band from a strip's base runs on past its surface. Far Cry 3's surfaces lie one behind the other: each one's
            // second strip counted as written over the next one's first tiles, and dropped what was pending there.
            const u32 last = ((out.rect_y + out.rect_h - 1) >> 5) * (aligned_pitch >> 5) + ((out.rect_x + out.rect_w - 1) >> 5);
            const u32 written = (last + 1) << (10 + dest_log2), dest = out.reg(CTX::RB_COPY_DEST_BASE);
            static const bool strips = !(test_env("XBOX360_STRIP_PICTURES") && test_env("XBOX360_STRIP_PICTURES")[0] == '0');
            if (strips && written < dest_bytes &&
                std::ranges::any_of(unsettled, [&](const auto &p) { return u64{dest} + written < p.end && u64{dest} + dest_bytes > p.begin; }))
                dest_bytes = written;
        }
        // Into the renderer's GPU copy of its destination too (every kind allowed above): a texture
        // read from it before it is in RAM is decoded there (texture_pending). Over pending
        // resolves' destinations all kept so, their copies are carried on, joined into one (chain);
        // else it starts from the bytes captured here, and only a rectangle over the whole surface
        // may go on past another pending resolve's (nothing of the old surface is kept).
        // One that only touches a pending one's (ends where it begins, or begins where it ends) is
        // carried on with it too: the 17559 kernel resolves a 1280x720 front buffer as three bands,
        // the second's extent ending where the third begins, and a texture over the whole surface
        // (Dishonored reads it every frame) finds it in one copy (2026-12-09).
        const u32 dest = out.reg(CTX::RB_COPY_DEST_BASE);
        // A texture's whole (straddled): its bytes past the rectangle's are carried on, or captured, as any extent's are.
        bool whole_texture = false;
        if (resolves_kept && gpu_memory_on() && !(out.reg(CTX::RB_COPY_DEST_INFO) & 8))
            for (auto &t : straddled)
                if (t.left && t.address == dest && t.pitch == pitch && t.bytes > dest_bytes && u64{dest} + t.bytes <= ram_size)
                    --t.left, dest_bytes = t.bytes, whole_texture = true;
        bool overlapped = false, reached = false, same = true;
        // (And whether every one it reaches is kept, of one region: one copy of the renderer's.)
        bool one = true;
        u32 one_region = 0;
        for (const auto &p : unsettled) {
            const bool over = u64{dest} < p.end && u64{dest} + dest_bytes > p.begin;
            // (Touching one with no copy of the renderer's, a memory export's destination say, there is nothing to carry on: Just
            // Cause 2 exports up to where a target of its is resolved, 4 MB put into RAM each picture for it.)
            if (over || (p.gpu && (u64{dest} == p.end || u64{dest} + dest_bytes == p.begin))) {
                overlapped |= over;
                reached = true;
                same &= p.gpu;
                one &= p.kept && p.gpu && p.region && (!one_region || p.region == one_region);
                one_region = p.region;
            }
        }
        out.gpu_memory = gpu_memory_on();
        out.chain = out.gpu_memory && reached && same;
        if (overlapped && !out.chain && (out.rect_x || out.rect_y || out.rect_w < pitch || out.rect_h < height)) {
            out.needs_settle = true;
            out.needs_settle_why = "a resolve into part of a pending one's destination";
            out.needs_settle_begin = dest, out.needs_settle_end = dest + dest_bytes;
            return true;
        }
        i32 index = 0;
        // A rectangle over every texel its extent holds (from the origin, the pitch wide, to the
        // surface's last row or a band's end): the old bytes are all overwritten, none captured
        // (these had been about half of all the CP copied at BioShock Infinite's title screen,
        // ~1 GB a second).
        // Into a 3D texture's slice (RB_COPY_DEST_INFO bit 3, above): its group of four slices, a
        // quarter of which it writes.
        const bool slice3d = (out.reg(CTX::RB_COPY_DEST_INFO) & 8) != 0;
        if (slice3d) dest_bytes = 16384;
        out.dest_extent = dest_bytes;
        const bool covers = !slice3d && !whole_texture && !out.rect_x && !out.rect_y && out.rect_w >= pitch && out.rect_w <= aligned_pitch &&
                            (out.rect_h >= height || !(out.rect_h & 31)) && u64{dest} + dest_bytes <= ram_size;
        const part_timer timed_dest{out.capture_parts[3]};
        // Carried on in place (dest_left): the one copy it reaches spans its whole extent already. XBOX360_DEST_LEFT=0:
        // its old bytes captured whatever the renderer will do, as before 2026-12-19.
        static const bool leave = !(test_env("XBOX360_DEST_LEFT") && test_env("XBOX360_DEST_LEFT")[0] == '0');
        bool in_place = false;
        if (leave && !covers && !slice3d && resolves_kept && out.chain && one && one_region && u64{dest} + dest_bytes <= ram_size) {
            u64 lo = ~0ull, hi = 0;
            for (const auto &p : unsettled)
                if (p.region == one_region) lo = std::min<u64>(lo, p.begin), hi = std::max<u64>(hi, p.end);
            in_place = lo <= dest && u64{dest} + dest_bytes <= hi;
        }
        if (covers) out.memory.push_back({dest, {}});
        else if (in_place) {
            note_read(dest, dest_bytes); // (a dump's copy of it, as the capture's would have been)
            out.memory.push_back({dest, {}});
            out.dest_left = true;
        } else if (!copy_memory(ram, ram_size, out.reg(CTX::RB_COPY_DEST_BASE), dest_bytes, out, index, "a resolve's destination", why,
                                why_size)) {
            const size_t used = std::strlen(why);
            std::snprintf(why + used, why_size - used, " (pitch %u, height %u, rectangle %u,%u %ux%u, info %08x)", pitch, height,
                          out.rect_x, out.rect_y, out.rect_w, out.rect_h, info);
            return false;
        }
        // A picture kept for texture_links: an 8:8:8:8 target's (its red and blue swapped, where
        // the resolve swaps them, by the view the renderer binds) or a 32-bit float one's.
        // A depth resolve's where the renderer keeps the destination in GPU memory (its encode there writes the picture
        // too: each texel as a 24:8 texture of the bytes decodes it), a 2D destination; XBOX360_DEPTH_PICTURES=0: none
        // (a draw reading it has it decoded from the copy's bytes).
        // Not a 64-bit target's (converted on the CPU).
        // The picture is the destination surface's whole size, each resolve's rectangle at its place (composed links):
        // only where the rectangle lies within it and the surface is no larger than 2560x2560.
        static const bool depth_pictures = !(test_env("XBOX360_DEPTH_PICTURES") && test_env("XBOX360_DEPTH_PICTURES")[0] == '0');
        const bool depth_picture = depth_source && depth_pictures && out.gpu_memory && !(out.reg(CTX::RB_COPY_DEST_INFO) & 8);
        out.strip_of = 0, out.strip_only = false;
        // (None of a 3D texture's slice: only flat textures read pictures. Rise of the Tomb Raider makes its 32x32x32 colour table anew
        // each frame, a resolve a slice, each copied into a picture first.)
        out.keep_picture = !slice3d && !general && !two_of_four && (!depth_source || depth_picture) && !wide_source && !pair_source && !half_dest && !four_dest && !eight_dest && height &&
                           out.rect_x + out.rect_w <= pitch && out.rect_y + out.rect_h <= height && u64{pitch} * height <= 2560ull * 2560ull;
    }
    out.what = render_command::kind::resolve;
    recorded = true;
    return true;
}
} // namespace
