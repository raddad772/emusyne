#include "render/nvxx_host_renderer_vk.h"
#include "helpers/console_diagnostics.h"
#include <chrono>
#include <thread>
#include <cstdlib>
#include "helpers/test_env.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <optional>
#include <ranges>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "render/vk_context.h"
#include "helpers/work_pool.h"
#include "helpers/ram_write_log.h"
#include "component/gpu/nvxx/texture/swizzle.h"
#include "component/gpu/nvxx/texture/format.h"

namespace {
struct write_log_session {
    bool open;
    explicit write_log_session(bool wanted) : open(wanted && jsm::g_ram_write_log.active()) {
        if (open) jsm::g_ram_write_log.begin_session();
    }

    ~write_log_session() { if (open) jsm::g_ram_write_log.end_session(); }
};
}

void NVxx_host_renderer::attach(NVxx::core &gpu, void (*call_service)(void *request), bool honest_fences) {
    card = {this, &gpu};
    shader_pack = gpu.host.shader_pack_folder;
    service = call_service;
    gpu.host.capture_render_commands = true;
    gpu.host.flush_at_flip = &inspecting;
    gpu.host.renderer.context = &card;
    gpu.host.renderer.finished = honest_fences ? &worker.finished_jobs() : nullptr;
    static const bool eager = [] {
        const char *v = test_env("NVXX_EAGER_STORES");
        return v && std::strcmp(v, "0") != 0;
    }();
    lazy_stores = !eager && gpu.port.pending_published;
    gpu.host.renderer.drawn = &worker.finished_jobs();
    gpu.host.renderer.notify_drawn = [](void *context, u64 job, void (*wake)()) {
        return static_cast<service_request *>(context)->self->worker.notify_finished(job, wake);
    };
    gpu.host.renderer.handed = 0;
    gpu.host.renderer.reports = &worker.report_results();
    gpu.host.renderer.flush = [](void *request) {
        auto *r = static_cast<service_request *>(request);
        NVxx_host_renderer &self = *r->self;
        if (!self.service) {
            write_log_session session(true);
            self.flush(*r->gpu);
            return;
        }
        self.service(request);
        self.after_service(*r->gpu);
    };
    gpu.host.renderer.settle = [](void *context, u32 begin, u32 end) {
        auto *r = static_cast<service_request *>(context);
        NVxx_host_renderer &self = *r->self;
        if (!self.service) {
            write_log_session session(true);
            self.settle(*r->gpu, begin, end);
            return;
        }
        self.request_slot() = {&self, r->gpu, service_request::kind::settle, begin, end};
        self.service(&self.request_slot());
        self.after_service(*r->gpu);
    };
    gpu.host.renderer.discard = [](void *context, u32 begin, u32 end) {
        auto *r = static_cast<service_request *>(context);
        NVxx_host_renderer &self = *r->self;
        if (!self.discards(*r->gpu, begin, end)) return;
        if (!self.service) {
            write_log_session session(true);
            self.discard(*r->gpu, begin, end);
            return;
        }
        self.request_slot() = {&self, r->gpu, service_request::kind::discard, begin, end};
        self.service(&self.request_slot());
        self.after_service(*r->gpu);
    };
    gpu.host.renderer.display = [](void *context, const NVxx::scanout_geometry &scanned) {
        auto *r = static_cast<service_request *>(context);
        NVxx_host_renderer &self = *r->self;
        if (!self.service) {
            write_log_session session(true);
            return self.display(*r->gpu, scanned);
        }
        self.request_slot() = {&self, r->gpu, service_request::kind::display};
        self.request_slot().geometry = scanned;
        self.service(&self.request_slot());
        self.after_service(*r->gpu);
        return self.request_slot().result;
    };
    gpu.host.renderer.store_drawn = [](void *context) {
        auto *r = static_cast<service_request *>(context);
        NVxx_host_renderer &self = *r->self;
        if (self.lazy_stores || self.targets.pending.empty() ||
            self.targets.pending.front().job > self.worker.finished_jobs().load(std::memory_order_acquire))
            return;
        if (!self.service) {
            write_log_session session(true);
            self.store_drawn(*r->gpu);
            return;
        }
        self.request_slot() = {&self, r->gpu, service_request::kind::store_drawn};
        self.service(&self.request_slot());
        self.after_service(*r->gpu);
    };
    gpu.host.renderer.wait_drawn = [](void *context, u64 job) {
        auto *r = static_cast<service_request *>(context);
        NVxx_host_renderer &self = *r->self;
        if (self.worker.finished_jobs().load(std::memory_order_acquire) >= job) return;
        if (!self.service) {
            self.worker.wait_for(job);
            return;
        }
        self.request_slot() = {&self, r->gpu, service_request::kind::wait_drawn};
        self.request_slot().job = job;
        self.service(&self.request_slot());
    };
    gpu.host.renderer.blit_source = [](void *context, u32 offset, u32 pitch, u32 bytes, u32 width, u32 height,
                                       u32 &format) {
        auto *r = static_cast<service_request *>(context);
        return r->self->blit_source(*r->gpu, offset, pitch, bytes, width, height, format);
    };
    gpu.host.renderer.batches_waiting = &batches_waiting;
    gpu.host.renderer.take_display = [](void *context, u32 *out, u32 out_stride, u32 width, u32 height) {
        auto *r = static_cast<service_request *>(context);
        NVxx_host_renderer &self = *r->self;
        if (!self.service) return self.take_display(out, out_stride, width, height);
        self.request_slot() = {&self, r->gpu, service_request::kind::take_display};
        self.request_slot().out = out;
        self.request_slot().out_stride = out_stride;
        self.request_slot().width = width;
        self.request_slot().height = height;
        self.service(&self.request_slot());
        return self.request_slot().result;
    };
    gpu.host.renderer.show_frame = [](void *context, const NVxx::scanout_geometry &scanned, bool exact, u32 *out,
                                      u32 out_stride, u32 width, u32 height) {
        auto *r = static_cast<service_request *>(context);
        NVxx_host_renderer &self = *r->self;
        if (!self.service) {
            write_log_session session(true);
            return self.show_frame(*r->gpu, scanned, exact, out, out_stride, width, height);
        }
        self.request_slot() = {&self, r->gpu, service_request::kind::show_frame};
        self.request_slot().geometry = scanned;
        self.request_slot().exact = exact;
        self.request_slot().out = out;
        self.request_slot().out_stride = out_stride;
        self.request_slot().width = width;
        self.request_slot().height = height;
        self.service(&self.request_slot());
        self.after_service(*r->gpu);
        return self.request_slot().result;
    };
    gpu.host.renderer.present = [](void *request, u32 offset, u32 pitch, u32 width, u32 height, u32 *out,
                                   u32 out_stride) {
        auto *r = static_cast<service_request *>(request);
        return r->self->present(*r->gpu, offset, pitch, width, height, out, out_stride);
    };
    // Making its Vulkan device, MoltenVK builds its Metal shaders: seconds when the system's shader
    // cache is cold. An Xbox's SMC saw its boot challenge go unanswered for five seconds and stopped
    // the machine.
    start();
}

namespace {
using coherence::source_check::log_watch;
using coherence::source_check::logged_unchanged;
}

i32 NVxx_host_renderer::serve(void *, void *request) noexcept {
    try {
        auto *r = static_cast<service_request *>(request);
        const auto started = std::chrono::steady_clock::now();
        struct timed {
            served_totals &totals; std::chrono::steady_clock::time_point started;
            ~timed() {
                const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - started) .count());
                ++totals.count; totals.ns += ns; if (ns > totals.max_ns) totals.max_ns = ns;
                jsm::render_census.service_ns.fetch_add(ns, std::memory_order_relaxed);
                { // TEMP
                    const bool job = NVxx::core::on_pull_job;
                    jsm::render_census.service_by_ns[job][what & 7].fetch_add(ns, std::memory_order_relaxed);
                    static const bool each = [] { const char *v = std::getenv("NVXX_LONG_SERVICE"); return v && *v && *v != '0'; }();
                    if (each && ns >= 5'000'000) std::fprintf(stderr, "[long-service] kind %u on %s %.1f ms\n", what, job ? "the job" : "the CPU's thread", static_cast<f64>(ns) / 1e6);
                }
            }
            u32 what;
        } timing{r->self->served[static_cast<u32>(r->what) % r->self->served.size()], started, static_cast<u32>(r->what)};
        write_log_session session(r->what != service_request::kind::wait_drawn &&
                                  r->what != service_request::kind::take_display);
        switch (r->what) {
            case service_request::kind::flush: r->self->flush(*r->gpu); break;
            case service_request::kind::settle: r->self->settle(*r->gpu, r->begin, r->end); break;
            case service_request::kind::discard: r->self->discard(*r->gpu, r->begin, r->end); break;
            case service_request::kind::display: r->result = r->self->display(*r->gpu, r->geometry); break;
            case service_request::kind::take_display:
                r->result = r->self->take_display(r->out, r->out_stride, r->width, r->height);
                break;
            case service_request::kind::store_drawn: r->self->store_drawn(*r->gpu); break;
            case service_request::kind::wait_drawn: r->self->worker.wait_for(r->job); break;
            case service_request::kind::show_frame:
                r->result = r->self->show_frame(*r->gpu, r->geometry, r->exact, r->out, r->out_stride, r->width,
                                                r->height);
                break;
        }
        return 1;
    } catch (...) {
        return -1;
    }
}

bool NVxx_host_renderer::start() {
    if (!tried) {
        tried = true;
        if (const char *eyes = test_env("NVXX_STEREO"); eyes && std::atoi(eyes) > 0) {
            stereo = true;
            show_right_eye = std::atoi(eyes) == 2;
            if (const char *value = test_env("NVXX_STEREO_SEPARATION"))
                stereo_separation.store(static_cast<f32>(std::atof(value)), std::memory_order_relaxed);
            if (const char *value = test_env("NVXX_STEREO_CONVERGENCE"))
                stereo_convergence.store(static_cast<f32>(std::atof(value)), std::memory_order_relaxed);
        }
        vk = new vk_context();
        vk->want_multiview = stereo;
        worker.set_exact_edges(exact_edges);
        ready = vk->init(nullptr, false) && worker.start(vk, precise_math, stereo, shader_pack);
        if (ready && !g_work_pool.active()) g_work_pool.start_default();
        if (const u32 sixths = scales::sixths_of(test_env("NVXX_RENDER_SCALE")))
            render_sixths.store(sixths, std::memory_order_relaxed);
        if (!ready) std::fprintf(stderr, "[nvxx] no Vulkan renderer for Kelvin; 3D commands are dropped\n");
    }
    return ready;
}

u32 NVxx_host_renderer::pipeline_progress(u32 &total) const {
    total = 0;
    return ready ? worker.prebuild_progress(total) : 0;
}

void NVxx_host_renderer::wait_pipelines() const {
    u32 total = 0;
    while (pipeline_progress(total) < total) std::this_thread::sleep_for(std::chrono::milliseconds(5));
}

