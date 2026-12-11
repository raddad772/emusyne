#include "../nvxx.h"
#include <algorithm>
#include <cstdio>

namespace NVxx {
// Direct3D judges its pushbuffer's free space by GET, and its fences by the semaphores the back
// end releases. On hardware the two move together, the back end a FIFO's depth behind the
// pusher. Direct3D's wait for a fence, finding the fence far enough ahead of GET, patches its two
// placeholder methods into a WAIT_FOR_IDLE and an interrupting NOP. Direct3D takes a reservation
// at a time, 32 KB by default or a long push's own length, and kicks off at each. The writer
// wraps first, moving PUT back to the ring's start or just past it.
void core::new_push_ring(u32 get) {
    ++push_ring.epoch;
    push_ring.start = push_ring.end = get;
    push_ring.step = 0;
    push_ring.wrapped = push_ring.put_wrapped = false;
    __atomic_store_n(&push_ring.outside, false, __ATOMIC_RELEASE);
    push_ring.call_left = false;
}

// Direct3D takes GET for the pusher's place only inside its ring. Out in a recorded pushbuffer it
// goes by the fence last released.
u32 core::told_get() const {
    const auto &cache = pfifo.cache;
    if (!host.renderer.finished) return cache.dma_get;
    const auto &ring = push_ring;
    for (;;) {
        const bool left = __atomic_load_n(&ring.outside, __ATOMIC_ACQUIRE);
        const u32 get = __atomic_load_n(&cache.dma_get, __ATOMIC_ACQUIRE);
        if (left == __atomic_load_n(&ring.outside, __ATOMIC_ACQUIRE))
            return left ? __atomic_load_n(&ring.outside_at, __ATOMIC_ACQUIRE) : get;
    }
}

void core::push_ring_left(u32 at) {
    __atomic_store_n(&push_ring.outside_at, at, __ATOMIC_RELEASE);
    __atomic_store_n(&push_ring.outside, true, __ATOMIC_RELEASE);
}

void core::push_ring_back(u32 at) {
    push_ring.call_left = false;
    __atomic_store_n(&pfifo.cache.dma_get, at, __ATOMIC_RELEASE);
    __atomic_store_n(&push_ring.outside, false, __ATOMIC_RELEASE);
}

u32 core::push_ring_position() const {
    const auto &cache = pfifo.cache;
    const auto &ring = push_ring;
    if (cache.subroutine & 1) return cache.subroutine & ~3u;
    return ring.wrapped && (cache.dma_get < ring.start || cache.dma_get > ring.end) ? ring.left_at : cache.dma_get;
}

void core::note_push_jump(u32 from, u32 to) {
    // A buffer called from the ring may end in a JUMP back, no RETURN, the game clearing SUBROUTINE
    // itself before its next CALL.
    auto &ring = push_ring;
    const auto bring_back = [&] { if (to>=ring.start && to<=std::max(ring.end,ring.outside_at+4))push_ring_back(to); };
    if ((pfifo.cache.subroutine & 1) && ring.outside) {
        bring_back();
        return;
    }
    if (!ring.wrapped) {
        // Atomics: a job's pusher against the CPU's PUT (pull_job_note_put).
        const bool put_wrapped = __atomic_load_n(&ring.put_wrapped, __ATOMIC_ACQUIRE);
        const u32 wrap_put = __atomic_load_n(&ring.wrap_put, __ATOMIC_ACQUIRE);
        if (to < from && put_wrapped && wrap_put >= to && wrap_put < from && wrap_put - to < 0x20000u) {
            ring.start = to;
            ring.end = std::max(ring.end, from + 4);
            ring.wrapped = true;
            ++ring.laps;
        }
    } else if (to == ring.start && to < from) {
        ring.end = std::max(ring.end, from + 4);
        ++ring.laps;
    } else if (from >= ring.start && from < ring.end && (to < ring.start || to > ring.end)) {
        ring.left_at = from + 4;
    }
    if (ring.outside) bring_back();
    else if (to < ring.start || to > std::max(ring.end, from)) push_ring_left(from);
}

void core::guard_ring_lap(u32 put, bool written) {
    guard_ring_lap(put, written, pfifo.cache.dma_put);
}

void core::guard_ring_lap(u32 put, bool written, u32 last) {
    if (!port.lapped_fences_release) return;
    auto &ring = push_ring;
    if (written && put < last) {
        ring.wrap_put = put;
        ring.put_wrapped = true;
    }
    if (ring.wrapped && put > last && last >= ring.start) ring.step = std::max(ring.step, put - last);
    ring.end = std::max(ring.end, put);
    if (completions.empty()) return;
    const u64 lap = ring.laps + (put < push_ring_position() ? 1u : 0u);
    const i64 size = static_cast<i64>(ring.end) - static_cast<i64>(ring.start);
    const i64 reach = std::max(static_cast<i64>(0x20000), 2 * static_cast<i64>(ring.step));
    size_t count = 0;
    for (size_t n = 0; n < completions.size(); ++n) {
        const auto &completion = completions[n];
        if (completion.ring_epoch == ring.epoch &&
           (static_cast<i64>(completion.ring_lap) + 1 - static_cast<i64>(lap)) * size + static_cast<i64>(completion.ring_at) - static_cast<i64>(put) >= reach) break;
        count = n + 1;
    }
    // pull_job_mode: a report waits for the renderer only ahead of a fence to be released now, which may not
    // pass it. Alone it holds nothing up: no commands of the writer's lie over it (Halo has one around nearly every draw).
    size_t reports_before = count;
    if (pull_job_mode >= 2) {
        reports_before = 0;
        for (size_t n = 0; n < count; ++n)
            if (completions[n].what != deferred_completion::kind::report && !completions[n].released) reports_before = n + 1;
    }
    size_t reports = 0;
    for (size_t n = 0; n < reports_before; ++n)
        if (completions[n].what == deferred_completion::kind::report) reports = n + 1;
    // On the dynamic clock the console's GPU takes a PUT at once and the CPU runs on, its vblank on time: the fences
    // lapped over are released without waiting for the renderer to draw the reports before them. Those reports stay
    // pending, watched; one the guest reads waits for its count then.
    if (hand_over_by_progress) {
        for (size_t n = 0; n < reports; ++n)
            if (completions[n].what == deferred_completion::kind::report) completions[n].passed = true;
        reports = 0;
    }
    const u64 retired = completions_retired;
    complete_through(reports);
    count -= std::min<u64>(count, completions_retired - retired);
    const bool outer = writing_completions;
    writing_completions = true;
    // A report not waited for above waits for the renderer: written now, before its count is published, it reads 0.
    for (size_t n = 0; n < count; ++n)
        if (!completions[n].released && completions[n].what != deferred_completion::kind::report) {
            complete(completions[n]);
            completions[n].released = true;
        }
    writing_completions = outer;
}

void core::stall_pusher(u32 error_bits, u32 get, u32 word) {
    // The pusher stops with the error in DMA_STATE and interrupts, DMA_PUSHER: the driver's handler
    // decides how the channel goes on.
    static constexpr const char *causes[8] = {"none", "a CALL inside a subroutine", "an invalid method",
        "a RETURN outside a subroutine", "an invalid command", "cause 5", "a word out of the DMA object's reach", "cause 7"};
    static bool said[8]{};
    if (const u32 cause = error_bits >> 29; !said[cause]) {
        said[cause] = true;
        const auto &cache = pfifo.cache;
        std::fprintf(stderr, "[nvxx] DMA pusher error, %s: GET %08x PUT %08x word %08x, channel instance %05x\n",
                     causes[cause], get, cache.dma_put, word, (cache.dma_instance & 0xffffu) << 4);
    }
    pfifo.cache.dma_state |= error_bits;
    pfifo.pending |= 0x1000; // DMA_PUSHER
}
}
