#pragma once
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <span>
#include <string_view>
#include <thread>
#include <vector>
#include "helpers/console_diagnostics.h"
#include "helpers/sys_interface.h"
#include "component/cpu/x86/x86.h"
#include "component/gpu/nvxx/nvxx.h"
#include "component/misc/ata/optical_timing.h"
#include "component/misc/uart8250/uart8250.h"
#include "component/net/link.h"
#include "component/timing/dynamic_clock.h"
#include "component/timing/dynamic_host.h"
#include "component/timing/dynamic_service.h"
#include "component/timing/split_clock.h"
#include "component/usb/ohci.h"
#include "xbox_boot_diag.h"
#include "xbox_acpi.h"
#include "xbox_ide.h"
#include "xbox_diagnostics.h"
#include "xbox_eeprom.h"
#include "xbox_frame_stats.h"
#include "xbox_hypertransport.h"
#include "xbox_ide_pci.h"
#include "xbox_lpc.h"
#include "xbox_nic.h"
#include "xbox_pit.h"
#include "xbox_rtc.h"
#include "xbox_smbus.h"
#include "xbox_titles.h"
#include "apu/pci.h"
#include "apu/host.h"
#include "apu/hle_freeverb.h"
#include "apu/xbox_aci.h"
#include "apu/xbox_apu.h"
#include "gpu/xbox_gpu.h"
#include "xbox_agp.h"
#include "usb/xbox_controller.h"
#include "usb/pci.h"

namespace XBOX {
struct core final : jsm_system {
    explicit core(const system_config &config);
    ~core() override;
    void configure_timing(const system_config &config);
    void configure_cpu(const system_config &config);
    bool install_aperture();
    void (*media_inserted)(core &){};
    u8 *ram_data() { return shared_ram ? shared_ram : ram.data(); }
    const u8 *ram_data() const { return shared_ram ? shared_ram : ram.data(); }
    u8 *host_ram_data() { return host_ram ? host_ram : ram_data(); }
    alignas(4096) u8 fpu_guard[4096]{};
    alignas(4096) u8 service_checkpoint[4096]{};
    X86::core<X86::v80686_p3> cpu;
    [[nodiscard]] u8 *checkpoint_page() {
        return service_checkpoint + sizeof service_checkpoint == reinterpret_cast<u8 *>(&cpu) ? service_checkpoint : nullptr;
    }
    [[nodiscard]] u8 *fpu_guard_page() {
        return fpu_guard + sizeof fpu_guard == service_checkpoint ? fpu_guard : nullptr;
    }
    static constexpr u32 ram_size = 64 * 1024 * 1024;
    static constexpr u32 dram_window_size = 128 * 1024 * 1024;
    // Unpopulated upper bank: no storage.
    static constexpr u8 absent_ram_byte = 0xff;
    std::vector<u8> ram;
    std::vector<u8> flash;
    std::array<u8, 512> mcpx{};
    bool firmware_ready{}, mcpx_visible{true};
    bool chain_unavailable{};
    bool serial_enabled{};
    bool honest_fences{};
    u8 forced_fences{};
    void apply_fence_policy();
    // What the game sees the GPU take: no time, a console's over its commands, or what this computer's GPU takes over
    // its drawing (honest fences), which a fixed clock has no measure of. Automatic: the title's own, or by the timing.
    std::atomic<gpu_timing> gpu_timing_option{gpu_timing::automatic}, title_gpu_timing{gpu_timing::automatic};
    std::atomic<bool> gpu_timing_changed{};
    gpu_timing gpu_timing_in_use{gpu_timing::automatic};
    [[nodiscard]] gpu_timing gpu_timing_now() const;
    void apply_gpu_timing_change();
    UART8250::core uart;
    LPC lpc{this};
    PIT pit{this};
    RTC rtc{this};
    // CPU ticks, hundredths of a 733 MHz cycle.
    static constexpr u64 timing_hz = TIMING::split_clock::board_hz;
    static constexpr u64 cpu_tick_hz = 73'300'000'000ull;
    void advance_gpu(u64 now);
    u64 gpu_deadline() const;
    // The SMC's interrupt: its reasons latch and EXTSMI# (GPE0 status bit 1) raises SCI.
    void raise_smc_interrupt(u8 reasons);
    void move_tray(bool open);
    ACPI acpi{this};
    u32 pci_address{};
    u32 lpc_bar{1};
    u16 lpc_command{};
    HT::endpoint host_link, lpc_link;

