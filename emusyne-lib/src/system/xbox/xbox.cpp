#include "xbox.h"
#include "xbox_bus.h"
#include "component/cpu/dsp56300/jit.h"
#include "component/cpu/x86/host_mmu/cpu.h"
#include "component/cpu/x86/native/para/para_execution.h"
#include "helpers/debug.h"
#include "helpers/ram_write_log.h"
#include "helpers/stall_watch.h"
#include "helpers/work_pool.h"
#include "helpers/test_env.h"
#include <algorithm>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <cstring>

namespace XBOX {
#if XBOX_BOOT_DIAG
namespace {
void count_dsp_dma(void *opaque, bool outward, u32 buffer, u32 words, u32 nonzero) {
    auto &stats = *static_cast<DIAGNOSTICS::dsp_dma_statistics *>(opaque);
    stats.words[outward ? 1 : 0][buffer] += words;
    stats.nonzero[outward ? 1 : 0][buffer] += nonzero;
}
}
#endif

core::core(const system_config &config) : ram(ram_size), serial_enabled(config.xbox_debug_serial) {
    kind = jsm::systems::XBOX;
    std::snprintf(label, sizeof label, "Xbox");
    has.load_BIOS = true;
    has.set_audio_ring = true;
    dsp_frame_start = choose_dsp_frame_start();
    g_work_pool.reserve_threads(3 + (apu_gets_thread(false) ? 1 : 0));
    {
        const std::time_t now = std::time(nullptr);
        std::tm civil{};
#if defined(_WIN32)
        gmtime_s(&civil, &now);
#else
        gmtime_r(&now, &civil);
#endif
        host_zone_known = query_host_time_zone(civil.tm_year + 1900, host_zone);
    }
    configure_timing(config);
    DSP56300::JIT::configure(apu.gp, "GP");
    DSP56300::JIT::configure(apu.ep, "EP");
    apu.ep.skip_ac3_encoder = true;
#if XBOX_BOOT_DIAG
    apu.gp.dma_counter = {&diagnostics.dsp_dma_stats[0], count_dsp_dma};
    apu.ep.dma_counter = {&diagnostics.dsp_dma_stats[1], count_dsp_dma};
#endif
    jsm::stall::configure();
    if (const char *path = std::getenv("XBOX_FRAME_STATS"); path && *path && !frame_stats.open_csv(path))
        std::fprintf(stderr, "[xbox-frames] cannot write %s\n", path);
    configure_cpu(config);
    rtc.chip.reset();
    rtc.chip.ram[6] = 7; rtc.chip.ram[7] = rtc.chip.ram[8] = 1; // 2000-01-01, Saturday
    // USB0 has four root ports and USB1 two; a frame is a millisecond.
    usb[1].port_count = 2;
    for (auto &host : usb) host.frame_ticks = timing_hz / 1000;
    usb[0].attach(0, &internal_hub);
    constexpr u8 front_ports[4]{3, 4, 1, 2};
    for (u8 n = 0; n < controller_ports.size(); ++n) controller_ports[n] = {this, front_ports[n]};
    cpu.bus_ptr = this;
    cpu.set_pending_ram(&pending_cpu_begin, &pending_cpu_end, &pending_cpu_pages);
#if defined(XBOX_DIAG)
    if (const char *v = test_env("XBOX_EIP_CENSUS"); v && std::strcmp(v, "0") != 0) {
        diagnostics.eip_census.enabled = true;
        diagnostics.eip_census.from_frame = std::strtoull(v, nullptr, 10);
        diagnostics.eip_census.table.assign(static_cast<size_t>(1) << 16, {0, 0});
    }
#endif
    cpu.resolve_physical_context = this;
    cpu.resolve_physical = [](void *p, u32 address) {
        return static_cast<core *>(p)->ram_backing_address(address);
    };
    cpu.intr_ack = [](void *p) { return static_cast<core *>(p)->lpc.acknowledge_irq(); };
    cpu.interrupt_boundary = [](void *p) { static_cast<core *>(p)->interrupt_boundary(); };
    cpu.bus_access[0] = {
        .read8 = [](void *p, u32 a) -> u8 { return static_cast<core *>(p)->read_memory(a, 1); },
        .read16 = [](void *p, u32 a) -> u16 { return static_cast<core *>(p)->read_memory(a, 2); },
        .read32 = [](void *p, u32 a) -> u32 { return static_cast<core *>(p)->read_memory(a, 4); },
        .write8 = [](void *p, u32 a, u8 v) { static_cast<core *>(p)->write_memory(a, v, 1); },
        .write16 = [](void *p, u32 a, u16 v) { static_cast<core *>(p)->write_memory(a, v, 2); },
        .write32 = [](void *p, u32 a, u32 v) { static_cast<core *>(p)->write_memory(a, v, 4); },
        .in8 = [](void *p, u16 a) -> u8 { return static_cast<core *>(p)->read_io(a, 1); },
        .in16 = [](void *p, u16 a) -> u16 { return static_cast<core *>(p)->read_io(a, 2); },
        .in32 = [](void *p, u16 a) -> u32 { return static_cast<core *>(p)->read_io(a, 4); },
        .out8 = [](void *p, u16 a, u8 v) { static_cast<core *>(p)->write_io(a, v, 1); },
        .out16 = [](void *p, u16 a, u16 v) { static_cast<core *>(p)->write_io(a, v, 2); },
        .out32 = [](void *p, u16 a, u32 v) { static_cast<core *>(p)->write_io(a, v, 4); },
    };
    cpu.select_bus_access<false>();
#if XBOX_BOOT_DIAG
    uart.tx_ctx = this;
    uart.tx_byte = [](void *p, u8 value) {
        auto &board = *static_cast<core *>(p);
        board.diagnostics.capture.transmit(value);
        board.diagnostics.record(event_kind::serial, 0, value, 1);
    };
#endif
    gpu_port.bind();
    reset();
}

void core::configure_timing(const system_config &config) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (const char *text = test_env("XBOX_LOCKSTEP"); text && *text && std::strcmp(text, "0")) lockstep = 1;
#endif
    cpu.dynamic_count_cycles = dynamic.count_cycles;
    if (config.xbox_dynamic && !lockstep) {
        dynamic.enabled = true;
        real_time_clock.store(true, std::memory_order_relaxed);
        dynamic.paced = config.xbox_dynamic_paced;
        cpu.dynamic_timing = true;
        cpu.dynamic_paced = dynamic.paced;
        if (console_diagnostics)
            std::fprintf(stderr, "[xbox-clock] dynamic real-time timing, %s: nominal 733 MHz\n",
                         dynamic.paced ? "paced" : "uncapped");
    }
    forced_fences = config.xbox_honest_fences ? 1 : config.xbox_run_ahead_fences ? 2 : 0;
    honest_fences = forced_fences == 1 || (forced_fences == 0 && config.xbox_dynamic && !config.xbox_dynamic_paced);
    gpu.hand_over_by_progress = dynamic.enabled;
}

