// Free running: the GPU's steps the timeline owes (advance_machine), under the GPU's lock only, the
// machine's let go: the millisecond's tick, the display's events where due, a held ring's poll.
bool core::gpu_steps() {
    if (!gpu_tick_owed && !gpu_poll_owed && std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) < xenos_gpu.display_due)
        return true;
    // Another thread runs the command processor (a write pointer's ring, under the GPU's lock): the
    // steps stay owed, and this thread goes back to its own guest code rather than spin for the
    // lock (thread 0, whose host thread the timeline rides, lost half its time so in CoD2's level).
    const gpu_guard held(*this, gpu_guard::try_t{});
    if (threaded && !held.locked) {
        ++gpu_steps_deferred;
        return true;
    }
    const u64 now = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
    char why[200];
    bool ok = true;
    if (gpu_tick_owed) {
        gpu_tick_owed = false;
        ok = xenos_gpu.tick(now, why, sizeof why);
    }
    if (ok && now >= xenos_gpu.display_due) ok = xenos_gpu.display_events(now, why, sizeof why);
    if (ok && gpu_poll_owed) {
        gpu_poll_owed = false;
        if (xenos_gpu.cp.held()) ok = xenos_gpu.poll(now, why, sizeof why);
    }
    if (!ok) {
        const machine_guard guard(*this);
        cpu().stop("%s", why);
    }
    return ok;
}

// The device thread (DEVICE): asleep until free running, then the GPU's work as it comes
// (device_turn) and asleep between (a vCPU's WFI; while a ring is held, until its next poll), until
// free running stops. It runs no guest code: the guest threads' kicks and compiles are not its.
int core::device_loop() {
    // The host's vCPU for it, with the machine not asking for it (XBOX360_DEVICE_THREAD=0): done.
    if (!device_thread) return 0;
    const bool el1 = g_cpu_workers.start != nullptr;
    bool bound = false;
    for (;;) {
        while (!pool.quit && !free_running.load(std::memory_order_acquire)) {
            const u32 k = pool.kick.load(std::memory_order_acquire);
            if (pool.quit || free_running.load(std::memory_order_acquire)) break;
            if (el1) g_cpu_workers.sleep(g_cpu_workers.host);
            else pool.kick.wait(k, std::memory_order_acquire);
        }
        if (pool.quit) return 0;
        if (!bound) {
            // A vCPU record of its own in the host memory layer (the RAM write log's sessions).
            // (The command processor's, where it runs here.)
            if (ram_in_layer) PPC::host_mmu::bind_thread(gpu_thread ? DEVICE + 1 : DEVICE);
            bound = true;
        }
        free_inside.fetch_add(1, std::memory_order_acq_rel);
        bool failed = false;
        while (free_running.load(std::memory_order_acquire) && !pool.quit) {
            // The machine stops (failed): free running ends.
            u64 until = 0;
            if (jitter_permille) jitter(DEVICE);
            if (!failed && device_timeline && !device_timeline_step(until)) failed = true;
            if (gpu_thread) {
                // The GPU's part is its own thread's: rung where the timeline owes it a step.
                if (gpu_tick_owed.load(std::memory_order_acquire)) free_wake(GPUT);
                free_where[DEVICE].store(3, std::memory_order_relaxed);
                free_wait(DEVICE, failed ? 0 : until);
                continue;
            }
            if (!failed && !device_turn(DEVICE)) failed = true;
            free_where[DEVICE].store(3, std::memory_order_relaxed);
            if (!failed && xenos_gpu.cp.looks_again()) until = until ? std::min(until, device_poll_at) : device_poll_at;
            // A turn the GPU's lock put off (device_turn): tried again in 0.1 ms (or a poll's time, if longer).
            if (device_retry_soon) {
                device_retry_soon = false;
                const u64 soon = host_clock.counter() + std::max<u64>(device_poll_ticks, host_clock.counter_hz / 10000);
                until = until ? std::min(until, soon) : soon;
            }
            free_wait(DEVICE, failed ? 0 : until);
        }
        if (el1 && timer_at[DEVICE]) {
            host_clock.disarm();
            timer_at[DEVICE] = 0;
        }
        if (free_inside.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (el1) g_cpu_workers.wake(g_cpu_workers.host, 0);
            else free_inside.notify_all();
        }
    }
}

