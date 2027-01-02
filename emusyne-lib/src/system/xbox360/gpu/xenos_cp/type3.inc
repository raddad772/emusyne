bool core::type3(stream &s, u32 header, bool &held, char *why, size_t why_size) {
    const u32 opcode = (header >> 8) & 0x7f, count = ((header >> 16) & 0x3fff) + 1;
    watching_opcode = opcode;
    if (left(s) < count) {
        std::snprintf(why, why_size, "Xenos CP: a type-3 packet (opcode %02x, %u words) with %u left", opcode, count, left(s));
        return false;
    }
    const stream begin = s;
    auto word = [&](u32 &v) { return read(s, v, why, why_size); };
    // The packet's words not read yet: passed over, so that the next packet starts where it should.
    // (They are there: left(s) was at least `count`.)
    const auto pass_over = [&s](u32 words) { s.at = s.ring ? (s.at + words) % s.size : s.at + words; };
    auto skip_rest = [&] {
        if (const u32 taken = left(begin) - left(s); taken < count) pass_over(count - taken);
        return true;
    };
    // Bit 0: predicated on the bins (Xenia): skipped unless BIN_SELECT and BIN_MASK share a bit.
    if ((header & 1) && !(bin_select & bin_mask)) {
        ++skipped_since;
        if (draw_trace && tracing.load(std::memory_order_relaxed))
            std::fprintf(stderr, "[xenos draw] skipped by bins: opcode %02x, mask %016llx select %016llx\n", opcode,
                         static_cast<unsigned long long>(bin_mask), static_cast<unsigned long long>(bin_select));
        pass_over(count);
        return true;
    }
    // XBOX360_RESOLVE_TRACE=3 in the traced frames: every packet.
    static const bool packet_trace = test_env("XBOX360_RESOLVE_TRACE") && test_env("XBOX360_RESOLVE_TRACE")[0] == '3';
    if (packet_trace && tracing.load(std::memory_order_relaxed))
        std::fprintf(stderr, "[xenos cp] %.3f ms packet %02x, %u words\n", trace_ms(), opcode, count);
    if (opcode != WAIT_REG_MEM && opcode != NOP) just_interrupted = false;
    switch (opcode) {
        case NOP:
        case ME_INIT:
        case WAIT_FOR_IDLE:
        case CONTEXT_UPDATE:
        case INVALIDATE_STATE:
            if (opcode != NOP)
                report_unmodelled("xenos CP", "a packet taken with no effect modelled: ME_INIT, WAIT_FOR_IDLE, CONTEXT_UPDATE or INVALIDATE_STATE (by opcode)", opcode);
            if (opcode == WAIT_FOR_IDLE) chip_waited(true);
            pass_over(count);
            return true;
        case VIZ_QUERY: {
            // A visibility query's start or end (its id and flags in the word; Red Dead Redemption's):
            // the chip tests the draws between against depth and keeps whether any sample passed,
            // for draws predicated on it to skip. Not modelled: taken with no effect, so every one
            // counts as visible and nothing predicated on it is skipped (Xenia's default too, its
            // occlusion_query_viz off): all drawn, correct but slower.
            u32 v = 0;
            for (u32 n = 0; n < count; ++n)
                if (!word(v)) return false;
            report_unmodelled("xenos CP", "VIZ_QUERY: visibility queries not modelled: each counts as visible, nothing predicated on one skipped (by its first word's low byte)", v & 0xff);
            return true;
        }
        case INDIRECT_BUFFER:
        case INDIRECT_BUFFER_PFD: {
            u32 address = 0, dwords = 0;
            if (count != 2 || !word(address) || !word(dwords)) {
                if (count != 2) std::snprintf(why, why_size, "Xenos CP: INDIRECT_BUFFER of %u words, not 2", count);
                return false;
            }
            return indirect(address, dwords & 0xfffff, held, why, why_size);
        }
        case WAIT_REG_MEM:
        case COND_WRITE: {
            u32 info = 0, poll = 0, ref = 0, mask = 0, wait_or_reg = 0, data = 0;
            if (!word(info) || !word(poll) || !word(ref) || !word(mask) || !word(wait_or_reg)) return false;
            if (opcode == COND_WRITE && !word(data)) return false;
            const auto passes = [&](u32 value) {
                value &= mask;
                switch (info & 7) {
                    case 0: return false;
                    case 1: return value < ref;
                    case 2: return value <= ref;
                    case 3: return value == ref;
                    case 4: return value != ref;
                    case 5: return value >= ref;
                    case 6: return value > ref;
                    default: return true;
                }
            };
            u32 v = 0;
            if (info & 0x10) {
                // Waits for the renderer only where the word may be its to write: in a pending
                // resolve's destination, or a write handed to it (a fence the GPU waits on itself).
                u32 at = 0;
                if (!physical(poll, at, why, why_size)) return false;
                static const bool every_poll = test_env("XBOX360_POLL_SETTLE") != nullptr;
                bool resolve = false;
                for (const auto &p : pending) resolve |= at < p.end && at + 4 > p.begin;
                if (resolve && keep_resolves) {
                    // A kept resolve's word: its range into RAM (the poll reads it there).
                    if (!release_kept(at & ~0xfffu, (at & ~0xfffu) + 0x1000, why, why_size, 5)) return false;
                    // Its page now RAM's: nothing of a kept one's to wait for. (Halo 3 polls a word in memory an old picture had
                    // covered and the CPU had taken back; by the surface's range alone each poll waited for every draw handed
                    // over, ~10 ms a picture.)
                    resolve = false;
                    for (const auto &p : pending) resolve |= !p.kept && at < p.end && at + 4 > p.begin;
                }
                std::vector<pending_surface> polled;
                static const bool poll_log = test_env("XBOX360_POLL_LOG") != nullptr;
                if (poll_log)
                    for (const auto &p : pending)
                        if (at < p.end && at + 4 > p.begin) polled.push_back(p);
                const auto later = deferred_writes.find(at & ~3u);
                const bool theirs = every_poll || deferred_overflow || resolve || later != deferred_writes.end();
                // A word only the renderer's later write sets, to a value that passes: on the
                // hardware the CP waits until the work before that write is done, and the ring's
                // next commands run after it there anyway; passed now. (A value that does not pass
                // is waited for and read, in case the CPU writes the word meanwhile.)
                // One of the CP's own still to be written (a fence of its own, its message to a callback): passed by it, the ring's
                // next words then wait for what it waits for; or not, and held until it is there.
                const late_write *own = !every_poll && !resolve && !renderer_writes_later && chip_waits() ? still_to_write(at & ~3u) : nullptr;
                // The answer to the message of the INTERRUPT just before: read on without it (answers).
                static const bool ahead = !(test_env("XBOX360_READ_AHEAD") && test_env("XBOX360_READ_AHEAD")[0] == '0');
                const bool asked = !answers.empty() && answers.back().at == at && (!own || own->answers < answers_asked);
                if (ahead && opcode == WAIT_REG_MEM && chip_waits() && !resolve && !every_poll && (asked || (own && just_interrupted && !passes(gpu_swap(own->word, poll)) &&
                                                                                                            answers.size() < ANSWERS_AHEAD && !late_interrupts.empty()))) {
                    if (!asked) {
                        answers.push_back({at, (info & 7) | (poll & 3) << 8, ref, mask, writes_said, interrupts_said});
                        ++answers_asked;
                        note_tells();
                    }
                    just_interrupted = false;
                    return skip_rest();
                }
                if (own) {
                    v = gpu_swap(own->word, poll);
                    if (passes(v)) {
                        if (own->job) waited_job = std::max(waited_job, own->job);
                        else waited_batch = true;
                    }
                } else if (!every_poll && !deferred_overflow && !resolve && later != deferred_writes.end() && passes(gpu_swap(later->second, poll))) {
                    v = gpu_swap(later->second, poll);
                    ++polls_assumed;
                    static const bool count_reasons = test_env("XBOX360_WAIT_REASONS") != nullptr;
                    if (count_reasons) {
                        const std::lock_guard held(wait_reasons_lock);
                        ++wait_reasons["(not waited: a memory poll passed on the renderer's later write)"].count;
                    }
                } else {
                    // The reason by case (XBOX360_WAIT_REASONS): a pending resolve's destination, the
                    // writes list overflowed, or the renderer's later write not passing (its distance
                    // from the reference).
                    char reason[160] = "a memory poll";
                    if (resolve) std::snprintf(reason, sizeof reason, "a memory poll (in a pending resolve's destination)");
                    else if (deferred_overflow) std::snprintf(reason, sizeof reason, "a memory poll (the later writes' list overflowed)");
                    else if (later != deferred_writes.end())
                        std::snprintf(reason, sizeof reason, "a memory poll (function %u; the reference less the renderer's later write %d)", info & 7,
                                      std::clamp(static_cast<i32>(ref - (gpu_swap(later->second, poll) & mask)), -999, 999));
                    if ((theirs && !settle_pending(reason, why, why_size)) || !ram_read(poll, v, why, why_size)) return false;
                    // XBOX360_POLL_LOG=n: the first n polls that waited or read RAM, and what they found.
                    static long poll_log = test_env("XBOX360_POLL_LOG") ? std::atol(test_env("XBOX360_POLL_LOG")) : 0;
                    if (poll_log > 0 && theirs) {
                        --poll_log;
                        for (const auto &p : polled)
                            std::fprintf(stderr, "[xenos cp] poll %08x: a pending surface's, %08x to %08x, pitch %u, height %u, rectangle %u,%u %ux%u%s%s\n", poll, p.begin, p.end,
                                         p.pitch, p.height, p.rect_x, p.rect_y, p.rect_w, p.rect_h, p.kept ? ", kept" : "", p.hollow ? ", hollow" : "");
                        std::fprintf(stderr, "[xenos cp] poll %08x (function %u, reference %08x, mask %08x)%s: %s; read %08x, %s\n", poll, info & 7, ref,
                                     mask, opcode == COND_WRITE ? " a COND_WRITE" : "", theirs ? reason : "not the renderer's", v & mask,
                                     passes(v) ? "passes" : "holds");
                    }
                }
            } else if (!read_register(poll, v, why, why_size)) {
                return false;
            }
            if (!(info & 0x10) && poll == REG::COHER_STATUS_HOST && passes(v)) chip_waited(false);
            const bool match = passes(v) && !(opcode == WAIT_REG_MEM && pictures_ahead());
            v &= mask;
            if (opcode == WAIT_REG_MEM && draw_trace && tracing.load(std::memory_order_relaxed))
                std::fprintf(stderr, "[xenos cp] %.3f ms WAIT_REG_MEM %s %08x = %08x (mask %08x, function %u, reference %08x): %s\n",
                             trace_ms(), (info & 0x10) ? "memory" : "register", poll, v, mask, info & 7, ref, match ? "passes" : "holds");
            if (opcode == WAIT_REG_MEM) {
                if (hold_log < 0) {
                    const char *v = test_env("XBOX360_HOLD_LOG");
                    hold_log = v ? std::atol(v) : 0;
                    if (const char *comma = v ? std::strchr(v, ',') : nullptr) hold_skip = std::atol(comma + 1);
                }
                if (hold_log > 0) {
                    const auto now = std::chrono::steady_clock::now();
                    if (!match && !holding) {
                        holding = true;
                        hold_since = now;
                        hold_poll = poll;
                    } else if (match && holding && poll == hold_poll) {
                        holding = false;
                        const auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
                        if (hold_skip > 0) --hold_skip;
                        else {
                            --hold_log;
                            std::fprintf(stderr, "[xenos cp] held on %08x (function %u, reference %08x) %.3f ms; the last interrupt raised %.3f ms before it passed\n",
                                         poll, info & 7, ref, ms(now - hold_since), ms(now - interrupt_raised));
                        }
                    }
                }
                if (!match) {
                    held = true;
                    report_unmodelled("xenos CP", "a WAIT_REG_MEM holds the ring (tried again at each write pointer and millisecond)");
                }
                return skip_rest();
            }
            if (!match) return skip_rest();
            if (info & 0x100) return ram_write(wait_or_reg, data, why, why_size) && skip_rest();
            return write_register(wait_or_reg, data, why, why_size) && skip_rest();
        }
        case REG_RMW: {
            u32 info = 0, and_mask = 0, or_mask = 0, v = 0, other = 0;
            if (!word(info) || !word(and_mask) || !word(or_mask) || !read_register(info & 0x1fff, v, why, why_size)) return false;
            if (info >> 31) {
                if (!read_register(and_mask & 0x1fff, other, why, why_size)) return false;
                v &= other;
            } else {
                v &= and_mask;
            }
            if ((info >> 30) & 1) {
                if (!read_register(or_mask & 0x1fff, other, why, why_size)) return false;
                v |= other;
            } else {
                v |= or_mask;
            }
            return write_register(info & 0x1fff, v, why, why_size) && skip_rest();
        }
        case REG_TO_MEM: {
            u32 reg = 0, address = 0, v = 0;
            return word(reg) && word(address) && read_register(reg, v, why, why_size) && ram_write(address, v, why, why_size) && skip_rest();
        }
        case MEM_WRITE: {
            u32 address = 0;
            if (!word(address)) return false;
            for (u32 n = 1; n < count; ++n, address += 4) {
                u32 v = 0;
                if (!word(v) || !ram_write(address, v, why, why_size)) return false;
            }
            return true;
        }
        case EVENT_WRITE: {
            u32 initiator = 0;
            if (!word(initiator)) return false;
            if (count != 1) {
                std::snprintf(why, why_size, "Xenos CP: EVENT_WRITE with an address (%u words): where it writes has no source", count);
                return false;
            }
            report_unmodelled("xenos CP", "EVENT_WRITE: its event kept in VGT_EVENT_INITIATOR, no event modelled (by event)", initiator & 0x3f);
            return write_register(REG::VGT_EVENT_INITIATOR, initiator & 0x3f, why, why_size);
        }
        case EVENT_WRITE_EXT: {
            // A screen-extent event: the area previous draws touched, six 16-bit values (x and y in
            // 8-pixel units, then z) at the address, swapped by its low bits. No draw's pixels are
            // tracked: the whole range, as Xenia writes it (0-1024 for x and y, 0-1 for z), which
            // only widens what Direct3D resolves. Neither freedreno's Adreno 2xx packet list nor any
            // other source gives what the hardware writes or when it resets its extents: a capture
            // of a real console's values after a known draw would settle it.
            // Written at once: the values owe nothing to the renderer's work. Made after it (as other
            // CPU-visible writes are in real time), they landed late: Direct3D's predicated tiling
            // sets each draw's bin mask from them, and in runs of frames every draw of the lower
            // tiles kept the first tile's mask, so those tiles resolved their clear: partly drawn
            // frames, the top 240 rows of 720 alone (the dashboard's boot animation: 8 to 11 of 41
            // stills before, none after; the GUI, which composes without waiting, showed more).
            u32 initiator = 0, address = 0;
            if (count != 2 || !word(initiator) || !word(address)) {
                if (count != 2) std::snprintf(why, why_size, "Xenos CP: EVENT_WRITE_EXT of %u words, not 2", count);
                return false;
            }
            report_unmodelled("xenos CP", "EVENT_WRITE_EXT: the screen extents written as the whole range (no draw's pixels tracked; Xenia's)");
            const u32 mode = address & 3, at = address & ~3u;
            static constexpr u16 EXTENTS[6] = {0, 8192 >> 3, 0, 8192 >> 3, 0, 1};
            // Not told to the machine as a write a parked thread may wait on (port.memory_written): no CPU waits on a
            // draw's extents, and Red Dead Redemption's ~50,000 a second (three words each) ended its D3D wait's park
            // ~150,000 times a second, its core never asleep.
            quiet_writes = true;
            for (u32 n = 0; n < 3; ++n)
                if (!ram_write((at + 4 * n) | mode, u32{EXTENTS[2 * n]} | u32{EXTENTS[2 * n + 1]} << 16, why, why_size, true)) {
                    quiet_writes = false;
                    return false;
                }
            quiet_writes = false;
            return write_register(REG::VGT_EVENT_INITIATOR, initiator & 0x3f, why, why_size);
        }
        case EVENT_WRITE_ZPD: {
            // An occlusion query's sample counts (Xenia's notes, documentation only): Direct3D
            // points RB_SAMPLE_COUNT_ADDR (0x2325, by the R6xx-style map RB_COPY_* follow) at a
            // block of eight counts (total, Z fail, Z pass and stencil fail, each an A and a B
            // word, little-endian: the readers swap them), and the GPU writes its running counts
            // there. A query's samples are its end block's counts less its begin block's: Direct3D
            // marks an end block's pass counts 0xFFFFFEED first and waits for the GPU's to replace
            // them; Dishonored's own query pool (its 17559 title: marked whole at 0x82742CDC, read
            // at 0x82742B18) marks every block and takes each query's end from the next query's
            // begin, adding the pass words A and B over the blocks of each. A fixed SAMPLES in each
            // marked block (to 2026-12-09) made every one of Dishonored's queries end at none
            // passed: whatever the camera did not stand in went undrawn after its first frame (the
            // boat ride's two men among them).
            // Counted by the renderer where it can (renderer_port::counts_samples): the draws after
            // each write (core::zpd_open) in host occlusion queries, the block written when the
            // draws before it are done, as the GPU's own. Else (and with XBOX360_ZPD_SAMPLES) each
            // event adds SAMPLES drawn and passed, none failed: every query ends visible.
            u32 initiator = 0;
            if (count != 1 || !word(initiator)) {
                if (count != 1) std::snprintf(why, why_size, "Xenos CP: EVENT_WRITE_ZPD of %u words, not 1", count);
                return false;
            }
            static const bool fixed = test_env("XBOX360_ZPD_SAMPLES") != nullptr;
            const bool counted = renderer.counts_samples && renderer.flush && !fixed;
            if (!counted)
                report_unmodelled("xenos CP", "EVENT_WRITE_ZPD: occlusion queries not counted: the running counts written, 1000 samples more drawn and passed at each event, none failed (every query visible)");
            u32 block = 0;
            if (!read_register(0x2325, block, why, why_size)) return false;
            if (block) {
                constexpr u32 MARKER = 0xfffffeedu, SAMPLES = 1000;
                // XBOX360_ZPD_LOG=n[,frame]: the first n queries' blocks as the CP finds them (from that
                // frame on).
                static long zpd_log = test_env("XBOX360_ZPD_LOG") ? std::atol(test_env("XBOX360_ZPD_LOG")) : 0;
                static const u64 zpd_log_from = [] {
                    const char *e = test_env("XBOX360_ZPD_LOG");
                    const char *comma = e ? std::strchr(e, ',') : nullptr;
                    return comma ? std::strtoull(comma + 1, nullptr, 0) : 0ull;
                }();
                // XBOX360_ZPD_LOG_BLOCK=hex: only that block's (its address as the event gives it, less the
                // endian bits).
                static const u32 zpd_log_block = test_env("XBOX360_ZPD_LOG_BLOCK") ? static_cast<u32>(std::strtoul(test_env("XBOX360_ZPD_LOG_BLOCK"), nullptr, 16)) : 0;
                if (zpd_log > 0 && frame.load(std::memory_order_relaxed) >= zpd_log_from && (!zpd_log_block || (block & ~3u) == zpd_log_block)) {
                    --zpd_log;
                    std::fprintf(stderr, "[xenos zpd] frame %llu initiator %08x block %08x:", static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                                 initiator, block);
                    for (u32 n = 0; n < 8; ++n) {
                        u32 v = 0;
                        if (!ram_read(block + 4 * n, v, why, why_size)) return false;
                        std::fprintf(stderr, " %08x", v);
                    }
                    if (counted) std::fprintf(stderr, " (%u draws counted since the last%s)\n", zpd_draws, zpd_missed ? ", some not" : "");
                    else std::fprintf(stderr, " (count before %08x)\n", zpd_count);
                }
                if (counted) {
                    // Total and Z pass the samples the renderer counted (none fail, the stencil's
                    // nor Z's: not counted), written by the host GPU after the draws before it, as
                    // the Xenos writes them (the renderer's count pass, guest RAM imported), else at
                    // the draws' retirement (query_write).
                    u32 at = 0;
                    if (!physical(block, at, why, why_size)) return false;
                    // The CP's own writes into the block still waiting (late_writes) made now: Direct3D marks a query's
                    // end block by the CP just before this event, and a mark made after the GPU had written the counts
                    // left the query unfinished for ever (Batman: Arkham City after its logos; the renderer's own late
                    // writes have the same care, for Mirror's Edge: its write_after).
                    std::erase_if(late_writes, [&](const late_write &w) {
                        if (w.at < at || w.at >= at + 32) return false;
                        u8 *p = port.ram + w.at;
                        for (u32 i = 0; i < 4; ++i) p[i] = static_cast<u8>(w.word >> (8 * i));
                        deferred_writes.erase(w.at & ~3u);
                        return true;
                    });
                    query_write &z = commands.query();
                    z.at = at;
                    z.endian = block & 3;
                    z.extra = zpd_missed ? SAMPLES : 0;
                    z.frame = static_cast<u32>(frame.load(std::memory_order_relaxed));
                    // XBOX360_ZPD_COMPARE=0: written whatever stands there.
                    static const bool compare = !(test_env("XBOX360_ZPD_COMPARE") && test_env("XBOX360_ZPD_COMPARE")[0] == '0');
                    while (!zpd_waiting.empty() && (zpd_lines.full() || (zpd_waiting.front().job && (!renderer.finished || renderer.finished(renderer.context, zpd_waiting.front().job)))))
                        zpd_waits_no_more();
                    z.compare = compare && u64{at} + 32 <= port.ram_size;
                    z.earlier = zpd_waits_over(at);
                    if (z.compare) {
                        // (Read as the CP reads: what a kept resolve still owes these bytes is in RAM then.)
                        for (u32 n = 0, v = 0; n < 8; ++n)
                            if (!ram_read((block & ~3u) + 4 * n, v, why, why_size)) return false;
                        std::memcpy(z.was.data(), port.ram + at, 32);
                    }
                    zpd_waits(at);
                    zpd_open = zpd_unhanded = jobs_unsettled = true;
                    zpd_missed = false;
                    zpd_draws = 0;
                    if (batch_full() && !hand_over(false, why, why_size)) return false;
                    return write_register(REG::VGT_EVENT_INITIATOR, initiator & 0x3f, why, why_size);
                }
                // XBOX360_ZPD_SAMPLES=n (a bisecting aid): n samples each event, not 1000.
                static const u32 step = test_env("XBOX360_ZPD_SAMPLES") ? static_cast<u32>(std::strtoul(test_env("XBOX360_ZPD_SAMPLES"), nullptr, 0)) : SAMPLES;
                zpd_count += step;
                // Never the marker as the CPU reads it, or the query would look unfinished.
                if (std::byteswap(gpu_swap(zpd_count, block)) == MARKER) zpd_count += step;
                const std::array<u32, 8> out{zpd_count, 0, 0, 0, zpd_count, 0, 0, 0};
                // XBOX360_ZPD_NOW=1 (a bisecting aid): the counts in RAM at once, not after the
                // renderer's work before them.
                static const bool now = test_env("XBOX360_ZPD_NOW") != nullptr;
                for (u32 n = 0; n < 8; ++n)
                    if (!ram_write(block + 4 * n, out[n], why, why_size, now)) return false;
            }
            return write_register(REG::VGT_EVENT_INITIATOR, initiator & 0x3f, why, why_size);
        }
        case EVENT_WRITE_SHD: {
            u32 initiator = 0, address = 0, v = 0;
            if (!word(initiator) || !word(address) || !word(v)) return false;
            if (initiator >> 31) {
                // Its counter in place of the value: the GPU's clock count, a guess the guest's use
                // fits (no source documents the counter; Xenia's notes guess a vertical blank count).
                // The 17559 dashboard's Direct3D (in XAM) writes it at each frame's start and end
                // into a ring (0xDEADBEEF as the packet's value), takes end less start as the
                // frame's GPU time, and subtracts that from a GPU performance counter's delta over
                // the frame, so it counts what those count: GPU clocks.
                if (!port.gpu_clocks) {
                    std::snprintf(why, why_size, "Xenos CP: EVENT_WRITE_SHD writing its counter (initiator %08x, to %08x): no GPU clock connected",
                                  initiator, address);
                    return false;
                }
                report_unmodelled("xenos CP", "EVENT_WRITE_SHD's counter (initiator bit 31): the GPU's 500 MHz clock count, low 32 bits (inferred from its use)");
                v = static_cast<u32>(port.gpu_clocks(port.context));
            } else {
                // The shaders' done event: nothing is drawn, so done at once, and its value written.
                report_unmodelled("xenos CP", "EVENT_WRITE_SHD: the shaders done at once (nothing drawn), the value written");
            }
            return write_register(REG::VGT_EVENT_INITIATOR, initiator & 0x3f, why, why_size) && event_write(address, v, why, why_size) && skip_rest();
        }
        case SET_CONSTANT:
        case LOAD_ALU_CONSTANT: {
            u32 first = 0, address = 0, dwords = 0, base = 0;
            if (opcode == LOAD_ALU_CONSTANT) {
                if (!word(address)) return false;
                address &= 0x3fffffff;
            }
            if (!word(first)) return false;
            if (opcode == LOAD_ALU_CONSTANT && !word(dwords)) return false;
            if (!constant_base((first >> 16) & 0xff, base)) {
                std::snprintf(why, why_size, "Xenos CP: %s of type %u: not one of the five known", opcode == SET_CONSTANT ? "SET_CONSTANT" : "LOAD_ALU_CONSTANT", (first >> 16) & 0xff);
                return false;
            }
            u32 index = base + (first & 0x7ff);
            if (opcode == SET_CONSTANT) return write_registers(s, index, count - 1, why, why_size);
            if (base == 0x4000 && load_coming(address, index - base, dwords & 0xfff)) return skip_rest();
            if (!land_pending(address, 4 * (dwords & 0xfff), "constants loaded from memory", why, why_size)) return false;
            if (const u32 n = dwords & 0xfff; n && !(address & 3) && port.ram && u64{address} + 4ull * n <= port.ram_size) {
                stream there{address, 0, 0, n, 2, false, words_of(address, n)}; // (all at once, as the ring's)
                return write_registers(there, index, n, why, why_size) && skip_rest();
            }
            for (u32 n = 0; n < (dwords & 0xfff); ++n, ++index) {
                u32 v = 0;
                if (!ram_read((address + 4 * n) | 2, v, why, why_size) || !write_register(index, v, why, why_size)) return false;
            }
            return skip_rest();
        }
        case SET_CONSTANT2:
        case SET_SHADER_CONSTANTS: {
            u32 first = 0;
            if (!word(first)) return false;
            return write_registers(s, first & 0xffff, count - 1, why, why_size);
        }
        case IM_LOAD:
        case IM_LOAD_IMMEDIATE: {
            u32 first = 0, start_size = 0;
            if (!word(first) || !word(start_size)) return false;
            const u32 type = opcode == IM_LOAD ? first & 3 : first;
            if (type > 1 || (start_size >> 16)) {
                std::snprintf(why, why_size, "Xenos CP: %s of shader type %u from %u: only vertex (0) and pixel (1) from 0 are known",
                              opcode == IM_LOAD ? "IM_LOAD" : "IM_LOAD_IMMEDIATE", type, start_size >> 16);
                return false;
            }
            // The shader's words, for the renderer: from the packet, or from memory (IM_LOAD; read as
            // 8-in-32 words, as the ring's are: no source gives its swap).
            if (opcode == IM_LOAD_IMMEDIATE && (start_size & 0xffff) > count - 2) {
                std::snprintf(why, why_size, "Xenos CP: IM_LOAD_IMMEDIATE of %u words in a packet of %u", start_size & 0xffff, count);
                return false;
            }
            // One met before, its words still those: that one, not copied, hashed and looked for again (each draw loads two).
            const u32 length_words = start_size & 0xffff, from = first & ~3u;
            if (opcode == IM_LOAD && !land_pending(from, 4 * length_words, "a shader loaded from memory", why, why_size)) return false;
            const u8 *lies = opcode == IM_LOAD_IMMEDIATE ? in_place(s, length_words)
                             : port.ram && u64{from} + 4ull * length_words <= port.ram_size ? port.ram + from : nullptr;
            const u32 swap_as = opcode == IM_LOAD_IMMEDIATE ? s.swap & 3 : 2;
            if (swap_as != 2 || !length_words) lies = nullptr;
            met_shader &met = met_shaders[lies ? ((static_cast<u64>(lies - port.ram) >> 2) * 0x9E3779B97F4A7C15ull ^ type) >> 54 : 0];
            if (lies && met.shader && met.lies == lies && met.type == type && met.shader->words.size() == length_words) {
                if (!std::memcmp(lies, met.bytes.get(), size_t{4} * length_words)) {
                    if (loaded[type] != met.shader) loaded[type] = met.shader;
                    if (opcode == IM_LOAD_IMMEDIATE) s.at = s.ring ? (s.at + length_words) % s.size : s.at + length_words;
                    return skip_rest();
                }
            }
            std::vector<u32> words(length_words);
            for (u32 &w : words) {
                if (opcode == IM_LOAD_IMMEDIATE) {
                    if (!word(w)) return false;
                } else if (!ram_read((first & ~3u) + 4 * static_cast<u32>(&w - words.data()) | 2, w, why, why_size)) {
                    return false;
                }
            }
            if (opcode == IM_LOAD) report_unmodelled("xenos CP", "IM_LOAD from memory: its words read as 8-in-32 (inferred)");
            std::array<u32, 6> head{};
            for (size_t i = 0; i < head.size() && i < words.size(); ++i) head[i] = words[i];
            const size_t length = words.size();
            loaded[type] = load_shader(type == 1, std::move(words));
            if (lies) {
                met = {lies, type, loaded[type], std::make_unique_for_overwrite<u8[]>(size_t{4} * length_words)};
                for (u32 n = 0; loaded[type] && n < length_words; ++n) { // (the words read above, not memory again: it may have been written since)
                    const u32 v = gpu_swap(loaded[type]->words[n], 2);
                    std::memcpy(met.bytes.get() + 4 * n, &v, 4);
                }
            }
            // A shader that does not parse: where it came from, said at its load (the draw that meets it stops the
            // machine later). Far Cry 3 now and then loads one of zeros or garbage words.
            if (loaded[type] && !loaded[type]->parsed) {
                static std::atomic<u32> told{0};
                if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
                    std::fprintf(stderr, "[xenos cp] frame %llu: a %s shader that does not parse, %s %zu words%s%08x; its first words %08x %08x %08x %08x %08x %08x: %s\n",
                                 static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), type ? "pixel" : "vertex",
                                 opcode == IM_LOAD ? "IM_LOAD of" : "IM_LOAD_IMMEDIATE of", length, opcode == IM_LOAD ? " from " : " in the packet; type word ",
                                 opcode == IM_LOAD ? first & ~3u : first, head[0], head[1], head[2], head[3], head[4], head[5], loaded[type]->refused);
                    if (opcode == IM_LOAD) {
                        const auto began = std::chrono::steady_clock::now();
                        for (const u32 wait_ms : {0u, 1u, 20u}) {
                            if (wait_ms) std::this_thread::sleep_until(began + std::chrono::milliseconds(wait_ms));
                            std::vector<u32> again(length);
                            bool read = true;
                            char error[240];
                            for (size_t n = 0; n < length && read; ++n) read = ram_read(from + 4 * static_cast<u32>(n) | 2, again[n], error, sizeof error);
                            size_t differ = 0, first_differ = 0;
                            for (size_t n = length; n-- > 0;)
                                if (again[n] != loaded[type]->words[n]) ++differ, first_differ = n;
                            std::fprintf(stderr, "[xenos cp]   read again after %.1f ms: %zu words differ%s%s\n",
                                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count(), differ,
                                         differ ? (", the first at " + std::to_string(first_differ)).c_str() : "",
                                         differ ? parse_shader(type == 1, std::move(again))->parsed ? "; they parse now" : "; still not one" : "");
                        }
                        if (port.page_story)
                            for (u32 page = from & ~4095u; page < from + 4 * static_cast<u32>(length); page += 4096) {
                                char story[1024];
                                port.page_story(port.context, page, story, sizeof story);
                                std::fprintf(stderr, "[xenos cp]   %s\n", story);
                            }
                    }
                }
            }
            return skip_rest();
        }
        case SET_BIN_MASK_LO: case SET_BIN_MASK_HI: case SET_BIN_SELECT_LO: case SET_BIN_SELECT_HI: {
            u32 v = 0;
            if (!word(v)) return false;
            u64 &target = opcode <= SET_BIN_MASK_HI ? bin_mask : bin_select;
            const u32 shift = (opcode == SET_BIN_MASK_HI || opcode == SET_BIN_SELECT_HI) ? 32 : 0;
            target = (target & ~(0xffffffffull << shift)) | (u64{v} << shift);
            return skip_rest();
        }
        case SET_BIN_MASK:
        case SET_BIN_SELECT: {
            u32 hi = 0, lo = 0;
            if (!word(hi) || !word(lo)) return false;
            (opcode == SET_BIN_MASK ? bin_mask : bin_select) = (u64{hi} << 32) | lo;
            return skip_rest();
        }
        case INTERRUPT: {
            // Generated from the command stream: the graphics interrupt at the CPUs the word names,
            // a bit each (Xenia's reading). Direct3D first puts a callback and its argument in
            // SCRATCH_REG4-5 and SCRATCH_REG0's writeback, and waits for its handler to clear it.
            u32 mask = 0;
            if (!word(mask)) return false;
            if (!port.interrupt) {
                std::snprintf(why, why_size, "Xenos CP: INTERRUPT (%08x) with no interrupt line connected", mask);
                return false;
            }
            if (draw_trace && tracing.load(std::memory_order_relaxed)) std::fprintf(stderr, "[xenos cp] %.3f ms INTERRUPT %08x\n", trace_ms(), mask);
            // With work handed to the renderer not done yet: raised once it is (raise_late, at each
            // run and tick), the ring going on meanwhile, as the CP goes on past it on the hardware
            // (its callback sees what came before it done either way). Waiting for the renderer here
            // held the ring ~20 ms at a time, 13 times a second at BioShock Infinite's menu.
            // XBOX360_INTERRUPT_SETTLE=1: waited for, as before.
            // XBOX360_INTERRUPT_HOLD_US=n (16000 by default; 0 raises it at once): in real time an
            // INTERRUPT waits for the renderer to finish the work before it, as the chip's comes once
            // its GPU reaches it, but n microseconds of machine time at most (a renderer compiling
            // pipelines must not hold a game's watchdog off). Deus Ex frees last frame's GPU buffers
            // once its swap callback (an INTERRUPT's) and its render job's start have both come; with
            // the INTERRUPT at once the frees met the job's allocations (a corrupted list, bug check
            // 1Eh at its load, now and then).
            // It waits for the work before it that a CPU can see: the jobs that write RAM (ram_job), not
            // draws into EDRAM (Far Cry 3 calls back ~35 times a frame between draws; each waiting for
            // every draw before it held its ring ~2.5 ms, two-thirds of its time, 7.5 pictures a second).
            // XBOX360_INTERRUPT_WAIT_ALL=1: for every job before it, as before 2026-12-14.
            static const u64 hold_us = test_env("XBOX360_INTERRUPT_HOLD_US") ? std::strtoull(test_env("XBOX360_INTERRUPT_HOLD_US"), nullptr, 0) : 16000;
            static const bool wait_all = test_env("XBOX360_INTERRUPT_WAIT_ALL") && test_env("XBOX360_INTERRUPT_WAIT_ALL")[0] == '1';
            // Not for a query's result alone (XBOX360_INTERRUPT_QUERIES=1: for those too): a game reads them by
            // GetData, behind a fence, which waits for them (late_writes). Far Cry 3 calls back ~50 times a second
            // after occlusion queries; each waited ~10 ms for the GPU to reach them, its ring held half the time.
            static const bool queries = test_env("XBOX360_INTERRUPT_QUERIES") && test_env("XBOX360_INTERRUPT_QUERIES")[0] == '1';
            if (prompt_interrupts() && hold_us && port.gpu_clocks && renderer.finished) {
                if (jobs_unsettled && (wait_all || waited_batch || (queries ? batch_writes_ram() : batch_has_sync())) && !flush_batch(6)) return false;
                const u64 job = std::max(waited_job, wait_all ? pending_job : queries ? ram_job : sync_job);
                late_interrupts.push_back({job, mask, port.gpu_clocks(port.context) + (chip_waits() ? PICTURES_HOLD_MOST : hold_us * 500),
                                           static_cast<u8>(renderer.finished(renderer.context, job) ? 0 : wait_all ? 4 : queries ? ram_job_kind : sync_job_kind),
                                           counter_now(), answers_asked, ++interrupts_said});
                just_interrupted = true;
                note_tells();
                return raise_late(why, why_size) && skip_rest();
            }
            if (prompt_interrupts() && late_interrupts.empty()) {
                interrupt_raised = std::chrono::steady_clock::now();
                cpu_int_status.fetch_or(mask, std::memory_order_acq_rel);
                note_int('R', mask);
                return port.interrupt(port.context, mask, why, why_size) && skip_rest();
            }
            static const bool settle_first = test_env("XBOX360_INTERRUPT_SETTLE") != nullptr;
            if (!settle_first && jobs_unsettled && async_resolves.load(std::memory_order_relaxed) && renderer.finished) {
                if (!flush_batch(6)) return false;
                late_interrupts.push_back({pending_job, mask});
                note_tells();
                return raise_late(why, why_size) && skip_rest();
            }
            if (!settle_pending("an interrupt", why, why_size) || !raise_late(why, why_size)) return false;
            cpu_int_status.fetch_or(mask, std::memory_order_acq_rel);
            note_int('R', mask);
            return port.interrupt(port.context, mask, why, why_size) && skip_rest();
        }
        case DRAW_INDX:
        case DRAW_INDX_2: {
            // DRAW_INDX: a visibility query's ID, then the initiator; DRAW_INDX_2: the initiator.
            u32 initiator = 0, dma_base = 0, dma_size = 0;
            if (opcode == DRAW_INDX && !word(initiator)) return false;
            if (!word(initiator)) return false;
            // Indices from memory: VGT_DMA_BASE, VGT_DMA_SIZE follow (Xenia's layout).
            if (((initiator >> 6) & 3) == 0 && (!word(dma_base) || !word(dma_size))) return false;
            // Indices in the packet: the words after the initiator, two 16-bit ones in each, the first in its low half, or one of 32
            // bits. They lie in memory as the packet does: drawn as indices from there, so that a recording holds them as it holds those.
            if (((initiator >> 6) & 3) == 1) {
                const packet_indices in = indices_in_packet(initiator, s.base + 4 * s.at, s.swap);
                if (count - (left(begin) - left(s)) < in.words || (s.ring && s.at + in.words > s.size)) {
                    std::snprintf(why, why_size, "Xenos CP: a draw's indices in its packet, past its end or the ring's (initiator %08x, %u words)", initiator, count);
                    return false;
                }
                report_unmodelled("xenos CP", "a draw's indices in its packet: two 16-bit ones a word, the low half's first (the R600's order, unseen here), or one of 32 bits");
                initiator = in.initiator, dma_base = in.base, dma_size = in.size;
            }
            if (!renderer.flush) {
                report_unmodelled("xenos CP", "a draw: not drawn, no renderer attached (by opcode)", opcode);
                return skip_rest();
            }
            return draw(initiator, dma_base, dma_size, why, why_size) && skip_rest();
        }
        default:
            std::snprintf(why, why_size, "Xenos CP: type-3 opcode %02x (%u words, header %08x) is not modelled", opcode, count, header);
            return false;
    }
}
