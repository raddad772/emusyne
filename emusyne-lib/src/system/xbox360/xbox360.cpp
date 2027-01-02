// The Xbox 360 as a machine: made, reset, run to the display's next frame, its options. How its threads run: xbox360_run.cpp.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <numeric>
#include <optional>
#include <string>
#include <thread>

#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "component/cpu/ppc/jit/ppc_jit.h"
#include "helpers/cpu_workers.h"
#include "helpers/emu_rdtsc.h"
#include "helpers/hardware_session.h"
#include "helpers/host_call.h"
#include "helpers/host_debug.h"
#include "helpers/host_language.h"
#include "helpers/host_time_zone.h"
#include "helpers/ram_write_log.h"
#include "helpers/report_unmodelled.h"
#include "helpers/sha1.h"
#include "helpers/test_env.h"
#include "helpers/wall_stamp.h"
#include "gpu/xenos_tiling.h"
#include "xbox360.h"
#include "xbox360_bus.h"
#include "xbox360_internal.h"
#include "xbox360_patches.h"

void xbox360_set_host_timer(jsm_system *machine, const DYNAMIC::host_timer &timer) {
    auto &c = *static_cast<XBOX360::core *>(machine);
    c.host_clock = timer;
    c.host_clock_rates();
    if (c.real_time) c.real_time_start();
}

jsm_system *xbox360_new() {
    return new XBOX360::core();
}

namespace XBOX360 {
// Real mode's chains asked whether keys fold (machine::fold_keys): folded, not for HRMOR's view, not
// for a VSID-0 TLB entry (the profile's line).
std::atomic<u64> fold_gate_counts[3]{};

core::core() {
    // The cycle tally (PPC::jit::cycle_tally), for each thread's speed on screen: on unless
    // XBOX360_CYCLE_TALLY=0, or under the MIR tier (its blocks do not count yet, and the tally
    // refuses links into them).
    if (const char *v = test_env("XBOX360_CYCLE_TALLY"); v && *v == '0') PPC::jit::cycle_tally = false;
    if (PPC::jit::mir_tier_mode()) PPC::jit::cycle_tally = false;
    if (const char *v = test_env("XBOX360_BLOCK_COUNT")) PPC::jit::block_count = *v != '0';
    std::snprintf(label, sizeof label, "Xbox 360");
    kind = jsm::systems::XBOX360;
    has.load_BIOS = true;
    has.set_audio_ring = true;
    for (u32 t = 0; t < THREADS; ++t) {
        PPC::core &c = threads[t];
        c.mem.ctx = this;
        c.mem.read = [](void *ctx, u64 ea, u32 size) { return static_cast<core *>(ctx)->read(ea, size); };
        c.mem.write = [](void *ctx, u64 ea, u32 size, u64 value) { static_cast<core *>(ctx)->write(ea, size, value); };
        c.mem.fetch = [](void *ctx, u64 ea) { return static_cast<core *>(ctx)->fetch(ea); };
        c.mem.mapping_changed = [](void *ctx, const PPC::mapping_change &m) { static_cast<core *>(ctx)->mapping_changed(m); };
        c.mem.ctrl_written = [](void *ctx, PPC::core &who, u32 v) {
            auto *m = static_cast<core *>(ctx);
            const machine_guard guard(*m);
            m->ctrl_written(who, v);
        };
        c.mem.external_check = [](void *ctx, PPC::core &who) {
            auto *m = static_cast<core *>(ctx);
            const u32 t = who.regs.pir;
            // Free running (each thread's own decrementer), one pending since EE was clear: taken
            // now, after the instruction that set EE, not at the next chunk's start (a chunk of
            // native code ends only at a timer or a kick).
            // The hint cleared first, then the state looked at: a touch or a decrementer after this
            // sets it again (PPC::core::irq_hint).
            std::atomic_ref<u8>(who.irq_hint).store(0, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            const bool dec = m->dec_local && std::atomic_ref<bool>(who.dec_pending).load(std::memory_order_acquire);
            const auto rehint = [&] {
                if (!m->iic_none[t] || std::atomic_ref<bool>(who.dec_pending).load(std::memory_order_acquire)) who.hint_interrupt();
            };
            // Nothing new at the controller for this thread since it found nothing there: nothing to do.
            if (!dec && m->iic_none[t] && m->iic.version[t].load(std::memory_order_acquire) == m->iic_seen[t]) {
                rehint();
                return;
            }
            // Else the controller asked (its own lock) and the thread's own registers changed: the
            // machine's lock is not needed (XBOX360_LOCK_EVERY_TURN=1: taken, as before).
            std::optional<machine_guard> guard;
            if (m->lock_every_turn) guard.emplace(*m);
            const u32 version = m->iic.version[t].load(std::memory_order_acquire);
            m->take_external(who, dec);
            m->iic_seen[t] = version;
            m->iic_none[t] = m->iic.deliverable(t) == IIC::VECTOR_NONE;
            rehint();
        };
        c.mem.asked_in_place = [](void *ctx, PPC::core &who) { return static_cast<core *>(ctx)->asked_in_place(who); };
        c.mem.store_conditional = [](void *ctx, PPC::core &who, u64 ea, u32 size, u64 expected, u64 value, bool &stored) {
            return static_cast<core *>(ctx)->store_conditional(who, ea, size, expected, value, stored);
        };
        c.mem.host_call = [](void *ctx, PPC::core &who, u32 n, u64 &cycles) { return static_cast<core *>(ctx)->run_host_call(who, n, cycles); };
        c.shared = &cores[t / 2];
        c.second_thread = t & 1;
        c.own_time = false;
    }
    for (auto &c : threads)
        c.mem.code_invalidated = [](void *ctx, u64 ea) {
            auto *m = static_cast<core *>(ctx);
            const translation t = m->translate(ea, access::read);
            if (t.what != translation::kind::ram) return;
            const u32 page = static_cast<u32>(t.physical >> 12);
            if (!m->ci.holds_code(page)) return;
            const machine_guard guard(*m);
            m->ci.invalidate_page(page, PPC::ci::engine::gone::ICBI);
        };
    for (u32 t = 0; t < THREADS; ++t) iic.hints[t] = &threads[t].irq_hint;
    setup_ci();
    XBOX360::USB::wire_controller_ports(*this);
    soc.fuses = &fuses;
    // A first-board Xenon's CPU: DD3 or older by libxenon's board table. Whether launch units read
    // 0x710200 (DD2) instead is not settled; CB 8192 only asks whether it is below 0x710700.
    for (auto &c : threads) c.pvr = PPC::XENON_DD3_PVR;
    threads[0].stop("not powered on");
}

void core::describe_io() {
    if (io_described) return;
    io_described = true;
    pios.chassis.init(HID_CHASSIS, true, true, true, true);
    auto &power = pios.chassis.chassis.digital_buttons.emplace_back();
    std::snprintf(power.name, sizeof power.name, "Power");
    power.common_id = DBCID_ch_power;
    power.state = 1;
    auto &reset_button = pios.chassis.chassis.digital_buttons.emplace_back();
    std::snprintf(reset_button.name, sizeof reset_button.name, "Reset");
    reset_button.common_id = DBCID_ch_reset;
    // The hard disk: a raw image of the drive (xbox360_hdd.cpp).
    pios.hard_disk.init(HID_DISC_DRIVE, true, true, true, false);
    pios.hard_disk.disc_drive.mechanism = DDM_generic_attach;
    pios.hard_disk.disc_drive.insert_disc = [](jsm_system *system, physical_io_device &device, multi_file_set &files) {
        auto &machine = *static_cast<core *>(system);
        // A QCOW2 image the frontend opened (its reader), else a raw image mapped here.
        if (files.disc_rd.read_bytes)
            device.disc_drive.media_present =
                machine.attach_hard_disk_reader(files.disc_rd, files.disc_source, files.files.empty() ? "QCOW2" : files.files.front().name);
        else device.disc_drive.media_present = !files.files.empty() && machine.attach_hard_disk(files.files.front());
    };
    pios.hard_disk.disc_drive.remove_disc = [](jsm_system *system) {
        auto &machine = *static_cast<core *>(system);
        machine.detach_hard_disk();
        machine.pios.hard_disk.disc_drive.media_present = false;
    };
    // The DVD drive: a disc in it from power-on (xbox360_dvd.cpp). Its tray is not modelled yet.
    pios.optical_drive.init(HID_DISC_DRIVE, true, true, true, false);
    pios.optical_drive.disc_drive.mechanism = DDM_generic_attach;
    pios.optical_drive.disc_drive.insert_disc = [](jsm_system *system, physical_io_device &device, multi_file_set &files) {
        auto &machine = *static_cast<core *>(system);
        device.disc_drive.media_present = !files.files.empty() && machine.insert_disc(files.files.front(), files.disc_files.get());
    };
    pios.optical_drive.disc_drive.remove_disc = [](jsm_system *system) {
        auto &machine = *static_cast<core *>(system);
        machine.eject_disc();
        machine.pios.optical_drive.disc_drive.media_present = false;
    };
    // The analogue outputs: the first audio engine's frames, 48 kHz 16-bit stereo (audio_frame).
    pios.audio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    pios.audio.audio_channel.sample_rate = 48000;
    pios.audio.audio_channel.left = pios.audio.audio_channel.right = 1;
    pios.audio.audio_channel.num = 2;
    pios.display.init(HID_DISPLAY, true, true, false, true);
    auto &display = pios.display.display;
    display.kind = jsm::CRT;
    display.enabled = true;
    display.fps = 3.2e9 * GPU::core::NTSC_FRAME_DEN / GPU::core::NTSC_FRAME_NUM; // the mode's, from finish_frame on
    display.cur_output_width = display.pixelometry.cols.visible = FIRST_WIDTH;
    display.cur_output_height = display.pixelometry.rows.visible = FIRST_HEIGHT;
    display.pixelometry.cols.max_visible = MAX_PICTURE_WIDTH;
    display.pixelometry.rows.max_visible = MAX_PICTURE_HEIGHT;
    display.pixelometry.outbuf_info = {MAX_PICTURE_WIDTH, MAX_PICTURE_HEIGHT};
    display.geometry.physical_aspect_ratio = {16, 9};
    display.cur_output_bpp = 32;
    for (u32 i = 0; i < 2; ++i) {
        display.allocate_output(i, static_cast<size_t>(MAX_PICTURE_WIDTH) * MAX_PICTURE_HEIGHT * 4);
        std::fill_n(static_cast<u32 *>(display.output[i]), static_cast<size_t>(MAX_PICTURE_WIDTH) * MAX_PICTURE_HEIGHT,
                    0xff000000u);
    }
}

core::~core() {
    if (xenos_gpu.cp.stop_readers) xenos_gpu.cp.stop_readers();
    if (PPC::store_wake_ctx == this) {
        PPC::store_wake_mask = nullptr;
        PPC::store_wake_ctx = nullptr;
    }
    // A sampler still running (the run ended inside its window): stopped here, on the host.
    if (profile_thread.joinable()) {
        profile_running.store(false, std::memory_order_release);
        profile_thread.join();
    }
    if (stall_thread.joinable()) {
        stall_running.store(false, std::memory_order_release);
        stall_thread.join();
    }
    stop_workers();
    if (ram_in_layer) {
        jsm::g_ram_write_log.detach();
        PPC::host_mmu::teardown();
    }
}

namespace {
// The host's clock in a process: the steady clock in nanoseconds, and a sleep. At EL1 the resident
// board gives its own (xbox360_set_host_timer: the VM's counter, its service timer and WFI).
u64 process_counter() { return static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count()); }

void process_wait_until(u64 counter) {
    std::this_thread::sleep_until(std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(counter)));
}

void no_timer(u64) {}

void no_disarm() {}
} // namespace