// The GPU's thread (GPUT): the command processor's work as it comes (device_turn): the ring's posted write pointer, the
// millisecond's retry of what it holds back, a held ring's polls. It may wait for the renderer; nothing waits for it.
int core::gpu_loop() {
    // On the host (gpu_on_host): no vCPU to sleep or arm a timer on; its waits are the bell's condition variable. The
    // machine's own threads are still the VM's (`vm`): the last out of free running wakes the machine's vCPU, not a
    // waiter on the atomic (on the host the machine thread had waited for ever in free_stop: its stall at a load).
    const bool vm = g_cpu_workers.start != nullptr;
    const bool el1 = vm && !gpu_on_host.load(std::memory_order_acquire);
    bool bound = false;
    for (;;) {
        while (!pool.quit && !free_running.load(std::memory_order_acquire)) {
            const u32 k = pool.kick.load(std::memory_order_acquire);
            if (pool.quit || free_running.load(std::memory_order_acquire)) break;
            if (el1) g_cpu_workers.sleep(g_cpu_workers.host);
            else if (gpu_on_host.load(std::memory_order_acquire)) {
                std::unique_lock held(free_bells[GPUT].lock);
                free_bells[GPUT].cv.wait_for(held, std::chrono::milliseconds(1));
            } else pool.kick.wait(k, std::memory_order_acquire);
        }
        if (pool.quit) return 0;
        if (!bound) {
            if (ram_in_layer) PPC::host_mmu::bind_thread(DEVICE); // the command processor's record (the RAM write log's sessions)
            bound = true;
        }
        free_inside.fetch_add(1, std::memory_order_acq_rel);
        bool failed = false;
        while (free_running.load(std::memory_order_acquire) && !pool.quit) {
            u64 until = 0;
            if (jitter_permille) jitter(GPUT);
            if (!failed && !device_turn(GPUT)) failed = true;
            free_where[GPUT].store(3, std::memory_order_relaxed);
            if (!failed && xenos_gpu.cp.looks_again()) until = device_poll_at;
            if (device_retry_soon) {
                device_retry_soon = false;
                const u64 soon = host_clock.counter() + std::max<u64>(device_poll_ticks, host_clock.counter_hz / 10000);
                until = until ? std::min(until, soon) : soon;
            }
            free_wait(GPUT, failed ? 0 : until);
        }
        if (el1 && timer_at[GPUT]) {
            host_clock.disarm();
            timer_at[GPUT] = 0;
        }
        if (free_inside.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (vm) g_cpu_workers.wake(g_cpu_workers.host, 0);
            else free_inside.notify_all();
        }
    }
}

u64 core::steady_at(u64 machine) const {
    const u64 now = rt_machine_at(host_clock.counter());
    const i64 at = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    return static_cast<u64>(std::max<i64>(at + static_cast<i64>(machine - now) * 5 / 16, 1));
}