    struct { u32 control_6c{}, aperture_control{}; u8 written{}; } host_boot;
    // 60/B4 are read before being written.
    static constexpr std::array<u8, 5> lpc_boot_offsets{0x4c, 0x60, 0x9c, 0xb4, 0x8c};
    struct { std::array<u32, 5> controls{}; u8 written{}; } lpc_boot;
    static constexpr std::array<u8, 4> dram_boot_offsets{0x40, 0x44, 0x5c, 0x6c};
    struct { std::array<u32, 4> controls{}; u8 written{}; } dram_pci;
    // Firmware uses these ordinary PCI interrupt-line bytes as RAM-test
    // scratch storage before the live OHCI functions are configured.
    std::array<USB::pci_config, 2> usb_pci;
    std::array<::USB::OHCI::core, 2> usb;
    bool usb_memory_offset(u32 address, u32 width, u8 &unit, u32 &offset) const;
    void update_usb_irq(u8 unit);
    // Each operational controller runs a frame every millisecond.
    static bool bus_master_read(void *opaque, u32 address, void *data, u32 size);
    static bool bus_master_write(void *opaque, u32 address, const void *data, u32 size);
    ::USB::OHCI::memory usb_memory();
    u64 usb_deadline() const;
    void advance_usb(u64 now);
    // Its HcControl may start or stop the controller's frames.
    void usb_state_changed(u8 unit, bool was_operational);
    // The launch console's internal USB daughterboard: a four-port hub on USB0's root port 1,
    // whose ports 3, 4, 1 and 2 are the front controller ports 1-4.
    ::USB::hub internal_hub{0x045e, 0x0287, 4, 0, false};
    static constexpr std::array<std::string_view, 4> controller_port_ids{"controller.1", "controller.2", "controller.3", "controller.4"};
    std::array<USB::controller_port, 4> controller_ports{};
    bool populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) override;
    IDE::pci_config ide_pci;
    IDE::channel ata;
    NVNET::pci_config net_pci;
    NVNET::mac net;
    NET::link nic_link;
    NET::link *network_link() override { return &nic_link; }
    std::atomic<i32> network_request{-1};
    u8 network_mode{};
    NVNET::mac::memory nic_memory();
    void nic_transmit();
    void advance_nic();
    void apply_network_request();
    AUDIO::aci_pci_config aci_pci;
    AUDIO::apu_pci_config apu_pci;
    APU::core apu;
    ACI::core aci;
    bool aci_memory_offset(u32 address, u32 width, u32 &offset) const;
    bool aci_io_offset(u16 port, u32 width, u32 &offset) const;
    void update_aci_irq();
    bool service_aci();
    void advance_aci(u64 now);
    void advance_aci_streams(u64 now);
    u64 aci_deadline() const;
    void aci_tap(u32 physical, const u8 *bytes, u32 count);
    void push_dsp_output(const u8 *bytes, u32 count);
    [[nodiscard]] bool aci_pcm_ring_contains(u32 physical, u32 bytes) const;
    bool service_apu();
    bool service_front_end(u64 now);
    bool front_end_pass();
    bool process_voice_frame();
    void publish_voice_frame();
    bool apu_hold_frame(u64 step);
    u64 apu_frame_deadline() const;
    bool walk_idle_voices(bool fresh);
    bool bootstrap_apu();
    // Audio DSPs "Symphony": with the DSPs off, the built-in reverb fed by the effect sends.
    std::atomic<bool> symphony_reverb{false};
    void advance_apu(u64 now);
    bool service_apu_dma(DSP56300::core &dsp, u64 now);
    bool run_dsps(u64 end);
    void start_dsp_frame(u64 end, bool ep_frame);
    void start_dsp_worker();
    void stop_dsp_worker();
    void dsp_worker_main();
    void dsp_worker_idle(u64 seen);
    void run_dsp_job(const APU::dsp_worker::job &job);
    void post_dsps(u64 end);
    void close_dsp_pages();
    void post_dsp_frame(u64 end, bool ep_frame, bool rendering);
    void push_dsp_job(const APU::dsp_worker::job &job);
    void dsp_join();
    void dsp_joined();
    void find_dsp_pages();
    void find_dsp_ring();
    bool dsp_page_touched(u32 physical, u32 bytes);
    [[nodiscard]] bool dsp_tables_changed();
    void check_dsp_tables();
    [[nodiscard]] bool dsp_output_unread(u32 stream, u32 physical, u32 bytes) const;
    bool dsp_worker_transfer(DSP56300::core &dsp, bool fifo, u32 offset, u8 *bytes, u32 length, bool write, u64 ticks);
    [[nodiscard]] static bool apu_offset_of_dsps(u32 offset);
    void publish_pending_pages();
    u64 apu_deadline() const;
    bool apu_memory_offset(u32 address, u32 width, u32 &offset) const;
    APU::host apu_host;
    APU::hle_freeverb freeverb{};
    void set_apu_thread_host(void (*wait)(const volatile u64 *word, u64 seen, u32 us), void (*setup)() = nullptr,
                             bool (*nap)(u64 ticks) = nullptr,
                             void (*sleep)(const volatile u64 *word, u64 seen, u32 us) = nullptr,
                             void (*wake)(const volatile u64 *word) = nullptr);
    static bool apu_gets_thread(bool say);
    void start_apu_thread();
    void stop_apu_thread();
    void finish_apu_thread_work();
    void rebase_apu_thread();
    void reset_dsp_code();
    void apu_thread_main();
    [[nodiscard]] static bool on_apu_thread();
    static void apu_thread_is_this();
    void serve_apu_thread();
    void lock_apu();
    void unlock_apu();
    struct apu_lock {
        core &board;
        explicit apu_lock(core &b) : board(b) { board.lock_apu(); }
        ~apu_lock() { board.unlock_apu(); }
    };
    void lock_apu_state();
    void unlock_apu_state();
    struct apu_state_lock {
        core &board;
        explicit apu_state_lock(core &b) : board(b) { board.lock_apu_state(); }
        ~apu_state_lock() { board.unlock_apu_state(); }
    };
    [[nodiscard]] bool apu_access_free(u32 offset, bool write) const;
    [[nodiscard]] bool apu_write_stops_dsps(u32 offset) const;
    void apu_settle(u32 physical, u32 bytes, bool write);
    void apu_poll_sync();
    [[nodiscard]] bool apu_async() const { return apu_host.thread.async.load(std::memory_order_relaxed); }
    [[nodiscard]] bool apu_read_needs_no_sync(u32 offset) const;
    [[nodiscard]] static bool apu_store_reads_back(u32 offset);
    [[nodiscard]] bool apu_stores_with_effects_pending() const;
    [[nodiscard]] bool apu_read_queued(u32 offset, u8 width, u32 &value);
    void apu_sync_stores();
    void apu_sync_front_end();
    void apu_kick();
    void apu_push_store(u8 kind, u32 offset, u8 width, u32 value);
    void aci_store_async(u32 offset, u8 width, u32 value);
    bool apu_store_async(u32 offset, u8 width, u32 value);
    void apu_thread_service(u64 at);
    void apu_set_async(bool on);
    // Whether the APU's thread runs unsynchronized: uncapped timing only, and not while the DSP's host accesses are
    // logged (EMUSYNE_APU_HOST_LOG: the log keeps the CPU's order) or a test turns it off (XBOX_APU_ASYNC=0).
    [[nodiscard]] static bool apu_async_wanted(bool paced);
    void apu_poll_note(u32 key, u32 value);
    void apu_publish_horizon(u64 now);
    void apu_store(u32 physical, const void *data, u32 bytes);
    void apu_store_now(u32 physical, const void *data, u32 bytes);
    void apu_store_back(u32 physical, u32 seen, u32 value);
    [[nodiscard]] i32 apu_store_kind(u32 physical, u32 bytes) const;
    bool apu_post_code_store(u32 physical, u32 bytes);
    void apu_irq_changed();
    void publish_apu_lines(bool from_thread);
    void apu_fail(access_kind kind, u32 address, u32 value, u8 width);
    [[nodiscard]] bool apu_stopped() const { return stopped.valid || apu_host.thread.failed.load(std::memory_order_relaxed); }
    u64 apu_event() const;
    u64 aci_event() const;
    void advance_apu_work(u64 now);
    bool net_memory_offset(u32 address, u32 width, u32 &offset) const;
    SMBUS smbus{this};
    DIAGNOSTICS diagnostics{this};
    void advance_devices(u64 now);
    // An access to the APU or the ACI.
    void advance_for_audio_access(u64 now);
    struct device_dues { u64 rtc, pit, acpi, first; };
    [[nodiscard]] device_dues find_device_dues() const;
    void advance_devices_to(u64 now, const device_dues &due);
    [[nodiscard]] u64 device_deadline() const;
    AGP::bridge agp;
    AGP::port host_agp;
    GPU_PORT gpu_port{this};
    u32 host_dram_84{};
    u8 provisional_pci{};
    NVxx::core gpu{NVxx::nv2a, ram_size};
    u64 master_cycles{}, frames{};
    u64 cpu_ticks{};
    TIMING::split_clock cpu_clock{cpu_tick_hz};
    TIMING::cpu_slice cpu_slice;
    void skip_board_time(u64 board) {
        master_cycles = board;
        cpu_clock.rebase(board, cpu_ticks);
    }
    struct dynamic_timing : DYNAMIC::service {
        bool enabled{};
        bool live{};
        bool slice_active{};
        DYNAMIC::host_timer host;
        DYNAMIC::clock clock;
        u64 slice_idle_start{};
        u64 cpu_cycles{};
        u64 idle_wait_ticks{};
        u64 pace_wait_ticks{};
        bool in_place{true};
        bool timer_stop{};
        u64 lateness_sum{}, lateness_max{}, served{}, served_then_stopped{};
        u64 charge_pending{}, charged_cycles{};
        // Frames whose end had passed as their run began (run_frame): they returned at once, catching up.
        u64 frames_caught_up{}, frames_let_go{};
        // Vblanks by how late they were raised against their due time on the wall clock: under 0.25 ms, then each
        // bucket to twice the last (0.5, 1, 2, ... 32 ms), the last over 32 ms; and the latest.
        u64 vblank_late[9]{}, vblank_late_max{};
        u64 parks{}, park_voids{}, park_wait_ticks{}, park_board{}, slice_served{};
        u64 park_waited{};
        u32 last_park_eip{};
        u64 park_wakes{};
        bool park_woke_early{};
        bool woken{};
        u64 slice_gap_board{};
        bool idle_at_gap{}, gap_after_park{};
        u64 gap_charge_start{};
        i64 behind_code{}, behind_gaps{}, behind_frame_base{}, behind_at_idle{};
        u64 cpu_time{}, slice_serve_board{};
        u64 serve_total{};
        bool count_cycles{true};
        [[nodiscard]] bool cycles_counted() const { return paced || count_cycles; }
    } dynamic;
    [[nodiscard]] u64 cpu_time_now() const {
        if (!dynamic.slice_active) return dynamic.cpu_time;
        const u64 board = std::max(master_cycles, board_at(dynamic.host.counter()));
        const u64 in = board > dynamic.slice_board ? board - dynamic.slice_board : 0;
        return dynamic.cpu_time + in - std::min(in, dynamic.slice_serve_board);
    }
    std::atomic<i32> cpu_cycles_request{-1};
    void apply_cpu_cycles_request();
    static constexpr i64 dynamic_unbounded_deadline = DYNAMIC::service::unbounded_deadline;
    bool skip_frame_output{};
    bool exact_frame_output{true};
    std::atomic<bool> frontend_shows_renderer_display{false};
    [[nodiscard]] u64 board_at(u64 counter) const { return dynamic.clock.board_at(counter); }
    [[nodiscard]] u64 counter_at(u64 board) const { return dynamic.clock.counter_at(board); }
    [[nodiscard]] u64 now() const {
        if (dynamic.enabled) return dynamic.live ? std::max(master_cycles, board_at(dynamic.host.counter())) : master_cycles;
        return cpu_slice.now(cpu_clock, master_cycles, cpu.cpu_clock());
    }
    void schedule_deadline(u64 due);
    void dynamic_stop_now();
    void dynamic_refresh_tsc();
    void dynamic_host_work(u64 began);
    void dynamic_charge(u64 began);
    void dynamic_resume();
    // The frontend runs the machine again after stopping it: the next resume re-anchors the clock to now, so
    // the stop is not guest time. Any other gap between frames (a slow host frame) is guest time. Keyed on
    // play(), not pause(): play() comes while the machine is stopped, so the resume it marks follows the gap;
    // a pause() can land just before one last frame, whose resume would take it too early.
    std::atomic<bool> play_signaled{false};
    void play() override { play_signaled.store(true, std::memory_order_release); }
    void dynamic_suspend();
    void begin_dynamic_slice(u64 event_board);
    [[nodiscard]] bool pace_dynamic_slice();
    void end_dynamic_slice(bool idle, u64 idle_from = 0);
    bool park_wait_loop();
    u64 serve_in_place();
    void schedule_dynamic_slice();
    void print_dynamic_census() const;
    [[nodiscard]] u64 host_wait_ns() const override {
        const u64 hz = dynamic.host.counter_hz;
        return hz ? static_cast<u64>(static_cast<double>(dynamic.pacer.hold_ticks + dynamic.idle_wait_ticks) * 1e9 / static_cast<double>(hz))
                  : 0;
    }
    template<class Registers>
    u64 dynamic_timer_interrupt(u64 host_pc, u64 counter_now, bool generated_code, const Registers &registers,
                                bool guest_code = false) {
        dynamic.timer_stop = false;
        dynamic.woken = true;
#if defined(XBOX_DIAG)
        if (diagnostics.eip_census.enabled && frames >= diagnostics.eip_census.from_frame) [[unlikely]]
            diagnostics.eip_census.note(guest_code ? cpu.native_block_eip(host_pc) : generated_code ? 1u : 0u);
#endif
        if (!dynamic.slice_active || dynamic.pacing_wait) return 0;
        dynamic.interrupts++;
        if (guest_code && dynamic.in_place)
            if (const u64 next = serve_in_place()) return next;
        dynamic.timer_stop = true;
        using forced_exit = X86::core<X86::v80686_p3>::forced_exit;
        const forced_exit forced = cpu.force_scheduler_deadline(host_pc, generated_code, registers);
        if (forced == forced_exit::memory) next_deadline = 0;
        if (forced == forced_exit::retry) dynamic.retries++;
        else if (forced != forced_exit::already) dynamic.forced++;
#if defined(EMUSYNE_X64_PARA)
        if (!generated_code) return counter_now + dynamic.host.watchdog_ticks * 16;
#endif
        return counter_now + dynamic.host.watchdog_ticks;
    }

