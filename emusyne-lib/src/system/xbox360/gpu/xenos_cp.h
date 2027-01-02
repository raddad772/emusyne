#pragma once
#include <array>
#include "helpers/test_env.h"
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <functional>
#include <span>

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "helpers/int.h"
#include "xenos_draw.h"
#include "xenos_dump.h"
#include "xenos_regs.h"
#include "xenos_shader_scan.h"
#include "xenos_tessellation.h"

// Xenos's command processor (XENOS_GPU_PLAN.md): the ring buffer the kernel and Direct3D feed, its
// indirect buffers, and the PM4 packets in them, executed at the packet level as Xenia does: the
// PFP and ME microcode the kernel loads is kept (xbox360_gpu.h) but not run, as its instruction set
// has no source. It runs inline on the CPU's thread: a write to CP_RB_WPTR runs the ring from the
// read pointer to it, in no machine time. A WAIT_REG_MEM that does not pass holds the ring there,
// retried at the next CP_RB_WPTR write and each millisecond (core::retry).
//
// Values are the CPU's numbers (the board converts its BAR's byte-swapped registers at the
// boundary). Memory the CP reads or writes is RAM by physical address; where an address carries an
// endian mode in its low two bits (Xenia's xenos::Endian: 0 none, 1 8-in-16, 2 8-in-32, 3 16-in-32),
// the value is swapped by it and kept little-endian in RAM, as the GPU's own bus is.
namespace XBOX360::XENOS {

struct cp_port {
    void *context{};
    u8 *ram{};
    u64 ram_size{};
    // A register another block of the board's GPU keeps (the display controller): set `handled`
    // where it is one of its; false with `why` where the machine stops.
    bool (*board_register)(void *, u32 index, bool writing, u32 &value, bool &handled, char *why, size_t why_size){};
    // An INTERRUPT packet: the graphics interrupt at the hardware threads its mask names (a bit
    // each). False with `why` where the machine stops.
    bool (*interrupt)(void *, u32 cpu_mask, char *why, size_t why_size){};
    // The GPU's clock count (its 500 MHz core clocks since power-on, from the machine's time):
    // for EVENT_WRITE_SHD's counter. None connected: the packet stops the machine.
    u64 (*gpu_clocks)(void *){};
    // Resolves kept on the GPU (keep_resolves): the RAM pages from `begin` to `end` hold bytes older
    // than the renderer's copy (on), or no longer (off). The machine traps its CPUs' and devices'
    // accesses to them while on and asks for them (core::release_kept).
    void (*kept_pages)(void *, u32 begin, u32 end, bool on){};
    // The same, on, for resolve `serial`: `taken` gets the pages the CPU had taken back since an earlier one
    // (take_back), trapped again now: RAM's bytes there are newer than the copy's.
    void (*keep_pages)(void *, u32 begin, u32 end, u64 serial, std::vector<u32> *taken){};
    // The pages from `begin` to `end` put into RAM one by one where the renderer can at once (renderer_port::take_back),
    // and trapped no more: true where none is left kept. The rest needs release_kept.
    bool (*take_back)(void *, u32 begin, u32 end){};
    // By page: a bit where kept (the machine's), and the serial of the newest kept resolve over it.
    const std::atomic<u64> *kept_bits{};
    const std::atomic<u64> *kept_serials{};
    // Whether the page at `physical` is trapped as kept (XBOX360_STORE_CHECK's release check).
    bool (*kept_page)(void *, u32 physical){};
    // What is known of the RAM page at `physical`, as text for the log: the resolves kept over it, how they left it, its writes.
    void (*page_story)(void *, u32 physical, char *out, size_t size){};
    // A write the CPU can see is in RAM (the read pointer's writeback, a fence, a scratch register's,
    // a packet's memory write), made now or later by the renderer (renderer_port::write_later): a
    // thread parked waiting on the GPU looks again. From any thread.
    void (*memory_written)(void *){};
};

struct core {
    cp_port port;
    // The register file PM4 writes (context state, shader and fetch constants), by dword index.
    std::array<u32, REG::REGISTER_COUNT> file{};
    // The indexes written that report_unmodelled has been told of: its own lookup, a hash and a
    // probe of its table at every write, was ~2% of the CP's thread.
    std::bitset<REG::REGISTER_COUNT> written_reported;
    // How many registers from each on are known to be in written_reported (never taken out): what write_registers asks for runs of
    // constants, hundreds of them many times a draw.
    std::array<u16, REG::REGISTER_COUNT> written_run{};
    // Registers written for the first time, one after the other by one packet: one report for the run (report_first_writes).
    // A console's start writes its 2,048 shader constants in two packets and its 192 fetch constants in one; a line each is a
    // call to the host each where the machine's threads run in a virtual machine: 0.32 ms a line under Windows' hypervisor,
    // 0.7 s of the ring's run before the boot animation's first picture.
    struct first_written {
        u32 first{}, count{};
        bool open{};
    } first_writes;
    void report_first_writes();
    // The host renderer (xenos_draw.h), filled by its attach. With none, draws are reported, not drawn.
    renderer_port renderer;
    // The game's shader pack folder, which a host renderer takes as it attaches (the GUI's under its
    // settings folder, as the inspector's captures are; empty: none).
    std::string shader_pack_folder;
    // The console's own shader programs, read out of its flash (core::own_programs): the host renderer builds them as it attaches.
    std::function<std::vector<found_program>()> own_programs;
    // Those in the executables of its flash, and an executable's image as the console loads it (core::flash_programs,
    // core::executable_image): the host renderer's look at the game's disc asks for them, before the machine starts, and again for
    // those that only the running hypervisor's keys open (`hypervisor`: RAM's first 256 KB then; `again`: such a file).
    std::function<std::vector<found_program>()> flash_programs;
    std::function<std::vector<u8>(std::span<const u8> xex, std::span<const u8> hypervisor, bool &again)> executable_image;
    // Draws whose pipelines are not built yet are left out until they are, nothing waiting ("xbox360_unready_draws").
    std::atomic<bool> leave_out_unready{false};
    // Bytes the machine's drives have put into RAM since power-on: a game that loads (the host renderer's look for programs,
    // xenos_shader_scan.h). ram_moves: held while RAM is made anew, and by a host thread that reads it on its own account.
    std::atomic<u64> drives_read{0};
    std::mutex ram_moves;
    // The disc's image, mapped, while it is in the drive; disc_moves the same for it.
    std::span<const u8> disc_image;
    std::mutex disc_moves;
    // The look through the disc for programs (the host renderer's) has done with these bytes of the image: the machine lets the
    // mapping's pages go, which the look had brought into memory (an 8.3 GB disc: 5.4 GB of them at its end, 3.3 GB still there
    // three minutes into play, on a computer with 14.5 GB that had to compress other memory for them). The game's own reads bring
    // back what they need. Called with disc_moves held; not set without a disc.
    std::function<void(u64 from, u64 bytes)> disc_looked;
    // Asked before the image is read from `from` to `to`, as a folder's files are opened when they are first needed: how far it may
    // be read (the end of the file that holds the last byte; of a plain image all), 0 where it cannot be. Called and set as disc_looked.
    std::function<u64(u64 from, u64 to)> disc_needed;
    // Stops those threads: the machine calls it before it goes (core::~core), as an app quitting lets its machine go before the host
    // renderer, whose look for programs then read RAM that was gone (a crash at the exit, 2026-12-30).
    std::function<void()> stop_readers;
    // For a frontend's metrics, read from its own thread: draws and resolves recorded, and the
    // resolves into the surface the display shows (front_address, its 4 KB-aligned base, set by the
    // machine at each frame's scan-out): the guest's frames, as its Present lands there.
    std::atomic<u64> draws_done{0}, resolves_done{0}, front_resolves{0};
    std::atomic<u32> picture_blanks{0}; // the vertical blanks each of its pictures takes at least (core::held_frame_limit; 0: no limit)
    void picture_recorded(); // a resolve into that surface is in the batch being recorded (pictures_ahead)
    // The game's display buffers (the machine's: core::swap_resolved): asked as a kept resolve into [begin, end) is recorded
    // whether a picture is finished with it; if so the batch is handed over and swap_compose called, so the picture is
    // composed after that resolve and ahead of the next frame's draws.
    bool (*swap_resolved)(void *machine, u32 begin, u32 end, u64 serial){};
    void (*swap_compose)(void *machine){};
    void *swap_machine{};
    // For the guest profiler's report: the counter's ticks spent recording draws and resolves
    // (capture), and the bytes their copies took out of RAM.
    std::atomic<u64> capture_ticks{0}, capture_bytes{0};
    // The CPU-visible writes it reports (port.memory_written): the read pointer's write-backs, the packets' own made at
    // once, and the late ones made after the renderer's jobs.
    std::array<std::atomic<u64>, 3> written_counts{};
    // ram_write's writes not told as CPU-visible events (port.memory_written): the extents' constants.
    bool quiet_writes{};
    std::array<std::atomic<u64>, 8> capture_part_ticks{}; // render_command::capture_parts, summed
    // The counter's ticks in the renderer's hooks (handing a batch over, waiting for one, a write
    // after it): host calls at EL1.
    std::atomic<u64> renderer_ticks{0};
    std::atomic<u64> run_ticks{0}; // the ring's runs, host counter ticks
    // XBOX360_WAIT_REASONS=1: the waits' reasons (hex numbers blanked) counted with their time;
    // printed and cleared by print_wait_reasons (the profile's end).
    static void print_wait_reasons(double seconds);
    // The INTERRUPTs a second by what their callbacks waited for (ram_job_kind; 0 none: raised at once) and
    // how long, printed and cleared with the profile (seconds 0: cleared only, as it begins).
    static void print_interrupt_waits(double seconds);
    static void clear_wait_reasons();
    // By hook: 0 settle (a wait), 1 flush (a resolve's batch handed over), 2 write_later.
    std::array<std::atomic<u64>, 3> renderer_calls{}, renderer_call_ticks{};
    [[nodiscard]] const texture_index &texture_counts() const { return textures; }
    std::atomic<u32> front_address{0}, front_bytes{0};
    std::atomic<u64> flips{0}; // the game's flips so far (core::flipped), counted once the surface above is the new one
    // The machine's frame (set at each frame's end): which draws a dump takes.
    std::atomic<u64> frame{0};
    // The game's pictures shown (core::shown_seq): a flip, or a resolve into the buffer on screen; one a scan-out at most.
    std::atomic<u64> pictures_shown{0};
    u32 watching_opcode{0x100}; // the type-3 packet being run (XBOX360_REG_WATCH); 0x100 outside one
    // XBOX360_DUMP: the draw packets dumped as they run (xenos_dump.h).
    std::unique_ptr<dump_writer> dumper;
    // The destinations of the dump's resolves, each with the RAM write log's stamp as it was made: while the CPU
    // has written none of it since, its bytes are the replay's to make (its own resolves), not dumped.
    struct dump_resolved {
        u32 begin{}, bytes{};
        u64 stamp{};
        // Stamped (in RAM, pending no more); a stamp of 0 then: the log could not watch it (dumped).
        bool stamped{};
    };
    std::vector<dump_resolved> dump_written;
    // A frontend's capture (the 360 Render Inspector): a dump of `frames` frames from the next frame
    // begun, to `path`, with EDRAM's seeds beside it. Asked from the frontend's thread while no
    // capture runs: the command processor's next draw opens it (on its own thread, which owns the
    // dumper), and closes it once its frames are dumped; capture_finished then counts it, and
    // capture_result holds its path, or why it failed where capture_failed. Plain arrays and atomics
    // only: nothing either thread allocates reaches the other (the machine's runs at EL1).
    // `pictures`: the frames are the game's own, from one picture's end to another's (picture_ends), however many scan-outs
    // each takes. Else scan-outs, exactly so many.
    bool request_capture(const char *path, u32 frames, bool pictures = false);
    std::atomic<bool> capture_asked{false}, capture_running{false}, capture_failed{false};
    std::atomic<u64> capture_finished{0};
    // The flip that shows a capture's first picture (0: none known yet), those of the others after it by turns.
    std::atomic<u64> capture_flip{0};
    char capture_path[1024]{}, capture_result[1024]{};
    u32 capture_frames{};
    bool capture_pictures{};
    // A draw packet's draw or resolve (its words read), dumped where a dump wants it: replay calls it.
    bool draw(u32 initiator, u32 dma_base, u32 dma_size, char *why, size_t why_size);
    // The last resolve's destination as recorded (its address and the bytes its store may change):
    // for a replay to read what it wrote.
    std::pair<u32, u32> last_resolve{};
    // Hands the recorded commands to the renderer; with `settle`, waits for them and writes their
    // bytes into RAM (replay's last step).
    bool finish_commands(char *why, size_t why_size) { return hand_over(true, why, why_size); }
    // A replay's: the shaders a draw packet uses, as the ring's loads would leave them; and the
    // texture hashes kept for this run of the ring forgotten (it rewrites RAM behind them).
    void set_shaders(std::shared_ptr<const shader> vs, std::shared_ptr<const shader> ps) { loaded = {std::move(vs), std::move(ps)}; }
    void forget_texture_reads() { textures.forget_reads(); }