// The process's clock where no board gave one: flips read it in fixed timing too.
void core::default_host_clock() {
    if (host_clock.counter) return;
    host_clock.counter = &process_counter;
    host_clock.counter_hz = static_cast<u64>(std::chrono::steady_clock::period::den / std::chrono::steady_clock::period::num);
    host_clock.wait_until = &process_wait_until;
    host_clock.arm = &no_timer;
    host_clock.disarm = &no_disarm;
    host_clock_rates();
}

void core::real_time_start() {
    default_host_clock();
    // XBOX360_SLOW_MOTION=n (a test): the machine's clock at 1/n of the host's, all its devices with it, so the emulator has n
    // times as long for each picture: what a game does at the speed the console gives it, whatever this host's.
    static const u64 slow = test_env("XBOX360_SLOW_MOTION") ? std::max<u64>(1, std::strtoull(test_env("XBOX360_SLOW_MOTION"), nullptr, 10)) : 1;
    static u64 slowed = 0; // (the rate it set: a resident board gives its own clock after the first start)
    if (slow > 1 && host_clock.counter_hz != slowed) {
        host_clock.counter_hz *= slow;
        slowed = host_clock.counter_hz;
        host_clock_rates(); // (the conversions' ratios are the rate's: set with the clock, 80d2cd03e)
        std::fprintf(stderr, "[xbox360] XBOX360_SLOW_MOTION: the machine's clock at 1/%llu of the host's\n", static_cast<unsigned long long>(slow));
    }
    rt_unanchored = true;
    rt_suspended = false;
    set_wait_ticks();
}

// One host pause's time here in nanoseconds, for the spin hint's delay (0 where native code has none to make): the least
// of a few short runs.
static double host_pause_ns() {
#if defined(__x86_64__)
    double least = 1e9;
    for (int round = 0; round < 6; ++round) {
        constexpr int COUNT = 500;
        const auto from = std::chrono::steady_clock::now();
        for (int k = 0; k < COUNT; ++k) __builtin_ia32_pause();
        least = std::min(least, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - from).count() / COUNT);
    }
    return least;
#else
    return 0;
#endif
}

