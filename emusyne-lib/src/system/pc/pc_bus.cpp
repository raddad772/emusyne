#include "helpers/page_aligned_ram.h"
#if !defined(_WIN32)
#include <dlfcn.h>
#endif
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <unordered_map>

#include "pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include "component/cpu/x86/host_mmu/ram_watch.h"
#include "component/timing/dynamic_switch.h"
#include "pc_io_timing.h"
#include "shfs_rom.h"
#include "pc_ide_setup_rom.h"
#include "helpers/debug.h"
#include "helpers/debugger/gdbstub.h"
#include "component/cpu/x86/native/para/para_execution.h"

namespace PC {

#include "pc_diagnostics.inc"
#include "helpers/test_env.h"

static constexpr u64 PIT_HZ = 1'193'182; // 14.31818 MHz / 12, the AT's timer crystal

namespace
{
#if PC_AUDIO_STATE_PROFILE || !PC_AUDIO_PER_SAMPLE
static u8 audio_dma_channel(const core::sb16_t &sb) {
    const u8 select = sb.mixer[0x81];
    if (sb.bits16) {
        if (select & 0x20) return 5;
        if (select & 0x40) return 6;
        if (select & 0x80) return 7;
    }
    if (select & 0x01) return 0;
    if (select & 0x02) return 1;
    if (select & 0x08) return 3;
    return 0xFF;
}

static u8 audio_dma_page_index(u8 channel) {
    static constexpr u8 pages[8] = {0x07, 0x03, 0x01, 0x02, 0x0F, 0x0B, 0x09, 0x0A};
    return pages[channel & 7];
}

static bool audio_dma_port_relevant(const core &pc, u16 port, bool write) {
    const u8 channel = audio_dma_channel(pc.sb16);
    if (channel == 0xFF || channel == 4) return false;
    const u8 ctl = channel < 4 ? 0 : 1;
    const u8 local = channel & 3;
    if (port >= 0x80 && port <= 0x8F)
        return write && (port & 0x0F) == audio_dma_page_index(channel);
    if (ctl == 0 && port < 0x10) {
        if (port < 8) return ((port >> 1) & 3) == local;
        // Port 0Ch only resets the CPU-facing byte flip-flop.
        return write ? port != 12 : port == 8;
    }
    if (ctl == 1 && port >= 0xC0 && port <= 0xDF) {
        const u8 logical = static_cast<u8>((port - 0xC0) >> 1);
        if (logical < 8) return ((logical >> 1) & 3) == local;
        return write ? logical != 12 : logical == 8;
    }
    return false;
}
#endif

#if !PC_AUDIO_PER_SAMPLE
static bool audio_io_barrier(const core &pc, u16 port, bool write, u8 value = 0) {
    if (write) {
        if ((port == 0x225 || port == 0x226 || port == 0x22C) &&
            pc.sound_type == sound_kind::sb16) return true;
        if (port >= 0x388 && port <= 0x38B &&
            pc.sound_type != sound_kind::none) return true;
        if (port >= 0x330 && port <= 0x331 &&
            pc.sound_type == sound_kind::sb16) return true;
        if (port == 0x61 && ((pc.io.port61 ^ value) & 3)) return true;
        if ((pc.io.port61 & 2) && (port == 0x42 ||
            (port == 0x43 && ((value >> 6) == 2 ||
             ((value >> 6) == 3 && !(value & 0x08)))))) return true;
        return audio_dma_port_relevant(pc, port, true);
    }
    if (port >= 0x220 && port <= 0x22F &&
        pc.sound_type == sound_kind::sb16) return true;
    if (port >= 0x388 && port <= 0x38B &&
        pc.sound_type != sound_kind::none) return true;
    if (port >= 0x330 && port <= 0x331 &&
        pc.sound_type == sound_kind::sb16) return true;
    if (port == 0x61 || ((pc.io.port61 & 2) && (port == 0x42 || port == 0x43))) return true;
    return audio_dma_port_relevant(pc, port, false);
}

#endif

#if !PC_AUDIO_PER_SAMPLE || PC_AUDIO_STATE_PROFILE
static u64 audio_due_sample(const core &pc, u64 target_cycle) {
    if (target_cycle < pc.io.sample_base) return pc.io.sample_no;
    const u64 elapsed = target_cycle - pc.io.sample_base;
    const unsigned __int128 scaled =
        static_cast<unsigned __int128>(elapsed + 1) * 44100u - 1u;
    return static_cast<u64>(scaled / pc.clock.timing_hz());
}

static bool audio_lazy_dma_peek(const core &pc, u16 port, u8 &value) {
    if (pc.sound_type != sound_kind::sb16 || !pc.sb16.active || pc.sb16.paused ||
        pc.sb16.silence || pc.sb16.codec != core::sb16_t::codec_t::pcm ||
        !pc.sb16.sample_rate || pc.sb16.e2_pending) return false;

    const u8 channel = audio_dma_channel(pc.sb16);
    if (channel == 0xFF || channel == 4) return false;
    const u8 ctl = channel < 4 ? 0 : 1;
    const u8 local = channel & 3;
    u8 logical_port = 0xFF;
    if (ctl == 0 && port < 8) logical_port = static_cast<u8>(port);
    else if (ctl == 1 && port >= 0xC0 && port <= 0xCE && !(port & 1))
        logical_port = static_cast<u8>((port - 0xC0) >> 1);
    if (logical_port >= 8 || ((logical_port >> 1) & 3) != local) return false;

    const auto &dma = pc.dma[ctl];
    const auto expected = pc.sb16.input ? DMA8237::core::transfer_t::device_to_memory
                                       : DMA8237::core::transfer_t::memory_to_device;
    if (dma.selected_channel() != local || dma.transfer_type(local) != expected ||
        ((dma.mode[local] >> 6) & 3) == 3) return false;

    const u64 due = audio_due_sample(pc, pc.clock.now());
    const u64 pending_samples = due > pc.io.sample_no ? due - pc.io.sample_no : 0;
    const u64 source_frames =
        (static_cast<u64>(pc.sb16.phase) + pending_samples * pc.sb16.sample_rate) / 44100u;
    u64 pending_units = source_frames * (pc.sb16.stereo ? 2u : 1u);
    if (!pc.sb16.auto_init) pending_units = std::min<u64>(pending_units, pc.sb16.block_remaining);

    DMA8237::core projected = dma;
    for (u64 unit = 0; unit < pending_units; unit++) {
        const bool terminal = projected.advance(local);
        if (terminal && !(projected.mode[local] & 0x10)) break;
    }
    const u16 word = (logical_port & 1) ? projected.count[local] : projected.addr[local];
    value = dma.flipflop ? static_cast<u8>(word >> 8) : static_cast<u8>(word);
    return true;
}

static u64 audio_predict_completion(const core &pc) {
    if (pc.sound_type != sound_kind::sb16 || !pc.sb16.active || pc.sb16.paused ||
        pc.sb16.codec != core::sb16_t::codec_t::pcm || !pc.sb16.sample_rate ||
        !pc.sb16.block_remaining) return 0;
    const u64 units_per_source = pc.sb16.stereo ? 2 : 1;
    const u64 source_frames = (pc.sb16.block_remaining + units_per_source - 1) /
                              units_per_source;
    const u64 phase_need = source_frames * 44100u > pc.sb16.phase
        ? source_frames * 44100u - pc.sb16.phase : 1;
    const u64 output_samples = std::max<u64>(1,
        (phase_need + pc.sb16.sample_rate - 1) / pc.sb16.sample_rate);
    return pc.io.sample_no + output_samples;
}
#endif

#if !PC_AUDIO_PER_SAMPLE
static bool audio_lazy_dma_read(core &pc, u16 port, u8 &value) {
    if (!audio_lazy_dma_peek(pc, port, value)) return false;
    const u8 channel = audio_dma_channel(pc.sb16);
    pc.dma[channel < 4 ? 0 : 1].flipflop = !pc.dma[channel < 4 ? 0 : 1].flipflop;
    return true;
}
#endif

bool attach_gameport(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    auto *operations = static_cast<const pc_device::gameport_operations *>(endpoint.operations);
    if (!machine || !endpoint.object || !operations || machine->attached_gameport) return false;
    machine->attached_gameport = {
        .device = endpoint.object,
        .operations = operations,
    };
    operations->attach(endpoint.object);
    return true;
}

void detach_gameport(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    if (!machine || machine->attached_gameport.device != endpoint.object) return;
    machine->attached_gameport.operations->detach(endpoint.object);
    machine->attached_gameport = {};
}

bool attach_ps2_mouse(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    auto *operations = static_cast<const pc_device::ps2_mouse_operations *>(endpoint.operations);
    if (!machine || !endpoint.object || !operations || machine->attached_ps2_mouse) return false;
    machine->attached_ps2_mouse = {.device = endpoint.object, .operations = operations};
    operations->attach(endpoint.object, &machine->kbc);
    return true;
}

void detach_ps2_mouse(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    if (!machine || machine->attached_ps2_mouse.device != endpoint.object) return;
    machine->attached_ps2_mouse.operations->detach(endpoint.object);
    machine->attached_ps2_mouse = {};
}

bool attach_keyboard(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    auto *operations = static_cast<const pc_device::at_keyboard_operations *>(endpoint.operations);
    if (!machine || !endpoint.object || !operations || machine->attached_keyboard) return false;
    machine->attached_keyboard = {
        .device = endpoint.object,
        .operations = operations,
    };
    operations->attach(endpoint.object);
    return true;
}

void detach_keyboard(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    if (!machine || machine->attached_keyboard.device != endpoint.object) return;
    machine->attached_keyboard.operations->detach(endpoint.object);
    machine->attached_keyboard = {};
}

bool attach_mouse(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    auto *operations = static_cast<const pc_device::serial_mouse_operations *>(endpoint.operations);
    if (!machine || !endpoint.object || !operations || machine->attached_mouse) return false;
    machine->attached_mouse = {
        .device = endpoint.object,
        .operations = operations,
    };
    operations->attach(endpoint.object, &machine->com1);
    return true;
}

void detach_mouse(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    if (!machine || machine->attached_mouse.device != endpoint.object) return;
    machine->attached_mouse.operations->detach(endpoint.object);
    machine->attached_mouse = {};
}

}

attachment_port_binding bind_peripheral_port(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations keyboard_operations{
        .attach = attach_keyboard,
        .detach = detach_keyboard,
    };
    static constexpr attachment_port_operations mouse_operations{
        .attach = attach_mouse,
        .detach = detach_mouse,
    };
    const attachment_port_operations *operations = nullptr;
    if (port_id == catalog_id{"keyboard"}) operations = &keyboard_operations;
    if (port_id == catalog_id{"serial_mouse"}) operations = &mouse_operations;
    static constexpr attachment_port_operations ps2_mouse_operations{
        .attach = attach_ps2_mouse,
        .detach = detach_ps2_mouse,
    };
    if (port_id == catalog_id{"ps2_mouse"}) operations = &ps2_mouse_operations;
    return {
        .object = operations ? device : nullptr,
        .operations = operations,
    };
}

attachment_port_binding bind_sb16_gameport(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{
        .attach = attach_gameport,
        .detach = detach_gameport,
    };
    if (port_id != catalog_id{"gameport"}) return {};
    return {
        .object = device,
        .operations = &operations,
    };
}

#include "pc_bus/cpu_adapter.inc"

static cpu_kind configured_cpu(const system_config &cfg) {
    return static_cast<cpu_kind>(std::clamp(cfg.pc_cpu, 0, 6));
}

core::core(const system_config &cfg) : cpu{configured_cpu(cfg)} {
    std::fprintf(stderr, "[pc-audio] scheduling: %s\n", PC_AUDIO_PER_SAMPLE
        ? "per-sample (explicit comparison build)" : "frame/I/O catch-up");
    cpu_type = cpu.selected;
    board = cfg.pc_board == 1 ? board_kind::bx6 : board_kind::compatible;
    requested_bios = cfg.pc_bios == 2 ? bios_kind::bx6
                   : !cfg.pc_bios                ? bios_kind::micronics
                   : cfg.pc_bios_rev == 1        ? bios_kind::seabios
                                           : bios_kind::bochs;
    if (board == board_kind::bx6 && requested_bios != bios_kind::bx6) {
        std::fprintf(stderr, "[pc] BX6 board requires its Award BIOS\n");
        std::abort();
    }
    if (board != board_kind::bx6 && requested_bios == bios_kind::bx6) {
        std::fprintf(stderr, "[pc] Award BX6 BIOS requires the BX6 board\n");
        std::abort();
    }
    if (board == board_kind::bx6) {
        // Through the top-of-4GB alias, and below 1MB wherever PAM still leaves reads on the ROM.
        static_assert(sizeof BIOS == SST29EE010::core::SIZE);
        bx6.flash.array = BIOS;
        bx6.flash.owner = this;
        bx6.flash.programmed = [](void *p, u32 offset, u32 size) {
            auto &pc = *static_cast<core *>(p);
            constexpr u32 page = SST29EE010::core::PAGE;
            pc.cpu.code_was_written(0xfffe0000u + offset, size);
            for (u32 at = 0xe0000u + offset; at < 0xe0000u + offset + size; at += page)
                if (!(pc.pam_attr(at) & 1)) pc.cpu.code_was_written(at, page);
        };
    }
    sound_type = static_cast<sound_kind>(std::clamp(cfg.pc_sound, 0, 2));
    if (cfg.pc_video == 1 && !fit_agp_card({}, {})) {
        std::fprintf(stderr, "[pc] the GeForce3 needs the BX6's AGP slot\n");
        std::abort();
    }
    boot_cdrom = cfg.pc_boot_cdrom != 0;
    resize_ram(static_cast<u32>(std::max(cfg.pc_ram_mb, 1)));
    if (board == board_kind::bx6 &&
        (cpu_type == cpu_kind::pentium2 || cpu_type == cpu_kind::pentium3)) {
        // Award switches the P6 local APIC off through APIC_BASE before using legacy PIC routing.
        cpu.visit([&](auto &selected) {
            selected.apic_present = true;
            if (!selected.p6_poweron.configure(cfg.pc_cpu_mhz, 100)) {
                std::fprintf(stderr, "[pc] BX6 CPU clock must have a supported P6 multiplier on its 100 MHz bus\n");
                std::abort();
            }
        });
    }
    if (cfg.pc_realtime_clock.min_mhz && cfg.pc_realtime_clock.max_mhz) {
        cpu.visit([&](auto &selected) {
            selected.timestamp_rate_numerator = cfg.pc_realtime_clock.max_mhz;
            selected.timestamp_rate_denominator = cfg.pc_realtime_clock.min_mhz;
        });
    } else if (cfg.pc_dynamic) {
        cpu.visit([&](auto &selected) {
            selected.dynamic_timing = true;
            selected.dynamic_paced = cfg.pc_dynamic_paced;
        });
    }
    X86::execution_config execution = cfg.pc_execution;
    X86::apply_para_execution(execution, false, false);
    cpu.visit([&](auto &selected) { selected.configure_execution(execution); });
    cpu.visit([](auto &selected_cpu) {
        if constexpr (std::remove_reference_t<decltype(selected_cpu)>::hot_slow)
            selected_cpu.set_cached_chain_enabled(true);
    });
    clock.set_cpu_hz(static_cast<u64>(std::clamp(cfg.pc_cpu_mhz, 1, 1000)) * 1'000'000ull);
    scheduler.deadline_changed = &scheduler_deadline_changed;
    scheduler.deadline_changed_ptr = this;
    const auto [min_mhz, max_mhz] = cfg.pc_realtime_clock;
    if (min_mhz || max_mhz) {
        if (!min_mhz || min_mhz > max_mhz || max_mhz > 1000) {
            std::fprintf(stderr, "[pc-clock] realtime range must satisfy 1 <= min <= max <= 1000 MHz\n");
            std::abort();
        }
        clock.enable_dynamic_cpu(u64{min_mhz} * 1'000'000, u64{max_mhz} * 1'000'000,
                                 u64{min_mhz} * 1'000'000);
        dynamic_clock_governor.enabled = true;
        std::fprintf(stderr, "[pc-clock] dynamic realtime governor: %u..%u MHz, start %u MHz\n",
                     min_mhz, max_mhz, min_mhz);
    } else {
        clock.enable_dynamic_cpu(clock.cpu_hz, clock.cpu_hz, clock.cpu_hz);
    }
    if (const char *stall = test_env("PC_DYNAMIC_STALL_US"))
        dynamic_stall_us = std::strtoull(stall, nullptr, 10);
    if (cfg.pc_dynamic && !dynamic_clock_governor.enabled) {
        clock.dynamic = true;
        dynamic_service.paced = cfg.pc_dynamic_paced;
        std::fprintf(stderr, "[pc-clock] dynamic real-time timing, %s: nominal %llu MHz\n",
                     cfg.pc_dynamic_paced ? "paced" : "uncapped",
                     static_cast<unsigned long long>(clock.cpu_hz / 1'000'000));
    }
    if (!cpu.visit([this](auto &selected_cpu) {
            return selected_cpu.configure_cached_block_clock(
                clock.dynamic_cpu ? clock.dynamic_max_hz : clock.cpu_hz);
        })) {
        std::fprintf(stderr, "invalid or unsupported shared block clock configuration\n");
        std::abort();
    }
    const X86::x86_bus_access normal{
        .read8 = &bus_rd8<false>, .read16 = &bus_rd16<false>, .read32 = &bus_rd32<false>,
        .write8 = &bus_wr8<false>, .write16 = &bus_wr16<false>, .write32 = &bus_wr32<false>,
        .in8 = &bus_in8<false>, .in16 = &bus_in16<false>, .in32 = &bus_in32<false>,
        .out8 = &bus_out8<false>, .out16 = &bus_out16<false>, .out32 = &bus_out32<false>,
    };
    const X86::x86_bus_access debug{
        .read8 = &bus_rd8<true>, .read16 = &bus_rd16<true>, .read32 = &bus_rd32<true>,
        .write8 = &bus_wr8<true>, .write16 = &bus_wr16<true>, .write32 = &bus_wr32<true>,
        .in8 = &bus_in8<true>, .in16 = &bus_in16<true>, .in32 = &bus_in32<true>,
        .out8 = &bus_out8<true>, .out16 = &bus_out16<true>, .out32 = &bus_out32<true>,
    };
    cpu.configure_bus(this, normal, debug, &intr_ack_thunk, &hypercall_thunk,
                      &glide_native_hypercall_plan, &ferr_thunk,
                      &cpu_block_boundary, &cpu_interrupt_boundary);
#if PC_LOCKSTEP_DIAG
    cpu.visit([this](auto &selected_cpu) {
        selected_cpu.lockstep_master_cycles = &clock.master_cycles;
    });
#endif
    set_host_mmu(true);
    // The BX6: its Award BIOS and the video card's own ROM are its only firmware.
    if (board != board_kind::bx6) {
        memcpy(opt_rom, shfs_rom_image, sizeof shfs_rom_image);
        // SeaBIOS leaves the PIIX3 IDE channel on compatible timing and never selects the
        // drive's DMA mode.
        static_assert(sizeof shfs_rom_image <= 0x1800);
        memcpy(opt_rom + 0x1800, pc_ide_setup_rom_image, sizeof pc_ide_setup_rom_image);
        opt_rom_size = static_cast<u32>(0x1800 + sizeof pc_ide_setup_rom_image);
    }

    ata.cd = &cdrom;
    ata.rotating_timing = true;
    ata.media_timing.configure(cfg.pc_disk_model == 1 ? ATA::disk_5400rpm : ATA::disk_7200rpm);
    ata.dma_supported = true; // the chipset's bus-master IDE controller moves DMA transfers

    com1.irq_ctx = this;
    com1.irq_change = &com1_irq;
    scheduler.run.func[0] = &run_block<false>;
    scheduler.run.func[1] = &run_block<true>;
    scheduler.run.ptr = this;
    scheduler.max_block_size = static_cast<i64>(clock.master_duration_for_cpu(2000));
    has.load_BIOS = true;
    has.set_audio_ring = true;
    has.save_state = false;
    has.max_loaded_files = 1;
    has.max_loaded_folders = 1;
    has.shared_folder = true;
}

core::~core() {
    gdb_va_translate_release(this);
    if (const auto &c = ata.media_timing.counters; c.commands) {
        const auto s = [](u64 ns) { return static_cast<f64>(ns) / 1e9; };
        fprintf(stderr,
                "[pc-disk] commands=%llu (DMA %llu, cache hits %llu) read sectors=%llu (cached %llu) "
                "write sectors=%llu | mechanism: seek %.2fs rotation %.2fs media %.2fs (write-back "
                "%.2fs) | host waited %.2fs: overhead %.2fs media %.2fs bus %.2fs\n",
                static_cast<unsigned long long>(c.commands),
                static_cast<unsigned long long>(io.ide_dma_commands),
                static_cast<unsigned long long>(c.read_cache_hit_commands),
                static_cast<unsigned long long>(c.read_sectors),
                static_cast<unsigned long long>(c.read_cache_hit_sectors),
                static_cast<unsigned long long>(c.write_sectors),
                s(c.seek_ns), s(c.rotation_ns), s(c.media_ns), s(c.drain_ns),
                s(c.total_scheduled_ns), s(c.overhead_ns),
                s(c.media_wait_ns - c.overhead_ns), s(c.transfer_ns));
    }
#if PC_EVENT_PROFILE
    dump_event_profile();
#endif
#if PC_NONRAM_CENSUS
    dump_cpu_nonram_census();
#endif
#if PC_AUDIO_STATE_PROFILE
    dump_audio_profile();
    if (audio_shadow)
        fprintf(stderr,
                "[PC-AUDIO-SHADOW] reads checked=%llu mismatched=%llu | "
                "block IRQs checked=%llu mispredicted=%llu\n",
                static_cast<unsigned long long>(shadow_reads_checked),
                static_cast<unsigned long long>(shadow_read_mismatches),
                static_cast<unsigned long long>(shadow_irqs_checked),
                static_cast<unsigned long long>(shadow_irq_mismatches));
    if (irq_lat_enabled) {
        static constexpr const char *bucket_name[9] = {
            "<=128", "<=512", "<=2k", "<=8k", "<=32k", "<=128k", "<=512k", "<=2M", ">2M"};
        fprintf(stderr, "[PC-IRQ-LAT] n=%llu max=%llu cycles at c=%llu buckets{",
                static_cast<unsigned long long>(irq_lat_count),
                static_cast<unsigned long long>(irq_lat_max),
                static_cast<unsigned long long>(irq_lat_max_at));
        for (u32 i = 0; i < 9; i++)
            fprintf(stderr, "%s%s=%llu", i ? " " : "", bucket_name[i],
                    static_cast<unsigned long long>(irq_lat_hist[i]));
        fputs("}\n", stderr);
    }
    if (audio_txn_file) {
        audio_txn_flush();
        fclose(audio_txn_file);
        audio_txn_file = nullptr;
    }
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu.dump_ci_profile();
    cpu.visit([](auto &selected_cpu) { selected_cpu.dump_block_current_profile(); });
    cpu.visit([](auto &selected_cpu) { selected_cpu.dump_tlb_profile(); });

#endif
#if defined(PC_FETCH_A_PROFILE)
    cpu.visit([](auto &selected_cpu) { selected_cpu.dump_fetch_a_profile(); });
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu.visit([](auto &selected_cpu) { selected_cpu.dump_block_hotness_profile(); });
#endif
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_CI_NATIVE_CCALL_PROFILE) || defined(PC_CODE_WRITE_PROFILE)
    cpu.visit([](auto &selected_cpu) { selected_cpu.dump_native_stats(); });
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    dump_port_phase_census();
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu.visit([](auto &selected_cpu) { selected_cpu.dump_flag_profile(); });
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu.visit([](auto &selected_cpu) { selected_cpu.fpu.dump_profile(); });
#endif
    print_dynamic_census();
#if defined(PC_IRQ_CENSUS)
    print_irq_census();
#endif
    if (host_mmu_enabled) X86::host_mmu::teardown();
    else page_aligned_ram::release(RAM);
}