// The display's events due at the timeline's time (gpu_thread: on the clock's thread, as each comes, none behind the GPU).
bool core::clock_display(bool ahead) {
    // Free running, two threads may find the same event due (own_events; the clock's, where the other has not come): one sends it.
    if (display_sending.exchange(1, std::memory_order_acquire)) return true;
    const struct sent { std::atomic<u32> &flag; ~sent() { flag.store(0, std::memory_order_release); } } done{display_sending};
    const u64 before = xenos_gpu.vblanks, unseen = xenos_gpu.vblanks_unseen;
    char why[200];
    if (!xenos_gpu.display_events(ahead ? rt_machine_at(host_clock.counter()) : machine_cycles, why, sizeof why, ahead)) {
        if (ahead) {
            // (Nothing fails there today; if something comes to, the event is used up: said once.)
            static bool said = false;
            if (!said) said = true, std::fprintf(stderr, "[xbox360] a display event sent ahead of the machine's lock failed, and is not sent again: %s\n", why);
            return false;
        }
        cpu().stop("%s", why);
        return false;
    }
    if (xenos_gpu.vblanks != before) {
        blanks_ahead += ahead;
        (tls_cpu ? blanks_by_cpu : blanks_by_clock).fetch_add(1, std::memory_order_relaxed);
        const u64 real = rt_machine_at(host_clock.counter());
        if (!tls_cpu && real > xenos_gpu.vblank_at + BLANK_OVERDUE && takes_blanks(blank_thread.load(std::memory_order_relaxed)))
            report_unmodelled("xbox360", "a vertical blank its hardware thread had not sent 100 ms after its time: sent by the clock's thread (a fault to find; by thread)",
                              blank_thread.load(std::memory_order_relaxed));
        // The field this blank leads into: when its picture is to be seen, the grid the window paces to.
        if (auto *grid = xenos_gpu.cp.renderer.field_due) {
            flip_catcher::field f{};
            u64 due = 0;
            if (pictures_at_flip() && xenos_gpu.field_at(xenos_gpu.vblank_at, f)) {
                const std::lock_guard held(catcher_lock);
                due = steady_at(catcher.soft(f));
            }
            grid->store(due, std::memory_order_relaxed);
        }
        late_blank.note(real > xenos_gpu.vblank_at ? real - xenos_gpu.vblank_at : 0, frames);
        // XBOX360_VBLANK_LOG=1: when each was due and went out, in ms of the machine's and the host's clock.
        static const bool log = test_env("XBOX360_VBLANK_LOG") != nullptr;
        // One raised with the last not acknowledged: where the thread that takes them (2) stands.
        if (log && xenos_gpu.vblanks_unseen != unseen) {
            const PPC::core &c = threads[2];
            std::fprintf(stderr, "[vblank unseen] %llu: thread 2 pc %08llx lr %08llx EE %d, priority %02llx pending %08x, where %u, parked %d, in a GPU wait %.2f ms, frame %llu\n",
                         static_cast<unsigned long long>(xenos_gpu.vblanks), static_cast<unsigned long long>(c.regs.pc & 0xffffffff),
                         static_cast<unsigned long long>(c.regs.lr & 0xffffffff), (c.regs.msr & PPC::MSR_EE) ? 1 : 0,
                         static_cast<unsigned long long>(IIC::priority(iic.blocks[2])), IIC::pending(iic.blocks[2]),
                         free_where[2].load(std::memory_order_relaxed), free_parked[2] ? 1 : 0,
                         pause_from[2].load() ? static_cast<double>(host_clock.counter() - pause_from[2].load()) * 1e3 / host_clock.counter_hz : 0.0,
                         static_cast<unsigned long long>(frames));
        }
        if (log) std::fprintf(stderr, "[vblank] %llu due %.5f out %.5f\n", static_cast<unsigned long long>(xenos_gpu.vblanks), xenos_gpu.vblank_at / 3.2e6, real / 3.2e6);
        static const bool trail = log && test_env("XBOX360_VBLANK_LOG")[0] == '2';
        if (trail && real > xenos_gpu.vblank_at + CLOCK_PERIOD) {
            const blank_trail &b = blank_trail_now;
            const u64 due = rt_counter_at(xenos_gpu.vblank_at), now = host_clock.counter();
            const auto ms = [&](u64 at) { return (static_cast<double>(at) - static_cast<double>(due)) * 1e3 / static_cast<double>(host_clock.counter_hz); };
            std::fprintf(stderr, "[late blank] %llu frame %llu: out %.2f ms late; the device thread: asked to wake at %+.2f ms, its step before did other work "
                                 "from %+.2f to %+.2f, it rose at %+.2f, had the machine's lock at %+.2f (the holder before: %d, where %u), raised the blank at %+.2f\n",
                         static_cast<unsigned long long>(xenos_gpu.vblanks), static_cast<unsigned long long>(frames), ms(now), b.asked ? ms(b.asked) : 0.0, ms(b.tail_from),
                         ms(b.tail_to), ms(b.rose), ms(b.got), b.owner, b.owner_where, ms(now));
            if (b.ahead_seen)
                std::fprintf(stderr, "[late blank]   while it waited for the lock a display event was due at %+.2f (the due time it saw %+.2f), its sending returned at %+.2f, "
                                     "the blanks then %llu\n", ms(b.ahead_seen), ms(rt_counter_at(b.ahead_due)), ms(b.ahead_done), static_cast<unsigned long long>(b.ahead_blanks));
            std::fprintf(stderr, "[late blank]   that other work: late interrupts to %+.2f, the round's waits to %+.2f, audio to %+.2f, the dropped blocks to %+.2f; "
                                 "the lock's holder took it at code %llx (this function at %llx)\n", ms(b.tail_parts[0]), ms(b.tail_parts[1]), ms(b.tail_parts[2]), ms(b.tail_to),
                         static_cast<unsigned long long>(b.owner_pc), static_cast<unsigned long long>(reinterpret_cast<u64>(+[] {})));
        }
    }
    return true;
}

