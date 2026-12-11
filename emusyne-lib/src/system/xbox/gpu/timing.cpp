#include "../xbox_bus.h"
#include "helpers/stall_watch.h"
#include <algorithm>

namespace XBOX {
void core::advance_gpu(u64 now) {
#if defined(XBOX_DIAG)
    note_pull_stall(now);
#endif
    if (pull_job_busy()) {
        pull_job_serve();
        {
            const jsm::stall::scope timed("the pull job's end, the CPU's pull after it");
            pull_job_finish();
        }
        if (pull_job_busy()) {
            const jsm::stall::scope timed("waiting for the pull job");
            if (!gpu_vblank_at || gpu_vblank_at <= now) pull_job_wait(~1u);
            else if (gpu_renderer_poll_at && gpu_renderer_poll_at <= now) pull_job_wait(~2u);
            else {
                gpu.ptimer.advance(now, gpu.timer_clock_hz(), timing_hz);
                lpc.set_device_irq(irq_source::gpu, gpu.irq());
                return;
            }
        }
    }
    gpu.ptimer.advance(now, gpu.timer_clock_hz(), timing_hz);
    // Masking does not stop the vblank latch.
    if (!gpu_vblank_at) gpu_vblank_at = vblank_steps.next();
    const bool sealed = dynamic.enabled && gpu.renderer_displays();
    bool vblanked = false;
    const u64 counter_now = dynamic.enabled && gpu_vblank_at <= now ? dynamic.host.counter() : 0;
    while (gpu_vblank_at <= now) {
        if (counter_now) {
            const u64 due = dynamic.clock.counter_at(gpu_vblank_at), late = counter_now > due ? counter_now - due : 0;
            const u64 quarter = std::max<u64>(1, dynamic.host.counter_hz / 4000);
            u32 bucket = 0;
            for (u64 edge = quarter; bucket < 8 && late >= edge; edge *= 2) ++bucket;
            dynamic.vblank_late[bucket]++;
            dynamic.vblank_late_max = std::max(dynamic.vblank_late_max, late);
        }
        if (gpu.title_paces_flips) keep_title_flip_interval();
        gpu.vblank(!sealed);
        vblanked = true;
        gpu_vblank_at += vblank_steps.next();
    }
    if (vblanked && pull_job.on) pull_job_judge();
    if (gpu_pull_due && gpu_pull_due <= now) { // TEMP
        gpu_pull_due = 0;
        deferred_at_due++;
        deferred_missed++;
        gpu.take_deferred_pull();
    }
    if (gpu.present_waiting && !gpu.present_go) {
        if (!gpu.present_interval) gpu_present_at = now;
        else if (!gpu_present_at && gpu.vblank_count() >= gpu.present_due) gpu_present_at = now + timing_hz / 960;
    }
    if (gpu_present_at && gpu_present_at <= now) {
        gpu_present_at = 0;
        if (gpu.present_waiting) {
            gpu.present_go = true;
            const jsm::stall::scope timed("the CPU's pull, a limited Present let go");
            pull_for_cpu_then_job();
        }
    }
    if (sealed && (vblanked || gpu.display_due())) {
        const jsm::stall::scope timed("display seal");
        gpu.seal_display(scanned_geometry());
    }
    if (gpu_renderer_poll_at && (gpu_renderer_poll_at <= now || gpu.renderer_wake_due())) {
        gpu_renderer_poll_at = 0;
        gpu.renderer_wake_job = 0;
        {
            const jsm::stall::scope timed("renderer completions");
            gpu.advance_renderer();
        }
        {
            const jsm::stall::scope timed("the CPU's pull after a renderer look");
            pull_for_cpu_then_job(); // gpu.pfifo_pull() without a job
        }
        if (gpu.renderer_waiting()) {
            const jsm::stall::scope timed("waiting for the renderer");
            gpu.port.renderer_wait(this);
        }
    }
    if (pull_job.resume && !pull_job_busy()) {
        pull_job.resume = false;
        const jsm::stall::scope timed("the CPU's pull, the job resumed");
        pull_for_cpu_then_job();
    }
    lpc.set_device_irq(irq_source::gpu, gpu.irq());
}

u64 core::gpu_deadline() const {
    const u64 ptimer = gpu.ptimer.deadline(gpu.timer_clock_hz(), timing_hz);
    u64 due = std::min(ptimer, gpu_vblank_at ? gpu_vblank_at : frame_cycles);
    if (gpu_pull_due) due = std::min(due, gpu_pull_due); // TEMP
    if (gpu_present_at) due = std::min(due, gpu_present_at);
    // A job the CPU's access stopped goes back at once. Left to the next device event, a CPU spinning on a fence in
    // RAM (Conker's IsBusy, about 40 traps' stops a frame's worth) touched no device, and the pull it waits on sat stopped.
    if (pull_job.resume && !pull_job_busy()) return std::min(due, master_cycles);
    // And a job that has ended is taken at once: its wake only stops the CPU if something is due. Half of Conker's
    // heavy scene went by with the job done and untaken, the CPU spinning on a fence behind it (21 flips against 30).
    if (pull_job.on && pull_job.state.load(std::memory_order_acquire) == 3) return std::min(due, master_cycles);
    if (gpu_renderer_poll_at && !pull_job_busy() && gpu.renderer_wake_due()) return std::min(due, master_cycles);
    return gpu_renderer_poll_at ? std::min(due, gpu_renderer_poll_at) : due;
}

bool core::recompute_pending_cpu() {
    const auto &host = gpu.host;
    u64 begin = ~static_cast<u64>(0), end = 0;
    const auto span = [&](u64 from, u64 to) {
        if (from < to) {
            begin = std::min(begin, from);
            end = std::max(end, to);
        }
    };
    span(host.store_begin, host.store_end);
    span(host.recorded_writes.begin, host.recorded_writes.end);
    span(host.recorded_reads.begin, host.recorded_reads.end);
    span(host.report_pages.begin, host.report_pages.end);
    const auto &dsps = apu_host.dsps;
    span(dsps.trapped.begin, dsps.trapped.end);
    const size_t words = static_cast<size_t>((static_cast<u64>(gpu.memory_size) + (static_cast<u64>(64) << 12) - 1) >> 18);
    pending_cpu_previous = pending_cpu_pages;
    if (pending_cpu_previous.size() != words) pending_cpu_previous.assign(words, 0);
    pending_cpu_pages.assign(words, 0);
    if (begin >= end) {
        pending_cpu_begin = pending_cpu_end = 0;
        pending_read_pages.assign(words, 0);
        pending_read_begin = pending_read_end = 0;
        return false;
    }
    const auto merge = [&](const std::vector<u64> &bits, u64 from, u64 to) {
        if (from >= to) return;
        if (bits.empty()) {
            const u64 last = std::min<u64>((to - 1) >> 12, words * 64 - 1);
            for (u64 page = from >> 12; page <= last; ++page) pending_cpu_pages[page >> 6] |= static_cast<u64>(1) << (page & 63);
            return;
        }
        for (size_t n = 0; n < std::min(words, bits.size()); ++n) pending_cpu_pages[n] |= bits[n];
    };
    merge(host.store_pages, host.store_begin, host.store_end);
    merge(host.recorded_writes.bits, host.recorded_writes.begin, host.recorded_writes.end);
    merge(host.report_pages.bits, host.report_pages.begin, host.report_pages.end);
    merge(dsps.trapped.bits, dsps.trapped.begin, dsps.trapped.end);
    pending_read_previous.swap(pending_read_pages);
    if (pending_read_previous.size() != words) pending_read_previous.assign(words, 0);
    pending_read_pages = pending_cpu_pages;
    {
        u64 read_begin = ~static_cast<u64>(0), read_end = 0;
        const auto read_span = [&](u64 from, u64 to) {
            if (from < to) {
                read_begin = std::min(read_begin, from);
                read_end = std::max(read_end, to);
            }
        };
        read_span(host.store_begin, host.store_end);
        read_span(host.recorded_writes.begin, host.recorded_writes.end);
        read_span(host.report_pages.begin, host.report_pages.end);
        read_span(dsps.trapped.begin, dsps.trapped.end);
        pending_read_begin = read_begin < read_end ? static_cast<u32>(std::min<u64>(read_begin, 0xffffffffu)) : 0;
        pending_read_end = read_begin < read_end ? static_cast<u32>(std::min<u64>(read_end, 0xffffffffu)) : 0;
    }
    merge(host.recorded_reads.bits, host.recorded_reads.begin, host.recorded_reads.end);
    pending_cpu_begin = static_cast<u32>(std::min<u64>(begin, 0xffffffffu));
    pending_cpu_end = static_cast<u32>(std::min<u64>(end, 0xffffffffu));
    pending_cpu_joined.assign(words, 0);
    pending_cpu_joined_writes.assign(words, 0);
    size_t first = words, last = 0;
    for (size_t n = begin >> 18; n < words && n <= (end - 1) >> 18; ++n) {
        const u64 reads = pending_read_pages[n] & ~pending_read_previous[n];
        const u64 writes = pending_cpu_pages[n] & ~pending_cpu_previous[n] & ~pending_read_pages[n];
        if (!(reads | writes)) continue;
        pending_cpu_joined[n] = reads;
        pending_cpu_joined_writes[n] = writes;
        first = std::min(first, n);
        last = n;
    }
    if (first == words) return false;
    pending_joined_begin = static_cast<u32>(first << 18);
    pending_joined_end = static_cast<u32>(std::min<u64>(static_cast<u64>(last + 1) << 18, 0xffffffffu));
    return true;
}

bool core::settle_pending_ram_now(u32 physical, u32 bytes, bool write, NVxx::core::report_access reports,
                                  bool page_fault) {
    dsp_page_touched(physical, bytes);
    pull_job_wait(~3u);
    cpu.clear_wait_mark();
    const jsm::stall::scope timed("GPU hand-over (settle, page)", physical >> 12);
    gpu.hand_over_for(physical, static_cast<u64>(physical) + bytes, write, page_fault);
    gpu.settle_memory(physical, physical + bytes);
    gpu.settle_reports(physical, static_cast<u64>(physical) + bytes, reports);
    return true;
}
}
