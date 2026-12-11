#pragma once
#include "helpers/int.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>
#include "ptimer.h"
#include "pfifo/pfifo.h"
#include "display/prmcio.h"
#include "display/scanout.h"
#include "display/pvideo.h"
#include "pgraph/pgraph.h"
#include "pgraph/2d.h"
#include "tile_bank.h"
#include "regs.h"
#include "chip.h"
#include "dma_object.h"
#include "component/gpu/coherence/board.h"
#include "component/gpu/coherence/page_set.h"
#include "render_batch.h"

namespace NVxx {
struct pusher_fault {
    u32 instance{}, object{}, limit{}, frame{}, address{}, get{}, put{}, word{};
};

struct report_ring {
    static constexpr u32 size = 8192;
    void publish(u32 serial, u32 count) {
        counts[serial % size].store(count, std::memory_order_relaxed);
        serials[serial % size].store(serial, std::memory_order_release);
    }

    [[nodiscard]] bool read(u32 serial, u32 &count) const {
        if (serials[serial % size].load(std::memory_order_acquire) != serial) return false;
        count = counts[serial % size].load(std::memory_order_relaxed);
        return true;
    }
private:
    std::array<std::atomic<u32>, size> serials{}, counts{};
};

struct board_port : coherence::board {
    u32 (*backing_address)(void *, u32){};
    void (*coherent_write)(void *, u32 offset, const void *data, u32 size){};
    void (*method_observed)(void *, u32 subchannel, u32 method, u32 parameter, bool implemented){};
    void (*command_fault)(void *, const pusher_fault &){};
    // A DMA object's PCI or AGP target: system memory on a desktop card, the same shared RAM on
    // the Xbox.
    const u8 *(*dma_memory)(void *, const dma_address &, u32 size){};
    bool (*dma_write)(void *, const dma_address &, const void *data, u32 size){};
    bool (*system_alias)(void *, const dma_address &, u32 size, u32 &offset){};
    // PCRTC's raster status: the beam's scanline and whether it is in vertical blank.
    bool (*beam)(void *, u32 &line, bool &vblank){};
    // PCRTC's start address moved: the frame scanned out from the next line on is another buffer (a flip).
    void (*scanout_moved)(void *){};
    void (*renderer_wait)(void *){};
    // WAIT_FOR_IDLE: PGRAPH stalls there on hardware, but the pusher fetches on into CACHE1:
    // software sees the stall only through what follows it or by reading the pusher's state. The
    // NV20 RM judges the GPU idle from DMA_PUSH EMPTY, not BUSY; the Xbox's D3D reads nothing there.
    bool wait_for_idle_holds{true};
    bool fenced_reports{};
    // The board's time in nanoseconds.
    u64 (*now)(void *){};
    // Pull again at that time, for a GPU that takes time over its commands (core::take_time).
    void (*pull_later)(void *, u64 at){};
    // The Xbox's Direct3D judges its free pushbuffer space by GET and its fences by the semaphores,
    // and patches a fence's commands it believes the pusher has not met.
    bool lapped_fences_release{};
    u64 (*fence_work_begin)(void *){};
    void (*fence_work_end)(void *, u64 token){};
};

#if defined(XBOX_DIAG)
// XBOX_LONG_JOB_MS (puller.cpp): the pull job's words this run, by class << 16 | method.
struct job_method_row { u32 key; u64 words, runs; };
extern job_method_row job_methods[256];
extern bool job_methods_on;
// XBOX_LONG_JOB_MS: the pull job's waits on the renderer: 0 a batch drawn (complete_through), 1 pages stored
// (settle_memory), 2 a look asked for (renderer_wait).
struct job_wait_row { u64 ns, n; };
extern job_wait_row job_waits[4];
u64 job_wait_now();
#endif

struct core {
    core(const chip &model, u32 installed_ram) : model(model), memory_size(installed_ram) {}
    const chip model;
    const u32 memory_size;
    board_port port;
    u8 pull_kind{}; // bit 0: methods are observed, bit 1: the GPU takes time
    void reset();
    void pfifo_pull();
    void pfifo_pull_otherwise();
    template<bool observed, bool paced> void pfifo_pull_with();
    void observe_methods(void (*observed)(void *, u32 subchannel, u32 method, u32 parameter, bool implemented)) {
        port.method_observed = observed;
        pull_kind = (pull_kind & 2) | (observed != nullptr);
    }
    // The GPU takes a push buffer's words in time, a few at once, so that its GET and fences trail the CPU as a
    // console's do: Direct3D sleeps on a fence whose commands lie far ahead of GET and spins on a near one. They go to
    // the renderer as they are taken. What is left at a vblank is taken there, as it would have been without this, so
    // no flip comes later for it. 0: all at once.
    void take_time(u64 word_ns);
    [[nodiscard]] u64 command_time() const { return command_word_ns; }
    // 84 KB of a title's loading screen, most of it vertices, take a console 7.2 ms (a published measurement).
    static constexpr u64 console_word_ns = 343;
    static constexpr u32 words_at_once = 512;
    // TEMP: the pull a flip counter's advance releases waits for the CPU to go idle, or for its due time.
    bool defer_flip_pull{}, pull_deferred{};
    // The pull job (XBOX_PULL_JOB): this thread runs the pull, with the CPU running: it takes the
    // methods that only change PGRAPH's state or record draws (pull_job_takes) and stops at the first other,
    // the word unread, for the CPU's thread to go on from.
    static thread_local bool on_pull_job;
    std::atomic<bool> pull_job_running{};
    std::atomic<bool> pull_job_stop{};
    // Tripwire: GPU state another thread is using.
    void pull_job_tripwire(const char *what) const;
    std::array<u64, 16> pull_job_stops{};
    [[nodiscard]] bool pull_job_takes(u32 subchannel, u32 method, u32 word, bool counted = true);
    u32 pull_job_mode{};
    bool pull_stop_for_job{};
    bool pull_wants_job{};
    // A GET read or a PUT needs the lap guard (guard_ring_lap) only with a fence within the writer's reach.
    // The oldest fence when a job is posted stays the oldest as it runs (only the CPU's thread retires them), and
    // fences further on lie further away: with none yet, one the job defers lies no earlier than where it starts.
    // Reports are in no ring: nothing patches them.
    struct pull_job_fence_t { bool any{}; u32 epoch{}, at{}; u64 lap{}; };
    [[nodiscard]] pull_job_fence_t pull_job_oldest_fence() const {
        for (const auto &c : completions)
            if (c.what != deferred_completion::kind::report && !c.released)
                return {true, c.ring_epoch, c.ring_at, c.ring_lap};
        return {true, push_ring.epoch, push_ring_position(), push_ring.laps};
    }