// The timeline on the device thread: the machine's events up to the host clock's time, never past
// the frame's end (free_end: there thread 0's host thread is rung, and run_free returns), the
// audio's millisecond where no idle thread took it within 2 ms, the dropped blocks freed. `until`:
// the host counter at its next event (0: the frame's end reached, asleep until run_free's next).
bool core::device_timeline_step(u64 &until) {
    // XBOX360_VBLANK_LOG=2: this thread's steps noted for a late vertical blank's line (clock_display).
    static const bool blank_trail = test_env("XBOX360_VBLANK_LOG") && test_env("XBOX360_VBLANK_LOG")[0] == '2';
    blank_trail_now.on = blank_trail;
    free_where[DEVICE].store(4, std::memory_order_relaxed);
    const u64 frame_end = free_end.load(std::memory_order_acquire);
    // The clock runs on past the frame's end: without a limit while thread 0's host is in the frame (whatever holds it
    // there), CLOCK_PAST from where it left once it is out (a frontend that has stopped without a pause): timeline_bound.
    const u64 end = timeline_bound();
    const u64 began = machine_cycles;
    bool ok = true;
    u64 event;
    {
        const u64 rose = host_clock.counter();
        const int owner = mutex_owner.load(std::memory_order_relaxed);
        if (blank_trail) blank_trail_now.owner_pc = machine_mutex.taken_pc;
        // The display's events are under its own lock, not the machine's: one whose time comes while another thread holds the
        // machine's (a device's write, a change of the memory map: 14 and 20 ms each at a game's start) goes out from here, at
        // its time, its interrupt raised as the command processor raises its own. XBOX360_BLANKS_AHEAD=0 (a test switch): not.
        static const bool ahead_on = !(test_env("XBOX360_BLANKS_AHEAD") && test_env("XBOX360_BLANKS_AHEAD")[0] == '0');
        bool ahead_ok = gpu_thread && real_time && ahead_on;
        if (blank_trail) blank_trail_now.ahead_seen = blank_trail_now.ahead_done = 0;
        const machine_guard guard(*this, [&] {
            // Only what this thread's own loop below would send, up to `end`: in a pause nothing past the frame's end (the
            // host's clock goes on through a pause, and an event sent ahead then is an interrupt raised into a held machine and
            // a display's time the machine has to catch up with after it: no vertical blank for as long as the wait was); with
            // the frontend away without a pause, CLOCK_PAST from where it left. In play `end` has no limit while thread 0's
            // host is in a frame: a ring run that holds the lock for 650 ms at a console's start is where these events must
            // go out at their time.
            // (XBOX360_BLANKS_AHEAD=2, a test switch: without that bound, as 09c7a308b had it, for XBOX360_TEST_PAUSE.)
            const u64 due = clocks_display_due();
            static const bool unbound = test_env("XBOX360_BLANKS_AHEAD") && test_env("XBOX360_BLANKS_AHEAD")[0] == '2';
            if (ahead_ok && (due <= end || unbound) && rt_machine_at(host_clock.counter()) >= due) {
                if (blank_trail && !blank_trail_now.ahead_seen)
                    blank_trail_now.ahead_seen = host_clock.counter(), blank_trail_now.ahead_due = xenos_gpu.display_due.load(std::memory_order_relaxed),
                    blank_trail_now.ahead_blanks = xenos_gpu.vblanks;
                ahead_ok = clock_display(true);
                if (blank_trail) blank_trail_now.ahead_done = host_clock.counter();
            }
        });
        {
            const u64 got_at = host_clock.counter();
            if (blank_trail) {
                blank_trail_now.rose = rose, blank_trail_now.got = got_at, blank_trail_now.owner = owner;
                blank_trail_now.owner_where = owner >= 0 && owner < static_cast<int>(HOST_THREADS) ? free_where[static_cast<u32>(owner)].load(std::memory_order_relaxed) : 0;
            }
            const u64 real = rt_machine_at(rose), got = rt_machine_at(got_at), due = (machine_cycles / CLOCK_PERIOD + 1) * CLOCK_PERIOD;
            if (real >= due) late_rise.note(real - due, frames);
            late_lock.note(got > real ? got - real : 0, frames);
            if (got > real + CLOCK_PERIOD) ++late_lock_owner[owner >= 0 && owner < static_cast<int>(THREADS) ? static_cast<u32>(owner) : THREADS];
        }
        // Wakes an interrupt raised without the machine's lock deferred (interrupt_wakes).
        if (const u32 wakes = deferred_wakes.exchange(0, std::memory_order_acq_rel)) interrupt_wakes(wakes);
        // To the host clock's time, and once more to where it has come meanwhile (a few times at most): what came due
        // while a step ran long goes out now, not at this thread's next wake.
        for (u32 pass = 0; ok && pass < 4; ++pass) {
            const u64 target = std::min(std::max(machine_cycles, rt_machine_at(host_clock.counter())), end);
            if (machine_cycles >= target) break;
            while (ok && machine_cycles < target) {
                const u64 step = std::min(target - machine_cycles, std::max<u64>(next_event() - machine_cycles, 1));
                const u64 ms = machine_cycles / CLOCK_PERIOD;
                ok = advance_machine(step);
                if (machine_cycles / CLOCK_PERIOD != ms) {
                    const u64 real = rt_machine_at(host_clock.counter()), at = machine_cycles / CLOCK_PERIOD * CLOCK_PERIOD;
                    late_ms.note(real > at ? real - at : 0, frames);
                }
                if (gpu_thread) {
                    xenos_gpu.clock = machine_cycles;
                    if (ok && machine_cycles >= clocks_display_due()) ok = clock_display();
                    // The host GPU's device lost (display_events looks where this thread sends a blank): at each blank another sent.
                    if (ok && xenos_gpu.vblanks != blanks_looked_at) {
                        blanks_looked_at = xenos_gpu.vblanks;
                        char why[200];
                        if (const auto &r = xenos_gpu.cp.renderer; r.lost && r.lost(r.context, why, sizeof why)) cpu().stop("%s", why), ok = false;
                    }
                }
            }
        }
        event = std::min(next_event(), end);
        if (machine_cycles < frame_end) event = std::min(event, frame_end);
    }
    const u64 reached = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
    if (!ok || (reached >= frame_end && (began < frame_end || !clock_runs_on))) free_wake(0);
    if (!ok) return false;
    if (blank_trail) blank_trail_now.tail_from = host_clock.counter();
    late_interrupts();
    // XBOX360_DROP_TRACES_MS=n (a test's): every n ms all the traces that run on into other pages go, as where every mapping does,
    // whatever the guest's threads are at.
    if (static const u64 every = test_env("XBOX360_DROP_TRACES_MS") ? std::strtoull(test_env("XBOX360_DROP_TRACES_MS"), nullptr, 10) * CLOCK_PERIOD : 0; every) {
        static u64 next = 0;
        if (machine_cycles >= next) next = machine_cycles + every, ci.mappings_gone();
    }
    if (blank_trail) blank_trail_now.tail_parts[0] = host_clock.counter();
    wait_round();
    if (blank_trail) blank_trail_now.tail_parts[1] = host_clock.counter();
    until = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) >= end ? 0 : std::max<u64>(rt_counter_at(event), 1);
    free_where[DEVICE].store(11, std::memory_order_relaxed);
    if (audio_queued.load(std::memory_order_acquire) && host_clock.counter() - audio_queued_at.load(std::memory_order_relaxed) > host_clock.counter_hz / 500) {
        // XBOX360_AUDIO_ON_CLOCK=1 (a test switch): here, as it was.
        static const bool on_clock = test_env("XBOX360_AUDIO_ON_CLOCK") && test_env("XBOX360_AUDIO_ON_CLOCK")[0] == '1';
        if (!helper_thread || on_clock) audio_work(AUDIO_BY_TIMELINE);
        else if (compile_thread) ask_for_audio();
    }
    if (blank_trail) blank_trail_now.tail_parts[2] = host_clock.counter();
    free_where[DEVICE].store(5, std::memory_order_relaxed);
    free_collect();
    if (blank_trail) blank_trail_now.asked = until, blank_trail_now.tail_to = host_clock.counter();
    return true;
}

