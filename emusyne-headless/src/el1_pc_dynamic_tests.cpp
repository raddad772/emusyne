// Dynamic real-time timing (system_config::pc_dynamic) at EL1: the CPU runs without deadlines of
// its own, board time follows the host counter, and the EL1 service timer ends each CPU slice at
// its next device event. Checks event punctuality, forced exits from loops, HLT idle, and a TSC
// which follows board time. Tiers: `ci`, `native` (MIR at first entry), `copied` (the copied
// baseline only, no MIR), `catalog` (copied, the catalog's pc.lle switched to HLE/uncapped through
// its pc_timing option), and `paced` (MIR, switched to HLE/paced: busy loops must run near the
// nominal 500 MHz).
#include <cstdlib>
#include "el1_host.h"
#include "pc_el1.h"
#include "helpers/machine_instance.h"
#include "helpers/hardware_catalog.h"
#include "system/pc/pc_bus.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <pthread/qos.h>

namespace {
constexpr u64 LATE_LIMIT_NS = 2'000'000; // generous: host scheduling, not the mechanism's bound

struct context {
    PC::core *pc{};
    scheduler_callback run{};
    unsigned entries{}, events{}, failures{};
    std::vector<u64> lateness_ns;
    // The stall scenario: every stall_every'th event, and the event at each of stall_at's phases
    // of the grid's frames (board ns into one), busy-waits stall_ns on the host.
    u64 stall_ns{}, stall_every{}, stall_count{}, stall_frame{};
    std::vector<u64> stall_at;
};

void require(context &c, bool condition, const char *message) {
    if (condition) return;
    ++c.failures;
    std::fprintf(stderr, "dynamic test: %s\n", message);
}

void counted_run(void *ptr, u64 cycles, u64 clock, u32 jitter) {
    auto &c = *static_cast<context *>(ptr);
    ++c.entries;
    c.run(c.pc, cycles, clock, jitter);
}

void event(void *ptr, u64 expected, u64 clock, u32) {
    auto &c = *static_cast<context *>(ptr);
    ++c.events;
    require(c, clock >= expected, "event dispatched before its board time");
    c.lateness_ns.push_back(clock - expected);
}

void place(PC::core &pc, u32 address, std::initializer_list<u8> bytes) {
    u32 n = 0;
    for (u8 b : bytes) *pc.ram_at(address + n++) = b;
}

void start_at(PC::core &pc, u32 eip, bool halted) {
    pc.cpu.visit([&](auto &cpu) {
        cpu.regs.EIP = eip;
        cpu.regs.EAX = cpu.regs.EBX = cpu.regs.ECX = 0;
        cpu.regs.F.IF = false;
        cpu.halted = halted;
        cpu.pin_INTR = cpu.pin_NMI = cpu.interrupt_inhibit = false;
    });
    pc.dynamic_service.pacer.frames = 0; // paced: each scenario's budget starts afresh
}

// Run until a tagged terminating event `delay_ns` of board time from now; report its lateness.
u64 run_for(context &c, u64 delay_ns) {
    auto &pc = *c.pc;
    // Board time is the host's: now(), not the scheduler's copy (master_cycles), which only
    // catches up when the CPU yields to it.
    const u64 due = pc.clock.now() + delay_ns;
    const size_t before = c.lateness_ns.size();
    pc.scheduler.only_add_abs_w_tag(static_cast<i64>(due), due, &c, event, nullptr, 9);
    pc.scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(9);
    return c.lateness_ns.size() > before ? c.lateness_ns.back() : ~0ull;
}

// Run on until board time has passed `frames` more grid boundaries. A frame making up a compile
// or a stall runs the TSC at its contracted rate, and its last slice ends a little past the
// boundary, the TSC that much ahead until the next frame has reconverged it: a measurement of the
// nominal rate starts in a frame after both.
void settle_frames(context &c, unsigned frames) {
    auto &pc = *c.pc;
    for (unsigned n = 0; n < frames; ++n) {
        const u64 boundary = pc.clock.dynamic_grid.target_board, now = pc.clock.now();
        run_for(c, (boundary > now ? boundary - now : 0) + 100'000);
        c.lateness_ns.pop_back();
    }
}

void busy_loop(context &c, const char *name, u32 eip) {
    auto &pc = *c.pc;
    // Warm the path first: decoding and first-touch mapping belong to the slice's host time.
    start_at(pc, eip, false);
    run_for(c, 20'000'000);
    c.lateness_ns.pop_back();
    start_at(pc, eip, false);
    const u64 cycles_before = pc.clock.cpu_cycles;
    const unsigned entries_before = c.entries;
    // Paced, the pacer looks at the CPU eight times a frame and holds it to the nominal rate at
    // each look: between looks it runs at its native speed, so a window can end up to a look's
    // interval of that (a CFG loop here runs about four times nominal: some 8 ms of cycles) ahead,
    // more when a loaded host delivers the look late. The rate is measured over sixteen frames,
    // where that lead is a few percent.
    const u64 window = pc.dynamic_service.paced ? 16 * pc.clock.dynamic_grid.board_frame : 3'000'000;
    const u64 late = run_for(c, window);
    const u64 ran = pc.clock.cpu_cycles - cycles_before;
    std::printf("%s: entries=%u late=%.1fus cpu-cycles=%llu (%.0f eq-MHz) master=%llu window=%.1fms\n", name,
                c.entries - entries_before, late / 1000.0, (unsigned long long)ran,
                ran * 1000.0 / window, (unsigned long long)pc.clock.master_cycles, window / 1e6);
    require(c, late < LATE_LIMIT_NS, "busy loop: the service timer ended the slice late");
    // The CPU clock counts emulated cycles only (throughput); a forced exit's jump is gone.
    require(c, ran > 0 && ran < 1'000'000'000, "busy loop: emulated cycles were miscounted");
    // Paced: the nominal 500 MHz over the window, within 10%.
    const u64 nominal = window / 2; // 500 MHz: half a cycle a nanosecond
    if (pc.dynamic_service.paced)
        require(c, ran >= nominal * 9 / 10 && ran <= nominal * 11 / 10,
                "paced busy loop: emulated cycles strayed from the nominal 500 MHz");
    // Paced slices also end when their pacing budget is spent (at most about every millisecond).
    require(c, c.entries - entries_before <= (pc.dynamic_service.paced ? window / 1'000'000 + 4 : 4u),
            "busy loop: the CPU returned without being asked");
}

// The same loop bytes as 32-bit code (CS.D = 1): only 32-bit code forms CFG regions, whose
// back edges are checkpoints.
void cfg_loop(context &c) {
    auto &pc = *c.pc;
    const auto set_d = [&](bool d) {
        pc.cpu.visit([&](auto &cpu) {
            cpu.segd[X86::SEG_CS].db = d;
            cpu.native_mask_refresh();
        });
    };
    set_d(true);
    busy_loop(c, "cfg loop", 0x1500);
    set_d(false);
}

// A counting loop after a prologue, in 32-bit code: a region whose loop head is not its entry
// (registers only: at this CPL a memory instruction would keep the code linear). The prologue
// jumps into the loop's second block, so the last PC the loop's blocks establish is that block's,
// not the head's. A service stop leaves at the back edge's checkpoint and must resume at the head:
// resumed at the second block, an addition is skipped; at the region's entry, the prologue starts
// the count again and it never finishes. A short count first compiles the region, so the long
// count's stops land in its generated loop.
void cfg_counting_loop(context &c) {
    auto &pc = *c.pc;
    // 0x1900: inc esi; mov ecx,edx; xor eax,eax; jmp M; L: add eax,ecx; M: dec ecx; jnz L;
    // mov ebx,1; jmp $ (ESI counts the prologue's runs: one, unless a stop resumed at the entry)
    place(pc, 0x1900, {0x46, 0x89, 0xD1, 0x31, 0xC0, 0xEB, 0x02, 0x01, 0xC8, 0x49, 0x75, 0xFB,
                       0xBB, 0x01, 0x00, 0x00, 0x00, 0xEB, 0xFE});
    const auto set_d = [&](bool d) {
        pc.cpu.visit([&](auto &cpu) {
            cpu.segd[X86::SEG_CS].db = d;
            cpu.native_mask_refresh();
        });
    };
    set_d(true);
    u32 ebx = 0, sum = 0, runs = 0;
    u64 checkpoints_before = 0;
    // 16, then 0x10000000 (some 0.3 s: many service stops land in the loop).
    for (const u32 count : {16u, 0x10000000u}) {
        start_at(pc, 0x1900, false);
        pc.cpu.visit([&](auto &cpu) { cpu.regs.EDX = count; cpu.regs.ESI = 0; });
        checkpoints_before = pc.dynamic_service.checkpoints;
        ebx = 0;
        for (unsigned slice = 0; slice < 5000 && !ebx; ++slice) {
            run_for(c, 1'000'000);
            c.lateness_ns.pop_back();
            pc.cpu.visit([&](auto &cpu) { ebx = cpu.regs.EBX; sum = cpu.regs.EAX; runs = cpu.regs.ESI; });
        }
    }
    std::printf("cfg counting loop: done=%u sum=%08x runs=%u checkpoints=%llu\n", ebx, sum, runs,
                (unsigned long long)(pc.dynamic_service.checkpoints - checkpoints_before));
    // (0x10000000 - 1) + ... + 1 = 0x10000000 * 0x0fffffff / 2, mod 2^32.
    require(c, ebx == 1 && sum == 0xf8000000u && runs == 1,
            "counting loop: wrong sum (a stop resumed past the loop head), a stop resumed at the "
            "region's entry, or it never finished");
    set_d(false);
}

// A long REP STOSD in 32-bit code: a service stop reaches it inside the string, at its loop's
// checkpoint, and it resumes to fill all of it.
void rep_loop(context &c) {
    auto &pc = *c.pc;
    // 0x1800: mov edi,0x100000; mov ecx,0x300000; mov eax,0x11111111; rep stosd; jmp $
    place(pc, 0x1800, {0xBF, 0x00, 0x00, 0x10, 0x00, 0xB9, 0x00, 0x00, 0x30, 0x00,
                       0xB8, 0x11, 0x11, 0x11, 0x11, 0xF3, 0xAB, 0xEB, 0xFE});
    const auto set_mode = [&](bool d) {
        pc.cpu.visit([&](auto &cpu) {
            cpu.segd[X86::SEG_CS].db = d;
            cpu.segd[X86::SEG_ES].limit = d ? 0xffffffffu : 0xffffu;
            cpu.native_mask_refresh();
        });
    };
    set_mode(true);
    start_at(pc, 0x1800, false);
    run_for(c, 20'000'000); // warm: compiles and completes one fill
    start_at(pc, 0x1800, false);
    const u64 late = run_for(c, 1'000'000);
    const u32 left = pc.cpu.visit([](auto &cpu) { return cpu.regs.ECX; });
    // Finish the string, however slow the tier (Debug CI runs at tens of eq-MHz).
    u32 done = left;
    for (int n = 0; n < 50 && done; ++n) {
        run_for(c, 100'000'000);
        done = pc.cpu.visit([](auto &cpu) { return cpu.regs.ECX; });
    }
    u32 first{}, last{};
    std::memcpy(&first, pc.ram_at(0x100000), 4);
    std::memcpy(&last, pc.ram_at(0x100000 + 0x300000 * 4 - 4), 4);
    set_mode(false);
    std::printf("rep loop: late=%.1fus ecx-at-event=%u ecx-after=%u fill=%08x..%08x\n",
                late / 1000.0, left, done, first, last);
    require(c, late < LATE_LIMIT_NS, "rep loop: the stop came late");
    require(c, left > 0, "rep loop: the string was not stopped inside");
    require(c, done == 0 && first == 0x11111111 && last == 0x11111111,
            "rep loop: the string did not resume to the end");
}

// A wait loop in 32-bit code (x86_native_jit::wait_loop_shape): MOV EAX,[0x2000]; TEST EAX,EAX;
// JZ back polls a word an event sets 4 ms on, then INC ECX; JMP back is the work. Paced, the
// poll's cycles past the CPU's budget are waiting (DYNAMIC::pacer::forgive): they come off the CPU's
// clock, and once the word is set the CPU works at the nominal rate at once, rather than first
// waiting out the lead its polling built at host speed.
void wait_loop(context &c) {
    auto &pc = *c.pc;
    place(pc, 0x1600, {0xA1, 0x00, 0x20, 0x00, 0x00, 0x85, 0xC0, 0x74, 0xF7, 0x41, 0xEB, 0xFD});
    const auto set_d = [&](bool d) {
        pc.cpu.visit([&](auto &cpu) {
            cpu.segd[X86::SEG_CS].db = d;
            cpu.native_mask_refresh();
        });
    };
    const auto set_word = [&](u32 value) { std::memcpy(pc.ram_at(0x2000), &value, 4); };
    struct setter {
        context *c;
        u64 cycles{}, rewound{};
        static void fire(void *ptr, u64, u64, u32) {
            auto &s = *static_cast<setter *>(ptr);
            const u32 one = 1;
            std::memcpy(s.c->pc->ram_at(0x2000), &one, 4);
            s.cycles = s.c->pc->clock.cpu_cycles;
            s.rewound = s.c->pc->dynamic_service.pacer.forgiven_cycles;
        }
    } set{&c};
    set_d(true);
    // Warm both loops: decoding and compiles belong to the slice's host time.
    set_word(0);
    start_at(pc, 0x1600, false);
    run_for(c, 10'000'000);
    c.lateness_ns.pop_back();
    set_word(1);
    run_for(c, 5'000'000);
    c.lateness_ns.pop_back();
    set_word(0);
    start_at(pc, 0x1600, false);
    const u64 forgiven_before = pc.dynamic_service.pacer.forgiven;
    pc.scheduler.only_add_abs_w_tag(static_cast<i64>(pc.clock.now() + 4'000'000), 0, &set, setter::fire, nullptr, 8);
    run_for(c, 8'000'000);
    c.lateness_ns.pop_back();
    const u32 count = pc.cpu.visit([](auto &cpu) { return cpu.regs.ECX; });
    // The work's cycles: the clock since the word, with the poll's waiting that came off it since put
    // back (the pacer looks after the word too, and forgives the poll up to it).
    const u64 worked = set.cycles ? pc.clock.cpu_cycles + (pc.dynamic_service.pacer.forgiven_cycles - set.rewound) -
                                        set.cycles : 0;
    const u64 forgiven = pc.dynamic_service.pacer.forgiven - forgiven_before;
    set_d(false);
    std::printf("wait loop: worked=%llu cycles after the word (%.0f eq-MHz) count=%u forgiven=%llu\n",
                (unsigned long long)worked, worked / 4000.0, count, (unsigned long long)forgiven);
    require(c, set.cycles && count > 0, "wait loop: the poll did not end when the word was set");
    // Paced and native: 4 ms at 500 MHz is 2M cycles; without forgiveness the lead the poll built
    // (up to its pace window at host speed) is waited out first.
    if (pc.dynamic_service.paced && pc.cpu.visit([](auto &cpu) { return cpu.execution_configuration().native; })) {
        require(c, forgiven > 0, "wait loop: the pacer forgave no wait");
        require(c, worked >= 1'400'000, "wait loop: the CPU was held after its wait ended");
    }
}

void idle(context &c) {
    auto &pc = *c.pc;
    start_at(pc, 0x1001, true);
    const u64 idles_before = pc.dynamic_service.idles;
    const u64 host_before = el1::guest_counter();
    const u64 due = pc.clock.now() + 5'000'000; // run_for's event is at or after this
    const u64 late = run_for(c, 5'000'000);
    const u64 host_after = el1::guest_counter();
    const double host_ms = (host_after - host_before) * 1000.0 / el1::guest_counter_frequency();
    std::printf("idle: late=%.1fus host=%.3fms idles=%llu\n", late / 1000.0, host_ms,
                (unsigned long long)(pc.dynamic_service.idles - idles_before));
    require(c, pc.dynamic_service.idles > idles_before, "HLT did not idle until the event");
    require(c, late < LATE_LIMIT_NS, "HLT idle overslept its event");
    // The event's host time is its board time's on the clock's mapping (a frame making up a
    // stall runs faster than the host).
    require(c, host_after >= pc.clock.dynamic_counter_at(due), "HLT idle returned before the event's host time");
    require(c, pc.cpu.halted(), "a non-waking event must leave HLT active");
}

void periodic(context &c) {
    auto &pc = *c.pc;
    start_at(pc, 0x1400, false);
    const size_t first = c.lateness_ns.size();
    const u64 start = pc.clock.now();
    for (u64 n = 1; n <= 40; ++n) {
        const u64 due = start + n * 250'000;
        pc.scheduler.only_add_abs_w_tag(static_cast<i64>(due), due, &c, event, nullptr, 7);
    }
    run_for(c, 10'500'000);
    u64 worst = 0, total = 0;
    for (size_t n = first; n < c.lateness_ns.size(); ++n) {
        worst = std::max(worst, c.lateness_ns[n]);
        total += c.lateness_ns[n];
    }
    const size_t count = c.lateness_ns.size() - first;
    std::printf("periodic: events=%zu mean-late=%.1fus worst=%.1fus\n", count,
                count ? total / 1000.0 / count : 0.0, worst / 1000.0);
    require(c, count == 41, "periodic events were lost");
    require(c, worst < LATE_LIMIT_NS, "a periodic event was served late");
}

void timestamps(context &c) {
    auto &pc = *c.pc;
    // 0x1600: RDTSC; MOV [0x8000+BX],EAX; MOV [0x8004+BX],EDX; ADD BX,8; AND BX,0x7F8; JMP 0x1600.
    // The samples live on a host page of their own: clearing them from the host must not revoke
    // the loop's code (a recompile at the measured run's start).
    place(pc, 0x1600, {0x0F, 0x31,
                       0x66, 0x89, 0x87, 0x00, 0x80,
                       0x66, 0x89, 0x97, 0x04, 0x80,
                       0x83, 0xC3, 0x08,
                       0x81, 0xE3, 0xF8, 0x07,
                       0xEB, 0xEB});
    start_at(pc, 0x1600, false);
    run_for(c, 1'000'000); // warm
    settle_frames(c, 2);
    std::memset(pc.ram_at(0x8000), 0, 0x800);
    start_at(pc, 0x1600, false);
    const u64 cycles_before = pc.clock.cpu_cycles, board_before = pc.clock.master_cycles;
    run_for(c, 3'000'000);
    const u64 board = pc.clock.master_cycles;
    const u64 ran = pc.clock.cpu_cycles - cycles_before;
    u64 newest = 0, samples = 0;
    for (u32 n = 0; n < 0x800; n += 8) {
        u64 tsc;
        std::memcpy(&tsc, pc.ram_at(0x8000 + n), sizeof tsc);
        if (!tsc) continue;
        samples++;
        newest = std::max(newest, tsc);
    }
    const u64 expected = board / 2; // 500 MHz nominal over the 1 GHz board
    std::printf("rdtsc: samples=%llu newest=%llu board-tsc=%llu cpu-cycles=%llu board-ns=%llu\n",
                (unsigned long long)samples, (unsigned long long)newest,
                (unsigned long long)expected, (unsigned long long)ran,
                (unsigned long long)(board - board_before));
    require(c, samples > 16, "RDTSC loop did not run");
    // Paced, the CPU may be waiting out a pacing debt when the window ends.
    const u64 behind = pc.dynamic_service.paced ? 1'000'000 : 500'000;
    require(c, newest <= expected + 1000 && newest + behind >= expected,
            "RDTSC does not follow board time at the nominal rate");
}

// Stalls between slices: events of a 250 us train busy-wait on the host (the machine standing
// still: a compile, the devices' work). Board time is the host's and runs on through each stall, as
// a real PC's clocks do while its CPU is held up: the guest's RDTSC steps over the stall, and the
// events due in it come due together when the CPU runs again.
void stall_event(void *ptr, u64 expected, u64 clock, u32) {
    auto &c = *static_cast<context *>(ptr);
    ++c.events;
    c.lateness_ns.push_back(clock - expected);
    bool stall = c.stall_every && ++c.stall_count % c.stall_every == 0;
    for (u64 at : c.stall_at) stall |= expected % c.stall_frame - at < 250'000;
    if (!stall) return;
    const u64 until = el1::guest_counter() + c.stall_ns * el1::guest_counter_frequency() / 1'000'000'000;
    while (el1::guest_counter() < until) {}
}

void stalls(context &c, const char *name, u64 stall_us, u64 every, std::vector<u64> phases) {
    auto &pc = *c.pc;
    // 0x16D0: MOV DWORD [2000h],0; MOV DWORD [2004h],0; MOV DWORD [2008h],0; RDTSC; MOV EBP,EAX;
    // JMP 0x1700. 0x1700: RDTSC; MOV ECX,EAX; SUB ECX,EBP; MOV EBP,EAX; CMP ECX,[2000h]; JBE +10;
    // MOV [2000h],ECX; MOV [2008h],EAX; INC DWORD [2004h]; JMP 0x1700: the largest step between
    // consecutive reads at 2000h (the TSC after it at 2008h), the reads at 2004h. The guest clears
    // its own results: a host write there would share a host page with the code, and revoke it.
    place(pc, 0x16D0, {0x66, 0xC7, 0x06, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00,
                       0x66, 0xC7, 0x06, 0x04, 0x20, 0x00, 0x00, 0x00, 0x00,
                       0x66, 0xC7, 0x06, 0x08, 0x20, 0x00, 0x00, 0x00, 0x00,
                       0x0F, 0x31,
                       0x66, 0x89, 0xC5,
                       0xEB, 0x0E});
    place(pc, 0x1700, {0x0F, 0x31,
                       0x66, 0x89, 0xC1,
                       0x66, 0x29, 0xE9,
                       0x66, 0x89, 0xC5,
                       0x66, 0x3B, 0x0E, 0x00, 0x20,
                       0x76, 0x0A,
                       0x66, 0x89, 0x0E, 0x00, 0x20,
                       0x66, 0xA3, 0x08, 0x20,
                       0x90,
                       0x66, 0xFF, 0x06, 0x04, 0x20,
                       0xEB, 0xDD});
    const auto &g = pc.clock.dynamic_grid;
    struct result { u32 reads; double step_us; u64 worst; size_t bunched, events; };
    // One run of `events` events 250 us apart from the loop's start (the stall scenario as set).
    const auto measure = [&](u64 events) {
        start_at(pc, 0x16D0, false);
        const size_t first = c.lateness_ns.size();
        const u64 start = pc.clock.now();
        for (u64 n = 1; n <= events; ++n) {
            const u64 due = start + n * 250'000;
            pc.scheduler.only_add_abs_w_tag(static_cast<i64>(due), due, &c, stall_event, nullptr, 7);
        }
        run_for(c, events * 250'000 + 500'000);
        result r{};
        u32 step;
        std::memcpy(&step, pc.ram_at(0x2000), 4);
        std::memcpy(&r.reads, pc.ram_at(0x2004), 4);
        r.step_us = step * 1e6 / static_cast<double>(pc.clock.nominal_cpu_hz);
        for (size_t n = first; n + 1 < c.lateness_ns.size(); ++n) {
            r.worst = std::max(r.worst, c.lateness_ns[n]);
            r.bunched += c.lateness_ns[n] >= 250'000; // due with (or after) the next one
        }
        r.events = c.lateness_ns.size() - 1 - first;
        return r;
    };
    // Warm (compiles belong to the slices that make them), then the loop without stalls: the
    // RDTSC's steps and the events' lateness the run has anyway (a paced CPU waits out its lead
    // before each event: its RDTSC steps over the wait).
    c.stall_every = 0;
    c.stall_at.clear();
    measure(8);
    measure(8); // a second entry: the paced tier compiles again there
    const result base = measure(80);
    c.stall_ns = stall_us * 1000;
    c.stall_every = every;
    c.stall_count = 0;
    c.stall_frame = g.board_frame;
    c.stall_at = std::move(phases);
    const u64 start = pc.clock.now(), start_counter = pc.clock.host.counter();
    const result r = measure(320);
    const u64 board = pc.clock.now(), counter = pc.clock.host.counter();
    c.stall_every = 0;
    c.stall_at.clear();
    // Board time is the host's: a stall stops the guest CPU, never the clock, so board time keeps to real time over
    // the run (within a slice either way), and the guest's TSC runs on through each stall as a real PC's does.
    const double real_ms = (counter - start_counter) * 1e3 / static_cast<double>(pc.clock.host.counter_hz);
    const double behind_ms = real_ms - (board - start) / 1e6;
    std::printf("stalls, %s (%llu us): RDTSC reads=%u largest step=%.1f us (%.1f without stalls); events=%zu "
                "worst-late=%.1f us (%.1f) bunched=%zu (%zu); boundaries=%llu; board behind real time by %.2f ms over %.1f ms\n",
                name, (unsigned long long)stall_us, r.reads, r.step_us, base.step_us, r.events, r.worst / 1000.0,
                base.worst / 1000.0, r.bunched, base.bunched, (unsigned long long)g.boundaries, behind_ms, real_ms);
    require(c, r.reads > 100 && base.reads > 100, "stalls: the RDTSC loop did not run");
    require(c, behind_ms > -1.0 && behind_ms < 1.0, "stalls: board time left real time");
    require(c, r.step_us > stall_us * 0.8, "stalls: the TSC held over a stall instead of running on with board time");
}

int payload(void *ptr) {
    auto &c = *static_cast<context *>(ptr);
    auto &pc = *c.pc;
    pc.apply_timing_request(); // a pc_timing switch, as a frame's start applies it
    if (!pc.clock.dynamic) return 4;
    // 0x1400: JMP $ (a tiny self-loop)
    place(pc, 0x1400, {0xEB, 0xFE});
    // 0x1500: INC AX; TEST AL,1; JZ +1; INC BX; JMP 0x1500 (a two-block loop)
    place(pc, 0x1500, {0x40, 0xA8, 0x01, 0x74, 0x01, 0x43, 0xEB, 0xF8});
    busy_loop(c, "self-loop", 0x1400);
    busy_loop(c, "two-block loop", 0x1500);
    cfg_loop(c);
    cfg_counting_loop(c);
    rep_loop(c);
    wait_loop(c);
    idle(c);
    periodic(c);
    timestamps(c);
    // Two 3 ms stalls a frame, one across each boundary, and 6 ms every 4 ms of board time: board
    // time keeps to real time through all of them.
    const u64 frame = pc.clock.dynamic_grid.board_frame;
    stalls(c, "two a frame", 3000, 0, {3'000'000, 8'000'000});
    stalls(c, "across each boundary", 3000, 0, {frame - 500'000});
    stalls(c, "every 4 ms", 6000, 16, {});
    return c.failures ? 1 : 0;
}

// pc.lle with the runtime (--pc-dynamic) request constructs a dynamic-timed machine, which does not
// admit the realtime clock governor; without it an LLE one.
std::unique_ptr<machine_instance> construct_from_catalog(const char *mode_id, bool runtime_dynamic) {
    auto &catalog = get_hardware_catalog();
    const auto *mode = catalog.find_core_mode({mode_id});
    if (!mode) return {};
    configuration_error error;
    std::vector<configuration_assignment> assignments;
    for (auto [field, value] : {std::pair{"cpu", "pentium_3"}, {"cpu_mhz", "500_mhz"},
                               {"ram", "16_mb"}, {"bios", "bochs"}}) {
        configuration_assignment assignment;
        if (!make_configuration_assignment(*mode, {field}, value, assignment, error)) return {};
        assignments.push_back(assignment);
    }
    machine_construction_request request;
    if (!make_machine_construction_request(catalog, catalog.find_core_family_for_mode(mode->id)->id,
            mode->id, assignments, request, error)) return {};
    if (runtime_dynamic && construct_machine(request, error, {150, 500, runtime_dynamic})) {
        std::fprintf(stderr, "dynamic test: %s admitted the realtime governor\n", mode_id);
        return {};
    }
    return construct_machine(request, error, {0, 0, runtime_dynamic});
}

int run(bool native_tier, bool copied, bool catalog, bool paced) {
    system_config config{};
    config.pc_cpu = i32(PC::cpu_kind::pentium3);
    config.pc_bios = 1; config.pc_ram_mb = 16; config.pc_cpu_mhz = 500;
    config.pc_dynamic = true;
    config.pc_execution.native = native_tier;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    config.pc_execution.shared_cfg = true;
    // CFG owners (as --pc-cfg 1): loops become regions whose back edges are checkpoints.
    if (native_tier) config.pc_execution.duration_divisor = 2200;
    if (copied) {
        // Copied bodies at first entry; MIR never (an unreachable threshold, no upgrades).
        config.pc_execution.asynchronous = true;
        config.pc_execution.hot_threshold = UINT32_MAX;
        config.pc_execution.tiered_compilation = true;
        config.pc_execution.mir_upgrades = false;
        config.pc_execution.baseline_threshold = 1;
    }
    std::unique_ptr<machine_instance> machine;
    PC::core *pc{};
    // Catalog and paced: the catalog's one PC mode, built LLE, then switched to HLE through the
    // pc_timing option as a frontend switches it (PC::core::apply_timing_request).
    const bool switched = catalog || paced;
    if (switched) {
        if (auto requested = construct_from_catalog("pc.lle", true);
            !requested || !static_cast<PC::core *>(requested->system.get())->clock.dynamic) return 6;
        machine = construct_from_catalog("pc.lle", false);
        if (!machine) return 7;
        pc = static_cast<PC::core *>(machine->system.get());
        if (pc->cpu_type != PC::cpu_kind::pentium3 || pc->clock.cpu_hz != 500'000'000 ||
            pc->clock.dynamic) return 8;
        pc->cpu.visit([&](auto &cpu) { cpu.configure_execution(config.pc_execution); });
    } else {
        pc = new PC::core(config);
        if (!pc->clock.dynamic) return 4;
    }
    pc->reset();
    pc->scheduler.clear();
    pc->clock.reset();
    *pc->ram_at(0x1001) = 0xf4;
    pc->cpu.visit([](auto &cpu) {
        cpu.regs = X86::REGS{};
        cpu.regs.F.unpack(2);
        cpu.regs.EIP = 0x1400; cpu.regs.ESP = 0x8000;
        cpu.regs.IDTR.base = 0; cpu.regs.IDTR.limit = 0x3ff;
        for (auto &seg : cpu.segd) {
            seg.base = 0; seg.limit = 0xffff; seg.db = false;
            seg.wr = seg.valid = true; seg.flat = seg.flat_write = false; seg.pl = 0;
        }
        cpu.cycles = 0;
        cpu.native_mask_refresh();
    });
    context c{pc, pc->scheduler.run.func[0]};
    pc->scheduler.run.ptr = &c;
    pc->scheduler.run.func[0] = pc->scheduler.run.func[1] = counted_run;
    if (!pc->host_mmu_enabled || !el1::install_pc_memory()) return 2;
    if (!el1::install_pc_dynamic(pc)) return 5;
    // Applied inside the VM, at the payload's start, as a frame's start applies it.
    if (switched) pc->option_changed("pc_timing", paced ? 1 : 2); // HLE/paced, HLE/uncapped
    int result = el1::enter(payload, &c);
    if (!el1::shutdown()) result = 3;
    struct { u64 compiles, rejects; std::string error; } baseline_counts;
    pc->cpu.visit([&](auto &cpu) {
        const auto n = cpu.native_debug();
        baseline_counts = {n.baseline_compiles, n.baseline_rejects, n.baseline_last_error};
    });
    const u64 baseline = baseline_counts.compiles;
    // In native tiers the busy loops are CFG regions: a service stop reaches them at their
    // back edges' checkpoint stores. Paced slices carry a cycle budget, which their loops'
    // own budget tests usually reach first (the event then arrives during a pacing wait), so
    // a paced run need not stop at a checkpoint at all.
    if (native_tier && !paced && !result && !pc->dynamic_service.checkpoints) {
        std::fprintf(stderr, "dynamic test: no loop stopped at a checkpoint\n");
        result = 10;
    }
    if (copied && !result && !baseline) {
        std::fprintf(stderr, "dynamic test: no copied body was installed (rejects=%llu: %s)\n",
                     (unsigned long long)baseline_counts.rejects, baseline_counts.error.c_str());
        result = 9;
    }
    el1::remove_pc_memory();
    if (!machine) delete pc;
    std::printf("EL1 hybrid native=%u copied=%u catalog=%u baseline=%llu entries=%u events=%u %s\n",
                native_tier, copied, catalog, (unsigned long long)baseline, c.entries, c.events,
                result ? "FAIL" : "PASS");
    return result;
}
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    std::setvbuf(stdout, nullptr, _IONBF, 0); // a hang must still show the scenario it hit
    if (!el1::prepare_pc_memory()) return 3;
    int result = 1;
    std::thread worker([&] {
        // An emulation thread: timed host waits must not take background timer slack.
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        const std::string tier = argv[1];
        result = run(tier != "ci", tier == "copied" || tier == "catalog", tier == "catalog",
                     tier == "paced");
    });
    worker.join();
    return result;
}