    [[nodiscard]] bool dynamic_in_place_wanted() const {
        return dynamic.in_place && dynamic.slice_active && !dynamic.pacing_wait && !cpu.dynamic_break_pending &&
               !stopped.valid;
    }

    template<class Registers>
    u64 dynamic_in_place(u64 host_pc, const Registers &registers) {
        return dynamic_timer_interrupt(host_pc, dynamic.host.counter(), true, registers, true);
    }

    void dynamic_checkpoint(u32 page_offset, u64 host_pc, u64 *gprs) {
        dynamic.checkpoints++;
        cpu.dynamic_checkpoint(page_offset, host_pc, gprs);
    }
    i64 next_deadline{};
    // Free-running scanout; PCRTC delivers the vblank interrupt.
    u64 gpu_vblank_at{};
    // The hard disk a 5400 rpm IDE disk, the DVD a 5x CAV drive that spins up before it reads a disc.
    enum class drive_timing : u8 { instant, fast, realistic };
    drive_timing drive_timing_mode{drive_timing::fast};
    drive_timing drive_timing_option{drive_timing::fast};
    i8 title_drive_timing{-1};
    u32 title_flip_interval{};
    void keep_title_flip_interval();
    static constexpr u64 ide_done_ticks = timing_hz / 100'000;
    u64 ide_done_at{};
    u64 ide_done_cpu{};
    // While the host has not finished a disk request, ide_done_at is when it is looked at next.
    static constexpr u64 late_disk_ticks = timing_hz / 10'000;
    bool late_disk{};
    void watch_late_disk();
    void poll_late_disk();
    void settle_late_disk();
    ATA::disk_timing hdd_timing{0, ATA::disk_5400rpm};
    ATA::optical_timing dvd_timing;
    u64 ide_service_ticks(const ATA::core &drive, size_t first, size_t bytes);
    static constexpr u64 ide_cpu_wait_ticks = timing_hz / 50'000;
    void hold_ide_for_cpu();
    // The SMC's boot challenge window: a kernel that never answers times out.
    u64 smc_challenge_cpu{};
    u64 optical_ready_at{};
    static constexpr u64 optical_spin_up_ticks = timing_hz * 8;
    void advance_smc(u64 now);
    void hold_smc_for_cpu();
    u64 gpu_renderer_poll_at{};
    u64 gpu_present_at{};
    static constexpr u64 renderer_poll_ns = 50'000, renderer_fallback_ns = 10'000'000;
    [[nodiscard]] bool dynamic_renderer_woke(bool guest_code) {
        dynamic.woken = true;
        const bool job_done = pull_job.on && pull_job.state.load(std::memory_order_acquire) == 3;
        if (!job_done && (!gpu_renderer_poll_at || pull_job_busy() || !gpu.renderer_wake_due())) return false;
        if (guest_code && dynamic.slice_active)
            dynamic.event_board = std::min(device_deadline(), dynamic.clock.target_board);
        return true;
    }
    u64 frame_event_at{};
    // The end of a dynamic frame as a device event at frame_event_at: armed for a frame's run, it ends the run.
    bool frame_end_armed{}, frame_ended{};
    // A frame is one field of the TV encoder's mode: 50 Hz for 625-line PAL, and for every other mode NTSC's field
    // rate, 60000/1001 Hz (the rate the encoder's 525-line modes imply; not measured on a console). The encoder's
    // lines-a-field registers (84h, 86h bit 7) say which (encoder_written).
    u32 frame_hz{60};
    u64 frame_cycles{timing_hz * 1001 / 60000}; // a frame's whole board ticks; frame_steps carry the rest
    // Successive frames' lengths in board ticks, exact over time: whole ticks, and a remainder of part/parts a
    // frame carried until it makes a tick (NTSC: 16683333, 16683333, 16683334).
    struct frame_steps {
        u64 whole{timing_hz * 1001 / 60000}, part{timing_hz * 1001 % 60000}, parts{60000}, carried{};
        u64 next() {
            carried += part;
            if (carried < parts) return whole;
            carried -= parts;
            return whole + 1;
        }
    };
    frame_steps vblank_steps{}, loop_steps{};
    void set_frame_rate(u32 hz);
    void encoder_written(u8 reg);
    stop_record stopped{};
    void fail(access_kind kind, u32 address, u32 value, u8 width);
    struct { physical_io_device chassis{}, display{}, audio{}, optical_drive{}, hard_disk{}, rtc{}; } pios;
#if XBOX_BOOT_DIAG
    u32 diagnostic_step();
#endif
    bool load_firmware(std::span<const u8> bios, std::span<const u8> boot);
    void load_BIOS(multi_file_set &files) override;
    void setup_media();
    void reset() override;
    audio_output_ring *audio_ring{};
    void set_audio_ring(audio_output_ring *ring) override { audio_ring = ring; }
    void audio_rings_ready() override {
        audio_ring = pios.audio.audio_channel.ring;
        attach_surround_tap();
    }