// The device thread's turn, under the GPU's lock: the timeline's owed steps (the millisecond's tick,
// the display's events at the timeline's time), the ring's posted write pointer run, and a held ring
// polled where its poll is due on the host's clock (device_poll_ticks).
bool core::device_turn(u32 me) {
    const u64 now = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
    const bool tick = gpu_tick_owed.exchange(false, std::memory_order_acq_rel);
    const bool display = !gpu_thread && now >= xenos_gpu.display_due;
    const bool poll = xenos_gpu.cp.looks_again() && host_clock.counter() >= device_poll_at;
    if (!tick && !display && !poll && !xenos_gpu.cp.has_posted()) return true;
    char why[200];
    bool ok = true;
    // A long turn (XBOX360_HITCH_MS on): the device thread's timeline stands still through it, so it is
    // logged with what it did (taking the GPU's lock; the tick, display, ring run and poll) and its
    // time in the renderer's hooks (settles, hand-overs, writes after).
    const u64 turn_start = host_clock.counter();
    u64 hooks_before[3];
    for (u32 k = 0; k < 3; ++k) hooks_before[k] = xenos_gpu.cp.renderer_call_ticks[k].load(std::memory_order_relaxed);
    u64 locked_at = 0, steps_at = 0, run_at = 0, run_end = 0;
    struct turn_log {
        core &m;
        const u64 &start, &locked, &steps, &run, &run_end;
        const u64 (&hooks)[3];
        bool tick, display, poll;
        ~turn_log() {
            if (!m.hitch_ns || !m.real_time) return;
            const u64 end = m.host_clock.counter();
            const double hz = static_cast<double>(m.host_clock.counter_hz);
            const double ms = static_cast<double>(end - start) / hz * 1e3;
            if (ms < 20.0 || m.hitch_lines >= 2000) return;
            ++m.hitch_lines;
            const auto part = [&](u64 a, u64 b) { return a && b >= a ? static_cast<double>(b - a) / hz * 1e3 : 0.0; };
            double hook[3];
            for (u32 k = 0; k < 3; ++k)
                hook[k] = static_cast<double>(m.xenos_gpu.cp.renderer_call_ticks[k].load(std::memory_order_relaxed) - hooks[k]) / hz * 1e3;
            char stamp[16];
            wall_stamp(stamp);
            std::fprintf(stderr, "[xbox360 hitch] %s frame %llu: a device turn took %.0f ms (%s%s%s): the GPU's lock %.0f ms, tick and display "
                                 "%.0f ms, ring run %.0f ms; in the renderer's hooks: settles %.0f ms, hand-overs %.0f ms, writes after %.0f ms\n",
                         stamp, static_cast<unsigned long long>(m.frames), ms, tick ? "tick " : "", display ? "display " : "", poll ? "poll" : "",
                         part(start, locked), part(locked, steps), part(run, run_end), hook[0], hook[1], hook[2]);
        }
    } log_turn{*this, turn_start, locked_at, steps_at, run_at, run_end, hooks_before, tick, display, poll};
    {
        // Taken only where it is free: another thread holding it (a guest thread putting a resolve
        // kept on the GPU into RAM waits for the renderer under it, settle_kept_now) had stood the
        // timeline still with it, the machine's clock, audio and interrupts (Tomb Raider's storm:
        // 73-90 ms turns). The turn's GPU work is left owed and tried again within a poll's time.
        const gpu_guard held(*this, gpu_guard::try_t{});
        if (threaded && !held.locked) {
            if (tick) gpu_tick_owed.store(true, std::memory_order_release);
            device_lock_busy.fetch_add(1, std::memory_order_relaxed);
            device_retry_soon = true;
            return true;
        }
        locked_at = host_clock.counter();
        bool tried = false;
        if (tick || display) {
            free_where[me].store(13, std::memory_order_relaxed);
            device_steps.fetch_add(1, std::memory_order_relaxed);
            // The tick looks at the display's events and tries a held ring again.
            if (tick) {
                ok = gpu_thread ? xenos_gpu.cp.retry(why, sizeof why) : xenos_gpu.tick(now, why, sizeof why);
                tried = true;
            }
            if (ok && !gpu_thread && now >= xenos_gpu.display_due) ok = xenos_gpu.display_events(now, why, sizeof why);
        }
        steps_at = host_clock.counter();
        if (ok && xenos_gpu.cp.has_posted()) {
            free_where[me].store(12, std::memory_order_relaxed);
            device_runs.fetch_add(1, std::memory_order_relaxed);
            if (!gpu_thread) xenos_gpu.clock = now;
            run_at = host_clock.counter();
            ok = xenos_gpu.cp.run_posted(why, sizeof why);
            run_end = host_clock.counter();
            tried = true;
        }
        if (ok && poll && !tried && xenos_gpu.cp.looks_again()) {
            free_where[me].store(14, std::memory_order_relaxed);
            device_polls.fetch_add(1, std::memory_order_relaxed);
            ok = xenos_gpu.poll(now, why, sizeof why);
        }
        // A held ring's next look: after an eighth of the time it has been held, 20 us (device_poll_ticks) to 100. (Every 20 us, Far
        // Cry 3's went to sleep and woke some 11000 times a second.)
        if (xenos_gpu.cp.looks_again()) {
            const u64 at = host_clock.counter(), place = xenos_gpu.cp.held_at();
            if (place != device_held_at || !device_held_since) device_held_at = place, device_held_since = at;
            device_poll_at = at + std::clamp((at - device_held_since) / 8, device_poll_ticks, device_poll_ticks * 5);
        } else device_held_since = 0;
    }
    if (!ok) {
        {
            const machine_guard guard(*this);
            cpu().stop("%s", why);
        }
        free_wake(0);
    }
    return ok;
}

