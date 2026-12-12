#pragma once

#ifdef JSM_VULKAN
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "helpers/int.h"
#include "component/gpu/nvxx/nvxx.h"
#include "component/gpu/nvxx/render_batch.h"
#include "component/gpu/coherence/host_copies.h"
#include "render/nvxx_inspect_vk.h"
#include "render/nvxx_render_worker_vk.h"
#include "render/host_display.h"

struct vk_context;

struct NVxx_host_renderer {
    void attach(NVxx::core &gpu, void (*call_service)(void *request) = nullptr, bool honest_fences = true);
    static i32 serve(void *, void *request) noexcept;
    struct service_request {
        NVxx_host_renderer *self{};
        NVxx::core *gpu{};
        enum class kind : u32 {
            flush, settle, display, take_display, store_drawn, wait_drawn, show_frame, discard
        } what{};
        u32 begin{}, end{};
        u64 job{};
        NVxx::scanout_geometry geometry{};
        u32 *out{};
        u32 out_stride{}, width{}, height{};
        bool exact{};
        bool result{};
    };
    static constexpr size_t request_bytes = sizeof(service_request);
    struct served_totals { u64 count{}, ns{}, max_ns{}; };
    std::array<served_totals, 8> served{};
    u64 flush_targets{}, flush_waiting{}, flush_not_newest{}, flush_overlaid_targets{}, flush_overlaid_textures{};
    u64 zeta_stores{}, zeta_store_ns{};
#if defined(NVXX_KEPT_VERTICES)
    struct raw_block {
        u64 id{}, stamp{}, flush{}, seen{}, rest_until{};
        u32 rewrites{};
        u8 hits{}, need{};
    };
    struct seen_once { u64 key{}, flush{}; };
    struct alignas(64) raw_slot {
        u64 key{};
        raw_block block;
    };
    std::vector<raw_slot> raw_slots;
    size_t raw_live{};
    u32 raw_shift{};
    raw_slot &raw_slot_of(u64 key);
    void raw_slots_rebuild(size_t slots, u64 flush, u64 oldest, size_t keep);
    std::array<seen_once, 4096> raw_seen_once{};
    std::vector<u64> raw_block_ages;
    u64 raw_block_ids{}, raw_flushes{};
    void mark_raw_blocks(NVxx::core &gpu, NVxx::render_batch &batch);
#endif
    std::atomic<bool> full_precision{true};
    std::atomic<u32> render_sixths{NVxx_renderer::scale_one};
    std::atomic<bool> pool_targets{}; // render scale Auto follows the GPU's load: scale changes are expected
    std::atomic<bool> time_gpu{false};
    std::atomic<u64> vblanks{}, vblanks_behind{};
    bool precise_math{};
    // Above 1x, a clip's edges sampled as at 1x (NVxx_renderer::set_exact_edges).
    bool exact_edges{};
    // "Vertex copies on the GPU": vertex runs the CPU leaves alone stay in the renderer's ring.
    std::atomic<bool> gpu_vertex_copies{false};
    bool stereo{};
    std::atomic<f32> stereo_separation{0.04f}, stereo_convergence{1.f};
    bool show_right_eye{};
    void (*observe)(void *context, const NVxx::core &gpu){};
    void *observe_context{};
    std::atomic<bool> inspecting{false};
    static constexpr size_t inspect_frames_kept = 60;
    // Up to inspect_frames_kept frames within inspect_ceiling, older ones beyond that down to inspect_budget.
    // inspect_memory sets them from the memory the inspector may keep frames in (a setting of the frontend's).
    u64 inspect_budget{1ull << 30}, inspect_ceiling{1ull << 30};
    void inspect_memory(u64 limit);
    static constexpr u64 inspect_unflipped = 30;
    static constexpr u64 inspect_end_frames = 8;
    std::vector<std::shared_ptr<const NVxx_inspect_frame>> inspect_frames();
    [[nodiscard]] u64 finished_job() const { return worker.finished_jobs().load(std::memory_order_acquire); }
    void inspect_clear();
    [[nodiscard]] u64 render_busy_ns() const { return worker.busy_ns(); }
    [[nodiscard]] u64 render_wait_ns() const { return worker.waited_ns(); }
    [[nodiscard]] u64 gpu_wait_ns() const { return worker.gpu_wait_ns(); }
    [[nodiscard]] u64 gpu_busy_ns() const { return worker.gpu_busy_ns(); }
    [[nodiscard]] u64 gpu_timed_renders() const { return worker.gpu_timed_renders(); }