void core::reset() {
    free_stop();
    default_host_clock();
    // At power-on only core 0's thread 0 runs (CTRL[TE0] set); the others wait, suspended.
    // LPCR at power-on: TL set, the TLB loaded by software. Cell's power-on LPCR is zero, but on the
    // Xenon nothing writes TL or SDR1 (CB only sets RMI, read-modify-write, at CB+0x3490), and the
    // 4532 hypervisor reloads the TLB itself from its storage interrupts (HV+0x1100). Inferred.
    for (auto &c : cores) {
        c.reset();
        c.lpcr = PPC::LPCR_TL;
    }
    report_unmodelled("xbox360 threads", "LPCR[TL] set at power-on (the TLB loaded by software), as inferred from CB and the hypervisor");
    for (u32 t = 0; t < THREADS; ++t) {
        threads[t].reset();
        threads[t].regs.pir = t;
        threads[t].suspended = t != 0;
    }
    cores[0].ctrl = PPC::CTRL_TE0;
    ever_ran = {};
    ever_ran[0] = true;
    running = &threads[0];
    machine_cycles = 0;
    iic.reset();
    sata_dvd.reset();
    sata_hdd.reset();
    sata_delays = {};
    sata_lines = {};
    for (auto &e : ehci) e.reset();
    ehci_irq = {};
    for (u32 i = 0; i < ohci.size(); ++i) {
        ohci[i].port_count = i ? 5 : 4;
        ohci[i].frame_ticks = CLOCK_PERIOD;
        ohci[i].unsourced_descriptors =
            "root hub descriptor read: no source gives the 360's (power switching, over-current): the launch Xbox's values";
        ohci[i].reset();
    }
    ohci_irq = {};
    pci_reasserted = {};
    soc.reset();
    pci.reset();
    xenos_bridge.reset();
    pci_bridge.reset();
    {
        const audio_guard held(*this);
        audio.reset();
        audio_irq = false;
        audio_publish();
    }
    audio_io.store(0, std::memory_order_relaxed);
    xma_io.store(0, std::memory_order_relaxed);
    ethernet.reset();
    xma.reset();
    xmad.reset();
    xmad.run_jobs = [this](std::vector<std::function<void()>> &&jobs) { run_shared(std::move(jobs)); };
    xmad.settle_context = this;
    xmad.settle_ram = [](void *m, u32 physical, u32 bytes) { static_cast<core *>(m)->settle_kept(physical, bytes); };
    {
        const gpu_guard held(*this);
        xenos_gpu.reset();
    }
    apply_refresh();
    apply_gpu_timing();
    start_title_now = start_title_step::waiting;
    make_profiles_now = make_profiles_step::waiting;
    gpu_io.store(0, std::memory_order_relaxed);
    smc.reset();
    sfcx.reset(nand.size());
    post = 0;
    chain_done = false;
    fuse_control.clear();
    stop_reported = false;
    sram.fill(0);
    if (!firmware_ready) {
        threads[0].stop("no firmware: nand.bin, fuses.bin and key_1bl.bin are needed");
        return;
    }
    // The one kernel this core supports: another stops here, said (a 1888 flash had hung at frame 0).
    if (kernel_build != SUPPORTED_KERNEL) {
        threads[0].stop("the console's flash boots kernel 2.0.%u.0; only 2.0.%u.0 is supported: choose a firmware folder "
                        "holding a %u console's flash (nand.bin)", kernel_build, SUPPORTED_KERNEL, SUPPORTED_KERNEL);
        return;
    }
    // The options' settings into the flash at the first power-on; a reboot keeps the flash's own (the
    // console may have changed them, and the host's time zone query, localtime_r, faults inside
    // the EL1 host's run loop).
    if (!rebooting) apply_console_options();
    // Fresh zero pages each power-on, which the system maps as they are touched.
    if (ram_in_layer) {
        std::memset(ram, 0, RAM_SIZE);
        PPC::host_mmu::invalidate_all();
        PPC::host_mmu::invalidate_all_code();
    } else if (const std::lock_guard moved(xenos_gpu.cp.ram_moves); !take_ram_into_layer()) {
        ram_owned.reset(static_cast<u8 *>(std::calloc(RAM_SIZE, 1)));
        ram = ram_owned.get();
    }
    if (!ram) {
        threads[0].stop("cannot allocate %llu MB of RAM", static_cast<unsigned long long>(RAM_SIZE >> 20));
        return;
    }
    // XBOX360_HW_WATCH=physical,bytes[,r|w|rw][,hits][,fFRAME] (xbox360_bus.h): parsed here, armed at
    // FRAME by the host memory layer (PPC::host_mmu::watch).
    if (const char *w = test_env("XBOX360_HW_WATCH"); w && *w && !hw_watch.bytes) {
        char *end{};
        hw_watch.physical = static_cast<u32>(std::strtoul(w, &end, 0));
        hw_watch.bytes = end && *end == ',' ? static_cast<u32>(std::strtoul(end + 1, &end, 0)) : 8u;
        while (end && *end == ',') {
            ++end;
            if (*end == 'r' || *end == 'w') {
                hw_watch.read = hw_watch.write = false;
                for (; *end == 'r' || *end == 'w'; ++end) (*end == 'r' ? hw_watch.read : hw_watch.write) = true;
            } else if (*end == 'f') {
                hw_watch.from_frame = std::strtoull(end + 1, &end, 0);
            } else {
                hw_watch.budget = std::strtoull(end, &end, 0);
            }
        }
        if (!EMUSYNE_HW_WATCH) {
            std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: this build has no watch (build with -DEMUSYNE_HW_WATCH=1): nothing watched\n");
            hw_watch.bytes = 0;
        } else if (!hw_watch.bytes || (hw_watch.physical & 0xfff) + hw_watch.bytes > 0x1000 || hw_watch.physical + hw_watch.bytes > RAM_SIZE) {
            std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: %#x bytes at %#x: one 4 KB page of RAM at most; nothing watched\n",
                         hw_watch.bytes, hw_watch.physical);
            hw_watch.bytes = 0;
        }
    }
    // XBOX360_TRACE=N prints thread XBOX360_TRACE_THREAD's (0 unless given) first N instructions,
    // or N from its XBOX360_TRACE_FROM'th on (through the interpreter: set XBOX360_NO_CI=1 to see
    // every one).
    for (auto &c : threads) c.trace = c.trace_from = 0;
    if (const char *trace = test_env("XBOX360_TRACE")) {
        const char *which = test_env("XBOX360_TRACE_THREAD");
        const char *from = test_env("XBOX360_TRACE_FROM");
        PPC::core &c = threads[which ? std::strtoul(which, nullptr, 0) % THREADS : 0];
        c.trace = std::strtoull(trace, nullptr, 0);
        c.trace_from = from ? std::strtoull(from, nullptr, 0) : 0;
    }
    trace_at = test_env("XBOX360_TRACE_AT") ? std::strtoull(test_env("XBOX360_TRACE_AT"), nullptr, 0) : 0;
    if (trace_at)
        for (auto &c : threads) c.trace_from = ~0ull;
    // XBOX360_PC_HITS=pc,pc,... (up to 32) prints each time any thread reaches one, 10,000 lines a
    // thread at most (through the interpreter: set XBOX360_NO_CI=1).
    for (auto &c : threads) {
        c.hit_count = c.hits_left = 0;
        c.hits_seen.clear();
        // XBOX360_PC_HITS_UNIQUE=1: each (pc, lr, r3) printed once per thread.
        c.hits_unique = test_env("XBOX360_PC_HITS_UNIQUE") != nullptr;
    }
    hits_from = 0;
    if (const char *hits = test_env("XBOX360_PC_HITS")) {
        for (const char *at = hits; *at && threads[0].hit_count < threads[0].hit_pcs.size();) {
            char *end = nullptr;
            const u64 pc = std::strtoull(at, &end, 0);
            if (end == at) break;
            for (auto &c : threads) {
                c.hit_pcs[c.hit_count++] = pc;
                c.hits_left = 10000;
            }
            // XBOX360_PC_HITS_FROM=cycles: the cached interpreter runs until then, and the hits count
            // from there (run_cpu arms them).
            if (const char *from = test_env("XBOX360_PC_HITS_FROM")) {
                hits_from = std::strtoull(from, nullptr, 0);
                for (auto &c : threads) c.hits_left = 0;
            }
            at = *end == ',' ? end + 1 : end;
        }
    }
    mmu_trace = test_env("XBOX360_MMU_TRACE") != nullptr;
    irq_latency = test_env("XBOX360_IRQ_LATENCY") != nullptr;
    sata_trace = test_env("XBOX360_SATA_TRACE") != nullptr;
    audio_trace = test_env("XBOX360_AUDIO_TRACE") != nullptr;
    if (const char *n = test_env("XBOX360_AUDIO_EVENTS")) audio_events.assign(std::max(1, std::atoi(n)), audio_event{});
    watch_physical = watch_length = watch_printed = 0;
    if (const char *w = test_env("XBOX360_WATCH"); w && *w) {
        char *end = nullptr;
        watch_physical = std::strtoull(w, &end, 0);
        watch_length = end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : 8;
    }
    census.clear();
    guest_patched = 0;
    host_calls_off = test_env("XBOX360_HOST_CALLS") && !std::strcmp(test_env("XBOX360_HOST_CALLS"), "0");
    host_calls_verify = test_env("XBOX360_HOST_CALLS") && !std::strcmp(test_env("XBOX360_HOST_CALLS"), "verify");
    pc_sample_from = test_env("XBOX360_PC_SAMPLE") ? std::strtoull(test_env("XBOX360_PC_SAMPLE"), nullptr, 0) : 0;
    hv_trace_from = test_env("XBOX360_HV_TRACE") ? std::max<u64>(1, std::strtoull(test_env("XBOX360_HV_TRACE"), nullptr, 0)) : 0;
    stop_at = test_env("XBOX360_STOP_AT") ? std::strtoull(test_env("XBOX360_STOP_AT"), nullptr, 0) : 0;
    // XBOX360_NO_PARK=1: threads in the idle loop spin through their slices, as before parking.
    idle_parking = test_env("XBOX360_NO_PARK") == nullptr;
    // XBOX360_THREADED=1: the fixed clock's threads on host threads in quanta (run_parallel).
    // Real time runs them free (run_free) unless XBOX360_THREADED=0.
    {
        const char *threaded_env = test_env("XBOX360_THREADED");
        threads_allowed = threaded_env && std::strcmp(threaded_env, "0") != 0;
        free_allowed = !threaded_env || std::strcmp(threaded_env, "0") != 0;
    }
    // XBOX360_TIMING and XBOX360_STATE_HASH choose the clock over the "Timing" option (applied at
    // power-on after this): before 2026-12-04 the option won, so runs asked for the fixed clock ran
    // real time from frame 0.
    timing_forced = test_env("XBOX360_TIMING") || test_env("XBOX360_STATE_HASH");
    if (const char *timing = test_env("XBOX360_TIMING")) real_time = std::strcmp(timing, "fixed") != 0;
    if (test_env("XBOX360_STATE_HASH") && real_time) {
        std::fprintf(stderr, "[xbox360] XBOX360_STATE_HASH: the fixed clock (state hashes compare only on it)\n");
        real_time = false;
    }
    {
        set_wait_ticks();
        // XBOX360_POLL_PARK=0: no poll park; XBOX360_POLL_CHECK_US (100) how often a parked thread looks at
        // its word, XBOX360_POLL_MOST_US (2000) its longest park. Set before any code is built (native code's
        // store-conditionals carry the wake's call only with it).
        {
            const char *pp = test_env("XBOX360_POLL_PARK");
            poll_park_allowed = real_time && !(pp && *pp == '0');
            const char *wl = test_env("XBOX360_WAIT_LOOPS");
            wait_loops_on = real_time && !(wl && *wl == '0');
            wait_parked.store(0, std::memory_order_relaxed);
            for (auto &l : wait_lines) l.store(0, std::memory_order_relaxed);
            for (auto &k : wait_samples) k = {};
            wait_look_at = wait_pc = wait_delay = wait_parks = wait_ticks = wait_looks = {};
            wait_tries = {};
            wait_from_ask = {};
            wait_at_site = {};
            wait_quiet_until = {};
            wait_quiet_shift = {};
            for (auto &at : wait_parked_at) at.store(0, std::memory_order_relaxed);
            wait_touched.store(0, std::memory_order_relaxed);
            wait_round_at = 0;
            wait_counts.clear();
            wait_refusals.clear();
            // RAM is fresh: the loops' own calls went with it.
            wait_site_count.store(0, std::memory_order_relaxed);
            for (wait_site &k : wait_sites) {
                k.ea = 0, k.physical = k.displaced = 0;
                k.steps.store(0, std::memory_order_relaxed);
                for (auto *n : {&k.hits, &k.parks, &k.ticks, &k.ticks_then}) n->store(0, std::memory_order_relaxed);
                k.retired.store(false, std::memory_order_relaxed);
            }
            poll_parked.store(0, std::memory_order_relaxed);
            apply_poll_park();
            free_hold.store(false, std::memory_order_relaxed);
            held_threads.store(0, std::memory_order_relaxed);
            for (auto &w : poll_watch) w.store(~0ull, std::memory_order_relaxed);
            poll_yield_at = poll_yield_sp = poll_parks = poll_park_ticks = poll_changed = poll_timeouts = {};
            poll_physical = poll_initial = poll_limit = {};
            poll_bytes = poll_site_of = {};
            poll_parks_seen = poll_park_ticks_seen = {};
            poll_store_wakes.store(0, std::memory_order_relaxed);
            poll_count.store(0, std::memory_order_relaxed);
            const std::lock_guard held(poll_lock);
            poll_looked.clear();
        }
        halt_report = real_time;
        yield_last = yield_sleeps = yield_sleep_ticks = {};
        yield_run = delay_run = {};
        delay_polls = delay_began = {};
        delay_parked = {};
        yield_parked.store(0, std::memory_order_relaxed);
        // XBOX360_PARK_US=n: a park's limit (default 1000 us); 0, no parks (set_wait_ticks). Real time only:
        // the fixed clock's code is left as it is, so its state hashes are unchanged.
        park_events.store(0, std::memory_order_relaxed);
        parked.store(0, std::memory_order_relaxed);
        park_seen = park_sleeps = park_quick = park_timeouts = park_ticks = {};
        park_sites.store(0, std::memory_order_relaxed);
        barrier_count.store(0, std::memory_order_relaxed);
        {
            const std::lock_guard catching(catcher_lock);
            catcher = {};
        }
        for (auto *n : {&barriers_met, &barriers_alone, &barriers_waited, &barriers_late}) n->store(0, std::memory_order_relaxed);
        barrier_since.fill(0);
    }
    rt_waits = rt_wait_ticks = 0;
    rt_stats_every = test_env("XBOX360_RT_STATS") ? std::strtoull(test_env("XBOX360_RT_STATS"), nullptr, 0) : 0;
    rt_stats_counter = rt_stats_machine = rt_stats_wait = 0;
    if (const char *hitch = test_env("XBOX360_HITCH_MS")) hitch_ns = std::strtoull(hitch, nullptr, 0) * 1'000'000ull;
    hitch_counter = hitch_lines = hitch_at = hitch_switch = hitch_fronts = 0;
    hitch_by_front = false;
    switch_at.store(0, std::memory_order_relaxed), switch_gap.store(0, std::memory_order_relaxed);
    rt_suspended = false;
    if (real_time) real_time_start();
    quantum = test_env("XBOX360_QUANTUM") ? std::max<u64>(1024, std::strtoull(test_env("XBOX360_QUANTUM"), nullptr, 0)) : 65536;
    park_stats_every = test_env("XBOX360_PARK_STATS") ? std::strtoull(test_env("XBOX360_PARK_STATS"), nullptr, 0) : 0;
    park_stats = {};
    park_skipped = park_from = 0;
    state_period = test_env("XBOX360_STATE_HASH") ? std::strtoull(test_env("XBOX360_STATE_HASH"), nullptr, 0) : 0;
    state_next = state_period;
    slice_log_from = slice_log_to = 0;
    gpu_trace_from = gpu_trace_to = 0;
    sync_resolves = test_env("XBOX360_SYNC_RESOLVES") != nullptr;
    // XBOX360_SYNC_RESOLVES=N (N above 1): from frame N on only (past a game's loading).
    sync_resolves_from = sync_resolves ? std::max<u64>(1, std::strtoull(test_env("XBOX360_SYNC_RESOLVES"), nullptr, 0)) : 0;
    if (sync_resolves_from <= 1) sync_resolves_from = 0;
    profile_stop();
    stall_stop();
    // XBOX360_LATE_LEAST=0 (a test switch): a late frame's turns not bounded by its least, as before 2026-12-23.
    late_least = !(test_env("XBOX360_LATE_LEAST") && test_env("XBOX360_LATE_LEAST")[0] == '0');
    stall_watch_ms = test_env("XBOX360_STALL_WATCH") ? std::strtoull(test_env("XBOX360_STALL_WATCH"), nullptr, 0) : 0;
    profile_from = profile_to = 0;
    profile_trigger.clear();
    tlb_census_from = tlb_census_to = 0;
    if (const char *e = test_env("XBOX360_TLB_CENSUS")) {
        char *end{};
        tlb_census_from = std::strtoull(e, &end, 0);
        tlb_census_to = end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : tlb_census_from + 600;
    }
    if (const char *e = test_env("XBOX360_GUEST_PROFILE")) {
        char *end{};
        if (e[0] == '@') {
            // The file, then the window's length in frames: from and to set when it appears.
            const char *comma = std::strchr(e, ',');
            profile_trigger.assign(e + 1, comma ? comma : e + std::strlen(e));
            const u64 length = comma ? std::strtoull(comma + 1, &end, 0) : 600;
            profile_from = ~0ull - 1;
            profile_to = ~0ull - 1;
            profile_count = length;
        } else {
            profile_from = std::strtoull(e, &end, 0);
            profile_to = end && *end == ',' ? std::strtoull(end + 1, &end, 0) : profile_from + 600;
        }
        profile_us = end && *end == ',' ? std::max<u64>(10, std::strtoull(end + 1, nullptr, 0)) : 100;
    }
    gpu_trace_trigger.clear();
    if (const char *e = test_env("XBOX360_GPU_TRACE_FRAMES")) {
        char *end{};
        if (e[0] == '@') {
            const char *comma = std::strchr(e, ',');
            gpu_trace_trigger.assign(e + 1, comma ? comma : e + std::strlen(e));
            gpu_trace_count = comma ? std::strtoull(comma + 1, nullptr, 0) : 1;
            gpu_trace_from = gpu_trace_to = ~0ull - 1; // off till the file appears
        } else {
            gpu_trace_from = std::strtoull(e, &end, 0);
            gpu_trace_to = end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : gpu_trace_from + 1;
        }
    }
    xenos_gpu.cp.tracing.store(!gpu_trace_to, std::memory_order_relaxed);
    // XBOX360_DUMP=path[,first frame[,frames]]: the draw packets dumped (xenos_dump.h) for xenos-replay.
    xenos_gpu.cp.frame.store(0, std::memory_order_relaxed);
    xenos_gpu.cp.dumper.reset();
    if (const char *e = test_env("XBOX360_DUMP")) {
        auto d = std::make_unique<XENOS::dump_writer>();
        std::string error;
        if (d->open(e, XENOS::REG::REGISTER_COUNT, error)) {
            std::fprintf(stderr, "[xbox360] dumping draws to %s\n", d->path.c_str());
            xenos_gpu.cp.dumper = std::move(d);
        } else {
            std::fprintf(stderr, "[xbox360] %s\n", error.c_str());
        }
    }
    if (const char *e = test_env("XBOX360_SLICE_LOG")) {
        char *end{};
        slice_log_from = std::strtoull(e, &end, 0);
        slice_log_to = end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : ~0ull;
    }
    ci.invalidate_all();
    ci.stats = {};
    ci_enabled = ram_in_layer && !test_env("XBOX360_NO_CI");
    ci.verify = test_env("XBOX360_CI_VERIFY") != nullptr;
    ci.key_stats = test_env("XBOX360_KEY_STATS") != nullptr;
    // The JIT (X360_PPC_JIT_DESIGN.md): on wherever the CI runs and the host gives a code pool;
    // XBOX360_NO_JIT=1 leaves the CI alone (to check one against the other).
    ci.jit = test_env("XBOX360_NO_JIT") == nullptr && !ci.verify;
    // XBOX360_JIT_CENSUS=1: native code counts what it runs (printed with the CI's counters).
    ci.census = test_env("XBOX360_JIT_CENSUS") != nullptr;
    ci.exit_census = test_env("XBOX360_EXIT_CENSUS") != nullptr;
    // XBOX360_GUEST_PROFILE: blocks keep PPC::core::profile_pc (from the start: native code is
    // built with the stores or without).
    ci.profile = test_env("XBOX360_GUEST_PROFILE") != nullptr;
    // XBOX360_JIT_NO_TRACES=1: native code a block at a time, as before traces (to bisect).
    ci.traces = test_env("XBOX360_JIT_NO_TRACES") == nullptr;
    // The spin hint's delay. On the console or r31,r31,r31 gives the thread's core up for 16 cycles (5 ns), and the spin
    // counts around it were chosen with that in every round; in native code it cost nothing, a round of
    // RtlEnterCriticalSection's counted spin took ~3 ns where the console's takes ~8, and the lock was seldom won before
    // the count ran out: then an event wait, the dispatcher's lock twice and an IPI for each miss (Rise of the Tomb
    // Raider's ridge: 79-85% of pictures at two refreshes; with the delay 93-94%, half the IPIs, the dispatcher spinlock's
    // waits a quarter). As many host pauses as come nearest SPIN_HINT_NS, one at least (one is 19 ns on Zen 2, ~43 on
    // Intel since Skylake, ~3 before); 64 made the main thread spin a tenth of its time away. XBOX360_SPIN_PAUSE=n: that
    // many (0: none, as before).
    {
        constexpr double SPIN_HINT_NS = 20;
        const double one = host_pause_ns();
        ci.spin_pause = one > 0 ? static_cast<u32>(std::clamp(std::lround(SPIN_HINT_NS / one), 1l, 64l)) : 0;
        if (const char *n = test_env("XBOX360_SPIN_PAUSE")) ci.spin_pause = static_cast<u32>(std::min<unsigned long>(std::strtoul(n, nullptr, 10), 64));
        static bool said = false;
        if (!said && one > 0) {
            said = true;
            std::fprintf(stderr, "[xbox360] spin hints: %u host pause%s each (one takes %.1f ns here)\n", ci.spin_pause, ci.spin_pause == 1 ? "" : "s", one);
        }
    }
    // Compiled where each block is built, on the running thread (for checking), or queued for the
    // workers (the default). XBOX360_JIT_SYNC=hot: where the default compiles (hot entries, traces),
    // but at once on the running thread (the bench's mode).
    ci.jit_sync = test_env("XBOX360_JIT_SYNC") != nullptr;
    ci.jit_sync_hot = ci.jit_sync && !std::strcmp(test_env("XBOX360_JIT_SYNC"), "hot");
    ci.wake_worker = [](void *opaque) { static_cast<core *>(opaque)->wake_compiler(); };
    ci.wake_opaque = this;
    for (auto &c : threads) c.census = test_env("XBOX360_CENSUS") ? &census : nullptr;
    xlat_enabled = test_env("XBOX360_NO_XLAT_CACHE") == nullptr;
    xlat = {};
    ++xlat_epoch;
    mapping_changes = 0;
    generation_causes = {};
    hid6_seen = 0;
    kernel_seen = kernel_runs = false;
    xenos_gpu.connect(ram, RAM_SIZE);
    xenos_gpu.machine = this;
    xenos_gpu.surface_written = [](void *m, u32 address, bool changed) { static_cast<core *>(m)->note_flip(address, changed, false); };
    xenos_gpu.cp.swap_machine = this;
    xenos_gpu.cp.swap_resolved = [](void *m, u32 begin, u32 end, u64 serial) { return static_cast<core *>(m)->swap_resolved(begin, end, serial); };
    xenos_gpu.cp.swap_compose = [](void *m) { static_cast<core *>(m)->swap_compose(); };
    swaps = {};
    xenos_gpu.graphics_interrupt = [](void *m, char *why, size_t why_size) {
        return static_cast<core *>(m)->graphics_interrupt(why, why_size);
    };
    xenos_gpu.vblank_seen = [](void *m, u64 at) { static_cast<core *>(m)->note_blank_taken(at); };
    xenos_gpu.ana_write = [](void *m, u32 reg, u32 value) {
        auto &smc = static_cast<core *>(m)->smc;
        smc.ana[reg] = value;
        smc.ana_written[reg] = true;
        report_unmodelled("xbox360 SMC", "ANA register written (through XDVO): kept, no video output modelled (register)", reg);
    };
    xenos_gpu.interrupt = [](void *m, u32 mask, char *why, size_t why_size) {
        return static_cast<core *>(m)->gpu_interrupt(mask, why, why_size);
    };
    // Marking pages kept revokes them from the CPUs' mappings (the VM's tables): from the command processor's host
    // thread, an errand (in_gpu_vcpu); unmarking only clears bits.
    xenos_gpu.kept_pages = [](void *m, u32 begin, u32 end, bool on) {
        auto &k = *static_cast<core *>(m);
        if (!on || !k.gpu_errands_now()) return k.mark_kept(begin, end, on);
        k.in_gpu_vcpu(+[](const u64 *a) {
            reinterpret_cast<core *>(a[0])->mark_kept(static_cast<u32>(a[1]), static_cast<u32>(a[2]), true);
            return true;
        }, reinterpret_cast<u64>(&k), begin, end);
    };
    xenos_gpu.kept_page = [](void *m, u32 physical) { return static_cast<core *>(m)->kept_page(physical); };
    xenos_gpu.page_story = [](void *m, u32 physical, char *out, size_t size) { static_cast<core *>(m)->page_story(physical, out, size); };
    xenos_gpu.keep_pages = [](void *m, u32 begin, u32 end, u64 serial, std::vector<u32> *taken) {
        auto &k = *static_cast<core *>(m);
        if (!k.gpu_errands_now()) return k.mark_kept(begin, end, true, serial, taken);
        k.errand_taken.clear();
        k.in_gpu_vcpu(+[](const u64 *a) {
            auto *c = reinterpret_cast<core *>(a[0]);
            c->mark_kept(static_cast<u32>(a[1]), static_cast<u32>(a[1] >> 32), true, a[2], a[3] ? &c->errand_taken : nullptr);
            return true;
        }, reinterpret_cast<u64>(&k), begin | (u64{end} << 32), serial, taken != nullptr);
        if (taken) taken->insert(taken->end(), k.errand_taken.begin(), k.errand_taken.end());
    };
    xenos_gpu.take_back = [](void *m, u32 begin, u32 end) { return static_cast<core *>(m)->take_back(begin, end); };
    xenos_gpu.cp.port.kept_bits = kept_bits.data();
    xenos_gpu.cp.port.kept_serials = kept_serials.data();
    XENOS::set_kept_bits(kept_bits.data());
    xenos_gpu.memory_written = [](void *m) {
        static_cast<core *>(m)->park_event_sources[0].fetch_add(1, std::memory_order_relaxed);
        static_cast<core *>(m)->note_event();
        static_cast<core *>(m)->wait_gpu_wrote();
    };
    boot_stand_in();
}