    void push_audio(f32 left, f32 right) {
        if (audio_ring->channels == 2) {
            audio_ring->push(left, right);
            return;
        }
        if (apu_host.surround.age <= 2 && apu.se_control == 0x0f) return;
#ifdef EMUSYNE_AUDIO_CAPTURE
        apu_host.watch.stereo_frames.fetch_add(1, std::memory_order_relaxed);
#endif
        const f32 frame[6]{left, 0.0f, right, 0.0f, 0.0f, 0.0f};
        audio_ring->push_frames(frame, 1);
    }
    void attach_surround_tap();
#ifdef EMUSYNE_AUDIO_CAPTURE
    void watch_dsp_frame(bool ep_frame);
    void watch_voice_mix(u64 frame, bool mixed, bool rendering);
    void watch_owed_render(bool at_frame_start);
#endif
    enum class timing : u8 { fixed, paced, uncapped };
    std::atomic<i32> timing_request{-1};
    u8 lockstep{};
    bool dynamic_host_ready{};
    i32 (*host_call)(i32 (*fn)(void *context), void *context){};
    std::atomic<u32> timing_generation{};
    void option_changed(const char *key, i32 value) override;
    // HLE timing: the game's time is the host's, so there is no fast forward.
    std::atomic<bool> real_time_clock{};
    [[nodiscard]] bool can_fast_forward() const override { return !real_time_clock.load(std::memory_order_relaxed); }
    [[nodiscard]] bool before_first_frame() const { return !frames && !cpu_ticks; }
    void apply_timing_request();
    // The SMC's power command, 02h: a reset or power cycle restarts the machine.
    void apply_power_request();
    bool guest_power_off{};
    // The dashboard's console settings, written into the EEPROM, where the kernel reads it; the
    // SMC's AV pack code, 6 composite, 4 S-Video, 1 component HDTV.
    console_settings console_options;
    host_time_zone host_zone;
    bool host_zone_known{};
    u8 av_pack{6};
    void apply_console_options();
    // The game disc in the drive, default.xbe's certificate, and the x87 precision: FP32, the Xbox's own.
    u32 disc_title{};
    char disc_title_name[96]{};
    std::atomic<u32> disc_title_serial{};
    std::atomic<i32> x87_precision_request{-1};
    std::atomic<u32> title_fixes_request{};
    struct title_fix_state {
        struct site { u32 address; std::vector<u8> was, now; };
        std::string what;
        std::vector<site> sites;
        bool applied{}, refused{};
    };
    u32 title_fixes_for{~0u};
    bool title_entered{};
    // The kernel's animation runs a frame a Present.
    std::atomic<i32> frame_limit{0};
    u64 title_entry_frame{~static_cast<u64>(0)};
    bool title_entry_unwatched{};
    void enter_title(bool watched);
    u32 title_eip_watch{};
    std::vector<title_fix_state> title_fixes;
    void apply_title_fixes();
    static bool title_hypercall(void *context, u8 fn);
    static bool title_hypercall_plan(u8 fn, X86::native_hypercall_plan &plan);
    bool title_runs(u32 title_id, bool watched);
    bool title_loaded();
    bool linear_physical(u32 linear, u32 &physical);
    void set_disc_title(const title_info &title);
    void apply_x87_precision_request();
    std::atomic<bool> disc_widescreen{true};
    std::atomic<u32> disc_regions{};
    void update_display_aspect();
    std::atomic<i32> sse_exact_request{-1};
    std::atomic<u32> gpu_speed{1};
    void apply_sse_exact_request();
    // The GP and the EP: each runs its setup after every boot, the driver waits for it and
    // reads its state back.
    std::atomic<bool> dsp_off_request{false};
    std::atomic<bool> dsps_off{};
    std::array<bool, 2> dsp_held{};
    std::array<u64, 2> dsp_held_boot{};
    u32 dsp_held_phase{};
    void switch_dsps(u64 now);
    void mix_without_dsps(bool rendered);
    void lfe_lowpass_without_dsps(std::array<f32, 32 * 6> &frames);
    bool enter_dynamic_timing(bool paced);
    void leave_dynamic_timing();
    void set_dynamic_pacing(bool paced);
    // The machine's battery-backed state: the console's EEPROM, its settings, keys and serial,
    // then the MCPX's CMOS, its calendar and the kernel's clock-valid pattern.
    u8 *nvram_record{};
    bool eeprom_from_file{};
    static constexpr u64 nvram_eeprom = 0, nvram_cmos = 256, nvram_bytes = 512;
    void bind_machine_nvram();
    void release_machine_nvram();
    void publish_eeprom();
    // The MCPX calendar keeps UTC, the kernel applying the EEPROM's time zone.
    void sync_rtc_pio();
    bool get_current_rtc_epoch(i64 &epoch_out) override;
    bool set_current_rtc_epoch(i64 epoch) override;
    void describe_io() override;
    void get_framevars(framevars &out) override;
    u32 finish_frame() override;
    void end_frame();
    u64 frame_end_scanout_starts{};
    void break_on_flip();
    void setup_debugger_interface(debugger_interface &dbgr) override;
    std::mutex *frame_input_mutex{};
    std::function<void(bool latched)> input_latched;
    void latch_input();
    FRAME_STATS frame_stats{this};
    // TEMP: XBOX_DEFER_FLIP_PULL=<us>: the flip's pull at the CPU's next idle, or that long after.
    u64 gpu_pull_due{}, deferred_pull_ns{}, deferred_at_due{}, deferred_at_idle{}, deferred_now{};
    // The pull job (start_pull_job): uncapped dynamic timing on a host the APU's thread runs on, the GPU's pull
    // runs off the CPU's thread. While it runs, the CPU takes only what the pull does not touch, and waits for
    // anything else.
    // state: 0 none, 1 posted, 2 running, 3 done (the CPU's thread finishes it: pull_job_finish).
    struct pull_job_t {
        bool on{};
        std::atomic<u32> state{};
        std::atomic<bool> quit{};
        std::atomic<bool> asleep{};
        std::atomic<bool> ready{}; // the job's thread has set itself up (the host's thread setup) and runs
        std::thread worker;
        std::mutex lock;
        std::condition_variable wake;
        struct put_t { u32 put, last; };
        std::array<put_t, 256> puts{};
        u32 put_count{}, get_at_post{};
        bool resume{};
        u64 no_progress{};
        NVxx::core::pull_job_fence_t fence_at_post{};
        u32 put_step{};
        u64 get_near_fence{}, put_near_fence{}; // accesses that waited for it
        struct request_t { u32 offset, size; };
        request_t request_slot{};
        std::vector<u8> request_bytes;
        std::atomic<bool> request{};
        u64 runs{}, run_ticks{}, waits{}, wait_ticks{}, finish_ticks{}, stores{}, free_accesses{};
        struct finish_pull_row { u64 count{}, ticks{}, longest{}, over2ms{}, over2ms_ticks{}; };
        std::array<finish_pull_row, 2> finish_pulls{}; // the CPU's own pull after a job that moved nothing, or words
        // The job rests while the guest waits on it: then the CPU has nothing to run beside it, and pays for its
        // slower pull and its hand-offs (Tomb Raider Legend, -11%). Resting, what would be posted is pulled at once
        // on the CPU's thread. Judged every judge_vblanks (pull_job_judge); a rest ends in a trial. A job that runs
        // little is judged too when it is posted rest_runs times a vblank or more: then its hand-offs are the cost
        // (SVC Chaos hands a 2D method back after nearly every sprite, ~370 posts a vblank: 20 fps, 58 resting).
        static constexpr u32 judge_vblanks = 64, rest_first = 8, rest_most = 64, rest_after = 2, rest_runs = 64,
                                   posts_trial_vblanks = 8;
        bool resting{}, trial{}, rest_by_posts{};
        u32 vblanks{}, rest_left{}, rest_span{rest_first}, rest_share{70}, rest_ran{25}, over{};
        u64 judged_at{}, parked_ticks{}, judged_run{}, judged_parked{}, judged_wait{}, judged_runs{};
        u64 windows_on{}, windows_resting{}, rests{}, trials{};
        std::array<u64, 11> shares{}; // tenths of a run the guest waited through, then "job barely ran"
    } pull_job;
    [[nodiscard]] bool pull_job_busy() const { return pull_job.on && pull_job.state.load(std::memory_order_acquire) != 0; }
    void start_pull_job();
    void stop_pull_job();
    void pull_job_main();
    void pull_job_post();
    void pull_job_serve();
    void pull_job_finish(bool go_on = true);
    void pull_job_judge();
    [[nodiscard]] bool pull_job_needs_quiet(u32 offset, bool write) const;
#if defined(XBOX_DIAG)
    struct { u64 last{}, from{}, ticks[13]{}; bool read{}; } pull_stall;
    void note_pull_stall(u64 now);
#endif
    void pull_job_set_stop();
    void pull_job_clear_stop();
    void pull_for_cpu_then_job(bool job_moved = true);
    void pull_job_wait(u32 offset);
    [[nodiscard]] bool pull_job_free_get(u32 &value);
    [[nodiscard]] bool pull_job_free_put(u32 value);
    u32 deferred_missed{}, deferred_skipped{};
    void take_deferred_pull_idle() {
        gpu_pull_due = 0;
        deferred_at_idle++;
        deferred_missed = 0;
        gpu.take_deferred_pull();
        schedule_deadline(gpu_deadline());
        cpu.refresh_scheduler_deadline();
    }
    u32 step_master(u32 cycles) override;
    void run_cycles(u64 cycles);
    u32 read_memory(u32 address, u8 width);
    void write_memory(u32 address, u32 value, u8 width);
    u32 read_io(u16 port, u8 width);
    void access_wait(u32 ns);
    u32 pending_cpu_begin{}, pending_cpu_end{};
    std::vector<u64> pending_cpu_pages;
    u32 pending_read_begin{}, pending_read_end{};
    std::vector<u64> pending_read_pages, pending_read_previous;
    [[nodiscard]] bool pending_read(u32 physical, u32 bytes) const {
        if (physical >= pending_read_end || physical + bytes <= pending_read_begin) return false;
        const u32 last = std::min<u32>((std::min(physical + bytes, pending_read_end) - 1) >> 12,
                                       static_cast<u32>(pending_read_pages.size() * 64 - 1));
        for (u32 page = std::max(physical, pending_read_begin) >> 12; page <= last; ++page)
            if ((pending_read_pages[page >> 6] >> (page & 63)) & 1) return true;
        return false;
    }
    std::vector<u64> pending_cpu_joined, pending_cpu_joined_writes, pending_cpu_previous;
    u32 pending_joined_begin{}, pending_joined_end{};
    bool recompute_pending_cpu();
    bool settle_pending_ram(u32 physical, u32 bytes, bool write) {
        return (write ? cpu.pending_ram(physical, bytes) : pending_read(physical, bytes)) &&
               settle_pending_ram_now(physical, bytes, write,
                                      write ? NVxx::core::report_access::write : NVxx::core::report_access::read);
    }
    // The CPU's page fault: the bus access follows it while the page is still pending.
    bool settle_pending_ram_fault(u32 physical, u32 bytes, bool write) {
        return (write ? cpu.pending_ram(physical, bytes) : pending_read(physical, bytes)) &&
               settle_pending_ram_now(physical, bytes, write,
                                      write ? NVxx::core::report_access::write : NVxx::core::report_access::fault, true);
    }
    bool settle_pending_ram_now(u32 physical, u32 bytes, bool write, NVxx::core::report_access reports,
                                bool page_fault = false);
    [[nodiscard]] u8 ram_watchers(u32 physical, u32 bytes) const;
    void device_write(u32 physical, const void *data, u32 bytes);
    void device_read(u32 physical, void *data, u32 bytes);
    void settle_ram(u32 physical, u32 bytes) { settle_pending_ram(physical, bytes, true); }
    void code_written(u32 physical, u32 bytes) { cpu.device_code_was_written(physical, bytes); }
    [[nodiscard]] u8 *ram_at(u32 physical) { return ram_data() + physical; }
    void report_dsp_census() const;
    bool dsp_frame_start{};
    static bool choose_dsp_frame_start();