void core::configure_cpu(const system_config &config) {
    cpu.instruction_tick_scale = 100 + std::clamp(config.xbox_memory_overhead_percent, 0, 100);
    cpu.timestamp_tick_divisor = 100;
    cpu.xbox_cpuid = true;
    cpu.wait_loops_idle = true;
    // Its kernel and games run at CPL 0.
    cpu.region_supervisor_memory = true;
    // The Xbox's first megabyte is all RAM: no PC adapter/BIOS/VGA hole.
    cpu.set_fast_ram_hole(0, 0);
    cpu.apic_present = true;
    cpu.apic_base_changed = [](void *p, u32) {
        auto &board = *static_cast<core *>(p);
        // The reset APIC page is outside RAM.
        if (board.cpu.apic_base.enabled() && (board.cpu.apic_base.value & 0xfffff000) != 0xfee00000)
            board.fail(access_kind::cpu_config, 0x1b, board.cpu.apic_base.value, 8);
    };
    if (console_diagnostics)
        cpu.guest_exception = [](void *p, u8 vector, i32 err, u32 eip, u32 cr2) {
            auto &exceptions = static_cast<core *>(p)->diagnostics.guest_exceptions;
            if (vector == 7) {
                ++exceptions.lazy_x87;
                return;
            }
            if (exceptions.count < exceptions.notes.size()) exceptions.notes[exceptions.count] = {static_cast<core *>(p)->frames, eip, cr2, err, vector};
            ++exceptions.count;
        };
    if (!cpu.configure_cached_block_clock(cpu_tick_hz)) std::abort();
    // Its kernel boots on a limited CS.
    auto execution = config.pc_execution;
    X86::apply_para_execution(execution, true, true);
    // The Xbox runs only at ring 0, and its code segment is zero-based with a 0xBFFFFFFF limit.
    execution.kernel_hot_view = true;
    execution.cs_limit_pin = true;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (lockstep) {
        auto &diagnostics = execution.native_diagnostics;
        diagnostics.para_check = true;
        if (const char *after = test_env("XBOX_LOCKSTEP_AFTER"))
            diagnostics.para_check_after = std::strtoull(after, nullptr, 10);
        std::fprintf(stderr, "[xbox] lockstep: each para block's first run checked against the interpreter, from "
                     "CPU cycle %llu; LLE timing\n", static_cast<unsigned long long>(diagnostics.para_check_after));
    }
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    if (const char *map = std::getenv("XBOX_NATIVE_MAP"); map && *map) execution.profiles.native_map_path = map;
#endif
#if defined(__aarch64__)
    if (execution.native && execution.asynchronous && !execution.para &&
        execution.hot_threshold == X86::execution_config{}.hot_threshold) {
        execution.tiered_compilation = true;
        execution.hot_threshold = 64;
    }
#endif
#if defined(EMUSYNE_X64_PARA)
    if (execution.para) cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);
