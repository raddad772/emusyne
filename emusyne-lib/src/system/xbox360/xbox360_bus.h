#pragma once
#include <map>
#include "helpers/emu_rdtsc.h"
#include "helpers/audio_ring.h"
#include <array>
#include <optional>
#include <thread>
#include <functional>
#include <mutex>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <memory>
#include <span>
#include <unordered_set>
#include <string_view>
#include <vector>
#include <unordered_map>
#include "component/cpu/ppc/ci/ppc_ci.h"

#include "component/cpu/ppc/ppc.h"
#include "component/usb/ehci.h"
#include "component/usb/ohci.h"
#include "helpers/int.h"
#include "helpers/disc_reader.h"
#include "component/timing/dynamic_clock.h"
#include "component/timing/dynamic_host.h"
#include "component/timing/dynamic_service.h"
#include "helpers/physical_io.h"
#include "helpers/simplebuf.h"
#include "helpers/sys_interface.h"
#include "helpers/test_env.h"
#include "xbox360_audio.h"
#include "xbox360_disc_reader.h"
#include "xbox360_disk_worker.h"
#include "xbox360_wait_loop.h"
#include "xbox360_xma.h"
#include "xbox360_bar_registers.h"
#include "xbox360_ethernet.h"
#include "gpu/xbox360_gpu.h"
#include "xbox360_iic.h"
#include "xbox360_sata.h"
#include "xbox360_pci.h"
#include "xbox360_sfcx.h"
#include "xbox360_settings.h"
#include "xbox360_smc.h"
#include "xbox360_soc.h"
#include "xbox360_titles.h"
#include "usb/xbox360_controller.h"

// The Xbox 360, first board (Xenon): low-level, so far up to the second boot stage. The CPU runs
// one hardware thread; the GPU's and the bridge's registers are kept as written (with a report),
// the SMC answers what is documented, and the flash controller's registers are not here yet. An access to anything unmodelled stops the machine with a record of it.
//
// Addresses are from Free60's boot ROM and NAND pages.
namespace XBOX360 {
std::map<u64, u64> &io_hist(); // xbox360_memory.cpp: XBOX360_IO_HIST's counts
std::map<u64, std::map<std::string, u64>> &io_hist_eas(); // and the effective addresses that reached them

// Physical addresses. A real-mode effective address with its top bit set names one directly by its
// low 42 bits; 0x8000020000010000 is the boot ROM's RAM.
static constexpr u64 RAM_SIZE = 512ull << 20;
static constexpr u64 ROM_BASE = 0x20000000000ull;  // the boot ROM (1BL), read-only, below its RAM
static constexpr u64 ROM_WINDOW = 0x10000;
static constexpr u32 ROM_PUBKEY_BYTES = 0x110;  // XECRYPT_RSAPUB_2048
static constexpr u32 ROM_STAND_IN_KEY = 0x200;  // where the stand-in ROM keeps it: a choice
static constexpr u64 SRAM_BASE = 0x20000010000ull; // the boot ROM's 64 KiB of RAM
static constexpr u64 SRAM_SIZE = 0x10000;
static constexpr u64 FUSE_BASE = 0x20000020000ull; // fuse line n at FUSE_BASE + n * 0x200
static constexpr u32 FUSE_LINES = 12;
static constexpr u64 POST_REG = 0x20000061010ull;  // the boot stages' progress codes, in the top byte

// The I/O window: physical 0xC0000000-0xFFFFFFFF, and the same at 0x200_C000_0000. CB's script
// reaches PCI at 0xD0000000; the boot ROM the flash at 0x200C8000000 and libxenon the southbridge at
// 0x200EA000000. That both name one window is inferred from those uses.
static constexpr u64 IO_LOW = 0xc0000000ull, IO_HIGH = 0x100000000ull;
static constexpr u64 IO_ALIAS = 0x20000000000ull;
static constexpr u32 NAND_IO = 0xc8000000u; // the flash's logical bytes, read-only
static constexpr u64 NAND_WINDOW = 64ull << 20;

// The stand-in boot ROM maps its RAM at this effective address, through a TLB entry, before it jumps
// to the second stage (Free60's 1BL pseudocode: "sets up tlb page", then a jump to 0x2000000 + the
// entry point).
static constexpr u64 BOOT_PAGE_EA = 0x2000000;

// The SMC's clock interrupt: 1 ms (the kernel's handler counts 10000 x 100 ns a tick), in the
// reference mode's machine cycles at 3.2 GHz.
static constexpr u64 CLOCK_PERIOD = 3'200'000;

// One access's translation, shaped for the shared host memory layer (emusyne-host-layer's
// STEP2-DESIGN.md): the machine translates, the layer would only cache. RAM is reported as an offset
// in the one 512 MB backing, whichever physical view named it; anything else is the physical address
// for the slow path.
enum class access : u8 { read, write, fetch };
struct translation {
    enum class kind : u8 { ram, other, fault } what{};
    u64 physical{};   // ram: the offset in RAM; other: the physical address; fault: the VSID, if found
    u64 page_bytes{}; // the aligned run around the address that maps alike
    bool writable{};
    // The layer's 32-bit window address, when the address has one. Real mode folds a top-bit address
    // to bit 31; any address with bits 32-62 set, or bit 31 without the top bit, has none. With
    // relocation on an address below 2 GB is its own window address.
    bool windowed{};
    u32 linear{};
    const char *why{}; // fault: why, in words
    // fault: the storage exception, which becomes an interrupt (segment: no SLB entry; not_found:
    // no TLB entry, or a store through one with C clear; protection: PP and the key refuse it;
    // no_execute: a fetch from a no-execute or guarded page).
    enum class cause : u8 { none, segment, not_found, protection, no_execute } fault{};
    u32 shift{}; // fault with not_found: the segment's page size, for the index hint
    // fault: the address in the page that faulted, where an access crossing a page boundary faults
    // on its second page (DAR and the miss hint name that page, not the access's start).
    u64 fault_at{};
    bool fault_at_set{};
    u64 epoch{}; // the mappings' step (xlat_epoch) read before the look: what is kept of this holds while the step stands
};

struct core final : jsm_system {
    core();