// The devices through `step` machine cycles: each millisecond's (the SMC's clock, USB, XMA, audio,
// the guest patches, the GPU's tick), the display's events, a held command ring's poll, the stop
// switch, and the time base's ticks.
bool core::advance_machine(u64 step) {
    // Suspended threads an interrupt raised without the machine's lock would have woken.
    if (const u32 wakes = deferred_wakes.exchange(0, std::memory_order_acq_rel)) interrupt_wakes(wakes);
    const u64 before = machine_cycles;
    std::atomic_ref<u64>(machine_cycles).store(before + step, std::memory_order_release);
    if (blank_trail_now.on) blank_trail_now.step_marks[0] = host_clock.counter();
    if (disc_came.load(std::memory_order_relaxed) && disc_came.exchange(false, std::memory_order_acquire)) disc_data_came();
    if (disk_came.load(std::memory_order_relaxed) && disk_came.exchange(false, std::memory_order_acquire)) disk_work_came();
    if (blank_trail_now.on) blank_trail_now.step_marks[1] = host_clock.counter();
    // XBOX360_SATA_DELAY_US: a held transfer whose time has come moves now. The hard disk's, free running with a helper
    // thread, as that thread's job (under the machine's lock, as a guest thread's own move): its write is the host's file's
    // too, and one that allocates is synced, 20 ms on a Steam Deck once after every power-on of a game whose row holds its
    // disk's transfers (title_disk_us), in this step, on the thread that sends the vertical blanks (one 5 to 13 ms late in
    // every such start). A guest thread at the port's registers before the job runs finds the hold released and moves it
    // itself; the job then finds nothing to move. (The DVD's move is a copy out of memory: here, as it was.)
    for (u32 n = 0; n < 2; ++n)
        if (sata_delay &d = sata_delays[n]; d.due && !d.released && machine_cycles >= d.due) {
            d.released = true;
            if (n && helper_thread && device_timeline && free_running.load(std::memory_order_acquire))
                submit_shared([this, n] {
                    const machine_guard held(*this);
                    sata_move(n ? sata_hdd : sata_dvd);
                });
            else sata_move(n ? sata_hdd : sata_dvd);
        }
    if (blank_trail_now.on) blank_trail_now.step_marks[4] = host_clock.counter();
    for (u32 n = 0; n < 2; ++n)
        if (const u64 due = sata_lines[n].due; due && machine_cycles >= due) sata_answer(n);
    if (blank_trail_now.on) blank_trail_now.step_marks[2] = host_clock.counter();
    // The SMC's clock interrupt, each millisecond of machine time (smc.h).
    if (machine_cycles / CLOCK_PERIOD != before / CLOCK_PERIOD) {
        // XBOX360_CLOCK_OWED=0: the milliseconds of a late step lost but one, as before 2026-12-15.
        static const bool owed = !(test_env("XBOX360_CLOCK_OWED") && test_env("XBOX360_CLOCK_OWED")[0] == '0');
        if (smc.clock_tick(owed ? machine_cycles / CLOCK_PERIOD - before / CLOCK_PERIOD : 1)) pci_interrupt(0);
        // The USB controllers' time-driven state (EHCI's frame list rollover), each millisecond.
        for (u32 i = 0; i < ehci.size(); ++i) {
            ehci[i].advance(machine_cycles);
            ehci_interrupt(i);
        }
        ohci_frames();
        // The XMA decoder's running contexts served, then the audio engines play on: here on the
        // fixed clock; free running, as work of its own (queue_audio).
        if (free_running.load(std::memory_order_acquire)) queue_audio(machine_cycles);
        else audio_service(machine_cycles);
        apply_guest_patches();
        // A command processor ring held by a WAIT_REG_MEM tries again (and the display's events):
        // below, with the GPU's other steps.
        gpu_tick_owed = true;
    }
    // The GPU's steps, under its lock: the millisecond's tick, the display's vertical blank and line
    // compare after they fall, a ring held by a WAIT_REG_MEM polled (GPU::core::WAIT_POLL). The
    // fixed clock takes them here, in that order, so every step is exact.
    if (blank_trail_now.on) {
        // XBOX360_VBLANK_LOG=2: a step of the timeline that took over a millisecond, and which part of it.
        const u64 now = host_clock.counter();
        blank_trail_now.step_marks[3] = now;
        const auto ms = [&](u64 a, u64 b) { return static_cast<double>(b - a) * 1e3 / static_cast<double>(host_clock.counter_hz); };
        const u64 *k = blank_trail_now.step_marks;
        if (now - k[0] > host_clock.counter_hz / 1000)
            std::fprintf(stderr, "[long step] frame %llu: %.2f ms: the disc's data %.2f, the drives' held transfers %.2f, their interrupts %.2f, the millisecond's work "
                                 "(clock, USB, audio queued, patches) %.2f\n",
                         static_cast<unsigned long long>(frames), ms(k[0], now), ms(k[0], k[1]), ms(k[1], k[4]), ms(k[4], k[2]), ms(k[2], now));
    }
    const bool poll_crossed = machine_cycles / GPU::core::WAIT_POLL != before / GPU::core::WAIT_POLL;
    const bool display_now = machine_cycles >= xenos_gpu.display_due;
    // Free running, all of them after the timeline's steps, with the machine's lock let go
    // (gpu_steps): only owed here, so the timeline never runs the command processor (a held ring's
    // poll runs its commands on) or waits for it under the machine's lock.
    if (free_running.load(std::memory_order_acquire)) {
        if (!device_thread && poll_crossed && xenos_gpu.cp.held()) gpu_poll_owed = true;
    } else if (gpu_tick_owed || gpu_poll_owed || display_now || (poll_crossed && xenos_gpu.cp.held())) {
        const gpu_guard held(*this);
        {
            char why[200];
            if (gpu_tick_owed) {
                gpu_tick_owed = false;
                if (!xenos_gpu.tick(machine_cycles, why, sizeof why)) {
                    cpu().stop("%s", why);
                    return false;
                }
            }
            if (machine_cycles >= xenos_gpu.display_due && !xenos_gpu.display_events(machine_cycles, why, sizeof why)) {
                cpu().stop("%s", why);
                return false;
            }
            // Polled where the ring is held after the tick (as before the GPU had its own lock).
            const bool poll = (gpu_poll_owed || poll_crossed) && xenos_gpu.cp.held();
            gpu_poll_owed = false;
            if (poll && !xenos_gpu.poll(machine_cycles, why, sizeof why)) {
                cpu().stop("%s", why);
                return false;
            }
        }
    }
    // XBOX360_STOP_AT=N stops the machine once N machine cycles have passed, for its report.
    if (stop_at && machine_cycles >= stop_at) {
        threads[0].stop("stopped by request at %llu machine cycles (XBOX360_STOP_AT)",
                        static_cast<unsigned long long>(machine_cycles));
        return false;
    }
    // The time base at 1/64 of the machine's cycles: the ticks the step crossed, at once.
    const u64 ticks = (machine_cycles >> 6) - (before >> 6);
    for (auto &c : cores) c.tick(ticks);
    const bool free = free_running.load(std::memory_order_acquire);
    if (!dec_local)
        for (u32 t = 0; t < THREADS; ++t)
            if (threads[t].tick(ticks) && free) free_wake(t);
    return true;
}