#endif
    cpu.set_x87_note_publication(X87::core::NOTE_NONE);
    cpu.set_x87_native_precision(X87::core::NATIVE_FP32);
    gpu.tv_fields = true;
    gpu.dark_until_start = true;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (const char *text = std::getenv("XBOX_COMPILE_DIAG")) {
        X86::cfg_diagnostic::config diagnostics;
        std::string list(text);
        if (const size_t colon = list.find(':'); colon != std::string::npos) {
            const std::string detail = list.substr(colon + 1);
            diagnostics.output = detail == "machine" ? X86::cfg_diagnostic::detail::machine
                : detail == "mir"                    ? X86::cfg_diagnostic::detail::mir : X86::cfg_diagnostic::detail::cells;
            list.resize(colon);
        }
        for (size_t at = 0; at < list.size();) {
            const size_t comma = std::min(list.find(',', at), list.size());
            diagnostics.pcs.push_back(static_cast<u32>(std::strtoul(list.substr(at, comma - at).c_str(), nullptr, 16)));
            at = comma + 1;
        }
        cpu.configure_compile_diagnostics(diagnostics);
    }
#endif
    cpu.configure_execution(execution);
}

core::~core() {
    if (dynamic.host.release) dynamic.host.release(this);
    stop_apu_thread();
    stop_dsp_worker();
    release_machine_nvram();
    diagnostics.report_eip_census();
    report_dsp_census();
    cpu.print_code_write_census(0);
    if (console_diagnostics) print_dynamic_census();
    frame_stats.print();
    if (console_diagnostics) { // TEMP
        extern void park_lead_print(f64);
        park_lead_print(static_cast<f64>(dynamic.host.counter_hz));
    }
    frame_stats.open_csv(nullptr);
    if (!shared_ram) return;
    if (host_ram) jsm::g_ram_write_log.detach();
    host_ram = nullptr;
    X86::host_mmu::teardown();
    cpu.host_mmu_flush = nullptr;
    cpu.host_mmu_flush_all = nullptr;
    cpu.host_mmu_invalidate = nullptr;
    cpu.host_mmu_invalidate_page = nullptr;
    cpu.host_mmu_internal_write = nullptr;
    cpu.host_mmu_code_page = nullptr;
    cpu.host_mmu_track_page_table = nullptr;
    cpu.host_mmu_map = nullptr;
    cpu.host_mmu_table_refs = nullptr;
    cpu.host_mmu_fetch_a = nullptr;
    cpu.host_dispatch_publish = nullptr;
    cpu.host_dispatch_invalidate = nullptr;
    cpu.host_dispatch_code_write = nullptr;
    cpu.host_dispatch_invalidate_bank = nullptr;
    cpu.host_dispatch_invalidate_all = nullptr;
    cpu.host_dispatch_reset = nullptr;
}

static X86::host_mmu::memory_layout alias_layout(core &board) {
    X86::host_mmu::memory_layout layout{static_cast<u32>(board.ram_size)};
    layout.settle_context = &board;
    layout.settle_pending = [](void *context, u32 physical, u32 bytes, bool write) {
        return static_cast<core *>(context)->settle_pending_ram_fault(physical, bytes, write);
    };
    layout.pending = [](void *context, u32 physical, bool write) {
        const auto &board = *static_cast<core *>(context);
        return write ? board.cpu.pending_ram(physical & ~0xFFFu, 0x1000u) : board.pending_read(physical & ~0xFFFu, 0x1000u);
    };
    return layout;
}