    [[nodiscard]] bool pull_job_fence_out_of_reach(const pull_job_fence_t &fence, u32 put, u32 step) const {
        if (!port.lapped_fences_release || !fence.any) return true;
        const auto &ring = push_ring;
        if (fence.epoch != ring.epoch) return false;
        const u64 lap = ring.laps + (put < push_ring_position() ? 1u : 0u);
        const i64 size = static_cast<i64>(std::max(ring.end, put)) - static_cast<i64>(ring.start);
        const i64 reach = std::max(static_cast<i64>(0x20000), 2 * static_cast<i64>(std::max(ring.step, step)));
        return (static_cast<i64>(fence.lap) + 1 - static_cast<i64>(lap)) * size + static_cast<i64>(fence.at) - static_cast<i64>(put) >= reach;
    }

    [[nodiscard]] u32 pull_job_put_step(u32 put, u32 last) const {
        return push_ring.wrapped && put > last && last >= push_ring.start ? put - last : 0;
    }
    [[nodiscard]] bool pull_job_report_fits(u32 method, u32 word) const;
    [[nodiscard]] size_t pull_job_completions() const { return completions.size(); }
    bool pull_job_asks_look{};
    void pull_job_take_look() {
        if (!pull_job_asks_look) return;
        pull_job_asks_look = false;
        if (port.renderer_wait) port.renderer_wait(port.context);
    }
    void pull_job_fence_tripwire() const;
    void pull_job_note_put(u32 put, u32 last) {
        if (put >= last) {
            if (put > __atomic_load_n(&push_ring.end, __ATOMIC_RELAXED)) __atomic_store_n(&push_ring.end, put, __ATOMIC_RELEASE);
            return;
        }
        __atomic_store_n(&push_ring.wrap_put, put, __ATOMIC_RELEASE);
        __atomic_store_n(&push_ring.put_wrapped, true, __ATOMIC_RELEASE);
    }

    void pull_job_guard(u32 put, u32 last) { guard_ring_lap(put, true, last); }
    [[nodiscard]] u32 pull_job_told_get() const { return told_get(); }
    void pull_job_publish() {
        if (!publish_due) return;
        publish_due = false;
        publish_pending();
    }