void core::print_progress_counters(u64 frame) {
    cpu.visit([&](auto &selected_cpu) {
        selected_cpu.print_churn_census(frame);
        selected_cpu.print_code_write_census(frame);
    });
    if (host_mmu_enabled) X86::host_mmu::print_counters();
}

#include "pc_bus/profiling.inc"

u8 core::bus_rd8(void *ptr, u32 addr) {
    auto *th = static_cast<core *>(ptr);
#if PC_NONRAM_CENSUS
    th->note_cpu_nonram(addr, 1, false);
#endif
    return th->template mem_read8<do_debug>(addr);
}

template<bool do_debug>
u16 core::bus_rd16(void *ptr, u32 addr) {
    auto *th = static_cast<core *>(ptr);
#if PC_NONRAM_CENSUS
    th->note_cpu_nonram(addr, 2, false);
#endif
    return th->template mem_read16<do_debug>(addr);
}

template<bool do_debug>
u32 core::bus_rd32(void *ptr, u32 addr) {
    auto *th = static_cast<core *>(ptr);
#if PC_NONRAM_CENSUS
    th->note_cpu_nonram(addr, 4, false);
#endif
    return th->template mem_read32<do_debug>(addr);
}

template<bool do_debug>
void core::bus_wr8(void *ptr, u32 addr, u8 val) {
    auto *th = static_cast<core *>(ptr);
#if PC_NONRAM_CENSUS
    th->note_cpu_nonram(addr, 1, true);
#endif
    th->template mem_write8<do_debug>(addr, val);
}