bool core::install_aperture() {
    if (shared_ram) return true;
    namespace fm = X86::host_mmu;
    auto client = fm::bind_cpu(cpu);
    client.board = this;
    client.ram_bytes = ram_size;
    client.fault = [](void *p, u32 linear, bool write, const u64 *gprs, u64 pc,
                      const u64 *simd, u64 *resume, bool overrun,
                      const u64 *host_flags, const void *host_fxsave) {
        auto &board = *static_cast<core *>(p);
        return fm::repair_fault(board.cpu, alias_layout(board), linear, write,
                                gprs, pc, simd, resume, overrun, host_flags, host_fxsave);
    };
    u8 *read{}, *write{};
    u32 *physical{};
#if defined(PC_PARA_VIEWS)
    X86::host_zero_base = X86::host_zero_base_available;
    cpu.host_mmu_para_zero = X86::host_zero_base;
    cpu.host_mmu_reproject = [](void *) { fm::zero_reproject(); };
    if (X86::host_zero_base && console_diagnostics)
        std::fprintf(stderr, "[xbox] para's view of guest memory at address 0: its operands are the guest's own "
                             "(PARA_ZERO=0: not)\n");
#endif
    if (!fm::setup(client, ram.data(), ram_size, &shared_ram, &read, &write, &physical)) return false;
#if defined(PC_PARA_VIEWS)
    cpu.host_mmu_set_windows(read, write, u64{1} << 32);
#else
    cpu.host_mmu_window = read;
    cpu.host_mmu_write_window = write;
#endif
    cpu.host_mmu_write_load_proves_write = write != read;
    cpu.host_mmu_physical_page = physical;
    cpu.host_mmu_mapping_flags = fm::mapping_flags();
    cpu.host_mmu_pte_address = fm::pte_addresses();
    cpu.host_mmu_permissions = fm::translation_permissions();
    cpu.host_mmu_table_refs = fm::page_table_refs();
    cpu.host_mmu_fetch_a = fm::fetch_a_pages();
    cpu.host_mmu_flush = [](void *) { fm::flush(); };
    cpu.host_mmu_flush_all = [](void *) { fm::flush_all(); };
    cpu.host_mmu_invalidate = [](void *, u32 linear) { fm::invalidate(linear); };
    cpu.host_mmu_invalidate_page = [](void *, u32 linear, u32 directory) { return fm::invalidate_page(linear, directory); };
    cpu.host_mmu_internal_write = [](void *, u32 physical, bool before) { fm::prepare_internal_write(physical, before); };
    cpu.host_mmu_code_page = [](void *, u32 physical) { fm::protect_code_page(physical); };
    cpu.host_mmu_track_page_table = [](void *, u32 physical, u32 code) { return fm::watch_fetch_a_page(physical, code); };
    cpu.host_mmu_map = [](void *p, u32 linear, u32 physical, bool write) {
        auto &board = *static_cast<core *>(p);
        return fm::prepare_alias(board.cpu, alias_layout(board), linear, physical, write);
    };
    cpu.host_dispatch_publish = [](void *, u8 bank, u32 linear, u32 physical,
        void *entry, void *fallback, void *validation, u32 span, u32 *version, u8 *rearm,
        const X86::host_dispatch_source_span *sources, u32 count,
        X86::host_dispatch_validation_chain *validations) {
        return fm::host_dispatch_publish_sources(bank, linear, physical, entry, fallback,
            validation, span, version, rearm, sources, count, validations);
    };
    cpu.host_dispatch_invalidate = [](void *, u32 page) { fm::host_dispatch_invalidate(page); };
    cpu.host_dispatch_code_write = [](void *, u32 physical, u32 size, u32 version, u8 phase) {
        fm::host_dispatch_code_write(physical, size, version, phase);
    };
    cpu.host_dispatch_invalidate_bank = [](void *, u8 bank) { return fm::host_dispatch_invalidate_bank(bank); };
    cpu.host_dispatch_invalidate_all = [](void *) { fm::host_dispatch_invalidate_all(); };
    cpu.host_dispatch_reset = [](void *) { fm::host_dispatch_reset(); };
    ram.clear();
    ram.shrink_to_fit();
    cpu.set_fast_ram(shared_ram, ram_size);
    host_ram = fm::host_view();
    if (host_ram && !jsm::g_ram_write_log.active()) {
        const char *setting = test_env("EMUSYNE_RAM_WRITE_LOG");
        if (setting && std::atoi(setting) == 0) host_ram = nullptr;
        else {
            jsm::g_ram_write_log.attach(shared_ram, ram_size,
                {nullptr,
                 [](void *, uint64_t *bits, size_t pages, bool *all) {
                     *all = fm::write_log_take_foreign();
                     return fm::write_log_fetch(bits, pages);
                 },
                 [](void *, const uint64_t *bits, size_t pages) { return fm::write_log_reprotect(bits, pages); }});
            if (console_diagnostics)
                std::fprintf(stderr, "[xbox] RAM write log on: %u MB, the CPU's stores caught by page protection\n",
                             static_cast<u32>(ram_size >> 20));
        }
    } else host_ram = nullptr;
    cpu.invalidate_stack_cache();
    cpu.native_mask_refresh();
    cpu.native_host_dispatch_backend_ready();
    return true;
}

