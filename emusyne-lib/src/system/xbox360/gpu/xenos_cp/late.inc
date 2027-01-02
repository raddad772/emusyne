namespace {
// XBOX360_HOLD_LOG=n[,skip]: n held WAIT_REG_MEMs (after the first skip), how long each held and
// when the interrupt before it was raised.
long hold_log = -1, hold_skip = 0;
std::chrono::steady_clock::time_point hold_since{}, interrupt_raised{};
u32 hold_poll = 0;
bool holding = false;
std::array<std::atomic<u64>, 5> interrupt_waits{}, interrupt_wait_ticks{};

u64 counter_now() {
    u64 t;
    t = emu_rdtsc();
    return t;
}
} // namespace

void core::print_interrupt_waits(double seconds) {
    u64 hz;
    hz = emu_rdtsc_hz();
    static const char *const KIND[5] = {"nothing (raised at once)", "a resolve into RAM", "a memory export", "a query's write", "a write after the renderer"};
    for (u32 k = 0; k < 5; ++k) {
        const u64 n = interrupt_waits[k].exchange(0), t = interrupt_wait_ticks[k].exchange(0);
        if (n && seconds > 0) std::fprintf(stderr, "[xbox360 profile]   INTERRUPTs waiting for %s: %.1f a second, %.2f ms each\n", KIND[k], n / seconds, 1e3 * t / hz / n);
    }
}

bool core::chip_waits() const {
    return chip_waiting && renderer.finished && prompt_interrupts();
}

// The choice taken up, where nothing is owed the CPUs any more: what one way still has to write would land after the other's newer word
// (a fence going back: Direct3D takes the GPU for hung).
void core::take_chip_waits() {
    static const i32 forced = test_env("XBOX360_CHIP_WAITS") ? test_env("XBOX360_CHIP_WAITS")[0] - '0' : -1;
    const bool wanted = forced >= 0 ? forced == 1 : chip_waits_on.load(std::memory_order_relaxed);
    if (wanted == chip_waiting || !answers.empty() || !late_writes.empty() || !event_writes.empty() || !late_interrupts.empty() || renderer_writes_later) return;
    chip_waiting = wanted;
    waited_batch = false;
    just_interrupted = false;
}

void core::chip_waited(bool everything) {
    if (!chip_waits()) return;
    if (everything ? !commands.empty() : batch_resolves) waited_batch = true;
    else waited_job = std::max(waited_job, everything ? handed_job : resolve_job);
}

bool core::event_write(u32 address, u32 value, char *why, size_t why_size) {
    if (!chip_waits()) return ram_write(address, value, why, why_size);
    const u64 job = commands.empty() ? handed_job : 0;
    if (event_writes.empty() && answers.empty() && commands.empty() && renderer.finished(renderer.context, job)) return ram_write(address, value, why, why_size, true);
    u32 at = 0;
    if (!physical(address, at, why, why_size)) return false;
    if (keep_resolves && any_page_kept(at, u64{at} + 4) && !release_kept(at & ~0xfffu, (at & ~0xfffu) + 0x1000, why, why_size, 4)) return false;
    if (draw_trace && tracing.load(std::memory_order_relaxed)) std::fprintf(stderr, "[xenos cp] fence %08x = %08x (after all before it)\n", address, value);
    event_writes.push_back({job, at, gpu_swap(value, address), port.gpu_clocks ? port.gpu_clocks(port.context) + FENCE_MOST : ~0ull, answers_asked});
    jobs_unsettled = true;
    note_tells();
    return true;
}

void core::hand_events() {
    if (!event_writes.empty() && !event_writes.back().job && !commands.empty() && !renderer_behind()) flush_batch(4);
}

const core::late_write *core::still_to_write(u32 at) const {
    const auto in = [&](const std::deque<late_write> &q) -> const late_write * {
        const auto w = std::find_if(q.rbegin(), q.rend(), [&](const late_write &l) { return (l.at & ~3u) == at; });
        return w == q.rend() ? nullptr : &*w;
    };
    const late_write *w = in(late_writes);
    return w ? w : in(event_writes);
}