// The XMA decoder's service and the audio engines' playing, up to `now`, each under its own lock;
// the audio's interrupt where it rises (the interrupt controller's lock; a suspended thread's wake
// waits for the timeline without the machine's).
void core::audio_service(u64 now) {
    std::array<u64, 5> at{host_clock.counter()};
    {
        const xma_guard held(*this);
        at[1] = host_clock.counter();
        if (u32 contexts; xma.peek(0x0, contexts)) xmad.service(ram, RAM_SIZE, contexts, now);
    }
    at[2] = host_clock.counter();
    const audio_guard held(*this);
    at[3] = host_clock.counter();
    const u32 before[2] = {audio.engines[0].control, audio.engines[1].control};
    audio.advance(now, audio_memory());
    audio_publish();
    const bool raised = audio_interrupt();
    if (raised || before[0] != audio.engines[0].control || before[1] != audio.engines[1].control) audio_note('p', 0, 0, raised);
    at[4] = host_clock.counter();
    if (at[4] - at[0] > std::accumulate(audio_longest.begin(), audio_longest.end(), u64{0}))
        for (u32 k = 0; k < 4; ++k) audio_longest[k] = at[k + 1] - at[k];
    if (const u64 queued = audio_queued_at.load(std::memory_order_relaxed); queued && free_running.load(std::memory_order_acquire))
        late_audio.note(static_cast<u64>(static_cast<double>(at[0] - std::min(at[0], queued)) * 3.2e9 / static_cast<double>(host_clock.counter_hz)), frames);
}

