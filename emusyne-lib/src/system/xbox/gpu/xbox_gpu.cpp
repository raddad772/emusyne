#include "../xbox_bus.h"
#include "component/cpu/x86/host_mmu/ram_watch.h"
#include <algorithm>
#include <cstdio>

namespace XBOX {
// Both configuration mechanism #1 and PBUS use the same PCI state.
// The MMIO alias is independent of CF8 and retains all normal mapping effects.
bool GPU_PORT::config_read(u8 offset, u32 &value) {
    switch (offset) {
        case 0x44: value = 0x00200002; return true;
        case 0x48: value = AGP::port::status(true); return true;
        case 0x4c: value = agp.command; return true;
        default: return pci.read(offset, value);
    }
}

bool GPU_PORT::config_write(u8 offset, u32 value, u32 mask) {
    switch (offset) {
        case 0x44: case 0x48: return true;
        case 0x4c: return agp.write(true, value, mask);
        default: {
            const u32 command = pci.command, ram = pci.ram_bar, mmio = pci.mmio_bar;
            if (!pci.write(offset, value, mask, core::ram_size)) return false;
            if (((command ^ pci.command) & 2) || ram != pci.ram_bar || mmio != pci.mmio_bar)
                bus->cpu.physical_decode_changed();
            return true;
        }
    }
}

namespace {
bool config_window(u32 offset) {
    return offset >= NVxx::regs::PBUS_PCI_BASE && offset < NVxx::regs::PBUS_PCI_END;
}

bool config_lane(u32 offset, u8 width) {
    return (width == 1 || width == 2 || width == 4) && (offset & 3) + width <= 4;
}
}

void GPU_PORT::bind() {
    auto &p = bus->gpu.port;
    p.context = bus;
    p.memory = [](void *b) { return static_cast<core *>(b)->ram_data(); };
    p.host_memory = [](void *b) { return static_cast<core *>(b)->host_ram_data(); };
    p.backing_address = [](void *b, u32 address) {
        return static_cast<core *>(b)->ram_backing_address(address);
    };
    p.coherent_write = [](void *b, u32 offset, const void *data, u32 size) {
        static_cast<core *>(b)->gpu_port.coherent_write(offset, data, size);
    };
    // The NV2A is the Xbox's memory controller: a DMA object's PCI or AGP target addresses the
    // same shared RAM as a local one.
    p.dma_memory = [](void *b, const NVxx::dma_address &at, u32 size) -> const u8 * {
        auto &board = *static_cast<core *>(b);
        const u32 offset = board.ram_backing_address(at.address);
        return static_cast<u64>(offset) + size <= board.ram_size ? board.ram_data() + offset : nullptr;
    };
    p.dma_write = [](void *b, const NVxx::dma_address &at, const void *data, u32 size) {
        auto &board = *static_cast<core *>(b);
        const u32 offset = board.ram_backing_address(at.address);
        if (static_cast<u64>(offset) + size > board.ram_size) return false;
        board.gpu_port.coherent_write(offset, data, size);
        return true;
    };
    p.system_alias = [](void *b, const NVxx::dma_address &at, u32 size, u32 &offset) {
        auto &board = *static_cast<core *>(b);
        offset = board.ram_backing_address(at.address);
        return static_cast<u64>(offset) + size <= board.ram_size;
    };
    // Raster status: 525 lines and 480 shown for the SD modes and 480p, 750 and 720 for 720p. The
    // vblank latches as the beam leaves the last line shown; the lines after it are the blank.
    p.beam = [](void *b, u32 &line, bool &vblank) {
        const auto &board = *static_cast<const core *>(b);
        const u64 period = board.frame_cycles;
        const auto &fp = board.gpu.fp;
        const bool programmed = fp.vdisplay_end && fp.vtotal > fp.vdisplay_end && fp.vtotal < 0x1000;
        const u32 lines = programmed ? fp.vtotal + 1 : 525, visible = programmed ? fp.vdisplay_end + 1 : 480;
        const u64 next = board.gpu_vblank_at ? board.gpu_vblank_at : period, now = board.now();
        const u64 since = now >= next ? (now - next) % period : period - std::min(period, next - now);
        line = (visible + static_cast<u32>(static_cast<unsigned __int128>(since) * lines / period)) % lines;
        vblank = line >= visible;
        return true;
    };
    p.renderer_wait = [](void *b) {
        auto &board = *static_cast<core *>(b);
        if (!board.dynamic.enabled) {
            board.gpu.finish_renderer();
            board.gpu_renderer_poll_at = board.now();
            board.schedule_deadline(board.gpu_renderer_poll_at);
            board.cpu.refresh_scheduler_deadline();
            return;
        }
        if (board.gpu_renderer_poll_at) return;
        const i32 woken = board.dynamic.host.wake ? board.gpu.request_renderer_wake(board.dynamic.host.wake) : -1;
        const u64 ns = woken > 0 ? core::renderer_fallback_ns : core::renderer_poll_ns;
        board.gpu_renderer_poll_at = board.now() + core::timing_hz / 1'000'000 * (ns / 1000);
        board.schedule_deadline(board.gpu_renderer_poll_at);
        board.cpu.refresh_scheduler_deadline();
    };
    p.pending_published = [](void *b) {
        static_cast<core *>(b)->publish_pending_pages();
    };
    // The Xbox's D3D waits for the GPU through fences: the reference count, semaphores, notifies;
    // never the pusher's state.
    p.wait_for_idle_holds = false;
    p.fenced_reports = true;
    p.now = [](void *b) -> u64 { return static_cast<const core *>(b)->now(); };
    p.pull_later = [](void *b, u64 at) {
        auto &board = *static_cast<core *>(b);
        if (board.gpu_renderer_poll_at && board.gpu_renderer_poll_at <= at) return;
        board.gpu_renderer_poll_at = at;
        board.schedule_deadline(at);
        board.cpu.refresh_scheduler_deadline();
    };
    // Its Direct3D patches fences it believes unmet.
    p.lapped_fences_release = true;
    p.fence_work_begin = [](void *b) -> u64 {
        const auto &board = *static_cast<const core *>(b);
        return board.dynamic.enabled && board.dynamic.live ? board.dynamic.host.counter() : 0;
    };
    p.fence_work_end = [](void *b, u64 began) { static_cast<core *>(b)->dynamic_charge(began); };
    // The window shows the frame the game last flipped to, whenever the flip comes: a vblank serviced late (the CPU's
    // thread held up waiting for the host's renderer) does not hold the frame back.
    p.scanout_moved = [](void *b) { static_cast<core *>(b)->seal_flipped_display(); };
#if XBOX_BOOT_DIAG
    p.method_observed = [](void *b, u32 subchannel, u32 method, u32 parameter, bool implemented) {
        const auto &surface = static_cast<core *>(b)->gpu.pgraph.surface;
        if (method == 0x0214) {
            static std::array<u32, 32> seen_zeta{};
            bool seen = false;
            for (u32 value : seen_zeta) if (value == parameter) {
                seen = true;
                break;
            }
            if (!seen) for (u32 &value : seen_zeta) if (!value) {
                value = parameter;
                std::printf("PG_ZETA_BIND off=%08x color=%08x fmt=%08x pitch=%u/%u clip=%ux%u\n", parameter, surface.color_offset, surface.format, surface.pitch, surface.zeta_pitch, surface.clip_w, surface.clip_h);
                break;
            }
        }
        if (implemented) return;
        static std::array<bool, 0x2000> method_seen{};
        if (!method_seen[method & 0x1fff]) {
            method_seen[method & 0x1fff] = true;
            std::printf("PG_UNIMPL method=%04x param=%08x sub=%u\n", method, parameter, subchannel);
        }
    };
    bus->gpu.observe_methods(p.method_observed);
    p.command_fault = [](void *b, const NVxx::pusher_fault &f) {
        auto &fault = static_cast<core *>(b)->diagnostics.gpu_command_fault;
        if (!fault.valid) fault = {f.instance, f.object, f.limit, f.frame, f.address, f.get, f.put, f.word, true};
    };
#endif
}

// The kernel never points the GPU at paging structures.
void GPU_PORT::coherent_write(u32 offset, const void *data, u32 size) {
    if (NVxx::core::on_pull_job) { // a settle on the job: the RAM's watchers are the CPU thread's
        auto &j = bus->pull_job;
        j.request_bytes.assign(static_cast<const u8 *>(data), static_cast<const u8 *>(data) + size);
        j.request_slot = {offset, size};
        j.stores++;
        j.request.store(true, std::memory_order_release);
        if (bus->dynamic.host.wake) bus->dynamic.host.wake();
        while (j.request.load(std::memory_order_acquire) && !j.quit.load(std::memory_order_relaxed)) std::this_thread::yield();
        return;
    }
    X86::host_mmu::device_write(*bus, offset, data, size, X86::host_mmu::ram_writer::gpu);
}

bool core::gpu_mmio_read(u32 offset, u8 width, u32 &value) {
    DIAGNOSTICS::gpu_access_timer timer{diagnostics, dynamic.host.counter};
    advance_gpu(now());
    if (pull_job_busy()) {
        if (offset == 0x800044 && width == 4 && pull_job_free_get(value)) return true;
        if (pull_job_needs_quiet(offset, false)) pull_job_wait(offset);
        else pull_job.free_accesses++;
    }
    if ((offset == 0x9400 || offset == 0x9410) && !gpu.timer_clock_hz()) return false;
    if (offset >= NVxx::regs::PRAMIN && offset < NVxx::regs::PRAMIN + NVxx::regs::instance_bytes)
        return gpu_instance_read(offset - NVxx::regs::PRAMIN, width, value);
    if (!config_window(offset)) {
        pull_job_set_stop();
        const bool ok = gpu.read(offset, width, value);
        pull_job_clear_stop();
        if (ok && offset == 0x800044) diagnostics.get_watch_record(value, cpu.regs.EIP);
        if (pull_job.on && gpu.pull_deferred && pull_job.state.load(std::memory_order_relaxed) == 0) pull_job_post();
        return ok;
    }
    if (!config_lane(offset, width) || !gpu_port.config_read(static_cast<u8>(offset & 0xfc), value)) return false;
    value >>= (offset & 3) * 8;
    if (width < 4) value &= (1u << (width * 8)) - 1;
    return true;
}

bool core::gpu_mmio_write(u32 offset, u8 width, u32 value) {
    DIAGNOSTICS::gpu_access_timer timer{diagnostics, dynamic.host.counter};
    const u64 now = this->now();
    advance_gpu(now);
    if (pull_job_busy()) {
        if (offset == 0x800040 && width == 4 && pull_job_free_put(value)) return true;
        if (pull_job_needs_quiet(offset, true)) pull_job_wait(offset);
        else pull_job.free_accesses++;
    }
    if (offset >= NVxx::regs::PRAMIN && offset < NVxx::regs::PRAMIN + NVxx::regs::instance_bytes)
        return gpu_instance_write(offset - NVxx::regs::PRAMIN, width, value);
    if (!config_window(offset)) {
#if XBOX_BOOT_DIAG
        if (((offset >= 0x3200 && offset < 0x3300) || offset >= NVxx::regs::NV_USER) && diagnostics.gpu_write_count < diagnostics.gpu_writes.size())
            diagnostics.gpu_writes[diagnostics.gpu_write_count++] = {offset, value, gpu.pfifo.cache.dma_get, gpu.pfifo.cache.dma_put, gpu.pfifo.cache.dma_state};
#endif
        const u32 protection = gpu.pfb.protection;
        pull_job_set_stop();
        const bool wrote = gpu.write(offset, width, value);
        pull_job_clear_stop();
        if (!wrote) return false;
        if (pull_job.on && gpu.pull_deferred && pull_job.state.load(std::memory_order_relaxed) == 0) pull_job_post();
        else if (!pull_job.on && gpu.pull_deferred && !gpu_pull_due) { // TEMP
            if (deferred_missed >= 2 && (++deferred_skipped & 7)) {
                deferred_now++;
                gpu.take_deferred_pull();
            } else gpu_pull_due = now + deferred_pull_ns;
        }
        if (protection != gpu.pfb.protection) cpu.physical_decode_changed();
        advance_gpu(now);
        const u64 due = gpu_deadline();
        schedule_deadline(due);
        cpu.refresh_scheduler_deadline();
        return true;
    }
    if (!config_lane(offset, width)) return false;
    const u32 shift = (offset & 3) * 8, mask = width == 4 ? 0xffffffffu : ((1u << (width * 8)) - 1) << shift;
    return gpu_port.config_write(static_cast<u8>(offset & 0xfc), value << shift, mask);
}
}