void NVxx_host_renderer::flush(NVxx::core &gpu) {
    start();
    if (observe) observe(observe_context, gpu);
    if (!ready) {
        gpu.host.renderer.finished = nullptr;
        gpu.host.renderer.drawn = nullptr;
        gpu.drop_render_commands();
        gpu.host.same_state_serial = 0;
        gpu.host.flipped_at = ~0u;
        gpu.host.recorded_writes.clear();
        gpu.host.recorded_reads.clear();
        publish_pending(gpu);
        return;
    }
    settle_shared_memory(gpu);
    inspect_follow();
    const u32 flipped_at = gpu.host.flipped_at;
    for (const NVxx::texture_key &key : overlay_textures) source.resend_texture(key);
    std::vector<NVxx::render_batch::vertex_overlay> vertex_overlays;
    if (!gpu.host.composed_reads.empty()) vertex_overlays = compose_vertex_reads(gpu);
    NVxx::render_batch batch = source.take(gpu, false);
    batch.vertex_overlays = std::move(vertex_overlays);
    if (batch.commands.empty()) {
        // A flip with nothing drawn since the last batch: the frame ends here, its targets read before the next batch.
        if (inspect_on && flipped_at != ~0u) inspect_close(gpu);
        return;
    }
#if defined(NVXX_KEPT_VERTICES)
    mark_raw_blocks(gpu, batch);
#endif
    jsm::render_census.draws.fetch_add(batch.commands.size(), std::memory_order_relaxed);
    for (auto &image : batch.textures)
        if (overlay_textures.count(image.key)) {
            image.base = gpu.port.backing_address(gpu.port.context, image.key.offset);
            image.overlays = overlays_over(image.base, image.base + image.bytes.size());
            if (!image.overlays.empty()) ++flush_overlaid_textures;
            source.resend_texture(image.key);
        }

    std::unordered_set<target_key, target_key_hash> grown;
    std::optional<target_key> run_key;
    target_record *run_record = nullptr;
    for (const auto &command : batch.commands) {
        if (std::holds_alternative<NVxx::graphics::report_capture_t>(command) || NVxx::alike_last(command)) continue;
        const auto &state = NVxx::command_surface(command);
        const u32 width = NVxx::surface_width(state), height = NVxx::surface_height(state);
        const target_key key = key_of(state);
        if (!run_key || !(*run_key == key)) {
            run_key = key;
            run_record = &targets[key];
        }
        target_record &record = *run_record;
        if (width > record.width || height > record.height) {
            record.width = std::max(record.width, width);
            record.height = std::max(record.height, height);
            grown.insert(key);
        }
    }
    resolve_sampled_targets(gpu, batch);
    for (const auto &[command, stages] : batch.kept_stages) batch.sampled_targets[command] &= static_cast<u8>(~stages);
    // A command that writes no colour has no colour target, whatever its colour offset says: the Xbox
    // kernel's boot animation draws its shadow maps with the offset left at 0.
    std::vector<u32> first_layout;
    // The zetas outside compressed tiles this batch writes (note_recorded): pending, for reads of their memory.
    std::vector<std::pair<u32, pending_zeta>> written_zetas;
    const auto note_zeta = [&](const NVxx::graphics::render_command &command, const NVxx::graphics::surface_t &state,
                               const NVxx::graphics::draw_capture_t *draw) {
        const bool writes = draw ? (draw->rs.depth_test_enable && draw->rs.depth_mask) ||
                                       (draw->rs.stencil_test_enable && draw->rs.stencil_write_mask)
                                 : std::holds_alternative<NVxx::graphics::clear_capture_t>(command) && (state.clear_flags & 3);
        if (!writes || !gpu.zeta_stores.load(std::memory_order_relaxed) || !(state.format >> 4 & 3) || gpu.pfb.tiles.compressed_zeta(state.zeta_offset)) return;
        if (state.type != 1) {
            static bool reported = false;
            if (!reported) std::fprintf(stderr, "[nvxx] a swizzled zeta's memory does not get its depths (unmodelled)\n");
            reported = true;
            return;
        }
        const u64 base = gpu.port.backing_address(gpu.port.context, state.zeta_offset);
        const u64 length = static_cast<u64>(state.zeta_pitch) * NVxx::surface_height(state);
        if (!length || base + length > gpu.memory_size) return;
        const pending_zeta zeta{static_cast<u32>(base), static_cast<u32>(length), state.zeta_pitch, state.format};
        const auto same = std::find_if(written_zetas.begin(), written_zetas.end(),
                                       [&](const auto &written) { return written.first == state.zeta_offset; });
        if (same == written_zetas.end()) written_zetas.emplace_back(state.zeta_offset, zeta);
        else same->second = {zeta.base, std::max(zeta.length, same->second.length), zeta.pitch, zeta.format};
    };
    for (const auto &command : batch.commands) {
        if (std::holds_alternative<NVxx::graphics::report_capture_t>(command) || NVxx::alike_last(command)) continue;
        const auto &state = NVxx::command_surface(command);
        const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&command);
        note_zeta(command, state, draw);
        if (!NVxx::writes_colour(command) || !state.clip_w || !state.clip_h || (state.type != 1 && state.type != 2) ||
            !NVxx::surface_bytes(state.format))
            continue;
        auto match = std::find_if(batch.targets.begin(), batch.targets.end(), [&](const NVxx::render_batch::target &t) {
            return key_of(t.state) == key_of(state);
        });
        if (match == batch.targets.end()) {
            batch.targets.push_back({state});
            first_layout.push_back(state.type);
            match = batch.targets.end() - 1;
        }
        match->state = state;
        if (draw && draw->rs.dither_enable) match->dithered = true;
        if (const auto *blit = std::get_if<NVxx::graphics::blit_capture_t>(&command)) {
            const auto in_batch = std::find_if(batch.targets.begin(), batch.targets.end(), [&](const auto &t) {
                return t.state.color_offset == blit->source_offset && t.dithered;
            });
            const target_record *source = nullptr;
            for (const auto &[key, record] : targets)
                if (key.color == blit->source_offset && record.serial && (!source || record.serial > source->serial))
                    source = &record;
            if (in_batch != batch.targets.end() || (source && source->dithered)) match->dithered = true;
        }
    }
    for (const auto &target : batch.targets) {
        target_record &record = targets[key_of(target.state)];
        record.dithered = target.dithered;
        record.state = target.state;
    }
    pending_batch handed{};
    u8 *const memory = gpu.port.memory(gpu.port.context);
    for (size_t t = 0; t < batch.targets.size(); ++t) {
        auto &target = batch.targets[t];
        const target_key key = key_of(target.state);
        const u32 width = targets[key].width, height = targets[key].height;
        target.width = width;
        target.height = height;
        const u32 bytes = NVxx::surface_bytes(target.state.format);
        const u64 base = gpu.port.backing_address(gpu.port.context, target.state.color_offset);
        NVxx::graphics::surface_t read = target.state;
        read.type = first_layout[t];
        const u64 stored = NVxx::surface_span(target.state, width, height), length = NVxx::surface_span(read, width, height);
        handed.keys.push_back(key);
        ++flush_targets;
        const bool waiting = targets[key].pending++ != 0;
        if (waiting) ++flush_waiting;
        if (stored && base + stored <= gpu.memory_size) handed.ranges.push_back({static_cast<u32>(base), static_cast<u32>(base + stored)});
        if (!length || base + length > gpu.memory_size) continue;
        const auto alias = [&](const target_key &other) {
            return other.color == key.color && other.pitch == key.pitch && other.format == key.format && !(other == key);
        };
        const auto cleared = [&] { return cleared_before_use(gpu, batch.commands, key, {width, height}); };
        if (overlay_targets.count(key) || (overlay_dead.count(key) && !cleared())) {
            target.overlays = overlays_over(base, base + length);
            target.memory_base = base;
            target.memory_type = read.type;
            target.memory_pitch = read.type == 2 ? width * bytes : read.pitch;
            target.memory.assign(memory + base, memory + base + length);
            target.memory_newest = std::none_of(handed.keys.begin(), handed.keys.end(), alias);
            if (!target.memory_newest) ++flush_not_newest;
            ++flush_overlaid_targets;
            continue;
        }
        const bool grew = grown.count(key) != 0;
        if (waiting && !grew) continue;
        if (waiting && cleared()) continue;
        if (waiting) settle(gpu, static_cast<u32>(base), static_cast<u32>(base + length));
        {
            const target_record &record = targets[key];
            if (record.stored && !grew && record.stored_base == base && record.stored_length == length &&
                logged_unchanged(memory, gpu.memory_size, base, length, record.stored_stamp, record.stored_hash, "target"))
                continue;
        }
        const u64 stamp = log_watch(memory, gpu.memory_size, base, length);
        const u64 content = NVxx::hash_memory(memory, gpu.memory_size, base, length, 0);
        target_record &record = targets[key];
        if (record.stored && !grew && content == record.stored_hash) {
            if (record.stored_base == base && record.stored_length == length) record.stored_stamp = stamp;
            continue;
        }
        if (!waiting && cleared()) continue;
        target.memory_newest = true;
        for (const auto &[other, other_record] : targets)
            if (alias(other) && other_record.pending) target.memory_newest = false;
        if (!target.memory_newest) ++flush_not_newest;
        if (read.type == 2) {
            target.memory_pitch = width * bytes;
            target.memory.resize(static_cast<size_t>(target.memory_pitch) * height);
            const u32 log_u = (read.format >> 16) & 0xff, log_v = read.format >> 24;
            NVxx::unswizzle_rect(memory + base, NVxx::swizzle_for(1u << log_u, 1u << log_v), width, height, bytes,
                                 target.memory.data(), target.memory_pitch);
        } else {
            target.memory_pitch = read.pitch;
            target.memory.assign(memory + base, memory + base + length);
        }
    }
    std::shared_ptr<std::vector<NVxx::stored_target>> early;
    if (lazy_stores && !early_stores.read_back.empty())
        for (auto &target : batch.targets) {
            target.store = early_stores.read_back.count(key_of(target.state)) != 0;
            if (target.store && !early) early = std::make_shared<std::vector<NVxx::stored_target>>();
        }
    inspect_brought brought;
    if (inspect_on) {
        brought = inspect_gather(batch);
        batch.debug = true;
    }
    auto shared = std::make_shared<NVxx::render_batch>(std::move(batch));
    if (!lazy_stores) handed.stores = std::make_shared<std::vector<NVxx::stored_target>>();
    const bool full = full_precision && !displaying;
    const u32 sixths = render_sixths.load(std::memory_order_relaxed);
    const bool pooled = pool_targets.load(std::memory_order_relaxed);
    const bool timed = time_gpu.load(std::memory_order_relaxed);
    const f32 separation = stereo_separation.load(std::memory_order_relaxed);
    const f32 convergence = stereo_convergence.load(std::memory_order_relaxed);
    batches_waiting.fetch_add(1, std::memory_order_acq_rel);
    handed.job = worker.run([this, shared, stores = handed.stores ? handed.stores : early, full, sixths, pooled, timed,
                             separation, convergence](NVxx_renderer &renderer) {
        batches_waiting.fetch_sub(1, std::memory_order_acq_rel);
        renderer.set_pool_targets(pooled);
        renderer.set_render_scale(sixths);
        renderer.set_gpu_timing(timed);
        renderer.set_stereo_view(separation, convergence);
        renderer.draw_to_memory(*shared, stores, full);
    });
    if (inspect_on) inspect_keep(gpu, shared, handed.job, flipped_at, std::move(brought));
    for (auto &[offset, zeta] : written_zetas) {
        const auto earlier = pending_zetas.find(offset);
        if (earlier != pending_zetas.end() && earlier->second.pitch == zeta.pitch)
            zeta.length = std::max(zeta.length, earlier->second.length);
        zeta.job = handed.job;
        pending_zetas[offset] = zeta;
    }
    if (early) early_stores.add(handed.job, early);
    gpu.batch_handed(handed.job);
    targets.hand_over(std::move(handed), lazy_stores);
    publish_pending(gpu);
}

#if defined(NVXX_KEPT_VERTICES)
static u64 raw_hash(u64 key) { return key * 0x9E3779B97F4A7C15ull; }

static void prefetch_line(const void *p) {
#if defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(p);
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_prefetch(static_cast<const char *>(p), _MM_HINT_T0);
#else
    (void)p;
#endif
}

NVxx_host_renderer::raw_slot &NVxx_host_renderer::raw_slot_of(u64 key) {
    const size_t mask = raw_slots.size() - 1;
    for (size_t i = raw_hash(key) >> raw_shift;; i = (i + 1) & mask)
        if (raw_slots[i].key == key || !raw_slots[i].key) return raw_slots[i];
}

void NVxx_host_renderer::raw_slots_rebuild(size_t slots, u64 flush, u64 oldest, size_t keep) {
    std::vector<raw_slot> old(slots);
    old.swap(raw_slots);
    raw_shift = 64 - static_cast<u32>(std::countr_zero(slots));
    raw_live = 0;
    const auto put = [&](const raw_slot &slot) {
        raw_slot_of(slot.key) = slot;
        ++raw_live;
    };
    for (const raw_slot &slot : old)
        if (slot.key && flush - slot.block.seen < oldest) put(slot);
    for (const raw_slot &slot : old)
        if (slot.key && flush - slot.block.seen == oldest && raw_live < keep) put(slot);
}