    void reset();
    // The CP's own registers through BAR0 (index = offset / 4): true where it took the access,
    // `handled` false where the register is not the CP's. A CP_RB_WPTR write runs the ring.
    bool mmio(u32 index, bool writing, u32 &value, bool &handled, char *why, size_t why_size);
    // A held ring tried again (a WAIT_REG_MEM): polled by the board (GPU::core::poll).
    bool retry(char *why, size_t why_size);
    // The device thread's command processor (the machine's, free running): a CPU's CP_RB_WPTR
    // store is posted here without the GPU's lock (post_wptr; the board then wakes the device
    // thread), as the hardware's register write only moves the pointer and the CP takes the ring on
    // its own. Under the lock, the device thread runs what was posted (run_posted), and every other
    // access of the CP's registers takes a posted pointer in first (mmio), so a store's order
    // against the ring's other registers (a reset's CP_RB_CNTL) is kept. Without it (the fixed
    // clock), a CP_RB_WPTR store runs the ring at once, on the storing thread.
    void post_wptr(u32 value) {
        posted_wptr.store(value, std::memory_order_relaxed);
        posted.store(true, std::memory_order_release);
    }
    [[nodiscard]] bool has_posted() const { return posted.load(std::memory_order_acquire) || run_owed; }
    bool run_posted(char *why, size_t why_size);
    // The registers the CPUs reach without the GPU's lock (the graphics interrupt's handler, while
    // the device thread holds it running the ring and waiting for the renderer): CP_CPU_INT_STATUS
    // and the scratch registers read, CP_CPU_INT_ACK written. True where `index` is one (taken).
    bool lock_free(u32 index, bool writing, u32 &value);
    [[nodiscard]] bool held() const { return waiting; }
    // Held, or with something to tell the CPUs once the renderer is there (owes): looked at again soon.
    [[nodiscard]] bool looks_again() const { return waiting || tells_owed.load(std::memory_order_acquire); }
    // Where a held ring stands: another place, another wait.
    [[nodiscard]] u64 held_at() const { return u64{rptr} << 32 | (held_depth ? held_ibs[0].at + 1 : 0); }
    [[nodiscard]] bool idle() const { return (rptr == wptr && !held_depth && !run_owed && !posted.load(std::memory_order_acquire)) || halted(); }
    // Its state in a line, for a run that ends stuck (read without the lock: a debug view).
    void describe(char *out, size_t size) const {
        std::snprintf(out, size,
                      "ring base %08x rptr %x wptr %x%s%s posted %d (%x) owed %d held %d halted %d; CPU interrupts %08x (enabled %08x)",
                      rb_base, rptr, wptr, held_depth ? " in an indirect buffer" : "", idle() ? " idle" : "",
                      static_cast<int>(posted.load()), posted_wptr.load(), static_cast<int>(run_owed), static_cast<int>(waiting),
                      static_cast<int>(halted()), cpu_int_status.load(), cpu_int_cntl);
    }

private:
    // The ring: CP_RB_BASE, CP_RB_CNTL, CP_RB_RPTR_ADDR; the pointers in dwords.
    u32 rb_base{}, rb_cntl{}, rb_rptr_addr{}, rb_wptr_delay{}, rptr{}, wptr{};
    u32 rb_rptr_wr{}; // CP_RB_RPTR_WR as last written (read back by CB_B 1942)
    u32 me_cntl{REG::ME_CNTL_HALT};
    // CP_CPU_INT_STATUS: the CPUs INTERRUPT packets named, not acknowledged yet; CP_CPU_INT_CNTL.
    // The status an atomic: the CPUs read and acknowledge it without the GPU's lock (lock_free).
    std::atomic<u32> cpu_int_status{0};
    u32 cpu_int_cntl{};
public:
    // XBOX360_GPU_INT_EVENTS (a debugging aid): the last 64 changes and reads of CP_CPU_INT_STATUS, each with the
    // status after it (kind R raised by an INTERRUPT, S read, A acknowledged), printed by print_int_events.
    struct int_event {
        u64 at;
        char kind;
        u32 value, status;
    };
    std::array<int_event, 64> int_events{};
    std::atomic<u64> int_event_count{0};
    void note_int(char kind, u32 value) {
        static const bool on = test_env("XBOX360_GPU_INT_EVENTS") != nullptr;
        if (!on) return;
        const u64 n = int_event_count.fetch_add(1, std::memory_order_relaxed);
        int_events[n % int_events.size()] = {n, kind, value, cpu_int_status.load(std::memory_order_relaxed)};
    }
    void print_int_events() const {
        const u64 n = int_event_count.load(), from = n > int_events.size() ? n - int_events.size() : 0;
        for (u64 i = from; i < n; ++i) {
            const int_event &e = int_events[i % int_events.size()];
            std::fprintf(stderr, "[xenos interrupt event] %llu %c %08x, status after %08x\n", static_cast<unsigned long long>(e.at), e.kind, e.value, e.status);
        }
    }
private:
    u32 scratch_umsk{}, scratch_addr{};
    u64 bin_mask{~0ull}, bin_select{~0ull};
    // XBOX360_RESOLVE_TRACE set: each resolve printed (its rectangle, window offset, destination,
    // and the draws captured and skipped by the bins since the one before); =2 each draw too (its
    // depth and mode registers, scissor, bins, and whether it was skipped or had no effect).
public:
    bool resolve_trace{}, draw_trace{};
    // XBOX360_GPU_TRACE_FRAMES=from,to: the traces only while the machine's frame is in that range
    // (the machine sets it each frame); on throughout without it.
    std::atomic<bool> tracing{true};
    // Real time (the machine sets it each frame): a resolve is handed to the renderer without
    // waiting for it; its store reaches RAM when the renderer is done (from the renderer's thread,
    // as the GPU's writes land on their own), and the CP waits only where it must: before a write
    // the CPU can see (fences, scratch writebacks, query results), an interrupt, a memory poll, and
    // a command that reads a pending resolve's bytes (other than a texture the renderer's picture
    // of it stands for). The fixed clock waits at every resolve, so its order stays exact.
    std::atomic<bool> async_resolves{false};
    // Resolves kept on the GPU (XBOX360_RESOLVE_READBACK=1 turns it off): one the renderer holds a
    // copy of (render_command::gpu_memory) is not read back into RAM when it retires
    // (render_command::keep): its destination stays pending, its copy the newest bytes, which
    // textures and the display read, until something else reaches them (release_kept): the CPU or a
    // device (the machine traps their accesses to its pages: cp_port::kept_pages), a draw the copy
    // cannot serve, a memory export, the CP's own write or poll. Kept past XBOX360_KEEP_MB (256 by
    // default) all go into RAM. While a dump runs none are kept (keep_paused).
    bool keep_resolves{};
    // The GPU's running sample counts that EVENT_WRITE_ZPD writes (xenos_cp.cpp), where the renderer
    // does not count them: total and Z pass, the same.
    u32 zpd_count{};
    // Where it does (renderer_port::counts_samples): the draws after a query write are counted
    // (render_command::count) until the next, up to ZPD_DRAWS of them; `zpd_missed`: a draw since
    // the last write went uncounted; `zpd_unhanded`: a write among the commands not handed over.
    static constexpr u32 ZPD_DRAWS = 64;
    bool zpd_open{}, zpd_missed{}, zpd_unhanded{};
    // Query blocks whose results are still to come, each with its job (0: not handed over yet). Another event for one of them has
    // that result between (render_command::zpd_earlier).
    struct zpd_wait {
        u32 at{};
        u64 job{};
    };
    std::deque<zpd_wait> zpd_waiting; // (in the order of their jobs, those not handed over last)
    // Those waiting by the 32-byte lines their blocks lie in (one, or two): how many, and the place of the last, which is the
    // last of them to go. A scene of hundreds asks each event whether one before it lies over its own block. Open addressing.
    class zpd_line_table {
    public:
        struct line {
            u32 key{}, count{}, last{}; // key: the line + 1, 0 none
        };
        [[nodiscard]] const line *find(u32 of) const {
            for (size_t i = home(of);; i = (i + 1) & (SIZE - 1)) {
                if (lines_[i].key == of + 1) return &lines_[i];
                if (!lines_[i].key) return nullptr;
            }
        }
        [[nodiscard]] bool full() const { return size_ > SIZE / 2; }
        void add(u32 of, u32 at) {
            size_t i = home(of);
            while (lines_[i].key && lines_[i].key != of + 1) i = (i + 1) & (SIZE - 1);
            size_ += !lines_[i].key;
            lines_[i] = {of + 1, lines_[i].count + 1, at};
        }
        void take(u32 of) {
            size_t i = home(of);
            while (lines_[i].key != of + 1) {
                if (!lines_[i].key) return;
                i = (i + 1) & (SIZE - 1);
            }
            if (--lines_[i].count) return;
            --size_;
            // Those after it that would no longer be reached move back.
            for (size_t j = (i + 1) & (SIZE - 1); lines_[j].key; j = (j + 1) & (SIZE - 1))
                if (((j - home(lines_[j].key - 1)) & (SIZE - 1)) >= ((j - i) & (SIZE - 1))) lines_[i] = lines_[j], i = j;
            lines_[i] = {};
        }