    void write_io(u16 port, u32 value, u8 width);
    bool gpu_memory_offset(u32 address, u32 width, bool framebuffer, u32 &offset) const;
    u32 ram_backing_address(u32 address) const;
private:
    bool io_described{};
    u8 *shared_ram{};
    u8 *host_ram{};
    // Port CF9, the PCI reset control register: RST_CPU (bit 2) starts a reset, SYS_RST (bit 1) and
    // FULL_RST (bit 3) choose its kind. The kernel's reboot writes 0Eh after its SMC reset request.
    u8 reset_control{};
    bool reset_control_request{};
    // Development UART: retail boards do not decode these ports.
    bool sio_config{};
    u8 sio_index{}, sio_ldn{};
    std::array<std::array<u8, 256>, 6> sio_regs{};
    bool uart_decodes(u16 port) const;
    bool ide_decodes(u16 port) const;
    bool ide_dma_decodes(u16 port, u8 width) const;
    bool ide_dma_read(u16 port, u8 width, u32 &value);
    bool ide_dma_write(u16 port, u8 width, u32 value);
    void ide_transfer();
    void update_ide_irq();
    bool pci_read(u8 offset, u32 &value, u32 mask);
    bool gpu_instance_read(u32 offset, u8 width, u32 &value);
    bool gpu_instance_write(u32 offset, u8 width, u32 value);
    u32 gpu_framebuffer_read(u32 offset, u8 width) const;
    void gpu_framebuffer_write(u32 offset, u8 width, u32 value);
    bool gpu_mmio_read(u32 offset, u8 width, u32 &value);
    bool gpu_mmio_write(u32 offset, u8 width, u32 value);
    void scan_out();
    [[nodiscard]] NVxx::scanout_geometry scanned_geometry() const;
    static constexpr u32 max_picture_width = 1920, max_picture_height = 1080;
    u32 *picture_for(const NVxx::scanout_geometry &s);
    void display_frame();
    void compose_scanout(const NVxx::scanout_geometry &s);
    void scan_ram(const NVxx::scanout_geometry &s, u32 *out, u32 stride, u32 width, u32 height);
    bool pci_write(u8 offset, u32 value, u32 mask);
    void interrupt_boundary();
    bool pm_decodes(u16 port, u8 width) const;
};
}