    void take_deferred_pull() {
        pull_deferred = false;
        pfifo_pull();
    }
    // Start of vertical blank: PCRTC latches the vblank interrupt.
    void vblank(bool flush = true);
    void pgraph_method(u32 subchannel, u32 method, u32 parameter) {
        if (port.method_observed) pgraph_method_as<true>(subchannel, method, parameter);
        else pgraph_method_as<false>(subchannel, method, parameter);
    }
    template<bool observed> void pgraph_method_as(u32 subchannel, u32 method, u32 parameter);
    graphics_2d g2d;
    dma_object dma_decode(u32 instance);
    dma_object dma_decode(const u8 *memory, u32 instance) const;
    bool dma_translate(const dma_object &object, u32 offset, u32 size, dma_address &out);
    const u8 *dma_bytes(const dma_address &at, u32 size);
    // How a vertex read meets memory pending stores cover: settled; refused (no bytes); or, where only colour
    // targets' stores are pending, left for the renderer to compose (composed set).
    enum class pending_vertices : u8 { settle, refuse, compose };
    const u8 *vertex_dma_bytes(const dma_address &at, u32 size, pending_vertices pending, bool &composed);
    bool dma_store(const dma_address &at, const void *data, u32 size);
    void system_access(const dma_address &at, u32 size, bool write);
    u32 engines{regs::engine_mask};
    u32 enable_kept{regs::engine_mask}; // PMC_ENABLE as it reads back (chip::pmc_enable_kept)
    bool engine_enabled(u32 mask) const { return (engines & mask) == mask; }
    void set_engines(u32 value);
    bool engine_registers_enabled(u32 offset) const;
    u64 timer_clock_hz() const { return engine_enabled(regs::engine_timer) ? core_clock_hz() : 0; }
    timer ptimer;
    fifo pfifo;
    crtc_registers prmcio;
    video_overlay pvideo;
    graphics pgraph;
    struct host_interface {
        bool capture_render_commands{};
        std::vector<graphics::render_command> render_commands;
#if defined(NVXX_KEPT_VERTICES)
        bool record_raw_runs{};
        graphics::raw_run_table raw_table;
#endif
        std::vector<std::vector<u8>> raw_spares;
        std::vector<std::vector<u32>> raw_index_spares;
        std::vector<std::vector<graphics::draw_capture_t::draw_part>> part_spares;
        u32 merged_draws{};
        u64 same_state_serial{};
        size_t same_state_at{};
        u8 same_state_samples_own{};
        std::array<u32, 12> same_state_objects{};
        u64 draws{}, same_state_joins{}, compared_joins{};
        u32 flipped_at{~0u};
        // A renderer's Render Inspector switch: while it captures, a flip hands the batch over as it happens, so the
        // targets read for the next frame's start hold what the flip showed, not draws made after it.
        const std::atomic<bool> *flush_at_flip{};
        bool flushes_at_flip() const { return flush_at_flip && flush_at_flip->load(std::memory_order_relaxed); }
        struct {
            void *context{};
            void (*flush)(void *){};
            void (*settle)(void *, u32 begin, u32 end){};
            bool (*present)(void *, u32 offset, u32 pitch, u32 width, u32 height, u32 *out, u32 out_stride){};
            bool (*display)(void *, const scanout_geometry &){};
            const std::atomic<u32> *batches_waiting{};
            bool (*take_display)(void *, u32 *out, u32 out_stride, u32 width, u32 height){};
            bool (*show_frame)(void *, const scanout_geometry &, bool exact, u32 *out, u32 out_stride, u32 width,
                               u32 height){};
            u64 handed{};
            const std::atomic<u64> *finished{};
            const std::atomic<u64> *drawn{};
            const report_ring *reports{};
            void (*store_drawn)(void *){};
            void (*wait_drawn)(void *, u64 job){};
            bool (*notify_drawn)(void *, u64 job, void (*wake)()){};
            bool (*blit_source)(void *, u32 offset, u32 pitch, u32 bytes, u32 width, u32 height, u32 &format){};
            void (*discard)(void *, u32 begin, u32 end){};
        } renderer;
        u32 report_serial{};
        bool display_owed{};
        u32 store_begin{}, store_end{};
        std::vector<u64> store_pages;
        std::vector<std::pair<u32, u32>> store_ranges;
        u64 stored{};
        using page_set = coherence::page_set;
        page_set recorded_writes, recorded_reads;
        // A draw's vertex bytes from memory pending colour targets cover (a target drawn, then read as a vertex
        // buffer): the batch's renderer composes the targets' pixels into them before it decodes the draw
        // (render_batch::vertex_overlay), so the draw waits for no target. command: the draw's place in
        // render_commands; raw_at: where its raw bytes hold them. owed_reads: the next draw's, until it is submitted.
        struct composed_read {
            u32 command{}, raw_at{}, bytes{}, base{};
        };
        std::vector<composed_read> composed_reads, owed_reads;
        bool raw_owed{};
        // As the renderer publishes them: whether the pending colour targets' pixels can be composed into a later
        // batch's memory, and the pending zetas' memory, which cannot.
        bool compose_reads{};
        std::vector<std::pair<u32, u32>> zeta_ranges;
        struct recorded_target {
            u32 color, pitch, format;
            u64 begin, end;
            size_t last;
        };
        std::vector<recorded_target> recorded_targets;
        // Recorded reads of memory other than draws' textures and palettes: blits' sources and the vertex bytes
        // composed_reads name. recorded_reads holds them too.
        page_set recorded_other_reads;
        // A recorded draw's texture (its bytes, then its palette's) as it was when the CPU wrote over its memory
        // (core::keep_texture_reads): the draws before command `until` that read it, and since its last snapshot,
        // sample these bytes; the draws after the last sample memory as the batch takes it.
        struct texture_snapshot {
            texture_key key;
            u32 until{};
            std::vector<u8> bytes;
            texture_content content;
        };
        std::vector<texture_snapshot> texture_snapshots;
        u64 snapshot_bytes{}, kept_textures{};
        // No draw joins the command before this one: commands before it sample the snapshots taken there.
        u32 snapshot_until{};
        // The textures and palettes the draws read since their texture's last snapshot, from commands before
        // texture_reads_scanned.
        struct texture_read {
            u64 base{}, end{}, palette{}, palette_end{};
        };
        std::unordered_map<texture_key, texture_read, texture_key_hash> texture_reads;
        size_t texture_reads_scanned{};
        // Small textures kept as each draw that reads them is recorded (keep_texture_at_record): their pages stay
        // out of recorded_reads, so the CPU writes them without a fault. Each key's last snapshot, and the keys the
        // last recorded command kept, whose bytes a draw that joins it must still hold.
        std::unordered_map<texture_key, size_t, texture_key_hash> recorded_snapshots;
        std::unordered_set<texture_key, texture_key_hash> recorded_from_memory; // read as recorded_reads hands them over
        std::vector<texture_key> last_command_kept;
        std::vector<u8> record_scratch;
        page_set report_pages;
        u64 pending_generation{};
        // The folder of the game's shader pack, which the frontend names and the host renderer reads and
        // writes as it starts (empty: none); the library never opens it.
        std::string shader_pack_folder;
    } host;
    static constexpr size_t feed_commands = 256;
    bool hand_over_by_progress{};
    void drop_render_commands() {
        host.render_commands.clear();
        host.composed_reads.clear();
#if defined(NVXX_KEPT_VERTICES)
        host.raw_table.clear();
#endif
        forget_texture_reads();
    }
    void forget_texture_reads() {
        host.recorded_other_reads.clear();
        host.texture_snapshots.clear();
        host.texture_reads.clear();
        host.texture_reads_scanned = 0;
        host.snapshot_bytes = 0;
        host.snapshot_until = 0;
        host.recorded_snapshots.clear();
        host.recorded_from_memory.clear();
        host.last_command_kept.clear();
    }
    // The most bytes of texture snapshots a recording holds before a write over its textures hands it over.
    static constexpr u64 snapshot_budget = static_cast<u64>(32) << 20;
    // The most bytes of a texture and its palette kept as a draw is recorded (keep_texture_at_record).
    static constexpr u64 record_snapshot_most = static_cast<u64>(64) << 10;
    bool keep_texture_reads(u64 begin, u64 end);
    enum at_record : u8 { at_record_memory, at_record_kept, at_record_hand_over };
    at_record keep_texture_at_record(const graphics::tex_stage_t &stage, const texture_layout &layout, u64 base, u64 palette,
                                     u64 palette_bytes);
    [[nodiscard]] bool kept_at_record_unchanged();
    std::vector<texture_key> kept_scratch;
    void flush_render_commands() {
        pull_job_tripwire("flush_render_commands");
        if (host.renderer.flush && !host.render_commands.empty()) {
#if defined(XBOX_DIAG)
            // census: who hands over, and how long it takes them
            const u64 began = port.fence_work_begin ? port.fence_work_begin(port.context) : 0;
            host.renderer.flush(host.renderer.context);
            const u64 ended = began ? port.fence_work_begin(port.context) : 0;
            if (ended > began) {
                flush_ticks[on_pull_job] += ended - began;
                ++flush_calls[on_pull_job];
            }
#else
            host.renderer.flush(host.renderer.context);
#endif
        }
    }
#if defined(XBOX_DIAG)
    u64 flush_ticks[2]{}, flush_calls[2]{}; // CPU's thread, job
#endif
    void publish_pending() {
        if (pulling) {
            publish_due = true;
            return;
        }
        if (port.pending_published) port.pending_published(port.context);
    }