void core::reset() {
    dsp_join();
    apu_host.dsps.stale = true;
    apu_host.dsps.posted_to = apu_host.dsps.due = 0;
    dsps_off = dsp_off_request.load(std::memory_order_relaxed);
    dsp_held = {};
    smbus.eeprom.rebase_clock(master_cycles);
    publish_eeprom();
    apply_console_options(); // the kernel reads the EEPROM as it boots
    cpu.reset();
    master_cycles = frames = 0;
    next_deadline = 0;
    optical_ready_at = optical_spin_up_ticks; // power-on spins the DVD up
    cpu_ticks = 0;
    cpu_clock.rebase(0, 0);
    cpu_slice = {};
    // RESET zeroes the TSC.
    dynamic.tsc_carry = dynamic.cpu_cycles = dynamic.idle_cycles = 0;
    dynamic.cpu_time = dynamic.slice_serve_board = 0;
    dynamic.idle_at_gap = dynamic.gap_after_park = false;
    dynamic.gap_charge_start = dynamic.charged_cycles;
    dynamic.pacer.frames = 0;
    if (dynamic.enabled && dynamic.clock.anchored) {
        dynamic.clock.anchor(dynamic.host.counter(), 0);
        dynamic_refresh_tsc();
    }
    stopped = {};
    guest_power_off = false;
    chain_unavailable = false;
    mcpx_visible = true;
    sio_config = false;
    sio_index = sio_ldn = 0;
    sio_regs = {};
    uart.reset();
    lpc.reset();
    rtc.reset();
    pit.reset();
    pci_address = 0;
    lpc_bar = 1;
    lpc_command = 0;
    host_link = {};
    lpc_link = {};
    gpu_vblank_at = 0;
    gpu_renderer_poll_at = 0;
    set_frame_rate(60); // the encoder's registers clear below
    frame_event_at = loop_steps.next();
    host_boot = {};
    lpc_boot = {};
    dram_pci = {};
    usb_pci = {};
    for (auto &controller : usb) controller.reset();
    smbus.pci = {};
    diagnostics.kernel_watch = {};
    diagnostics.guest_exceptions = {};
    diagnostics.stuck_watch = {};
    ide_pci = {};
    ata.reset();
    ide_done_at = ide_done_cpu = 0;
    late_disk = false;
    hdd_timing.reset(0);
    dvd_timing.reset(0);
    net_pci = {};
    net.reset();
    pull_job_wait(~0u);
    {
        apu_lock held(*this);
        aci_pci = {};
        aci.reset();
        apu_host.aci_apu_fed = false;
        apu_host.aci_tap_pair = {};
        apu_host.surround.age = ~0u;
        apu_host.surround.nodes = 0;
        apu_pci = {};
        apu.reset();
        freeverb.reset();
        rebase_apu_thread();
    }
    smbus.io = {};
    gpu.reset();
    smbus.encoder = {};
    smbus.thermal = {};
    {
        const bool tray_open = smbus.smc.tray_open; // mechanical: a reset leaves the tray where it is
        smbus.smc = {};
        smbus.smc.tray_open = tray_open;
        smc_challenge_cpu = 0;
    }
    smbus.smc.av_pins = av_pack; // the cable attached: 6 the standard composite cable (AVIP mode pins 110)
    agp = {};
    host_agp = {};
    gpu_port.agp = {};
    gpu_port.pci = {};
    // Reset revokes BAR decode.
    if (shared_ram) cpu.physical_decode_changed();
    host_dram_84 = 0;
    provisional_pci = 0;
    reset_control = 0;
    reset_control_request = false;
    acpi.reset();
#if XBOX_BOOT_DIAG
    diagnostics.capture = {};
    diagnostics.record(event_kind::reset, 0xfffffff0);
#endif
}

