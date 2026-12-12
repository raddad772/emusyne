#include "../xbox_bus.h"
#include "component/cpu/x86/host_mmu/ram_watch.h"
#if defined(__linux__)
#include <pthread.h>
#endif
#include "helpers/render_census.h"
#include <algorithm>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include "helpers/test_env.h"
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace XBOX {
// The pull job: on the dynamic clock, uncapped, the GPU's command pull runs on its own host thread while the CPU
// runs beside it (every PUT kick; mode 1, for tests, takes only a flip's pull). On by default on every host: under
// EL1 the job's thread, outside the VM, runs the renderer's host services itself. XBOX_PULL_JOB=0, 1 or 2 overrides
// it for tests.
constexpr u32 default_pull_job = 2;

void core::start_pull_job() {
    const char *v = test_env("XBOX_PULL_JOB");
    const u32 mode = v && *v ? (*v == '0' ? 0u : *v == '1' ? 1u : 2u) : default_pull_job;
    if (!mode || !dynamic.enabled || dynamic.paced || pull_job.on) return;
    pull_job.on = true;
    gpu.pull_job_mode = mode;
    pull_job.resting = pull_job.trial = false;
    pull_job.vblanks = 0;
    pull_job.rest_span = pull_job.rest_first;
    pull_job.judged_at = dynamic.host.counter ? dynamic.host.counter() : 0;
    pull_job.judged_run = pull_job.run_ticks;
    pull_job.judged_parked = pull_job.parked_ticks;
    pull_job.judged_wait = pull_job.wait_ticks;
    pull_job.judged_runs = pull_job.runs;
    pull_job.over = 0;
    if (const char *share = test_env("XBOX_PULL_JOB_REST_SHARE")) pull_job.rest_share = static_cast<u32>(std::strtoul(share, nullptr, 10)); // 101 never rests
    if (const char *ran = test_env("XBOX_PULL_JOB_REST_RAN")) pull_job.rest_ran = static_cast<u32>(std::strtoul(ran, nullptr, 10));
    pull_job.quit.store(false, std::memory_order_relaxed);
    pull_job.state.store(0, std::memory_order_relaxed);
    pull_job.ready.store(false, std::memory_order_relaxed);
    pull_job.worker = std::thread([this] { pull_job_main(); });
    // Like the APU's thread, the job's makes its memory the VM's (under EL1) before the CPU runs on beside it.
    while (!pull_job.ready.load(std::memory_order_acquire)) std::this_thread::yield();
    if (console_diagnostics)
        std::fprintf(stderr, "[pull-job] the GPU's pull runs off the CPU's thread (%s)\n", mode == 1 ? "a flip's pull" : "every PUT");
}

void core::stop_pull_job() {
#if defined(XBOX_DIAG)
    {
        static const char *const names[13]{"job running", "job done, not taken", "CPU pulling", "no work", "stopped job to resume", "held: flip", "held: renderer", "PGRAPH interrupt pending", "PGRAPH FIFO off", "software method", "driver stall", "DMA error", "work, nothing pulling"};
        u64 all = 0;
        for (u64 t : pull_stall.ticks) all += t;
        if (all) for (u32 n = 0; n < 13; ++n) if (pull_stall.ticks[n]) std::fprintf(stderr, "[pull-stall] %-26s %5.1f%% %.0f ms\n", names[n], 100.0 * static_cast<f64>(pull_stall.ticks[n]) / static_cast<f64>(all), static_cast<f64>(pull_stall.ticks[n]) * 1e3 / static_cast<f64>(timing_hz));
    }
#endif

    if (!pull_job.worker.joinable()) return;
    pull_job_wait(~0u);
    pull_job.quit.store(true, std::memory_order_release);
    { std::lock_guard hold(pull_job.lock); }
    pull_job.wake.notify_all();
    pull_job.worker.join();
    pull_job.on = false;
    gpu.pull_job_mode = 0;
    if (!console_diagnostics) return;
    const auto &j = pull_job;
    const f64 ms = dynamic.host.counter_hz ? 1e3 / static_cast<f64>(dynamic.host.counter_hz) : 0.0;
    std::fprintf(stderr, "[pull-job] runs %llu, running %.0f ms, CPU waited %llu times %.1f ms, finishing %.1f ms, stores asked %llu, free accesses %llu\n",
                 static_cast<unsigned long long>(j.runs), static_cast<f64>(j.run_ticks) * ms, static_cast<unsigned long long>(j.waits), static_cast<f64>(j.wait_ticks) * ms, static_cast<f64>(j.finish_ticks) * ms,
                 static_cast<unsigned long long>(j.stores), static_cast<unsigned long long>(j.free_accesses));
    { // where the GPU stood at the end, for a guest that locked up waiting on it
        const auto &f = gpu.pfifo.cache;
        std::fprintf(stderr, "[pull-job] at the end: state=%u resume=%d deferred=%d get=%08x put=%08x dma_state=%08x status=%08x pull0=%08x push0=%08x push1=%08x caches=%08x dma_push=%08x held=%d requested=%08x accepting=%d intr=%08x pmc=%08x waiting=%d poll_at=%llu now=%llu completions=%zu\n",
                     j.state.load(), static_cast<i32>(j.resume), static_cast<i32>(gpu.pull_deferred), f.dma_get, f.dma_put, f.dma_state, f.status, f.pull0, f.push0, f.push1, f.caches, f.dma_push, static_cast<i32>(gpu.pfifo.held), gpu.pfifo.requested,
                     static_cast<i32>(gpu.pgraph.accepting()), gpu.pgraph.pending, static_cast<u32>(gpu.irq()), static_cast<i32>(gpu.renderer_waiting()), static_cast<unsigned long long>(gpu_renderer_poll_at), static_cast<unsigned long long>(master_cycles), gpu.pull_job_completions());
    }
    for (u32 n = 0; n < 2; ++n) {
        const auto &row = j.finish_pulls[n];
        std::fprintf(stderr, "[pull-job] pulls on the CPU's thread after a job that %s: %llu, %.1f ms, longest %.2f ms; over 2 ms %llu, %.1f ms\n", n ? "moved words" : "moved nothing", static_cast<unsigned long long>(row.count), static_cast<f64>(row.ticks) * ms, static_cast<f64>(row.longest) * ms, static_cast<unsigned long long>(row.over2ms), static_cast<f64>(row.over2ms_ticks) * ms);
    }
    std::fprintf(stderr, "[pull-job] rests: %llu windows on, %llu resting; %llu rests, %llu trials; waited through by tenths:", static_cast<unsigned long long>(j.windows_on), static_cast<unsigned long long>(j.windows_resting),
                 static_cast<unsigned long long>(j.rests), static_cast<unsigned long long>(j.trials));
    for (u32 n = 0; n < 10; ++n) std::fprintf(stderr, " %llu", static_cast<unsigned long long>(j.shares[n]));
    std::fprintf(stderr, "; barely ran %llu (rest at %u%% of a run over %u%% of the window)\n", static_cast<unsigned long long>(j.shares[10]), j.rest_share, j.rest_ran);
    std::fprintf(stderr, "[pull-job] fence in reach: GET %llu, PUT %llu\n", static_cast<unsigned long long>(j.get_near_fence), static_cast<unsigned long long>(j.put_near_fence));
#if defined(XBOX_DIAG)
    std::fprintf(stderr, "[pull-job] hand-overs: CPU's thread %llu, %.1f ms; job %llu, %.1f ms\n", static_cast<unsigned long long>(gpu.flush_calls[0]), static_cast<f64>(gpu.flush_ticks[0]) * ms, static_cast<unsigned long long>(gpu.flush_calls[1]), static_cast<f64>(gpu.flush_ticks[1]) * ms);
#endif
    std::fprintf(stderr, "[pull-job] stops: pgraph %llu no-progress %llu channel %llu software %llu notify %llu 2D %llu object %llu REF %llu trap %llu idle %llu flip %llu notifier %llu report %llu semaphore %llu request %llu dry %llu taken back %llu\n", static_cast<unsigned long long>(gpu.pull_job_stops[0]), static_cast<unsigned long long>(j.no_progress),
                 static_cast<unsigned long long>(gpu.pull_job_stops[1]), static_cast<unsigned long long>(gpu.pull_job_stops[2]), static_cast<unsigned long long>(gpu.pull_job_stops[3]),
                 static_cast<unsigned long long>(gpu.pull_job_stops[4]), static_cast<unsigned long long>(gpu.pull_job_stops[5]), static_cast<unsigned long long>(gpu.pull_job_stops[6]),
                 static_cast<unsigned long long>(gpu.pull_job_stops[7]), static_cast<unsigned long long>(gpu.pull_job_stops[8]), static_cast<unsigned long long>(gpu.pull_job_stops[9]),
                 static_cast<unsigned long long>(gpu.pull_job_stops[10]), static_cast<unsigned long long>(gpu.pull_job_stops[11]), static_cast<unsigned long long>(gpu.pull_job_stops[12]),
                 static_cast<unsigned long long>(gpu.pull_job_stops[13]), static_cast<unsigned long long>(gpu.pull_job_stops[14]), static_cast<unsigned long long>(gpu.pull_job_stops[15]));
}

void core::pull_job_main() {
    NVxx::core::on_pull_job = true;
    if (apu_host.thread.setup) apu_host.thread.setup(); // the host's thread setup: under EL1, its heap registered
    pull_job.ready.store(true, std::memory_order_release);
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "pull-job");
#endif
    auto &j = pull_job;
    for (;;) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(50);
        while (j.state.load() != 1 && !j.quit.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < until) {
#if defined(__x86_64__) || defined(_M_X64)
            _mm_pause();
#endif
        }
        if (j.state.load() != 1 && !j.quit.load(std::memory_order_relaxed)) {
            std::unique_lock hold(j.lock);
            j.asleep.store(true);
            j.wake.wait(hold, [&] { return j.quit.load(std::memory_order_relaxed) || j.state.load() == 1; });
            j.asleep.store(false);
        }
        if (j.quit.load(std::memory_order_relaxed)) return;
        j.state.store(2, std::memory_order_release);
        const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
#if defined(XBOX_DIAG)
        // XBOX_LONG_JOB_MS: a job over that long, said with what it did (words, hand-overs, renderer services, where it stopped).
        static const f64 long_job_ms = [] {
            const char *v = std::getenv("XBOX_LONG_JOB_MS");
            return v ? std::strtod(v, nullptr) : 0.0;
        }();
        const u32 get0 = gpu.pfifo.cache.dma_get;
        const u64 mono0 = long_job_ms > 0 ? NVxx::job_wait_now() : 0; // CLOCK_MONOTONIC, for perf -k mono
        const u64 hand0 = gpu.flush_calls[1], hand_ticks0 = gpu.flush_ticks[1];
        u64 svc0[8]{};
        for (u32 k = 0; k < 8; ++k) svc0[k] = jsm::render_census.service_by_ns[1][k].load(std::memory_order_relaxed);
        const auto stops0 = gpu.pull_job_stops;
        const auto waits0 = std::to_array(NVxx::job_waits);
        static const bool job_methods = std::getenv("XBOX_JOB_METHODS") != nullptr; // its hash costs the job
        if (long_job_ms > 0 && job_methods) {
            NVxx::job_methods_on = true;
            for (auto &r : NVxx::job_methods) r = {};
        }
#endif
        gpu.pull_job_running.store(true, std::memory_order_release);
        gpu.pfifo_pull();
        gpu.pull_job_running.store(false, std::memory_order_release);
        if (began) j.run_ticks += dynamic.host.counter() - began;
#if defined(XBOX_DIAG)
        if (began && long_job_ms > 0) {
            const f64 ms = static_cast<f64>(dynamic.host.counter() - began) * 1e3 / static_cast<f64>(dynamic.host.counter_hz);
            if (ms >= long_job_ms) {
                char svc[160] = "";
                size_t at = 0;
                for (u32 k = 0; k < 8; ++k) {
                    const u64 d = jsm::render_census.service_by_ns[1][k].load(std::memory_order_relaxed) - svc0[k];
                    if (d > 100000) at += static_cast<size_t>(std::snprintf(svc + at, sizeof svc - at, " k%u %.1f", k, d / 1e6));
                }
                char stops[160] = "";
                size_t st = 0;
                for (u32 k = 0; k < 16; ++k) if (gpu.pull_job_stops[k] != stops0[k]) st += static_cast<size_t>(std::snprintf(stops + st, sizeof stops - st, " s%u+%llu", k, static_cast<unsigned long long>(gpu.pull_job_stops[k] - stops0[k])));
                std::fprintf(stderr, "[long-job-span] %llu %llu\n", static_cast<unsigned long long>(mono0), static_cast<unsigned long long>(NVxx::job_wait_now()));
                std::fprintf(stderr, "[long-job] f%llu %.1f ms: words %u, hand-overs %llu %.1f ms, services ms:%s; stops:%s; get %08x put %08x\n",
                             static_cast<unsigned long long>(frames), ms, (gpu.pfifo.cache.dma_get - get0) / 4, static_cast<unsigned long long>(gpu.flush_calls[1] - hand0),
                             static_cast<f64>(gpu.flush_ticks[1] - hand_ticks0) * 1e3 / static_cast<f64>(dynamic.host.counter_hz), svc, stops, gpu.pfifo.cache.dma_get, gpu.pfifo.cache.dma_put);
                std::fprintf(stderr, "[long-job]   waits: drawn %llu %.1f ms, settle %llu %.1f ms, look %llu %.1f ms\n",
                             static_cast<unsigned long long>(NVxx::job_waits[0].n - waits0[0].n), (NVxx::job_waits[0].ns - waits0[0].ns) / 1e6,
                             static_cast<unsigned long long>(NVxx::job_waits[1].n - waits0[1].n), (NVxx::job_waits[1].ns - waits0[1].ns) / 1e6,
                             static_cast<unsigned long long>(NVxx::job_waits[2].n - waits0[2].n), (NVxx::job_waits[2].ns - waits0[2].ns) / 1e6);
                std::vector<NVxx::job_method_row> rows;
                for (const auto &r : NVxx::job_methods) if (r.words) rows.push_back(r);
                std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.words > b.words; });
                u64 all = 0;
                for (const auto &r : rows) all += r.words;
                std::fprintf(stderr, "[long-job]   %llu words:", static_cast<unsigned long long>(all));
                for (size_t i = 0; i < rows.size() && i < 8; ++i) std::fprintf(stderr, " %03x:%04x %llu (%llu)", rows[i].key >> 16, rows[i].key & 0xffff, static_cast<unsigned long long>(rows[i].words), static_cast<unsigned long long>(rows[i].runs));
                std::fprintf(stderr, "\n");
            }
        }
