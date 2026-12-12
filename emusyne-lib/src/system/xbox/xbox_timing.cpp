#include "xbox_bus.h"
#include "helpers/stall_watch.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <utility>
#include "helpers/test_env.h"

namespace XBOX {
core::device_dues core::find_device_dues() const {
    device_dues due{rtc.deadline(), pit.deadline(), acpi.deadline(), static_cast<u64>(std::numeric_limits<i64>::max())};
    if (smbus.io.pending) due.first = std::min(due.first, static_cast<u64>(smbus.io.due));
    if (ide_done_at) due.first = std::min(due.first, ide_done_at);
    if (smbus.smc.boot == SMC::core::boot_state::challenge) due.first = std::min(due.first, static_cast<u64>(smbus.smc.challenge_due));
    for (const u64 device_due : {due.rtc, due.pit, due.acpi, gpu_deadline(), apu_deadline(), aci_deadline(), usb_deadline()})
        due.first = std::min(due.first, device_due);
    if (frame_end_armed && !frame_ended) due.first = std::min(due.first, frame_event_at);
    return due;
}

u64 core::device_deadline() const { return find_device_dues().first; }

void core::advance_devices(u64 now) {
    if (apu_host.thread.enabled) serve_apu_thread();
    u64 advanced_to = 0;
    while (!stopped.valid) {
        const device_dues due = find_device_dues();
        u64 until = std::min(now, due.first);
        if (until <= advanced_to) until = now;
        advance_devices_to(until, due);
        advanced_to = until;
        if (until >= now) break;
    }
    if (apu_host.thread.enabled) apu_publish_horizon(now);
}

void core::advance_for_audio_access(u64 now) {
    if (dynamic.enabled || !cpu_slice.active || now >= cpu_slice.board_end) {
        advance_devices(now);
        return;
    }
    advance_apu(now);
    if (!stopped.valid) advance_aci(now);
}

void core::advance_devices_to(u64 now, const device_dues &due) {
    if (stopped.valid) return;
    if (apu_host.thread.enabled) {
        if (apu.fe_deadline && now >= apu.fe_deadline) {
            apu_state_lock held(*this);
            service_front_end(now);
        }
    } else {
        {
            const jsm::stall::scope timed("APU catch-up (voices, DSPs)");
            advance_apu(now);
        }
        if (stopped.valid) return;
        {
            const jsm::stall::scope timed("ACI (audio codec)");
            advance_aci(now);
        }
    }
    if (stopped.valid) return;
    if (ide_done_at && now >= ide_done_at) {
        const u64 had = dynamic.enabled ? cpu_time_now() : 0;
        if (dynamic.enabled && had < ide_done_cpu) {
            ide_done_at = now + std::max<u64>(ide_done_cpu - had, timing_hz / 1'000'000);
        } else {
            ide_done_at = ide_done_cpu = 0;
            if (late_disk) poll_late_disk();
            update_ide_irq();
        }
    }
    {
        const jsm::stall::scope timed("timers (RTC, PIT, PM)");
        if (due.rtc <= now) rtc.advance(now);
        if (due.pit <= now) pit.advance(now);
        if (due.acpi <= now) acpi.advance(now);
    }
    {
        const jsm::stall::scope timed("GPU catch-up");
        advance_gpu(now);
    }
    {
        const jsm::stall::scope timed("USB");
        advance_usb(now);
    }
    advance_nic();
    const auto failed = [&] {
        if (smbus.smc.boot != SMC::core::boot_state::failed && smbus.smc.boot != SMC::core::boot_state::timed_out) return false;
        fail(access_kind::smc_boot, 0x21, static_cast<u32>(smbus.smc.boot), 1);
        return true;
    };
    // A write's page lands when its cycle ends, read again or not.
    if (smbus.eeprom.program.count) {
        smbus.eeprom.advance(now);
        publish_eeprom();
    }
    if (smbus.io.pending && smbus.io.due <= now) {
        const u64 due = smbus.io.due;
        advance_smc(due);
        if (failed()) return;
        smbus.complete(now);
        advance_smc(due);
    }
    advance_smc(now);
    if (failed()) return;
    // The frame's end comes after the devices' events of its time (the vblank among them).
    if (frame_end_armed && !frame_ended && now >= frame_event_at) {
        frame_ended = true;
        frame_event_at += loop_steps.next();
    }
}

void core::hold_ide_for_cpu() {
    if (!ide_done_at || !ide_done_cpu) return;
    const u64 cpu_time = cpu_time_now();
    if (cpu_time >= ide_done_cpu) return;
    const u64 board = std::max(master_cycles, board_at(dynamic.host.counter()));
    const u64 held_until = board + std::max<u64>(ide_done_cpu - cpu_time, ide_cpu_wait_ticks);
    if (held_until > ide_done_at) {
        ide_done_at = held_until;
        schedule_deadline(ide_done_at);
    }
}

void core::hold_smc_for_cpu() {
    if (smbus.smc.boot != SMC::core::boot_state::challenge || !smc_challenge_cpu) return;
    const u64 cpu_time = cpu_time_now();
    if (cpu_time >= smc_challenge_cpu) return;
    const u64 board = std::max(master_cycles, board_at(dynamic.host.counter()));
    const u64 held_until = board + std::max<u64>(smc_challenge_cpu - cpu_time, ide_cpu_wait_ticks);
    if (held_until > smbus.smc.challenge_due) {
        smbus.smc.challenge_due = held_until;
        schedule_deadline(smbus.smc.challenge_due);
    }
}

void core::advance_smc(u64 now) {
    const bool waiting = smbus.smc.boot == SMC::core::boot_state::waiting_ram;
    if (dynamic.enabled && smbus.smc.boot == SMC::core::boot_state::challenge && now >= smbus.smc.challenge_due) {
        const u64 cpu_time = cpu_time_now();
        if (cpu_time < smc_challenge_cpu)
            smbus.smc.challenge_due = now + std::max<u64>(smc_challenge_cpu - cpu_time, timing_hz / 1'000'000);
    }
    smbus.smc.advance(now);
    if (waiting && smbus.smc.boot == SMC::core::boot_state::challenge)
        smc_challenge_cpu = dynamic.enabled ? cpu_time_now() + SMC::core::challenge_ticks * 40 : 0;
}

void core::begin_dynamic_slice(u64 event_board) {
    dynamic_resume();
    const u64 counter = dynamic.host.counter();
    bool moved = dynamic.clock.slice_begins(counter);
    moved |= dynamic.clock.advance(counter);
    if (moved) dynamic_refresh_tsc();
    event_board = std::min(event_board, dynamic.clock.target_board);
    dynamic.slice_counter = counter;
    dynamic.slice_board = std::max(master_cycles, board_at(counter));
    dynamic.event_board = event_board;
    dynamic.slice_cpu_start = dynamic.cpu_cycles;
    dynamic.slice_idle_start = cpu.idle_ticks;
    dynamic.slice_served = dynamic.served;
    dynamic.slice_serve_board = 0;
    dynamic.slice_gap_board = master_cycles;
    dynamic.slices++;
    dynamic.pace_check_board = 0;
    dynamic.slice_active = true;
    if (event_board <= std::max(master_cycles, board_at(counter))) {
        next_deadline = static_cast<i64>(dynamic.cpu_cycles);
        if (cpu.has_native_code_write_ci_resume()) {
            dynamic_stop_now();
            dynamic.host.arm(counter + dynamic.host.watchdog_ticks);
        }
        return;
    }
    next_deadline = dynamic_unbounded_deadline;
    dynamic.host.arm(counter_at(event_board));
}

bool core::pace_dynamic_slice() {
    u64 rewound = 0;
    const bool held = dynamic.pace(dynamic.host, dynamic.clock, master_cycles, dynamic.cpu_cycles, cpu_tick_hz,
                             lpc.pic[0].isr || lpc.pic[1].isr || !cpu.regs.F.IF, cpu.pin_INTR && cpu.regs.F.IF,
                             cpu.take_wait_loop_cycles(), dynamic.pace_wait_ticks, rewound);
    const u64 parked = std::exchange(dynamic.park_waited, 0);
    if (rewound) {
        dynamic.cpu_cycles -= rewound;
        cpu.dynamic_shift_cycles(0 - rewound);
        dynamic.slice_cpu_start -= rewound;
        const u64 idle = std::min({rewound, parked, dynamic.idle_cycles, cpu.wait_idle_ticks});
        dynamic.idle_cycles -= idle;
        cpu.wait_idle_ticks -= idle;
    }
    return held;
}

void core::schedule_dynamic_slice() { dynamic.arm(dynamic.host, dynamic.clock); }

// TEMP XBOX_PARK_LEAD_AUTO (park_wait_loop): how late the timer has been waking this core, and its census.
namespace {
u64 park_late_mean, park_late_dev, park_lead_n, park_lead_late, park_lead_given, park_lead_missed;
}

void park_lead_print(f64 counter_hz) {
    if (!park_lead_n) return;
    const f64 us = 1e6 / counter_hz, n = static_cast<f64>(park_lead_n);
    std::fprintf(stderr, "[park-lead] %llu timed wakes: late %.1f us on average, lead given %.1f us on average, past the event %llu (%.2f%%)\n", static_cast<unsigned long long>(park_lead_n),
                 static_cast<f64>(park_lead_late) * us / n, static_cast<f64>(park_lead_given) * us / n, static_cast<unsigned long long>(park_lead_missed), 100.0 * static_cast<f64>(park_lead_missed) / n);
}

bool core::park_wait_loop() {
    // An interrupt window, sti ... cli, takes a pending INTR whatever IF says.
    const bool window = cpu.wait_parked == 2;
    cpu.wait_parked = 0;
    dynamic.woken = false;
    const u64 counter = dynamic.host.counter();
    const u64 board = std::max(master_cycles, board_at(counter));
    if (dynamic.served != dynamic.slice_served || board >= dynamic.event_board || stopped.valid ||
        cpu.dynamic_break_pending || cpu.pin_NMI || (cpu.pin_INTR && (cpu.regs.F.IF || window)) ||
        cpu.virtual_block_is_active() || pull_job.state.load(std::memory_order_acquire) == 3 ||
        (gpu_renderer_poll_at && !pull_job_busy() && gpu.renderer_wake_due())) {
        dynamic.park_voids++;
        return false;
    }
    dynamic.park_board = board;
    dynamic.last_park_eip = cpu.regs.EIP;
    const bool on_job = pull_job_busy(); // pull_job_judge's share
    if (gpu.pull_deferred && !pull_job.on) take_deferred_pull_idle(); // TEMP: credited with the wait, the CPU idle through it
    if (apu_host.thread.enabled) apu_publish_horizon(dynamic.event_board);
    const u64 until = counter_at(dynamic.event_board);
    dynamic.pacing_wait = true;
    const volatile bool &woken = dynamic.woken;
    static const bool park_spin = test_env("XBOX_PARK_SPIN") != nullptr; // TEMP: a warm core, the upper bound of what a wake costs
    if (park_spin || until - std::min(until, counter) < dynamic.host.spin_limit()) {
        while (!woken && dynamic.host.counter() < until) DYNAMIC::relax();
    } else if (dynamic.host.halt_until_event) {
        // TEMP: how little C0 time keeps a frame on time. SPIN_US: spin this long into each park, then halt.
        // SPIN_END_US: halt, wake this long before the event, and spin into it, the core awake when work lands.
        const auto env_us = [](const char *name) {
            const char *v = test_env(name);
            return v ? std::strtoull(v, nullptr, 10) : u64{0};
        };
        static const u64 park_spin_us = env_us("XBOX_PARK_SPIN_US"), park_end_us = env_us("XBOX_PARK_SPIN_END_US");
        if (park_spin_us) {
            const u64 stop = std::min(until, counter + park_spin_us * dynamic.host.counter_hz / 1000000);
            while (!woken && dynamic.host.counter() < stop) DYNAMIC::relax();
        }
        // TEMP XBOX_PARK_LEAD_AUTO: the lead measured as it goes, how late the timer has been waking this core (the owner's ask).
        static const bool park_auto = test_env("XBOX_PARK_LEAD_AUTO") != nullptr;
        if (park_end_us || park_auto) {
            const u64 hz = dynamic.host.counter_hz;
            const u64 lead = park_auto ? std::clamp<u64>(park_late_mean + 2 * park_late_dev, hz * 5 / 1000000, hz * 200 / 1000000)
                                       : park_end_us * hz / 1000000;
            const u64 early = until > lead ? until - lead : 0;
            if (counter < early) {
                dynamic.host.halt_until_event(early, &dynamic.woken);
                const u64 now = dynamic.host.counter();
                if (now >= early) {
                    dynamic.woken = false;
                    const u64 late = now - early;
                    const i64 miss = static_cast<i64>(late) - static_cast<i64>(park_late_mean);
                    park_late_mean = static_cast<u64>(static_cast<i64>(park_late_mean) + miss / 16);
                    park_late_dev = static_cast<u64>(static_cast<i64>(park_late_dev) + (std::abs(miss) - static_cast<i64>(park_late_dev)) / 16);
                    park_lead_n++;
                    park_lead_late += late;
                    park_lead_given += lead;
                    park_lead_missed += now > until;
                }
            }
            while (!woken && dynamic.host.counter() < until) DYNAMIC::relax();
        } else
        dynamic.host.halt_until_event(until, &dynamic.woken);
    } else {
        dynamic.host.wait_until(until);
    }
    dynamic.pacing_wait = false;
    const u64 woke = dynamic.host.counter();
    dynamic.park_woke_early = woke < until;
    dynamic.park_wakes += dynamic.park_woke_early;
    const u64 slept = woke - counter;
    dynamic.park_wait_ticks += slept;
    dynamic.idle_wait_ticks += slept;
    dynamic.parks++;
    if (on_job) pull_job.parked_ticks += slept;
    return true;
}

void core::end_dynamic_slice(bool idle, u64 idle_from) {
    if (!dynamic.host.lazy_unschedule) dynamic.host.disarm();
    dynamic.pace_check_board = 0;
    if (dynamic.host.unprotect_checkpoint) dynamic.host.unprotect_checkpoint();
    const u64 counter = dynamic.host.counter();
    dynamic.slice_active = false;
    cpu.dynamic_clear_break();
    dynamic.tsc_carry = cpu.dynamic_timestamp_at(counter);
    dynamic.clock.slice_ends(counter);
    u64 board = std::max(master_cycles, board_at(counter));
    if (idle) {
        if (!idle_from || !dynamic.park_woke_early) board = std::max(board, dynamic.event_board);
        dynamic.park_woke_early = false;
        dynamic.idles++;
    } else if (board >= dynamic.event_board) {
        const u64 late = board - dynamic.event_board;
        dynamic.event_slices++;
        dynamic.lateness_sum += late;
        dynamic.lateness_max = std::max(dynamic.lateness_max, late);
    }
    const u64 idle_jump = cpu.idle_ticks - dynamic.slice_idle_start;
    const i64 forced = cpu.take_dynamic_forced_budget();
    if (idle_jump || forced < 0 || dynamic.cpu_cycles >= static_cast<u64>(dynamic_unbounded_deadline)) {
        u64 counted = dynamic.slice_cpu_start;
        if (idle_jump) counted = std::max(counted, dynamic.cpu_cycles - idle_jump);
        else if (forced < 0) counted = std::max(counted, dynamic.cpu_cycles + static_cast<u64>(forced));
        else dynamic.uncounted++;
        const u64 shift = counted - dynamic.cpu_cycles;
        dynamic.cpu_cycles = counted;
        cpu.dynamic_shift_cycles(shift);
        cpu.idle_ticks = dynamic.slice_idle_start;
        dynamic.corrections++;
    }
    {
        u64 had = board > dynamic.slice_board ? board - dynamic.slice_board : 0;
        had -= std::min(had, dynamic.slice_serve_board);
        if (dynamic.idle_at_gap && dynamic.slice_board > dynamic.slice_gap_board)
            had += dynamic.slice_board - dynamic.slice_gap_board;
        dynamic.cpu_time += had;
    }
    if (!dynamic.cycles_counted()) {
        const u64 ran_until = idle ? std::max(dynamic.slice_board, idle_from) : board;
        u64 ran = ran_until > dynamic.slice_board ? ran_until - dynamic.slice_board : 0;
        ran -= std::min(ran, dynamic.slice_serve_board);
        const u64 to = dynamic.slice_cpu_start + cpu_clock.cpu_duration(ran);
        cpu.dynamic_shift_cycles(to - dynamic.cpu_cycles);
        dynamic.cpu_cycles = to;
    }
    const u64 executed = dynamic.cpu_cycles - dynamic.slice_cpu_start;
    {
        const u64 gap = dynamic.slice_board > dynamic.slice_gap_board
            ? cpu_clock.cpu_duration(dynamic.slice_board - dynamic.slice_gap_board) : 0;
        if (!dynamic.idle_at_gap && dynamic.cycles_counted())
            dynamic.behind_gaps += static_cast<i64>(gap - std::min(gap, dynamic.charged_cycles - dynamic.gap_charge_start));
    }
    if (idle) {
        const u64 own_start = std::max(dynamic.slice_board, idle_from);
        u64 credit = board > own_start ? cpu_clock.cpu_duration(board - own_start) : 0;
        if (dynamic.idle_at_gap && dynamic.slice_board > dynamic.slice_gap_board) {
            const u64 gap = cpu_clock.cpu_duration(dynamic.slice_board - dynamic.slice_gap_board);
            credit += gap - std::min(gap, dynamic.charged_cycles - dynamic.gap_charge_start);
        }
        dynamic.cpu_cycles += credit;
        cpu.dynamic_shift_cycles(credit);
        dynamic.idle_cycles += credit;
        if (idle_from) {
            cpu.wait_idle_ticks += credit;
            cpu.wait_idles++;
            if (dynamic.paced) {
                cpu.wait_loop_cycles += credit;
                dynamic.park_waited += credit;
            }
        } else {
            cpu.idle_ticks += credit;
        }
    }
    else if (dynamic.idle_at_gap && dynamic.slice_board > dynamic.slice_gap_board) {
        const u64 gap = cpu_clock.cpu_duration(dynamic.slice_board - dynamic.slice_gap_board);
        const u64 credit = gap - std::min(gap, dynamic.charged_cycles - dynamic.gap_charge_start);
        dynamic.cpu_cycles += credit;
        cpu.dynamic_shift_cycles(credit);
        dynamic.idle_cycles += credit;
        if (dynamic.gap_after_park) {
            cpu.wait_idle_ticks += credit;
            if (dynamic.paced) {
                cpu.wait_loop_cycles += credit;
                dynamic.park_waited += credit;
            }
        } else {
            cpu.idle_ticks += credit;
        }
    }
    dynamic.idle_at_gap = idle;
    dynamic.gap_after_park = idle && idle_from;
    const u64 slice_charge = dynamic.charge_pending;
    if (dynamic.charge_pending) {
        if (dynamic.cycles_counted()) {
            dynamic.cpu_cycles += dynamic.charge_pending;
            cpu.dynamic_shift_cycles(dynamic.charge_pending);
        }
        dynamic.charged_cycles += dynamic.charge_pending;
        dynamic.charge_pending = 0;
    }
    if (dynamic.cycles_counted()) {
        const u64 ran_until = idle ? std::max(dynamic.slice_board, idle_from) : board;
        const u64 due = ran_until > dynamic.slice_board ? cpu_clock.cpu_duration(ran_until - dynamic.slice_board) : 0;
        dynamic.behind_code += static_cast<i64>(due) - static_cast<i64>(executed + slice_charge);
        if (idle)
            dynamic.behind_at_idle = std::max(dynamic.behind_at_idle,
                                              dynamic.behind_code + dynamic.behind_gaps - dynamic.behind_frame_base);
    }
    dynamic.gap_charge_start = dynamic.charged_cycles;
    master_cycles = board;
}

u64 core::serve_in_place() {
    for (u32 round = 0; round < 16; ++round) {
        const u64 board = std::max(master_cycles, board_at(dynamic.host.counter()));
        const bool pace_check = dynamic.pace_check_board && board >= dynamic.pace_check_board;
        if (cpu.dynamic_break_pending || stopped.valid || dynamic.event_board >= dynamic.clock.target_board || pace_check) {
            if (round) dynamic.served_then_stopped++;
            return 0;
        }
        if (board < dynamic.event_board) return dynamic.timer_target(dynamic.clock);
        const u64 late = board - dynamic.event_board;
        dynamic.event_slices++;
        dynamic.lateness_sum += late;
        dynamic.lateness_max = std::max(dynamic.lateness_max, late);
        dynamic.served++;
        const u64 deadline = cpu.interrupted_deadline();
        const i64 board_deadline = next_deadline;
        ++cpu.device_servicing;
        advance_devices(board);
        --cpu.device_servicing;
        const u64 served = std::max(master_cycles, board_at(dynamic.host.counter())) - board;
        dynamic.slice_serve_board += served;
        dynamic.serve_total += served;
        next_deadline = board_deadline;
        cpu.restore_interrupted_deadline(deadline);
        if (cpu.pin_NMI || (cpu.pin_INTR && cpu.interrupts_enabled())) {
            dynamic.served_then_stopped++;
            return 0;
        }
        dynamic.event_board = std::min(device_deadline(), dynamic.clock.target_board);
    }
    dynamic.served_then_stopped++;
    return 0;
}

// A device access's bus time (xbox_bus.cpp: io_access_ns), charged to the CPU in every timing mode; a dynamic slice
// also waits it out against the host.
void core::access_wait(u32 ns) {
    if (!ns) return;
    cpu.charge_bus_wait((u64{ns} * cpu_tick_hz + 999'999'999) / 1'000'000'000);
    if (dynamic.enabled && dynamic.slice_active) DYNAMIC::wait_board(dynamic.clock, dynamic.host, ns);
}

void core::dynamic_host_work(u64 began) {
    if (!dynamic.slice_active) return;
    auto &clock = dynamic.clock;
    const u64 shown = cpu.dynamic_timestamp_at(began);
    if (!clock.host_work(began, dynamic.host.counter())) return;
    dynamic.tsc_carry = shown;
    dynamic_refresh_tsc();
    dynamic.event_board = std::min(dynamic.event_board, clock.target_board);
    schedule_dynamic_slice();
}

void core::dynamic_charge(u64 began) {
    if (!began || !dynamic.enabled || !dynamic.live) return;
    auto &clock = dynamic.clock;
    const u64 now = dynamic.host.counter();
    if (now <= began) return;
    const u64 done = began + (now - began) / std::max(1u, gpu_speed.load(std::memory_order_relaxed));
    if (!dynamic.slice_active && !clock.charge(began, done)) return;
    const u64 from = clock.mapped(began), to = clock.mapped(done);
    if (dynamic.slice_active && done < now) {
        const u64 shown = cpu.dynamic_timestamp_at(began);
        if (clock.slip(done, now)) {
            dynamic.tsc_carry = shown;
            dynamic_refresh_tsc();
            dynamic.event_board = std::min(dynamic.event_board, clock.target_board);
            schedule_dynamic_slice();
        }
    }
    if (to <= from) return;
    const u64 ticks = cpu_clock.cpu_duration(to - from);
    if (dynamic.slice_active) {
        dynamic.charge_pending += ticks;
        return;
    }
    dynamic.cpu_cycles += ticks;
    cpu.dynamic_shift_cycles(ticks);
    dynamic.charged_cycles += ticks;
}

void core::dynamic_refresh_tsc() {
    // The TSC: 733 MHz
    constexpr u64 tsc_hz = cpu_tick_hz / 100;
    cpu.dynamic_counter = dynamic.host.counter;
    cpu.dynamic_host_work = [](void *opaque, u64 began) { static_cast<core *>(opaque)->dynamic_host_work(began); };
    cpu.dynamic_host_work_opaque = this;
    cpu.dynamic_host_work_min = dynamic.clock.host_work_min;
    static const u32 floor_shift = [] { // TEMP A/B
        const char *v = test_env("XBOX_TSC_FLOOR");
        return v ? static_cast<u32>(std::atoi(v)) : 0u;
    }();
    dynamic.clock.tsc_floor_shift = floor_shift;
    dynamic.clock.tsc_parameters(dynamic.host.counter(), tsc_hz, dynamic.tsc_carry, cpu.dynamic_tsc_counter_start,
                                 cpu.dynamic_tsc_base, cpu.dynamic_tsc_per_tick);
}

void core::set_frame_rate(u32 hz) {
    frame_hz = hz;
    const u64 num = hz == 50 ? 50 : 60000, den = hz == 50 ? 1 : 1001;
    frame_cycles = timing_hz * den / num;
    vblank_steps = loop_steps = {frame_cycles, timing_hz * den % num, num, 0};
    pios.display.display.fps = static_cast<double>(num) / static_cast<double>(den); // the frontend paces by it
}

void core::encoder_written(u8 reg) {
    if (reg != 0x84 && reg != 0x86) return;
    const auto &r = smbus.encoder.registers;
    const u32 field = r[0x84] | static_cast<u32>(r[0x86] >> 7) << 8;
    const u32 hz = field >= 280 && field <= 290 ? 50 : 60; // PAL's 288 active lines a field
    if (hz != frame_hz) set_frame_rate(hz);
}

void core::dynamic_resume() {
    if (!dynamic.enabled || dynamic.live) return;
    if (!dynamic.host.ready()) {
        std::fprintf(stderr, "[xbox-clock] dynamic timing requires the host service timer\n");
        std::abort();
    }
    const u64 counter = dynamic.host.counter();
    auto &clock = dynamic.clock;
    const bool resumed = play_signaled.exchange(false, std::memory_order_acq_rel);
    // The encoder's frame rate changed (set_frame_rate): the clock's frames follow from here.
    const bool reframed = clock.anchored && clock.board_frame != frame_cycles;
    if (!clock.anchored) {
        clock.configure(dynamic.host.counter_hz, timing_hz, frame_cycles, timing_hz, frame_cycles);
        dynamic.pacer.nominal_hz = cpu_tick_hz;
        clock.anchor(counter, master_cycles);
        dynamic_refresh_tsc();
    } else if (resumed || reframed) {
        const u64 board = std::max(master_cycles, board_at(resumed ? dynamic.suspend_counter : counter));
        if (reframed) clock.configure(dynamic.host.counter_hz, timing_hz, frame_cycles, timing_hz, frame_cycles);
        clock.anchor(counter, board);
        dynamic_refresh_tsc();
        if (resumed) dynamic.slips++;
        dynamic.pacer.frames = 0;
    }
    dynamic.live = true;
}

void core::dynamic_suspend() {
    if (!dynamic.live) return;
    dynamic.suspend_counter = dynamic.host.counter();
    dynamic.live = false;
}

void core::schedule_deadline(u64 due) {
    if (!dynamic.enabled) {
        if (next_deadline < 0 || due < static_cast<u64>(next_deadline)) {
            next_deadline = static_cast<i64>(due);
            cpu_slice.shorten(cpu_clock, due);
            cpu.refresh_scheduler_deadline();
        }
        return;
    }
    if (!dynamic.slice_active) return;
    if (due <= board_at(dynamic.host.counter())) {
        dynamic_stop_now();
    } else if (due < dynamic.event_board) {
        dynamic.event_board = due;
        schedule_dynamic_slice();
        dynamic.rearms++;
    }
}

void core::dynamic_stop_now() {
    if (!dynamic.slice_active) return;
    cpu.dynamic_request_break();
    dynamic.due_now++;
}

void core::interrupt_boundary() {
    if (dynamic.enabled && dynamic.slice_active) {
        dynamic_stop_now();
        return;
    }
    cpu_slice.stop(cpu_clock, cpu.cpu_clock());
    next_deadline = static_cast<i64>(cpu_slice.active ? cpu_slice.board_end : master_cycles);
    cpu.refresh_scheduler_deadline();
    dynamic_stop_now();
}

void core::print_dynamic_census() const {
    if (!dynamic.enabled || !dynamic.slices) return;
    std::fprintf(stderr,
        "[xbox-dynamic] slices=%llu timer=%llu forced=%llu retries=%llu idles=%llu due-now=%llu rearms=%llu "
        "events=%llu (in place %llu, then stopped %llu) lateness mean=%.1fus max=%.1fus cycle-corrections=%llu "
        "uncounted=%llu checkpoints=%llu slips=%llu cpu=%.1f Mcycles%s (idle %.1f)\n",
        static_cast<unsigned long long>(dynamic.slices), static_cast<unsigned long long>(dynamic.interrupts), static_cast<unsigned long long>(dynamic.forced),
        static_cast<unsigned long long>(dynamic.retries), static_cast<unsigned long long>(dynamic.idles), static_cast<unsigned long long>(dynamic.due_now),
        static_cast<unsigned long long>(dynamic.rearms), static_cast<unsigned long long>(dynamic.event_slices), static_cast<unsigned long long>(dynamic.served),
        static_cast<unsigned long long>(dynamic.served_then_stopped),
        dynamic.event_slices ? dynamic.lateness_sum * 1e6 / timing_hz / dynamic.event_slices : 0.0, dynamic.lateness_max * 1e6 / timing_hz,
        static_cast<unsigned long long>(dynamic.corrections), static_cast<unsigned long long>(dynamic.uncounted), static_cast<unsigned long long>(dynamic.checkpoints),
        static_cast<unsigned long long>(dynamic.slips), dynamic.cpu_cycles / 100 / 1e6,
        dynamic.cycles_counted() ? "" : " of its time, cycles not counted", dynamic.idle_cycles / 100 / 1e6);
    if (dynamic.parks || dynamic.park_voids)
            std::fprintf(stderr, "[xbox-dynamic] wait loops: parks=%llu (slept %.1f ms, credited %.1f Mcycles) "
                     "woken early=%llu run again=%llu last at %08x\n", static_cast<unsigned long long>(dynamic.parks),
                     dynamic.park_wait_ticks * 1e3 / dynamic.host.counter_hz, cpu.wait_idle_ticks / 100 / 1e6,
                     static_cast<unsigned long long>(dynamic.park_wakes), static_cast<unsigned long long>(dynamic.park_voids), dynamic.last_park_eip);
    const auto &c = dynamic.clock;
    std::fprintf(stderr, "[xbox-dynamic] grid: boundaries=%llu, frames caught up=%llu (let go %llu), suspensions=%llu "
                 "(%.1f s), GPU fence work between slices charged=%llu (%.1f ms; %.1f ms of CPU in all)\n",
                 static_cast<unsigned long long>(c.boundaries), static_cast<unsigned long long>(dynamic.frames_caught_up),
                 static_cast<unsigned long long>(dynamic.frames_let_go), static_cast<unsigned long long>(c.suspensions),
                 static_cast<f64>(c.suspended_counter) / static_cast<f64>(c.counter_hz),
                 static_cast<unsigned long long>(c.charges), c.charged_counter * 1e3 / dynamic.host.counter_hz,
                 dynamic.charged_cycles * 1e3 / cpu_tick_hz);
    {
        const auto &l = dynamic.vblank_late;
        std::fprintf(stderr, "[xbox-dynamic] vblanks raised late by: <0.25 ms %llu, <0.5 %llu, <1 %llu, <2 %llu, <4 %llu, "
                     "<8 %llu, <16 %llu, <32 %llu, more %llu; latest %.2f ms\n", static_cast<unsigned long long>(l[0]),
                     static_cast<unsigned long long>(l[1]), static_cast<unsigned long long>(l[2]),
                     static_cast<unsigned long long>(l[3]), static_cast<unsigned long long>(l[4]),
                     static_cast<unsigned long long>(l[5]), static_cast<unsigned long long>(l[6]),
                     static_cast<unsigned long long>(l[7]), static_cast<unsigned long long>(l[8]),
                     dynamic.vblank_late_max * 1e3 / dynamic.host.counter_hz);
    }
    if (gpu_speed.load(std::memory_order_relaxed) > 1)
        std::fprintf(stderr, "[xbox-dynamic] GPU at %ux the host's\n", gpu_speed.load(std::memory_order_relaxed));
    if (dynamic.paced)
        std::fprintf(stderr, "[xbox-dynamic] paced: holds=%llu (%.1f ms, %llu to the event, %llu spun) frames=%llu "
                     "unused budget=%.1f ms interrupt-service runs=%llu waits forgiven=%llu (%.1f ms)\n",
                     static_cast<unsigned long long>(dynamic.pacer.holds), dynamic.pacer.hold_ticks * 1e3 / dynamic.host.counter_hz,
                     static_cast<unsigned long long>(dynamic.pacer.event_holds), static_cast<unsigned long long>(dynamic.hold_spins),
                     static_cast<unsigned long long>(dynamic.pacer.frames),
                     dynamic.pacer.unused_cycles * 1e3 / cpu_tick_hz, static_cast<unsigned long long>(dynamic.service_runs),
                     static_cast<unsigned long long>(dynamic.pacer.forgiven), dynamic.pacer.forgiven_cycles * 1e3 / cpu_tick_hz);
}
}