// On the command processor's host thread: `fn` run by its vCPU inside the VM, waited for (gpu_vm_errand). Anywhere
// else, run here.
bool core::gpu_errands_now() const {
    // XBOX360_GPU_ERRAND=0 (a test switch): run here even on the host thread, as before (it corrupts memory).
    static const bool errands = !(test_env("XBOX360_GPU_ERRAND") && test_env("XBOX360_GPU_ERRAND")[0] == '0');
    return errands && tls_gpu_host && gpu_on_host.load(std::memory_order_acquire);
}

bool core::in_gpu_vcpu(bool (*fn)(const u64 *args), u64 a0, u64 a1, u64 a2, u64 a3) {
    if (!gpu_errands_now()) {
        const u64 args[4]{a0, a1, a2, a3};
        return fn(args);
    }
    gpu_errand.fn = fn;
    gpu_errand.args[0] = a0, gpu_errand.args[1] = a1, gpu_errand.args[2] = a2, gpu_errand.args[3] = a3;
    gpu_errand.done.store(false, std::memory_order_relaxed);
    gpu_errand.posted.store(true, std::memory_order_release);
    g_cpu_workers.wake(g_cpu_workers.host, GPUT);
    std::unique_lock held(free_bells[GPUT].lock);
    free_bells[GPUT].cv.wait(held, [&] { return gpu_errand.done.load(std::memory_order_acquire); });
    return gpu_errand.result;
}