void core::run_cycles(u64 count) {
    if (!firmware_ready || stopped.valid) return;
    if (!shared_ram) {
        chain_unavailable = true;
        return;
    }
    const u64 target = master_cycles + count;
    next_deadline = static_cast<i64>(target);
    const i32 reason = X86_FAULT_SETJMP(cpu.fault_context());
    cpu.fpu.apply_host_control();
    if (reason) {
        cpu.host_work_abandoned();
        const u32 cost = reason == 1 ? cpu.finish_fault_step() : reason == 2 ? cpu.interrupted_step_cycles() : 0;
        const u32 settled = cpu.settle_virtual_block_escape(cost, reason != 3);
        if (dynamic.enabled) dynamic.cpu_cycles += settled;
        else {
            cpu_ticks += settled;
            master_cycles = cpu_slice.active ? cpu_slice.end(cpu_clock, cpu_ticks)
                                             : std::max(master_cycles, cpu_clock.board_at(cpu_ticks));
        }
        if (reason == 3) cpu.native_finish_host_mmu_bail();
        if (!(reason == 3 && cpu.has_native_code_write_ci_resume())) cpu.end_virtual_block();
        if (dynamic.slice_active) end_dynamic_slice(false);
#if XBOX_BOOT_DIAG
        diagnostics.record(event_kind::fault, reason);
#endif
    }
    // The devices stand at master_cycles.
    bool advanced = false;
    while (!stopped.valid && master_cycles < target) {
        jsm::stall::step(frames, master_cycles);
        u64 due = advanced ? device_deadline() : 0;
        if (due <= master_cycles) {
            advance_devices(master_cycles);
            if (stopped.valid || frame_ended) break;
            due = device_deadline();
        }
        if (title_eip_watch && cpu.regs.EIP - 0x10000u < title_eip_watch && title_runs(title_fixes_for, true))
            [[unlikely]] apply_title_fixes();
        if (dynamic.enabled) {
            hold_ide_for_cpu();
            hold_smc_for_cpu();
        }
        if (dynamic.enabled && gpu.pull_deferred && !pull_job.on && cpu.halted && !(cpu.pin_INTR && cpu.regs.F.IF) && !cpu.pin_NMI &&
            !cpu.virtual_block_is_active()) take_deferred_pull_idle(); // TEMP
        if (dynamic.enabled) due = device_deadline();
        next_deadline = static_cast<i64>(std::min(target, due));
        if (dynamic.enabled) {
            begin_dynamic_slice(static_cast<u64>(next_deadline));
            const bool idle = cpu.halted && !(cpu.pin_INTR && cpu.regs.F.IF) && !cpu.pin_NMI &&
                              !cpu.virtual_block_is_active();
            if (idle) {
                if (apu_host.thread.enabled) apu_publish_horizon(dynamic.event_board);
                const u64 asleep = dynamic.host.counter();
                dynamic.pacing_wait = true;
                const jsm::stall::scope timed("halted (the CPU's HLT, the host waits for the event)");
                dynamic.host.wait_until(counter_at(dynamic.event_board));
                dynamic.pacing_wait = false;
                dynamic.idle_wait_ticks += dynamic.host.counter() - asleep;
                if (cpu.halt_wakes_at_event) cpu.halted = cpu.halt_wakes_at_event = false;
            }
            else if (!(dynamic.paced && next_deadline == dynamic_unbounded_deadline && pace_dynamic_slice())) {
                const jsm::stall::scope timed("guest code (the CPU's slice)");
                cpu.run(&dynamic.cpu_cycles, &next_deadline, static_cast<u64>(dynamic_unbounded_deadline));
            }
            if (!idle && cpu.wait_parked && park_wait_loop()) end_dynamic_slice(true, dynamic.park_board);
            else end_dynamic_slice(idle);
        } else {
            cpu_slice.begin(cpu_clock, master_cycles, static_cast<u64>(next_deadline), cpu_ticks);
            const jsm::stall::scope timed("guest code (the CPU's slice)");
            cpu.run(&cpu_ticks, &cpu_slice.deadline, static_cast<u64>(cpu_slice.deadline));
            master_cycles = cpu_slice.end(cpu_clock, cpu_ticks);
        }
        advance_devices(master_cycles);
        advanced = !dynamic.enabled;
        if (frame_ended) break;
    }
}

#if XBOX_BOOT_DIAG
u32 core::diagnostic_step() {
    if (!firmware_ready || stopped.valid) return 0;
    const i32 reason = X86_FAULT_SETJMP(cpu.fault_context());
    cpu.fpu.apply_host_control();
    u32 cost;
    if (reason) {
        cost = reason == 1 ? cpu.finish_fault_step() : cpu.interrupted_step_cycles();
        diagnostics.record(event_kind::fault, reason);
    } else cost = cpu.step();
    cpu_ticks += cost;
    master_cycles = std::max(master_cycles, cpu_clock.board_at(cpu_ticks));
    return cost;
}
#endif
u32 core::step_master(u32 cycles) {
    run_cycles(cycles);
    return 0;
}