    void finish_renderer() {
        flush_render_commands();
        if (host.renderer.wait_drawn && host.renderer.handed)
            host.renderer.wait_drawn(host.renderer.context, host.renderer.handed);
    }

    void batch_handed(u64 job) {
        host.renderer.handed = job;
        for (auto completion = completions.rbegin(); completion != completions.rend() && !completion->job; ++completion)
            completion->job = job;
    }
    void note_recorded(const graphics::surface_t &surface, bool writes_colour,
                       const graphics::tex_stage_t *stages, u32 stage_count, bool clear = false, bool writes_zeta = false);
    // The recorded commands go to the renderer before the CPU reaches memory they write, or writes memory
    // they read: a bus access when its own bytes do; a page fault when anything on its page does, since the
    // CPU then reaches the whole page directly.
    void hand_over_for(u64 begin, u64 end, bool write, bool whole_page = false) {
        if (host.render_commands.empty()) return;
        const auto recorded = [&](const auto &set) {
            return whole_page ? set.overlaps(begin, end) : set.touches(begin, end);
        };
        // A page fault's write over memory the recorded draws read as textures alone keeps their bytes for them.
        if (recorded(host.recorded_writes) ||
            (write && recorded(host.recorded_reads) &&
             !(whole_page && keep_texture_versions.load(std::memory_order_relaxed) && keep_texture_reads(begin, end))))
            flush_render_commands();
    }
    void advance_renderer();
    [[nodiscard]] bool renderer_waiting() const;
    i32 request_renderer_wake(void (*wake)());
    [[nodiscard]] bool renderer_wake_due() const {
        const std::atomic<u64> *drawn = host.renderer.finished ? host.renderer.finished : host.renderer.drawn;
        return renderer_wake_job && drawn && drawn->load(std::memory_order_acquire) >= renderer_wake_job;
    }
    u64 renderer_wake_job{};
    void settle_memory(u32 begin, u32 end) const {
        if (stores_waiting(begin, end)) settle_now(begin, end);
    }
    [[nodiscard]] bool stores_waiting(u32 begin, u32 end) const {
        return begin < host.store_end && end > host.store_begin && host.renderer.settle && stores_pending(begin, end);
    }
    // Memory whose pending stores are colour targets' alone, which the renderer can compose into a batch's memory.
    [[nodiscard]] bool composable(u32 begin, u32 end) const {
        if (!host.compose_reads) return false;
        for (const auto &[from, to] : host.zeta_ranges)
            if (from < end && begin < to) return false;
        return true;
    }
    // An attribute a composed draw left fetched (pgraph.fetched_at): its bytes once the targets that cover them are stored.
    void refetch_composed(u32 attribute);
    void settle_now(u32 begin, u32 end) const {
#if defined(XBOX_DIAG)
        const u64 t0 = on_pull_job ? job_wait_now() : 0;
#endif
        host.renderer.settle(host.renderer.context, begin, end);
#if defined(XBOX_DIAG)
        if (t0) {
            job_waits[1].ns += job_wait_now() - t0;
            job_waits[1].n++;
        }
#endif
    }
    // fault: the CPU's page fault on a read, which its bus access follows while the page is still pending.
    enum class report_access : u8 { read, write, fault };
    void settle_reports(u64 begin, u64 end, report_access access = report_access::write);
    [[nodiscard]] bool stores_pending(u32 begin, u32 end) const {
        if (host.store_pages.empty()) return true;
        const u32 last = std::min<u32>((std::min(end, host.store_end) - 1) >> 12, static_cast<u32>(host.store_pages.size() * 64 - 1));
        for (u32 page = std::max(begin, host.store_begin) >> 12; page <= last; ++page)
            if ((host.store_pages[page >> 6] >> (page & 63)) & 1) return stores_overlap(begin, end);
        return false;
    }

    [[nodiscard]] bool stores_overlap(u32 begin, u32 end) const {
        if (host.store_ranges.empty()) return true;
        for (const auto &[from, to] : host.store_ranges) {
            if (from >= end) break;
            if (to > begin) return true;
        }
        return false;
    }

    [[nodiscard]] bool renderer_displays() const { return host.renderer.display != nullptr; }
    [[nodiscard]] u64 vblank_count() const { return vblanks; }
    void seal_display(const scanout_geometry &scanned) {
        host.display_owed = !host.renderer.display(host.renderer.context, scanned);
    }