template<bool do_debug>
void core::bus_wr16(void *ptr, u32 addr, u16 val) {
    auto *th = static_cast<core *>(ptr);
#if PC_NONRAM_CENSUS
    th->note_cpu_nonram(addr, 2, true);
#endif
    th->template mem_write16<do_debug>(addr, val);
}

template<bool do_debug>
void core::bus_wr32(void *ptr, u32 addr, u32 val) {
    auto *th = static_cast<core *>(ptr);
#if PC_NONRAM_CENSUS
    th->note_cpu_nonram(addr, 4, true);
#endif
    th->template mem_write32<do_debug>(addr, val);
}

u8 core::ram_watchers(u32 physical, u32 bytes) {
    u8 watchers = 0;
    for (u32 page = physical >> 12; page <= (physical + bytes - 1) >> 12; ++page) {
        if (X86::host_mmu::table_watched(page)) watchers |= X86::host_mmu::watch_table;
        if (cpu.visit([&](auto &selected) { return selected.physical_page_sourced(page << 12); }))
            watchers |= X86::host_mmu::watch_code;
    }
    return watchers;
}

void core::device_write(u32 physical, const void *data, u32 bytes) {
    X86::host_mmu::device_write(*this, physical, data, bytes);
}

u32 core::ide_pio_cycle_ns(bool secondary) const {
    // PIIX/PIIX4 IDETIM (40h primary, 42h secondary), drive 0: TIME0 selects the fast timing
    // bank for PIO unless DTE0 limits it to DMA. Fast timing is the IORDY sample point
    // (bits 13:12: 5, 4, 3, 2 clocks) plus recovery (bits 9:8: 4, 3, 2, 1 clocks) at the 30 ns
    // PCI clock, 120 ns for mode 4. Compatible timing is PIO mode 0's 600 ns cycle.
    const u16 idetim = static_cast<u16>(io.pci_ide_idetim[secondary ? 2 : 0] |
                                        (io.pci_ide_idetim[secondary ? 3 : 1] << 8));
    if (!(idetim & 1) || (idetim & 8)) return 600;
    const u32 isp = 5 - ((idetim >> 12) & 3), rtc = 4 - ((idetim >> 8) & 3);
    return (isp + rtc) * 30;
}

void core::charge_port_wait(u16 port, u8 width, bool write) {
    // BX6 PIIX4E CBh gates the lower RTC bank separately from the 72/73h
    // upper-bank or lower-bank alias. Compatible boards decode only 70/71h.
    const u8 cmos_decode = board == board_kind::bx6
        ? static_cast<u8>(((bx6.isa[0xcb] & 0x01) ? 1 : 0) |
                          ((bx6.isa[0xcb] & 0x05) ? 2 : 0))
        : 1;
    const bool controller_waits = controller_waits_enabled();
    const u32 ide_cycle = controller_waits && (port == 0x1f0 || port == 0x170)
        ? ide_pio_cycle_ns(port == 0x170) : 0;
    const u64 ticks = port_wait_cpu_cycles(port, width, write, clock.cpu_hz,
                                           cmos_decode, controller_waits, ide_cycle);
#if defined(PC_CI_RUNTIME_PROFILES)
    {
        const u64 phase = clock.master_frame < 240 ? 0 : clock.master_frame <= 600 ? 1 : 2;
        auto &entry = port_phase_census[(phase << 32) | (u64{write} << 24) | (u64{width} << 16) | port];
        entry[0]++;
        entry[1] += ticks;
    }
#endif
    if (ticks) cpu.visit([ticks](auto &selected) { selected.charge_bus_wait(ticks); });
    // Award POST 14h: a BIOS latching a PIT count right after loading it, with delay-port writes
    // between, must find the count loaded.
    if (ticks && clock.dynamic && clock.dynamic_slice_active)
        clock.dynamic_wait(static_cast<u64>(
            static_cast<unsigned __int128>(ticks) * CLOCK::BOARD_HZ / clock.cpu_hz));
}

#if defined(PC_CI_RUNTIME_PROFILES)
void core::dump_port_phase_census() const {
    static const char *const phases[] = {"frames 0-239", "frames 240-600", "frames 601+"};
    for (u64 phase = 0; phase < 3; ++phase) {
        std::vector<std::pair<u64, std::array<u64, 2>>> rows;
        u64 total = 0;
        for (const auto &[key, value] : port_phase_census)
            if ((key >> 32) == phase) { rows.emplace_back(key, value); total += value[0]; }
        if (rows.empty()) continue;
        std::sort(rows.begin(), rows.end(),
                  [](const auto &a, const auto &b) { return a.second[0] > b.second[0]; });
        fprintf(stderr, "\n=== CPU port accesses, %s: %llu ===\n", phases[phase],
                static_cast<unsigned long long>(total));
        for (size_t n = 0; n < rows.size() && n < 24; ++n)
            fprintf(stderr, "  port=%04llx %s%llu count=%llu wait-cycles=%llu (%.1f each)\n",
                    static_cast<unsigned long long>(rows[n].first & 0xffff),
                    (rows[n].first >> 24) & 1 ? "out" : "in",
                    static_cast<unsigned long long>(((rows[n].first >> 16) & 0xff) * 8),
                    static_cast<unsigned long long>(rows[n].second[0]),
                    static_cast<unsigned long long>(rows[n].second[1]),
                    static_cast<f64>(rows[n].second[1]) /
                        static_cast<f64>(rows[n].second[0]));
    }
}
#endif

template<bool do_debug>
u8 core::bus_in8(void *ptr, u16 port) {
    auto *th = static_cast<core *>(ptr);
    th->charge_port_wait(port, 1, false);
    const u8 v = th->template io_read8<do_debug>(port);

    return v;
}

template<bool do_debug>
void core::bus_out8(void *ptr, u16 port, u8 val) {
    auto *th = static_cast<core *>(ptr);
    th->charge_port_wait(port, 1, true);
    th->template io_write8<do_debug>(port, val);
    th->sync_fast_ram_a20();
}

template<bool do_debug>
u16 core::bus_in16(void *ptr, u16 port) {
    auto *th = static_cast<core *>(ptr);
    th->charge_port_wait(port, 2, false);
    const u16 v = th->template io_read16<do_debug>(port);

    return v;
}

template<bool do_debug>
u32 core::bus_in32(void *ptr, u16 port) {
    auto *th = static_cast<core *>(ptr);
    th->charge_port_wait(port, 4, false);
    const u32 v = th->template io_read32<do_debug>(port);

    return v;
}

template<bool do_debug>
void core::bus_out16(void *ptr, u16 port, u16 val) {
    auto *th = static_cast<core *>(ptr);
    th->charge_port_wait(port, 2, true);
    th->template io_write16<do_debug>(port, val);
    th->sync_fast_ram_a20();
}

template<bool do_debug>
void core::bus_out32(void *ptr, u16 port, u32 val) {
    auto *th = static_cast<core *>(ptr);
    th->charge_port_wait(port, 4, true);
    th->template io_write32<do_debug>(port, val);
    th->sync_fast_ram_a20();
}

// The ATA data register and the DISPI index/data pair are true word ports.
u16 core::io_read16_raw(u16 port) {
    if (port == 0x1F0) {
        u16 v = ata.data_ready() ? ata.read_data16() : 0xFFFF;
        if (ata.pending_next) ata_kick(ATA_SHORT_BUSY_NS); // An ATAPI transfer interrupts at the end of every byte-count-limited slice, and again
                                                           // when the command completes.
        else if (!(ata.devctl & 2) && ata.consume_irq()) ata_irq();
        return v;
    }
    if (agp_card) [[unlikely]] {
        // The card's real-mode register window at 3D0h is a word port.
        u32 value;
        if (agp_vga_port(port) && agp_card->vga_decodes(false) && agp_card->rma_read(port, 2, value))
            return static_cast<u16>(value);
    } else {
        if (port == DISPI::PORT_INDEX) return vga.dispi.index;
        if (port == DISPI::PORT_DATA) return vga.dispi.read();
    }
    return io_read8_raw(port) | (static_cast<u16>(io_read8_raw(port + 1)) << 8);
}

void core::io_write16_raw(u16 port, u16 val) {
    if (port == 0x1F0) {
        // The ATAPI command packet comes through this port as well.
        if (!ata.writing && !ata.cdb_phase) return;
        ata.write_data16(val);
        if (ata.pending_next) ata_kick(ATA_SHORT_BUSY_NS);
        else if (!(ata.devctl & 2) && ata.consume_irq()) ata_irq();
        if (ata.dma_pending) ide_dma_command();
        return;
    }
    if (agp_card) [[unlikely]] {
        if (agp_vga_port(port) && agp_card->vga_decodes(false) && agp_card->rma_write(port, 2, val)) return;
    } else {
        if (port == DISPI::PORT_INDEX) { vga.dispi.index = val; return; }
        if (port == DISPI::PORT_DATA) { vga.dispi.write(val); return; }
    }
    io_write8_raw(port, val & 0xFF);
    io_write8_raw(port + 1, val >> 8);
}

u32 core::io_read32_raw(u16 port) {
    // ATA's data register is a stream at one port: INSD performs two successive 16-bit transfers
    // from 1F0, not one from 1F0 and another from the unrelated error/sector-count registers.
    if (port == 0x1F0) {
        const u32 lo = io_read16_raw(port);
        return lo | (static_cast<u32>(io_read16_raw(port)) << 16);
    }
    // The card's RMA data port moves a whole register.
    if (agp_card) [[unlikely]] {
        u32 value;
        if (agp_vga_port(port) && agp_card->vga_decodes(false) && agp_card->rma_read(port, 4, value)) return value;
    }
    return io_read16_raw(port) | (static_cast<u32>(io_read16_raw(port + 2)) << 16);
}

void core::io_write32_raw(u16 port, u32 val) {
    if (port == 0x1F0) {
        io_write16_raw(port, static_cast<u16>(val));
        io_write16_raw(port, static_cast<u16>(val >> 16));
        return;
    }
    if (agp_card && agp_vga_port(port) && agp_card->vga_decodes(false) && agp_card->rma_write(port, 4, val))
        [[unlikely]] return;
    io_write16_raw(port, static_cast<u16>(val));
    io_write16_raw(port + 2, static_cast<u16>(val >> 16));
}

// PCI configuration mechanism #1. Bochs' PCI BIOS probes CF8h/CFC h and exposes the
// result through INT 1Ah.
#include "pc_bus/pci.inc"
#include "pc_bus/ide_busmaster.inc"

void core::ferr_thunk(void *ptr, bool asserted) {
    auto *th = static_cast<core *>(ptr);
    if (asserted == th->fpu_ferr_latch) return;
    th->fpu_ferr_latch = asserted;
    th->pic[1].raise(5, asserted); // slave line 5 == IRQ 13
    th->update_intr();
}