    private:
        static constexpr size_t SIZE = 8192;
        static size_t home(u32 of) { return (of * 0x9E3779B1u) >> 19; }
        std::array<line, SIZE> lines_{};
        size_t size_{};
    } zpd_lines;
    [[nodiscard]] bool zpd_waits_over(u32 at) const;
    void zpd_waits(u32 at);
    void zpd_waits_no_more(); // the first of them
    u32 zpd_draws{};
    bool keep_paused{};
    u64 keep_budget{};
    void read_keep_budget();
    bool keep_over_budget{};
    // A CPU's or device's access reached bytes from `begin` to `end` that a kept resolve's copy holds
    // newer than RAM: every kept range it touches (with the copies joined to it) put into RAM and no
    // longer pending. Under the GPU's lock (the CP not running). (0, ~0u): all of them.
    // `cause` counts it (kept_release_causes): 0 an access the machine trapped, 1 a draw or resolve
    // reading the bytes, 2 a memory export, 3 the budget, 4 the CP's own write, 5 a memory poll.
    bool release_kept(u32 begin, u32 end, char *why, size_t why_size, u32 cause = 0);
    // For a page of a kept copy wanted alone: the resolves recorded so far handed to the renderer; `encode`, with the
    // conversions put off in the copies there (render_command::kind::encode). Under the GPU's lock.
    void hand_kept(u32 begin, u32 end, bool encode);
    // The kept resolves a memory export writes over, [begin, end): where all of them, and all their copies hold, lie within,
    // let go without going into RAM; `over` gets their ranges (render_command::export_over). Of a region that begins before the
    // destination, what lies within. False, nothing done, where not.
    bool leave_to_export(u64 begin, u64 end, std::vector<std::pair<u32, u32>> &over);
    // The pages from `lo` to `hi` that no kept resolve covers: trapped no more.
    void untrap(u64 lo, u64 hi);
    // Whether the commands recorded so far go to the renderer now (looked at after each).
    [[nodiscard]] bool batch_full() const;
    // The last batch handed over is not recorded yet, or the GPU is two behind.
    [[nodiscard]] bool renderer_behind() const;
    [[nodiscard]] bool renderer_busy() const;      // with anything handed over
    [[nodiscard]] bool render_thread_busy() const; // not through recording it
    [[nodiscard]] bool fence_can_wait() const;
    // Pending kept entries whose every page a newer resolve or the CPU has taken over, merged into one for their region
    // (hollow); a region with no page kept let go.
    bool tidy_pending(render_command &next, char *why, size_t why_size);
    static constexpr u32 RELEASE_WHOLE = 6; // release_kept's cause: whole regions, no page alone
    std::atomic<u64> kept_releases{0}, kept_release_bytes{0};
    // Memory exports kept on the GPU, those of them whose old bytes were left to the copy they went into, those put into RAM.
    u64 exports_kept{}, exports_in_place{}, exports_released{};
    std::array<std::atomic<u64>, 6> kept_release_causes{};
    // How often the machine's own accesses (or a memory export) took small kept resolves from each 64 KB of RAM: memory a
    // game goes round every frame, whose resolves are made in RAM's layout at once (render_command::encode_now).
    // XBOX360_EARLY_ENCODE=0: none.
    std::array<u8, 0x2000> taken_back{};
    u64 encoded_early{};
    // Strips' addresses a texture has begun at: their resolves get a picture of their own beside their surface's (render_command::
    // strip_only is for the others); and how many resolves went into their surface's alone.
    std::set<u32> strips_wanted;
    u64 strips_spared{};
    // The newest job handed to the renderer (a sampler's, on another thread).
    [[nodiscard]] u64 jobs_handed() const { return handed_job; }
    // Kept resolves whose destination's bytes the CPU had changed between their capture and their pages' trapping.
    std::atomic<u64> captures_renewed{0};
private:
    pending_list pending;
    // RAM the command processor is about to read for itself (constants, a shader): whatever is pending there put there first.
    bool land_pending(u32 address, u32 bytes, const char *reason, char *why, size_t why_size);
    // The float constants (words from 0x4000) loaded from memory an export of the GPU's has still to write: where from (a RAM
    // address, plus one; 0: the register file's) and that export's serial; the rows of four with any. The draws that use them
    // name them (render_command::constant_reads) and the renderer lays them in; nothing is waited for. Once the export has
    // landed, or where the CPU itself needs them, read from RAM.
    std::array<u32, 0x800> constant_from{};
    std::array<u64, 0x800> constant_serial{};
    std::array<u64, 8> constant_rows_coming{};
    u32 constants_coming{};
    bool load_coming(u32 address, u32 first, u32 words);
    void constant_written(u32 word);
    void constants_landed(u64 retired);
    void note_constant_reads(render_command &c) const;
    bool constants_here(const shader *vs, const char *reason, char *why, size_t why_size);
    // The memory exports' shaders whose results it has read so: the CPU's from then on (gpu_export).
    std::vector<u64> exports_read_here;
    // Those whose results a draw samples as a texture, each waited for, put into RAM and decoded from there: kept on the GPU
    // from then on, as resolves are (Just Cause 2 turns its three shadow maps into one 16-bit texture so, each picture).
    // `kept`, `released`: how often one was, and how often such a one had to be put into RAM: no more where most are.
    struct sampled_export {
        u64 hash{}, kept{}, released{};
    };
    std::vector<sampled_export> exports_sampled;
    bool keep_export(render_command &c, char *why, size_t why_size);
    // Resolves counted (render_command::serial).
    u64 resolve_serial{};
public:
    // The resolves pending (a replay compares its count with the live run's, dump_event::pending).
    // The serial the last resolve or memory export was given (a replay holds those of a frame pending).
    [[nodiscard]] u64 serial_now() const { return resolve_serial; }
    [[nodiscard]] size_t pending_count(u64 retired) const {
        size_t n = 0;
        for (const auto &p : pending) n += !(p.serial && p.serial <= retired && !p.kept);
        return n;
    }
private:
    // The renderer's count of retired resolves as last read (render_command::retired_seen), and the
    // regions of GPU-kept destinations counted (pending_surface::region).
    u64 retired_seen{};
    u32 region_count{};
    // The renderer's textures as counted here (texture_index): what a draw need not copy.
    texture_index textures;
    u64 pending_job{};
    // The newest job handed over that writes RAM: a resolve not kept on the GPU, a memory export, a
    // query's write, a write after the renderer (write_later). What a CPU can see of the GPU's work:
    // an INTERRUPT's callback waits for it alone (not for draws into EDRAM after it).
    u64 ram_job{};
    // What made it: 1 a resolve into RAM, 2 a memory export, 3 a query's write, 4 a write after the renderer.
    u8 ram_job_kind{};
    // The newest job handed over whose commands write RAM themselves (ram_job's kinds 1-3), and its kind.
    u64 data_job{};
    u8 data_job_kind{};
    // The newest whose writes a callback could meet in memory it reuses: a resolve into RAM, a memory export or a
    // write after the renderer (not a query's result alone), and its kind. What an INTERRUPT waits for
    // (XBOX360_INTERRUPT_QUERIES=1: ram_job, its queries' results too).
    u64 sync_job{};
    u8 sync_job_kind{};
    [[nodiscard]] bool batch_has_sync() const;
    // The CP's memory writes waiting for the GPU's writes into RAM before them (a fence's word written
    // after the resolves, exports and query results before it): each its job (data_job then; 0: the batch being recorded), its
    // physical address and word (swapped as RAM holds it). Made in order once their jobs are done
    // (apply_late_writes, from raise_late and settle_pending); a write with none pending is made at once.
    struct late_write {
        u64 job{};
        u32 at{}, word{};
        u64 deadline{~0ull}; // a fence's (event_writes): the GPU clock by which it is written whether its job is done or not
        u64 answers{};       // the answers asked for before it (answers_asked)
        u64 number{};        // the CP's own (late_writes): its place among all said (writes_said)
    };
    std::deque<late_write> late_writes;
    // `all`: every one (the renderer settled), else those whose jobs are done.
    void apply_late_writes(bool all);
    // The chip's own waits. A game has its CP wait for the GPU before it tells the CPUs of it: for the caches to be written out after
    // a resolve (COHER_STATUS_HOST), for the pipe (WAIT_FOR_IDLE), for a fence of its own (a WAIT_REG_MEM on it). The ring is read on
    // past them here, so the renderer has the next work early, but what the CP says after one (a write, an INTERRUPT) waits for the
    // work that wait was for, as it does on the chip: a picture is done for the game when it is done, whatever host's GPU draws it (the
    // original Xbox's honest fences). What comes with no wait before it comes at once, as there: Far Cry 3 calls back ~35 times a
    // picture between its draws. With the option "GPU timing" on Your GPU; else all comes at once.
    u64 resolve_job{}, waited_job{}; // the newest job with a resolve; the newest the CP has waited for
    bool waited_batch{};             // it waited for what is in the batch being recorded
    bool chip_waiting{};
    void take_chip_waits();
    [[nodiscard]] bool chip_waits() const;
    void chip_waited(bool everything); // (else the resolves before it)
    // Fences (EVENT_WRITE_SHD): written from the pipe's end, once all before them is drawn, beside the CP's own writes, which do not
    // wait for them. Each as a late_write is; job 0: the batch being recorded. After FENCE_MOST they come all the same: a game
    // takes a GPU that gets no further for ~5 s for hung, and a renderer may compile that long.
    static constexpr u64 FENCE_MOST = 500'000'000; // 1 s of 500 MHz
    std::deque<late_write> event_writes;
    bool event_write(u32 address, u32 value, char *why, size_t why_size);
    // Read ahead. After an INTERRUPT the ring waits for the callback's answer (the message's word cleared), which cannot come before the
    // work the INTERRUPT waits for is done. The chip stands there too, but it reads the next commands for nothing, and here they are a
    // third of a picture's time: read on meanwhile, past that one wait, while all the CP says after it waits for the answer as well
    // (late_write's and late_interrupt's `answers`). XBOX360_READ_AHEAD=0 (a test's): held there.
    struct answer {
        u32 at{}, info{}, ref{}, mask{};   // the wait: its word, function and endian, reference and mask
        u64 writes{}, interrupts{};        // the last said before it: looked for once none so old is still to be said
    };
    static constexpr size_t ANSWERS_AHEAD = 4;
    std::deque<answer> answers;
    u64 answers_asked{}, answers_in{}, writes_said{}, interrupts_said{};
    bool just_interrupted{}; // nothing but waits since the last INTERRUPT
    u32 packets_read{};
    [[nodiscard]] static bool wait_passes(u32 info, u32 value, u32 ref);
    void take_answers();
    // A batch that a fence waits for handed over where the renderer has nothing else to do (at the ring's end, and looking again).
    void hand_events();
    // The newest word still to be written at `at` (no renderer's own among them): a memory poll's. `job`: what it waits for.
    [[nodiscard]] const late_write *still_to_write(u32 at) const;
    std::atomic<bool> tells_owed{false};
    void note_tells() { tells_owed.store(!late_interrupts.empty() || !late_writes.empty() || !event_writes.empty() || !answers.empty(), std::memory_order_release); }
    // The batch being recorded holds a command that writes RAM (as ram_job's).
    [[nodiscard]] bool batch_writes_ram() const;
    // The newest job handed to the renderer, of any kind. (XBOX360_EAGER_IDLE and _FLUSH, handing a
    // batch over early where the renderer was idle, went 2026-12-08: no gain measured.)
    u64 handed_job{};
    // Posted rings put off while the renderer had BACKLOG_JOBS or more handed and not recorded
    // (run_posted); its queue holds 256 (XBOX360_RENDER_QUEUE).
    static constexpr u64 BACKLOG_JOBS = 32;
public:
    std::atomic<u64> backlog_holds{0};
    // The option "GPU timing", Your GPU: the chip's own waits (chip_waits). XBOX360_CHIP_WAITS=0 or 1 (a test's) sets it whatever it says.
    std::atomic<bool> chip_waits_on{false};
private:
    bool jobs_unsettled{};
    // Waits for every job handed over (their stores in RAM): false with `why` where one failed.
    bool settle_pending(const char *reason, char *why, size_t why_size);