void core::apply_late_writes(bool all) {
    bool any = false;
    const auto make = [&](const late_write &w) {
        u8 *p = port.ram + w.at;
        for (u32 i = 0; i < 4; ++i) p[i] = static_cast<u8>(w.word >> (8 * i));
        any = true;
    };
    const auto due = [&](const late_write &w) {
        return (w.job && renderer.finished && renderer.finished(renderer.context, w.job)) || (w.deadline != ~0ull && port.gpu_clocks(port.context) >= w.deadline);
    };
    while (!event_writes.empty() && event_writes.front().answers <= answers_in && (all || due(event_writes.front()))) {
        make(event_writes.front());
        event_writes.pop_front();
    }
    while (!late_writes.empty() && late_writes.front().answers <= answers_in &&
           (all || (late_writes.front().job && (!renderer.finished || renderer.finished(renderer.context, late_writes.front().job))) || (chip_waiting && !late_writes.front().job))) {
        make(late_writes.front());
        late_writes.pop_front();
    }
    // All of them in RAM: no word is still to come (deferred_writes), and a memory poll reads RAM. Left there, an old word
    // answered for one the CP or the CPU had written since: a WAIT_REG_MEM passed on it ran the ring ahead of the game
    // (Batman: Arkham City hung after its logos, every time), and one it did not pass waited for the whole renderer.
    if (any && late_writes.empty() && !renderer_writes_later) deferred_writes.clear(), deferred_overflow = false;
    if (any) note_tells();
    if (any) written_counts[2].fetch_add(1, std::memory_order_relaxed);
    if (any && port.memory_written) port.memory_written(port.context);
}

bool core::wait_passes(u32 info, u32 value, u32 ref) {
    switch (info & 7) {
        case 0: return false;
        case 1: return value < ref;
        case 2: return value <= ref;
        case 3: return value == ref;
        case 4: return value != ref;
        case 5: return value >= ref;
        case 6: return value > ref;
        default: return true;
    }
}

// The answers that are in, in order: each looked for once all said before it is out.
void core::take_answers() {
    // (By their numbers, not by how many went: an occlusion query's event takes the CP's marks in its block out of turn.)
    const auto said = [&](const answer &a) {
        return (late_writes.empty() || late_writes.front().number > a.writes) && (late_interrupts.empty() || late_interrupts.front().number > a.interrupts);
    };
    while (!answers.empty() && said(answers.front())) {
        const answer &a = answers.front();
        u32 word;
        std::memcpy(&word, port.ram + a.at, 4);
        if (!wait_passes(a.info, gpu_swap(word, a.info >> 8) & a.mask, a.ref)) return;
        answers.pop_front();
        ++answers_in;
        note_tells();
        apply_late_writes(false);
    }
}

bool core::raise_late(char *why, size_t why_size) {
    take_answers();
    // The writes before them first (an INTERRUPT's callback sees them).
    hand_events();
    if (!late_writes.empty() || !event_writes.empty()) apply_late_writes(false);
    while (!late_interrupts.empty() && late_interrupts.front().answers <= answers_in &&
           (!renderer.finished || renderer.finished(renderer.context, late_interrupts.front().job) ||
            (late_interrupts.front().deadline != ~0ull && port.gpu_clocks && port.gpu_clocks(port.context) >= late_interrupts.front().deadline))) {
        interrupt_raised = std::chrono::steady_clock::now();
        const u32 mask = late_interrupts.front().mask;
        // Called at its hold's end: with the CP's writes before it, its message among them.
        for (const u64 job = late_interrupts.front().job; chip_waits() && !late_writes.empty() && late_writes.front().job <= job && late_writes.front().answers <= answers_in;
             late_writes.pop_front()) {
            u8 *p = port.ram + late_writes.front().at;
            for (u32 i = 0; i < 4; ++i) p[i] = static_cast<u8>(late_writes.front().word >> (8 * i));
        }
        // XBOX360_STORE_CHECK: the INTERRUPTs raised at their hold's end, the work before them not done.
        static const bool store_check = test_env("XBOX360_STORE_CHECK") != nullptr;
        if (store_check && renderer.finished) {
            static u64 raised = 0, early = 0;
            early += !renderer.finished(renderer.context, late_interrupts.front().job);
            if (++raised % 1000 == 0)
                std::fprintf(stderr, "[xenos store check] frame %llu: INTERRUPTs raised %llu, %llu of them before the renderer had finished the work they wait for\n",
                             static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), static_cast<unsigned long long>(raised),
                             static_cast<unsigned long long>(early));
        }
        {
            const auto &li = late_interrupts.front();
            const u32 k = std::min<u32>(li.kind, 4);
            interrupt_waits[k].fetch_add(1, std::memory_order_relaxed);
            if (li.pushed) interrupt_wait_ticks[k].fetch_add(counter_now() - li.pushed, std::memory_order_relaxed);
        }
        late_interrupts.pop_front();
        note_tells();
        cpu_int_status.fetch_or(mask, std::memory_order_acq_rel);
        note_int('R', mask);
        if (!port.interrupt || !port.interrupt(port.context, mask, why, why_size)) return false;
    }
    return true;
}

bool core::retry(char *why, size_t why_size) {
    if ((!late_interrupts.empty() || !late_writes.empty() || !event_writes.empty() || !answers.empty()) && !raise_late(why, why_size)) return false;
    if (!waiting) return true;
    waiting = false;
    return run(why, why_size);
}