#endif
        j.runs++;
        j.state.store(3, std::memory_order_release);
        if (dynamic.host.wake) dynamic.host.wake();
    }
}

void core::pull_job_post() {
    auto &j = pull_job;
    if (j.resting) {
        gpu.pull_deferred = false;
        gpu.pfifo_pull();
        return;
    }
    j.put_count = 0;
    j.get_at_post = gpu.pfifo.cache.dma_get;
    j.fence_at_post = gpu.pull_job_oldest_fence();
    j.put_step = 0;
    j.state.store(1);
    if (j.asleep.load()) {
        { std::lock_guard hold(j.lock); }
        j.wake.notify_one();
    }
}

void core::pull_job_set_stop() {
    if (!pull_job.on || pull_job.resting || pull_job.state.load(std::memory_order_acquire) != 0 || gpu.pull_job_mode < 2) return;
    gpu.pull_wants_job = false;
    gpu.pull_stop_for_job = true;
}

void core::pull_job_clear_stop() {
    if (!gpu.pull_stop_for_job) return;
    gpu.pull_stop_for_job = false;
    if (gpu.pull_wants_job) {
        gpu.pull_wants_job = false;
        gpu.pull_deferred = true;
    }
}

void core::pull_for_cpu_then_job(bool job_moved) {
    if (!pull_job.on || pull_job.resting) {
        gpu.pfifo_pull();
        return;
    }
    const u32 before = gpu.pfifo.cache.dma_get;
    gpu.pull_stop_for_job = true;
    gpu.pull_wants_job = false;
    gpu.pfifo_pull();
    gpu.pull_stop_for_job = false;
    if (gpu.pull_wants_job) {
        gpu.pull_wants_job = false;
        if (!job_moved && gpu.pfifo.cache.dma_get == before) {
            gpu.pfifo_pull();
            return;
        }
        gpu.pull_deferred = true;
        pull_job_post();
    }
}