    // Real time: the batch being recorded holds resolves not handed over yet (flush_batch hands it).
    bool batch_resolves{};
    u32 resolves_held{};
    // The words handed to the renderer to write (write_later) since the last wait: each RAM
    // address's last word as RAM will hold it (the endian swap applied). Past DEFERRED_LIMIT any
    // poll waits.
    std::unordered_map<u32, u32> deferred_writes;
    bool deferred_overflow{};
    bool renderer_writes_later{}; // some of them the renderer's own (write_later), known done only once it is settled
    static constexpr size_t DEFERRED_LIMIT = 4096;
    // Memory polls passed on a value the renderer will write (WAIT_REG_MEM, COND_WRITE).
    u64 polls_assumed{};
    // INTERRUPT packets raised once the renderer has done the work before them (renderer.finished):
    // each with that job's number. raise_late raises those whose job has finished, in order.
    // Each: the renderer's job it waits for, its CPU mask, and the GPU clock by which it is raised
    // whether that job is done or not (~0: none; XBOX360_INTERRUPT_HOLD_US's cap).
    struct late_interrupt {
        u64 job{};
        u32 mask{};
        u64 deadline{~0ull};
        // For print_interrupt_waits: what it waits for, and when (the host counter).
        u8 kind{};
        u64 pushed{};
        u64 answers{}, number{}; // asked for before it; its place among all said (interrupts_said)
    };
    std::deque<late_interrupt> late_interrupts;
    // The pictures of a game that never flips, each a resolve into the buffer on screen (Hydro Thunder Hurricane, Just Cause 2): the
    // jobs they are in, the newest first. A flip waits for a vertical blank; such a game waits for its callback's INTERRUPT alone,
    // which comes at once where the work before it stays on the GPU, and ran until the renderer's batches were all in use: 15
    // pictures ahead, the player's buttons as late and the window's own frames behind them all. The chip's CP is never more than its
    // pipe's queues ahead. So the first WAIT_REG_MEM after a picture passes once the one before it is done, or after
    // PICTURES_HOLD_MOST of the GPU's clock. With a frame limit (picture_blanks) also once its vertical blank has come: the chip's CP
    // waits, not the CPUs, and the picture itself is out already.
    std::array<u64, 8> picture_jobs{};
    bool picture_new{};      // one is recorded, no wait passed since
    u64 picture_turn{};      // the vertical blank (frame) from which on the next may pass
    u64 pictures_hold_end{}; // 0: not held
    static constexpr u64 BLANK_MOST = 10'000'000; // of 50 Hz
    static constexpr u64 PICTURES_HOLD_MOST = 25'000'000; // 50 ms of 500 MHz (a renderer compiling must not stop a game)
    bool pictures_ahead();
    bool raise_late(char *why, size_t why_size);
    // `why` for XBOX360_FLUSH_CENSUS: 1 a release of kept resolves, 2 a settle, 3 a memory write after the renderer, 4
    // query writes at the ring's end, 5 resolves or exports held, 6 an interrupt, 7 a hand-over.
    bool flush_batch(u32 why = 0);
    // A vertex shader's memory exports run on the GPU (render_command::kind::memory_export): where the
    // program has no loops or texture fetches and a trial of its first and last vertex finds one
    // stream (one descriptor for every element), the range it can write (its base; its count times
    // its element size) is captured with the draw's streams and handed over as an asynchronous
    // resolve's destination is, pending until the batch retires. `done` false: the CPU makes them.
    // `verify` (XBOX360_EXPORT_VERIFY): handed over to be compared, the CPU making them too.
    bool gpu_export(u32 initiator, u32 dma_base, u32 dma_size, bool verify, bool &done, char *why, size_t why_size);
    // A verified export's command, held until the CPU has made its exports (their bytes its expected).
    std::optional<render_command> export_to_verify;
    u32 draws_since{}, skipped_since{};
    bool waiting{};
    // A posted CP_RB_WPTR (post_wptr): its value, whether one waits, and, once taken in under the
    // lock (take_posted), whether the ring still owes the run it asked for.
    std::atomic<u32> posted_wptr{0};
    std::atomic<bool> posted{false};
    bool run_owed{};
    void take_posted();
    // The last IM_LOAD of each shader type (vertex, pixel).
    std::array<std::shared_ptr<const shader>, 2> loaded{};
    // Draws and resolves recorded, not handed to the renderer yet; a settle's bytes for RAM.
    command_list commands;
    // Hands the recorded commands to the renderer; with `settle`, waits for them and writes their
    // resolves into RAM (a resolve's, before the CP goes on: the fixed clock's order).
    bool hand_over(bool settle, char *why, size_t why_size);
    bool draw_packet(u32 initiator, u32 dma_base, u32 dma_size, char *why, size_t why_size);
    [[nodiscard]] bool unused_stream(u32 &slot) const;
    bool draw_rectangles(u32 initiator, u32 dma_base, u32 dma_size, char *why, size_t why_size);
    bool here_for_cpu(u32 at, u32 bytes, const char *reason, char *why, size_t why_size);
    // A draw packet whose path is the tessellator's: its patches as triangles (xenos_cp/patches.inc).
    bool draw_patches(u32 initiator, u32 dma_base, u32 dma_size, char *why, size_t why_size);
    // What those draws keep from one to the next: the divisions, the lists' memory, and each vertex shader with its points' fetches, by the
    // pair of shaders it was loaded with (held, so that no other can have their addresses).
    struct fetching_points {
        std::array<std::shared_ptr<const shader>, 2> of;
        std::shared_ptr<const shader> with;
        u32 slot{};
    };
    patch_meshes divisions;
    patches_draw divided;
    std::map<std::pair<const shader *, const shader *>, fetching_points> point_shaders;