void NVxx_host_renderer::mark_raw_blocks(NVxx::core &gpu, NVxx::render_batch &batch) {
    auto &log = jsm::g_ram_write_log;
    const u8 *const memory = log.in_session() && gpu.port.memory ? gpu.port.memory(gpu.port.context) : nullptr;
    gpu.host.record_raw_runs =
        gpu_vertex_copies.load(std::memory_order_relaxed) && memory && log.covers(memory, gpu.memory_size);
    if (!gpu.host.record_raw_runs || batch.raw_table.spans.empty()) return;
    const u64 flush = ++raw_flushes;
    constexpr size_t most_blocks = size_t{1} << 16, kept_blocks = most_blocks / 2;
    constexpr u32 rest_hits = 16, rest_after = 2, rest_doublings = 5;
    constexpr u64 rest_flushes = 64;
    constexpr size_t first_slots = 4096, ahead = 8;
    if (raw_slots.empty()) raw_slots_rebuild(first_slots, flush, ~0ull, ~size_t{0});
    if (raw_live > most_blocks) {
        raw_block_ages.clear();
        for (const raw_slot &slot : raw_slots)
            if (slot.key) raw_block_ages.push_back(flush - slot.block.seen);
        std::nth_element(raw_block_ages.begin(), raw_block_ages.begin() + kept_blocks, raw_block_ages.end());
        raw_slots_rebuild(std::max(first_slots, std::bit_ceil(kept_blocks * 2)), flush, raw_block_ages[kept_blocks], kept_blocks);
    }
    const auto prefetch_run = [&](size_t i) {
        if (i >= batch.raw_table.runs.size()) return;
        const NVxx::graphics::raw_run &next = batch.raw_table.runs[i];
        if (next.guest == NVxx::graphics::raw_run::no_guest || next.guest >= gpu.memory_size) return;
        prefetch_line(&raw_slots[raw_hash(static_cast<u64>(next.guest) << 32 | next.bytes) >> raw_shift]);
        log.prefetch(memory + next.guest);
    };
    for (size_t i = 0; i < ahead; ++i) prefetch_run(i);
    auto &runs = batch.raw_table.runs;
    for (auto &command : batch.commands) {
        auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&command);
        if (!draw || draw->raw_span == ~0u || !draw->raw_pending) continue;
        const NVxx::graphics::raw_span span = batch.raw_table.spans[draw->raw_span];
        size_t at = 0;
        for (u32 r = span.first; r < span.first + span.count; at += runs[r++].bytes) {
            prefetch_run(r + ahead);
            auto &run = runs[r];
            run.block = 0;
            if (run.guest == NVxx::graphics::raw_run::no_guest) continue;
            const u64 key = static_cast<u64>(run.guest) << 32 | run.bytes;
            raw_slot *found = &raw_slot_of(key);
            if (!found->key) {
                seen_once &once = raw_seen_once[(key * 0x9E3779B97F4A7C15ull) >> 52];
                if (once.key != key && once.flush != flush) {
                    once = {key, flush};
                    continue;
                }
                if ((raw_live + 1) * 2 > raw_slots.size()) {
                    raw_slots_rebuild(raw_slots.size() * 2, flush, ~0ull, ~size_t{0});
                    found = &raw_slot_of(key);
                }
                found->key = key;
                found->block = raw_block{};
                ++raw_live;
                const u64 pages = ((static_cast<u64>(run.guest) + run.bytes - 1) >> 12) - (run.guest >> 12) + 1;
                found->block.need = static_cast<u8>(
                    std::min<u64>((rest_hits * pages * 4096 + run.bytes - 1) / std::max<u32>(run.bytes, 1), 255));
            }
            raw_block &block = found->block;
            block.seen = flush;
            if (block.flush == flush) continue;
            if (block.id && log.unwritten(memory + run.guest, run.bytes, block.stamp)) {
                if (!coherence::source_check::verify ||
                    (at + run.bytes <= draw->raw.size() && !std::memcmp(draw->raw.data() + at, memory + run.guest, run.bytes))) {
                    block.hits += block.hits < block.need;
                    run.block = block.id;
                    continue;
                }
                ++coherence::source_check::count.missed;
                std::fprintf(stderr, "[nvxx] write log missed a write: vertices %08x + %u\n", run.guest, run.bytes);
            }
            if (block.id) {
                block.rewrites = block.hits < block.need ? block.rewrites + 1 : 0;
                if (block.rewrites >= rest_after)
                    block.rest_until = flush + (rest_flushes << std::min(block.rewrites - rest_after, rest_doublings));
            }
            if (flush < block.rest_until) {
                block.id = block.stamp = 0;
                block.flush = flush;
                continue;
            }
            block.hits = 0;
            block.stamp = coherence::source_check::log_watch(memory, gpu.memory_size, run.guest, run.bytes);
            block.id = block.stamp ? ++raw_block_ids : 0;
            block.flush = flush;
        }
    }
}
#endif

void NVxx_host_renderer::resolve_sampled_targets(NVxx::core &gpu, NVxx::render_batch &batch) {
    const u8 *const memory = gpu.port.memory(gpu.port.context);
    std::unordered_map<u32, const target_key *> latest;
    for (const auto &[key, record] : targets) {
        if (!record.serial || !NVxx::surface_bytes(key.format)) continue;
        auto [at, added] = latest.try_emplace(key.color, &key);
        if (!added && targets[*at->second].serial < record.serial) at->second = &key;
    }
    std::unordered_map<u32, bool> owns;
    const auto live = [&](const target_key &key) {
        auto [at, added] = owns.try_emplace(key.color, false);
        if (!added) return at->second;
        target_record &record = targets[key];
        at->second = !overlay_dead.count(key) && (record.pending || record.holds(memory, gpu.memory_size, "stored target"));
        return at->second;
    };
    std::unordered_map<u32, target_key> drawn;
    std::optional<target_key> drawn_key;
    target_record *drawn_record = nullptr;
    u32 drawn_epoch = 0, zeta_epoch = 0;
    std::unordered_set<u32> zeta_current;
    const auto zeta_hash = [&](const zeta_buffer &zeta) {
        return NVxx::hash_memory(memory, gpu.memory_size, zeta.base, zeta.length, 0);
    };
    const auto region_owner = [&](const NVxx::graphics::tex_stage_t &stage) {
        // A pitch-linear texture, not a cube
        if (!NVxx::linear_format((stage.format >> 8) & 0xff) || (stage.format & (1u << 2))) return false;
        const NVxx::texture_layout layout = NVxx::layout_of(stage);
        if (!layout.linear || layout.cube || layout.volume || !layout.width || !layout.height) return false;
        const auto inside = [&](const target_key &key) {
            const target_record &record = targets[key];
            const u32 bytes = NVxx::surface_bytes(key.format);
            if (record.state.type != 1 || key.pitch != layout.pitch || !bytes || stage.offset <= key.color ||
                !NVxx::texture_reads_target(layout.color, key.format))
                return false;
            const u32 within = stage.offset - key.color;
            return (within % key.pitch) % bytes == 0 && (within % key.pitch) / bytes + layout.width <= record.width &&
                   within / key.pitch + layout.height <= record.height;
        };
        for (const auto &[offset, key] : drawn)
            if (inside(key)) return true;
        for (const auto &[offset, key] : latest)
            if (inside(*key) && live(*key)) return true;
        return false;
    };
    const auto samples_target = [&](const NVxx::graphics::tex_stage_t &stage, u32 color) {
        // A cube map's six faces are six targets: it reads their images when each was drawn in the batch so far or
        // waits to be stored (NVxx_renderer::current_cube), else memory.
        if (stage.format & (1u << 2)) {
            const NVxx::texture_layout layout = NVxx::layout_of(stage);
            for (u32 k = 0; k < 6; ++k) {
                const u32 offset = stage.offset + static_cast<u32>(k * layout.face_bytes);
                const target_key *face = nullptr;
                if (auto found = drawn.find(offset); found != drawn.end()) face = &found->second;
                else if (auto last = latest.find(offset); last != latest.end() && targets[*last->second].pending)
                    face = last->second;
                if (!face || !cube_face(*face, layout)) return false;
            }
            return true;
        }
        const target_key *owner = nullptr;
        if (auto found = drawn.find(stage.offset); found != drawn.end()) owner = &found->second;
        else if (auto last = latest.find(stage.offset); last != latest.end() && live(*last->second))
            owner = last->second;
        if (owner && NVxx::texture_reads_target(color, owner->format)) return true;
        if (region_owner(stage)) return true;
        const NVxx::texture_layout layout = NVxx::layout_of(stage);
        // The zeta buffer the texture reads: from its start, or from a word of a row at its pitch, the texture's
        // rows inside it (Breakdown's flares read the depths of the clip, 16 rows into the buffer).
        auto zeta = zeta_buffers.find(stage.offset);
        if (zeta == zeta_buffers.end())
            for (auto at = zeta_buffers.begin(); at != zeta_buffers.end(); ++at) {
                const zeta_buffer &z = at->second;
                if (stage.offset <= at->first || !z.pitch || layout.pitch != z.pitch) continue;
                const u32 within = stage.offset - at->first, column = within % z.pitch;
                if (column % 4 == 0 && column + static_cast<u64>(layout.width) * NVxx::texel_bytes(color) <= z.pitch &&
                    (static_cast<u64>(within / z.pitch) + layout.height) * z.pitch <= z.length) {
                    zeta = at;
                    break;
                }
            }
        if (zeta == zeta_buffers.end() || !zeta->second.drawn) return false;
        if (!zeta_current.count(zeta->first)) {
            zeta_buffer &z = zeta->second;
            if (!coherence::source_check::unchanged(memory, gpu.memory_size, z.base, z.length, z.stamp, z.hash,
                                                    "zeta read")) {
                zeta_buffers.erase(zeta);
                ++zeta_epoch;
                return false;
            }
            zeta_current.insert(zeta->first);
        }
        // A 32-bit color format reads its words; linear Y16 (35h) reads their halves.
        return layout.linear && !layout.cube && (NVxx::texel_bytes(color) == 4 || color == 0x35) &&
               layout.pitch == zeta->second.pitch;
    };
    struct stage_check {
        u32 offset, format, control0, control1, image_rect, drawn_epoch, zeta_epoch;
        bool operator==(const stage_check &) const = default;
    };
    std::array<std::pair<stage_check, bool>, 64> checked{};
    std::optional<std::tuple<u32, u32, u32, bool, u32>> zeta_last;
    batch.sampled_targets.assign(batch.commands.size(), 0);
    u32 last_drawn_epoch = ~0u, last_zeta_epoch = ~0u;
    bool last_drew = false;
    for (size_t i = 0; i < batch.commands.size(); ++i) {
        const auto &command = batch.commands[i];
        if (std::holds_alternative<NVxx::graphics::report_capture_t>(command)) continue;
        if (i && NVxx::alike_last(command) && last_drawn_epoch == drawn_epoch && last_zeta_epoch == zeta_epoch) {
            batch.sampled_targets[i] = batch.sampled_targets[i - 1];
            if (last_drew) targets.mark_drawn(*drawn_record);
            continue;
        }
        last_drawn_epoch = drawn_epoch;
        last_zeta_epoch = zeta_epoch;
        const auto &state = NVxx::command_surface(command);
        const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&command);
        if (draw)
            for (u32 n = 0; n < 4; ++n) {
                const auto &stage = draw->stages[n];
                const u32 color = (stage.format >> 8) & 0xff;
                if (!(stage.control0 & (1u << 30)) || NVxx::depth_texture_bits(color)) continue;
                const stage_check check{stage.offset, stage.format, stage.control0 & (1u << 30), stage.control1,
                                        stage.image_rect, drawn_epoch, zeta_epoch};
                auto &slot = checked[((stage.offset >> 7) ^ stage.format) & (checked.size() - 1)];
                const bool sampled = slot.first == check ? slot.second : samples_target(stage, color);
                if (check.zeta_epoch == zeta_epoch) slot = {check, sampled};
                if (sampled) batch.sampled_targets[i] |= static_cast<u8>(1u << n);
            }
        last_drew = NVxx::writes_colour(command) && state.clip_w && state.clip_h && (state.type == 1 || state.type == 2) &&
                    NVxx::surface_bytes(state.format);
        if (last_drew) {
            const target_key key = key_of(state);
            if (!drawn_key || !(*drawn_key == key)) {
                drawn_key = key;
                drawn_record = &targets[key];
                if (auto [at, added] = drawn.try_emplace(state.color_offset, key); added || !(at->second == key)) {
                    at->second = key;
                    ++drawn_epoch;
                }
            }
            targets.mark_drawn(*drawn_record);
        }
        const bool writes_zeta = draw ? (draw->rs.depth_test_enable && draw->rs.depth_mask) ||
                                            (draw->rs.stencil_test_enable && draw->rs.stencil_write_mask)
                                      : (state.clear_flags & 3) != 0;
        const auto zeta_update = std::tuple{state.zeta_offset, state.zeta_pitch, NVxx::surface_height(state), draw != nullptr,
                                            zeta_epoch};
        if (writes_zeta && ((state.format >> 4) & 3) == 2 && zeta_last != zeta_update) {
            auto [at, added] = zeta_buffers.try_emplace(state.zeta_offset);
            zeta_buffer &zeta = at->second;
            const zeta_buffer before = zeta;
            if (zeta.pitch != state.zeta_pitch) zeta.length = 0;
            zeta.pitch = state.zeta_pitch;
            zeta.base = gpu.port.backing_address(gpu.port.context, state.zeta_offset);
            const u64 length = std::min<u64>(static_cast<u64>(state.zeta_pitch) * NVxx::surface_height(state),
                                             zeta.base < gpu.memory_size ? gpu.memory_size - zeta.base : 0);
            const bool grew = length > zeta.length;
            zeta.length = std::max(zeta.length, length);
            // A zeta that grew is stamped and hashed again whatever the log says: its old hash covers less memory.
            const bool first = zeta_current.insert(state.zeta_offset).second;
            if (grew ||
                (first && !logged_unchanged(memory, gpu.memory_size, zeta.base, zeta.length, zeta.stamp, zeta.hash, "zeta"))) {
                zeta.stamp = log_watch(memory, gpu.memory_size, zeta.base, zeta.length);
                zeta.hash = zeta_hash(zeta);
            }
            zeta.drawn = draw || !gpu.pfb.tiles.compressed(state.zeta_offset);
            if (added || !(before == zeta)) ++zeta_epoch;
            zeta_last = std::tuple{state.zeta_offset, state.zeta_pitch, NVxx::surface_height(state), draw != nullptr,
                                   zeta_epoch};
        }
    }
}