void core::pull_job_serve() {
    auto &j = pull_job;
    if (!j.request.load(std::memory_order_acquire)) return;
    X86::host_mmu::device_write(*this, j.request_slot.offset, j.request_bytes.data(), j.request_slot.size, X86::host_mmu::ram_writer::gpu);
    j.request.store(false, std::memory_order_release);
}

void core::pull_job_finish(bool go_on) {
    auto &j = pull_job;
    if (j.state.load(std::memory_order_acquire) != 3) return;
    const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
    j.state.store(0, std::memory_order_relaxed);
    if (gpu.pfifo.cache.dma_get == j.get_at_post) j.no_progress++;
    gpu.pull_deferred = false;
    for (u32 n = 0; n < j.put_count; ++n) gpu.pull_job_guard(j.puts[n].put, j.puts[n].last);
    j.put_count = 0;
    gpu.pull_job_publish();
    gpu.pull_job_take_look();
    if (!go_on) j.resume = true;
    else {
        const bool job_moved = gpu.pfifo.cache.dma_get != j.get_at_post;
        const u64 pull_began = dynamic.host.counter ? dynamic.host.counter() : 0;
        pull_for_cpu_then_job(job_moved);
        if (pull_began) {
            const u64 ticks = dynamic.host.counter() - pull_began;
            auto &row = j.finish_pulls[job_moved];
            row.count++;
            row.ticks += ticks;
            row.longest = std::max(row.longest, ticks);
            if (ticks > dynamic.host.counter_hz / 500) {
                row.over2ms++;
                row.over2ms_ticks += ticks;
            }
        }
    }
    const u64 due = gpu_deadline();
    schedule_deadline(due);
    cpu.refresh_scheduler_deadline();
    if (began) j.finish_ticks += dynamic.host.counter() - began;
}