// The host memory layer takes RAM when it can: on EL1, where the adapter prepared its windows
// (el1::prepare_x360_memory), or in a process with 4 KB pages. It refuses elsewhere (16 KB pages
// in process), and RAM is an allocation of the machine's own.
bool core::take_ram_into_layer() {
    if (test_env("XBOX360_NO_HOST_LAYER")) return false;
    PPC::host_mmu::client c{};
    c.host_dispatch = true;
    c.opaque = this;
    c.fallback = [](void *, u8) -> void * { return PPC::ci::engine::miss_p(); };
    // A window fault: the cached interpreter's (a RAM page it maps, or an exit at the instruction).
    c.fault = [](void *opaque, u32 linear, bool write, bool outside, const u64 *gprs, const u64 *simd, u64 pc, u64 *) {
        return static_cast<core *>(opaque)->ci.window_fault(linear, write, outside, gprs, simd, pc);
    };
    // The layer copies the RAM it is given; fresh RAM is zero.
    std::unique_ptr<u8[], free_deleter> zero(static_cast<u8 *>(std::calloc(RAM_SIZE, 1)));
    u8 *layer_ram{};
    if (!zero || !PPC::host_mmu::setup(c, zero.get(), static_cast<u32>(RAM_SIZE), &layer_ram)) return false;
    ram = layer_ram;
    ram_in_layer = true;
    // The RAM write log (helpers/ram_write_log.h): pages the GPU's command processor read from (its
    // textures) armed read-only where the guest writes them, so a later read knows unchanged memory
    // without hashing it again. Stores from inside the VM are caught by the layer; the renderer's
    // own (host-thread) stores are noted. XBOX360_RAM_WRITE_LOG=0: off.
    const char *log_setting = test_env("XBOX360_RAM_WRITE_LOG");
    if (!(log_setting && log_setting[0] == '0') && !jsm::g_ram_write_log.active()) {
        jsm::g_ram_write_log.attach(ram, RAM_SIZE,
            {this,
             [](void *, uint64_t *bits, size_t pages, bool *all) {
                 // Another thread's stores to an armed page are folded in as written, page by page.
                 (void)PPC::host_mmu::write_log_take_foreign();
                 *all = false;
                 return PPC::host_mmu::write_log_fetch(bits, pages);
             },
             // Its re-arm edits the VM's page tables: from the command processor's host thread, by its vCPU (in_gpu_vcpu).
             [](void *self, const uint64_t *bits, size_t pages) {
                 return static_cast<core *>(self)->in_gpu_vcpu(+[](const u64 *a) {
                     return PPC::host_mmu::write_log_reprotect(reinterpret_cast<const uint64_t *>(a[0]), static_cast<size_t>(a[1]));
                 }, reinterpret_cast<u64>(bits), pages);
             },
             true}); // armed marks: a page trusted only while armed (in effect on every vCPU) and unwritten
    }
    return true;
}