void NVxx_host_renderer::settle_shared_memory(NVxx::core &gpu) {
    const auto left = [&] {
        size_t keys = 0;
        for (const auto &batch : targets.pending) keys += batch.keys.size();
        return keys;
    };
    const bool overlays = lazy_stores && !inspect_on;
    overlay_targets.clear();
    overlay_textures.clear();
    for (size_t before = left(); before && settle_first_shared(gpu, overlays);) {
        const size_t after = left();
        if (after >= before) break;
        before = after;
    }
    overlay_pool.clear();
    overlay_dead.clear();
    if (overlay_targets.empty() && overlay_textures.empty() && gpu.host.composed_reads.empty()) return;
    std::unordered_set<target_key, target_key_hash> seen;
    for (const auto &batch : targets.pending)
        for (const target_key &key : batch.keys) {
            if (!seen.insert(key).second) continue;
            const target_record &record = targets[key];
            const u64 base = gpu.port.backing_address(gpu.port.context, record.state.color_offset);
            if (const u64 length = NVxx::surface_span(record.state, record.width, record.height))
                overlay_pool.push_back({{record.state, base, gpu.memory_size, record.dithered}, key, base + length,
                                        record.serial});
        }
    std::sort(overlay_pool.begin(), overlay_pool.end(), [](const auto &a, const auto &b) { return a.serial < b.serial; });
    std::vector<std::pair<u64, u64>> spans = overlay_spans;
    std::vector<bool> stored(overlay_pool.size());
    for (bool grew = true; grew;) {
        grew = false;
        for (size_t i = 0; i < overlay_pool.size(); ++i) {
            const auto &image = overlay_pool[i];
            if (stored[i] || std::none_of(spans.begin(), spans.end(), [&](const auto &span) {
                    return image.source.base < span.second && span.first < image.end;
                }))
                continue;
            stored[i] = grew = true;
            spans.push_back({image.source.base, image.end});
        }
    }
    for (size_t i = 0; i < overlay_pool.size(); ++i)
        for (size_t j = i + 1; stored[i] && j < overlay_pool.size(); ++j)
            if (stored[j] && overlay_pool[j].source.base < overlay_pool[i].end &&
                overlay_pool[i].source.base < overlay_pool[j].end)
                overlay_dead.insert(overlay_pool[i].key);
    for (const auto &[key, record] : targets) {
        if (record.pending || !record.stored || !record.stored_length) continue;
        for (size_t j = 0; j < overlay_pool.size(); ++j)
            if (stored[j] && overlay_pool[j].source.base < record.stored_base + record.stored_length &&
                record.stored_base < overlay_pool[j].end) {
                overlay_dead.insert(key);
                break;
            }
    }
}

// The vertex bytes the batch's draws read from memory pending colour targets covered (NVxx::core::gather_composed):
// memory as it is now, a target stored since the read included, with the targets still pending to compose over it
// (apply_overlays). Without overlays (eager stores, the Render Inspector's capture) the targets are stored first.
std::vector<NVxx::render_batch::vertex_overlay> NVxx_host_renderer::compose_vertex_reads(NVxx::core &gpu) {
    const bool overlays = lazy_stores && !inspect_on;
    const u8 *const memory = gpu.port.memory(gpu.port.context);
    std::vector<NVxx::render_batch::vertex_overlay> composed;
    for (const auto &read : gpu.host.composed_reads) {
        auto *draw = read.command < gpu.host.render_commands.size()
                         ? std::get_if<NVxx::graphics::draw_capture_t>(&gpu.host.render_commands[read.command])
                         : nullptr;
        const u64 end = static_cast<u64>(read.base) + read.bytes;
        if (!draw || static_cast<u64>(read.raw_at) + read.bytes > draw->raw.size() || end > gpu.memory_size) continue;
        if (!overlays) settle(gpu, read.base, static_cast<u32>(end));
        std::memcpy(draw->raw.data() + read.raw_at, memory + read.base, read.bytes);
        if (!overlays) continue;
        auto over = overlays_over(read.base, end);
        if (!over.empty()) composed.push_back({read.command, read.raw_at, read.bytes, read.base, std::move(over)});
    }
    gpu.host.composed_reads.clear();
    return composed;
}

std::vector<NVxx::render_batch::overlay_source> NVxx_host_renderer::overlays_over(u64 begin, u64 end) const {
    std::vector<NVxx::render_batch::overlay_source> over;
    for (const auto &image : overlay_pool)
        if (image.source.base < end && begin < image.end) over.push_back(image.source);
    return over;
}