void core::pull_job_wait(u32 offset) {
    auto &j = pull_job;
    if (!j.on || j.state.load(std::memory_order_acquire) == 0) return;
    if (j.state.load(std::memory_order_acquire) != 3) {
        j.waits++;
        const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
        gpu.pull_job_stop.store(true, std::memory_order_relaxed);
        while (j.state.load(std::memory_order_acquire) != 3) {
            pull_job_serve();
#if defined(__x86_64__) || defined(_M_X64)
            _mm_pause();
#elif defined(__aarch64__)
            __asm__ __volatile__("yield");
#endif
        }
        gpu.pull_job_stop.store(false, std::memory_order_relaxed);
        if (began) j.wait_ticks += dynamic.host.counter() - began;
    }
    pull_job_finish(false);
}

// At a vblank. The job rests when, in rest_after windows in a row, it ran at least rest_ran percent of the window
// and the CPU spent over rest_share percent of that running time parked in a wait loop or waiting for the job's
// registers: the guest had nothing to run beside it (Tomb Raider Legend's static pushbuffers, 36% and 80%).
// A job that runs little decides nothing: its share only grows as its running time shrinks, and it costs little.
// A rest of rest_span windows ends in a trial window with the job; a failed trial doubles the next rest, up to
// rest_most.
void core::pull_job_judge() {
    auto &j = pull_job;
    const u32 vblanks = j.trial && j.rest_by_posts ? j.posts_trial_vblanks : j.judge_vblanks;
    if (++j.vblanks < vblanks || j.state.load(std::memory_order_acquire) != 0 || !dynamic.host.counter) return;
    j.vblanks = 0;
    const u64 now = dynamic.host.counter(), window = now - j.judged_at;
    const u64 ran = j.run_ticks - j.judged_run, waited = j.parked_ticks - j.judged_parked + j.wait_ticks - j.judged_wait;
    const bool posted_often = j.runs - j.judged_runs >= u64{vblanks} * j.rest_runs;
    j.judged_at = now;
    j.judged_run = j.run_ticks;
    j.judged_parked = j.parked_ticks;
    j.judged_wait = j.wait_ticks;
    j.judged_runs = j.runs;
    if (j.resting) {
        j.windows_resting++;
        if (--j.rest_left) return;
        j.resting = false;
        j.trial = true;
        j.trials++;
        return;
    }
    j.windows_on++;
    const bool trial = j.trial;
    j.trial = false;
    if (ran * 100 < window && !posted_often) {
        j.shares[10]++;
        j.over = 0;
        if (trial) j.rest_span = j.rest_first;
        return;
    }
    const u64 share = ran ? std::min<u64>(100, waited * 100 / ran) : 100;
    j.shares[std::min<u64>(9, share / 10)]++;
    if ((ran * 100 < window * j.rest_ran && !posted_often) || share <= j.rest_share) { // a job that runs little decides nothing
        j.over = 0;
        if (trial) j.rest_span = j.rest_first;
        return;
    }
    if (!trial && ++j.over < j.rest_after) return;
    j.over = 0;
    if (trial) j.rest_span = std::min(j.rest_span * 2, j.rest_most);
    // Posted often, a trial is short: each of its vblanks pays the hand-offs.
    j.rest_by_posts = posted_often && ran * 100 < window * j.rest_ran;
    j.rest_left = j.rest_span;
    j.resting = true;
    j.rests++;
}