    [[nodiscard]] bool display_due() const {
        return host.display_owed && host.renderer.batches_waiting &&
               host.renderer.batches_waiting->load(std::memory_order_acquire) == 0;
    }

    bool take_display(u32 *out, u32 stride, u32 width, u32 height) const {
        return host.renderer.take_display && host.renderer.take_display(host.renderer.context, out, stride, width, height);
    }

    bool show_frame(const scanout_geometry &scanned, bool exact, u32 *out, u32 stride, u32 width, u32 height) const {
        return host.renderer.show_frame &&
               host.renderer.show_frame(host.renderer.context, scanned, exact, out, stride, width, height);
    }
    // Draws the pixels of a 2D upload row that have arrived but are not drawn yet: PGRAPH does so
    // before any method that does not continue that upload.
    void draw_waiting_upload();
    u32 interrupt_status() const;
    bool irq() const;
    struct { u32 enable{}, software{}; } pmc;
    // Scanout start address and the incrementing raster counter.
    struct { u32 pending{}, enable{}, start{}, raster{}, cursor_address{}, cursor_config{}; } pcrtc;
    // FLIP_INCREMENT_WRITE, one per Direct3D Present.
    u64 guest_flips{}, scanout_starts{};
    // A frame shown without a flip: drawing moved onto the surface being scanned out (a copy present, as NASCAR
    // Heat 2002's races draw their AA downsample into the front buffer). Counted only when no flip came since
    // the last move, so a frame that also flips counts once, and at most once a vblank: F1 2001 moves on and off
    // the front buffer many times a frame while it loads.
    u64 front_presents{}, flips_at_front{}, front_present_vblank{~0ull};
    bool drawing_front{};
    void note_color_surface();
    u64 guest_frames() const { return guest_flips + front_presents; }
    // A write callback is a trapping NOP 6 or 7.
    u32 present_interval{};
    u64 present_vblank{};
    u64 present_due{};
    u64 scanout_vblank{}, scanout_flips{};
    bool self_flipped{};
    bool title_paces_flips{};
    u32 callbacks_since_change{}, callback_changes{}, callback_count{}, callback_streak{};
    bool present_waiting{}, present_go{};
    bool present_passed{};
    bool present_holds(u32 subchannel, u32 method, u32 word);
    // PRAMDAC's hardware cursor position (CU_START_POS).
    u32 cursor_position{};
    // VGA video-subsystem enable (3C3 bit0).
    u8 video_subsystem{};
    // VGA miscellaneous output (3C2); bit4 is not writable and reads low.
    u8 misc_output{};
    struct vga_registers {
        u8 seq_index{}, gfx_index{}, attr_index{}, attr_flip_flop{}, dac_state{};
        u8 dac_read_index{}, dac_write_index{}, dac_sub_index{}, pel_mask{}, feature_control{}, retrace_flip{};
        std::array<u8, 8> seq{};
        std::array<u8, 16> gfx{};
        std::array<u8, 0x15> attr{};
        std::array<u8, 3> dac_cache{};
        std::array<u8, 768> palette{};
        bool palette_written{};
    } vga;
    // A direct-colour scan passes through the DAC's palette as a gamma ramp: each component of a
    // pixel indexes its own column of the 256 entries, 6 bits wide unless PRAMDAC general control's
    // BPC_8BITS widens the DAC to 8. Direct3D's SetGammaRamp loads it.
    bool display_ramp(std::array<u8, 768> &ramp) const;
    bool read(u32 offset, u8 width, u32 &value);
    bool write(u32 offset, u8 width, u32 value);
    scanout_geometry scanout() const {
        if (dark_until_start && !scanout_starts) return {};
        // VGA SR01 bit 5, Screen Off: the picture is black. A title may set it while it loads (NASCAR Heat 2002 for
        // 7.7 s, over a back buffer it never drew).
        if (vga.seq[1] & 0x20) return {};
        return crtc_scanout([this](u8 index) { return prmcio.extended[index]; }, pcrtc.start, general_control, tv_fields);
    }
    static constexpr size_t retained_capacity = 32;
    std::array<u32, retained_capacity> retained{};
    u64 core_clock_hz() const;
    u64 memory_clock_hz() const; // PBUS controls both chips' firmware programs: the Xbox boot, and the GeForce 3's VBIOS and
                                 // 45.23 driver.
    static constexpr std::array<u32, 27> pbus_boot_offsets{
        0x10b0, 0x10cc, 0x10b8, 0x10d4, 0x10b4, 0x10bc, 0x10c4, 0x10c8, 0x10d8, 0x10dc, 0x10e8, 0x1220, 0x1228, 0x1264, 0x1210, 0x1214, 0x122c, 0x1230, 0x1234, 0x1238, 0x123c, 0x1240, 0x1244, 0x1248, 0x124c, 0x1250, 0x1218};
    struct { std::array<u32, pbus_boot_offsets.size()> controls{}; u32 written{}; } pbus;
    // PFB configuration both chips' firmware programs. MEM_AMOUNT always describes physically
    // installed RAM.
    static constexpr std::array<u32, 14> pfb_boot_offsets{
        0x100200, 0x100330, 0x10032c, 0x100328, 0x100338, 0x1002d4, 0x1002c4, 0x1002cc, 0x1002c0, 0x1002c8, 0x1002d0, 0x100210, 0x100228, 0x100204};
    struct { tile_bank tiles; std::array<u32, pfb_boot_offsets.size()> controls{}; u16 written{}; u32 protection{}; } pfb;
    // Protection applies to framebuffer-path writes; CPU main RAM and PRAMIN are distinct access
    // paths.
    u32 protected_ram_begin() const { return memory_size - ((((pfb.protection >> 4) & 15) + 1) << 16); }
    bool framebuffer_write_allowed(u32 offset) const { return !(pfb.protection & 1) || offset < protected_ram_begin(); }
    // The instance region aliases the top of local memory with 64-byte blocks reversed.
    u32 instance_address(u32 offset) const {
        return memory_size - regs::instance_bytes + (regs::instance_bytes - 64 - (offset & ~63u)) + (offset & 63);
    }