void core::update_display_aspect() {
    auto &display = pios.display.display;
    // The HD modes (720p, 1080i: 1280 columns and more) are 16:9 whatever the setting; at 480 lines
    // it is EEPROM 94h bit 16, the dashboard's Widescreen.
    const bool widescreen = display.pixelometry.cols.visible >= 1280 ||
        (smbus.eeprom.loaded && (smbus.eeprom.bytes[0x96] & 1) && disc_widescreen.load(std::memory_order_relaxed));
    const u32 width = widescreen ? 16 : 4;
    if (display.geometry.physical_aspect_ratio.width == width) return;
    display.set_physical_aspect(width, widescreen ? 9 : 3);
    std::fprintf(stderr, "[xbox] picture now %s (frame %llu)\n", widescreen ? "16:9" : "4:3",
                 static_cast<unsigned long long>(frames));
}

void core::apply_power_request() {
    u8 request = smbus.smc.power_request;
    if (!request && !reset_control_request) [[likely]] return;
    smbus.smc.power_request = 0;
    if (reset_control_request && !request) request = SMC::core::power_reset; // CF9: a reset
    reset_control_request = false;
    if (request == SMC::core::power_off) {
        guest_power_off = true;
        return;
    }
    // The SMC runs on through a reset: its scratch register, the kernel's notes to the boot after
    // (the tray to open, the short animation, the dashboard to start), stays. A power cycle clears it.
    const u8 scratch = smbus.smc.scratch;
    reset();
    if (request == SMC::core::power_reset) smbus.smc.scratch = scratch;
}

u32 core::finish_frame() {
    jsm::stall::entered_frame();
    // A frame's end, and whoever gets the frame after it (a screenshot, the frontend), read and write the GPU's state.
    pull_job_wait(~0u);
    struct job_done_at_return { core &board; ~job_done_at_return() { board.pull_job_wait(~0u); } } job_done{*this};
    gpu.defer_flip_pull = dynamic.enabled && (deferred_pull_ns || pull_job.on); // TEMP
    frame_stats.run_start_ns = frame_stats.host_ns();
    apply_power_request();
    apply_timing_request();
    apply_x87_precision_request();
    apply_sse_exact_request();
    apply_cpu_cycles_request();
    apply_gpu_timing_change();
    apply_network_request();
    apply_title_fixes();
    gpu.present_interval = title_loaded() ? static_cast<u32>(std::max(0, frame_limit.load(std::memory_order_relaxed))) : 0;
    gpu.title_paces_flips = gpu.present_interval && title_flip_interval;
    update_display_aspect();
    latch_input();
    cpu.begin_ctrans_frame();
    sync_rtc_pio();
    if (gpu.host.capture_render_commands && !gpu.host.renderer.flush) {
        gpu.drop_render_commands();
        gpu.host.same_state_serial = 0;
    }
    dynamic_resume();
    auto &display = pios.display.display;
    if (dynamic.enabled) {
        // The machine runs on its devices' events; the end of a frame is one of them, frame n at n frames of board
        // time (the wall clock's), and the run returns when it comes. Every frame's end is kept: a run already past
        // it returns at once, and the runs after catch up one end at a time.
        if (frame_event_at <= master_cycles) {
            dynamic.frames_caught_up++;
            // Never more owed than half a second's frames (the clock's suspension limit): the rest are let go.
            while (master_cycles >= frame_event_at + 30 * frame_cycles) {
                frame_event_at += loop_steps.next();
                dynamic.frames_let_go++;
            }
        }
        frame_end_armed = true;
        frame_ended = false;
        run_cycles(frame_event_at - std::min(frame_event_at, master_cycles) + 30 * frame_cycles);
        frame_end_armed = false;
        if (!frame_ended && !stopped.valid) frame_event_at += loop_steps.next();
        if (!stopped.valid) ++frames;
        diagnostics.start_eip_census();
        if (!skip_frame_output && frontend_shows_renderer_display.load(std::memory_order_relaxed)) {
            picture_for(scanned_geometry());
        } else if (!skip_frame_output) {
            const jsm::stall::scope timed("display frame");
            display_frame();
            display.active_draw_buffer ^= 1;
        }
        end_frame();
        return display.active_draw_buffer;
    }
    if (frame_event_at <= master_cycles) frame_event_at = master_cycles + frame_cycles;
    run_cycles(frame_event_at - master_cycles);
    dsp_join();
    frame_event_at += loop_steps.next();
    if (!stopped.valid) ++frames;
    diagnostics.start_eip_census();
    if (!skip_frame_output) {
        const jsm::stall::scope timed("scan out");
        scan_out();
        display.active_draw_buffer ^= 1;
    }
    end_frame();
    return display.active_draw_buffer;
}

void core::end_frame() {
    {
        const jsm::stall::scope timed("frame end (suspend, frame stats, watches)");
        dynamic_suspend();
        frame_stats.note_frame();
        diagnostics.watch_kernel_launches();
        diagnostics.watch_stuck_guest();
    }
    break_on_flip();
    jsm::stall::left_frame();
}