bool core::pull_job_needs_quiet(u32 offset, bool write) const {
    namespace r = NVxx::regs;
    if (offset == r::PFB_WBC) return false;
    if (offset >= 0x2000 && offset < 0x4000) return true; // PFIFO
    if (offset >= r::PGRAPH && offset < r::PGRAPH + r::pgraph_bytes) return true;
    if (offset >= r::PRAMIN && offset < r::PRAMIN + r::instance_bytes) return true;
    if (offset >= r::NV_USER) return true;
    if (write && (offset & r::block_mask) == r::PFB) return true; // protection, tiling
    if (write && offset == r::PCRTC_START && gpu.host.flushes_at_flip()) return true; // a flip hands the batch over
    if (write && (offset & r::block_mask) == r::PMC && offset != r::PMC + 0x100 && offset != r::PMC + 0x140) return true; // an engine's enable
    return false;
}

bool core::pull_job_free_get(u32 &value) {
    if (gpu.pfifo.cache.push1 & 0x1f) return false;
    if (!gpu.pull_job_fence_out_of_reach(pull_job.fence_at_post, gpu.pfifo.cache.dma_put, pull_job.put_step)) {
        pull_job.get_near_fence++;
        return false;
    }
    value = gpu.pull_job_told_get();
    pull_job.free_accesses++;
    return true;
}