void core::setup_ci() {
    PPC::ci::machine m{};
    m.opaque = this;
    // The kernel's idle loop stays the CI's free running: its cells charge the budget, so a chunk
    // spinning there ends within FREE_CHUNK and the next turn parks the thread (idle_parked).
    m.charged = [](void *opaque, u64 ea) {
        return static_cast<core *>(opaque)->idle_parking && idle_top_of(ea);
    };
    // The registers native code may do itself (jit::io_spec), free running: each thread's task
    // priority at the interrupt controller (+0x08 of its block, doublewords: the kernel's IRQL, read
    // and written millions of times a second), and the audio engines' positions (+0x4, words: the
    // audio driver polls them). Found by the access's translation now; forgotten at any change.
    m.native_io = [](void *opaque, PPC::core &c, u64 ea, u32 size, bool store, PPC::jit::io_spec &s) {
        auto *self = static_cast<core *>(opaque);
        // (The pages are looked up a second time for the note. Where the core's other thread wrote the TLB meanwhile, the note may
        // name a place the cell was not made for: made again. A write after the second look finds the note: mapping_changed.)
        for (u32 tries = 0; tries < 4; ++tries) {
            const u32 *const step = &c.shared->tlb_sync.sequence, was = __atomic_load_n(step, __ATOMIC_ACQUIRE);
            s = {};
            if (!self->native_register(c, ea, size, store, s)) return false;
            for (u32 r = 0; r < s.count; ++r) self->note_spec_page(c, s.ea + u64{r} * s.ea_stride);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (__atomic_load_n(step, __ATOMIC_ACQUIRE) == was) return true;
        }
        return false;
    };
    m.code_page = [](void *opaque, PPC::core &, u64 ea, u32 &physical) {
        auto *self = static_cast<core *>(opaque);
        const translation t = self->translate(ea, access::fetch);
        if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) return false;
        physical = static_cast<u32>(t.physical);
        return true;
    };
    m.ram = [](void *opaque) -> const u8 * { return static_cast<core *>(opaque)->ram; };
    // The regime: what decides an effective address's code. Every translation change is a new
    // generation (they are rare: about 265 in the 4532 boot); the thread's own SLB is in it by its
    // number; and the MSR bits the blocks depend on.
    m.key = [](void *opaque, const PPC::core &c) -> u64 {
        const u64 msr = c.regs.msr;
        const u64 bits = ((msr & PPC::MSR_SF) ? 16 : 0) | ((msr & PPC::MSR_HV) ? 8 : 0) | ((msr & PPC::MSR_PR) ? 4 : 0) |
                         ((msr & PPC::MSR_IR) ? 2 : 0) | ((msr & PPC::MSR_DR) ? 1 : 0);
        return (static_cast<core *>(opaque)->mapping_changes << 16) | (static_cast<u64>(c.regs.pir) << 8) | bits;
    };
    // The calling host thread's own context, aperture and window (its vCPU record in the layer): with
    // the threads on host threads of their own, a machine-wide copy would be another's.
    m.select = [](void *opaque, u64 key) -> u8 * {
        // (follows_mappings counts on it: a trace built translated would run at the same addresses in real mode.)
        if (!(key & 16) && !(key & 2) && static_cast<core *>(opaque)->kernel_runs.load(std::memory_order_relaxed))
            report_unmodelled("xbox360 memory", "32-bit code with instruction translation off after the boot: traces built translated are not told apart from its own");
        return PPC::host_mmu::select_context(key) ? PPC::host_mmu::aperture() : nullptr;
    };
    m.publish = [](void *opaque, u32 ea, u32 physical, void *p) {
        return PPC::host_mmu::publish_if(PPC::host_mmu::HOT_BANK, ea, physical, p, [](void *o, u32 linear, u32 at) {
            auto *self = static_cast<core *>(o);
            const u64 pc = self->cpu().regs.pc; // (what is published is the block at the PC)
            return static_cast<u32>(pc) != linear || self->translation_stands(pc, access::fetch, at);
        }, opaque) != nullptr;
    };
    m.window = [](void *) -> u8 * { return PPC::host_mmu::window(); };
    // Translated 32-bit code, the kernel up (code_mapping_changed): titles' and the kernel's. The hypervisor's is 64-bit, much of it
    // in real mode, at addresses the same as others' in their low 32 bits: its traces check.
    m.follows_mappings = [](void *opaque, const PPC::core &c, bool sf) {
        const auto *self = static_cast<const core *>(opaque);
        return !sf && (c.regs.msr & PPC::MSR_IR) && !(c.regs.msr & PPC::MSR_SF) && self->ram_in_layer && self->kernel_runs.load(std::memory_order_relaxed);
    };
    // Key folding (ppc_ci.cpp folds) is exact while real mode's HRMOR is in RAM's hashed or
    // encrypted view, where every key is the same RAM (classify), and no TLB entry of VSID 0 could
    // take an address below 256 MB elsewhere (translate; CB and CD map real mode so, and once the kernel runs none does:
    // kernel_runs), as a keyed one never is. Folding regardless hung CD at POST 61. XBOX360_NO_KEY_FOLD=1: none folds
    // (keyed PCs single-stepped, as before).
    if (!test_env("XBOX360_NO_KEY_FOLD"))
        m.fold_keys = [](void *opaque, const PPC::core &c) {
            const u64 view = (c.shared->hrmor >> 40) & 3;
            const bool in_view = view == 1 || view == 3,
                       no_vsid0 = c.shared->tlb_vsid0 == 0 ||
                                  (static_cast<core *>(opaque)->kernel_runs.load(std::memory_order_relaxed) && real_mode_tlb() != REAL_MODE_TLB_CHECK);
            // Counted for chains entered in real mode (the profile's "real mode's chains"); asked at
            // every entry since 2026-12-12 (ppc_ci.cpp engine::run).
            if (~c.regs.msr & (PPC::MSR_IR | PPC::MSR_DR))
                fold_gate_counts[in_view && no_vsid0 ? 0 : !in_view ? 1 : 2].fetch_add(1, std::memory_order_relaxed);
            return in_view && no_vsid0;
        };
    m.keys_settled = [](void *opaque) { return static_cast<core *>(opaque)->kernel_runs.load(std::memory_order_relaxed); };
    m.mode_facts = [](void *opaque, u64 key, PPC::jit::mode_entry &entry) {
        const auto *self = static_cast<core *>(opaque);
        PPC::host_mmu::context_facts facts;
        if (key >> 16 != self->mapping_changes || !PPC::host_mmu::current_context_facts(key, facts)) return false;
        entry.moved = facts.moved, entry.changes = key >> 16, entry.changes_at = &self->mapping_changes;
        entry.context = facts.context, entry.record = facts.record, entry.last_use = facts.last_use;
        static_assert(sizeof entry.mirrors == sizeof facts.mirrors);
        std::memcpy(entry.mirrors, facts.mirrors, sizeof facts.mirrors);
        return true;
    };
    // Plain RAM only, and a write only where it would not be reported (a read-only real-mode entry
    // is written with a report, which the interpreter's path makes).
    m.code_page_first = [](void *opaque, u32 page) { static_cast<core *>(opaque)->scan_code_page(page); };
    m.data_page = [](void *opaque, PPC::core &, u64 ea, bool write, u32 &physical) {
        auto *self = static_cast<core *>(opaque);
        const translation t = self->translate(ea, write ? access::write : access::read);
        if (t.what != translation::kind::ram || (t.physical | 0xfff) >= RAM_SIZE || (write && !t.writable)) return false;
        // A page a resolve kept on the GPU holds newer bytes of: not mapped; the interpreter takes
        // the access, which puts them into RAM first (bytes_at), outside the CI's lock.
        if (self->kept_page(static_cast<u32>(t.physical))) return false;
        physical = static_cast<u32>(t.physical);
        self->map_epoch[self->cpu().regs.pir] = t.epoch;
        return true;
    };
    // A storage interrupt native code's access raises, taken at the site (core::data_fault): the fault handler delivers it and
    // the chain goes on at the guest's handler, not by leaving native code to run the instruction again in the interpreter, whose
    // throw of it cost ~12 VM exits for the unwinder each. XBOX360_FAULT_DIRECT=0: the interpreter's, as before. Tomb Raider's
    // stall at frame ~2,775, which a fast fault opens, is its streamer's, with reads answered at once: its title gets the
    // drive's own pace (disc_drive_timing).
    if (!(test_env("XBOX360_FAULT_DIRECT") && test_env("XBOX360_FAULT_DIRECT")[0] == '0'))
        m.data_fault = [](void *opaque, PPC::core &c, u64 ea, bool write) { return static_cast<core *>(opaque)->data_fault(c, ea, write); };
    m.data_would_fault = [](void *opaque, PPC::core &, u64 ea, bool write) {
        return static_cast<core *>(opaque)->translate(ea, write ? access::write : access::read).what == translation::kind::fault;
    };
    m.device = [](void *opaque, PPC::core &, u64 ea, bool write) {
        const translation t = static_cast<core *>(opaque)->translate(ea, write ? access::write : access::read);
        // XBOX360_DEMOTE_TRACE=1: what the access reached, for the CI's line after it.
        static const bool trace = test_env("XBOX360_DEMOTE_TRACE") != nullptr;
        if (trace && t.what == translation::kind::other)
            std::fprintf(stderr, "[demote] %016llx reaches physical %016llx\n", static_cast<unsigned long long>(ea), static_cast<unsigned long long>(t.physical));
        return t.what == translation::kind::other;
    };
    // Not a page marked kept since data_page looked (mark_kept marks it, then revokes its mappings): mapped after that
    // revoke, the CPU's stores went past the trap, and the resolve's release put its older bytes over them.
    m.map = [](void *opaque, u32 linear, u32 physical, bool write) {
        struct asked {
            core *self;
            u32 linear;
            bool write;
        } what{static_cast<core *>(opaque), linear, write};
        return PPC::host_mmu::map_page_if(linear, physical, write, [](void *o, u32 at) {
            const auto &[self, ea, store] = *static_cast<asked *>(o);
            return !self->kept_page(at) && (self->map_epoch[self->cpu().regs.pir] == self->xlat_epoch.load(std::memory_order_acquire) ||
                                            self->translation_stands(ea, store ? access::write : access::read, at));
        }, &what);
    };
    m.invalidate_code = [](void *, u32 page) { PPC::host_mmu::invalidate_code(page); };
    m.io_read = [](void *opaque, PPC::core &, u64 ea, u32 size, u64 &value) {
        translation t{};
        return static_cast<core *>(opaque)->load_checked(ea, size, access::read, value, t);
    };
    m.io_write = [](void *opaque, PPC::core &, u64 ea, u32 size, u64 value) {
        translation t{};
        return static_cast<core *>(opaque)->write_checked(ea, size, value, t);
    };
    ci.m = m;
    ci.make_room();
}