bool NVxx_host_renderer::settle_first_shared(NVxx::core &gpu, bool overlays) {
    overlay_targets.clear();
    overlay_textures.clear();
    overlay_spans.clear();
    if (!lazy_stores || targets.pending.empty()) return false;
    struct covered { target_key key; u64 begin, end; };
    std::vector<covered> spans;
    std::unordered_set<target_key, target_key_hash> seen;
    for (const auto &batch : targets.pending)
        for (const target_key &key : batch.keys) {
            if (!seen.insert(key).second) continue;
            const target_record &record = targets[key];
            const u64 base = gpu.port.backing_address(gpu.port.context, record.state.color_offset);
            if (const u64 length = NVxx::surface_span(record.state, record.width, record.height))
                spans.push_back({key, base, base + length});
        }
    const auto size_of = [&](const target_key &key) {
        const auto found = targets.find(key);
        return found != targets.end() ? std::pair{found->second.width, found->second.height} : std::pair{0u, 0u};
    };
    const auto alias = [&](const target_key &a, const target_key &b, std::pair<u32, u32> b_size) {
        return a.color == b.color && a.pitch == b.pitch && a.format == b.format && size_of(a) == b_size;
    };
    const auto record_of = [&](const target_key &key) -> const target_record * {
        const auto found = targets.find(key);
        return found != targets.end() ? &found->second : nullptr;
    };
    std::unordered_map<target_key, bool, target_key_hash> cleared;
    const auto cleared_first = [&](const target_key &key) {
        auto [at, added] = cleared.try_emplace(key, false);
        if (!added) return at->second;
        std::pair<u32, u32> size = size_of(key);
        for (const auto &command : gpu.host.render_commands) {
            if (std::holds_alternative<NVxx::graphics::report_capture_t>(command) || NVxx::alike_last(command)) continue;
            const auto &state = NVxx::command_surface(command);
            if (!(key_of(state) == key)) continue;
            size = {std::max(size.first, NVxx::surface_width(state)), std::max(size.second, NVxx::surface_height(state))};
        }
        return at->second = cleared_before_use(gpu, gpu.host.render_commands, key, size);
    };
    std::unordered_set<target_key, target_key_hash> as_stored;
    u32 stored_epoch = 0;
    const auto store_as_settled = [&](u64 begin, u64 end) {
        std::vector<std::pair<u64, u64>> reach{{begin, end}};
        for (bool grew = true; grew;) {
            grew = false;
            for (const auto &span : spans)
                if (!as_stored.count(span.key) && std::any_of(reach.begin(), reach.end(), [&](const auto &r) {
                        return span.begin < r.second && r.first < span.end;
                    })) {
                    as_stored.insert(span.key);
                    reach.push_back({span.begin, span.end});
                    grew = true;
                    ++stored_epoch;
                }
        }
    };
    const auto shared = [&](u64 begin, u64 end, const target_key *owner, std::pair<u32, u32> owner_size, bool image) {
        if (owner && image && cleared_first(*owner)) return false;
        const target_record *mine = owner && image ? record_of(*owner) : nullptr;
        const bool newest = mine && mine->pending && !as_stored.count(*owner);
        for (const auto &span : spans) {
            if (begin >= span.end || end <= span.begin || as_stored.count(span.key)) continue;
            if (!owner) return true;
            if (span.key == *owner || alias(span.key, *owner, owner_size)) continue;
            if (const target_record *other = record_of(span.key); newest && other && other->serial < mine->serial)
                continue;
            return true;
        }
        return false;
    };
    const auto overlaid_long = [&](u64 begin, u64 end) {
        bool long_pending = false;
        for (const auto &span : spans) {
            const target_record *record = record_of(span.key);
            if (begin >= span.end || end <= span.begin || !record) continue;
            auto &[serial, count] = overlay_sources[span.key];
            count = serial == record->serial ? count + 1 : 1;
            serial = record->serial;
            long_pending |= count > overlay_source_runs;
        }
        return long_pending;
    };
    const auto settle_span = [&](u64 begin, u64 end) {
        settle(gpu, static_cast<u32>(std::min<u64>(begin, 0xffffffffu)), static_cast<u32>(std::min<u64>(end, 0xffffffffu)));
        return true;
    };
    std::unordered_map<u32, target_key> drawn;
    u32 drawn_epoch = 0;
    std::vector<std::pair<u32, const target_key *>> pending_at;
    for (const auto &[key, record] : targets)
        if (record.pending) pending_at.push_back({key.color, &key});
    std::stable_sort(pending_at.begin(), pending_at.end(),
                     [](const auto &a, const auto &b) { return a.first < b.first; });
    const auto pending_over = [&](u32 offset) {
        const auto first = std::lower_bound(pending_at.begin(), pending_at.end(), offset,
                                            [](const auto &entry, u32 at) { return entry.first < at; });
        auto last = first;
        while (last != pending_at.end() && last->first == offset) ++last;
        return std::ranges::subrange(first, last);
    };
    struct stage_check {
        u32 offset, format, control0, image_rect, control1, palette;
        u32 drawn_epoch, stored_epoch;
        bool operator==(const stage_check &) const = default;
    };
    std::array<stage_check, 64> unshared_stages{};
    const target_record *write_record = nullptr;
    std::optional<target_key> write_key;
    std::optional<std::tuple<u32, u32, u32>> write_unshared;
    u32 last_drawn_epoch = ~0u, last_stored_epoch = ~0u;
    for (const auto &command : gpu.host.render_commands) {
        if (std::holds_alternative<NVxx::graphics::report_capture_t>(command)) continue;
        if (NVxx::alike_last(command) && last_drawn_epoch == drawn_epoch && last_stored_epoch == stored_epoch) continue;
        last_drawn_epoch = drawn_epoch;
        last_stored_epoch = stored_epoch;
        const auto &state = NVxx::command_surface(command);
        const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&command);
        if (draw)
            for (const auto &stage : draw->stages) {
                const u32 color = (stage.format >> 8) & 0xff;
                if (!(stage.control0 & (1u << 30)) || NVxx::depth_texture_bits(color)) continue;
                const stage_check check{stage.offset, stage.format, stage.control0 & (1u << 30), stage.image_rect,
                                        stage.control1, stage.palette, drawn_epoch, stored_epoch};
                const size_t slot = ((stage.offset >> 7) ^ stage.format) & (unshared_stages.size() - 1);
                if (unshared_stages[slot] == check) continue;
                const NVxx::texture_layout layout = NVxx::layout_of(stage);
                if (!layout.width || !layout.height) continue;
                const target_key *owner = nullptr;
                bool image = false;
                const u64 base = gpu.port.backing_address(gpu.port.context, stage.offset);
                if (layout.cube) {
                    // A cube map reads its six faces' images when each was drawn in the batch so far or the newest target
                    // there waits to be stored (resolve_sampled_targets), each face then owned by its target; else its
                    // memory, which no target owns.
                    std::array<const target_key *, 6> faces{};
                    std::array<bool, 6> images{};
                    bool targets_read = true;
                    for (u32 k = 0; k < 6 && targets_read; ++k) {
                        const u32 offset = stage.offset + static_cast<u32>(k * layout.face_bytes);
                        if (auto found = drawn.find(offset); found != drawn.end()) {
                            faces[k] = &found->second;
                            images[k] = true;
                        } else {
                            const target_key *newest = nullptr;
                            u64 serial = 0;
                            for (const auto &[key, record] : targets)
                                if (key.color == offset && record.serial > serial) {
                                    newest = &key;
                                    serial = record.serial;
                                }
                            if (newest && targets[*newest].pending) faces[k] = newest;
                        }
                        targets_read = faces[k] && cube_face(*faces[k], layout);
                    }
                    if (targets_read) {
                        for (u32 k = 0; k < 6; ++k) {
                            const u64 begin = base + k * layout.face_bytes, end = begin + layout.face_bytes;
                            if (shared(begin, end, faces[k], size_of(*faces[k]), images[k])) return settle_span(begin, end);
                        }
                        if (check.stored_epoch == stored_epoch) unshared_stages[slot] = check;
                        continue;
                    }
                } else if (auto found = drawn.find(stage.offset);
                           found != drawn.end() && NVxx::texture_reads_target(color, found->second.format)) {
                    owner = &found->second;
                    image = true;
                } else
                    for (const auto &[offset, key] : pending_over(stage.offset))
                        if (NVxx::texture_reads_target(color, key->format)) {
                            owner = key;
                            break;
                        }
                const u64 begin = base, end = base + static_cast<u64>(layout.face_bytes) * layout.faces;
                if (shared(begin, end, owner, owner ? size_of(*owner) : std::pair{0u, 0u}, image)) {
                    if (!overlays || image || !memory_texture(stage, layout)) return settle_span(begin, end);
                    if (overlaid_long(begin, end)) return settle_span(begin, end);
                    overlay_textures.insert(NVxx::texture_key_of(stage));
                    overlay_spans.push_back({begin, end});
                    store_as_settled(begin, end);
                }
                // An indexed texture's palette
                if (layout.color == 0x0b) {
                    const u64 palette = gpu.port.backing_address(gpu.port.context, stage.palette & ~0x3fu);
                    const u64 palette_end = palette + (256u >> ((stage.palette >> 2) & 3)) * 4;
                    if (shared(palette, palette_end, nullptr, {}, false)) return settle_span(palette, palette_end);
                }
                if (check.stored_epoch == stored_epoch) unshared_stages[slot] = check;
            }
        if (const auto *blit = std::get_if<NVxx::graphics::blit_capture_t>(&command)) {
            const target_key *owner = nullptr;
            if (auto found = drawn.find(blit->source_offset); found != drawn.end()) owner = &found->second;
            else
                for (const auto &[offset, key] : pending_over(blit->source_offset))
                    if (!owner || targets[*key].serial > targets[*owner].serial) owner = key;
            const u32 bytes = NVxx::surface_bytes(state.format);
            const u64 base = gpu.port.backing_address(gpu.port.context, blit->source_offset);
            const u64 begin = base + static_cast<u64>(blit->source_y) * blit->source_pitch + static_cast<u64>(blit->source_x) * bytes;
            const u64 end = base + static_cast<u64>(blit->source_y + blit->height - 1) * blit->source_pitch +
                            static_cast<u64>(blit->source_x + blit->width) * bytes;
            if (shared(begin, end, owner, owner ? size_of(*owner) : std::pair{0u, 0u}, false)) return settle_span(begin, end);
        }
        if (!NVxx::writes_colour(command) || !state.clip_w || !state.clip_h || (state.type != 1 && state.type != 2) ||
            !NVxx::surface_bytes(state.format))
            continue;
        const target_key key = key_of(state);
        if (!write_key || !(*write_key == key)) {
            const auto record = targets.find(key);
            write_record = record != targets.end() ? &record->second : nullptr;
            write_key = key;
            write_unshared.reset();
            if (auto [at, added] = drawn.try_emplace(state.color_offset, key); added || !(at->second == key)) {
                at->second = key;
                ++drawn_epoch;
            }
        }
        const u32 width = std::max(NVxx::surface_width(state), write_record ? write_record->width : 0);
        const u32 height = std::max(NVxx::surface_height(state), write_record ? write_record->height : 0);
        if (write_unshared == std::tuple{width, height, stored_epoch}) continue;
        const u64 base = gpu.port.backing_address(gpu.port.context, state.color_offset);
        if (shared(base, base + NVxx::surface_span(state, width, height), &key, {width, height}, true)) {
            if (!overlays || overlaid_long(base, base + NVxx::surface_span(state, width, height)))
                return settle_span(base, base + NVxx::surface_span(state, width, height));
            overlay_targets.insert(key);
            overlay_spans.push_back({base, base + NVxx::surface_span(state, width, height)});
            store_as_settled(base, base + NVxx::surface_span(state, width, height));
        } else
            write_unshared = std::tuple{width, height, stored_epoch};
    }
    return false;
}

// A target a cube map reads as one of its faces' images (NVxx_renderer::cube_faces): swizzled as a face is, of the face's
// size and in a format the texture reads. A cube map of more than one level reads memory.
bool NVxx_host_renderer::cube_face(const target_key &key, const NVxx::texture_layout &layout) {
    const auto found = targets.find(key);
    return layout.levels == 1 && found != targets.end() && found->second.state.type == 2 &&
           found->second.width == layout.width && found->second.height == layout.height &&
           NVxx::texture_reads_target(layout.color, key.format);
}

bool NVxx_host_renderer::memory_texture(const NVxx::graphics::tex_stage_t &stage, const NVxx::texture_layout &layout) {
    return layout.color != 0x0b && !zeta_buffers.count(stage.offset);
}

bool NVxx_host_renderer::clears_whole(const NVxx::graphics::render_command &command, std::pair<u32, u32> size) {
    if (!std::holds_alternative<NVxx::graphics::clear_capture_t>(command)) return false;
    const auto &state = NVxx::command_surface(command);
    if ((state.clear_flags & 0xf0) != 0xf0 || state.clear_rect_x || state.clear_rect_y) return false;
    const u32 across = NVxx::samples_across(state.format), down = NVxx::samples_down(state.format);
    if ((state.clear_rect_w && state.clear_rect_w * across < size.first) ||
        (state.clear_rect_h && state.clear_rect_h * down < size.second))
        return false;
    return !(state.clip_w && state.clip_h) ||
           (!state.clip_x && !state.clip_y && state.clip_w * across >= size.first && state.clip_h * down >= size.second);
}

bool NVxx_host_renderer::cleared_before_use(NVxx::core &gpu, const std::vector<NVxx::graphics::render_command> &commands,
                                            const target_key &key, std::pair<u32, u32> size) {
    const u64 base = gpu.port.backing_address(gpu.port.context, key.color);
    u64 end = base;
    for (const auto &command : commands) {
        if (std::holds_alternative<NVxx::graphics::report_capture_t>(command) || NVxx::alike_last(command)) continue;
        const auto &state = NVxx::command_surface(command);
        if (key_of(state) == key) end = std::max(end, base + NVxx::surface_span(state, size.first, size.second));
    }
    if (end == base) return false;
    const auto over = [&](u64 begin, u64 finish) { return begin < end && finish > base; };
    for (const auto &command : commands) {
        if (std::holds_alternative<NVxx::graphics::report_capture_t>(command) || NVxx::alike_last(command)) continue;
        const auto &state = NVxx::command_surface(command);
        if (const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&command))
            for (const auto &stage : draw->stages) {
                if (!(stage.control0 & (1u << 30))) continue;
                if (stage.offset == key.color) return false;
                // A pitch-linear texture's pitch is its control1's
                if (NVxx::linear_format((stage.format >> 8) & 0xff) && (stage.control1 >> 16) == key.pitch &&
                    stage.offset > key.color && stage.offset - key.color < end - base)
                    return false;
            }
        if (const auto *blit = std::get_if<NVxx::graphics::blit_capture_t>(&command)) {
            const u64 at = gpu.port.backing_address(gpu.port.context, blit->source_offset);
            if (over(at + static_cast<u64>(blit->source_y) * blit->source_pitch,
                     at + static_cast<u64>(blit->source_y + blit->height) * blit->source_pitch))
                return false;
        }
        if (state.zeta_offset == key.color) return false;
        if (const target_key other = key_of(state); !(other == key)) {
            if (other.color == key.color && other.pitch == key.pitch && other.format == key.format) return false;
            continue;
        }
        if (NVxx::writes_colour(command) && state.clip_w && state.clip_h && (state.type == 1 || state.type == 2) &&
            NVxx::surface_bytes(state.format))
            return clears_whole(command, size);
    }
    return false;
}

bool NVxx_host_renderer::blit_source(NVxx::core &gpu, u32 offset, u32 pitch, u32 bytes, u32 width, u32 height,
                                     u32 &format) {
    if (!ready || !width || !height) return false;
    // A 2D surface's pixels are colors: a B8 or G8B8 target's bytes are blitted from memory.
    const auto fits = [&](const NVxx::graphics::surface_t &state, u32 image_width, u32 image_height) {
        return state.type == 1 && state.pitch == pitch && NVxx::surface_bytes(state.format) == bytes &&
               !NVxx::narrow_target(state.format) && image_width >= width && image_height >= height;
    };
    const u64 base = gpu.port.backing_address(gpu.port.context, offset);
    const u64 end = base + static_cast<u64>(height - 1) * pitch + static_cast<u64>(width) * bytes;
    const auto &commands = gpu.host.render_commands;
    for (auto command = commands.rbegin(); command != commands.rend(); ++command) {
        if (NVxx::alike_last(*command) || !NVxx::writes_colour(*command)) continue;
        const auto &state = NVxx::command_surface(*command);
        const auto record = targets.find(key_of(state));
        const u32 image_width = std::max(NVxx::surface_width(state), record != targets.end() ? record->second.width : 0u);
        const u32 image_height = std::max(NVxx::surface_height(state), record != targets.end() ? record->second.height : 0u);
        if (state.color_offset == offset) {
            if (!fits(state, image_width, image_height)) return false;
            format = state.format;
            return true;
        }
        const u64 at = gpu.port.backing_address(gpu.port.context, state.color_offset);
        if (at < end && at + NVxx::surface_span(state, image_width, image_height) > base) return false;
    }
    const target_record *owner = nullptr;
    for (const auto &[key, record] : targets)
        if (key.color == offset && record.serial && (!owner || record.serial > owner->serial)) owner = &record;
    if (!owner || !owner->pending || !fits(owner->state, owner->width, owner->height)) return false;
    format = owner->state.format;
    return true;
}

std::pair<u64, u64> NVxx_host_renderer::span_of(NVxx::core &gpu, const target_key &key) {
    const target_record &record = targets[key];
    const u64 base = gpu.port.backing_address(gpu.port.context, record.state.color_offset);
    return {base, base + NVxx::surface_span(record.state, record.width, record.height)};
}