u8 core::intr_ack_thunk(void *ptr) {
    auto *th = static_cast<core *>(ptr);
#if PC_AUDIO_STATE_PROFILE
    if (th->irq_lat_enabled && th->irq_lat_pending) {
        th->irq_lat_pending = false;
        const u64 delta = th->clock.master_cycles - th->irq_lat_raise_cycle;
        static constexpr u64 edges[8] = {128, 512, 2048, 8192, 32768, 131072, 524288, 2097152};
        u32 bucket = 8;
        for (u32 i = 0; i < 8; i++) if (delta <= edges[i]) { bucket = i; break; }
        th->irq_lat_hist[bucket]++;
        th->irq_lat_count++;
        if (delta > th->irq_lat_max) {
            th->irq_lat_max = delta;
            th->irq_lat_max_at = th->clock.master_cycles;
        }
    }
#endif
    u8 v = th->pic[0].ack();
    th->dynamic_service.interrupt_taken(th->clock.cpu_cycles, th->clock.nominal_cpu_hz);
#if defined(PC_IRQ_CENSUS)
    if (v == th->pic[0].vector_base && th->pic[0].initialized) {
        const u64 late_us = (th->clock.now() - th->irq0_census.edge_board) * 1'000'000 /
                            th->clock.timing_hz();
        u32 bucket = 0;
        for (const u64 bound : {10u, 100u, 1000u, 4000u, 16000u, 50000u}) bucket += late_us >= bound;
        th->irq0_census.ack_latency[bucket]++;
    }
#endif
    if ((v & 7) == 2) v = th->pic[1].ack(); // slave on IRQ2
    th->update_intr();
    return v;
}

// The BX6's system BIOS part is its SST29EE010 flash: in its command modes it reads back IDs and
// write status, and it takes the writes the PIIX4E passes to BIOSCS# (XBCS bit 2). Every other
// board's is a plain ROM.
u8 core::bios_read(u32 offset) {
    if (board == board_kind::bx6) return bx6.flash.read(offset, bx6_now_ns());
    return BIOS[offset];
}

void core::bios_write(u32 offset, u8 value) {
    if (board == board_kind::bx6 && (bx6.isa[0x4e] & 0x04)) bx6.flash.write(offset, value, bx6_now_ns());
}

u8 core::mem_read8_raw(u32 addr) {
    // Conventional memory: A20 masking only ever clears bit 20, a no-op below 1MB, and no special
    // region lives under A0000.
    if (addr < 0xA0000u && addr < RAM_size) return *ram_at(addr);
    // A fitted AGP card claims the legacy VGA window and its BARs inside the bridge windows.
    if (agp_card) [[unlikely]] {
        u32 value;
        if (agp_card_read(addr, 1, value)) return static_cast<u8>(value);
    }
    // The DISPI linear framebuffer: a well-above-1MB physical window, so it only ever comes into
    // play for 32-bit protected-mode addressing (A20 gating -- a real-mode-era quirk near the 1MB
    // wraparound -- has nothing to do with it). The window sits wherever BAR0 says: POST is free to
    // reassign the aperture, and the OS then maps whatever address it reads back from the BAR, so a
    // decode that ignored the BAR would leave the two looking at different places. Gated on the
    // command register's memory-decode enable, like the card itself.
    if (!agp_card && addr >= DISPI::LFB_BASE && addr - DISPI::LFB_BASE < DISPI::LFB_SIZE)
        return vga.dispi.lfb_read(addr - DISPI::LFB_BASE); // fixed ISA-style aperture (Bochs VBE)
    // The 386 comes out of RESET at FFFFFFF0 with CS.base=FFFF0000. AT chipsets alias the system
    // BIOS into the top of the 4GB physical space so that initial fetch can reach the same ROM
    // which is exposed below 1MB after the BIOS's first far jump.
    if (addr >= 0xFFF00000u) {
        const u32 low_alias = addr & 0x000FFFFFu;
        if (low_alias >= bios_base) return bios_read(low_alias - bios_base);
    }
    if (!a20_enabled()) addr &= ~0x100000u;
    if (addr >= 0x100000u && addr < RAM_size) return *ram_at(addr);
    // PAM shadow RAM: a granule with read-enable set answers from the DRAM under the hole
    // instead of the ROM behind it.
    if (addr >= 0xC0000 && addr <= 0xFFFFF && (pam_attr(addr) & 1) && addr < RAM_size)
        return *ram_at(addr);
    if (addr >= bios_base && addr <= 0xFFFFF) return bios_read(addr - bios_base);
    // Micronics shadow-RAM remap: the 384K hidden under the A0000-FFFFF hole reappears at
    // FA0000-FFFFFF, top of 16MB. Its POST reads FA0000 during memory sizing and hangs without it.
    if (bios_type == bios_kind::micronics && RAM_size <= 0xFA0000 && addr >= 0xFA0000 && addr <= 0xFFFFFF)
        return *ram_at(addr - 0xF00000);
    if (addr >= 0xC0000 && addr < 0xC8000) // ISA adapter ROM; a fitted card's comes from its ROM BAR
        return !agp_card && addr - 0xC0000 < vga.rom_size ? vga.rom[addr - 0xC0000] : 0xFF;
    if (addr >= 0xC8000 && addr < 0xD0000) return addr - 0xC8000 < opt_rom_size ? opt_rom[addr - 0xC8000] : 0xFF;
    if (addr >= 0xA0000 && addr < 0xC0000) return vga.mem_read(addr);
    if (addr < RAM_size) return *ram_at(addr);
    return 0xFF;
}

u16 core::mem_read16_raw(u32 addr) {
    if (agp_card) [[unlikely]] {
        u32 value;
        if (agp_card_read(addr, 2, value)) return static_cast<u16>(value);
    } else if (addr >= DISPI::LFB_BASE && addr - DISPI::LFB_BASE <= DISPI::LFB_SIZE - 2)
        return vga.dispi.lfb_read16(addr - DISPI::LFB_BASE);
    return mem_read8_raw(addr) | (static_cast<u16>(mem_read8_raw(addr + 1)) << 8);
}

u32 core::mem_read32_raw(u32 addr) {
    if (agp_card) [[unlikely]] {
        u32 value;
        if (agp_card_read(addr, 4, value)) return value;
    } else if (addr >= DISPI::LFB_BASE && addr - DISPI::LFB_BASE <= DISPI::LFB_SIZE - 4)
        return vga.dispi.lfb_read32(addr - DISPI::LFB_BASE);
    return mem_read16_raw(addr) | (static_cast<u32>(mem_read16_raw(addr + 2)) << 16);
}

void core::mem_write8_raw(u32 addr, u8 val) {
    if (agp_card) [[unlikely]] {
        if (agp_card_write(addr, 1, val)) return;
    } else if (addr >= DISPI::LFB_BASE && addr - DISPI::LFB_BASE < DISPI::LFB_SIZE) {
        vga.dispi.lfb_write(addr - DISPI::LFB_BASE, val);
        return;
    }
    // The top-of-4GB alias reaches the BIOS part as reads do; the BX6's ESCD lives up there.
    if (addr >= 0xFFF00000u) {
        const u32 low_alias = addr & 0x000FFFFFu;
        if (low_alias >= bios_base) { bios_write(low_alias - bios_base, val); return; }
    }
    if (!a20_enabled()) addr &= ~0x100000u;
    cpu.code_was_written(addr, 1);
    if (addr < 0xA0000u && addr < RAM_size) { *ram_at(addr) = val; return; }
    if (addr >= 0x100000u && addr < RAM_size) { *ram_at(addr) = val; return; }
    if (bios_type == bios_kind::micronics && RAM_size <= 0xFA0000 && addr >= 0xFA0000 && addr <= 0xFFFFFF) { *ram_at(addr - 0xF00000) = val; return; }
    if (addr >= 0xA0000 && addr < 0xC0000) { vga.mem_write(addr, val); return; }
    if (addr >= 0xC0000 && addr < 0x100000) { // adapter/BIOS ROM hole is write-protected; RAM above 1MB is not
        // Unless PAM write-enable opens the granule to the DRAM underneath; locked again once the
        // BIOS clears WE.
        if ((pam_attr(addr) & 2) && addr < RAM_size) { *ram_at(addr) = val; return; }
        if (addr >= bios_base) bios_write(addr - bios_base, val);
        return;
    }
    if (addr < RAM_size) *ram_at(addr) = val;
}

void core::mem_write16_raw(u32 addr, u16 val) {
    if (agp_card) [[unlikely]] {
        if (agp_card_write(addr, 2, val)) return;
    } else if (addr >= DISPI::LFB_BASE && addr - DISPI::LFB_BASE <= DISPI::LFB_SIZE - 2) {
        vga.dispi.lfb_write16(addr - DISPI::LFB_BASE, val);
        return;
    }
    mem_write8_raw(addr, static_cast<u8>(val));
    mem_write8_raw(addr + 1, static_cast<u8>(val >> 8));
}

void core::mem_write32_raw(u32 addr, u32 val) {
    if (agp_card) [[unlikely]] {
        if (agp_card_write(addr, 4, val)) return;
    } else if (addr >= DISPI::LFB_BASE && addr - DISPI::LFB_BASE <= DISPI::LFB_SIZE - 4) {
        vga.dispi.lfb_write32(addr - DISPI::LFB_BASE, val);
        return;
    }
    mem_write16_raw(addr, static_cast<u16>(val));
    mem_write16_raw(addr + 2, static_cast<u16>(val >> 16));
}

[[gnu::noinline]] u8 core::mem_read8_debug(u32 addr) { return mem_read8_raw(addr); }
[[gnu::noinline]] u16 core::mem_read16_debug(u32 addr) { return mem_read16_raw(addr); }
[[gnu::noinline]] u32 core::mem_read32_debug(u32 addr) { return mem_read32_raw(addr); }
[[gnu::noinline]] void core::mem_write8_debug(u32 addr, u8 val) { mem_write8_raw(addr, val); }
[[gnu::noinline]] void core::mem_write16_debug(u32 addr, u16 val) { mem_write16_raw(addr, val); }
[[gnu::noinline]] void core::mem_write32_debug(u32 addr, u32 val) { mem_write32_raw(addr, val); }

template<bool do_debug>
u8 core::mem_read8(u32 addr) {
#if PC_LOCKSTEP_DIAG
    if (lockstep_reads) {
        const u8 v = mem_read8_raw(addr);
        lockstep_reads->push_back({addr, v, 1, cpu.regs().EIP, clock.master_cycles});
        return v;
    }
#endif
    if constexpr (do_debug) return mem_read8_debug(addr);
    else return mem_read8_raw(addr);
}

template<bool do_debug>
u16 core::mem_read16(u32 addr) {
#if PC_LOCKSTEP_DIAG
    if (lockstep_reads) {
        const u16 v = mem_read16_raw(addr);
        lockstep_reads->push_back({addr, v, 2, cpu.regs().EIP, clock.master_cycles});
        return v;
    }
#endif
    if constexpr (do_debug) return mem_read16_debug(addr);
    else return mem_read16_raw(addr);
}

template<bool do_debug>
u32 core::mem_read32(u32 addr) {
#if PC_LOCKSTEP_DIAG
    if (lockstep_reads) {
        const u32 v = mem_read32_raw(addr);
        lockstep_reads->push_back({addr, v, 4, cpu.regs().EIP, clock.master_cycles});
        return v;
    }
#endif
    if constexpr (do_debug) return mem_read32_debug(addr);
    else return mem_read32_raw(addr);
}

template<bool do_debug>
void core::mem_write8(u32 addr, u8 val) {
#if PC_LOCKSTEP_DIAG
    if (lockstep_writes)
        lockstep_writes->push_back({addr, val, 1, cpu.regs().EIP, clock.master_cycles});
#endif
    if constexpr (do_debug) mem_write8_debug(addr, val);
    else mem_write8_raw(addr, val);
}

template<bool do_debug>
void core::mem_write16(u32 addr, u16 val) {
#if PC_LOCKSTEP_DIAG
    if (lockstep_writes)
        lockstep_writes->push_back({addr, val, 2, cpu.regs().EIP, clock.master_cycles});
#endif
    if constexpr (do_debug) mem_write16_debug(addr, val);
    else mem_write16_raw(addr, val);
}

template<bool do_debug>
void core::mem_write32(u32 addr, u32 val) {
#if PC_LOCKSTEP_DIAG
    if (lockstep_writes)
        lockstep_writes->push_back({addr, val, 4, cpu.regs().EIP, clock.master_cycles});
#endif
    if constexpr (do_debug) mem_write32_debug(addr, val);
    else mem_write32_raw(addr, val);
}

u8 core::mem_read8(u32 addr) { return mem_read8<false>(addr); }
u16 core::mem_read16(u32 addr) { return mem_read16<false>(addr); }
u32 core::mem_read32(u32 addr) { return mem_read32<false>(addr); }
void core::mem_write8(u32 addr, u8 val) { mem_write8<false>(addr, val); }
void core::mem_write16(u32 addr, u16 val) { mem_write16<false>(addr, val); }
void core::mem_write32(u32 addr, u32 val) { mem_write32<false>(addr, val); }