void core::note_event() {
    park_events.fetch_add(1, std::memory_order_seq_cst);
    // Each parked thread rung once: the first event ends its park.
    if (parked.load(std::memory_order_seq_cst))
        for (u32 m = parked.exchange(0, std::memory_order_seq_cst); m; m &= m - 1) free_wake(static_cast<u32>(std::countr_zero(m)));
}

// The GPU wrote memory the CPU can see (a fence, its read pointer): the threads waiting in a loop look at their bytes.
void core::wait_gpu_wrote() {
    for (u32 m = wait_parked.load(std::memory_order_seq_cst); m; m &= m - 1) free_wake(static_cast<u32>(std::countr_zero(m)));
}

// The graphics interrupt (the display's vertical blank): the Xenos bridge's graphics routing
// (+0x104004C, the kernel's code 0x42: bit 31 on, the target threads' mask in bits 8-13, the vector
// divided by 4 in bits 0-5; 1888's 0x80000496, vector 0x58 at thread 2, its handler 0x8009DAC0).
bool core::graphics_interrupt(char *why, size_t why_size) {
    u32 route = 0;
    // Not yet written, the routing reads as power-on 0 (inferred), its enable off.
    xenos_bridge.peek(0x104004c, route);
    // (The lowest of the threads named takes it by its own timer from now on: takes_blanks.)
    blank_thread.store(route >> 31 && ((route >> 8) & 0x3f) ? static_cast<u32>(std::countr_zero((route >> 8) & 0x3f)) : ~0u, std::memory_order_relaxed);
    if (!(route >> 31)) {
        // The routing's enable (bit 31) off: the interrupt goes nowhere. Free running, the kernel's
        // mask and routing writes and a vertical blank can meet in any order; taking turns, they
        // never did.
        report_unmodelled("xbox360 Xenos", "the graphics interrupt raised while its routing (+0x104004C) is disabled or not yet written: dropped (inferred: bit 31 its enable, 0 at power-on)");
        return true;
    }
    interrupt_wakes(iic.raise(static_cast<u8>((route & 0x3f) << 2), (route >> 8) & 0x3f));
    return true;
}

// Xenos's command processor interrupting the CPUs an INTERRUPT packet names (a bit per hardware
// thread): each through its own XPS routing on the Xenos bridge (+0x1040058 + 4n, the kernel's code
// 0x45 + n: bit 31 on, the target threads' mask in bits 8-13, the vector divided by 4 in bits 0-5;
// 1888's are vector 0x54 at thread n). The 1888 kernel connects its per-CPU handler there
// (0x8009DC50, from 0x800DE8AC), whose DPC calls Direct3D's callback with source 1 (the command
// stream's); its graphics handler (0x8009DAC0, vector 0x58 on thread 2, +0x104004C) calls it with 0.
bool core::gpu_interrupt(u32 cpu_mask, char *why, size_t why_size) {
    for (u32 n = 0; n < 6; ++n) {
        if (!(cpu_mask & (1u << n))) continue;
        u32 route = 0;
        if (!xenos_bridge.peek(0x1040058 + 4 * n, route) || !(route >> 31)) {
            std::snprintf(why, why_size, "Xenos CP: INTERRUPT (%08x) to thread %u, whose XPS interrupt is not routed (+0x%x %08x)", cpu_mask, n,
                          0x1040058 + 4 * n, route);
            return false;
        }
        interrupt_wakes(iic.raise(static_cast<u8>((route & 0x3f) << 2), (route >> 8) & 0x3f));
    }
    report_unmodelled("xbox360 Xenos", "the command processor's INTERRUPT: each named thread's XPS routing (+0x1040058 + 4n) raised");
    return true;
}

#include "run/frame.inc" // finish_frame: the machine run to the display's next frame; the picture; the on-screen stats

#include "run/profile.inc" // XBOX360_GUEST_PROFILE: where the guest's and the host's time goes over a stretch of frames

u32 core::step_master(u32 cycles) {
    run_cpu(cycles);
    return 0;
}