void NVxx_host_renderer::settle(NVxx::core &gpu, u32 begin, u32 end) {
    store_zetas(gpu, begin, end);
    const size_t last = targets.last_over(begin, end);
    if (last == targets.pending.size()) return;
    if (lazy_stores) {
        pending_batch &all = targets.pending.back();
        const auto target_span = [&](const target_key &key) { return span_of(gpu, key); };
        const std::vector<target_key> order = targets.closure(begin, end, target_span);
        if (order.empty()) return;
        pending_batch stored{};
        stored.stores = std::make_shared<std::vector<NVxx::stored_target>>();
        const auto early_of = [&](const target_key &key) { return early_stores.of(targets[key].last_job); };
        bool early = true;
        u64 early_job = 0;
        for (const target_key &key : order) {
            const auto *found = early_of(key);
            if (!found) { early = false; break; }
            early_job = std::max(early_job, found->job);
        }
        if (early) {
            worker.wait_for(early_job);
            for (const target_key &key : order) {
                const auto &copies = *early_of(key)->stores;
                const auto it = std::find_if(copies.begin(), copies.end(),
                                             [&](const NVxx::stored_target &s) { return key_of(s.state) == key; });
                if (it == copies.end()) { early = false; break; }
                stored.stores->push_back(*it);
            }
        }
        if (early) stored.job = early_job;
        else {
            stored.stores->clear();
            worker.wait_for(all.job);
            NVxx::render_batch read{};
            for (const target_key &key : order) {
                const target_record &record = targets[key];
                NVxx::render_batch::target target{record.state};
                target.dithered = record.dithered;
                read.targets.push_back(target);
            }
            stored.job = all.job;
            worker.wait_for(worker.run([&read, stores = stored.stores](NVxx_renderer &renderer) {
                renderer.read_targets(read, stores);
            }));
        }
        store(gpu, stored);
        for (const target_key &key : order) {
            targets[key].pending = 0;
            const auto span = span_of(gpu, key);
            early_stores.read(key, span.second - span.first);
        }
        targets.leave([&](const target_key &key) { return std::find(order.begin(), order.end(), key) != order.end(); },
                      target_span, gpu.memory_size);
        publish_pending(gpu);
        return;
    }
    for (size_t i = 0; i <= last; ++i) {
        pending_batch batch = std::move(targets.pending.front());
        targets.pending.pop_front();
        worker.wait_for(batch.job);
        store(gpu, batch);
    }
    publish_pending(gpu);
}

// Each pixel's depth in its format's units (NVxx::stored_depth), with Z24S8's stencil byte below it.
void NVxx_host_renderer::store_zetas(NVxx::core &gpu, u32 begin, u32 end) {
    bool stored = false;
    for (auto at = pending_zetas.begin(); at != pending_zetas.end();) {
        const u32 offset = at->first;
        const pending_zeta zeta = at->second;
        if (zeta.base >= end || begin >= zeta.base + zeta.length) {
            ++at;
            continue;
        }
        at = pending_zetas.erase(at);
        stored = true;
        const auto began = std::chrono::steady_clock::now();
        std::vector<f32> depth;
        std::vector<u8> stencil;
        u32 width = 0, height = 0;
        bool read = false;
        worker.wait_for(zeta.job);
        worker.wait_for(worker.run([&](NVxx_renderer &renderer) {
            read = renderer.read_depth_stencil(offset, zeta.pitch, depth, stencil, width, height);
        }));
        if (!read) continue;
        u8 *const memory = gpu.port.memory(gpu.port.context);
        u8 *const out = gpu.port.host_memory ? gpu.port.host_memory(gpu.port.context) : memory;
        const u32 bytes = (zeta.format >> 4 & 3) == 1 ? 2 : 4;
        const u32 rows = std::min(height, zeta.length / zeta.pitch), columns = std::min(width, zeta.pitch / bytes);
        for (u32 y = 0; y < rows; ++y) {
            u8 *row = out + zeta.base + static_cast<u64>(y) * zeta.pitch;
            for (u32 x = 0; x < columns; ++x) {
                const size_t at_pixel = static_cast<size_t>(y) * width + x;
                const u32 value = NVxx::stored_depth(zeta.format, depth[at_pixel]);
                const u32 word = bytes == 2 ? value : value << 8 | stencil[at_pixel];
                std::memcpy(row + static_cast<size_t>(x) * bytes, &word, bytes);
            }
        }
        jsm::g_ram_write_log.note(memory + zeta.base, zeta.length);
        ++zeta_stores;
        zeta_store_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - began).count());
        for (auto &[sampled_at, sampled] : zeta_buffers)
            if (sampled.base < zeta.base + zeta.length && zeta.base < sampled.base + sampled.length) {
                sampled.stamp = log_watch(memory, gpu.memory_size, sampled.base, sampled.length);
                sampled.hash = NVxx::hash_memory(memory, gpu.memory_size, sampled.base, sampled.length, 0);
            }
    }
    if (stored) publish_pending(gpu);
}

bool NVxx_host_renderer::inside(NVxx::core &gpu, const target_key &key, u32 begin, u32 end) const {
    const auto record = targets.find(key);
    if (record == targets.end()) return false;
    const auto &state = record->second.state;
    const u64 base = gpu.port.backing_address(gpu.port.context, state.color_offset);
    const u64 length = NVxx::surface_span(state, record->second.width, record->second.height);
    return length && base >= begin && base + length <= end;
}

bool NVxx_host_renderer::discards(NVxx::core &gpu, u32 begin, u32 end) const {
    if (!lazy_stores || targets.pending.empty()) return false;
    const auto &keys = targets.pending.back().keys;
    return std::any_of(keys.begin(), keys.end(), [&](const target_key &key) { return inside(gpu, key, begin, end); });
}

void NVxx_host_renderer::discard(NVxx::core &gpu, u32 begin, u32 end) {
    if (!discards(gpu, begin, end)) return;
    targets.leave(
        [&](const target_key &key) {
            if (!inside(gpu, key, begin, end)) return false;
            target_record &record = targets[key];
            record.pending = 0;
            record.stored = false;
            return true;
        },
        [&](const target_key &key) { return span_of(gpu, key); }, gpu.memory_size);
    publish_pending(gpu);
}

void NVxx_host_renderer::store_drawn(NVxx::core &gpu) {
    if (lazy_stores) return;
    const u64 finished = worker.finished_jobs().load(std::memory_order_acquire);
    auto &pending = targets.pending;
    if (pending.empty() || pending.front().job > finished) return;
    while (!pending.empty() && pending.front().job <= finished) {
        pending_batch batch = std::move(pending.front());
        pending.pop_front();
        store(gpu, batch);
    }
    publish_pending(gpu);
}

bool NVxx_host_renderer::display(NVxx::core &gpu, const NVxx::scanout_geometry &scanned) {
    if (!start()) return true;
    sealed_frame sealed;
    return seal_frame(gpu, scanned, true, sealed);
}