u8 core::io_read8_raw(u16 port) {
#if PC_AUDIO_STATE_PROFILE
#if PC_AUDIO_PER_SAMPLE
    u8 shadow_value = 0;
    const bool shadow_applicable = audio_shadow && audio_lazy_dma_peek(*this, port, shadow_value);
#endif
    const u8 traced_value = io_read8_device(port);
#if PC_AUDIO_PER_SAMPLE
    if (shadow_applicable) {
        shadow_reads_checked++;
        if (traced_value != shadow_value) {
            shadow_read_mismatches++;
            if (shadow_read_mismatches <= 200)
                fprintf(stderr,
                        "[PC-AUDIO-SHADOW] read %03x live=%02x lazy=%02x f=%llu c=%llu s=%llu "
                        "rem=%u phase=%u stereo=%d auto=%d\n",
                        port, traced_value, shadow_value,
                        static_cast<unsigned long long>(clock.master_frame),
                        static_cast<unsigned long long>(clock.master_cycles),
                        static_cast<unsigned long long>(io.sample_no),
                        sb16.block_remaining, sb16.phase, sb16.stereo, sb16.auto_init);
        }
    }
#endif
    if (audio_txn_file && audio_txn_relevant(port)) audio_txn_access(port, false, traced_value);
    return traced_value;
#else
    return io_read8_device(port);
#endif
}

// Input Status 1: bit3 = vertical retrace, bit0 = display-disabled, blanking.
u8 core::vga_input_status1() const {
    u64 fpos = (clock.now() - clock.line_start_cycle) % clock.cycles_per_frame;
    u64 lpos = fpos % clock.cycles_per_line;
    bool vretrace = fpos >= (clock.visible_lines * clock.cycles_per_line);
    bool disp_off = vretrace || lpos >= (clock.cycles_per_line * 720 / 900);
    return (vretrace ? 0x08 : 0) | (disp_off ? 0x01 : 0);
}

// Lines past the visible ones are the vertical blank Input Status 1 reports.
u32 core::vga_scanline() const {
    return static_cast<u32>(((clock.now() - clock.line_start_cycle) % clock.cycles_per_frame) / clock.cycles_per_line);
}

u8 core::io_read8_device(u16 port) {
#if PC_AUDIO_STATE_PROFILE
    profile_audio_port(port, false);
#endif
#if !PC_AUDIO_PER_SAMPLE
    u8 lazy_dma_value = 0;
    if (audio_lazy_dma_read(*this, port, lazy_dma_value)) return lazy_dma_value;
    if (audio_io_barrier(*this, port, false)) audio_catchup(clock.now(), 2);
#endif
    if (port >= 0xCF8 && port <= 0xCFF) return pci_config_read8(port);
    if (bx6_pm_decodes(port)) return bx6_pm_read8(port);
    if (ide_bm_decodes(port)) return ide_bm_read8(port);
    if (bx6_smbus_decodes(port)) return bx6_smbus_read8(port);
    if (bx6_elcr_decodes(port)) return pic[port & 1].level_mask;
    if (port >= 0x220 && port <= 0x22F)
        return sound_type == sound_kind::sb16 ? sb16_read(port) : 0xFF;
    if (port >= 0x388 && port <= 0x38B)
        return sound_type != sound_kind::none ? opl3.read(port - 0x388) : 0xFF;
    if (port >= 0x330 && port <= 0x331)
        return sound_type == sound_kind::sb16 ? mpu401_read(port) : 0xFF;
    if (port == 0x201) return gameport_read();
    if (port >= 0x3B0 && port <= 0x3DF) {
        // A fitted AGP card: the bridge's VGA_EN routes these ports to it.
        if (agp_card) [[unlikely]]
            return agp_vga_port(port) && agp_card->vga_decodes(false) ? agp_card->vga_port_read(port) : 0xFF;
        if (port == 0x3DA || port == 0x3BA) {
            vga.io_read(0x3DA); // clears the attribute-controller flip-flop as a real read does
            return vga_input_status1();
        }
        return vga.io_read(port);
    }
    switch (port) {
        case 0x20: case 0x21: return pic[0].read(port & 1);
        case 0xA0: case 0xA1: return pic[1].read(port & 1);
        case 0x40: case 0x41: case 0x42:
            pit_catchup(static_cast<u8>(1u << (port - 0x40)));
            return pit.read(port & 3);
        case 0x43:
            return pit.read(3);
        case 0x60: {
            u8 v = kbc.read_data();
            // The freed buffer releases the clock line; the device sends its next byte.
            if (kbc.q_head != kbc.q_tail) kbc_kick(KBC8042::core::PS2_BYTE_NS);
            return v;
        }
        case 0x64:
            return kbc.status();
        case 0x61: { // port B: bit4 = refresh toggle, bit5 = timer2 out, bits 0/1 = gate/speaker
            pit_catchup((1u << 2));
            // Bit 4 is the DRAM refresh toggle, and on an AT refresh runs continuously. Software
            // polls this bit to measure short delays: Windows 98 Setup spins on it during its CD
            // boot. Channel 1 reloads every 18 PIT ticks, so the bit's half-period is ~15.09 us.
            const u64 refresh_half = clock.timing_hz() * 18 / PIT_HZ;
            const bool refresh = refresh_half && ((clock.now() / refresh_half) & 1);
            u8 v = (io.port61 & 0x0F) | (refresh ? 0x10 : 0) |
                   (pit.ch[2].out ? 0x20 : 0);

            return v; }
        case 0x70: case 0x71: case 0x72: case 0x73: {
            if (port >= 0x72 && board != board_kind::bx6) return 0xff;
            const bool upper = board == board_kind::bx6 && (bx6.isa[0xcb] & 0x04);
            const bool lower = board != board_kind::bx6 || (bx6.isa[0xcb] & 0x01);
            if (!upper && !lower) return 0xff; // both internal RTC banks disabled
            if (port <= 0x71 && !lower) return 0xff;
            if ((port == 0x71 || (port == 0x73 && !upper)) && cmos.index == 0x0A)
                cmos.uip = (clock.now() / (clock.timing_hz() / 2000)) & 1;
            return cmos.read_banked(static_cast<u8>(port), upper);
        }
        case 0x92: return io.a20_port92 ? 2 : 0;
        case 0x3F8: case 0x3F9: case 0x3FA: case 0x3FB:
        case 0x3FC: case 0x3FD: case 0x3FE: case 0x3FF:
            return com1.read(port & 7);
        case 0x3F4: {
            const u8 v = fdc.msr();

            return v;
        }
        case 0x3F5: { // result FIFO
            u8 v = fdc.fifo_out_pos < fdc.fifo_out_n ? fdc.fifo_out[fdc.fifo_out_pos++] : 0xFF;

            return v;
        }
        case 0x3F2: return fdc.dor; // DOR reads back. The BIOS samples bit 2 before writing its own
        case 0x3F7: return 0x00; // DIR: no disk change
        case 0x3F0: case 0x3F1: return 0x00; // status A/B
        case 0x1F0: return static_cast<u8>(io_read16(0x1F0) & 0xFF); // byte read of the word data port
        case 0x1F1: case 0x1F2: case 0x1F3: case 0x1F4: case 0x1F5: case 0x1F6:
            return ata.read_reg(port & 7);
        case 0x1F7: {
            u8 v = ata.read_reg(7);
            update_intr();
            return v;
        } // status: clears IRQ14
        case 0x3F6: return ata.status; // alt status (no IRQ clear)
        // Secondary IDE channel: not fitted. Floating high would read as BSY forever and hang a
        // driver probing it.
        case 0x170: case 0x171: case 0x172: case 0x173:
        case 0x174: case 0x175: case 0x176: case 0x177: case 0x376:
            return 0x00;
        default:
            if (port < 0x10) return dma[0].read(port);
            if (port >= 0x80 && port <= 0x8F) return io.dma_page[port & 0xF];
            if (port >= 0xC0 && port <= 0xDF) return dma[1].read((port - 0xC0) >> 1);
            // The ISA PnP read-data port is relocatable, and the host places it by trying an
            // address and seeing whether isolation works there.
            if (sound_type == sound_kind::sb16 && isapnp.read_port && port == isapnp.read_port &&
                isapnp.phase != isapnp_t::state::wait_key)
                return isapnp_data_read();
            return 0xFF;
    }
}