void core::get_framevars(framevars &out) {
    out = {};
    out.master_frame = frames;
    out.master_cycle = machine_cycles;
}

// A wired controller in the first front USB port from power-on, as a console is played: the
// dashboard's first-run setup waits for one.
bool core::populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) {
    const hardware_catalog &catalog = get_hardware_catalog();
    const device_type_description *controller = catalog.find_device_type({"xbox360.controller"});
    if (!controller) {
        error.kind = SEK_unknown_device_type;
        error.item_id = "xbox360.controller";
        error.message = "Xbox 360 controller type is not registered";
        return false;
    }
    device_instance *pad = session.create_independent_device(*controller, 0, error);
    return pad && session.attach(root_device_id, {"usb.front.1"}, pad->id, {"usb"}, DR_attached, error);
}

// The settings options, applied at power-on (core::reset) and when changed before the first frame.
void core::option_changed(const char *key, i32 value) {
    if (!std::strcmp(key, "xbox360_timing")) {
        if (timing_forced) return;
        const bool wanted = value == 1;
        if (wanted != real_time) {
            if (!wanted) free_stop();
            real_time = wanted;
            if (real_time) real_time_start();
            std::fprintf(stderr, "[xbox360] timing now %s (frame %llu)\n", real_time ? "real time" : "fixed",
                         static_cast<unsigned long long>(frames));
        }
        return;
    }
    if (!std::strcmp(key, "xbox360_refresh")) {
        refresh_choice = value;
        apply_refresh();
        return;
    }
    if (!std::strcmp(key, "xbox360_gpu_timing")) {
        if (value < 0 || value > 2) return;
        gpu_timing_option = value;
        apply_gpu_timing();
        return;
    }
    if (!std::strcmp(key, "xbox360_drive_timing")) {
        if (value >= 0 && value <= 2) drive_timing_option = value;
        apply_drive_timing();
        return;
    }
    if (!std::strcmp(key, "xbox360_unready_draws")) {
        if (value >= 0 && value <= 1) xenos_gpu.cp.leave_out_unready.store(value == 1, std::memory_order_relaxed);
        return;
    }
    if (!std::strcmp(key, "xbox360_poll_park")) {
        if (value >= 0 && value <= 1) poll_park_option = value;
        apply_poll_park();
        return;
    }
    static constexpr struct { const char *key; i32 console_settings::*field; i32 last; } settings[] = {
        {"xbox360_settings", &console_settings::apply, 1},
        {"xbox360_language", &console_settings::language, 10},
        {"xbox360_time_zone", &console_settings::time_zone, 1},
        {"xbox360_video", &console_settings::video, 2},
        {"xbox360_sign_in", &console_settings::sign_in, 1},
        {"xbox360_start_up", &console_settings::start_up, 2}};
    for (const auto &setting : settings)
        if (!std::strcmp(key, setting.key) && value >= 0 && value <= setting.last) {
            console_options.*setting.field = value;
            if (!frames && firmware_ready) apply_console_options();
        }
}

// The poll park on or off (its option, and what this machine allows). On: the store-conditional wake
// wired, before any code is built where it is on from the start (code built while it was off has no wake
// call: its parks end at their word's look, every poll_check, until the machine starts again). Off: no
// thread parks from then on; native code's wake calls stay, inert (nothing parked).
void core::apply_poll_park() {
    const bool was = poll_park;
    poll_park = poll_park_allowed && poll_park_option;
    if (poll_park && PPC::store_wake_ctx != this) {
        PPC::store_wake_ctx = this;
        PPC::store_wake = [](void *self, u64 ea) { static_cast<core *>(self)->poll_store_wake(ea); };
        PPC::store_wake_mask = &poll_parked;
    } else if (!poll_park && !frames && PPC::store_wake_ctx == this) {
        // Off before the machine runs: no wake calls built at all (a test of the machine without them).
        PPC::store_wake_mask = nullptr;
        PPC::store_wake_ctx = nullptr;
    }
    if (was != poll_park && frames) std::fprintf(stderr, "[xbox360] poll park %s\n", poll_park ? "on" : "off");
}

void core::apply_gpu_timing() {
    constexpr i32 INSTANT = 1; // (0, Automatic: this computer's)
    const i32 game = gpu_timing_game.load(std::memory_order_relaxed);
    if (const bool waits = (game ? game : gpu_timing_option.load(std::memory_order_relaxed)) != INSTANT; xenos_gpu.cp.chip_waits_on.exchange(waits, std::memory_order_acq_rel) != waits)
        std::fprintf(stderr, "[xbox360] GPU timing: %s%s (frame %llu)\n", waits ? "this computer's" : "simulated, instant", game ? " (this game's setting)" : "",
                     static_cast<unsigned long long>(frames));
}

void core::set_gpu_timing_game(i32 value) {
    if (gpu_timing_game.exchange(value, std::memory_order_relaxed) != value) apply_gpu_timing();
}

void core::apply_drive_timing() {
    const i32 was = drive_timing_mode;
    drive_timing_mode = title_drive_timing >= 0 ? title_drive_timing : drive_timing_option;
    static const char *const names[3] = {"instant", "fast", "realistic"};
    if (drive_timing_mode != was)
        std::fprintf(stderr, "[xbox360] DVD timing %s%s\n", names[drive_timing_mode], title_drive_timing >= 0 ? " (the title's)" : "");
}

// The display's rate ("xbox360_refresh"): 0 the programmed mode's (NTSC's 60000/1001 Hz, PAL's 50),
// 1 59.94 Hz (60000/1001), 2 60 Hz, 3 50 Hz, in frame lengths of 3.2 GHz cycles; set at once, the
// display's frames restarted there. XBOX360_REFRESH (Hz, a decimal or a fraction such as 60000/1001)
// sets any rate in its place.
void core::apply_refresh() {
    u64 num = 0, den = 0;
    switch (refresh_choice) {
    case 1: num = GPU::core::NTSC_FRAME_NUM, den = GPU::core::NTSC_FRAME_DEN; break;
    case 2: num = 160'000'000, den = 3; break;
    case 3: num = GPU::core::PAL_FRAME_NUM, den = GPU::core::PAL_FRAME_DEN; break;
    default: break;
    }
    if (const char *env = test_env("XBOX360_REFRESH")) {
        // Hz as a fraction a/b (b 1 for a decimal, its digits after the point as a power of ten):
        // a frame of 3.2e9 * b / a cycles, reduced.
        char *end{};
        u64 a = std::strtoull(env, &end, 10), b = 1;
        if (*end == '/') b = std::strtoull(end + 1, &end, 10);
        else if (*end == '.')
            for (const char *d = end + 1; *d >= '0' && *d <= '9' && b < 1'000'000; ++d) a = a * 10 + static_cast<u64>(*d - '0'), b *= 10;
        if (a && b && a <= 1000 * b) {
            num = 3'200'000'000ull * b;
            den = a;
            const u64 g = std::gcd(num, den);
            num /= g, den /= g;
            while (den >= 65536) num = (num + 1) / 2, den /= 2; // too fine a fraction: near enough
            std::fprintf(stderr, "[xbox360] XBOX360_REFRESH=%s: a frame of %llu/%llu cycles, %.6f Hz\n", env,
                         static_cast<unsigned long long>(num), static_cast<unsigned long long>(den), 3.2e9 * den / num);
        } else {
            std::fprintf(stderr, "[xbox360] XBOX360_REFRESH=%s: not a rate in Hz (a number up to 1000, or a fraction a/b): ignored\n", env);
        }
    }
    xenos_gpu.set_rate(num, den);
}

// The options' settings written into the flash's MobileB.dat (xbox360_settings.cpp), where the
// kernel reads them, with the dashboard's first-run setup marked done.
void core::apply_console_options() {
    // The cable: component (HD) or composite (libxenon's codes 0Ch and 57h; the kernel's type in
    // bits 2-4), whatever the settings choice.
    smc.av_pack = console_options.video == 0 ? 0x0c : 0x57;
    host_time_zone zone{};
    std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    const bool zone_known = query_host_time_zone(local.tm_year + 1900, zone);
    char language[3]{};
    const bool language_known = query_host_language(language);
    console_options.profile = console_options.sign_in == 1 ? start_profile() : 0;
    console_settings written = console_options;
    if (!start_title_path.empty()) written.start_up = 2; // the title starts from the dashboard (start_title_call)
    char why[200];
    if (!apply_console_settings(nand_physical, nand, written, zone_known ? &zone : nullptr,
                                language_known ? language : nullptr, why, sizeof why) &&
        why[0])
        std::fprintf(stderr, "[xbox360] settings not written: %s\n", why);
}
} // namespace XBOX360