    // Three cores of two hardware threads; thread t is core t / 2's thread t % 2, and its PIR is t.
    // They take turns, SLICE instructions each (see run_cpu).
    static constexpr u32 THREADS = 6;
    std::array<PPC::core, THREADS> threads{};
    std::array<PPC::core_shared, THREADS / 2> cores{};
    // The thread running now: the one whose accesses the bus translates. In threaded mode each host
    // thread runs one, named by its own pointer (tls_cpu); else `running`.
    PPC::core *running{&threads[0]};
    static inline thread_local PPC::core *tls_cpu = nullptr;
    PPC::core &cpu() { return tls_cpu ? *tls_cpu : *running; }
    const PPC::core &cpu() const { return tls_cpu ? *tls_cpu : *running; }
    // Threaded mode: the threads run on host threads of their own for a quantum at a time
    // (run_threaded). Everything that is not RAM (device registers, the interrupt controller, CTRL,
    // mapping changes, the cached interpreter's builds) is reached under machine_mutex then.
    bool threaded{};
    // XBOX360_THREADED=1 lets the threads run on host threads of their own once every one has started
    // (phase 1: the plain interpreter there); XBOX360_QUANTUM their quantum in machine cycles.
    bool threads_allowed{};
    u64 quantum{65536};
    bool parallel_ready() const;
    // Every thread started and no debug switch that needs the fixed interleaving.
    bool threads_may_split() const;
    bool free_allowed{true};
    bool timing_forced{};
    void run_parallel(u64 slice, const std::array<bool, 6> &runs);
    // Free running: real time with each thread on a host thread (a vCPU) of its own, no barrier
    // (X360_PPC_CI_DESIGN.md sections 9 and 15). Thread 0 runs on the machine's own thread between
    // the timeline's steps (the host clock, event by event, under the machine lock); threads 1-5 on
    // the workers. Each runs in chunks of FREE_CHUNK, taking its own interrupts between them, and
    // sleeps (a vCPU's WFI) while suspended or parked in the idle loop. Whatever makes an interrupt
    // pending at a thread (a device, an IPI, its decrementer passing zero) or resumes it rings its
    // bell (free_wake). The workers leave only for a stop, a reset or the fixed clock (free_stop).
    std::atomic<bool> free_running{false};
    std::atomic<u32> free_inside{0};
    static constexpr u64 FREE_CHUNK = 16384;
    struct free_bell {
        std::atomic<u32> rung{0}, sleeping{0};
        // Process mode's sleep (at EL1 a vCPU's WFI).
        std::mutex lock;
        std::condition_variable cv;
    };
    // The device thread (DEVICE, after the guest threads' host threads): free running, the GPU's
    // command processor and its timed steps run on a host thread (a vCPU) of their own, not on the
    // guest threads that store the ring's write pointer or on the timeline's (device_loop). It
    // raises its interrupts at the guest threads as any device does. The helper (HELPER, after it):
    // the machine's shared jobs (submit_shared: the scan-out's picture, the audio's millisecond) on
    // a host thread (a vCPU) of their own, not a guest thread's, where a job (the picture: ~1 ms)
    // held off that thread's interrupts, and every processor's IPI rendezvous waits for its
    // slowest. HOST_THREADS counts both in.
    // The GPU's thread (GPUT, after that), where the host has a vCPU for it and XBOX360_GPU_THREAD is not 0: the command
    // processor, and its waits for the renderer. The device thread is then the machine's clock alone: the SMC's millisecond,
    // the display's vertical blanks and line compares, the audio's milliseconds, each at its own time (n periods from the
    // first), never behind the GPU. On one thread, a ring that waited for the GPU (up to 77 ms at a time in Rise of the
    // Tomb Raider's climb, 83% of the time) held the clock's interrupts with it: the milliseconds came in bursts the
    // kernel took a part of, and the game ran in slow motion, its sound in pieces.
    // The compile thread (COMPILER, last), where the host has a vCPU for it and XBOX360_COMPILE_THREAD is not 0: the JIT's
    // queued compiles, which free running's guest threads' hosts then leave alone (the helper too: its jobs are the picture
    // and the sound's millisecond). An idle guest thread's host had taken them, and for as long as one took its thread took
    // no interrupt and ran no thread made ready for it: most take microseconds, but a long straight run of the kernel's
    // (0x80076580 on, 196 instructions) took MIR 150 to 280 ms, at every change of scene again. Fable II's main thread
    // signals a helper thread each tick and takes a lock that helper needs before it waits for it: the helper 180 ms late,
    // both waited for ever (2026-12-25).
    static constexpr u32 DEVICE = THREADS, HELPER = THREADS + 1, GPUT = THREADS + 2, COMPILER = THREADS + 3, HOST_THREADS = THREADS + 4;
    bool compile_thread{};
    std::atomic<bool> compiler_asleep{}; // it is asleep, or about to be once it has looked at the queue again
    int compiler_loop();
    bool gpu_thread{};
    [[nodiscard]] u32 gpu_host() const { return gpu_thread ? GPUT : DEVICE; }
    int gpu_loop();
    // `ahead`: at the host clock's time with the timeline behind it, its thread waiting for the machine's lock (device_timeline_step).
    bool clock_display(bool ahead = false);
    u64 blanks_ahead{};
    // A flip: the primary surface's address written (by whom: a guest thread, or the command processor), or a resolve into
    // the surface shown. XBOX360_FLIP_LOG=from,to (frames): each printed with its place in the display's frame.
    void note_flip(u32 address, bool changed, bool resolve);
    std::atomic<u64> flips{0}, flip_at{0};
    u64 picture_flips{}, picture_flip_at{}; // scan_out's: those of the picture it takes
    // Real time with a renderer: each picture is composed as the resolve that finishes it is recorded, ahead of the next
    // frame's draws, and shown as the game flips to it. Composed at the frame's end, as it had been, it waited for the GPU's
    // lock and then behind whatever the next frame had queued: 20 ms after the flip in Rise of the Tomb Raider (the
    // median), 300 ms at worst in Dishonored. A game flips by the primary surface's address, from its vertical blank's
    // handler, or with one buffer by a resolve into the surface shown, its command processor having waited for the blank.
    // The frame's end still composes what neither brings (a surface the CPU draws, a lookup table faded).
    // XBOX360_FLIP_PICTURES=0: all at the frame's end.
    struct swap_surface {
        u32 address{}, bytes{}, tail{}; // its first byte, its length in whole rows of tiles, the last of those rows
        u64 serial{};                   // the resolve its picture was composed after
        u64 ticket{};                   // that picture (renderer_port::show); 0: none
        u64 used{};
        XENOS::present_request r{};
    };
    std::array<swap_surface, 4> swaps{}; // the buffers the game has shown
    std::mutex swaps_lock;
    u64 tickets{}, swaps_used{};
    XENOS::present_request swap_next{}; // swap_resolved's, for swap_compose (the command processor's thread)
    [[nodiscard]] bool pictures_at_flip() const;
    bool picture_request(const GPU::core::surface &s, XENOS::present_request &r) const;
    [[nodiscard]] bool swap_current(const swap_surface &s) const;
    bool swap_resolved(u32 begin, u32 end, u64 serial);
    void swap_compose();
    // A flip now: counted, and (into r) which and when, and when its picture is to be seen.
    void flipped(XENOS::present_request &r, bool by_guest = true); // by_guest: a guest thread's (its handler's perhaps)
    // Which field each flip's picture is for and when it is seen, in real time (flip_catcher). XBOX360_FLIP_CATCHER=0: every
    // flip by its own time against its field's scanout alone. display_follows: the frontend's display has a variable refresh.
    flip_catcher catcher;
    std::mutex catcher_lock;
    std::atomic<bool> display_follows{false};
    // The host display's refresh, as the original Xbox takes it (XBOX::core::take_display_sync, hold_vblank_phase): its period, and a
    // time on the host's steady clock at which a vertical blank is to fall. In real time each of the console's frames is as long as
    // one of the display's where the two are within 1%, and its vertical blanks are brought to that phase, a sixteenth of what is
    // missing a frame, 1/128 of a frame at most. 0: the mode's own rate.
    std::atomic<u64> display_sync_period_ns{0}, display_sync_phase_ns{0};
    u64 followed_length{}; // machine cycles a frame, without the trims; 0: not followed
    void follow_display(u64 frame_start);
    [[nodiscard]] u64 steady_at(u64 machine) const; // a machine time on the host's steady clock, ns
    // Flips by when they came: before their field's soft deadline, in the vertical blank's first 0.2 ms or later in it, or
    // after it (before the hard one), how late the latest: a vertical blank's handler that runs late shows here.
    std::array<std::atomic<u64>, 3> flips_by{};
    std::atomic<u64> flip_latest{0};
    // Pictures held and shown at their flip, composed at it, changed without one (taken as a flip); composed for a field without a
    // flip from a surface in RAM; changes left to the next field.
    std::atomic<u64> shown_held{0}, shown_composed{0}, shown_changed{0}, shown_from_ram{0}, left_to_flip{0};
    // How late the clock's events went out, in machine cycles behind the host's clock: milliseconds and vertical blanks.
    struct lateness {
        u64 count{}, total{}, worst{}, over_1ms{}, over_5ms{}, worst_frame{};
        void note(u64 late, u64 frame) {
            ++count, total += late;
            over_1ms += late > 3'200'000, over_5ms += late > 16'000'000;
            if (late > worst) worst = late, worst_frame = frame;
        }
    } late_ms, late_blank, late_rise, late_lock, // and why: its thread awake that late, or waiting so long for the machine's lock
      late_taken, // a vertical blank until the game's handler acknowledged it: what the game sees, whoever sent it
      late_audio; // the audio's millisecond begun, after it was queued (under the audio's lock)
    std::array<std::atomic<u64>, 3> pause_stages{}; // settle_kept_now's ticks: its pages waited for, the GPU's lock, the release
    std::array<u64, THREADS + 2> late_lock_owner{}; // over 1 ms, who held it (the last, none or no guest thread)
    // XBOX360_VBLANK_LOG=2: what the device thread did before a vertical blank that went out late (host counter ticks): when it
    // was asked to wake, when its step before ended its other work (and began it), when it rose, when it had the machine's lock,
    // and who held that.
    struct blank_trail {
        u64 asked{}, tail_from{}, tail_to{}, rose{}, got{};
        u64 tail_parts[3]{}; // after its late interrupts, its round's waits, the audio
        u64 step_marks[5]{}; // advance_machine: begun, after the disc's data, the drives' held transfers, their interrupts, the millisecond's work
        bool on{};
        u64 ahead_seen{}, ahead_done{}, ahead_due{}; // the wait for the lock: when a display event was first due, when sending it returned, the due time it saw
        u64 ahead_blanks{};
        u64 owner_pc{};      // (XBOX360_LOCK_PROFILE=1: where the holder took the lock)
        int owner{-1};
        u32 owner_where{};
    } blank_trail_now;
    std::array<free_bell, HOST_THREADS> free_bells;
    // Bumped as each thread enters and leaves a chunk: odd while it may be inside a block.
    std::array<std::atomic<u32>, THREADS> free_seq{};
    // The cached interpreter's dropped blocks counted, and each thread's free_seq then.
    size_t free_dead{};
    std::array<u32, THREADS> free_dead_seq{};
    // XBOX360_FREE_DEBUG: where each thread is (1 turn's lock, 2 a chunk, 3 asleep, 4 the timeline,
    // 5 collecting, 6 compiling; the device thread's 12 the command processor, 13 the GPU's steps,
    // 14 a held ring's poll), the timeline's steps, and a watchdog's report when they stop.
    std::array<std::atomic<u32>, HOST_THREADS> free_where{};
    // free_where's for a thread of three-core mode between its turns while the other thread of its core has the core.
    static constexpr u32 WHERE_SIBLING = 9;
    // The command processor's thread on the host, outside the VM (worker_loop's GPUT; XBOX360_GPU_HOST=0: none): its
    // waits and wakes by its bell's condition variable. Joined by its vCPU's worker before that returns.
    std::atomic<bool> gpu_on_host{}, gpu_host_done{};
    // The command processor on the host: work its own vCPU (idle there) does for it inside the VM, handed over and waited
    // for. Page-table edits made outside the VM reach each vCPU only at its next entry, and the RAM write log's re-arm,
    // made from the host thread, corrupted memory (Red Dead: JIT code in libdispatch's timers, a vector's store faulting
    // at one address run after run; three runs of three clean with the log off). Inside the VM they invalidate at once.
    // The errand is the machine's (memory the VM has), its arguments by value: the host thread's stack is not the VM's
    // (its first try, there, faulted at once).
    struct vm_errand {
        bool (*fn)(const u64 *args){};
        u64 args[4]{};
        bool result{};
        std::atomic<bool> posted{}, done{};
    } gpu_errand;
    static inline thread_local bool tls_gpu_host{};
    // On the command processor's host thread, with errands on: what edits the VM's tables goes to its vCPU.
    bool gpu_errands_now() const;
    bool in_gpu_vcpu(bool (*fn)(const u64 *args), u64 a0 = 0, u64 a1 = 0, u64 a2 = 0, u64 a3 = 0);
    // Pages marked kept by an errand (keep_pages' `taken`, whose vector is on the host thread's stack), copied out after.
    std::vector<u32> errand_taken;
    std::thread gpu_host_thread;
    std::atomic<u64> free_steps{0}, free_watch_steps{0}, free_watch_at{0}, free_until0{0};
    void free_watchdog();
    void free_debug(u64 end);
    // A thread parked in the idle loop may have work handed to it by a store to the byte the loop
    // polls, with no interrupt: XBOX360_IDLE_POLL_US=N has it look again every N us while parked
    // (host counter ticks here; 0, the default: it sleeps until an interrupt or its decrementer).
    // Measured 2026-12-04 on the 1888 boot: 50 us cost two host cores and slowed the dashboard.
    u64 idle_poll_ticks{};
    // XBOX360_MICROSLEEP_US=n (an experiment, six-core mode, the owner's 2026-12-20): each thread armed once a millisecond
    // (PPC::core::spin_yield 1); at its next very-low-priority spin hint (or 31,31,31: the kernel's spin locks and
    // rendezvous) native code leaves, and its host thread sleeps up to n us (an interrupt or event for it ends that
    // sooner), so a thread spinning gives its time back and macOS may run the lighter ones on efficiency cores. 0: off.
    u64 microsleep_ticks{};
    std::array<u64, THREADS> microsleep_armed_at{}, microsleeps{};
    // Before a thread's turn: armed where a millisecond has passed since. After a turn that ran: slept where it ended at the
    // hint. (Six-core mode's loops: the workers', and thread 0's on the machine's own thread.)
    void microsleep_arm(u32 t);
    void microsleep_after(u32 t);
    // XBOX360_NO_KICKS=1: a running thread takes an interrupt at its chunk's end, not kicked.
    bool kicks_off{};
    // Rule 5 (X360_PPC_JIT_DESIGN.md): free running at EL1 (the default; XBOX360_LOCAL_DEC=0 not),
    // each thread keeps its own decrementer by the live time base, checks it at its chunks' starts,
    // sleeps until its expiry on its own vCPU's timer and, running, has that timer take its chain's
    // budget at the expiry (PPC::core::dec_live); the timeline no longer ticks them (xbox360.cpp,
    // run_free). dec_counter: the host counter at a thread's decrementer deadline (~0: none).
    bool dec_local{};
    u64 dec_counter(PPC::core &c);
    // The vertical blank's interrupt is its hardware thread's own, free running: the one it is routed to (the Xenos bridge's
    // +0x104004C; 2 by the kernel) waits for the display's next event (GPU::core::display_due, which all share) as for its own
    // decrementer, by its own timer, running or asleep, and sends it. No other host thread has to get a core first for that, which
    // took 17 ms on a Steam Deck at times. Where it is at the host's side as the time comes, it sends the blank as it is back: it
    // could not take the interrupt before. What else goes by the blanks is worked out from the time itself (field_at). The clock's
    // thread sends them where no thread can: none routed, or that one stopped or suspended, which the interrupt wakes. Overdue by
    // BLANK_OVERDUE it sends one too, and says so once: a fault to find. XBOX360_BLANK_BY_CPU=0: the clock's thread alone, as before.
    static constexpr u64 BLANK_OVERDUE = 100 * CLOCK_PERIOD; // machine cycles: 100 ms
    void note_blank_taken(u64 at); // (the display's lock held)
    // (For the log: how much of that stretch of machine time the thread spent on a core of the host.)
    void on_host_core(char *text, size_t size, u32 t, u64 from, u64 to);
    std::atomic<u32> blank_thread{~0u}; // as the last display interrupt was routed; ~0: nowhere
    std::atomic<u32> display_sending{}; // a thread is sending the display's events
    std::atomic<u64> blanks_by_cpu{}, blanks_by_clock{};
    u64 blanks_looked_at{};
    [[nodiscard]] bool takes_blanks(u32 t) const;
    // When the clock's thread sends the display's next event.
    [[nodiscard]] u64 clocks_display_due() const {
        const u32 t = blank_thread.load(std::memory_order_relaxed);
        const bool its_own = takes_blanks(t) && !threads[t].stopped && !std::atomic_ref<bool>(const_cast<bool &>(threads[t].suspended)).load(std::memory_order_acquire);
        return xenos_gpu.display_due.load(std::memory_order_relaxed) + (its_own ? BLANK_OVERDUE : 0);
    }
    [[nodiscard]] u64 timeline_bound() const; // the machine time the display's events may be sent up to now
    u64 own_due(u32 t); // the host counter at a thread's next own event: its decrementer's, and the display's where it takes that
    void own_events(PPC::core &c);
    struct own_span { u32 what; u64 from, to; };
    std::array<u64, 8> own_looked{}, own_gpu_wait{}; // (XBOX360_VBLANK_LOG: machine times, each thread's own)
    std::array<own_span, 8> own_call{};
    void arm_dec(PPC::core &c, bool fired = false);
    // The decrementer deadline (time base) each thread's timer is armed for: arming writes the
    // virtual timer's registers, which the hypervisor traps, so only when it changes (~0: none).
    std::array<u64, HOST_THREADS> dec_armed{};
    // The host counter each thread's vCPU timer is armed for (0: not armed): a wait arms it only
    // where its deadline differs, and leaves it armed when woken before it (a later expiry while the
    // thread runs only wakes it); disarmed when free running stops.
    std::array<u64, HOST_THREADS> timer_at{};
    // Three host cores, the default (XBOX360_HOST_CORES=6: a host thread each): the six guest threads on three host
    // threads, a Xenon core's two on each (the
    // machine's thread: 0 and 1; worker 1: 2 and 3; worker 2: 4 and 5; workers 3-5 only compile), in
    // place of a host thread each (6, the default). A core's host thread gives each of its threads a
    // turn in turn; the one runnable alone runs until something ends its chunk (a kick, its timer, a
    // park), both runnable each chunk ends at the slice (XBOX360_CORE_SLICE_US; 25 us on macOS, else 100); a park, the kernel's
    // idle or a stop hands the core to the other at once; neither runnable, it sleeps until either's
    // bell, decrementer or park's end. One vCPU timer for the core: the earliest of its threads'
    // decrementers, a slice's end and a park's limit (core_arm). Real time at EL1, with the device
    // thread's timeline; else six as before.
    bool core_mode{};
    static constexpr u32 CORES = THREADS / 2;
    u64 core_slice_ticks{};
    // Bit n: core n's second thread on a host thread of its own, worker CORES + n (XBOX360_HOST_CORES=4: core 0's), its first
    // alone on the core's. Rise of the Tomb Raider's picture hangs on thread 0 (28 ms of it), thread 1's work (13 ms) beside it.
    u32 core_split{};
    std::array<u64, THREADS> core_timer_at{}, core_slice_end{};
    // Queued work (the machine's shared jobs, the JIT's compiles) taken by a host thread that runs guest threads, where they had
    // nothing to run: it is deaf to their bells for as long. Per worker: how many, their host ticks, the longest since the last
    // report (the Steam Deck's Fable II stood 150-283 ms in one compile on a hardware thread's own host, 2026-12-25).
    std::array<std::atomic<u64>, THREADS> host_work_count{}, host_work_ticks{}, host_work_longest{};
    // `compiles`: the JIT's too (not free running on six hosts with a compile thread, which takes them all).
    bool host_work_one(u32 worker, bool compiles = true);
    // Three cores: each core's host ticks in its threads' turns (core_loop: the checks before a run, the run, what follows it) and
    // how many turns ran; less the threads' own running time (perf_run_ticks), what taking turns costs. Counted only
    // with the real-time report (XBOX360_RT_STATS), as the census below.
    std::array<std::atomic<u64>, CORES> core_turn_ticks{}, core_turns{};
    // A census (three cores): each thread's host ticks running guest code by the chip's priority hint in force as its
    // turn ended (PPC::core::smt_priority: [0] low, [1] medium, [2] high), and of those the ticks of turns whose sibling
    // had work: what turns weighted by priority would have to share out. In the real-time report.
    std::array<std::array<std::atomic<u64>, 3>, THREADS> smt_ticks{}, smt_wait_ticks{};
    std::array<std::array<u64, 3>, THREADS> rt_stats_smt{}, rt_stats_smt_wait{};
    [[nodiscard]] bool shares_core(u32 t) const { return core_mode && t < THREADS && !(core_split >> (t / 2) & 1); }
    // Whether worker w runs guest threads, and which: from `a` to `b`, one or two.
    [[nodiscard]] bool runs_core(u32 w) const { return w < CORES || (w < THREADS && (core_split >> (w - CORES) & 1)); }
    struct turns { u32 a, b; };
    [[nodiscard]] turns turns_of(u32 w) const {
        const u32 n = w < CORES ? w : w - CORES, a = 2 * n + (w < CORES ? 0 : 1);
        return {a, core_split >> n & 1 ? a : a + 1};
    }
    // Whether each thread ran at its last turn (its sibling's chunks end at the slice while it does).
    std::array<bool, THREADS> core_runnable{};
    // Whether each thread's last turn ended at a spin hint (PPC::core::spin_yield): its sibling's hint does not hand the
    // core back to it.
    std::array<bool, THREADS> core_spun{};
    // The host thread a guest thread's bell wakes and kicks.
    u32 worker_of(u32 t) const { return !core_mode || t >= THREADS ? t : (t & 1) && !shares_core(t) ? CORES + t / 2 : t / 2; }
    // The calling host thread's core (-1: none), while it runs a core's loop.
    static inline thread_local int tls_core = -1;
    // Core w's threads until free running stops or, on the machine's thread (w 0), the frame's end.
    void core_loop(u32 w, u64 end);
    // Core w's host thread asleep until either thread's bell, decrementer or park's limit, or until.
    void core_wait(u32 w, u64 until);
    void core_hold(u32 w);
    // Core w's timer: its threads' decrementers, the slice's end, the parks' limits; the calling
    // host thread must be core w's.
    void core_arm(u32 w, bool fired);
    // Rule 5, a thread's own interrupts its own: the interrupt controller's version for the thread
    // when it last looked under the machine's lock, and whether nothing was deliverable to it then.
    // Written only by that thread; while its version stands, it looks again without the lock.
    std::array<u32, THREADS> iic_seen{};
    std::array<bool, THREADS> iic_none{};
    // XBOX360_LOCK_EVERY_TURN=1: every turn under the lock, as before.
    bool lock_every_turn{};
    // XBOX360_JITTER=permille[,max us[,seed]]: free running's pauses, to bring out races. Before a
    // turn of a guest thread or the device thread, that many in a thousand spin a random time up to
    // max us (default 2000). Each host thread its own random state (seed + its index).
    u32 jitter_permille{};
    u64 jitter_max_ticks{};
    std::array<u64, HOST_THREADS> jitter_state{};
    std::array<u64, HOST_THREADS> jitter_pauses{};
    void jitter(u32 t);
    // XBOX360_IIC_MACHINE_LOCK=1: the interrupt controller's registers under the machine's lock too.
    bool iic_machine_locked{test_env("XBOX360_IIC_MACHINE_LOCK") != nullptr};
    bool arm_running{};
    std::atomic<u64> free_kicks{0};
    // Free running, the threads' writes of the interrupt controller's IPI register and their host time.
    std::atomic<u64> ipi_writes{0}, ipi_ticks{0};
    // For a frontend's metrics, read from its own thread: each thread's host time running its chunks
    // (host counter ticks; free running), the scan-out surface's changes (a guest's flips), and how
    // far machine time was behind the clock at the latest frame's end (machine cycles).
    std::array<std::atomic<u64>, THREADS> perf_run_ticks{};
    // ... and each thread's cycles emulated (core::cycles, after each chunk): a frontend's MHz is
    // its change over the host clock's.
    std::array<std::atomic<u64>, THREADS> perf_cycles{};
    // Free running's start: each thread's cycles emulated then (core::cycles: the CI's charges,
    // native code's count, devices' costs) and the host clock, for the report's rates.
    std::array<u64, THREADS> free_cycles_from{};
    u64 free_counter_from{};
    // The cycle tally (PPC::jit::cycle_tally): since when each thread has had nothing to run
    // (parked, suspended: asleep for an event), 0 while it runs. That time counts in its cycles at
    // the wall clock's rate, as the Xenon's thread would have spent it.
    std::array<u64, THREADS> tally_idle_since{};
    // The cycle tally: each thread's cycles emulated at the real-time stats' last look
    // (XBOX360_RT_STATS: its GHz over each stretch, against the Xenon's 3.2).
    std::array<u64, THREADS> rt_stats_cycles{};
    // ... and each thread's host time running guest code (perf_run_ticks), each core's with both its
    // threads running (smt_both), and each thread's capacity (get_perf's), for the SMT line.
    std::array<u64, THREADS> rt_stats_run{}, rt_stats_capacity{};
    std::array<u64, THREADS / 2> rt_stats_both{};
    // ... a thread's cycles emulated as of host counter `now`, its time idle so far counted in.
    u64 rt_tally(u32 t, u64 now);
    // A core's two threads share its pipeline: each issues on alternate cycles while both run, so
    // a thread whose sibling runs too has half the core, 1.6 GHz. Free running with the tally, each
    // core's host time with both its threads running (host counter ticks), for the threads'
    // capacity (perf_report): free_turn marks a thread running at the turn it runs and idle at the
    // first it finds nothing, under the core's lock; a frontend reads it under the same lock.
    struct smt_core {
        std::mutex lock;
        std::array<bool, 2> running{};
        u64 both_since{}, both_ticks{};
    };
    std::array<smt_core, THREADS / 2> smt{};
    std::array<bool, THREADS> smt_running{}; // each thread's own copy (its host thread's), to mark changes only
    void smt_mark(u32 t, bool running, u64 now);
    u64 smt_both(u32 core_index, u64 now);
    bool get_perf(perf_report &out) override;
    // A memory dump's: a page the TLB does not hold, through the hypervisor's own miss handler.
    bool probe_page(const PPC::core &with, u64 ea, u64 &real, u32 &shift);
    std::atomic<u64> perf_flips{0}, perf_late_cycles{0};
    // Why the machine stopped (a thread's stop, once the frame it stopped in has reported it), or null while it runs. The
    // front end's, from any of its threads.
    const char *stopped_why();
    u32 perf_scan_address{};
    // The frame-time ring perf_report carries (scan_out writes it, get_perf reads it from the
    // frontend's thread): each new picture's machine time since the last, as float bits; the frame
    // count and front-buffer resolves at the last one.
    std::array<std::atomic<u32>, perf_report::FRAME_RING> shown_ms{};
    std::atomic<u64> shown_seq{0};
    u64 shown_at_frame{}, shown_front_resolves{};
    bool shown_started{};
    std::array<bool, THREADS> free_parked{};
    // The yield sleep (native_call::delay_yield, XBOX360_YIELD_US): the host ticks a repeated zero-length
    // delay waits (0: off, the patch not applied), each thread's last zero-length delay, and what slept.
    u64 yield_ticks{};
    u64 yield_now_ticks{}; // (native_call::yield_now, XBOX360_YIELD_NOW_US)
    bool yield_now_by_default{}; // its wait is the host's default, not asked for: with three host threads only
    bool yield_by_default{};     // the same of yield_ticks (a zero-length delay's wait, XBOX360_YIELD_US)
    // The poll park (XBOX360_POLL_PARK, on unless 0; real time, six host threads): a loop that yields (a
    // zero-length KeDelayExecutionThread), then loads a word, compares it and branches back (Mirror's
    // Edge's main thread waiting on its workers' job count) is found by its yield, the back chain's return
    // addresses (poll_find), and gets a host call over its load (poll_call). There, straight after this
    // thread's yield, a loop that would go round again parks its thread until a store-conditional to that
    // word (PPC::store_wake: poll_store_wake), any event (note_event), a change of the word (looked at every
    // poll_check host ticks: a plain store) or poll_most ticks; its time credited as a park's is. Only
    // the word's own stores end it: not a park on every yield (that was tried, and the yields of loops
    // waiting on other things slowed Mirror's Edge to a picture a second).
    struct poll_site {
        u64 ea{};
        u32 displaced{}, compare{}, branch{};
        bool pure{}; // nothing called in the loop but the yield's call
        // Its parks: their count, host ticks, and how they ended (a store-conditional to the word, the word
        // changed, an event, the limit). From its threads' own host threads (counts, not exact).
        std::atomic<u64> parks{0}, ticks{0}, by_store{0}, by_change{0}, by_event{0}, by_limit{0}, longest{0};
    };
    bool poll_park{};
    // The option ("xbox360_poll_park": 1 on, the default; 0 off) and whether this machine may park at all
    // (real time, six host threads, XBOX360_POLL_PARK not 0): poll_park is both. apply_poll_park sets it
    // and wires the store-conditional wake (PPC::store_wake) where it is on.
    i32 poll_park_option{1};
    bool poll_park_allowed{};
    void apply_poll_park();
    u64 poll_check{}, poll_most{}, poll_recent{};
    std::array<poll_site, 256> poll_sites{};
    std::atomic<u32> poll_count{0};
    std::mutex poll_lock;
    std::vector<u64> poll_looked; // return addresses already looked at (under poll_lock)
    std::atomic<u32> poll_parked{0};
    std::array<std::atomic<u64>, THREADS> poll_watch{};
    std::array<u64, THREADS> poll_yield_at{}, poll_yield_sp{}, poll_parks{}, poll_park_ticks{}, poll_changed{}, poll_timeouts{};
    std::array<u64, THREADS> poll_parks_seen{}, poll_park_ticks_seen{};
    std::atomic<u64> poll_store_wakes{0};
    // Three cores (core_mode): a poll park is a park (park_until, its next look at the word), its word's RAM offset, width and
    // value at the park, its site and its limit; free_turn ends it where the word changed, an event came or the limit passed.
    std::array<u64, THREADS> poll_physical{}, poll_initial{}, poll_limit{};
    std::array<u32, THREADS> poll_bytes{}, poll_site_of{};
    // The word's bytes now (big-endian, as the load reads them).
    u64 poll_word(u32 t) const;
    void poll_store_wake(u64 ea);
    void poll_find(PPC::core &c);
    bool yield_has_taker(const PPC::core &c); // the kernel has another thread for this hardware thread's processor now
    bool poll_call(PPC::core &c, u32 site, u64 &cycles);
    bool halt_report{}; // the halt report patch (native_call::halt_all): real time only
    std::array<u64, THREADS> yield_last{}, yield_sleeps{}, yield_sleep_ticks{};
    std::array<u32, THREADS> yield_run{}; // NtYieldExecution's, one after another with less than a millisecond between (yield_now)
    // Zero-length delays one after another likewise, with three host threads (delay_yield), and poll_parks as the last one
    // found it: a loop the poll park takes is left to it.
    std::array<u32, THREADS> delay_run{};
    std::array<u64, THREADS> delay_polls{}, delay_began{}; // and when the row began
    std::array<bool, THREADS> delay_parked{};              // the last one parked: the next may come a park's length later
    u64 delay_spin{};                                      // host ticks a row spins before its first park (XBOX360_YIELD_SPIN_US)
    // A bit each: the threads a yield parked for XBOX360_YIELD_NOW_US with three host threads (park_until its end; passed
    // by in free_turn until then, its decrementer or an interrupt for it; no event ends it).
    std::atomic<u32> yield_parked{0};
    bool yield_lax{}; // a core's wait that ends with such a park may end late (core_wait; XBOX360_YIELD_LAX=0: precise)
    bool park_lax{};  // and one that ends with any other park's look or limit (XBOX360_PARK_LAX=0: precise)
    // For the profile's report (XBOX360_GUEST_PROFILE): each guest thread's yields, zero-length delays, sleeps and parks as the
    // profile began.
    std::array<u64, THREADS> yield_now_calls{}, delay_zero_calls{};
    std::array<std::array<u64, 11>, THREADS> profile_waits{};
    std::array<u64, 11> waits_of(u32 t) const {
        return {yield_now_calls[t], delay_zero_calls[t], yield_sleeps[t], yield_sleep_ticks[t], park_sleeps[t], park_ticks[t],
                poll_parks[t], poll_park_ticks[t], wait_parks[t], wait_ticks[t], microsleeps[t]};
    }
    // XBOX360_SPIN_CENSUS=1 (a diagnostic, six host threads): every spin hint met in native code ends the chunk and is counted
    // by its address over the profile's frames, with no sleep. It slows what spins: for finding the loops, not for timing.
    bool spin_census{};
    std::array<std::unordered_map<u64, u64>, THREADS> spin_hits;
    // Parked threads (native_call::gpu_wait_park): a thread waiting on an event parks until any event
    // (note_event) or park_most host ticks (XBOX360_PARK_US; 0: no parks, the waits not patched).
    // park_events counts the events; parked, the threads parked now (a bit each); park_seen, the
    // count each thread last looked at: a park returns at once where an event came since.
    u64 park_most{};
    std::atomic<u64> park_events{0};
    // park_events by source (the parked line's): the GPU's memory writes, ends of interrupt, interrupts raised.
    std::array<std::atomic<u64>, 3> park_event_sources{};
    std::atomic<u32> parked{0};
    std::array<u64, THREADS> park_seen{}, park_sleeps{}, park_quick{}, park_timeouts{}, park_ticks{};
    // Three cores (core_mode): a park leaves the chain and the thread's turns pass it by until an
    // event or this host counter (0: not parked), from park_began, its core's host thread running the
    // other thread meanwhile.
    std::array<u64, THREADS> park_until{}, park_began{};
    // Waiting loops (xbox360_wait_loop.h; free running, on unless XBOX360_WAIT_LOOPS=0): a thread in a loop it can only wait in
    // parks (park_until, as a poll park in core_mode; in both modes here) until a byte the loop read or stored differs, an
    // interrupt is there for it, or poll_most passes; it then runs on from where it stood. Looked for (wait_begin) where the
    // thread's interrupts keep landing on the same few addresses (wait_round, once a millisecond, on the timeline's thread:
    // nothing in native code, nothing for a thread at work), and soon after each such park, since most of those only had the
    // kernel's clock interrupt to take: a few looks (wait_tries), each twice as long after the last (wait_delay), the first
    // ones finding the thread still in the interrupt's handler. The bytes are read again every poll_check; the GPU's writes to
    // memory wake it at once, and a store-conditional to one of its doublewords (wait_lines, then wait_keys) ends the park
    // whatever the bytes hold then (wait_touched): a lock let go and taken again in between is one the loop would have seen.
    bool wait_loops_on{};
    std::array<wait_loop, THREADS> wait_loops{};
    std::atomic<u32> wait_parked{0}; // a bit each: the threads parked in one
    std::array<std::atomic<u64>, THREADS> wait_lines{};
    std::array<std::atomic<u8>, THREADS> wait_ask{};
    std::array<u64, THREADS> wait_look_at{}, wait_pc{}, wait_delay{};
    std::array<u8, THREADS> wait_tries{};
    std::array<bool, THREADS> wait_from_ask{};
    std::atomic<u32> wait_touched{0};
    std::array<std::array<std::atomic<u32>, wait_loop::MOST_WORDS>, THREADS> wait_keys{}; // each word's doubleword in RAM
    std::array<std::atomic<u32>, THREADS> wait_key_count{};
    // The loop's own park (WAIT_CALL_BASE + n over wait_loop::site, put there once a look has found the loop): from then on
    // the loop itself asks, each round, whether its thread only waits (wait_call), so one woken for an interrupt parks again
    // at its first round after the handler, with no timed looks. A look that finds none keeps that thread's calls quiet for
    // 25 us, twice as long each time (1.6 ms at most). A call whose last 65,536 meetings parked its threads under 2 us each
    // on average is taken out again and its address left alone: a loop that mostly works (the kernel's spin locks, met at
    // every acquire: 12 million times a run of Rise of the Tomb Raider for 1.7 s parked), which the call would only cost.
    struct wait_site {
        u64 ea{};
        u32 physical{}, displaced{};
        std::atomic<u32> steps{0}; // the longest round found through it
        std::atomic<u64> hits{0}, parks{0}, ticks{0}, ticks_then{0}; // (ticks: the host counter's, parked through it)
        std::atomic<bool> retired{false};
    };
    std::array<wait_site, WAIT_SITES> wait_sites{};
    std::atomic<u32> wait_site_count{0};
    std::array<u64, THREADS> wait_quiet_until{};
    std::array<u8, THREADS> wait_quiet_shift{};
    std::array<u32, THREADS> wait_at_site{}; // its last park's loop has its own call (its number + 1): no timed looks after it
    std::array<std::atomic<u64>, THREADS> wait_parked_at{};
    // The look and, where the thread only waits, the park's fields (free_turn then passes it by).
    bool wait_park(PPC::core &c, u64 now, u32 most);
    u32 wait_site_install(const wait_loop &w); // (its number + 1; 0: none)
    void wait_site_retire(u32 n);
    bool wait_call(PPC::core &c, u32 n, u64 &cycles);
    // The thread's looks from now: `tries` of them, the first after `us`.
    void wait_look_soon(u32 t, u64 now, u32 tries, u32 us) {
        wait_tries[t] = static_cast<u8>(tries);
        wait_delay[t] = host_clock.counter_hz * us / 1'000'000;
        wait_look_at[t] = now + wait_delay[t];
    }
    // Thread t's park, if it has one, dropped (the thread stopped or suspended meanwhile: it starts afresh).
    void park_drop(u32 t);
    // wait_round's: the last addresses interrupted at, the interrupts counted, and the addresses found to be no such loop's, left
    // alone till a time that doubles.
    struct wait_sample {
        std::array<u64, 8> pcs{};
        u32 next{};
        u64 taken{};
    };
    std::array<wait_sample, THREADS> wait_samples{};
    struct wait_not {
        std::atomic<u64> pc{0}, until{0};
        std::atomic<u32> shift{0};
    };
    std::array<std::array<wait_not, 32>, THREADS> wait_nots{};
    std::array<std::atomic<u64>, THREADS> wait_asked_for{};
    u64 wait_round_at{};
    // By loop (its lowest address in the title, or in the kernel where it has none there): its parks, host ticks, the longest,
    // and how they ended (a byte that differs, an interrupt, the limit, anything else). Under wait_lock.
    struct wait_count {
        u64 parks{}, ticks{}, longest{}, changed{}, interrupted{}, limit{}, other{};
    };
    std::mutex wait_lock;
    std::map<u64, wait_count> wait_counts;
    std::map<u32, u64> wait_refusals; // looks that found none, by the instruction's word (0: it did not come round)
    std::array<u64, THREADS> wait_parks{}, wait_ticks{}, wait_looks{};
    void wait_round();
    bool wait_begin(PPC::core &c);
    [[nodiscard]] bool wait_holds(u32 t) const;
    void wait_gpu_wrote();
    void wait_report() const;
    // When a thread with nothing to run looks again by itself (0: only when rung): its park's next look, and the idle loop's.
    [[nodiscard]] u64 look_again_at(u32 t) const {
        if (threads[t].stopped || __atomic_load_n(&threads[t].suspended, __ATOMIC_ACQUIRE)) return 0;
        const u64 idle = free_parked[t] && idle_poll_ticks ? host_clock.counter() + idle_poll_ticks : 0;
        return idle && park_until[t] ? std::min(idle, park_until[t]) : std::max(idle, park_until[t]);
    }
    // Host ticks a thread slept inside its current run (parks, yield sleeps): not counted as running
    // (perf_run_ticks), and credited as cycles at the wall clock's rate, as a turn's idle park is.
    std::array<u64, THREADS> slept_in_run{};
    std::atomic<u32> park_sites{0};
    // The spin barriers' clearing stores (BARRIER_CALL_BASE): the word each displaced, its loop's load, compare and length;
    // how often one let the thread's sibling out of its loop, had none there, waited for it (since barrier_since), and in vain.
    // XBOX360_BARRIERS=0: left as they are.
    struct spin_barrier { u32 store{}, load{}, compare{}, loop{}; };
    std::array<spin_barrier, 8> barriers{};
    std::atomic<u32> barrier_count{0};
    std::mutex barrier_lock;
    std::atomic<u64> barriers_met{0}, barriers_alone{0}, barriers_waited{0}, barriers_late{0};
    std::array<u64, THREADS> barrier_since{};
    std::array<u32, THREADS> barrier_turns{}; // its turns waited
    // Any event a parked thread may be waiting on: an interrupt raised, an end of interrupt, a GPU
    // write the CPU can see. Rings every parked thread. From any thread.
    void note_event();
    // Thread t's park (gpu_wait_park): the cycles its sleep is credited (3.2 GHz of the wall clock's).
    u64 park(u32 t);
    // A sleep inside a run, `ticks` long: kept out of the run's busy time; its cycles at 3.2 GHz.
    u64 slept(u32 t, u64 ticks);
    // The CI's first look at a physical page's code (PPC::CI::machine::code_page_first): the title's fixes to
    // its code go in, and the waits found by pattern there get their parks.
    void scan_code_page(u32 page);
    bool free_ready() const;
    u64 live_time_base(PPC::core &c);
    void run_free(u64 budget);
    // Free running in real time with the clock on a thread of its own: it runs on past the frame's end (free_end) while
    // thread 0's host thread ends that frame and starts the next, at most CLOCK_PAST of machine time (a frontend that has
    // stopped without a pause), so nothing that thread waits for (the GPU's copies) holds the machine's time, its
    // vertical blanks or its audio. A pause (free_hold) stops it. The frames stay the display's: each ends a period after
    // the last (frame_at), however late its work is done. XBOX360_CLOCK_STOPS=1: the clock stops at each frame's end.
    // The limit counts from where thread 0's host left run_free (frame_left: the machine's time by the host's clock then),
    // and only while it is out of it (frame_running): held inside a frame, by the renderer's work or a first start's
    // compiles, for a second and more, it had the clock stop a quarter of a second in and the vertical blanks and the
    // audio's milliseconds behind it come in a burst when the frame ended (a first scene with no shader cache: blanks
    // 839 and 1,053 ms late).
    static constexpr u64 CLOCK_PAST = 3'200'000'000ull / 4;
    bool clock_runs_on{};
    std::atomic<bool> frame_running{};
    std::atomic<u64> frame_left{};
    u64 frame_at{}, run_to{};
    // One chunk of thread c on this host thread: false where it is stopped, suspended or parked.
    bool free_turn(PPC::core &c);
    // Thread t's host thread sleeps until its bell rings (or the host counter reaches `until`, if
    // not 0); a worker also wakes for queued compiles.
    void free_wait(u32 t, u64 until);
    void late_interrupts();
    // For XBOX360_LATE_IRQ: each thread's last ring (host counter << 1 | asleep then), when it last
    // went to sleep, and its WFI exits.
    std::array<std::atomic<u64>, THREADS> late_wake{}, late_slept{}, late_wfi{};
    // XBOX360_IRQ_LATENCY=1: from an interrupt raised at a thread (interrupt_wakes: host counter <<
    // 1 | asleep then) to the thread taking it, in buckets (under 5, 10, 25, 50, 100, 250, 1000 us,
    // more), awake then asleep; printed with the profile.
    bool irq_latency{};
    std::array<std::atomic<u64>, THREADS> irq_raised{};
    std::array<std::atomic<u64>, 16> irq_hist{};
    std::array<u64, 16> irq_hist_printed{};
    // Interrupts each thread took, by kind: the external vectors (vector / 4, 0-31) and the decrementer
    // (32); a second of each printed with the profile.
    std::array<std::array<std::atomic<u64>, 33>, THREADS> irq_taken{};
    std::array<std::array<u64, 33>, THREADS> irq_taken_printed{};
    void free_wake(u32 t);
    void free_stop();
    void free_collect();
    struct worker_pool {
        std::vector<std::thread> workers;
        std::atomic<u32> generation{0}, remaining{0};
        // Bumped for each quantum and each queued job: what an idle std::thread worker waits on.
        std::atomic<u32> kick{0};
        std::array<bool, 6> runs{};
        u64 slice{};
        bool quit{}, started{};
        std::atomic<u32> next_wake{};
    } pool;
    void stop_workers();
    int worker_loop(unsigned index);
    // The device thread (DEVICE): started with the workers where the host has a vCPU for it
    // (g_cpu_workers.available) and XBOX360_DEVICE_THREAD is not 0; it works only free running.
    bool device_thread{};
    // The helper (HELPER): where the host has a vCPU for it, unless XBOX360_HELPER=0.
    bool helper_thread{};
    int helper_loop();
    // The timeline on the device thread too (XBOX360_DEVICE_TIMELINE, on with it unless 0): the
    // machine's events advanced there, never past the frame's end (free_end, which run_free sets
    // and waits for), and thread 0's host thread runs only thread 0.
    bool device_timeline{};
    std::atomic<u64> free_end{0};
    // A running thread asked to leave its chain: its own interrupts taken where it stands, where the turn it would leave for
    // would do no more (PPC::core's asked_in_place).
    bool asked_in_place(PPC::core &c);
    std::atomic<u64> asked_taken{0};
    bool device_timeline_step(u64 &until);
    int device_loop();
    // Its turn: the GPU's owed steps, the ring's posted write pointer, a held ring's poll. False
    // where the machine stops.
    // `me`: the calling host thread's index (DEVICE, or GPUT where the GPU has its own), for its profile state.
    bool device_turn(u32 me);
    // A held ring's poll on the device thread every this many host counter ticks
    // (XBOX360_DEVICE_POLL_US, default 20), later up to five times that (device_turn); due at device_poll_at.
    u64 device_poll_ticks{}, device_poll_at{}, device_held_at{}, device_held_since{};
    // For the profiler's report: the device thread's runs of the ring, polls and steps.
    std::atomic<u64> device_runs{0}, device_polls{0}, device_steps{0};
    // The workers started (once per run): for quanta, and for the JIT's compiles in either mode.
    bool ensure_workers();
    // A compile was queued: wake a worker that may take it.
    void wake_compiler();
    // Work any idle CPU worker may take (X360_PPC_JIT_DESIGN.md section 6.1): the machine's own
    // (GPU work now: the scan-out's row bands), taken before the JIT's compiles. run_shared hands
    // jobs out, wakes every worker, works on them itself and returns when all are done: the
    // results are the same as on one thread, only sooner.
    struct machine_work {
        std::mutex lock;
        std::vector<std::function<void()>> jobs;
        std::atomic<u32> waiting{0}, unfinished{0};
    } work;
    bool work_one();
    void run_shared(std::vector<std::function<void()>> &&jobs);
    // One job for the pool, not waited for (a parked worker or the machine thread takes it).
    void submit_shared(std::function<void()> &&job);
    // Free running, the frame's picture is drawn by a pool job, not on the machine thread (which
    // keeps the timeline): its job under way, and whether one has been started.
    std::atomic<bool> scan_busy{};
    // Free running with the threads' own decrementers: the host counter at the timeline's next
    // event, for thread 0's timer, so its chunk ends there (its expiry takes the chain's budget) and
    // the timeline keeps real time (0: none yet). Thread 0's own.
    u64 timeline_due{};
    bool scan_started{};
    // The job taken (by whichever thread), and the frames since it was queued with nobody on it.
    std::atomic<bool> scan_taken{};
    u32 scan_waited{};
    void wake_workers();
    bool store_conditional(PPC::core &who, u64 ea, u32 size, u64 expected, u64 value, bool &stored);
    // The machine lock: a ticket lock, so each host thread that waits gets it in turn (a thread
    // that takes and leaves it in a tight loop cannot keep the timeline out), and recursive.
    struct machine_lock {
        std::atomic<u32> next{0}, serving{0};
        std::atomic<const void *> owner{nullptr};
        u32 depth{};
        // XBOX360_LOCK_PROFILE=1: how long each place that takes the lock holds it (the counter's
        // ticks, by the code address where it was taken), printed when free running stops.
        static inline bool profile = test_env("XBOX360_LOCK_PROFILE") != nullptr;
        u64 taken_at{}, taken_pc{};
        struct hold {
            u64 pc, ticks, count;
        };
        static inline hold holds[512]{};
        static u64 ticks() {
            u64 v;
            v = emu_rdtsc();
            return v;
        }
        void note_release() {
            if (!taken_pc) return;
            const u64 held = ticks() - taken_at;
            for (u32 i = static_cast<u32>((taken_pc >> 2) * 0x9E3779B1u) % 512, n = 0; n < 512; ++n, i = (i + 1) % 512) {
                if (holds[i].pc == taken_pc || !holds[i].pc) {
                    holds[i].pc = taken_pc, holds[i].ticks += held, ++holds[i].count;
                    return;
                }
            }
        }
        static const void *me() {
            static thread_local char token;
            return &token;
        }
        void lock() {
            const void *self = me();
            if (owner.load(std::memory_order_relaxed) == self) {
                ++depth;
                return;
            }
            const u32 ticket = next.fetch_add(1, std::memory_order_relaxed);
            while (serving.load(std::memory_order_acquire) != ticket) emu_cpu_relax();
            owner.store(self, std::memory_order_relaxed);
            depth = 1;
        }
        // lock(), with `waiting` called over and over while another thread has it (the timeline's thread: what cannot wait
        // for the lock goes out from there).
        template <typename F> void lock_while(F &&waiting) {
            const void *self = me();
            if (owner.load(std::memory_order_relaxed) == self) {
                ++depth;
                return;
            }
            const u32 ticket = next.fetch_add(1, std::memory_order_relaxed);
            while (serving.load(std::memory_order_acquire) != ticket) {
                waiting();
                emu_cpu_relax();
            }
            owner.store(self, std::memory_order_relaxed);
            depth = 1;
        }
        // The lock where nobody holds it or waits for it: true where taken.
        bool try_lock() {
            const void *self = me();
            if (owner.load(std::memory_order_relaxed) == self) {
                ++depth;
                return true;
            }
            u32 ticket = serving.load(std::memory_order_acquire);
            if (!next.compare_exchange_strong(ticket, ticket + 1, std::memory_order_acquire, std::memory_order_relaxed)) return false;
            owner.store(self, std::memory_order_relaxed);
            depth = 1;
            return true;
        }
        void unlock() {
            if (--depth) return;
            if (profile) note_release();
            owner.store(nullptr, std::memory_order_relaxed);
            serving.fetch_add(1, std::memory_order_release);
        }
    } machine_mutex;
    std::atomic<int> mutex_owner{-1};
    struct machine_guard {
        core &m;
        const bool locked;
        explicit machine_guard(core &machine) : machine_guard(machine, [] {}) {}
        // (`waiting`: machine_lock::lock_while's.)
        template <typename F> machine_guard(core &machine, F &&waiting) : m(machine), locked(machine.threaded) {
            if (locked) {
                m.machine_mutex.lock_while(waiting);
                m.mutex_owner.store(tls_cpu ? static_cast<int>(tls_cpu->regs.pir) : 9, std::memory_order_relaxed);
                if (machine_lock::profile && m.machine_mutex.depth == 1) {
                    u64 pc;
#if defined(__aarch64__)
                    asm volatile("adr %0, ." : "=r"(pc));
#elif defined(__x86_64__)
                    asm volatile("lea 0(%%rip), %0" : "=r"(pc));
#else
                    pc = 0;
#endif
                    m.machine_mutex.taken_pc = pc;
                    m.machine_mutex.taken_at = machine_lock::ticks();
                }
            }
        }
        ~machine_guard() {
            if (locked) {
                if (m.machine_mutex.depth == 1) m.mutex_owner.store(-1, std::memory_order_relaxed);
                m.machine_mutex.unlock();
            }
        }
        machine_guard(const machine_guard &) = delete;
        machine_guard &operator=(const machine_guard &) = delete;
    };
    // Whether each thread has run since power-on (see wake_thread).
    std::array<bool, THREADS> ever_ran{};
    u64 machine_cycles{};