// Free running, the timeline's millisecond: the audio owed up to `now`, a job queued where none is.
void core::queue_audio(u64 now) {
    // XBOX360_TEST_HELPER_BUSY=ms: a test: once a second the helper stands still that long, with the decoder's lock.
    static const u64 stand_ms = test_env("XBOX360_TEST_HELPER_BUSY") ? std::strtoull(test_env("XBOX360_TEST_HELPER_BUSY"), nullptr, 10) : 0;
    if (stand_ms && now / CLOCK_PERIOD % 1000 == 0)
        submit_shared([this] {
            const xma_guard held(*this);
            for (const u64 until = host_clock.counter() + host_clock.counter_hz * stand_ms / 1000; host_clock.counter() < until;) emu_cpu_relax();
        });
    audio_owed.store(now, std::memory_order_release);
    if (audio_queued.exchange(true, std::memory_order_acq_rel)) return;
    audio_queued_at.store(host_clock.counter(), std::memory_order_relaxed);
    submit_shared([this] { audio_work(); });
}

// The audio's millisecond the helper has not taken: asked of the compile thread too, woken where it sleeps (wake_compiler).
void core::ask_for_audio() {
    if (audio_asked.exchange(true, std::memory_order_seq_cst)) return;
    pool.kick.fetch_add(1, std::memory_order_release);
    if (!g_cpu_workers.start) pool.kick.notify_all();
    else if (compiler_asleep.load(std::memory_order_seq_cst) && compiler_asleep.exchange(false, std::memory_order_acq_rel))
        g_cpu_workers.wake(g_cpu_workers.host, COMPILER);
}

void core::queue_xma() {
    if (!xma_queued.exchange(true, std::memory_order_acq_rel)) submit_shared([this] { xma_work(); });
}

// The decoder's lock let go between contexts: a CPU's lock of another one waits for one context's frames at most.
void core::xma_work() {
    xma_queued.store(false, std::memory_order_release);
    for (;;) {
        const xma_guard held(*this);
        u32 contexts;
        if (!xma.peek(0x0, contexts) ||
            !xmad.serve_next(ram, RAM_SIZE, contexts, std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire)))
            return;
    }
}

// The audio's millisecond, claimed: by the queued job, or by who was asked where no thread had taken
// that (the other then finds it claimed).
void core::audio_work(audio_server by) {
    if (!audio_queued.exchange(false, std::memory_order_acq_rel)) return;
    audio_by[by].fetch_add(1, std::memory_order_relaxed);
    audio_service(audio_owed.load(std::memory_order_acquire));
}