void core::break_on_flip() {
    const bool flipped = gpu.scanout_starts != frame_end_scanout_starts;
    frame_end_scanout_starts = gpu.scanout_starts;
    if (flipped && ::dbg.break_on_render) {
        ::dbg.break_on_render = false;
        ::dbg.do_break = true;
    }
}

void core::setup_debugger_interface(debugger_interface &dbgr) {
    dbgr.supports_step_render = true;
}

void core::latch_input() {
    std::unique_lock<std::mutex> lock;
    if (frame_input_mutex) lock = std::unique_lock<std::mutex>(*frame_input_mutex);
    const bool latched = !dynamic.enabled;
    const auto &display = pios.display.display;
    for (auto &port : controller_ports) {
        if (port.steel) {
            port.steel->frame();
            if (latched) port.steel->latch();
            else port.steel->unlatch();
        }
        if (!port.plugged) continue;
        // A light gun aims across the picture as it is now (the frontend's pointer is in its pixels).
        if (port.plugged->pad.kind == USB::gamepad::variant::light_gun) {
            port.plugged->hid.lightgun.params.width = static_cast<i32>(display.cur_output_width);
            port.plugged->hid.lightgun.params.height = static_cast<i32>(display.cur_output_height);
        }
        for (USB::communicator *voice : port.plugged->voices)
            if (voice) voice->frame_boundary(latched);
        if (latched) port.plugged->pad.latch();
        else port.plugged->pad.unlatch();
    }
    if (input_latched) input_latched(latched);
}

void core::get_framevars(framevars &out) {
    out = {};
    out.master_frame = frames;
    out.master_cycle = master_cycles * 733 / 1000; // as 733 MHz cycles
    out.cpu_cycle_valid = true;
    out.power_off_requested = guest_power_off;
    if (dynamic.enabled) {
        out.cpu_cycle = dynamic.cpu_cycles / 100;
        out.cpu_idle_cycle = dynamic.idle_cycles / 100;
        out.cpu_fence_cycle = dynamic.charged_cycles / 100;
        return;
    }
    out.cpu_cycle = cpu.timestamp_cycles(cpu.cpu_clock());
    out.cpu_idle_cycle = (cpu.idle_ticks + cpu.wait_idle_ticks) / cpu.timestamp_tick_divisor;
}

void core::describe_io() {
    if (io_described) return;
    io_described = true;
    setup_media();
    pios.chassis.init(HID_CHASSIS, true, true, true, true);
    auto &power = pios.chassis.chassis.digital_buttons.emplace_back();
    std::snprintf(power.name, sizeof power.name, "Power");
    power.common_id = DBCID_ch_power;
    power.state = 1;
    auto &reset = pios.chassis.chassis.digital_buttons.emplace_back();
    std::snprintf(reset.name, sizeof reset.name, "Reset");
    reset.common_id = DBCID_ch_reset;
    pios.rtc.init(HID_RTC, true, true, false, false);
    pios.rtc.rtc.present = pios.rtc.rtc.has_date = true;
    std::snprintf(pios.rtc.rtc.label, sizeof pios.rtc.rtc.label, "MCPX RTC");
    pios.audio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    pios.audio.audio_channel.sample_rate = 48000;
    pios.audio.audio_channel.left = pios.audio.audio_channel.right = 1;
    pios.audio.audio_channel.num = 2;
    // The 5.1 the console mixes for its encoder DSP.
    pios.audio.audio_channel.max_channels = 6;
    pios.audio.audio_channel.layout = JSM_AUDIO_5_1;
    pios.display.init(HID_DISPLAY, true, true, false, true);
    auto &display = pios.display.display;
    display.kind = jsm::CRT;
    display.enabled = true;
    display.fps = 60;
    // The largest picture the CRTC scans out: 1080i's 1920x1080 on the HDTV pack.
    display.cur_output_width = display.pixelometry.cols.visible = 640;
    display.cur_output_height = display.pixelometry.rows.visible = 480;
    display.pixelometry.cols.max_visible = max_picture_width;
    display.pixelometry.rows.max_visible = max_picture_height;
    display.pixelometry.outbuf_info = {max_picture_width, max_picture_height};
    display.geometry.physical_aspect_ratio = {4, 3};
    display.cur_output_bpp = 32;
    for (u32 i = 0; i < 2; ++i) {
        display.allocate_output(i, static_cast<size_t>(max_picture_width) * max_picture_height * 4);
        std::fill_n(static_cast<u32 *>(display.output[i]), static_cast<size_t>(max_picture_width) * max_picture_height, 0xff000000u);
    }
}
}

jsm_system *xbox_new(const system_config &config) { return new XBOX::core(config); }