void core::io_write8_raw(u16 port, u8 val) {
#if !PC_AUDIO_PER_SAMPLE
    if (audio_io_barrier(*this, port, true, val)) audio_catchup(clock.now(), 3);
#endif
#if PC_AUDIO_STATE_PROFILE
    profile_audio_port(port, true, val);
    if (audio_txn_file && audio_txn_relevant(port)) audio_txn_access(port, true, val);
#endif
    if (port >= 0xCF8 && port <= 0xCFF) { pci_config_write8(port, val); return; }
    if (bx6_pm_decodes(port)) { bx6_pm_write8(port, val); return; }
    if (ide_bm_decodes(port)) { ide_bm_write8(port, val); return; }
    if (bx6_smbus_decodes(port)) { bx6_smbus_write8(port, val); return; }
    if (bx6_elcr_decodes(port)) {
        // PIIX4E ELCR1/ELCR2: IRQ0-2, IRQ8 and IRQ13 are edge-only and their bits read back 0
        // (82371AB/EB datasheet 4.2.1.19-20).
        pic[port & 1].set_level_mask(val & ((port & 1) ? 0xde : 0xf8));
        update_intr();
        return;
    }
    if (port == 0x8900) {
        // APM "set system power state: off" reaches the hardware as the eight letters of
        // "Shutdown", one per write, the signal every Bochs-family BIOS emits for it.
        static constexpr char sequence[] = "Shutdown";
        if (val == static_cast<u8>(sequence[shutdown_match])) {
            if (!sequence[++shutdown_match]) {
                shutdown_match = 0;
                guest_power_off = true;
                printf("\n[pc] guest requested power off (APM)");
            }
        } else {
            shutdown_match = val == static_cast<u8>(sequence[0]) ? 1 : 0;
        }
        return;
    }
    if (port == 0x279 || port == 0xA79) { // ISA PnP address and write-data
        if (sound_type == sound_kind::sb16) {
            if (port == 0x279) isapnp_address_write(val); else isapnp_data_write(val);
        }
        return;
    }
    if (port >= 0x330 && port <= 0x331) {
        if (sound_type == sound_kind::sb16) mpu401_write(port, val);
        return;
    }
    if (port >= 0x220 && port <= 0x22F) {
        if (sound_type == sound_kind::sb16) {
            sb16_write(port, val);
#if !PC_AUDIO_PER_SAMPLE
            audio_reschedule_sb16();
#endif
        }
        return;
    }
    if (port >= 0x388 && port <= 0x38B) {
        if (sound_type != sound_kind::none) {
            const bool was_enabled[2] = {opl3.timer_enabled(0), opl3.timer_enabled(1)};
            const u8 old_reload[2] = {opl3.timer_reload(0), opl3.timer_reload(1)};
            opl3.write(port - 0x388, val);
            opl_timers_after_write(was_enabled, old_reload);
        }
        return;
    }
    if (port == 0x201) {
        if (sound_type == sound_kind::sb16) io.gameport_strobe = clock.now();
        return;
    }
    if (port >= 0x3B0 && port <= 0x3DF) {
        if (agp_card) [[unlikely]] {
            if (agp_vga_port(port) && agp_card->vga_decodes(false)) agp_card->vga_port_write(port, val);
            return;
        }
        vga.io_write(port, val);
        return;
    }
    switch (port) {
        case 0x20: case 0x21: pic[0].write(port & 1, val); update_intr(); return;
        case 0xA0: case 0xA1: pic[1].write(port & 1, val); update_intr(); return;
        case 0xF0: // clear the FPU error latch: the IRQ 13 handler's acknowledgement
            if (fpu_ferr_latch) { fpu_ferr_latch = false; pic[1].raise(5, false); update_intr(); }
            return;
        case 0x40: case 0x41: case 0x42: case 0x43:
        {
            const u8 pit_port = static_cast<u8>(port & 3);
            // A control word may latch/read back multiple counters.
            pit_catchup(pit_port < 3 ? static_cast<u8>(1u << pit_port) : 0x07);
            const bool reprogram_irq0 =
                pit_port == 0 ||
                (pit_port == 3 && (val >> 6) == 0 && ((val >> 4) & 3) != 0);
            if (reprogram_irq0 && ev_irq0_live) {
                scheduler.delete_if_exist(ev_irq0_id);
                ev_irq0_id = 0;
            }
            pit.write(port & 3, val);
            if (reprogram_irq0) sched_irq0();
            return;
        }
        case 0x60:
            kbc.write_data(val);
            // A device answers once the byte has gone out and its reply come back; the
            // controller's own D2/D3 output-buffer writes are there at once.
            if (kbc.q_head != kbc.q_tail)
                kbc_kick(kbc.wrote_device ? 2 * KBC8042::core::PS2_BYTE_NS : 0);
            return;
        case 0x64:
            kbc.write_command(val);
            if (kbc.cpu_reset_request) {
                kbc.cpu_reset_request = false;
                cpu.request_reset();
            }
            return;
        case 0x61:
            pit_catchup(1u << 2);
            io.port61 = val;
            pit.ch[2].set_gate(val & 1);
#if !PC_AUDIO_PER_SAMPLE
            if ((val & 2) && !ev_sample_live) {
                const u64 next = io.sample_no + 1;
                scheduler.only_add_abs(static_cast<i64>(io.sample_base +
                    next * clock.timing_hz() / 44100), 0, this, &ev_sample, &ev_sample_live);
            }
#endif
            return;
        case 0x70: case 0x71: case 0x72: case 0x73:
            if (port >= 0x72 && board != board_kind::bx6) return;
            // PIIX4E's NMI latch at 70h (aliased at 72h) is independent of
            // whether either internal RTC RAM bank currently decodes.
            if (board == board_kind::bx6 && !(port & 1))
                cmos.nmi_disabled = (val & 0x80) != 0;
            if (board == board_kind::bx6 &&
                ((port <= 0x71 && !(bx6.isa[0xcb] & 0x01)) ||
                 (port >= 0x72 && !(bx6.isa[0xcb] & 0x05)))) return;
            cmos.write_banked(static_cast<u8>(port), val,
                              board == board_kind::bx6 && (bx6.isa[0xcb] & 0x04));
            return;
        case 0x3F8: case 0x3F9: case 0x3FA: case 0x3FB:
        case 0x3FC: case 0x3FD: case 0x3FE: case 0x3FF:
            com1.write(port & 7, val); return;
        case 0x80:
            io.post_code = val;
            io.dma_page[0] = val;
            return;
        case 0xE9:
            // Debug console: nothing decodes 0xE9 on a real PC.
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (guest_debug_log) fputc(val, stderr);
#endif
            return;
        case 0x401: // BX_PANIC_PORT
        case 0x402: // BX_INFO_PORT
        case 0x403: // BX_DEBUG_PORT
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (port != 0x401 && !guest_debug_log) return;
#else
            if (port != 0x401) return;
#endif
            if (val == '\n' || val == '\0' || bios_msg_n == sizeof bios_msg - 1) {
                if (bios_msg_n) {
                    bios_msg[bios_msg_n] = 0;
                    fprintf(stderr, "[bios:%s] %s\n", port == 0x401 ? "panic" : "info", bios_msg);
                }
                bios_msg_n = 0;
            } else bios_msg[bios_msg_n++] = static_cast<char>(val);
            return;
        case 0x92:
            io.a20_port92 = (val & 2) != 0;
            if (val & 1) {
                cpu.request_reset();
            }
            return;
        case 0x1F0: io_write16_raw(0x1F0, val); return; // byte write of the word data port
        case 0x1F1: case 0x1F2: case 0x1F3: case 0x1F4: case 0x1F5: case 0x1F6:
            ata.write_reg(port & 7, val); return;
        case 0x1F7:
            // A new command replaces any unfinished PIO phase.
            ata_cancel_event();
            ide_dma_cancel();
            ata.write_reg(7, val);
            if (ata.pending_next) ata_kick(ATA_SHORT_BUSY_NS);
            if (!(ata.devctl & 2) && ata.consume_irq()) ata_irq();
            if (ata.dma_pending) ide_dma_command();
            return; // command
        case 0x3F6:
            if ((val & 0x04) && !ata.srst_held) ata_cancel_event();
            ata.write_devctl(val);
            return;
        case 0x3F2: { // DOR: reset edge completes controller reset -> IRQ6 + 4 SENSE-INT polls

            bool was = fdc.dor & 4;
            fdc.dor = val;
            if (!was && (val & 4)) {
                fdc.sense_resets = 4;
                fdc.st0 = 0xC0; // ready-change
                fdc.irq_pending = true;
                if (val & 8) fdc_irq();
            }
            return;
        }
        case 0x3F5: { // command FIFO

            // With DIO pointing at the host the data register belongs to the result phase, and the
            // 8272 does not accept a command byte there.
            if (fdc.result_ready()) return;
            if (fdc.fifo_in_n == 0) {
                fdc.fifo_in[0] = val;
                fdc.fifo_in_n = 1;
                fdc.fifo_in_need = 1 + FDC82077::core::param_len(val);
            } else fdc.fifo_in[fdc.fifo_in_n++] = val;
            if (fdc.fifo_in_n < fdc.fifo_in_need) return;
            fdc.fifo_in_n = 0;
            u8 cmd = fdc.fifo_in[0] & 0x1F;
            fdc.fifo_out_n = fdc.fifo_out_pos = 0;
            if (cmd != 0x08) fdc.sense_resets = 0;
            if (cmd == 0x08) { // SENSE INTERRUPT: immediate result, no IRQ
                if (fdc.sense_resets) {
                    fdc.sense_resets--;
                    fdc.fifo_out[0] = 0xC0 | (3 - (fdc.sense_resets & 3));
                    fdc.fifo_out[0] = 0xC0; // ready-change, drive 0
                    fdc.fifo_out[1] = 0;
                } else if (fdc.irq_pending) {
                    fdc.fifo_out[0] = fdc.st0;
                    fdc.fifo_out[1] = fdc.cyl;
                } else {
                    fdc.fifo_out[0] = 0x80; // invalid: no interrupt pending
                    fdc.fifo_out[1] = 0;
                    fdc.fifo_out_n = 1;
                    fdc.fifo_out_pos = 0;
                    return;
                }
                fdc.irq_pending = fdc.sense_resets != 0;
                fdc.fifo_out_n = 2;
                return;
            }
            if (cmd == 0x03) { // SPECIFY: no result, no IRQ
                fdc.srt = fdc.fifo_in[1] >> 4;
                return;
            }
            if (cmd == 0x04) { // SENSE DRIVE STATUS
                fdc.fifo_out[0] = 0x28 | (fdc.cyl == 0 ? 0x10 : 0);
                fdc.fifo_out_n = 1;
                return;
            }
            if (cmd == 0x10) { // VERSION
                fdc.fifo_out[0] = 0x90;
                fdc.fifo_out_n = 1;
                return;
            }
            switch (cmd) { // RECAL/SEEK/READ/WRITE/READ-ID via event
                case 0x05: case 0x06: case 0x07: case 0x0A: case 0x0D: case 0x0F:
                    fdc_start_command();
                    return;
                default: // 8272 invalid command: result phase, ST0=80
                    fdc.fifo_out[0] = 0x80;
                    fdc.fifo_out_n = 1;
                    return;
            }
        }
        case 0x3F7: return; // CCR (data rate)
        default:
            if (port < 0x10) {
                dma[0].write(port, val);
#if !PC_AUDIO_PER_SAMPLE
                audio_reschedule_sb16();
#endif
                return;
            }
            if (port >= 0x81 && port <= 0x8F) {
                io.dma_page[port & 0xF] = val;
#if !PC_AUDIO_PER_SAMPLE
                audio_reschedule_sb16();
#endif
                return;
            }
            if (port >= 0xC0 && port <= 0xDF) {
                dma[1].write((port - 0xC0) >> 1, val);
#if !PC_AUDIO_PER_SAMPLE
                audio_reschedule_sb16();
#endif
                return;
            }
            return;
    }
}

[[gnu::noinline]] u8 core::io_read8_debug(u16 port) { return io_read8_raw(port); }
[[gnu::noinline]] u16 core::io_read16_debug(u16 port) { return io_read16_raw(port); }
[[gnu::noinline]] u32 core::io_read32_debug(u16 port) { return io_read32_raw(port); }
[[gnu::noinline]] void core::io_write8_debug(u16 port, u8 val) { io_write8_raw(port, val); }
[[gnu::noinline]] void core::io_write16_debug(u16 port, u16 val) { io_write16_raw(port, val); }
[[gnu::noinline]] void core::io_write32_debug(u16 port, u32 val) { io_write32_raw(port, val); }

template<bool do_debug>
u8 core::io_read8(u16 port) {
    if constexpr (do_debug) return io_read8_debug(port);
    else return io_read8_raw(port);
}

template<bool do_debug>
u16 core::io_read16(u16 port) {
    if constexpr (do_debug) return io_read16_debug(port);
    else return io_read16_raw(port);
}

template<bool do_debug>
u32 core::io_read32(u16 port) {
    if constexpr (do_debug) return io_read32_debug(port);
    else return io_read32_raw(port);
}

template<bool do_debug>
void core::io_write8(u16 port, u8 val) {
    if constexpr (do_debug) io_write8_debug(port, val);
    else io_write8_raw(port, val);
}

template<bool do_debug>
void core::io_write16(u16 port, u16 val) {
    if constexpr (do_debug) io_write16_debug(port, val);
    else io_write16_raw(port, val);
}

template<bool do_debug>
void core::io_write32(u16 port, u32 val) {
    if constexpr (do_debug) io_write32_debug(port, val);
    else io_write32_raw(port, val);
}

u8 core::io_read8(u16 port) { return io_read8<false>(port); }
u16 core::io_read16(u16 port) { return io_read16<false>(port); }
u32 core::io_read32(u16 port) { return io_read32<false>(port); }
void core::io_write8(u16 port, u8 val) { io_write8<false>(port, val); }
void core::io_write16(u16 port, u16 val) { io_write16<false>(port, val); }
void core::io_write32(u16 port, u32 val) { io_write32<false>(port, val); }

void core::com1_irq(void *ctx, bool level) {
    auto *th = static_cast<core *>(ctx);
    th->com1_level = level;
    th->pic[0].raise(4, level);
    th->update_intr();
}

void core::update_intr() {
    pic[0].raise(2, pic[1].pending() != 0);
    const bool was_asserted = cpu.pin_intr();
    const bool asserted = pic[0].pending() != 0;
    cpu.set_intr(asserted);
#if PC_AUDIO_STATE_PROFILE
    if (irq_lat_enabled && asserted && !was_asserted && !irq_lat_pending) {
        irq_lat_pending = true;
        irq_lat_raise_cycle = clock.master_cycles;
    }
#endif
    if (asserted && !was_asserted && cpu.interrupts_enabled()) request_cpu_boundary(true);
}

void core::request_cpu_boundary(bool irq_check) {
    if (!virtual_blocks_enabled) return;
    ev_cpu_boundary_irq_check |= irq_check;
    if (ev_cpu_boundary_live) return;
    scheduler.only_add_abs(static_cast<i64>(clock.now()), 0, this, &ev_cpu_boundary,
                           &ev_cpu_boundary_live);
}

void core::scheduler_deadline_changed(void *ptr) {
    auto *th = static_cast<core *>(ptr);
    if (!th) return;
    if (th->clock.dynamic_slice_active && th->scheduler.next_event_tc >= 0) {
        const u64 next = static_cast<u64>(th->scheduler.next_event_tc);
        if (next <= th->clock.dynamic_board_now()) {
            th->clock.cpu_slice.deadline = 0;
            th->cpu.visit([](auto &cpu) { cpu.dynamic_request_break(); });
            th->dynamic_service.due_now++;
            th->dynamic_service.note(
                th->scheduler.first_event
                    ? reinterpret_cast<const void *>(th->scheduler.first_event->bound_func.func[0])
                    : nullptr,
                &dynamic_service_t::census_entry::due_now);
        } else if (next < th->dynamic_service.event_board) {
            th->dynamic_service.event_board = next;
            th->schedule_dynamic_slice();
            th->dynamic_service.rearms++;
            th->dynamic_service.note(
                th->scheduler.first_event
                    ? reinterpret_cast<const void *>(th->scheduler.first_event->bound_func.func[0])
                    : nullptr,
                &dynamic_service_t::census_entry::rearms);
        }
    } else if (th->clock.dynamic_cpu && th->clock.cpu_slice.active &&
               th->scheduler.next_event_tc >= 0)
        th->clock.shorten_cpu_slice(static_cast<u64>(th->scheduler.next_event_tc));
    th->cpu.visit([](auto &cpu) { cpu.refresh_scheduler_deadline(); });
}

