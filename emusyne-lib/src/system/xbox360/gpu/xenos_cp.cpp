// Xenos's command processor: guest memory as it reads and writes it, its registers, the ring and its packets.
#include <algorithm>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#define XXH_INLINE_ALL
#include "helpers/emu_rdtsc.h"
#include "xenos_texture.h"
#include "vendor/xxhash/xxhash.h"
#include "helpers/ram_write_log.h"
#include "component/gpu/coherence/source_check.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xenos_cp.h"
#include "xenos_dump.h"
#include "xenos_export.h"
#include "xenos_tessellation.h"

namespace XBOX360::XENOS {

namespace {
// PM4 type-3 opcodes (Xenia's xenos.h names, after AMD's).
enum : u32 {
    ME_INIT = 0x48, NOP = 0x10, INDIRECT_BUFFER = 0x3f, INDIRECT_BUFFER_PFD = 0x37, WAIT_FOR_IDLE = 0x26,
    WAIT_REG_MEM = 0x3c, REG_RMW = 0x21, REG_TO_MEM = 0x3e, MEM_WRITE = 0x3d, COND_WRITE = 0x45,
    EVENT_WRITE = 0x46, EVENT_WRITE_SHD = 0x58, EVENT_WRITE_EXT = 0x5a, EVENT_WRITE_ZPD = 0x5b,
    DRAW_INDX = 0x22, DRAW_INDX_2 = 0x36, VIZ_QUERY = 0x23, SET_CONSTANT = 0x2d, SET_CONSTANT2 = 0x55,
    SET_SHADER_CONSTANTS = 0x56, LOAD_ALU_CONSTANT = 0x2f, IM_LOAD = 0x27, IM_LOAD_IMMEDIATE = 0x2b,
    INVALIDATE_STATE = 0x3b, CONTEXT_UPDATE = 0x5e, INTERRUPT = 0x54, SET_BIN_MASK = 0x50, SET_BIN_SELECT = 0x51,
    SET_BIN_MASK_LO = 0x60, SET_BIN_MASK_HI = 0x61, SET_BIN_SELECT_LO = 0x62, SET_BIN_SELECT_HI = 0x63,
};

// An endian mode's swap (Xenia's GpuSwap).
u32 gpu_swap(u32 v, u32 mode) {
    switch (mode & 3) {
        case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
        case 2: return std::byteswap(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

// SET_CONSTANT's and LOAD_ALU_CONSTANT's types: where each starts in the register file.
bool constant_base(u32 type, u32 &base) {
    static constexpr u32 bases[] = {0x4000, 0x4800, 0x4900, 0x4908, 0x2000}; // ALU, fetch, bool, loop, registers
    if (type >= 5) return false;
    base = bases[type];
    return true;
}

// The host's milliseconds since the first call: the traces' times.
double trace_ms() {
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}
} // namespace

// (A replay's command processor is never reset: it asks for this itself.)
void core::read_keep_budget() {
    keep_budget = u64{test_env("XBOX360_KEEP_MB") ? static_cast<u64>(std::strtoull(test_env("XBOX360_KEEP_MB"), nullptr, 10)) : 256} << 20;
}

void core::reset() {
    file.fill(0);
    rb_base = rb_cntl = rb_rptr_addr = rb_wptr_delay = rptr = wptr = rb_rptr_wr = 0;
    me_cntl = REG::ME_CNTL_HALT;
    scratch_umsk = scratch_addr = 0;
    cpu_int_status = cpu_int_cntl = 0;
    bin_mask = bin_select = ~0ull;
    // Resolves kept on the GPU: into RAM, as the hardware's RAM holds them through a reset (and
    // the renderer's copies let go, so none stands for RAM after it).
    if (renderer.release_kept) {
        char failed[200] = {};
        u32 b = 0, e = 0;
        if (!renderer.release_kept(renderer.context, 0, ~0u, &b, &e, failed, sizeof failed))
            std::fprintf(stderr, "[xenos CP] at a reset, kept resolves not put into RAM: %s\n", failed);
    }
    if (port.kept_pages) port.kept_pages(port.context, 0, static_cast<u32>(std::min<u64>(port.ram_size, 0xffffffffu)), false);
    pending.clear();
    taken_back = {};
    late_interrupts.clear();
    picture_jobs = {}, picture_new = false, picture_turn = pictures_hold_end = 0;
    late_writes.clear();
    event_writes.clear();
    answers.clear();
    answers_asked = answers_in = writes_said = interrupts_said = 0;
    just_interrupted = false;
    note_tells();
    pending_job = handed_job = ram_job = data_job = sync_job = resolve_job = waited_job = 0;
    waited_batch = false;
    jobs_unsettled = false;
    textures = {};
    batch_resolves = false;
    zpd_count = zpd_draws = 0;
    zpd_open = zpd_missed = zpd_unhanded = false;
    zpd_waiting.clear(), zpd_lines = {};
    resolve_trace = test_env("XBOX360_RESOLVE_TRACE") != nullptr;
    keep_resolves = !(test_env("XBOX360_RESOLVE_READBACK") && test_env("XBOX360_RESOLVE_READBACK")[0] == '1');
    keep_paused = false;
    read_keep_budget();
    keep_over_budget = false;
    draw_trace = resolve_trace && (test_env("XBOX360_RESOLVE_TRACE")[0] == '2' || test_env("XBOX360_RESOLVE_TRACE")[0] == '3');
    waiting = false;
    posted.store(false, std::memory_order_relaxed);
    posted_wptr.store(0, std::memory_order_relaxed);
    run_owed = false;
    loaded = {};
    held_ibs = {};
    held_depth = 0;
    commands.clear();
}

// RAM's 512 MB are GPU addresses 0 up. An address in the memory hub's PG or WRITEBACK aperture (set
// by Direct3D through the ring, REG::PG_START) is taken as its low 29 bits, as Xenia takes every GPU
// address (its TranslatePhysical): no source says where those apertures lead. 1888's bootanim writes
// a fence into the WRITEBACK aperture (C0000282), which lands so at 0x280, a gap between the
// hypervisor's interrupt vectors that nothing else uses.
bool core::physical(u32 address, u32 &at, char *why, size_t why_size) const {
    const u32 a = address & ~3u;
    if (port.ram && u64{a} + 4 <= port.ram_size) {
        at = a;
        return true;
    }
    const auto in = [&](u32 start, u32 size) { return file[size] && a >= file[start] && u64{a} + 4 <= u64{file[start]} + file[size]; };
    if (port.ram && (in(REG::PG_START, REG::PG_SIZE) || in(REG::WRITEBACK_START, REG::WRITEBACK_SIZE)) &&
        u64{a & 0x1fffffffu} + 4 <= port.ram_size) {
        report_unmodelled("xenos CP", "an address in the memory hub's PG or WRITEBACK aperture: its low 29 bits (Xenia's rule, inferred)");
        at = a & 0x1fffffffu;
        return true;
    }
    std::snprintf(why, why_size, "Xenos CP: GPU address %08x is in no known aperture (RAM's 512 MB, PG, WRITEBACK)", address);
    return false;
}

bool core::ram_read(u32 address, u32 &value, char *why, size_t why_size) const {
    u32 at = 0;
    if (!physical(address, at, why, why_size)) return false;
    const u8 *p = port.ram + at;
    value = gpu_swap(u32{p[0]} | u32{p[1]} << 8 | u32{p[2]} << 16 | u32{p[3]} << 24, address);
    return true;
}

// Real time (XBOX360_PROMPT_INTERRUPTS=0 turns it off): Direct3D's interrupt handshake not held for
// the host's GPU (Xenia's way). The scratch registers' writebacks land in RAM at once and an INTERRUPT is
// raised as the CP reaches it, not once the renderer has done the work before it: what that work
// read the CP captured as it recorded it, so only its writes into RAM (resolves, fences) come later,
// and the fences (EVENT_WRITE, MEM_WRITE) still wait for it.
bool core::prompt_interrupts() const {
    static const bool prompt = [] {
        const char *v = test_env("XBOX360_PROMPT_INTERRUPTS");
        return !v || v[0] != '0';
    }();
    return prompt && async_resolves.load(std::memory_order_relaxed);
}

bool core::ram_write(u32 address, u32 value, char *why, size_t why_size, bool now) {
    u32 at = 0;
    if (!physical(address, at, why, why_size)) return false;
    if (keep_resolves && any_page_kept(at, u64{at} + 4))
        for (const auto &p : pending)
            if (p.kept && at < p.end && at + 4 > p.begin) {
                if (!release_kept(at & ~0xfffu, (at & ~0xfffu) + 0x1000, why, why_size, 4)) return false;
                break;
            }
    // A write the CPU can see comes after the resolves before it, as the GPU's fences do: in real
    // time handed to the renderer to make once they are done, else made once they are.
    // XBOX360_RPTR_LATE=1 (a bisecting aid): the read pointer's writeback too, as fences are (else at
    // once: the CP's progress, not the GPU's work).
    static const bool rptr_late = test_env("XBOX360_RPTR_LATE") != nullptr;
    if ((address != rb_rptr_addr || rptr_late) && jobs_unsettled && !now) {
        // XBOX360_FENCES_AFTER_ALL=1: after every job handed over (as before 2026-12-14), else only after the
        // jobs that write RAM themselves (data_job): what a CPU can see of the GPU's work before it. Draws
        // into EDRAM it cannot see, and their inputs were copied as they were recorded. Far Cry 3 writes
        // ~2,100 such words a second and calls back after them ~170 times; each waited for every draw
        // before it, 3.5 ms.
        static const bool after_all = test_env("XBOX360_FENCES_AFTER_ALL") && test_env("XBOX360_FENCES_AFTER_ALL")[0] == '1';
        if (!after_all && async_resolves.load(std::memory_order_relaxed) && renderer.finished) {
            const u32 word = gpu_swap(value, address);
            if (chip_waits()) {
                // The CP's own: in its order with its INTERRUPTs, which wait for the same (a callback's message is there when it is called).
                if (waited_batch || batch_has_sync()) flush_batch(3);
                const u64 after = std::max(waited_job, sync_job);
                if (!late_writes.empty() || !answers.empty() || !renderer.finished(renderer.context, after)) {
                    if (draw_trace && tracing.load(std::memory_order_relaxed))
                        std::fprintf(stderr, "[xenos cp] memory write %08x = %08x (after the work the CP waited for)\n", address, value);
                    late_writes.push_back({after, at, word, ~0ull, answers_asked, ++writes_said});
                    note_tells();
                    return true;
                }
            } else if (batch_resolves || zpd_unhanded || batch_writes_ram()) {
                if (fence_can_wait()) {
                    late_writes.push_back({0, at, word}); // (its job's number once the batch goes: flush_batch)
                    note_tells();
                    if (deferred_writes.size() < DEFERRED_LIMIT || deferred_writes.contains(at & ~3u)) deferred_writes[at & ~3u] = word;
                    else deferred_overflow = true;
                    return true;
                }
                flush_batch(3);
            }
            if (chip_waits() || (late_writes.empty() && (!data_job || renderer.finished(renderer.context, data_job)))) {
                // None pending: made now (below).
            } else {
                if (draw_trace && tracing.load(std::memory_order_relaxed))
                    std::fprintf(stderr, "[xenos cp] memory write %08x = %08x (after the GPU's writes into RAM)\n", address, value);
                late_writes.push_back({data_job, at, word});
                note_tells();
                ram_job = std::max(ram_job, data_job), ram_job_kind = data_job_kind;
                if (deferred_writes.size() < DEFERRED_LIMIT || deferred_writes.contains(at & ~3u)) deferred_writes[at & ~3u] = word;
                else deferred_overflow = true;
                return true;
            }
        } else if (async_resolves.load(std::memory_order_relaxed) && renderer.write_later) {
            if (draw_trace && tracing.load(std::memory_order_relaxed))
                std::fprintf(stderr, "[xenos cp] memory write %08x = %08x (after the renderer)\n", address, value);
            // After the batch being recorded, whose resolves and query writes come before it.
            if (batch_resolves || zpd_unhanded) flush_batch(3);
            u64 w0, w1;
            w0 = emu_rdtsc();
            pending_job = renderer.write_later(renderer.context, at, gpu_swap(value, address));
            renderer_writes_later = true;
            handed_job = std::max(handed_job, pending_job);
            ram_job = sync_job = pending_job, ram_job_kind = sync_job_kind = 4;
            if (deferred_writes.size() < DEFERRED_LIMIT || deferred_writes.contains(at & ~3u)) deferred_writes[at & ~3u] = gpu_swap(value, address);
            else deferred_overflow = true; // too many to list: any poll waits
            w1 = emu_rdtsc();
            renderer_ticks.fetch_add(w1 - w0, std::memory_order_relaxed);
            renderer_calls[2].fetch_add(1, std::memory_order_relaxed);
            renderer_call_ticks[2].fetch_add(w1 - w0, std::memory_order_relaxed);
            return true;
        } else if (!settle_pending("a CPU-visible write", why, why_size)) return false;
    }
    // XBOX360_RESOLVE_TRACE=2: the CPU-visible writes packets make (not the read pointer's).
    if (draw_trace && address != rb_rptr_addr && tracing.load(std::memory_order_relaxed))
        std::fprintf(stderr, "[xenos cp] memory write %08x = %08x\n", address, value);
    const u32 v = gpu_swap(value, address);
    u8 *p = port.ram + at;
    for (u32 i = 0; i < 4; ++i) p[i] = static_cast<u8>(v >> (8 * i));
    written_counts[address == rb_rptr_addr ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
    if (port.memory_written && !quiet_writes) port.memory_written(port.context);
    return true;
}

void core::write_back_rptr() {
    if ((rb_cntl & REG::CNTL_NO_UPDATE) || !rb_rptr_addr) return;
    char why[160];
    if (!ram_write(rb_rptr_addr, rptr, why, sizeof why)) {
        report_unmodelled("xenos CP", "the read pointer's writeback address is outside RAM: not written", rb_rptr_addr);
        return;
    }
    report_unmodelled("xenos CP", "read pointer written back where the CP stops (RB_BLKSZ's cadence not modelled)");
}

bool core::write_register(u32 index, u32 value, char *why, size_t why_size) {
    if (index >= REG::REGISTER_COUNT) {
        std::snprintf(why, why_size, "Xenos CP: a packet writes register %04x (%08x), past the register file", index, value);
        return false;
    }
    // The context and the constants (most of a ring's writes): kept, once each has been reported (below).
    static const bool watched = test_env("XBOX360_REG_WATCH") != nullptr;
    if (index >= render_command::CONTEXT_BASE && !watched && written_reported[index]) {
        file[index] = value;
        if (constants_coming && index - 0x4000u < 0x800u) constant_written(index - 0x4000u); // (as below)
        return true;
    }
    // XBOX360_REG_WATCH=first,last[,from frame] (hex register indices): each write into that range, with
    // the frame and the packet writing it (its opcode; 0x100 a type-0 register write), the first 4,000.
    static u32 watch_first = 1, watch_last = 0;
    static unsigned long long watch_from = 0;
    static long watch_left = [] {
        const char *e = test_env("XBOX360_REG_WATCH");
        if (!e) return 0L;
        if (std::sscanf(e, "%x,%x,%llu", &watch_first, &watch_last, &watch_from) < 2) watch_last = watch_first;
        return 4000L;
    }();
    if (watch_left > 0 && index >= watch_first && index <= watch_last && frame.load(std::memory_order_relaxed) >= watch_from) {
        --watch_left;
        std::fprintf(stderr, "[xenos reg watch] frame %llu: %04x = %08x (%g) by packet %02x\n",
                     static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), index, value, std::bit_cast<float>(value), watching_opcode);
    }
    if (port.board_register) {
        // XBOX360_DISPLAY_TRACE=1: a display register written from the ring (a swap's flip, the
        // display's lookup table), with what the CP held.
        static const bool display_trace = test_env("XBOX360_DISPLAY_TRACE") != nullptr;
        if (display_trace && index >= REG::DISPLAY_FIRST && index < REG::DISPLAY_END)
            std::fprintf(stderr, "[xenos cp] display register +0x%04x = %08x from the ring (frame %llu), %zu commands held, %u resolves\n",
                         index * 4, value, static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), commands.size(),
                         resolves_held);
        bool handled = false;
        if (!port.board_register(port.context, index, true, value, handled, why, why_size)) return false;
        if (handled) return true;
    }
    static const bool packet_trace = test_env("XBOX360_RESOLVE_TRACE") && test_env("XBOX360_RESOLVE_TRACE")[0] == '3';
    if (packet_trace && tracing.load(std::memory_order_relaxed) && ((index >= REG::SCRATCH_REG0 && index <= REG::SCRATCH_REG7) || index == 0x5c8))
        std::fprintf(stderr, "[xenos cp] %.3f ms register %04x = %08x\n", trace_ms(), index, value);
    if (index >= REG::SCRATCH_REG0 && index <= REG::SCRATCH_REG7) {
        file[index] = value;
        const u32 n = index - REG::SCRATCH_REG0;
        // Written back where SCRATCH_UMSK has its bit (Xenia: big-endian, whatever SCRATCH_ADDR's low bits).
        if (scratch_umsk & (1u << n)) return ram_write(((scratch_addr & ~3u) + 4 * n) | 2, value, why, why_size, prompt_interrupts() && !chip_waits());
        return true;
    }
    switch (index) {
        case REG::CP_CPU_INT_ACK:
            // Direct3D's stream acknowledges its own INTERRUPT right after it, the XPS line
            // already raised.
            cpu_int_status &= ~value;
            note_int('A', value);
            return true;
        case REG::COHER_STATUS_HOST:
            // A coherency request (Direct3D waits on bit 31 after it). No GPU caches are modelled:
            // done at once.
            file[index] = value & 0x7fffffffu;
            report_unmodelled("xenos CP", "a coherency request (COHER_STATUS_HOST): done at once, no GPU caches modelled", value);
            return true;
        case REG::SCRATCH_UMSK:
        case REG::SCRATCH_ADDR:
            // Direct3D sets the scratch writeback through the ring (1888's bootanim).
            (index == REG::SCRATCH_UMSK ? scratch_umsk : scratch_addr) = value;
            return true;
        case REG::CP_RB_BASE: case REG::CP_RB_CNTL: case REG::CP_RB_RPTR_ADDR: case REG::CP_RB_RPTR:
        case REG::CP_RB_WPTR: case REG::CP_RB_WPTR_DELAY: case REG::CP_RB_RPTR_WR: case REG::CP_ME_CNTL:
            std::snprintf(why, why_size, "Xenos CP: a packet writes the CP's own register %04x (%08x)", index, value);
            return false;
    }
    file[index] = value;
    if (constants_coming && index - 0x4000u < 0x800u) constant_written(index - 0x4000u);
    if (!written_reported[index]) {
        written_reported[index] = true;
        if (first_writes.count && index != first_writes.first + first_writes.count) report_first_writes();
        if (!first_writes.count) first_writes.first = index;
        ++first_writes.count;
        if (!first_writes.open) report_first_writes();
    }
    return true;
}

// The run of registers written for the first time, as one report: the first's index, and from bit 16 how many follow it
// (as a type-0 packet's header has them).
void core::report_first_writes() {
    if (!first_writes.count) return;
    report_unmodelled("xenos CP", "registers written by a packet for the first time: kept in the register file (the first's index; from bit 16, how many follow it)",
                      first_writes.first | u64{first_writes.count - 1} << 16);
    first_writes.count = 0;
}

#include "xenos_cp/batches.inc" // the batch being recorded and its hand-over; the waits for the renderer, by reason; queries waited for

#include "xenos_cp/constants.inc" // constants loaded from what an export has yet to write: noted, landed, asked for by draws

#include "xenos_cp/late.inc" // interrupts and writes that wait for jobs; the hold log

bool core::settle_pending(const char *reason, char *why, size_t why_size) {
    if (!jobs_unsettled) return true;
    deferred_writes.clear();
    deferred_overflow = false;
    // The resolves and query writes still being recorded go first.
    if (batch_resolves || zpd_unhanded || (!event_writes.empty() && !event_writes.back().job)) flush_batch(2);
    if (draw_trace && tracing.load(std::memory_order_relaxed)) std::fprintf(stderr, "[xenos cp] waits for the renderer: %s\n", reason);
    jobs_unsettled = renderer_writes_later = false;
    // (Resolves kept on the GPU stay pending: their bytes go into RAM only when something else
    // reaches them, release_kept.)
    pending.erase_if([](const pending_surface &p) { return !p.kept; });
    u64 t0, t1;
    t0 = emu_rdtsc();
    const bool ok = renderer.settle(renderer.context, pending_job, port.ram, port.ram_size, why, why_size);
    t1 = emu_rdtsc();
    renderer_ticks.fetch_add(t1 - t0, std::memory_order_relaxed);
    renderer_calls[0].fetch_add(1, std::memory_order_relaxed);
    renderer_call_ticks[0].fetch_add(t1 - t0, std::memory_order_relaxed);
    static const bool count_reasons = test_env("XBOX360_WAIT_REASONS") != nullptr;
    if (count_reasons) {
        const std::lock_guard held(wait_reasons_lock);
        wait_reason &r = wait_reasons[reason_kind(reason)];
        ++r.count;
        r.ticks += t1 - t0;
    }
    // Everything handed over is done: the writes and interrupts that waited for it made and raised.
    constants_landed(~0ull);
    if (ok) apply_late_writes(true);
    return ok && (late_interrupts.empty() || raise_late(why, why_size));
}

u32 core::left(const stream &s) const {
    return s.ring ? (s.end + s.size - s.at) % s.size : s.end - s.at;
}

bool core::read_slow(stream &s, u32 &word, char *why, size_t why_size) {
    if (s.at == s.end) {
        std::snprintf(why, why_size, "Xenos CP: a packet runs past the %s's end", s.ring ? "ring's write pointer" : "indirect buffer");
        return false;
    }
    if (const u32 at = s.base + 4 * s.at; !(at & 3) && port.ram && u64{at} + 4 <= port.ram_size) std::memcpy(&word, port.ram + at, 4);
    else if (!ram_read(at, word, why, why_size)) return false;
    word = gpu_swap(word, s.swap); // ram_read left it as stored; the stream's swap applies
    s.at = s.ring ? (s.at + 1) % s.size : s.at + 1;
    return true;
}

// The next `count` words of a stream as they lie in RAM, where they do in one piece; nullptr where not.
const u8 *core::in_place(const stream &s, u32 count) const {
    const u32 at = s.base + 4 * s.at;
    if ((s.ring && s.at + count > s.size) || left(s) < count || (at & 3) || !port.ram || u64{at} + 4ull * count > port.ram_size) return nullptr;
    return port.ram + at;
}

// Registers from `index` on written with the next `count` words (constants, hundreds at a time).
bool core::write_registers(stream &s, u32 index, u32 count, char *why, size_t why_size) {
    static const bool watched = test_env("XBOX360_REG_WATCH") != nullptr;
    const u8 *from = index >= render_command::CONTEXT_BASE && u64{index} + count <= REG::REGISTER_COUNT && !watched ? in_place(s, count) : nullptr;
    if (from && written_run[index] < count) {
        for (u32 n = 0; n < count && from; ++n)
            if (!written_reported[index + n]) from = nullptr;
        if (from) written_run[index] = static_cast<u16>(count);
    }
    if (!from) {
        first_writes.open = true;
        bool ok = true;
        for (u32 n = 0; n < count && ok; ++n) {
            u32 v = 0;
            ok = read(s, v, why, why_size) && write_register(index + n, v, why, why_size);
        }
        first_writes.open = false;
        report_first_writes();
        return ok;
    }
    u32 *const to = file.data() + index;
    const auto take = [&]<u32 SWAP>() {
        for (u32 n = 0; n < count; ++n) {
            u32 v;
            std::memcpy(&v, from + 4 * n, 4);
            to[n] = gpu_swap(v, SWAP);
        }
    };
    if ((s.swap & 3) == 2) take.template operator()<2>();
    else if ((s.swap & 3) == 1) take.template operator()<1>();
    else if ((s.swap & 3) == 3) take.template operator()<3>();
    else take.template operator()<0>();
    // As write_register: a constant written here is no longer one still coming from memory.
    if (constants_coming)
        for (u32 n = 0; n < count; ++n)
            if (index + n - 0x4000u < 0x800u) constant_written(index + n - 0x4000u);
    s.at = s.ring ? (s.at + count) % s.size : s.at + count;
    return true;
}

bool core::run(char *why, size_t why_size) {
    // For the frontend's and the slow pictures' lines: its time, what it waits for the renderer in it counted in renderer_ticks.
    struct run_timer {
        std::atomic<u64> &total;
        u64 from;
        static u64 now() {
            u64 t;
            t = emu_rdtsc();
            return t;
        }
        ~run_timer() { total.fetch_add(now() - from, std::memory_order_relaxed); }
    } timed{run_ticks, run_timer::now()};
    // A session of the RAM write log, opened by the run's first texture (texture_index::session,
    // capture): the pages written since the last folded in then, those its textures were read from
    // armed at the run's end. A run that reads no texture (a held ring's poll) opens none. Without
    // the log, textures hashed in the last run may have been written since: hashed again.
    struct log_session {
        texture_index &t;
        ~log_session() {
            if (t.session_open) jsm::g_ram_write_log.end_session();
            t.session_open = false;
        }
    } session{textures};
    textures.blocks = renderer.keeps_blocks;
    textures.pictures_shown(flips.load(std::memory_order_acquire), front_resolves.load(std::memory_order_acquire));

    if (!jsm::g_ram_write_log.active()) textures.forget_reads();
    if ((!late_interrupts.empty() || !late_writes.empty() || !event_writes.empty() || !answers.empty()) && !raise_late(why, why_size)) return false;
    take_chip_waits();
    if (halted()) {
        report_unmodelled("xenos CP", "the ring written while the micro-engine is halted (CP_ME_CNTL bit 28): held");
        return true;
    }
    if (!rb_base) {
        std::snprintf(why, why_size, "Xenos CP: the ring run with no CP_RB_BASE");
        return false;
    }
    if (held_depth) {
        const auto were = held_ibs;
        const u32 depth = std::exchange(held_depth, 0);
        for (u32 i = 0; i < depth; ++i) {
            bool held = false;
            stream s = were[i];
            if (!run_indirect(s, held, why, why_size)) return false;
            if (!held) continue;
            while (++i < depth)
                if (!hold_buffer(were[i], why, why_size)) return false;
            waiting = true;
            return true;
        }
    }
    stream s{rb_base, ring_dwords(), rptr, wptr, (rb_cntl >> 16) & 3, true, words_of(rb_base, ring_dwords())};
    while (s.at != s.end) {
        const u32 start = s.at;
        bool held = false;
        if (!packet(s, held, why, why_size)) {
            rptr = start;
            return false;
        }
        if (held) {
            waiting = true;
            // Held in an indirect buffer: the ring goes on past the packet that called it, and
            // the buffer resumes first. Held in the ring: the wait is read again.
            if (held_depth) rptr = s.at;
            break;
        }
        rptr = s.at;
    }
    // Query writes go to the renderer now, not with the next full batch: the CPU may be waiting
    // for them with nothing more on the ring.
    if (zpd_unhanded) flush_batch(4);
    hand_events();
    write_back_rptr();
    return true;
}

bool core::indirect(u32 address, u32 dwords, bool &held, char *why, size_t why_size) {
    if (address & 3)
        report_unmodelled("xenos CP", "an indirect buffer's address with low bits set (an endian mode?): its words swapped as the ring's", address & 3);
    stream s{address & ~3u, 0, 0, dwords, (rb_cntl >> 16) & 3, false, words_of(address & ~3u, dwords)};
    return run_indirect(s, held, why, why_size);
}

bool core::hold_buffer(const stream &s, char *why, size_t why_size) {
    if (held_depth == held_ibs.size()) {
        std::snprintf(why, why_size, "Xenos CP: a WAIT_REG_MEM waits in an indirect buffer more than %zu deep (%08x)", held_ibs.size(), s.base);
        return false;
    }
    held_ibs[held_depth++] = s;
    return true;
}

bool core::run_indirect(stream &s, bool &held, char *why, size_t why_size) {
    while (s.at != s.end) {
        const u32 start = s.at, inside = held_depth;
        if (!packet(s, held, why, why_size)) {
            return false;
        }
        if (held) {
            if (held_depth == inside) s.at = start; // (the wait is read again; held in a buffer this one called, that one is)
            if (!hold_buffer(s, why, why_size)) return false;
            report_unmodelled("xenos CP", "a WAIT_REG_MEM holds an indirect buffer (resumed before the ring)");
            break;
        }
    }
    return true;
}

bool core::packet(stream &s, bool &held, char *why, size_t why_size) {
    u32 header = 0;
    if (!read(s, header, why, why_size)) return false;
    // A zero word: Xenia skips it as one word; Direct3D pads with them.
    if (header == 0) return true;
    watching_opcode = 0x100; // (a type-3 packet's own opcode below)
    // Reading ahead, what comes due meanwhile is said, not at the next time the ring holds.
    if (chip_waiting && tells_owed.load(std::memory_order_relaxed) && !(++packets_read & 63) && !raise_late(why, why_size)) return false;
    switch (header >> 30) {
        case 0: {
            const u32 count = ((header >> 16) & 0x3fff) + 1, base = header & 0x7fff;
            const bool one = header & 0x8000;
            if (left(s) < count) {
                std::snprintf(why, why_size, "Xenos CP: a type-0 packet (%08x) of %u words with %u left", header, count, left(s));
                return false;
            }
            if (!one) return write_registers(s, base, count, why, why_size);
            for (u32 n = 0; n < count; ++n) {
                u32 v = 0;
                if (!read(s, v, why, why_size) || !write_register(base, v, why, why_size)) return false;
            }
            return true;
        }
        case 1: {
            u32 a = 0, b = 0;
            return read(s, a, why, why_size) && read(s, b, why, why_size) && write_register(header & 0x7ff, a, why, why_size) &&
                   write_register((header >> 11) & 0x7ff, b, why, why_size);
        }
        case 2: return true;
        default: return type3(s, header, held, why, why_size);
    }
}

#include "xenos_cp/type3.inc" // the type-3 packets, by opcode

#include "xenos_cp/patches.inc" // a tessellated draw: its patches divided, drawn as triangles
#include "xenos_cp/draw.inc" // a draw packet: its state taken, memory exports, its hand-over
} // namespace XBOX360::XENOS