    void instance_written() { ++draw_state_serial; }
    // An aligned word lies whole in one of the 64-byte blocks the mapping reverses.
    u32 instance_dword(const u8 *memory, u32 offset) const {
        u32 value = 0;
        if (!(offset & 3)) {
            std::memcpy(&value, memory + instance_address(offset), 4);
            return value;
        }
        for (u32 i = 0; i < 4; ++i) value |= static_cast<u32>(memory[instance_address(offset + i)]) << (i * 8);
        return value;
    }
    static constexpr u32 provisional_reset_straps = 0;
    // Strap resistors are board wiring: a desktop card supplies its own, and
    // a device reset or override release returns to them.
    u32 board_straps{provisional_reset_straps};
    struct { u32 value{}; bool overridden{}; } straps;
    struct { u32 coefficient{}; bool written{}; } mpll;
    struct { u32 coefficient{0x0003c20d}; } vpll;
    struct { u32 coefficient{}, select{}; bool coefficient_written{}, select_written{}; u64 hz{}; } nvpll;
    u32 general_control{};
    bool tv_fields{}; // the Xbox's TV encoder: an interlaced mode's fields (crtc_scanout)
    // The Xbox's: no picture until the kernel first points the CRTC at a framebuffer. Its mode set programs the
    // CRTC's depth and timing a frame before START, which is 0 until then: scanned, that frame would show the
    // kernel's code and data from address 0.
    bool dark_until_start{};
    // Zeta memory outside compressed tiles gets the depths and stencils the draws wrote when something reads it
    // (note_recorded, the host renderer's zeta stores): a title's quirk, for what a CPU read of one costs.
    std::atomic<bool> zeta_stores{};
    // A CPU write over a texture recorded draws read keeps its bytes for them instead of handing the draws over
    // (keep_texture_reads): a title's quirk, the titles that stream sprites through one texture.
    std::atomic<bool> keep_texture_versions{};
    // The flat-panel timing a mode set programs, the Xbox's encoder takes its output: each count
    // less one.
    struct { u32 vdisplay_end{}, vtotal{}, vcrtc{}, vsync_start{}, vsync_end{}, vvalid_start{}, vvalid_end{},
        hdisplay_end{}, htotal{}, hcrtc{}, hsync_start{}, hsync_end{}, hvalid_start{}, hvalid_end{}; } fp;
private:
    bool read_modelled(u32 offset, u8 width, u32 &value);
    bool write_modelled(u32 offset, u8 width, u32 value);
    i32 retained_index(u32 offset) const;
    bool user_read(u32 offset, u8 width, u32 &value);
    bool user_write(u32 offset, u8 width, u32 value);
    u32 ramfc_entry(u32 channel) const;
    void ramfc_save(u32 channel);
    void ramfc_load(u32 channel);
    bool switch_channel(u32 channel);
    [[nodiscard]] bool cache1_busy() const;
    bool switch_to_requested_channel();
    [[nodiscard]] bool pull_continues(u32 instance) const;
    bool resume_unfinished_channel();
    void load_dma_cache();
    bool pcrtc_read(u32 offset, u8 width, u32 &value);
    bool pcrtc_write(u32 offset, u8 width, u32 value);
    bool pmc_read(u32 offset, u8 width, u32 &value) const;
    bool pmc_write(u32 offset, u8 width, u32 value);
    bool pbus_read(u32 offset, u8 width, u32 &value) const;
    bool pbus_write(u32 offset, u8 width, u32 value);
    bool pfb_read(u32 offset, u8 width, u32 &value) const;
    bool pfb_write(u32 offset, u8 width, u32 value);
    bool pstraps_read(u32 offset, u8 width, u32 &value) const;
    bool pstraps_write(u32 offset, u8 width, u32 value);
    bool pramdac_read(u32 offset, u8 width, u32 &value) const;
    bool pramdac_write(u32 offset, u8 width, u32 value);
    bool prmvio_read(u32 offset, u8 width, u32 &value);
    bool prmvio_write(u32 offset, u8 width, u32 value);
    u32 instance_dword(u32 offset);
    void instance_write_dword(u32 offset, u32 value);
    bool pgraph_2d_method(u32 subchannel, u32 cls, u32 method, u32 parameter);
    bool continues_waiting_upload(u32 subchannel, u32 method) const;
    void write_notifier(u32 dma, u32 slot);
    // GET_REPORT's write: the report at offset in the report DMA object, with PTIMER's time now.
    void write_notifier_at(const dma_address &at);
    // A NOTIFY of type 1 interrupts as NOTIFICATION, trapping the method that completed it.
    void notify_interrupt(u32 subchannel, u32 method, u32 parameter);
    bool ramht_lookup(u32 handle, u32 chid, u32 &instance, u32 &engine);
    // False: the method stays where it is (PGRAPH raised CONTEXT_SWITCH for it).
    template<bool observed> bool puller_method(u32 subchannel, u32 method, u32 parameter);
    u32 puller_burst(u32 subchannel, u32 method, bool increments, const u8 *bytes, u32 word_count);
    void software_method(u32 subchannel, u32 method, u32 parameter);
    bool flip_stall_holds(u32 subchannel); // FLIP_STALL on a 3D object with READ == WRITE
    bool renderer_holds(u32 subchannel, u32 method);
    bool waits_for_renderer_2d(u32 subchannel, u32 cls, u32 method) const;
    bool holding_for_renderer{};
    struct deferred_completion {
        // pattern_colour: PATT_COLOR0, through which Xbox Direct3D reports its pushbuffer progress.
        enum class kind : u8 { semaphore, notifier, report, pattern_colour } what{};
        u64 job{};
        u32 dma{}, offset{}, value{};
        bool fenced{};
        u32 time[2]{}, memory{};
        u64 frame{};
        // On a fixed clock: the board's time it was asked for, and the dwords looked at before it was drawn.
        u64 asked{};
        u8 looked{};
        u32 ring_epoch{}, ring_at{};
        u64 ring_lap{};
        bool released{};
        // A report a fence after it was released over before it was drawn: the guest has seen the GPU pass it, so a
        // read of it waits for its count (settle_reports) instead of finding it as it is.
        bool passed{};
        // Where it writes, from its DMA object as the method ran: a later rewrite of the object moves no completion
        // already issued. placed false: the object did not hold the bytes, and nothing is written.
        dma_address at{};
        bool placed{};
    };
    // Resolves a completion's destination through its DMA object as the method runs.
    void place(deferred_completion &completion, u32 bytes);
    void write_report(const deferred_completion &report);
    // CACHE1 holds the page the last word lay in, where the object's adjust plus the offset puts
    // it, as the TLB keeps it.
    struct {
        u32 instance{}, ctl{}, page{~0u}, page_base{};
        dma_target page_target{};
        dma_object object{};
        bool valid{};
        const u8 *page_bytes{};
        u64 clean_generation{~0ull};
        bool clean{};
    } push_view;
    // The pushbuffer as a ring, the way Direct3D runs it: from its start, wrapped with a JUMP back
    // there.
    struct {
        u32 epoch{}, start{}, end{}, step{};
        u32 wrap_put{}, left_at{}, outside_at{};
        u64 laps{};
        bool wrapped{}, put_wrapped{}, outside{}, call_left{};
    } push_ring;
    void new_push_ring(u32 get);
    [[nodiscard]] u32 push_ring_position() const;
    [[nodiscard]] u32 told_get() const;
    void push_ring_left(u32 at);
    void push_ring_back(u32 at);
    void note_push_jump(u32 from, u32 to);
    void guard_ring_lap(u32 put, bool written);
    void guard_ring_lap(u32 put, bool written, u32 last); // last: a PUT a job's run has passed
    [[nodiscard]] bool renderer_may_hold(u32 subchannel, u32 method) const {
        if (method == 0x50) return true;
        if (method < 0x100) return false;
        if ((pfifo.cache.push1 & 0x1f) != context_channel) return true;
        if (is_2d_class(pgraph.context_cache[subchannel & 7][0] & 0xfff)) return true;
        return (method == 0x110 && port.wait_for_idle_holds) ||
               (pgraph.notify_pending && pgraph.notify_type == 1 && method != 0x104);
    }