void core::dynamic_refresh_tsc() {
    const u64 now = clock.host.counter();
    cpu.visit([&](auto &selected) {
        selected.dynamic_counter = clock.host.counter;
        selected.dynamic_host_work = [](void *opaque, u64 began) { static_cast<core *>(opaque)->dynamic_host_work(began); };
        selected.dynamic_host_work_opaque = this;
        selected.dynamic_host_work_min = clock.dynamic_grid.host_work_min;
        clock.dynamic_grid.tsc_parameters(now, clock.nominal_cpu_hz, dynamic_service.tsc_carry,
                                         selected.dynamic_tsc_counter_start, selected.dynamic_tsc_base,
                                         selected.dynamic_tsc_per_tick);
    });
}

void core::dynamic_host_work(u64 began) {
    if (!clock.dynamic_slice_active) return;
    auto &g = clock.dynamic_grid;
    const u64 shown = cpu.visit([&](auto &selected) { return selected.dynamic_timestamp_at(began); });
    if (!g.host_work(began, clock.host.counter())) return;
    dynamic_service.tsc_carry = shown;
    dynamic_refresh_tsc();
    dynamic_service.event_board = std::min(dynamic_service.event_board, g.target_board);
    schedule_dynamic_slice();
}

void core::dynamic_resume() {
    if (!clock.dynamic || clock.dynamic_live) return;
    if (!dynamic_ready()) {
        std::fprintf(stderr, "[pc-clock] dynamic timing requires the host service timer\n");
        std::abort();
    }
    auto &s = dynamic_service;
    const u64 counter = clock.host.counter();
    auto &grid = clock.dynamic_grid;
    s.pacer.nominal_hz = clock.nominal_cpu_hz;
    const bool resumed = play_signaled.exchange(false, std::memory_order_acq_rel);
    if (!grid.anchored) {
        grid.configure(clock.host.counter_hz, CLOCK::BOARD_HZ, CLOCK::BOARD_HZ / 60, 60, 1);
        grid.anchor(counter, clock.master_cycles);
        s.pacer.frames = 0;
        dynamic_refresh_tsc();
    } else if (resumed) {
        grid.anchor(counter, std::max(clock.master_cycles, clock.dynamic_board_at(s.suspend_counter)));
        s.pacer.frames = 0;
        dynamic_refresh_tsc();
        s.slips++;
    }
    s.resume_counter = counter;
    clock.dynamic_live = true;
    if (frontend_host_ns) {
        input_host_ns = frontend_host_ns;
        input_board = std::max(clock.master_cycles, clock.dynamic_board_at(counter));
        frontend_host_ns = 0;
    }
    if (!ev_mouse_report_live && timed_mouse_reports())
        scheduler.only_add_abs(static_cast<i64>(clock.now() + 10'000'000), 0, this,
                               &ev_mouse_report, &ev_mouse_report_live);
}

void core::dynamic_suspend() {
    if (!clock.dynamic_live) return;
    dynamic_service.suspend_counter = clock.host.counter();
    clock.dynamic_live = false;
}

void core::apply_sse_exact_request() {
    const i32 request = sse_exact_request.exchange(-1, std::memory_order_acq_rel);
    if (request < 0) return;
    bool changed = false;
    cpu.visit([&](auto &selected_cpu) { changed = selected_cpu.set_sse_exact_flags(request != 0); });
    if (changed) std::fprintf(stderr, "[pc] SSE status flags now %s\n", request ? "exact" : "fast");
}

void core::apply_timing_request() {
    const i32 request = timing_request.exchange(-1, std::memory_order_acq_rel);
    if (request < 0) return;
    const auto wanted = static_cast<timing>(request);
    if (wanted == timing::fixed) {
        if (clock.dynamic) leave_dynamic_timing();
        return;
    }
    const bool paced = wanted == timing::paced;
    if (!clock.dynamic) enter_dynamic_timing(paced);
    else if (paced != dynamic_service.paced) set_dynamic_pacing(paced);
}

bool core::enter_dynamic_timing(bool paced) {
    if (dynamic_clock_governor.enabled) {
        std::fprintf(stderr, "[pc-clock] HLE timing and the dynamic clock governor exclude each other: "
                             "the machine stays LLE\n");
        return false;
    }
    if (!dynamic_host_ready) {
        std::fprintf(stderr, "[pc-clock] HLE timing needs a resident host (EL1, WHP) with its service "
                             "timer: the machine stays LLE\n");
        return false;
    }
    const u64 board_tsc = DYNAMIC::board_tsc(clock.master_cycles, CLOCK::BOARD_HZ, clock.nominal_cpu_hz);
    cpu.visit([&](auto &selected) {
        DYNAMIC::enter_dynamic(dynamic_service, clock.dynamic_grid, selected, paced, board_tsc);
    });
    clock.dynamic = true;
    clock.dynamic_live = clock.dynamic_slice_active = false;
    timing_generation.fetch_add(1, std::memory_order_release);
    std::fprintf(stderr, "[pc-clock] LLE gives way to HLE/%s (frame %llu)\n", paced ? "paced" : "uncapped",
                 static_cast<unsigned long long>(clock.master_frame));
    return true;
}

void core::leave_dynamic_timing() {
    cpu.visit([&](auto &selected) {
        DYNAMIC::leave_dynamic(dynamic_service, clock.host, selected, clock.cpu_cycles);
    });
    clock.dynamic = clock.dynamic_live = clock.dynamic_slice_active = false;
    clock.split.rebase(clock.master_cycles, clock.cpu_cycles);
    timing_generation.fetch_add(1, std::memory_order_release);
    std::fprintf(stderr, "[pc-clock] HLE timing gives way to LLE (frame %llu)\n",
                 static_cast<unsigned long long>(clock.master_frame));
}

void core::set_dynamic_pacing(bool paced) {
    DYNAMIC::restart_pacer(dynamic_service, paced);
    cpu.visit([&](auto &selected) { selected.set_dynamic_timing(true, paced); });
    std::fprintf(stderr, "[pc-clock] timing now HLE/%s (frame %llu)\n", paced ? "paced" : "uncapped",
                 static_cast<unsigned long long>(clock.master_frame));
}

void core::begin_dynamic_slice(u64 event_board) {
    dynamic_resume();
    const u64 counter = clock.host.counter();
    if (dynamic_service.stall_ticks && dynamic_service.slice_end_counter &&
        counter - dynamic_service.slice_end_counter > dynamic_service.stall_ticks)
        std::fprintf(stderr, "[pc-hybrid-stall] frame %llu: %.1f ms between slices, %.1f ms of "
                     "them outside the machine (frontend)\n",
                     static_cast<unsigned long long>(clock.master_frame),
                     (counter - dynamic_service.slice_end_counter) * 1000.0 / clock.host.counter_hz,
                     dynamic_service.suspend_counter > dynamic_service.slice_end_counter
                         ? (dynamic_service.resume_counter - dynamic_service.suspend_counter) * 1000.0 /
                               clock.host.counter_hz
                         : 0.0);
    dynamic_service.slice_interrupts = dynamic_service.slice_retries = 0;
    for (auto &entry : dynamic_service.slice_pcs) entry = {};
    bool moved = clock.dynamic_grid.slice_begins(counter);
    moved |= clock.dynamic_grid.advance(counter);
    if (moved) dynamic_refresh_tsc();
    event_board = std::min(event_board, clock.dynamic_grid.target_board);
    const u64 board = std::max(clock.master_cycles, clock.dynamic_board_at(counter));
    dynamic_service.slice_counter = counter;
    dynamic_service.slice_board = board;
    dynamic_service.stall_ticks = dynamic_stall_us * clock.host.counter_hz / 1'000'000;
    dynamic_service.event_board = event_board;
    dynamic_service.slice_cpu_start = clock.cpu_cycles;
    dynamic_service.slices++;
    if (event_board <= board) {
        clock.cpu_slice.deadline = static_cast<i64>(clock.cpu_cycles);
        clock.dynamic_slice_active = true;
        if (cpu.visit([](auto &selected) { return selected.has_native_code_write_ci_resume(); })) {
            cpu.visit([](auto &selected) { selected.dynamic_request_break(); });
            dynamic_service.due_now++;
            clock.host.arm(counter + clock.host.watchdog_ticks);
        }
        return;
    }
    clock.cpu_slice.deadline = DYNAMIC::service::unbounded_deadline;
    dynamic_service.pace_check_board = 0;
    clock.dynamic_slice_active = true;
    clock.host.arm(clock.dynamic_counter_at(event_board));
}

bool core::pace_dynamic_slice() {
    const bool interrupts_on = cpu.regs().F.IF;
    u64 rewound = 0;
    const bool held = dynamic_service.pace(clock.host, clock.dynamic_grid, clock.master_cycles, clock.cpu_cycles,
                                          clock.nominal_cpu_hz, pic[0].isr || pic[1].isr || !interrupts_on,
                                          cpu.pin_intr() && interrupts_on,
                                          cpu.visit([](auto &selected) { return selected.take_wait_loop_cycles(); }),
                                          dynamic_service.slice_wait_ticks, rewound);
    if (rewound) {
        clock.cpu_cycles -= rewound;
        cpu.visit([&](auto &selected) { selected.dynamic_shift_cycles(0 - rewound); });
        dynamic_service.slice_cpu_start -= rewound;
    }
    return held;
}

void core::schedule_dynamic_slice() { dynamic_service.arm(clock.host, clock.dynamic_grid); }

void core::end_dynamic_slice(bool idle) {
    clock.host.disarm();
    dynamic_service.pace_check_board = 0;
    if (clock.host.unprotect_checkpoint) clock.host.unprotect_checkpoint();
    const u64 counter = clock.host.counter();
    clock.dynamic_slice_active = false;
    cpu.visit([&](auto &selected) {
        selected.dynamic_clear_break();
        dynamic_service.tsc_carry = selected.dynamic_timestamp_at(counter);
    });
    clock.dynamic_grid.slice_ends(counter);
    u64 master_end = std::max(clock.master_cycles, clock.dynamic_board_at(counter));
    if (idle) {
        master_end = std::max(master_end, dynamic_service.event_board);
        dynamic_service.idles++;
    }
    if (master_end >= dynamic_service.event_board && !idle) {
        const u64 late = master_end - dynamic_service.event_board;
        dynamic_service.event_slices++;
        dynamic_service.lateness_ns_sum += late;
        dynamic_service.lateness_ns_max = std::max(dynamic_service.lateness_ns_max, late);
    }
    const i64 forced = cpu.visit([](auto &selected) { return selected.take_dynamic_forced_budget(); });
    if (forced < 0 || clock.cpu_cycles >= static_cast<u64>(DYNAMIC::service::unbounded_deadline)) {
        u64 counted = dynamic_service.slice_cpu_start;
        if (forced < 0) counted = std::max(counted, clock.cpu_cycles + static_cast<u64>(forced));
        else dynamic_service.uncounted++;
        const u64 shift = counted - clock.cpu_cycles;
        clock.cpu_cycles = counted;
        cpu.visit([&](auto &selected) { selected.dynamic_shift_cycles(shift); });
        dynamic_service.corrections++;
    }
    auto &s = dynamic_service;
    const u64 slice_ticks = counter - s.slice_counter;
    const u64 waited = idle ? slice_ticks : std::min(s.slice_wait_ticks, slice_ticks);
    s.idle_ticks += waited;
    if (const u64 run = slice_ticks - waited) {
        const u64 ran = clock.cpu_cycles - s.slice_cpu_start;
        const u64 mhz = static_cast<u64>(static_cast<unsigned __int128>(ran) *
                                         clock.host.counter_hz / run / 1'000'000);
        s.rate_ticks[mhz < 250 ? 0 : mhz < 500 ? 1 : mhz < 750                    ? 2 : mhz < 1000                   ? 3
                     : mhz < 2000                   ? 4 : 5] += run;
    }
    if (s.stall_ticks && slice_ticks - waited > s.stall_ticks) {
        std::fprintf(stderr,
            "[pc-hybrid-stall] frame %llu: slice ran %.1f ms (late %.1f ms), %llu cycles, "
            "timer visits %llu, retries %llu, eip %08x\n",
            static_cast<unsigned long long>(clock.master_frame),
            (slice_ticks - waited) * 1000.0 / clock.host.counter_hz,
            master_end > s.event_board ? (master_end - s.event_board) / 1e6 : 0.0,
            static_cast<unsigned long long>(clock.cpu_cycles - s.slice_cpu_start),
            static_cast<unsigned long long>(s.slice_interrupts),
            static_cast<unsigned long long>(s.slice_retries),
            cpu.visit([](auto &selected) { return selected.regs.EIP; }));
        for (const auto &entry : s.slice_pcs) {
            if (!entry.visits) break;
            const char *name = "";
#if !defined(_WIN32)
            Dl_info info{};
            if (dladdr(reinterpret_cast<const void *>(entry.pc), &info) && info.dli_sname)
                name = info.dli_sname;
#endif
            std::fprintf(stderr, "[pc-hybrid-stall]   %llu visits at %p %s\n",
                         static_cast<unsigned long long>(entry.visits),
                         reinterpret_cast<void *>(entry.pc), name);
        }
    }
    if (idle && master_end > s.slice_board) {
        const u64 idle_cycles = static_cast<u64>(static_cast<unsigned __int128>(master_end - s.slice_board) *
                                                 clock.nominal_cpu_hz / CLOCK::BOARD_HZ);
        clock.cpu_cycles += idle_cycles;
        cpu.visit([&](auto &selected) { selected.dynamic_shift_cycles(idle_cycles); });
        s.idle_cycles += idle_cycles;
    }
    s.slice_end_counter = counter;
    s.slice_wait_ticks = 0;
    clock.end_cpu_slice(master_end);
}