    struct free_deleter { void operator()(u8 *p) const { std::free(p); } };
    // Allocated at the first power-on: a machine that is only constructed holds none.
    // RAM: the host memory layer's backing where it can take it (EL1, or a host with 4 KB pages),
    // so the cached interpreter's windows and the bus see one copy; else an allocation of its own.
    u8 *ram{};
    std::unique_ptr<u8[], free_deleter> ram_owned{};
    bool ram_in_layer{};
    bool take_ram_into_layer();
    // The cached interpreter (component/cpu/ppc/ci): on wherever RAM is in the host memory layer,
    // unless XBOX360_NO_CI=1. XBOX360_CI_VERIFY=1 checks each block's code at every entry.
    PPC::ci::engine ci;
    bool ci_enabled{};
    void setup_ci();
    void take_external(PPC::core &c, bool slice_start);
    // XBOX360_CENSUS=1: every thread counts its instructions by table entry, printed at the stop.
    std::unordered_map<const PPC::op_entry *, u64> census;
    void print_census() const;
    ~core() override;
    std::array<u8, SRAM_SIZE> sram{};
    // The boot ROM as far as it is known, read at ROM_BASE: a whole image (1bl.bin), or the
    // stand-in's few bytes built from the keys. Only the known spans can be read.
    std::vector<u8> rom{};
    struct span_t { u32 begin, end; };
    std::vector<span_t> rom_known{};
    std::vector<u8> rom_image{}, rom_pubkey{};
    // The flash's logical bytes (its spare bytes removed), padded with erased 0xFF bytes.
    std::vector<u8> nand{};
    // The same with their spare bytes, 0x210 a page, where the image had them (else empty).
    std::vector<u8> nand_physical{};
    std::array<u64, FUSE_LINES> fuses{};
    // The fuse block past its lines (FUSE_BASE + 0x2000-0x2FFF, where the 5766 hypervisor writes
    // before burning): no source describes it, so each doubleword written is kept, read back as
    // written, and reported (XBOX360_FUSE_TRACE=1 prints each access with its thread and pc).
    std::unordered_map<u64, u64> fuse_control{};
    bool fuse_access(u64 physical, u32 size, bool writing, u64 &value);
    std::array<u8, 16> key_1bl{};
    bool firmware_ready{};
    // The kernel the flash boots (flash_kernel_build): the one this core supports is 2.0.17559.0;
    // a flash of another stops at power-on, said, rather than hanging somewhere in its boot.
    static constexpr u32 SUPPORTED_KERNEL = 17559;
    u32 kernel_build{};
    SOC::core soc{};
    PCI::core pci{};
    // The devices behind the BARs CB's script sets.
    BAR::block xenos_bridge{BAR::xenos_bridge()};
    BAR::block pci_bridge{BAR::pci_bridge()};
    // The Fast Ethernet controller (1:7.0), its cable unplugged (xbox360_ethernet.h).
    ETHERNET::core ethernet{};
    bool ethernet_access(u32 offset, u32 io, u32 size, bool writing, u64 &value);
    AUDIO::core audio{};
    bool audio_irq{};
    // The audio controller's own lock (rule 5): its position register, which the kernel polls (~660k
    // reads a second at the dashboard), is read without the machine's lock (load_translated); every
    // other entry takes it inside the machine's. A spin: a read is a few loads and stores. Its
    // BAR0's I/O address once a locked access found it (0: not yet), cleared by any PCI
    // configuration write.
    mutable std::atomic<bool> audio_busy{};
    struct audio_guard {
        const core &c;
        explicit audio_guard(const core &k) : c(k) {
            while (c.audio_busy.exchange(true, std::memory_order_acquire))
                while (c.audio_busy.load(std::memory_order_relaxed)) emu_cpu_relax();
        }
        ~audio_guard() { c.audio_busy.store(false, std::memory_order_release); }
    };
    std::atomic<u32> audio_io{};
    // Each engine's +0x4 as the bus gives it (as load_translated returns it), published under the
    // audio lock after every change (store-release) for native code's specialized reads
    // (jit::io_spec: a load-acquire, no lock); at most an audio millisecond behind the engines.
    alignas(8) std::array<u64, 2> audio_pub{};
    void audio_publish();
    // The registers native code may do itself (jit::io_spec; machine::native_io): xbox360_memory.cpp.
    bool native_register(PPC::core &c, u64 ea, u32 size, bool store, PPC::jit::io_spec &s);
    // The XMA decoder's own lock, as the audio controller's: its service (each running context's
    // decoding) and the CPU's accesses to its registers (kicks, stops, the running bits), so a long
    // decode never holds up the audio position's reads.
    mutable std::atomic<bool> xma_busy{};
    struct xma_guard {
        const core &c;
        explicit xma_guard(const core &k) : c(k) {
            while (c.xma_busy.exchange(true, std::memory_order_acquire))
                while (c.xma_busy.load(std::memory_order_relaxed)) emu_cpu_relax();
        }
        ~xma_guard() { c.xma_busy.store(false, std::memory_order_release); }
    };
    // Its BAR0's I/O address, as audio_io: a CPU's access to its registers takes only its own lock, not the machine's
    // (xma_access). A kick decodes there and then: under the machine's lock every other thread's device access stood behind it.
    std::atomic<u32> xma_io{};
    static constexpr u32 XMA_REGISTERS = 0x2a8; // (past them, the locked path)
    // One 32-bit access to a register of the decoder, its lock held: false where it is refused (`why`). `beside`: a kick with
    // frames to decode leaves them pending, set where a job is wanted for them (queue_xma, once the lock is let go).
    bool xma_access(u32 offset, bool writing, u64 &value, char *why, size_t why_size, bool *beside = nullptr);
    std::atomic<bool> xma_queued{};
    void queue_xma();
    void xma_work();
    // Free running, the audio's millisecond (the XMA decoder's service, the audio engines played on)
    // is work of its own, as the original Xbox's APU has a thread of its own: the timeline only
    // notes the machine time it is owed up to and queues one job (submit_shared), which the helper
    // takes (without one, an idle thread). Where none has within 2 ms, the compile thread is asked too,
    // and does it after the compile it is at: never the clock's own thread, which would wait wherever
    // the helper stands (a decoder's lock, a page of memory the host has to find first) and send no
    // vertical blank for as long: 24.9 and 27.6 ms in two such milliseconds on a Steam Deck short of
    // memory. Without a helper, the thread of the timeline does it after its steps, the machine's lock
    // let go. Whoever comes first claims it (audio_work: a later one finds nothing to do).
    std::atomic<u64> audio_owed{};
    std::atomic<bool> audio_queued{};
    std::atomic<u64> audio_queued_at{};
    void audio_service(u64 now);
    enum audio_server : u32 { AUDIO_BY_JOB, AUDIO_BY_COMPILER, AUDIO_BY_TIMELINE, AUDIO_SERVERS };
    void audio_work(audio_server by = AUDIO_BY_JOB);
    std::atomic<bool> audio_asked{}; // the compile thread is asked for the audio's millisecond
    void ask_for_audio();
    std::array<std::atomic<u64>, AUDIO_SERVERS> audio_by{};
    // The longest of them, in host counter ticks: the decoder's lock waited for, the decoding, the audio's lock, the playing.
    std::array<u64, 4> audio_longest{};
    void queue_audio(u64 now);
    // The GPU's own lock (rule 5): its command processor runs a ring's new commands where the CPU
    // writes its write pointer, ~145 us each at the dashboard, and under the machine's lock that
    // kept every other device access and the timeline waiting (a quarter of all time). A CPU's
    // access to its BAR takes this lock only (load_translated, write_translated); the timeline, the
    // scan-out and the locked path take it inside the machine's. Its BAR0's window (base, and the
    // next BAR base above it) once a locked access found it, forgotten at any PCI configuration
    // write. Taken only where the threads run at once, as the machine's.
    machine_lock gpu_mutex;
    struct gpu_guard {
        core &m;
        const bool locked;
        explicit gpu_guard(core &k) : m(k), locked(k.threaded) {
            if (locked) m.gpu_mutex.lock();
        }
        // Taken only where it is free now (`locked` false where not: nothing to release).
        struct try_t {};
        gpu_guard(core &k, try_t) : m(k), locked(k.threaded && k.gpu_mutex.try_lock()) {}
        ~gpu_guard() {
            if (locked) m.gpu_mutex.unlock();
        }
        gpu_guard(const gpu_guard &) = delete;
        gpu_guard &operator=(const gpu_guard &) = delete;
    };
    std::atomic<u32> gpu_io{}, gpu_io_end{};
    // The timeline's GPU steps owed (free running: done after its steps, the machine's lock let go;
    // left owed where another thread holds the GPU's lock, for the timeline's next turn).
    std::atomic<bool> gpu_tick_owed{}, gpu_poll_owed{};
    // The device thread's turns put off because another thread held the GPU's lock (device_turn), and
    // its own note to try again soon.
    std::atomic<u64> device_lock_busy{};
    bool device_retry_soon{};
    bool gpu_steps();
    u64 gpu_steps_deferred{};
    // Suspended threads an interrupt raised without the machine's lock would wake (the GPU's or
    // the interrupt controller's own paths): woken at the timeline's next step, under it.
    std::atomic<u32> deferred_wakes{};
    AUDIO::memory audio_memory();
    // The host's audio, and an engine's frame to it (xbox360_memory.cpp).
    audio_output_ring *audio_ring{};
    void set_audio_ring(audio_output_ring *ring) override { audio_ring = ring; }
    void audio_rings_ready() override { audio_ring = pios.audio.audio_channel.ring; }
    void audio_frame(u32 engine, u32 value);
    bool audio_trace{};
    struct audio_peak {
        i32 peak{};
        u32 frames{}, shown{};
    };
    std::array<audio_peak, 2> audio_stats{};
    // XBOX360_AUDIO_EVENTS=n: the controller's last n events kept (under its lock) and printed where
    // the run stops: the guest's register accesses (but the engines' positions read), the status its
    // playing set, and what the interrupt line did then.
    struct audio_event {
        u64 at{};
        u32 control[2]{}, position[2]{};
        u32 value{}, pending{};
        u8 kind{}, offset{}, thread{}, line{}, priority{};
    };
    std::vector<audio_event> audio_events;
    u64 audio_event_count{};
    // The log stops once engine 0 has waited 100 ms of machine time (a stall's lead-up kept).
    u64 audio_wait_since{};
    bool audio_events_frozen{};
    void audio_note(char kind, u32 offset, u32 value, bool raised);
    // The audio controller's interrupt line, through routing slot 12 (pci_line): true where raised.
    bool audio_interrupt();
    BAR::block xma{BAR::xma()};
    // The XMA decoder's contexts (xbox360_xma.h): kicked running (+0x140, ten words, a bit each),
    // stopped by a lock (+0x240) or clear (+0x280), served each millisecond.
    xma_decoder xmad{};
    GPU::core xenos_gpu{};
    SMC::core smc{};
    SFCX::core sfcx{};
    IIC::core iic{};
    SATA::port sata_dvd{"DVD drive", true}, sata_hdd{"hard disk", false};
    // The two EHCI controllers (PCI 1:4.1 and 1:5.1): CAPLENGTH 0x20 (libxenon's usb_shutdown writes
    // USBCMD and USBINTR at BAR0 +0x20 and +0x28), four and five root ports (the 4532 kernel's own
    // arguments to its EHCI set-up, 0x800BD7DC and 0x800BD820), a microframe of 125 us at 3.2 GHz.
    std::array<::USB::EHCI::core, 2> ehci{::USB::EHCI::core{0x20, 4, CLOCK_PERIOD / 8}, ::USB::EHCI::core{0x20, 5, CLOCK_PERIOD / 8}};
    std::array<bool, 2> ehci_irq{};
    // The two OHCI controllers (PCI 1:4.0 and 1:5.0), the EHCIs' companions: four and five root
    // ports (the kernel's own arguments, 0x800BD84C and 0x800BD884), a frame each millisecond.
    std::array<::USB::OHCI::core, 2> ohci{};
    std::array<bool, 2> ohci_irq{};
    // The USB connectors a controller plugs into, as the catalog names them, and the OHCI root
    // port each is wired to (usb/xbox360_controller.cpp).
    static constexpr std::array<std::string_view, 3> controller_port_ids{"usb.front.1", "usb.front.2", "usb.rear"};
    std::array<XBOX360::USB::controller_port, 3> controller_ports{};
    bool populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) override;
    // The console's settings, from the options (xbox360_settings.h), written at power-on.
    console_settings console_options{};
    void option_changed(const char *key, i32 value) override;
    void apply_console_options();
    bool ohci_access(u32 which, u32 offset, u32 io, u32 size, bool writing, u64 &value);
    // Runs a frame of each operational controller with bus mastering on; raises the interrupts.
    void ohci_frames();
    // The guest patches (xbox360_patches.h, the one list of them), applied each millisecond; a bit
    // per patch applied.
    void apply_guest_patches();
    u64 guest_patched{};
    // XBOX360_HOST_CALLS=0: the patches that put host calls in guest code are not applied (the
    // guest's own code runs them), to measure them against. =verify: each SHA-1 update's result is
    // checked against the same update over its bytes read one at a time through the guest's own
    // load path (slow: to look for a host call reading guest memory wrongly).
    bool host_calls_off{}, host_calls_verify{};
    // hostcall n (xbox360_patches.h's native_call) on thread c, whose PC is past it: the call run
    // natively, the PC set to its return, `cycles` the guest code's (the cycle model); false where
    // there is no call n. Allocates nothing: native code calls it, at EL1 too.
    bool run_host_call(PPC::core &c, u32 n, u64 &cycles);
    // The RAM under the guest bytes [ea, ea + bytes) through the running thread's translation, its
    // first page's run in `first`: false where any of it is not RAM. `avoid`: a RAM range none of it
    // may overlap (none where its size is 0).
    bool ram_span(u64 ea, u64 bytes, access a, std::pair<u64, u64> avoid = {});
    std::atomic<u64> host_sha_updates{}, host_sha_bytes{}, host_sha_transforms{}, host_call_fallbacks{};
    void print_host_calls() const;
    // The display's picture at each frame's end: the scan-out's primary surface (GPU::core::scanout)
    // drawn into the output buffer being composed.
    void scan_out();
    // Resolves kept on the GPU (XBOX360_RESOLVE_READBACK=0): the RAM pages whose newest bytes are the
    // renderer's copy's, not RAM's. Each was revoked from every CPU mapping as it was marked (a
    // window access faults; data_page refuses it, so the interpreter takes it), and the
    // interpreter's translation caches dropped. A CPU's access through bytes_at, and a device's
    // DMA, call settle_kept first, which has the command processor put the kept resolves there
    // into RAM (XENOS::core::release_kept) and unmark them.
    std::array<std::atomic<u64>, RAM_SIZE / 4096 / 64> kept_bits{};
    std::atomic<u32> kept_count{0};
    std::atomic<u64> kept_traps{0};
    // The latest resolves kept, and the latest ranges released or taken back (under kept_lock): one entry each, for page_story().
    struct kept_event {
        u32 begin{}, end{};
        u64 frame{}, serial{};
        bool taken{};
    };
    struct kept_events {
        std::array<kept_event, 4096> ring;
        u64 made{};
        void add(const kept_event &e) { ring[made++ % ring.size()] = e; }
    } keeps, leaves;
    void page_story(u32 physical, char *out, size_t size);
    [[nodiscard]] bool kept_page(u32 physical) const {
        return kept_count.load(std::memory_order_acquire) && physical < RAM_SIZE &&
               ((kept_bits[physical >> 18].load(std::memory_order_acquire) >> ((physical >> 12) & 63)) & 1);
    }
    [[nodiscard]] bool kept_any(u32 physical, u32 bytes) const {
        if (!kept_count.load(std::memory_order_acquire) || !bytes) return false;
        const u32 last = static_cast<u32>(std::min<u64>(u64{physical} + bytes - 1, RAM_SIZE - 1));
        for (u32 page = physical >> 12; page <= last >> 12; ++page)
            if ((kept_bits[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & 1) return true;
        return false;
    }
    // `taken` (on): the pages the CPU had taken back since an earlier resolve kept them.
    void mark_kept(u32 begin, u32 end, bool on, u64 serial = 0, std::vector<u32> *taken = nullptr);
    // By page: the newest kept resolve over it, and (a bit each) whether the CPU took it back from the renderer's copy
    // since. Changed with the pages' bits under the lock, so a page is marked again or taken back, never half of each.
    std::array<std::atomic<u64>, RAM_SIZE / 4096> kept_serials{};
    std::array<u64, RAM_SIZE / 4096 / 64> taken_bits{};
    std::mutex kept_lock;
    // The kept pages of [begin, end) into RAM one at a time, where the GPU has finished them: true where none is left.
    // Pages the GPU is still making are waited for (their own submission, no lock held); a resolve not handed over yet, or
    // one whose conversion was put off, is first asked for (XENOS::core::hand_kept).
    bool take_back(u32 begin, u32 end);
    bool take_back_now(u32 begin, u32 end, u64 &wait_for);
    // The calling guest thread, stopped in an access that waits for the GPU: where an interrupt is there for it, the
    // instruction is abandoned (as by a page fault), the interrupt taken now, and the instruction run again after it. A
    // console's CPU is never held by the GPU so; here its vertical blank and clock would wait with it, two vertical
    // blanks in one wait reaching the game as one. Returns where there is none, or where the access cannot be abandoned.
    void give_way();
    void pass_turn(u32 begin, u64 submission, u64 began);
    // By thread, its own host thread's: the submission it is parked for (0: none), the read's first page and beginning.
    std::array<u64, THREADS> take_wait{}, take_since{}, take_park_ticks{};
    std::array<u32, THREADS> take_of{};
    std::atomic<u64> take_look{0}, turns_passed{0}; // host ticks between two looks at the submission; how many parks
    // The guest threads' waits for the GPU's lock at a register access, by register (its word offset in BAR0, a write's with
    // bit 0 set) and thread: printed where any came to a millisecond.
    struct register_wait {
        u64 count{}, over_1ms{}, ticks{}, worst{};
    };
    std::mutex register_waits_lock;
    std::map<u32, std::array<register_wait, THREADS>> register_waits;
    void note_register_wait(u32 offset, bool write, u64 ticks);
    std::atomic<u64> gave_way{0};
    std::array<lateness, THREADS> pauses{}; // each guest thread's waits in settle_kept_now
    std::array<std::atomic<u64>, THREADS> pause_from{}; // the host counter at the one it is in, 0 in none
    std::atomic<u64> pages_taken_back{0}, takes_refused{0};
    // Asked for pages alone and given up, so the whole copies were released: more than 256 pages; a copy ending inside a page
    // (or a renderer without it); 50 ms over, its resolve not recorded, its conversion not made, or still in flight.
    std::array<std::atomic<u64>, 5> take_refusals{};
    // Accesses that ran on from the last one's pages, and the pages taken ahead for them (take_ahead); the most accesses
    // that reached kept pages in one frame, and which: a game whose CPU goes through whole surfaces shows here.
    std::atomic<u64> takes_run_on{0}, pages_ahead{0}, traps_frame{0};
    std::atomic<u32> traps_now{0}, traps_most{0};
    std::atomic<u64> traps_most_frame{0};
    void take_ahead(u32 first);
    // Before an access to [physical, physical + bytes) that RAM must hold: kept bytes there put in.
    void settle_kept(u32 physical, u32 bytes) {
        if (kept_any(physical, bytes)) [[unlikely]] settle_kept_now(physical, bytes);
    }
    void settle_kept_now(u32 physical, u32 bytes);
    // A frontend that shows the host renderer's composed picture itself (the GUI importing its
    // display slot): the scan-out copies no pixels into the display's buffers.
    std::atomic<bool> frontend_shows_renderer_display{false};
    GPU::core::surface shown_surface{};
    // The scaler's working rows: the source read once, and its rows scaled across (R, G, B).
    std::vector<u32> scan_source;
    std::vector<float> scan_across;
    u32 flipped_from{};
    u64 pc_sample_from{};
    // XBOX360_HV_TRACE=frame: from that frame on, every thread's sc and returns from the hypervisor printed.
    u64 hv_trace_from{};
    u64 hits_from{};
    ::USB::OHCI::memory ohci_memory();
    bool ohci_bus_master(u32 which) const;
    void ohci_interrupt(u32 which);

    u8 post{};
    // The boot chain has handed over (POST 58h): the guest patches wait for it, since CF hashes the
    // base image in RAM (the hypervisor and kernel as CD left them) before it applies an update.
    bool chain_done{};
    u64 frames{};
    // The frontend's frame is the display's (finish_frame): the period the frontend was last told
    // (GPU::core::frame_period; 0 before the first frame). The display's rate option
    // ("xbox360_refresh", apply_refresh).
    u64 frame_period_ran{};
    i32 refresh_choice{};
    void apply_refresh();
    // The DVD's timing ("xbox360_drive_timing"; xbox360_memory.cpp sata_move's hold): 0 instant (moved
    // inside the request), 1 fast (just after it), 2 realistic (its bytes at the drive's rate). A
    // title's own where it needs one (disc_drive_timing, from its default.xex's title ID: insert_disc),
    // else the option's. XBOX360_DVD_MBPS=n: realistic at n MB a second (0 instant), whatever these say.
    i32 drive_timing_option{1};
    i32 title_drive_timing{-1};
    u32 title_disk_us{}; // (title_quirks::disk_us)
    i32 drive_timing_mode{1};
    u32 disc_title_id{};
    // The fixes to its code (titles[], xbox360_titles.cpp).
    std::span<const title_fix> title_fixes;
    std::atomic<u32> title_fixes_made{};
    u64 title_fixes_from{}; // the frame its disc came at
    void take_title_quirks();
    void apply_title_fixes(u32 page);
    // The vertical blanks each picture of a game that never flips takes at least (pictures_ahead, xenos_cp): the frontend's (0: nothing
    // chosen; -1: none, whatever the title), else the title's own (title_quirks::pictures_a_vblank). As the original Xbox's.
    std::atomic<i32> frame_limit{0};
    std::atomic<u32> title_pictures_a_vblank{0};
    [[nodiscard]] u32 held_frame_limit() const {
        const i32 chosen = frame_limit.load(std::memory_order_relaxed);
        return chosen ? static_cast<u32>(std::max(0, chosen)) : title_pictures_a_vblank.load(std::memory_order_relaxed) ? 1 : 0;
    }
    void apply_drive_timing();
    // When a game is told its drawing is done ("GPU timing"): every game's option (0 automatic, 1 simulated, 2 this computer's GPU), and
    // the running game's own in its place (0: none).
    std::atomic<i32> gpu_timing_option{}, gpu_timing_game{};
    void apply_gpu_timing();
    void set_gpu_timing_game(i32 value);
    bool stop_reported{};
    bool io_described{};

    struct { physical_io_device chassis{}, display{}, hard_disk{}, optical_drive{}, audio{}; } pios;
    // The disc's game partition, mapped (xbox360_dvd.cpp).
    simplebuf8 dvd_mapping{};
    // Its reads, those that may wait for the host's disk on a thread of their own (free running; the fixed clock reads at
    // once). One over (disc_came): the drive takes its data at the machine's next step.
    disc_reader_thread disc_reads;
    std::atomic<bool> disc_came{false};
    // The hard disk's reads, writes and flushes on a thread of its own (disk_worker), free running; one over: disk_came.
    disk_worker disk_work;
    std::atomic<bool> disk_came{false};
    void disk_work_came();
    void disc_data_came();
    bool insert_disc(read_file_buf &file, const disc_layout *files = nullptr); // (files: a folder's, in the image's place)
    void eject_disc();
    // A title in a package (an arcade title, a demo) in the disc's place (xbox360_start_title.cpp): no disc in the drive, and
    // the package, which the frontend has put on the hard drive, started once the dashboard has come up. Its path as the
    // system names it, "" for none; how far its start is since power-on, and the dashboard's registers over it.
    bool insert_title(read_file_buf &file);
    std::string start_title_path;
    enum class start_title_step : u8 { waiting, asking_sign_in, sleeping, starting, done } start_title_now{};
    u64 start_title_sp{}, start_title_lr{}, start_title_args[2]{}, start_title_since{};
    bool start_title_call(PPC::core &c, u64 &cycles);
    // The hard disk's image, mapped (xbox360_hdd.cpp), and what the drive is to report.
    simplebuf8 hdd_mapping{};
    bool attach_hard_disk(read_file_buf &file);
    // A QCOW2 hard disk: the frontend's reader (its bytes by offset), each read, write and flush a
    // host call out of the VM; `owner` keeps the image open while the drive holds it.
    disc_reader hdd_rd{};
    std::shared_ptr<void> hdd_owner;
    bool attach_hard_disk_reader(const disc_reader &reader, std::shared_ptr<void> owner, const char *name);
    void detach_hard_disk();
    // The profile signed in at the start (xbox360_content::own_profile), by its offline XUID: 0 for none, and on a drive that has
    // none yet the one that will be made (make_first_profile).
    u64 start_profile();
    bool make_first_profile{};
    std::optional<std::vector<u64>> drive_profiles(); // none: no drive, or not readable
    // Three profiles on the hard drive (xbox360_profiles.cpp): how far that is since power-on, the caller's registers over it.
    enum class make_profiles_step : u8 { waiting, making, signing_in, done } make_profiles_now{};
    u64 make_profiles_sp{}, make_profiles_lr{}, make_profiles_args[2]{}, make_profiles_xuid{};
    bool make_profiles_call(PPC::core &c, u64 &cycles);
    // Bytes put into the running thread's memory by its addresses, as its own stores are; false where a page is not there.
    bool put_guest(PPC::core &c, u64 at, std::span<const u8> bytes);

    // jsm_system
    u32 finish_frame() override;
    u32 finish_scanline() override { return 0; }
    u32 step_master(u32 cycles) override;
    void reset() override;
    void load_BIOS(multi_file_set &files) override;
    void describe_io() override;
    void get_framevars(framevars &out) override;
    void play() override;
    void pause() override;

    // xbox360_memory.cpp
    u64 read(u64 ea, u32 size);
    void write(u64 ea, u32 size, u64 value);
    u32 fetch(u64 ea);

    // xbox360_firmware.cpp
    bool load_firmware(std::span<const u8> nand_file, std::span<const u8> fuse_file, std::span<const u8> key);
    bool boot_stand_in();
    std::vector<XENOS::found_program> own_programs() const;
    // The programs in the flash's executables, and an executable's image as the console loads it (xbox360_firmware.cpp). The key that
    // opens executables (each, if more than one), once found in the console's kernel: in memory alone.
    std::vector<XENOS::found_program> flash_programs() const;
    std::vector<u8> executable_image(std::span<const u8> xex, std::span<const u8> hypervisor, bool &again) const;
    mutable std::mutex executables_lock;
    mutable std::vector<std::array<u8, 16>> executables_keys;
    mutable std::unordered_set<u64> executables_tried; // files the flash's kernel was looked through for
    // The flash's kernel and the places in it to try as a key (its hypervisor's, and the rest's once a search needs them), made
    // at the first search, and the places of the hypervisor in memory as it last was: in memory alone, as the keys.
    mutable std::vector<u8> executables_kernel;
    mutable std::array<std::vector<u32>, 2> executables_places;
    mutable std::vector<u32> executables_running_places;
    mutable u64 executables_running_holds{};
    mutable bool executables_kernel_made{};
    mutable u32 executables_key_misses{};
    void build_rom();

    // Everything that changes translation without an explicit invalidate: IR, DR, HRMOR's used bits
    // and the LPID. A change of it is a different context, not an invalidation.
    u64 regime() const;
    translation translate(u64 ea, access a);
    // The running thread's stack, caller by caller, from a frame (its r1).
    void print_back_chain(u64 frame);
    // XBOX360_THREADS_AT_END=1: every thread of the guest's kernel, what it waits for and its stack.
    void print_guest_threads();
    // XBOX360_TRAP=frame,address[,address...] (a debugging aid): from that frame on, each guest virtual address, once it
    // translates to a non-zero word (looked for at each frame's end, armed again where a load wrote over it), has its word displaced by a host call (TRAP_CALL_BASE + n) that prints the thread's registers and
    // back chain (its first 16 entries), then runs the displaced instruction. For finding who calls a function.
    static constexpr u32 TRAP_CALL_BASE = 0x200000, TRAPS = 8;
    struct trap_site {
        u64 ea{}, physical{};
        u32 displaced{}, hits{};
        bool armed{};
    };
    std::array<trap_site, TRAPS> trap_sites{};
    u32 trap_count{};
    u64 trap_from{}, trap_hit_frame{~0ull};
    void arm_traps();
    void print_stack_code_words(u64 sp);
    u64 mapping_changes{};
    // HID6 as last spread to every core (mapping_changed).
    u64 hid6_seen{};
    u64 stop_at{};
    // Threads in the kernel's idle loop parked (xbox360.cpp, idle_parked), and the time skipped to the
    // next event when every thread is.
    bool idle_parking{true};
    // Free running stopped with its native code (no budget) still built: dropped before the fixed
    // clock next runs.
    bool free_code_left{};
    bool idle_parked(PPC::core &c);
    struct park_count { u64 ran{}, parked{}; };
    std::array<park_count, 6> park_stats{};
    u64 park_stats_every{}, park_skipped{}, park_from{};
    // Real-time timing, the default ("xbox360_timing"; XBOX360_TIMING=fixed for the fixed clock, which
    // is for reproducing and checking: it is the same every run). Machine time is the host's clock,
    // one for one: anchor + (host now - anchor) at 3.2 GHz, never slipping (audio plays at its rate:
    // a host hitch is caught up, not dropped, however long: the display never slips, as a console's
    // doesn't when its CPU is slow; the owner's rule, 2026-12-11). Only the frontend's play after a pause (jsm_system::
    // play: it runs the machine again, after a pause or a menu) starts the clock again from where the
    // machine stood, at the next frame; a gap between frames is not taken for one, however long (a
    // slow frame, a hitch). The instructions run do not move it: each round the threads take their turns
    // as in the fixed clock, then the machine is advanced to the clock's time event by event (each
    // millisecond's devices, each display event, each decrementer); with every thread idle it waits
    // in real time for the next event, as the original Xbox's uncapped timing parks
    // (system/xbox/xbox_timing.cpp). The CPU gets what the host manages. No pacing.
    bool real_time{true};
    DYNAMIC::host_timer host_clock{};
    // floor(x * num / den) and its ceiling, exactly as a 128-bit product divided, with no division: the whole part,
    // then the remainder's share by a 64.64 reciprocal (floor or one below) and one step. The machine's cycles a host
    // counter tick and the ticks a cycle, set with the host clock: the free-running board converts at every turn, and
    // a 128-bit division (a library call) was a sixth of a busy core's time.
    struct exact_ratio {
        u64 whole{}, rem{}, den{1}, k{};
        void set(u64 num, u64 d) {
            den = d ? d : 1;
            whole = num / den;
            rem = num % den;
            k = static_cast<u64>((static_cast<unsigned __int128>(rem) << 64) / den);
        }
        u64 fraction_floor(u64 x) const {
            u64 q = static_cast<u64>((static_cast<unsigned __int128>(x) * k) >> 64);
            if (static_cast<unsigned __int128>(q + 1) * den <= static_cast<unsigned __int128>(x) * rem) ++q;
            return q;
        }
        u64 floor(u64 x) const { return x * whole + fraction_floor(x); }
        u64 ceil(u64 x) const {
            u64 q = fraction_floor(x);
            if (static_cast<unsigned __int128>(q) * den < static_cast<unsigned __int128>(x) * rem) ++q;
            return x * whole + q;
        }
    };
    exact_ratio mc_per_tick, tick_per_mc;
    void host_clock_rates() {
        mc_per_tick.set(3'200'000'000ull, host_clock.counter_hz);
        tick_per_mc.set(host_clock.counter_hz, 3'200'000'000ull);
    }
    void default_host_clock();
    u64 rt_anchor_counter{}, rt_anchor_machine{};
    u64 rt_suspend_counter{}, rt_waits{}, rt_wait_ticks{};
    bool rt_suspended{};
    // The frontend ran the machine again since its last frame (play(), from the frontend's thread):
    // the frames' gap before it was a pause.
    std::atomic<bool> rt_resumed{false};
    // The frontend's pause (pause(), from its thread) holds the whole machine from the frame's end: thread 0
    // and the device thread stop there anyway; threads 1-5, which free running had let run on, run nothing
    // either (their timers disarmed), so none reads the time base on through the pause (it is the host clock's
    // time: read ahead, each thread's held at the most it saw once play put the clock back, the game's time
    // standing still for as long as the pause had been). Begun at pause() itself where the machine is between
    // frames (else at the frame's end); a frame run before play() (the frontend may run one more) runs threads 0
    // and the devices only; the first frame after play() ends it. Not in three-core mode (core_mode, the default).
    std::atomic<bool> pause_asked{false}, free_hold{false};
    std::mutex hold_lock;
    std::atomic<u32> held_threads{0};
    // When it began: the process's clock (pause() comes from the frontend's thread, outside the VM, where the
    // host counter reads without the VM's offset).
    std::chrono::steady_clock::time_point hold_began{};
    u64 hold_frame{};
    void begin_hold();
    void end_hold();
    void hold_here(u32 t);
    void log_time_bases(const char *when);
    // The clock is anchored by the machine's own thread at its first round: the counter read
    // outside the VM (where the board hands the timer over) runs without the VM's offset.
    bool rt_unanchored{true};
    // XBOX360_RT_STATS=N: every N frames, the wall time and machine time since the last line and the
    // share spent waiting idle.
    u64 rt_stats_every{}, rt_stats_counter{}, rt_stats_machine{}, rt_stats_wait{}, rt_stats_flips{}, rt_stats_fronts{}, rt_stats_shown{};
    // XBOX360_HITCH_MS (real time; 100 by default, 0 off): each gap between the game's pictures that long or longer, logged at the
    // end of the frame the next one comes in with the wall clock's time and what the machine did (the first 2000; rt_hitch). A gap
    // runs from switch to switch by the host's clock (note_flip); in a game that makes none, from one frame's end with a resolve
    // into the surface shown to the next's.
    u64 hitch_ns{100'000'000}, hitch_counter{}, hitch_machine{}, hitch_wait{}, hitch_lines{}, hitch_still{};
    std::atomic<u64> switch_at{}, switch_gap{};      // the last switch, and the longest gap between two since rt_hitch took it (ticks)
    u64 hitch_at{}, hitch_switch{}, hitch_fronts{}; // the last picture's time, the last switch and the resolves seen
    bool hitch_by_front{};                          // ... that picture was a resolve
    u64 hitch_render_busy{}, hitch_render_jobs{}, hitch_render_queue{}, hitch_holds{};
    u64 hitch_faults{}, hitch_maps{}; // ... the host MMU's faults, and the pages it mapped at them
    u64 hitch_build{}; // ... and of that, blocks built at their first run on the thread that runs them
    u64 hitch_compile{}; // ... the translator's compile time, all threads' (PPC::ci::engine::compile_ns)
    u64 hitch_scene_run{}; // ... the pictures of 150 draws or more in a row before this one (a scene's; 0: it follows a loading screen)
    u64 hitch_draws{}, hitch_draws_before{}; // ... the draws done as the picture before came, and that picture's own (few: a loading screen)
    u64 hitch_gpu{}, hitch_ring{}, hitch_ring_wait{}; // ... the host GPU's time, the ring's and its waits for the renderer
    std::array<u64, THREADS> hitch_run{}, hitch_cycles{};
    void rt_hitch(u64 now);
    void real_time_start();
    // The waits' limits in host ticks (yield_ticks, park_most, poll_check, poll_most, poll_recent) from
    // their microsecond settings, at the host counter's rate: at reset, and again when the real-time host
    // clock is installed (the VM's counter, 24 MHz, after reset: the ticks had been the process clock's
    // nanoseconds, every limit 41.7 times too long).
    void set_wait_ticks();
    // The machine time the host's clock gives at `counter`, and the host counter of machine time `m`.
    [[nodiscard]] u64 rt_machine_at(u64 counter) const;
    [[nodiscard]] u64 rt_counter_at(u64 m) const;
    // The devices through `step` machine cycles at the end of a round: false where a thread stopped.
    bool advance_machine(u64 step);
    u64 next_event() const;
    // XBOX360_STATE_HASH=period: a hash of every thread's registers each period of machine cycles;
    // XBOX360_SLICE_LOG=from,to: each thread's state at each slice start in that span. For comparing
    // the cached interpreter with the plain one.
    u64 state_period{}, state_next{}, slice_log_from{}, slice_log_to{};
    // XBOX360_GPU_TRACE_FRAMES=from,to: XBOX360_RESOLVE_TRACE's lines only in those frames.
    u64 gpu_trace_from{}, gpu_trace_to{};
    // XBOX360_GPU_TRACE_FRAMES=@file,n: the window starts at the frame after that file appears.
    std::string gpu_trace_trigger;
    u64 gpu_trace_count{};
    // XBOX360_SYNC_RESOLVES=1: the CP waits at every resolve in real time too (XENOS::core::async_resolves).
    bool sync_resolves{};
    u64 sync_resolves_from{};
    // XBOX360_GUEST_PROFILE=from,to[,microseconds]: from frame `from` to `to`, a thread samples every
    // guest thread each interval (100 us): where its worker is (free_where), and, where it runs guest
    // code, the block it entered last (PPC::core::profile_pc). At `to` it prints each thread's
    // states and hottest blocks; XBOX360_GUEST_PROFILE_CODE=folder also gets the code round the
    // hottest (a .bin each, named by its first address, for a disassembler).
    u64 profile_from{}, profile_to{}, profile_us{100};
    // XBOX360_TLB_CENSUS=from,to: the TLB's census (PPC::tlb_census_start) over those frames.
    u64 tlb_census_from{}, tlb_census_to{};
    // XBOX360_GUEST_PROFILE=@file,frames[,us]: the window starts at the frame after that file appears.
    std::string profile_trigger;
    u64 profile_count{};
    std::thread profile_thread;
    // XBOX360_STALL_WATCH=ms (a debugging aid): a host thread of its own that, while no frame ends for that long, prints where
    // every thread stands and the deadlines that end turns and sleeps (stall_report), every 5 s: the frame's thread, which
    // reports a stall otherwise, is the one standing in it.
    std::thread stall_thread;
    std::atomic<bool> stall_running{};
    u64 stall_watch_ms{};
    bool late_least{true};
    void stall_start();
    void stall_stop();
    void stall_report(u64 now);
    long long dec_us(const PPC::core &c) const;
    std::atomic<bool> profile_running{};
    struct profile_counts {
        std::array<u64, 16> states{};
        std::unordered_map<u32, u64> blocks;
    };
    // XBOX360_TIMELINE's samples: what each thread is at (free_where; the game's blocks), the pictures flipped, and the
    // renderer's jobs handed over, recorded and done.
    struct line_sample {
        u64 ns{};
        u8 where[8]{};
        u32 pc[6]{}, flips{}, frame{}, handed{}, recorded{}, done{}, busy_us{};
    };
    std::vector<line_sample> profile_line;
    std::array<profile_counts, HOST_THREADS> profile_samples{};
    // Start and stop on the host (host_call): profile_begin and profile_end are their work there.
    void profile_start();
    void profile_stop();
    void profile_begin();
    void profile_end();
    u64 profile_capture_ticks{}, profile_capture_bytes{};
    std::array<u64, 8> profile_capture_parts{};
    std::array<u64, 3> profile_keys{}; // the texture index's key calls, chunks and ticks at the profile's start
    std::array<u64, 8> profile_tlb_events{};
    std::array<u64, 48> profile_thread_calls{};
    std::array<u64, 3> profile_fold_gate{};
    // GPU register writes from guest code: the counter's ticks waiting for the GPU's lock, and inside.
    std::atomic<u64> gpu_write_wait_ticks{}, gpu_write_ticks{};
    u64 profile_write_wait{}, profile_write{}, profile_renderer_wait{};
    std::array<u64, 3> profile_device{};
    // The CI's and JIT's counters and the memory layer's at the window's start, for its deltas.
    std::array<u64, 13> profile_ci{};
    std::array<u64, 10> profile_layer{};
    std::array<u64, 3> profile_renderer{};
    u64 profile_tlb_precise{}, profile_generations{};
    std::array<u64, 3> profile_hook_calls{}, profile_hook_ticks{};
    std::chrono::steady_clock::time_point profile_began{};
    // XBOX360_TRACE_AT=cycles: XBOX360_TRACE's thread traced from that machine time.
    u64 trace_at{};
    void log_state(const PPC::core &c, const char *what) const;
    bool mmu_trace{};
    // XBOX360_SATA_TRACE: each command, device control write, packet CDB and interrupt of the SATA ports.
    bool sata_trace{};
    // XBOX360_WATCH=physical,length (xbox360_memory.cpp, watch_write).
    u64 watch_physical{}, watch_length{}, watch_printed{};
    // XBOX360_HW_WATCH=physical,bytes[,r|w|rw][,hits][,fFRAME] (EMUSYNE_HW_WATCH builds, where the host
    // gives watchpoints: helpers/host_debug.h): the host CPU's watchpoints on those bytes of RAM (one
    // 4 KB page at most) from that frame on, through every view the host memory layer has of them
    // (PPC::host_mmu::watch), armed on the vCPUs the guest's threads run on (not the device thread's).
    // Each guest pc's first 8 hits print its thread and the doubleword there before the access, its
    // first one its code (a native code site's instruction, else the interpreter's); hits are counted
    // by guest pc, printed at the stop. After `hits` hits (5000) the watch ends, the run back to speed.
    struct hw_watch_state {
        u32 physical{}, bytes{};
        bool read{true}, write{true}, off{};
        u64 budget{5000}, hits{}, unplaced{}, own{}, from_frame{};
        std::atomic<u64> vcpus{}; // the vCPUs guest threads have run on: the ones that arm them
        std::atomic<bool> active{}; // armed (or refused) at the start frame
        std::mutex lock;
        std::map<u64, std::array<u64, 2>> by_pc; // guest pc: reads, writes
    } hw_watch;
    static void hw_watch_hit(void *opaque, unsigned vcpu, u64 pc, u64 address, bool write);
    void hw_watch_report();
    void watch_write(const u8 *p, u64 ea, u32 size, u64 value);
    // A cache of RAM translations in front of translate(): per thread and access kind, 256 4 KB pages
    // direct-mapped. An entry holds while its page, the MSR's translation bits (IR, DR, PR, HV) and
    // the machine's mapping epoch are what they were; any mapping change moves the epoch. Only RAM
    // goes in (a device's registers always take the slow path), and a write only where the page is
    // writable. XBOX360_NO_XLAT_CACHE=1 turns it off, to check it against the plain path.
    struct xlat_entry {
        u64 vpage{~0ull}, msr{}, epoch{};
        u8 *host{};
    };
    static constexpr u32 XLAT_ENTRIES = 256;
    std::array<std::array<std::array<xlat_entry, XLAT_ENTRIES>, 3>, THREADS> xlat{};
    std::atomic<u64> xlat_epoch{1};
    bool xlat_enabled{true};
    static constexpr u64 XLAT_MSR = PPC::MSR_IR | PPC::MSR_DR | PPC::MSR_PR | PPC::MSR_HV;
    u8 *xlat_lookup(u64 ea, u32 size, access a) {
        const xlat_entry &e = xlat[cpu().regs.pir][static_cast<u32>(a)][(ea >> 12) & (XLAT_ENTRIES - 1)];
        if (e.vpage == (ea >> 12) && e.epoch == xlat_epoch.load(std::memory_order_relaxed) && e.msr == (cpu().regs.msr & XLAT_MSR) &&
            (ea & 0xfff) + size <= 0x1000)
            return e.host + (ea & 0xfff);
        return nullptr;
    }
    void xlat_fill(u64 ea, access a, const translation &t);
    // The step of the translation each thread's last data_page gave the CI, and the pages it then asked for whose translation the
    // core's other thread had changed in between (translation_stands).
    std::array<u64, THREADS> map_epoch{};
    std::atomic<u64> translations_overtaken{};
    bool translation_stands(u64 ea, access a, u32 physical);
    // Reports made on every access, said once without the report helper's lookup.
    bool said_real_mode_tlb{};
    // Real mode below 256 MB goes through TLB entries of VSID 0 for the boot loaders, which make them for that (CB and CD),
    // and not once the kernel runs: the segment at address 0 has VSID 0 too, so any page a title maps there would stand for
    // the hypervisor's own memory at that address. The hypervisor itself names its memory by keyed addresses (its system
    // call table 0x2_0001_5FD0), which never go through the TLB; but the CI drops the key (folds), and 0x15FD0 is then one
    // address with the page a title may have there. So while a core held any such entry its keys were not dropped and its
    // hypervisor code ran an instruction at a time: exact, and slow for as long as the entries stayed (a minute into Red Dead
    // Redemption's town, every picture waiting ~70 ms for thread 5's hashing). With real mode HRMOR's alone the two are one.
    // One latch for the machine, set for good until its reset: kernel_seen, by the first translated access with MSR's HV
    // clear (the thread, address and PC kept for the line said then); kernel_runs, at the next mapping change, which begins
    // every context again (mapping_changed).
    // XBOX360_REAL_MODE_TLB=1: held to always, as before 2026-12-22; =check: each real-mode access they would have taken
    // elsewhere reported, keys kept and pages revoked as by that rule, so that an address is seen as the program made it.
    enum real_mode_tlb_rule { REAL_MODE_TLB_BOOT, REAL_MODE_TLB_ALWAYS, REAL_MODE_TLB_CHECK };
    static real_mode_tlb_rule real_mode_tlb();
    std::atomic<bool> kernel_seen{}, kernel_runs{};
    u32 kernel_seen_thread{};
    u64 kernel_seen_at{}, kernel_seen_pc{};
    void check_real_mode(u64 ea, access a, u64 physical);
    std::array<bool, 2> said_view_mode{}; // hashed, encrypted

private:
    translation classify(translation t, u64 physical);
    u8 *bytes_at(const translation &t, u32 size, bool writing);
    u64 load(u64 ea, u32 size, access a);
    bool load_checked(u64 ea, u32 size, access a, u64 &out, translation &t);
    // An access crossing a 4 KB boundary, each byte translated on its own (xbox360_memory.cpp).
    bool load_split(u64 ea, u32 size, access a, u64 &out, translation &t);
    bool write_split(u64 ea, u32 size, u64 value, translation &t);
    u64 load_translated(u64 ea, u32 size, access a, const translation &t);
    bool write_checked(u64 ea, u32 size, u64 value, translation &t);
    void write_translated(u64 ea, u32 size, u64 value, const translation &t);
    void fault(const translation &t, u64 ea, u32 size, const char *what);
    // A data access's storage or segment interrupt for thread c, taken without a throw (xbox360_memory.cpp): true if
    // ea's translation refuses the access.
    bool data_fault(PPC::core &c, u64 ea, bool store);
    void mapping_changed(const PPC::mapping_change &change);
    // What the change does to the traces that run on into other pages without a check (ci::engine::mapping_gone).
    void code_mapping_changed(const PPC::mapping_change &change);
    // The device-specialized cells' pages (the CI's native_io) reached through the TLB, with the raw
    // physical page each reached when made (bit 0 set once written): a TLB change that leaves a page
    // mapped as it was (the hypervisor reloading its entry) forgets none (mapping_changed).
    static constexpr u32 SPEC_PAGES = 64;
    std::array<std::atomic<u64>, SPEC_PAGES> spec_page_ea{}, spec_page_physical{};
    std::atomic<u32> spec_page_count{};
    void note_spec_page(PPC::core &c, u64 ea);
    // Whether a specialized page `ea` (reached from thread t's SLB) maps elsewhere now.
    bool spec_page_moved(u32 t, u64 ea);
    bool precise_tlb_change(const PPC::mapping_change &change, u8 &cause);
    void specs_changed(const PPC::mapping_change &change);
    // New generations by cause (the profile and the stop report print them): a change of a segment,
    // of every segment, of HRMOR or of the translation context (by mapping_change::kind), or a TLB
    // entry's that could not be taken page by page: no host layer (or XBOX360_PRECISE_TLB=0), a VSID-0
    // entry taking its core's count of them to or from 0, a range past its segment, a VSID more EAs
    // reach than are listed, a range across a 4 GB line.
    enum generation_cause : u8 { GEN_SEGMENT = 1, GEN_ALL_SEGMENTS, GEN_HRMOR, GEN_CONTEXT, GEN_TLB_NO_LAYER, GEN_TLB_VSID0,
                                 GEN_TLB_PAST_SEGMENT, GEN_TLB_MANY_EAS, GEN_TLB_4GB, GEN_CAUSES };
    std::array<u64, GEN_CAUSES> generation_causes{}, profile_generation_causes{};
    // LPCR, LPIDR and HID6 writes: [register][0 the same value, 1 changed]; the changes by the
    // writer's PC (machine lock).
    std::array<std::array<std::atomic<u64>, 2>, 3> context_writes{};
    std::map<u64, u64> context_change_pcs;
    void print_generation_causes(const std::array<u64, GEN_CAUSES> *from, double secs);
    // TLB entry changes taken page by page, not as a new generation (precise_tlb_change).
    std::atomic<u64> precise_tlb_changes{};
    void ctrl_written(PPC::core &who, u32 value);
    // Resumes a suspended thread at its system reset vector with SRR1's reason code.
    void wake_thread(u32 t, u32 reason);
    void cpu_power_settle();
    bool iic_access(u64 physical, u32 size, bool writing, u64 &value);
    // Interrupts made pending at `targets` (a bit per thread) may wake suspended threads.
    void interrupt_wakes(u32 targets);
    // Xenos's command processor interrupting (an INTERRUPT packet): the graphics routing's vector at
    // the threads `cpu_mask` names.
    bool gpu_interrupt(u32 cpu_mask, char *why, size_t why_size);
    // The graphics interrupt (the display's vertical blank), through the Xenos bridge's routing.
    bool graphics_interrupt(char *why, size_t why_size);
    // A device's interrupt through the PCI bridge's routing slot `slot`.
    void pci_interrupt(u32 slot);
    // A device's interrupt line through routing slot `slot`, level-sensitive: raised as it rises, and
    // while it stays high raised again once its vector is neither pending nor in service at its
    // threads (IIC::core::reassert). `was` the line as last seen. True where raised.
    bool pci_line(u32 slot, bool level, bool &was);
    // How many times each slot's line was raised again while high (printed where the run stops).
    std::array<u64, 16> pci_reasserted{};
    PPC::core *stopped_thread();
    bool io_read(u32 io, u32 size, u64 &value);
    bool io_write(u32 io, u32 size, u64 value);
    bool bar_access(u32 io, u32 size, bool writing, u64 &value);
    bool sata_access(SATA::port &port, u32 bar, u32 offset, u32 io, u32 size, bool writing, u64 &value);
    // `driver`: called inside a guest thread's access to the port.
    void sata_move(SATA::port &port, bool driver = false);
    void sata_answer(u32 n);
    bool sata_paced(SATA::port &port);
    void sata_transfer(SATA::port &port);
    // XBOX360_SATA_DELAY_US: each port's started transfer, held until its machine time (DVD, disk).
    struct sata_delay {
        u64 due{};
        bool released{};
    };
    std::array<sata_delay, 2> sata_delays{};
    // Each port's interrupt between its rise in the drive and its line (DVD, disk; sata_answer): the machine time it is
    // due and the one it rose at, and the thread that accessed the port last. Counted for the end of the run: interrupts,
    // the machine time they took in all and at most, times one was put off, those whose cause was read away before.
    struct sata_line {
        u64 due{}, rose{};
        u32 driver{};
        u64 raised{}, cycles{}, worst{}, put_off{}, taken_back{};
    };
    std::array<sata_line, 2> sata_lines{};
    // How long each port's transfers held the guest thread that started them (sata_move runs the copy in
    // place, the disc image's pages faulted in as it reads): moves, host nanoseconds in all and at most,
    // and those over 1 ms and 5 ms. Printed at the end of a run (DVD, disk). (To 2026-12-16 every register access was
    // counted as a move.)
    struct sata_hold {
        std::atomic<u64> moves{}, ns{}, worst_ns{}, over_1ms{}, over_5ms{};
    };
    std::array<sata_hold, 2> sata_holds{};
    // The hard disk's reads and writes (READ DMA C8h, WRITE DMA CAh), their sectors, its register accesses and the
    // time they took (the host counter's ticks), since the start: told with the real-time report. XBOX360_DISK_CENSUS=1: the places asked
    // for most, at the end of the run (sata_access).
    struct disk_use {
        std::atomic<u64> commands[2]{}, sectors[2]{}, accesses{}, ticks{};
    };
    disk_use disk_used{};
    // The same of the DVD drive's reads: commands[0], sectors[0] (of 512 bytes), and the time their data took to come.
    disk_use disc_used{};
    void print_disk_census() const;

    bool ehci_access(u32 which, u32 offset, u32 io, u32 size, bool writing, u64 &value);
    // An EHCI controller's interrupt line, raised through its routing slot (5, 7) on a rising edge.
    void ehci_interrupt(u32 which);
    void run_cpu(u64 budget);
    // The SMC's reboot (82h 04): power-on again between frames, the flash as this run wrote it.
    void reboot();
    bool rebooting{}; // inside reboot's reset: the flash's settings left as they are
    void report_stop();
};

} // namespace XBOX360