    [[nodiscard]] bool push_page_clean(u32 local) const {
        const u64 begin = local, end = begin + 4096;
        if ((end <= host.recorded_writes.begin || begin >= host.recorded_writes.end) &&
            (end <= host.store_begin || begin >= host.store_end) &&
            (end <= host.report_pages.begin || begin >= host.report_pages.end))
            return true;
        if (!host.render_commands.empty() && host.recorded_writes.overlaps(begin, end)) return false;
        if (begin < host.store_end && end > host.store_begin && host.renderer.settle &&
            stores_pending(static_cast<u32>(begin), static_cast<u32>(end)))
            return false;
        return writing_completions || !host.report_pages.overlaps(begin, end);
    }
    std::deque<deferred_completion> completions;
    u64 completions_retired{}, completions_due{};
    // A fixed clock does not time the card's drawing: a report counts as drawn half a field after it was asked for.
    static constexpr u64 report_draw_ns = 8'000'000;
    // Early looks the program came back to, and reports it overwrote having only looked early.
    u64 looks_answered{}, looks_dropped{};
    bool look_early(deferred_completion &report, u8 dwords, report_access access);
    u64 looked_report{~static_cast<u64>(0)};
    u8 looked_dwords{};
    size_t unfenced_completions{};
    std::map<u32, u64> fenced_report_at;
    std::vector<u32> report_page_refs;
    bool report_page_emptied{};
    bool push_completion(const deferred_completion &completion);
    void pop_completion();
    void clear_completions();
    bool writing_completions{};
    bool fence_report(deferred_completion &report);
    bool backing_offset(const dma_address &at, u32 size, u32 &offset);
    void publish_report_pages();
    void complete_through(size_t count);
    void complete_reports_at_vblank();
    u64 vblanks{};

    bool defer_completion(const deferred_completion &completion);
    [[nodiscard]] bool report_unhanded() const {
        for (auto c = completions.rbegin(); c != completions.rend() && !c->job; ++c)
            if (c->what == deferred_completion::kind::report && !c->fenced) return true;
        return false;
    }
    void complete(const deferred_completion &completion);
    void store_drawn_through(u64 job) {
        if (host.renderer.store_drawn && host.stored < job) host.renderer.store_drawn(host.renderer.context);
    }
    struct fence_work {
        core &card;
        u64 token{};
        explicit fence_work(core &c) : card(c) {
            card.pull_job_fence_tripwire();
            if (!card.fence_work_depth++ && card.port.fence_work_begin) token = card.port.fence_work_begin(card.port.context);
        }