    void flush(NVxx::core &gpu);
    void settle(NVxx::core &gpu, u32 begin, u32 end);
    void discard(NVxx::core &gpu, u32 begin, u32 end);
    [[nodiscard]] bool discards(NVxx::core &gpu, u32 begin, u32 end) const;
    bool blit_source(NVxx::core &gpu, u32 offset, u32 pitch, u32 bytes, u32 width, u32 height, u32 &format);
    bool display(NVxx::core &gpu, const NVxx::scanout_geometry &scanned);
    bool take_display(u32 *out, u32 out_stride, u32 width, u32 height, u64 sequence = 0);
    bool take_stereo_display(u32 *left, u32 *right, u32 stride, u32 width, u32 height, u64 &sequence);
    bool show_frame(NVxx::core &gpu, const NVxx::scanout_geometry &scanned, bool exact, u32 *out, u32 out_stride,
                    u32 width, u32 height);

    std::atomic<bool> share_display{false};
    using shown_display = host_shown_display;
    bool acquire_display(shown_display &shown);
    void release_display(u32 slot);
    bool wait_display_since(std::chrono::steady_clock::time_point since, std::chrono::steady_clock::time_point until);
    u32 pipeline_progress(u32 &total) const;
    void wait_pipelines() const;
    ~NVxx_host_renderer();

private:
    bool present(NVxx::core &gpu, u32 offset, u32 pitch, u32 width, u32 height, u32 *out, u32 out_stride);
    service_request card, settling, settling_job;
    // The pull job's thread asks beside the CPU's (a settle beside a display taken): each has its own request.
    service_request &request_slot() { return NVxx::core::on_pull_job ? settling_job : settling; }
    void (*service)(void *request){};
    vk_context *vk{};
    std::string shader_pack; // the machine's (NVxx::core::host_interface::shader_pack_folder), as it attached
    NVxx_render_worker worker;
    NVxx::render_source source;
    bool tried{}, ready{};
    bool start();
    std::atomic<u32> batches_waiting{};
    void store_drawn(NVxx::core &gpu);
    struct display_record {
        u64 sequence{};
        bool composing{};
        u32 held{};
        NVxx_renderer::display_image image{};
        std::chrono::steady_clock::time_point published{};
    };
    std::mutex display_lock;
    std::condition_variable display_published;
    std::array<display_record, NVxx_renderer::display_slots> displays{};
    i32 newest_display{-1};
    u64 sealed_frames{};
    bool shown_late{};
    bool displaying{};
    bool lazy_stores{};
    struct sealed_frame { u64 sequence{}, job{}; };
    bool seal_frame(NVxx::core &gpu, const NVxx::scanout_geometry &scanned, bool store, sealed_frame &sealed);
    i32 claim_display();
    void publish_display(u32 slot, u64 sequence, const NVxx_renderer::display_image &image);
    void abandon_display(u32 slot);