#if defined(PC_IRQ_CENSUS)
void core::print_irq_census() const {
    const auto &c = irq0_census;
    if (!c.pit_edges && !pic[0].stat_edges[0]) return;
    std::fprintf(stderr,
        "[pc-irq] IRQ0: PIT edges=%llu raised=%llu (lost in catch-up %llu) merged-at-PIC=%llu "
        "acked=%llu; edge-to-ack <10us %llu <100us %llu <1ms %llu <4ms %llu <16ms %llu <50ms %llu "
        "more %llu\n",
        static_cast<unsigned long long>(c.pit_edges), static_cast<unsigned long long>(c.raises),
        static_cast<unsigned long long>(c.pit_edges - c.raises), static_cast<unsigned long long>(pic[0].stat_merged[0]),
        static_cast<unsigned long long>(pic[0].stat_acks[0]),
        static_cast<unsigned long long>(c.ack_latency[0]), static_cast<unsigned long long>(c.ack_latency[1]),
        static_cast<unsigned long long>(c.ack_latency[2]), static_cast<unsigned long long>(c.ack_latency[3]),
        static_cast<unsigned long long>(c.ack_latency[4]), static_cast<unsigned long long>(c.ack_latency[5]),
        static_cast<unsigned long long>(c.ack_latency[6]));
    for (u32 irq = 1; irq < 16; ++irq) {
        const auto &p = pic[irq >> 3];
        const u32 line = irq & 7;
        if (!p.stat_edges[line] && !p.stat_acks[line]) continue;
        std::fprintf(stderr, "[pc-irq] IRQ%u: edges=%llu merged-at-PIC=%llu acked=%llu\n", irq,
                     static_cast<unsigned long long>(p.stat_edges[line]), static_cast<unsigned long long>(p.stat_merged[line]),
                     static_cast<unsigned long long>(p.stat_acks[line]));
    }
}
#endif

void core::print_dynamic_census() const {
    if (!dynamic_service.slices) return;
    const auto &s = dynamic_service;
    std::fprintf(stderr,
        "[pc-hybrid] slices=%llu timer=%llu forced=%llu retries=%llu idles=%llu rearms=%llu "
        "due-now=%llu event-slices=%llu lateness mean=%.1fus max=%.1fus "
        "cycle-corrections=%llu uncounted=%llu checkpoints=%llu pace-holds=%llu "
        "pace-hold-ms=%.1f pace-to-event=%llu pace-spun=%llu slips=%llu\n",
        static_cast<unsigned long long>(s.slices), static_cast<unsigned long long>(s.interrupts),
        static_cast<unsigned long long>(s.forced), static_cast<unsigned long long>(s.retries),
        static_cast<unsigned long long>(s.idles), static_cast<unsigned long long>(s.rearms), static_cast<unsigned long long>(s.due_now),
        static_cast<unsigned long long>(s.event_slices),
        s.event_slices ? static_cast<f64>(s.lateness_ns_sum) / s.event_slices / 1000.0 : 0.0,
        static_cast<f64>(s.lateness_ns_max) / 1000.0,
        static_cast<unsigned long long>(s.corrections), static_cast<unsigned long long>(s.uncounted),
        static_cast<unsigned long long>(s.checkpoints), static_cast<unsigned long long>(s.pacer.holds),
        clock.host.counter_hz ? s.pacer.hold_ticks * 1000.0 / clock.host.counter_hz : 0.0,
        static_cast<unsigned long long>(s.pacer.event_holds), static_cast<unsigned long long>(s.hold_spins),
        static_cast<unsigned long long>(s.slips));
    {
        const auto &g = clock.dynamic_grid;
        std::fprintf(stderr, "[pc-hybrid] grid: boundaries=%llu; paced frames=%llu unused budget=%.1f ms "
                     "interrupt-service runs=%llu waits forgiven=%llu (%.1f ms)\n",
                     static_cast<unsigned long long>(g.boundaries),
                     static_cast<unsigned long long>(s.pacer.frames),
                     clock.nominal_cpu_hz ? s.pacer.unused_cycles * 1e3 / clock.nominal_cpu_hz : 0.0,
                     static_cast<unsigned long long>(s.service_runs), static_cast<unsigned long long>(s.pacer.forgiven),
                     clock.nominal_cpu_hz ? s.pacer.forgiven_cycles * 1e3 / clock.nominal_cpu_hz : 0.0);
    }
    {
        u64 total = s.idle_ticks;
        for (u64 t : s.rate_ticks) total += t;
        const auto pct = [&](u64 t) { return total ? t * 100.0 / total : 0.0; };
        std::fprintf(stderr, "[pc-hybrid] host time: waits %.1f%%, CPU at eq-MHz <250 %.1f%% "
                     "<500 %.1f%% <750 %.1f%% <1000 %.1f%% <2000 %.1f%% more %.1f%%\n",
                     pct(s.idle_ticks), pct(s.rate_ticks[0]), pct(s.rate_ticks[1]),
                     pct(s.rate_ticks[2]), pct(s.rate_ticks[3]), pct(s.rate_ticks[4]),
                     pct(s.rate_ticks[5]));
    }
    std::fprintf(stderr, "[pc-hybrid] frames by lateness (ms) <1 %llu <2 %llu <4 %llu <8 %llu "
                 "<16 %llu <33 %llu <100 %llu more %llu\n",
                 static_cast<unsigned long long>(s.frame_late[0]), static_cast<unsigned long long>(s.frame_late[1]),
                 static_cast<unsigned long long>(s.frame_late[2]), static_cast<unsigned long long>(s.frame_late[3]),
                 static_cast<unsigned long long>(s.frame_late[4]), static_cast<unsigned long long>(s.frame_late[5]),
                 static_cast<unsigned long long>(s.frame_late[6]), static_cast<unsigned long long>(s.frame_late[7]));
#if defined(PC_IRQ_CENSUS)
    std::fprintf(stderr, "[pc-hybrid] ata: soft-resets=%llu dma-commands=%llu sector-phases=%llu ",
                 static_cast<unsigned long long>(ata.stat_soft_resets),
                 static_cast<unsigned long long>(ata.stat_dma_commands),
                 static_cast<unsigned long long>(ata.stat_sector_phases));
#else
    std::fprintf(stderr, "[pc-hybrid] ata: ");
#endif
    std::fprintf(stderr, "transfer-mode=%02x pio-cycle=%uns disk=%s\n", ata.transfer_mode,
                 ide_pio_cycle_ns(false), ata.media_timing.profile().rpm == 7200 ? "7200rpm" : "5400rpm");
    for (const auto *table : {s.event_census, s.retry_census})
    for (size_t n = 0; n < (table == s.event_census ? 16u : 32u); ++n) {
        const auto &entry = table[n];
        if (!entry.key) continue;
        const char *name = "?";
#if !defined(_WIN32)
        Dl_info info{};
        if (dladdr(entry.key, &info) && info.dli_sname) name = info.dli_sname;
#endif
        std::fprintf(stderr, "[pc-hybrid]   %p %s due-now=%llu rearms=%llu retries=%llu\n",
                     entry.key, name, static_cast<unsigned long long>(entry.due_now),
                     static_cast<unsigned long long>(entry.rearms), static_cast<unsigned long long>(entry.retries));
    }
}

void core::update_dynamic_clock_governor() {
    if (!dynamic_clock_governor.enabled) return;
    const auto now = std::chrono::steady_clock::now();
    auto &g = dynamic_clock_governor;
    if (g.frame_work_started.time_since_epoch().count() == 0) return;
    const f64 elapsed = std::chrono::duration<f64>(now - g.frame_work_started).count();
    g.frame_work_started = {};
    if (elapsed <= 0.0) return;
    const f64 budget = 1.0 / clock.fps;
    const u64 current = clock.cpu_hz;
    const u64 selected = g.control.observe(current, clock.dynamic_min_hz,
                                           clock.dynamic_max_hz, budget, elapsed);
    if (selected != current) {
        cpu.visit([&](auto &cpu) { cpu.set_timestamp_rate(selected / 1'000'000); });
        clock.set_effective_cpu_hz(selected);
        scheduler.max_block_size = static_cast<i64>(clock.master_duration_for_cpu(2000));
    }
}

void core::cpu_block_boundary(void *ptr) {
    static_cast<core *>(ptr)->request_cpu_boundary();
}

void core::cpu_interrupt_boundary(void *ptr) {
    static_cast<core *>(ptr)->request_cpu_boundary(true);
}

// PIT input = 1.193182MHz from the 33.333MHz CPU clock; milliticks keep the fraction

void core::pit_catchup(u8 channel_mask) {
    u64 now = clock.now();
    bool irq0 = false;
    for (u8 n = 0; n < 3; n++) {
        if (!(channel_mask & (1u << n))) continue;
        const u64 elapsed = now - io.pit_last[n];
        io.pit_last[n] = now;
        const u64 scaled = io.pit_phase[n] + elapsed * PIT_HZ;
        const u32 ticks = static_cast<u32>(scaled / clock.timing_hz());
        io.pit_phase[n] = scaled % clock.timing_hz();
        if (!ticks) continue;
        const u64 edges = pit.ch[n].tick(ticks);
        if (n == 0 && edges) {
            irq0 = true;
#if defined(PC_IRQ_CENSUS)
            irq0_census.pit_edges += edges;
#endif
        }
    }
    if (irq0) {
#if defined(PC_IRQ_CENSUS)
        irq0_census.raises++;
        if (!(pic[0].irr & 1)) irq0_census.edge_board = now;
#endif
        pic[0].raise(0, true);
        pic[0].raise(0, false);
        update_intr();
    }
}

void core::sched_irq0() {
    if (ev_irq0_live) return;
    const u32 ticks = pit.ch[0].next_transition();
    if (ticks == PIT8254::CHANNEL::never) return;
    const u64 scaled_ticks = static_cast<u64>(ticks) * clock.timing_hz();
    const u64 remaining = scaled_ticks > io.pit_phase[0] ? scaled_ticks - io.pit_phase[0] : 1;
    const u64 cycles = (remaining + PIT_HZ - 1) / PIT_HZ;
    ev_irq0_id = scheduler.only_add_abs(static_cast<i64>(clock.now() + cycles), 0, this,
                                        &ev_irq0, &ev_irq0_live);
}

void core::ev_irq0(void *ptr, u64, u64, u32) {
    auto *th = static_cast<core *>(ptr);
    th->ev_irq0_id = 0;
    th->pit_catchup(1u << 0);
    th->sched_irq0();
}

#include "pc_bus/audio.inc"

#include "pc_bus/scheduler.inc"


} // namespace PC