    [[nodiscard]] bool halted() const { return me_cntl & REG::ME_CNTL_HALT; }
    [[nodiscard]] u32 ring_dwords() const { return (8u << (rb_cntl & REG::CNTL_BUFSZ)) / 4; }

    // A stream of words: the ring (wrapping, swapped by CP_RB_CNTL) or an indirect buffer.
    struct stream {
        u32 base{}, size{}, at{}, end{}, swap{};
        bool ring{};
        const u8 *words{}; // where they lie, all of them in RAM (none: each read by itself, ram_read)
    };
    [[nodiscard]] const u8 *words_of(u32 base, u32 count) const {
        return !(base & 3) && port.ram && u64{base} + 4ull * count <= port.ram_size ? port.ram + base : nullptr;
    }
    // The indirect buffers a WAIT_REG_MEM holds: the one it is in (its words from that packet on), then each that called the one
    // before (its words from the call's end on). Resumed in this order before the ring, which has moved past the packet that called
    // the last. (The chip has two levels, CP_IB1 and CP_IB2.)
    std::array<stream, 4> held_ibs{};
    u32 held_depth{};
    bool run(char *why, size_t why_size);
    // Runs an indirect buffer's stream to its end or a held wait (`held`, the stream kept).
    bool run_indirect(stream &s, bool &held, char *why, size_t why_size);
    bool hold_buffer(const stream &s, char *why, size_t why_size);
    bool read(stream &s, u32 &word, char *why, size_t why_size) {
        if (!s.words || s.at == s.end) [[unlikely]] return read_slow(s, word, why, why_size);
        __builtin_memcpy(&word, s.words + 4 * size_t{s.at}, 4);
        switch (s.swap) {
            case 0: break;
            case 1: word = (word & 0x00ff00ffu) << 8 | (word >> 8 & 0x00ff00ffu); break;
            case 2: word = __builtin_bswap32(word); break;
            default: word = word << 16 | word >> 16; break;
        }
        if (++s.at == s.size && s.ring) s.at = 0;
        return true;
    }
    bool read_slow(stream &s, u32 &word, char *why, size_t why_size);
    [[nodiscard]] const u8 *in_place(const stream &s, u32 count) const;
    bool write_registers(stream &s, u32 index, u32 count, char *why, size_t why_size);
    // The shaders last loaded from each place in RAM (by its address's hash): known again by comparing the words there.
    struct met_shader {
        const u8 *lies{};
        u32 type{};
        std::shared_ptr<const XENOS::shader> shader;
        std::unique_ptr<u8[]> bytes; // (its words as they lie there)
    };
    std::array<met_shader, 1024> met_shaders{};
    [[nodiscard]] u32 left(const stream &s) const;
    // One packet: false with `why` set where the machine stops; `held` where a WAIT_REG_MEM waits.
    bool packet(stream &s, bool &held, char *why, size_t why_size);
    bool type3(stream &s, u32 header, bool &held, char *why, size_t why_size);
    bool indirect(u32 address, u32 dwords, bool &held, char *why, size_t why_size);

    bool write_register(u32 index, u32 value, char *why, size_t why_size);
    bool read_register(u32 index, u32 &value, char *why, size_t why_size);
    // A GPU address's place in RAM: false with `why` where it is in none known.
    bool physical(u32 address, u32 &at, char *why, size_t why_size) const;
    bool ram_read(u32 address, u32 &value, char *why, size_t why_size) const;
    // `now`: into RAM at once, not after the work handed to the renderer (prompt_interrupts).
    bool ram_write(u32 address, u32 value, char *why, size_t why_size, bool now = false);
    bool prompt_interrupts() const;
    void write_back_rptr();
};

} // namespace XBOX360::XENOS