    struct target_key {
        u32 color{}, zeta{}, pitch{}, zeta_pitch{}, format{};
        bool operator==(const target_key &) const = default;
    };
    struct target_key_hash {
        size_t operator()(const target_key &k) const {
            u64 h = 1469598103934665603ull;
            for (u32 v : {k.color, k.zeta, k.pitch, k.zeta_pitch, k.format}) h = (h ^ v) * 1099511628211ull;
            return static_cast<size_t>(h ^ (h >> 32));
        }
    };
    static target_key key_of(const NVxx::graphics::surface_t &state) {
        return {state.color_offset, state.zeta_offset, state.pitch, state.zeta_pitch,
                NVxx::target_format(state.format)};
    }
    struct composed_key {
        u64 serial{};
        u32 sixths{};
        bool share{};
        bool operator==(const composed_key &) const = default;
    };
    std::shared_ptr<const NVxx::display_frame> last_sealed;
    composed_key last_composed{};
    std::atomic<bool> display_redo{false};
    struct target_record : coherence::host_copy {
        NVxx::graphics::surface_t state{};
        u32 width{}, height{};
        bool dithered{};
    };
    using stored_targets = std::shared_ptr<std::vector<NVxx::stored_target>>;
    using target_copies = coherence::host_copies<target_key, target_record, target_key_hash, stored_targets>;
    target_copies targets;
    [[nodiscard]] bool inside(NVxx::core &gpu, const target_key &key, u32 begin, u32 end) const;
    std::pair<u64, u64> span_of(NVxx::core &gpu, const target_key &key);
    coherence::early_stores<target_key, target_key_hash, stored_targets> early_stores;
    // In a tile region with Z compression a clear only marks the tiles cleared, and memory keeps
    // what it held until draws write depth there: Chaos Theory's loading screens show the movie
    // memory under the zeta buffer they clear first.
    struct zeta_buffer {
        u32 pitch{};
        u64 base{}, length{}, hash{};
        bool drawn{};
        u64 stamp{};
        bool operator==(const zeta_buffer &o) const {
            return pitch == o.pitch && base == o.base && length == o.length && hash == o.hash && drawn == o.drawn;
        }
    };
    std::unordered_map<u32, zeta_buffer> zeta_buffers;
    // Zetas outside compressed tiles that handed batches wrote, by zeta offset: their memory gets the NV2A's depths
    // and stencils when the CPU or a GPU read reaches it (settle), as a target's gets its pixels.
    struct pending_zeta {
        u32 base{}, length{}, pitch{}, format{};
        u64 job{};
    };
    std::unordered_map<u32, pending_zeta> pending_zetas;
    void store_zetas(NVxx::core &gpu, u32 begin, u32 end);
    void resolve_sampled_targets(NVxx::core &gpu, NVxx::render_batch &batch);
    void settle_shared_memory(NVxx::core &gpu);
    bool settle_first_shared(NVxx::core &gpu, bool overlays);
    bool memory_texture(const NVxx::graphics::tex_stage_t &stage, const NVxx::texture_layout &layout);
    bool cube_face(const target_key &key, const NVxx::texture_layout &layout);
    std::unordered_set<target_key, target_key_hash> overlay_targets;
    std::unordered_set<NVxx::texture_key, NVxx::texture_key_hash> overlay_textures;
    std::vector<std::pair<u64, u64>> overlay_spans;
    struct pending_image {
        NVxx::render_batch::overlay_source source;
        target_key key;
        u64 end{}, serial{};
    };
    std::unordered_set<target_key, target_key_hash> overlay_dead;
    std::vector<pending_image> overlay_pool;
    std::unordered_map<target_key, std::pair<u64, u32>, target_key_hash> overlay_sources;
    static constexpr u32 overlay_source_runs = 32;
    std::vector<NVxx::render_batch::overlay_source> overlays_over(u64 begin, u64 end) const;
    std::vector<NVxx::render_batch::vertex_overlay> compose_vertex_reads(NVxx::core &gpu);
    static bool clears_whole(const NVxx::graphics::render_command &command, std::pair<u32, u32> size);
    bool cleared_before_use(NVxx::core &gpu, const std::vector<NVxx::graphics::render_command> &commands,
                            const target_key &key, std::pair<u32, u32> size);
    using pending_batch = target_copies::batch;
    void store(NVxx::core &gpu, pending_batch &batch);
    void publish_pending(NVxx::core &gpu);
    bool published_pending{};
    void after_service(NVxx::core &gpu);
    struct presented_target {
        u32 pitch{}, width{}, height{}, bytes{};
        u64 hash{};
        std::vector<u32> rgba;
    };
    std::unordered_map<u32, presented_target> presented;
    std::mutex inspect_lock;
    std::deque<std::shared_ptr<const NVxx_inspect_frame>> inspect_kept;
    u64 inspect_kept_bytes{};
    bool inspect_on{};
    std::shared_ptr<NVxx_inspect_frame> inspect_open;
    std::unordered_set<NVxx::texture_key, NVxx::texture_key_hash> inspect_used;
    using inspect_textures = std::unordered_map<NVxx::texture_key, std::shared_ptr<const std::vector<u8>>, NVxx::texture_key_hash>;
    inspect_textures inspect_library, inspect_replaced;
    u64 inspect_began{};
    u64 inspect_number{};
    void inspect_follow();
    struct inspect_brought {
        std::vector<NVxx_inspect_frame::texture> textures;
        std::vector<NVxx::texture_key> evictions, used;
        u32 commands{};
        u64 bytes{};
    };
    inspect_brought inspect_gather(const NVxx::render_batch &batch);
    void inspect_keep(NVxx::core &gpu, std::shared_ptr<NVxx::render_batch> batch, u64 job, u32 flipped_at,
                      inspect_brought &&brought);
    void inspect_close(NVxx::core &gpu);
};
#endif