        ~fence_work() {
            if (!--card.fence_work_depth && card.port.fence_work_end) card.port.fence_work_end(card.port.context, token);
        }
        fence_work(const fence_work &) = delete;
        fence_work &operator=(const fence_work &) = delete;
    };
    u32 fence_work_depth{};
    bool pulling{};
    bool catching_up{};
    u64 command_word_ns{}, commands_done_at{};
    void commands_taken(u64 words);
    void take_commands_left();
    bool publish_due{};
    void bind_notifier(u32 subchannel, u32 handle); // SET_CONTEXT_DMA_NOTIFY into the bound object
    u32 software_bound{};
    // PGRAPH's context switch: a method from another channel swaps the subchannel bindings and the
    // 3D object's state, as the hardware does through its context table; drivers leave a channel's
    // subchannels bound across other channels' work, the NV20 RM's channel-30 NOTIFY/NOP syncs rely
    // on it, and a 3D channel's state outlives the RM's PGRAPH reset around a mode set.
    struct channel_graphics {
        std::array<std::array<u32, 5>, 8> bindings{};
        u32 software_bound{};
        kelvin_context kelvin{};
    };
    std::array<channel_graphics, 32> channel_contexts{};
    static constexpr u32 no_graphics_channel = 32;
    // graphics_channel: the channel whose state PGRAPH holds (kept here per channel when another's is loaded).
    // context_channel: the channel PGRAPH takes methods for. They are one where PGRAPH switches itself; where the
    // driver switches (NV2A), CTX_USER and CTX_CONTROL name context_channel and its loads move graphics_channel.
    u32 graphics_channel{no_graphics_channel}, context_channel{no_graphics_channel};
    void switch_graphics_channel(u32 channel);
    void save_graphics_context();
    void load_graphics_context(u32 channel);
    // Called when a method's channel is not context_channel: whether PGRAPH may run it now (it switched itself).
    bool graphics_context_ready(u32 channel);
    void request_graphics_context(u32 channel, u32 subchannel, u32 method, u32 parameter);
    bool graphics_context_transfer(u32 value);
    void graphics_context_registers_changed();
    void stall_pusher(u32 error_bits, u32 get, u32 word);
    bool pgraph_apply(u32 subchannel, u32 method, u32 parameter);
    std::array<u8, 0x800> method_owner{};
    u64 draw_state_serial{1};
    // The Kelvin methods that carry vertices or begin and end a draw, and NOP: SET_BEGIN_END,
    // ARRAY_ELEMENT16/32, DRAW_ARRAYS, INLINE_ARRAY. The SET_VERTEX_DATA forms are not among them:
    // the current values they set are the constants of attributes the arrays leave out.
    static bool vertex_method(u32 method) {
        return method == 0x17fc || method == 0x1800 || method == 0x1808 || method == 0x1810 || method == 0x1818 ||
               method == 0x100;
    }
    enum class method_outcome : u8 { not_mine, applied, rejected };
    method_outcome draw_method(u32 method, u32 parameter);
    method_outcome transform_method(u32 method, u32 parameter);
    method_outcome raster_method(u32 method, u32 parameter);
    method_outcome channel_method(u32 subchannel, u32 method, u32 parameter);
    struct vertex_source {
        u32 low{}, high{};
        std::array<u32, 16> raw_at{};
        std::array<std::pair<const u8 *, size_t>, 16> runs{};
        u32 nruns{};
        size_t bytes{};
        void append(std::vector<u8> &to) const {
            for (u32 r = 0; r < nruns; ++r) to.insert(to.end(), runs[r].first, runs[r].first + runs[r].second);
        }
    };
    bool find_vertex_source(u32 count, u32 first, const u32 *elements, vertex_source &source);
    void keep_fetched(const vertex_source &source, u32 last);
    graphics::draw_capture_t begin_draw_capture();
    void draw_from_arrays(u32 count, u32 first, const u32 *elements);
    void gather_array_attributes(graphics::draw_capture_t &draw, u32 count, u32 first, const u32 *elements,
                                 const vertex_source *source);
    void gather_array_attributes_now(graphics::draw_capture_t &draw, u32 count, u32 first, const u32 *elements);
    std::vector<u32> distinct_elements, element_records;
#if defined(NVXX_KEPT_VERTICES)
    void submit_draw(graphics::draw_capture_t &&draw, const vertex_source *source = nullptr);
    u32 raw_runs_of(const vertex_source &source, graphics::raw_run *out, u32 &bytes) const;
    void extend_raw_span(graphics::draw_capture_t &last, size_t before, size_t bytes, const graphics::raw_run *runs, u32 nruns,
                         u32 run_bytes);
#else
    void submit_draw(graphics::draw_capture_t &&draw);
#endif
#if defined(NVXX_KEPT_VERTICES)
    bool merge_draw(graphics::draw_capture_t &draw, const graphics::raw_run *runs, u32 nruns, u32 run_bytes);
#else
    bool merge_draw(graphics::draw_capture_t &draw);
#endif
    bool join_same_state(const vertex_source &source, u32 count, u32 first, const u32 *elements);
    bool draw_object_words(std::array<u32, 12> &words);
    class draw_objects {
    public:
        explicit draw_objects(core &gpu) : gpu(gpu), memory(gpu.port.memory(gpu.port.context)) {}
        bool translate(u32 handle, u32 offset, u32 size, dma_address &out);
    private:
        struct decoded { u32 handle{}; dma_object object; bool whole{}; u32 frame{}; };
        core &gpu;
        const u8 *memory;
        union slots {
            slots() {}
            decoded at[6];
        } objects;
        u32 count{};
    };
    const u8 *vertex_bytes(draw_objects &objects, u32 offset, u32 size,
                           pending_vertices pending = pending_vertices::settle, bool *composed = nullptr);
    bool gather_composed(graphics::draw_capture_t &capture, u32 count, u32 first, const u32 *elements,
                         const std::array<bool, 16> &supplied);
    void take_owed_reads(graphics::draw_capture_t &draw);
    u32 local_address(u32 dma, u32 offset);
    void resolve_surface_addresses(graphics::surface_t &surface);
    void resolve_draw_addresses(graphics::draw_capture_t &draw);
};
}