bool NVxx_host_renderer::seal_frame(NVxx::core &gpu, const NVxx::scanout_geometry &scanned, bool store,
                                    sealed_frame &sealed) {
    displaying = true;
    if (store) store_drawn(gpu);
    const bool behind = batches_waiting.load(std::memory_order_acquire) || worker.room() < 2;
    // The whole load as one batch: Metal failed that command buffer, out of memory.
    flush(gpu);
    vblanks.fetch_add(1, std::memory_order_relaxed);
    if (behind) vblanks_behind.fetch_add(1, std::memory_order_relaxed);
    if (behind && shown_late) {
        shown_late = false;
        return false;
    }
    shown_late = behind;
    auto frame = std::make_shared<NVxx::display_frame>();
    frame->sequence = sealed_frames + 1;
    frame->geometry = scanned;
    const u32 bytes = scanned.bpp / 8;
    if (!scanned.width || !scanned.height || (bytes != 2 && bytes != 4) || scanned.pitch < scanned.width * bytes)
        return true;
    const u8 *const memory = gpu.port.memory(gpu.port.context);
    // The CRTC scans out 16- and 32-bit colors: memory a B8 or G8B8 target drew into shows as those.
    const target_key *shown = nullptr;
    target_record *record = nullptr;
    for (auto &[key, candidate] : targets)
        if (key.color == scanned.start && key.pitch == scanned.pitch && NVxx::surface_bytes(key.format) == bytes &&
            !NVxx::narrow_target(key.format) &&
            candidate.serial && candidate.width >= scanned.width && candidate.height >= scanned.height &&
            (!record || candidate.serial > record->serial)) {
            shown = &key;
            record = &candidate;
        }
    bool drawn = record && (record->pending || record->holds(memory, gpu.memory_size, "scanned target"));
    std::vector<std::pair<u64, NVxx::display_frame::layer>> over;
    bool layered = true;
    {
        const u64 begin = gpu.port.backing_address(gpu.port.context, scanned.start);
        const u64 end = begin + static_cast<u64>(scanned.pitch) * scanned.height;
        const i64 pitch = scanned.pitch;
        for (auto &[key, candidate] : targets) {
            if ((shown && key == *shown) || !candidate.serial ||
                (drawn ? candidate.serial <= record->serial : !candidate.pending))
                continue;
            const auto span = span_of(gpu, key);
            if (span.first >= end || span.second <= begin) continue;
            const i64 offset = static_cast<i64>(span.first) - static_cast<i64>(begin);
            const i64 row = offset >= 0 ? offset / pitch : -((pitch - 1 - offset) / pitch);
            const i64 column = offset - row * pitch;
            if (candidate.state.type == 2 || key.pitch != scanned.pitch || NVxx::surface_bytes(key.format) != bytes ||
                NVxx::narrow_target(key.format) || column % bytes ||
                column + static_cast<i64>(candidate.width) * bytes > pitch ||
                over.size() == NVxx::display_frame::max_layers ||
                (!candidate.pending && !candidate.holds(memory, gpu.memory_size, "target over the scan"))) {
                layered = false;
                break;
            }
            NVxx::display_frame::layer layer{};
            layer.target.color_offset = key.color;
            layer.target.zeta_offset = key.zeta;
            layer.target.pitch = key.pitch;
            layer.target.zeta_pitch = key.zeta_pitch;
            layer.target.format = key.format;
            layer.target.type = 1;
            layer.x = static_cast<i32>(column / bytes);
            layer.y = static_cast<i32>(row);
            layer.dithered = candidate.dithered && bytes == 2;
            over.emplace_back(candidate.serial, layer);
        }
    }
    if (!layered) {
        drawn = false;
        over.clear();
    }
    std::sort(over.begin(), over.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    u64 newest = record && drawn ? record->serial : 0;
    for (const auto &[serial, layer] : over) {
        frame->layers.push_back(layer);
        newest = std::max(newest, serial);
    }
    if (drawn) {
        frame->from_target = true;
        frame->target.color_offset = shown->color;
        frame->target.zeta_offset = shown->zeta;
        frame->target.pitch = shown->pitch;
        frame->target.zeta_pitch = shown->zeta_pitch;
        frame->target.format = shown->format;
        frame->target.type = 1;
        frame->quantize = !full_precision;
        frame->dithered = record->dithered && bytes == 2;
    } else {
        const u64 span = static_cast<u64>(scanned.pitch) * scanned.height;
        if ((!store || lazy_stores) && !layered)
            settle(gpu, scanned.start, static_cast<u32>(std::min<u64>(static_cast<u64>(scanned.start) + span, 0xffffffffu)));
        const u32 row = scanned.width * bytes;
        frame->memory_stride = (row + 3) & ~3u;
        frame->memory.assign(static_cast<size_t>(frame->memory_stride) * scanned.height, 0);
        for (u32 y = 0; y < scanned.height; ++y) {
            const u64 at = gpu.port.backing_address(gpu.port.context, scanned.start + y * scanned.pitch);
            if (at + row <= gpu.memory_size)
                std::memcpy(frame->memory.data() + static_cast<size_t>(y) * frame->memory_stride, memory + at, row);
        }
    }
    if ((!store || lazy_stores) && gpu.pvideo.shown >= 0) {
        const auto &bank = gpu.pvideo.buffers[gpu.pvideo.shown];
        const u64 source = static_cast<u64>(bank.base) + bank.offset;
        const u64 length = static_cast<u64>(bank.format & 0x1fff) * ((bank.size_in >> 16) & 0x7ff);
        settle(gpu, static_cast<u32>(std::min<u64>(source, 0xffffffffu)), static_cast<u32>(std::min<u64>(source + length, 0xffffffffu)));
    }
    frame->overlay = gpu.pvideo.seal(memory, gpu.memory_size, scanned.width, scanned.height);
    frame->ramp_on = gpu.display_ramp(frame->ramp);
    const bool share = share_display.load(std::memory_order_relaxed);
    const composed_key key{newest, render_sixths.load(std::memory_order_relaxed), share};
    const bool redo = display_redo.exchange(false, std::memory_order_relaxed);
    const auto same_layers = [](const NVxx::display_frame &a, const NVxx::display_frame &b) {
        return std::equal(a.layers.begin(), a.layers.end(), b.layers.begin(), b.layers.end(),
                          [](const NVxx::display_frame::layer &x, const NVxx::display_frame::layer &y) {
                              return key_of(x.target) == key_of(y.target) && x.x == y.x && x.y == y.y &&
                                     x.dithered == y.dithered;
                          });
    };
    if (store && !redo && last_sealed && key == last_composed && gpu.pvideo.shown < 0 && last_sealed->overlay_free &&
        same_layers(*frame, *last_sealed) &&
        frame->from_target == last_sealed->from_target && frame->geometry.start == last_sealed->geometry.start &&
        frame->geometry.width == last_sealed->geometry.width && frame->geometry.height == last_sealed->geometry.height &&
        frame->geometry.pitch == last_sealed->geometry.pitch && frame->geometry.bpp == last_sealed->geometry.bpp &&
        frame->ramp_on == last_sealed->ramp_on && (!frame->ramp_on || frame->ramp == last_sealed->ramp) &&
        (frame->from_target ? frame->target.format == last_sealed->target.format : frame->memory == last_sealed->memory)) {
        shown_late = false;
        return true;
    }
    frame->overlay_free = gpu.pvideo.shown < 0;
    last_sealed = frame;
    last_composed = key;
    ++sealed_frames;
    sealed.sequence = frame->sequence;
    sealed.job = worker.run([this, frame, share](NVxx_renderer &renderer) {
        const i32 slot = claim_display();
        if (slot < 0) {
            display_redo.store(true, std::memory_order_relaxed);
            return;
        }
        const bool composed = renderer.compose_display(*frame, static_cast<u32>(slot), share,
                                                       [this, slot, sequence = frame->sequence, &renderer] {
            publish_display(static_cast<u32>(slot), sequence, renderer.display_info(static_cast<u32>(slot)));
        });
        if (!composed) {
            abandon_display(static_cast<u32>(slot));
            display_redo.store(true, std::memory_order_relaxed);
        }
    });
    return true;
}

bool NVxx_host_renderer::show_frame(NVxx::core &gpu, const NVxx::scanout_geometry &scanned, bool exact, u32 *out,
                                    u32 out_stride, u32 width, u32 height) {
    if (!start()) return false;
    sealed_frame sealed;
    if (exact) {
        worker.settle();
        if (!seal_frame(gpu, scanned, false, sealed) || !sealed.sequence) return false;
        worker.wait_for(sealed.job);
        return take_display(out, out_stride, width, height, sealed.sequence);
    }
    seal_frame(gpu, scanned, false, sealed);
    return take_display(out, out_stride, width, height);
}

i32 NVxx_host_renderer::claim_display() {
    std::lock_guard guard(display_lock);
    i32 best = -1;
    for (i32 slot = 0; slot < static_cast<i32>(displays.size()); ++slot) {
        const display_record &d = displays[slot];
        if (d.composing || d.held || slot == newest_display) continue;
        if (best < 0 || d.sequence < displays[best].sequence) best = slot;
    }
    if (best >= 0) displays[best].composing = true;
    return best;
}

void NVxx_host_renderer::publish_display(u32 slot, u64 sequence, const NVxx_renderer::display_image &image) {
    {
        std::lock_guard guard(display_lock);
        display_record &d = displays[slot];
        d.composing = false;
        d.sequence = sequence;
        d.image = image;
        d.published = std::chrono::steady_clock::now();
        if (newest_display < 0 || sequence > displays[newest_display].sequence) newest_display = static_cast<i32>(slot);
    }
    display_published.notify_all();
}

void NVxx_host_renderer::abandon_display(u32 slot) {
    std::lock_guard guard(display_lock);
    displays[slot].composing = false;
}

bool NVxx_host_renderer::acquire_display(shown_display &shown) {
    std::lock_guard guard(display_lock);
    if (newest_display < 0) return false;
    display_record &d = displays[newest_display];
    ++d.held;
    shown = {static_cast<u32>(newest_display), d.sequence, d.image.generation, d.image.texture, d.image.memory_fd, d.image.memory_size,
             d.image.memory_type, d.image.device_uuid, d.image.width, d.image.height, d.image.sixths};
    return true;
}

bool NVxx_host_renderer::wait_display_since(std::chrono::steady_clock::time_point since,
                                            std::chrono::steady_clock::time_point until) {
    std::unique_lock guard(display_lock);
    return display_published.wait_until(guard, until, [&] {
        return newest_display >= 0 && displays[newest_display].published >= since;
    });
}

void NVxx_host_renderer::release_display(u32 slot) {
    std::lock_guard guard(display_lock);
    if (slot < displays.size() && displays[slot].held) --displays[slot].held;
}

bool NVxx_host_renderer::take_display(u32 *out, u32 out_stride, u32 width, u32 height, u64 sequence) {
    std::lock_guard guard(display_lock);
    if (newest_display < 0 || !out || displays[newest_display].sequence < sequence) return false;
    const auto &image = displays[newest_display].image;
    if (!image.pixels) return false;
    const u32 *const pixels = show_right_eye && image.right_pixels ? image.right_pixels : image.pixels;
    const u32 frame_width = image.frame_width, frame_height = image.frame_height;
    const u32 columns = std::min(width, frame_width);
    for (u32 y = 0; y < height; ++y) {
        u32 *row = out + static_cast<size_t>(y) * out_stride;
        if (y < frame_height) {
            std::memcpy(row, pixels + static_cast<size_t>(y) * frame_width, static_cast<size_t>(columns) * 4);
            std::fill(row + columns, row + width, 0xff000000u);
        } else {
            std::fill(row, row + width, 0xff000000u);
        }
    }
    return true;
}

bool NVxx_host_renderer::take_stereo_display(u32 *left, u32 *right, u32 stride, u32 width, u32 height,
                                             u64 &sequence) {
    std::lock_guard guard(display_lock);
    if (newest_display < 0 || !left || !right || displays[newest_display].sequence <= sequence) return false;
    const auto &image = displays[newest_display].image;
    if (!image.pixels) return false;
    sequence = displays[newest_display].sequence;
    const u32 frame_width = image.frame_width, frame_height = image.frame_height;
    const u32 columns = std::min(width, frame_width);
    for (u32 eye = 0; eye < 2; ++eye) {
        const u32 *from = eye && image.right_pixels ? image.right_pixels : image.pixels;
        u32 *out = eye ? right : left;
        for (u32 y = 0; y < height; ++y) {
            u32 *row = out + static_cast<size_t>(y) * stride;
            if (y < frame_height) {
                std::memcpy(row, from + static_cast<size_t>(y) * frame_width, static_cast<size_t>(columns) * 4);
                std::fill(row + columns, row + width, 0xff000000u);
            } else {
                std::fill(row, row + width, 0xff000000u);
            }
        }
    }
    return true;
}

void NVxx_host_renderer::store(NVxx::core &gpu, pending_batch &batch) {
    u8 *const memory = gpu.port.memory(gpu.port.context);
    u8 *const out = gpu.port.host_memory ? gpu.port.host_memory(gpu.port.context) : memory;
    if (batch.stores)
    for (auto &stored : *batch.stores) {
        const auto &state = stored.state;
        const u64 base = gpu.port.backing_address(gpu.port.context, state.color_offset);
        const size_t row = static_cast<size_t>(stored.width) * stored.bytes;
        const u64 length = NVxx::surface_span(state, stored.width, stored.height);
        if (!length || base + length > gpu.memory_size || stored.rows.size() < row * stored.height) continue;
        if (state.type == 2) {
            const u32 log_u = (state.format >> 16) & 0xff, log_v = state.format >> 24;
            NVxx::swizzle_rect(stored.rows.data(), row, stored.width, stored.height, stored.bytes,
                               NVxx::swizzle_for(1u << log_u, 1u << log_v), out + base);
        } else {
            for (u32 y = 0; y < stored.height; ++y)
                std::memcpy(out + base + static_cast<u64>(y) * state.pitch, stored.rows.data() + y * row, row);
        }
        target_record &record = targets[key_of(state)];
        record.stored = true;
        jsm::g_ram_write_log.note(memory + base, length);
        record.stored_stamp = log_watch(memory, gpu.memory_size, base, length);
        record.stored_hash = NVxx::hash_memory(memory, gpu.memory_size, base, length, 0);
        for (auto &[offset, zeta] : zeta_buffers)
            if (zeta.base < base + length && base < zeta.base + zeta.length) {
                zeta.stamp = log_watch(memory, gpu.memory_size, zeta.base, zeta.length);
                zeta.hash = NVxx::hash_memory(memory, gpu.memory_size, zeta.base, zeta.length, 0);
            }
        record.stored_base = base;
        record.stored_length = length;
        // The scanout reads rows: only a pitch-linear target can be presented.
        if (!stored.rgba.empty() && state.type == 1) {
            presented_target &shown = presented[static_cast<u32>(base)];
            shown.pitch = state.pitch;
            shown.width = stored.width;
            shown.height = stored.height;
            shown.bytes = stored.bytes;
            shown.hash = record.stored_hash;
            shown.rgba = std::move(stored.rgba);
        }
    }
    for (const target_key &key : batch.keys) --targets[key].pending;
    gpu.host.stored = std::max(gpu.host.stored, batch.job);
}

void NVxx_host_renderer::publish_pending(NVxx::core &gpu) {
    ++gpu.host.pending_generation;
    targets.pending_memory(gpu.memory_size, gpu.host.store_pages, gpu.host.store_ranges, gpu.host.store_begin,
                           gpu.host.store_end);
    // A batch's memory the pending colour targets cover takes their pixels composed in (apply_overlays), as its
    // textures' does: the draws that read it as vertices wait for nothing (compose_vertex_reads).
    gpu.host.compose_reads = lazy_stores && !inspect_on;
    gpu.host.zeta_ranges.clear();
    for (const auto &[offset, zeta] : pending_zetas) gpu.host.zeta_ranges.emplace_back(zeta.base, zeta.base + zeta.length);
    if (!pending_zetas.empty()) {
        auto &ranges = gpu.host.store_ranges;
        auto &pages = gpu.host.store_pages;
        u32 first = gpu.host.store_end ? gpu.host.store_begin : 0xffffffffu, last = gpu.host.store_end;
        for (const auto &[offset, zeta] : pending_zetas) {
            const u32 end = zeta.base + zeta.length;
            ranges.emplace_back(zeta.base, end);
            first = std::min(first, zeta.base);
            last = std::max(last, end);
            const u64 final_page = std::min<u64>((static_cast<u64>(end) - 1) >> 12, static_cast<u64>(pages.size()) * 64 - 1);
            for (u64 page = zeta.base >> 12; page <= final_page; ++page) pages[page >> 6] |= static_cast<u64>(1) << (page & 63);
        }
        std::sort(ranges.begin(), ranges.end());
        size_t joined = 0;
        for (const auto &range : ranges) {
            if (joined && range.first <= ranges[joined - 1].second)
                ranges[joined - 1].second = std::max(ranges[joined - 1].second, range.second);
            else ranges[joined++] = range;
        }
        ranges.resize(joined);
        gpu.host.store_begin = first;
        gpu.host.store_end = last;
    }
    if (service) published_pending = true;
    else if (gpu.port.pending_published) gpu.port.pending_published(gpu.port.context);
}

void NVxx_host_renderer::after_service(NVxx::core &gpu) {
    if (!published_pending) return;
    published_pending = false;
    if (gpu.port.pending_published) gpu.port.pending_published(gpu.port.context);
}

bool NVxx_host_renderer::present(NVxx::core &gpu, u32 offset, u32 pitch, u32 width, u32 height, u32 *out,
                                 u32 out_stride) {
    if (!full_precision || !ready) return false;
    const auto found = presented.find(offset);
    if (found == presented.end()) return false;
    const presented_target &shown = found->second;
    if (shown.pitch != pitch || width > shown.width || height > shown.height ||
        shown.rgba.size() < static_cast<size_t>(shown.width) * shown.height)
        return false;
    const u8 *memory = gpu.port.memory(gpu.port.context);
    const u64 length = static_cast<u64>(shown.pitch) * (shown.height - 1) + static_cast<u64>(shown.width) * shown.bytes;
    if (NVxx::hash_memory(memory, gpu.memory_size, offset, length, 0) != shown.hash) return false;
    for (u32 y = 0; y < height; ++y) {
        const u32 *source = shown.rgba.data() + static_cast<size_t>(y) * shown.width;
        u32 *destination = out + static_cast<size_t>(y) * out_stride;
        for (u32 x = 0; x < width; ++x) {
            const u32 rgba = source[x];
            destination[x] = 0xff000000u | (rgba & 0xff) << 16 | (rgba & 0xff00) | (rgba >> 16 & 0xff);
        }
    }
    return true;
}

NVxx_host_renderer::~NVxx_host_renderer() {
    u64 calls = 0;
    for (const auto &t : served) calls += t.count;
    if (calls) {
        const char *report = std::getenv("NVXX_HOST_REPORT");
        if (report ? std::strcmp(report, "0") != 0 : console_diagnostics) {
            static const char *const names[8]{"flush", "settle", "display", "take_display",
                                              "store_drawn", "wait_drawn", "show_frame", "discard"};
            std::fprintf(stderr, "[nvxx-host] service calls (machine waits):");
            for (u32 n = 0; n < served.size(); ++n)
                if (served[n].count)
                    std::fprintf(stderr, " %s=%llu/%.1fms/max%.2fms", names[n],
                        static_cast<unsigned long long>(served[n].count), served[n].ns / 1e6, served[n].max_ns / 1e6);
            std::fprintf(stderr, "\n[nvxx-host] render thread busy=%.1fms callers-blocked=%.1fms\n",
                worker.busy_ns() / 1e6, worker.waited_ns() / 1e6);
            std::fprintf(stderr, "[nvxx-host] flush targets=%llu previous-still-pending=%llu memory-not-newest=%llu "
                                 "overlaid=%llu targets/%llu textures\n",
                static_cast<unsigned long long>(flush_targets), static_cast<unsigned long long>(flush_waiting), static_cast<unsigned long long>(flush_not_newest),
                static_cast<unsigned long long>(flush_overlaid_targets), static_cast<unsigned long long>(flush_overlaid_textures));
            if (zeta_stores)
                std::fprintf(stderr, "[nvxx-host] zeta stores=%llu/%.1fms (depths a read of their memory waited for)\n",
                    static_cast<unsigned long long>(zeta_stores), zeta_store_ns / 1e6);
            if (source.draws)
                std::fprintf(stderr, "[nvxx-host] draws=%llu joined: same state=%llu, compared=%llu\n",
                    static_cast<unsigned long long>(source.draws), static_cast<unsigned long long>(source.same_state_joins),
                    static_cast<unsigned long long>(source.compared_joins));
            if (source.kept_textures)
                std::fprintf(stderr, "[nvxx-host] textures kept as drawn for CPU writes over them=%llu\n",
                    static_cast<unsigned long long>(source.kept_textures));
            if (worker.running()) {
                const auto &r = worker.settled_renderer();
                std::fprintf(stderr, "[nvxx-host] render thread: gpu-fence-waits=%.1fms pipelines=%llu/%.1fms "
                                     "(generic, built while drawing: %llu/%.1fms)\n",
                    r.gpu_wait_ns.load() / 1e6, static_cast<unsigned long long>(r.pipeline_count.load()), r.pipeline_ns.load() / 1e6,
                    static_cast<unsigned long long>(r.generic_pipeline_count.load()), r.generic_pipeline_ns.load() / 1e6);
                if (const u64 switched = r.switched_textures.load())
                    std::fprintf(stderr, "[nvxx-host] render thread: texture switches=%llu, to images kept=%llu\n",
                        static_cast<unsigned long long>(switched), static_cast<unsigned long long>(r.reused_versions.load()));
            }
        }
    }
    if (const char *report = std::getenv("NVXX_HOST_REPORT"); report ? std::strcmp(report, "0") != 0 : console_diagnostics)
        if (const auto log = jsm::g_ram_write_log.stats(); log.sessions) {
            std::fprintf(stderr, "[nvxx-host] RAM write log: hashes spared=%llu (+%llu textures) hashed=%llu "
                                 "missed=%llu%s; sessions=%llu folded=%llu cooled=%llu watched=%llu pages\n",
                static_cast<unsigned long long>(coherence::source_check::count.unhashed), static_cast<unsigned long long>(source.log_unhashed),
                static_cast<unsigned long long>(coherence::source_check::count.hashed),
                static_cast<unsigned long long>(coherence::source_check::count.missed),
                coherence::source_check::verify ? " (verified)" : "", static_cast<unsigned long long>(log.sessions),
                static_cast<unsigned long long>(log.folded), static_cast<unsigned long long>(log.cooled), static_cast<unsigned long long>(log.watched_pages));
        }
    worker.stop();
    if (!vk) return;
    vk->destroy();
    delete vk;
}

void NVxx_host_renderer::inspect_follow() {
    const bool wanted = inspecting.load(std::memory_order_relaxed);
    if (wanted == inspect_on) return;
    inspect_on = wanted;
    inspect_open.reset();
    inspect_used.clear();
    inspect_library.clear();
    inspect_replaced.clear();
    if (wanted) source.resend_textures();
}

NVxx_host_renderer::inspect_brought NVxx_host_renderer::inspect_gather(const NVxx::render_batch &batch) {
    inspect_brought brought;
    for (const auto &image : batch.textures) {
        brought.textures.emplace_back(image.key, std::make_shared<const std::vector<u8>>(image.bytes));
        brought.bytes += image.bytes.size();
    }
    brought.evictions = batch.evictions;
    brought.commands = static_cast<u32>(batch.commands.size());
    for (const auto &command : batch.commands) {
        if (const auto *draw = std::get_if<NVxx::graphics::draw_capture_t>(&command)) {
            brought.bytes += sizeof(*draw) + draw->vertices.size() * 16 + draw->raw.size() * 3 +
                             (draw->elements.size() + draw->raw_indices.size()) * 4;
            for (const auto &stage : draw->stages)
                if (stage.control0 & (1u << 30)) brought.used.push_back(NVxx::texture_key_of(stage));
        } else {
            brought.bytes += sizeof(command);
        }
    }
    for (const auto &target : batch.targets) brought.bytes += target.memory.size();
    return brought;
}

void NVxx_host_renderer::inspect_keep(NVxx::core &gpu, std::shared_ptr<NVxx::render_batch> batch, u64 job,
                                      u32 flipped_at, inspect_brought &&brought) {
    const auto replace = [&](const NVxx::texture_key &key) {
        if (inspect_replaced.count(key)) return;
        const auto held = inspect_library.find(key);
        inspect_replaced.emplace(key, held == inspect_library.end() ? nullptr : held->second);
    };
    for (const auto &key : brought.evictions) {
        replace(key);
        inspect_library.erase(key);
    }
    for (const auto &[key, bytes] : brought.textures) {
        replace(key);
        inspect_library[key] = bytes;
    }
    const u32 count = brought.commands;
    const auto add = [&](u32 first, u32 end) {
        if (!inspect_open) {
            inspect_open = std::make_shared<NVxx_inspect_frame>();
            inspect_began = gpu.vblank_count();
        }
        inspect_open->bytes += count ? brought.bytes * (end - first) / count : 0;
        inspect_open->batches.push_back({batch, job, brought.textures, first, end});
        inspect_used.insert(brought.used.begin(), brought.used.end());
    };
    if (flipped_at <= count) {
        if (flipped_at) add(0, flipped_at);
        inspect_close(gpu);
        if (flipped_at < count) add(flipped_at, count);
    } else {
        if (inspect_open && gpu.vblank_count() - inspect_began >= inspect_unflipped) inspect_close(gpu);
        add(0, count);
    }
}

void NVxx_host_renderer::inspect_close(NVxx::core &gpu) {
    if (!inspect_open || inspect_open->batches.empty()) return;
    auto frame = std::move(inspect_open);
    frame->number = ++inspect_number;
    frame->scanned = gpu.scanout();
    for (const auto &key : inspect_used) {
        const auto replaced = inspect_replaced.find(key);
        const std::shared_ptr<const std::vector<u8>> *bytes = nullptr;
        if (replaced != inspect_replaced.end()) bytes = &replaced->second;
        else if (const auto held = inspect_library.find(key); held != inspect_library.end()) bytes = &held->second;
        if (bytes && *bytes) frame->textures.emplace_back(key, *bytes);
    }
    inspect_used.clear();
    inspect_replaced.clear();
    std::vector<u32> wanted = NVxx_inspector::sampled(*frame);
    {
        std::lock_guard guard(inspect_lock);
        u64 next = frame->number;
        for (auto it = inspect_kept.rbegin(); it != inspect_kept.rend() && (*it)->number + 1 == next &&
                                              frame->number - (*it)->number < inspect_end_frames; ++it) {
            for (const u32 offset : NVxx_inspector::sampled(**it))
                if (std::find(wanted.begin(), wanted.end(), offset) == wanted.end()) wanted.push_back(offset);
            next = (*it)->number;
        }
    }
    if (!wanted.empty()) {
        frame->end_state = std::make_shared<std::vector<NVxx_inspect_seed>>();
        frame->end_state_bytes = std::make_shared<std::atomic<u64>>(0);
        frame->end_job = worker.run([state = frame->end_state, bytes = frame->end_state_bytes, wanted](NVxx_renderer &renderer) {
            u64 read = 0;
            for (const u32 offset : wanted) {
                NVxx_inspect_seed seed;
                if (!renderer.read_latest_target(offset, seed.target, seed.pixels)) continue;
                read += sizeof seed + seed.pixels.size() * sizeof seed.pixels[0];
                state->push_back(std::move(seed));
            }
            bytes->store(read, std::memory_order_relaxed);
        });
    }
    std::lock_guard guard(inspect_lock);
    inspect_kept_bytes += frame->bytes;
    inspect_kept.push_back(std::move(frame));
    // The targets read for a replay count too, once the render thread has read them.
    const auto snapshots = [](const NVxx_inspect_frame &kept) {
        return kept.end_state_bytes ? kept.end_state_bytes->load(std::memory_order_relaxed) : 0;
    };
    u64 held = inspect_kept_bytes;
    for (const auto &kept : inspect_kept) held += snapshots(*kept);
    while (inspect_kept.size() > 1 &&
           (held > inspect_ceiling || (inspect_kept.size() > inspect_frames_kept && held > inspect_budget))) {
        held -= std::min(held, inspect_kept.front()->bytes + snapshots(*inspect_kept.front()));
        inspect_kept_bytes -= inspect_kept.front()->bytes;
        inspect_kept.pop_front();
    }
}

void NVxx_host_renderer::inspect_memory(u64 limit) {
    // Frames up to inspect_frames_kept within the limit (1 GiB when not told); past them 1 GiB at most.
    constexpr u64 gib = 1ull << 30;
    const u64 ceiling = limit ? limit : gib;
    std::lock_guard guard(inspect_lock);
    inspect_ceiling = ceiling;
    inspect_budget = std::min(gib, ceiling);
}

std::vector<std::shared_ptr<const NVxx_inspect_frame>> NVxx_host_renderer::inspect_frames() {
    std::lock_guard guard(inspect_lock);
    return {inspect_kept.begin(), inspect_kept.end()};
}

void NVxx_host_renderer::inspect_clear() {
    std::lock_guard guard(inspect_lock);
    inspect_kept.clear();
    inspect_kept_bytes = 0;
}
#endif