bool core::pull_job_free_put(u32 value) {
    auto &j = pull_job;
    if ((gpu.pfifo.cache.push1 & 0x1f) || (value & ~0x1ffffffcu) || j.put_count >= j.puts.size()) return false;
    auto &f = gpu.pfifo.cache;
    const u32 step = std::max(j.put_step, gpu.pull_job_put_step(value, f.dma_put));
    if (!gpu.pull_job_fence_out_of_reach(j.fence_at_post, value, step)) {
        j.put_near_fence++;
        return false;
    }
    j.put_step = step;
    gpu.pull_job_note_put(value, f.dma_put);
    j.puts[j.put_count++] = {value, f.dma_put};
    __atomic_store_n(&f.dma_put, value, __ATOMIC_RELEASE);
    j.free_accesses++;
    return true;
}

#if defined(XBOX_DIAG)
void core::note_pull_stall(u64 now) { // where the pull stood since the last look, in board time
    auto &c = pull_stall;
    const u64 dt = now > c.last ? now - c.last : 0;
    c.last = now;
    if (!c.read) {
        const char *v = std::getenv("XBOX_PULL_STALL_FROM");
        c.from = v ? std::strtoull(v, nullptr, 10) : ~static_cast<u64>(0);
        c.read = true;
    }
    if (frames < c.from) return;
    const auto &f = gpu.pfifo.cache;
    u32 why;
    if (pull_job_busy()) why = pull_job.state.load(std::memory_order_relaxed) == 3 ? 1 : 0;
    else if (f.dma_get == f.dma_put) why = 3;
    else if (pull_job.resume) why = 4;
    else if (gpu.pfifo.held) why = gpu.pgraph.flip_stalled() ? 5 : 6;
    else if (gpu.pgraph.pending) why = 7;
    else if (!(gpu.pgraph.fifo_access & 1)) why = 8;
    else if (f.pull0 & 0x100) why = 9;
    else if (f.status & 0x10) why = 10;
    else if (f.dma_state & 0xe0000000u) why = 11;
    else why = 12;
    c.ticks[why] += dt;
}
#endif
}
