#include "nvxx.h"
#include <algorithm>

namespace NVxx {
bool core::defer_completion(const deferred_completion &completion) {
    if (completion.what == deferred_completion::kind::report && !host.renderer.finished && host.renderer.drawn &&
       port.fenced_reports) {
        deferred_completion queued = completion;
        if (fence_report(queued)) {
            if (!host.render_commands.empty() && hand_over_by_progress &&
               host.renderer.drawn->load(std::memory_order_acquire) >= host.renderer.handed)
                flush_render_commands();
            queued.job = host.render_commands.empty() ? host.renderer.handed : 0;
            if (port.now && !hand_over_by_progress) queued.asked = port.now(port.context);
            if (push_completion(queued) && host.report_pages.add(queued.memory, static_cast<u64>(queued.memory) + 16, memory_size)) {
                ++host.pending_generation;
                publish_pending();
            }
            if (completions.size() >= report_ring::size / 2) complete_through(completions.size() - report_ring::size / 4);
            return true;
        }
    }
    const std::atomic<u64> *finished = host.renderer.finished ? host.renderer.finished :
        completion.what == deferred_completion::kind::report ? host.renderer.drawn : nullptr;
    if (!finished) return false;
    if (on_pull_job && (completion.what == deferred_completion::kind::report ||
                       completion.what == deferred_completion::kind::semaphore)) { // pull_job_takes
        if (!host.render_commands.empty() && finished->load(std::memory_order_acquire) >= host.renderer.handed)
            flush_render_commands();
        deferred_completion queued = completion;
        queued.job = host.render_commands.empty() ? host.renderer.handed : 0;
        completions_due = completions_retired + completions.size();
        push_completion(queued);
        pull_job_asks_look = true;
        return true;
    }
    fence_work work(*this);
    const bool recorded = !host.render_commands.empty();
    if (!recorded && completions.empty() && finished->load(std::memory_order_acquire) >= host.renderer.handed) {
        store_drawn_through(host.renderer.handed);
        return false;
    }
    if (recorded && finished->load(std::memory_order_acquire) >= host.renderer.handed) flush_render_commands();
    deferred_completion queued = completion;
    queued.job = host.render_commands.empty() ? host.renderer.handed : 0;
    completions_due = completions_retired + completions.size();
    push_completion(queued);
    if (port.renderer_wait) {
#if defined(XBOX_DIAG)
        const u64 t0 = on_pull_job ? job_wait_now() : 0;
#endif
        port.renderer_wait(port.context);
#if defined(XBOX_DIAG)
        if (t0) {
            job_waits[2].ns += job_wait_now() - t0;
            job_waits[2].n++;
        }
#endif
    }
    return true;
}

bool core::backing_offset(const dma_address &at, u32 size, u32 &offset) {
    if (at.target == dma_target::local || at.target == dma_target::local_tiled) {
        offset = port.backing_address ? port.backing_address(port.context, at.address) : at.address;
        return static_cast<u64>(offset) + size <= memory_size;
    }
    return port.system_alias && port.system_alias(port.context, at, size, offset);
}

bool core::fence_report(deferred_completion &report) {
    u32 offset;
    if (!report.placed || !backing_offset(report.at, 16, offset)) return false;
    if (!ptimer.read(0x400, report.time[0])) report.time[0] = 0;
    if (!ptimer.read(0x410, report.time[1])) report.time[1] = 0;
    report.fenced = true;
    report.memory = offset;
    report.frame = vblanks;
    return true;
}

void core::publish_report_pages() {
    if (!report_page_emptied) return;
    report_page_emptied = false;
    const auto &was = host.report_pages;
    auto pages = decltype(host.report_pages){};
    for (u64 page = was.begin >> 12; was.begin < was.end && page <= (was.end - 1) >> 12 && page < report_page_refs.size(); ++page)
        if (report_page_refs[page]) pages.add(page << 12, (page + 1) << 12, memory_size);
    bool same = pages.begin == was.begin && pages.end == was.end;
    for (u64 word = pages.begin >> 18; same && pages.begin < pages.end && word <= (pages.end - 1) >> 18; ++word)
        same = pages.bits[word] == was.bits[word];
    if (same) return;
    host.report_pages = std::move(pages);
    ++host.pending_generation;
    publish_pending();
}

void core::settle_reports(u64 begin, u64 end, report_access access) {
    pull_job_tripwire("settle_reports");
    if (writing_completions || !host.report_pages.overlaps(begin, end)) return;
    size_t count = 0;
    u64 report = 0;
    for (auto at = fenced_report_at.lower_bound(static_cast<u32>(std::min<u64>(begin > 15 ? begin - 15 : 0, ~0u)));
        at != fenced_report_at.end() && at->first < end; ++at)
        if (static_cast<u64>(at->first) + 16 > begin && static_cast<size_t>(at->second - completions_retired) + 1 > count) {
            count = static_cast<size_t>(at->second - completions_retired) + 1;
            report = at->first;
        }
    if (!count) return;
    const u64 first = (std::max(begin, report) - report) / 4, last = (std::min(end, report + 16) - 1 - report) / 4;
    const u8 dwords = static_cast<u8>((2u << last) - (1u << first));
    bool passed = false;
    for (size_t n = 0; n < count && !passed; ++n) passed = completions[n].passed;
    if (passed) {
        complete_through(count);
        return;
    }
    if (access != report_access::write && hand_over_by_progress) {
        const u64 number = completions_retired + count - 1;
        if (number != looked_report || !(looked_dwords & dwords)) {
            if (number != looked_report) looked_dwords = 0;
            looked_report = number;
            looked_dwords |= dwords;
            fence_work work(*this);
            completions_due = std::max(completions_due, completions_retired + count);
            if (!completions[count - 1].job) flush_render_commands();
            advance_renderer();
            return;
        }
    }
    if (!hand_over_by_progress && look_early(completions[count - 1], dwords, access)) return;
    complete_through(count);
}

// On a fixed clock the commands of a frame run at once, but a console's GPU has not drawn a frame it took up a moment
// ago. Direct3D's GetVisibilityTestResult finds such a test incomplete, its report's status still the FFFFFFFFh it was
// issued with: a title may ask once a frame and go on with the answer it had (Amped, some 70 tests a frame, looks less
// than a millisecond after the vblank they ran at). So a look at a young report finds it as it is, without stopping
// for the renderer, and one at the same dwords again, as a poll makes, waits. It goes by what the guest does, never by
// how far the renderer is. A title that asks again whatever its look found would never have an answer: overwriting a
// report it only looked at early counts against this, coming back to one counts for it.
bool core::look_early(deferred_completion &report, u8 dwords, report_access access) {
    if (!port.now) return false;
    if (access == report_access::write) {
        looks_dropped += report.looked != 0;
        return false;
    }
    if (report.looked & dwords || port.now(port.context) - report.asked >= report_draw_ns ||
        looks_dropped > 8 + looks_answered / 4) {
        looks_answered += report.looked != 0;
        return false;
    }
    if (access == report_access::read) report.looked |= dwords;
    if (!report.job) {
        fence_work work(*this);
        flush_render_commands();
    }
    return true;
}

void core::complete_through(size_t count) {
    if (!count) return;
    fence_work work(*this);
    completions_due = std::max(completions_due, completions_retired + count);
    u64 job = completions[count - 1].job;
    if (!job) {
        flush_render_commands();
        job = host.renderer.handed;
    }
    if (job && host.renderer.wait_drawn) {
#if defined(XBOX_DIAG)
        const u64 t0 = on_pull_job ? job_wait_now() : 0;
#endif
        host.renderer.wait_drawn(host.renderer.context, job);
#if defined(XBOX_DIAG)
        if (t0) {
            job_waits[0].ns += job_wait_now() - t0;
            job_waits[0].n++;
        }
#endif
    }
    advance_renderer();
}

void core::complete_reports_at_vblank() {
    size_t count = 0;
    // On the dynamic clock the vblank waits for nothing: the reports the renderer has drawn are written, a batch
    // still not handed over is handed over, and the rest stay pending and watched (a read of one waits for its count).
    const std::atomic<u64> *drawn = host.renderer.drawn;
    const u64 done = hand_over_by_progress && drawn ? drawn->load(std::memory_order_acquire) : ~static_cast<u64>(0);
    for (size_t n = 0; n < completions.size(); ++n)
        if (completions[n].fenced) {
            // One looked at early stays for the title to come back to, at 30 frames a second or fewer.
            if (completions[n].frame + (completions[n].looked ? 8 : 2) > vblanks) break;
            if (!completions[n].job && done != ~static_cast<u64>(0)) {
                fence_work work(*this);
                flush_render_commands();
                break;
            }
            if (completions[n].job > done) break;
            count = n + 1;
        }
    complete_through(count);
}

void core::complete(const deferred_completion &completion) {
    switch (completion.what) {
        case deferred_completion::kind::semaphore:
            if (completion.placed) dma_store(completion.at, &completion.value, 4);
            break;
        case deferred_completion::kind::notifier:
            if (completion.placed) write_notifier_at(completion.at);
            break;
        case deferred_completion::kind::report: write_report(completion); break;
        case deferred_completion::kind::pattern_colour: pgraph.regs[graphics::patt_color0 / 4] = completion.value; break;
    }
}

void core::advance_renderer() {
    pull_job_tripwire("advance_renderer");
    if (completions.empty() && !holding_for_renderer) return;
    fence_work work(*this);
    const std::atomic<u64> *finished = host.renderer.finished ? host.renderer.finished : host.renderer.drawn;
    const u64 drawn = finished ? finished->load(std::memory_order_acquire) : ~static_cast<u64>(0);
    bool reports_written = false;
    const bool outer = writing_completions;
    writing_completions = true;
    while (!completions.empty() && completions.front().job && completions.front().job <= drawn &&
          (!completions.front().fenced || completions_retired < completions_due)) {
        if (!completions.front().fenced) store_drawn_through(completions.front().job);
        if (!completions.front().released) complete(completions.front());
        reports_written = reports_written || completions.front().fenced;
        pop_completion();
    }
    writing_completions = outer;
    if (reports_written) publish_report_pages();
    if (finished && (renderer_waiting() || holding_for_renderer) && drawn >= host.renderer.handed)
        flush_render_commands();
}

bool core::push_completion(const deferred_completion &completion) {
    bool marked = false;
    if (completion.fenced) {
        fenced_report_at[completion.memory] = completions_retired + completions.size();
        const u64 pages = (memory_size + 4095) >> 12;
        if (report_page_refs.size() < pages) report_page_refs.resize(pages, 0);
        for (u64 page = completion.memory >> 12; page <= (static_cast<u64>(completion.memory) + 15) >> 12 && page < pages; ++page)
            marked |= !report_page_refs[page]++;
    } else {
        ++unfenced_completions;
    }
    completions.push_back(completion);
    auto &kept = completions.back();
    kept.ring_epoch = push_ring.epoch;
    kept.ring_lap = push_ring.laps;
    kept.ring_at = push_ring_position();
    return marked;
}

void core::pop_completion() {
    const deferred_completion &completion = completions.front();
    if (completion.fenced) {
        const auto at = fenced_report_at.find(completion.memory);
        if (at != fenced_report_at.end() && at->second == completions_retired) fenced_report_at.erase(at);
        for (u64 page = completion.memory >> 12; page <= (static_cast<u64>(completion.memory) + 15) >> 12 && page < report_page_refs.size(); ++page)
            report_page_emptied |= !--report_page_refs[page];
    } else {
        --unfenced_completions;
    }
    completions.pop_front();
    ++completions_retired;
}

void core::clear_completions() {
    completions.clear();
    completions_retired = completions_due = 0;
    unfenced_completions = 0;
    fenced_report_at.clear();
    looked_report = ~static_cast<u64>(0);
    looks_answered = looks_dropped = 0;
    std::fill(report_page_refs.begin(), report_page_refs.end(), 0);
    report_page_emptied = false;
}

bool core::renderer_waiting() const {
    if (unfenced_completions) return true;
    return holding_for_renderer && host.renderer.finished &&
           host.renderer.finished->load(std::memory_order_acquire) < host.renderer.handed;
}

i32 core::request_renderer_wake(void (*wake)()) {
    if (!host.renderer.notify_drawn || !wake) return -1;
    const u64 job = !completions.empty() && completions.front().job ? completions.front().job : host.renderer.handed;
    renderer_wake_job = job;
    if (host.renderer.notify_drawn(host.renderer.context, job, wake)) return 1;
    renderer_wake_job = 0;
    return 0;
}
}
