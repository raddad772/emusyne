bool core::batch_has_sync() const {
    return std::any_of(commands.begin(), commands.end(), [](const render_command &c) {
        return (c.what == render_command::kind::resolve && !c.keep) || (c.what == render_command::kind::memory_export && !c.keep);
    });
}

bool core::batch_writes_ram() const {
    return !commands.queries.empty() || batch_has_sync();
}

bool core::batch_full() const {
    // A batch ends the pass open at its end: the targets written out, and read back in by the next. Red Dead Redemption's
    // pictures of ~3,700 draws, cut each 256, had ~27 such ends (its scene's target alone 12 MB each way). So where the
    // renderer has work waiting (the last batch not recorded yet, or the GPU two behind) the commands are gathered on, up to
    // XBOX360_BATCH_MOST (1,024, the most a batch holds; 256: as before 2026-12-16).
    static const size_t most = [] {
        const char *e = test_env("XBOX360_BATCH_MOST");
        return e ? std::clamp<size_t>(std::strtoul(e, nullptr, 0), 256, 1024) : size_t{1024};
    }();
    const size_t n = commands.size();
    if (commands.queries.size() >= 4 * most) return true;
    // Where the CPUs are told of the work once it is done (chip_waits), a render thread with nothing to record is time they wait: it gets
    // its work in smaller pieces then, whatever the GPU still has. (Until the GPU had nothing to do either, the batches grew to 512 while
    // the thread stood idle, and at each of Red Dead Redemption's three waits a picture their last one had all its stages to go: 5 ms.)
    // XBOX360_BATCH_LEAST=n (a test's): of n commands; XBOX360_BATCH_EAGER=0: once the GPU has nothing to do.
    static const bool eager = !(test_env("XBOX360_BATCH_EAGER") && test_env("XBOX360_BATCH_EAGER")[0] == '0');
    static const size_t least = test_env("XBOX360_BATCH_LEAST") ? std::clamp<size_t>(std::strtoul(test_env("XBOX360_BATCH_LEAST"), nullptr, 0), 1, 256) : size_t{64};
    if (n >= least && !(n % least) && chip_waits() && !(eager ? render_thread_busy() : renderer_busy())) return true;
    if (n < 256 || (n < most && n % 256)) return false;
    return n >= most || !renderer_behind();
}

bool core::render_thread_busy() const {
    return renderer.recorded && handed_job && !renderer.recorded(renderer.context, handed_job);
}

bool core::renderer_busy() const {
    return renderer.finished && handed_job && !renderer.finished(renderer.context, handed_job);
}

bool core::renderer_behind() const {
    if (!renderer.recorded || !renderer.finished || !handed_job) return false;
    return !renderer.recorded(renderer.context, handed_job) || (handed_job > 1 && !renderer.finished(renderer.context, handed_job - 1));
}

void core::picture_recorded() {
    front_resolves.fetch_add(1, std::memory_order_relaxed);
    std::shift_right(picture_jobs.begin(), picture_jobs.end(), 1);
    picture_jobs[0] = handed_job + 1;
    picture_new = true;
}

// For tests: XBOX360_PICTURES_AHEAD=n (2; 0: no limit): not past the n-th newest picture while it is not done.
bool core::pictures_ahead() {
    static const size_t most = [] {
        const char *e = test_env("XBOX360_PICTURES_AHEAD");
        return e ? std::min<size_t>(std::strtoul(e, nullptr, 0), 8) : size_t{2};
    }();
    if (!picture_new || !prompt_interrupts() || !renderer.finished || !port.gpu_clocks) return false;
    const u64 job = most ? picture_jobs[most - 1] : 0, now = port.gpu_clocks(port.context), blank = frame.load(std::memory_order_relaxed);
    const u32 blanks = picture_blanks.load(std::memory_order_relaxed);
    if (picture_turn > blank + blanks) picture_turn = blank; // (the count went back, a saved state; or the limit is a lower one)
    if ((job && job <= handed_job && !renderer.finished(renderer.context, job)) || blank < picture_turn) {
        if (!pictures_hold_end) pictures_hold_end = now + PICTURES_HOLD_MOST + blanks * BLANK_MOST;
        if (now < pictures_hold_end) return true;
    }
    pictures_hold_end = 0;
    picture_new = false;
    picture_turn = std::max(picture_turn, blank ? blank - 1 : 0) + blanks; // (a blank early at most, so that one that came late costs none)
    return false;
}

// A fence's word after nothing in the batch being recorded but queries' results, while the renderer has work waiting: it need not
// end the batch, which would only wait behind the others. (Saints Row: Gat out of Hell writes ~30 such words a picture among its
// queries: ~36 batches a picture, each with its passes' ends.) XBOX360_HOLD_FENCES=0 (a test's): each ends its batch.
bool core::fence_can_wait() const {
    static const bool off = test_env("XBOX360_HOLD_FENCES") && test_env("XBOX360_HOLD_FENCES")[0] == '0';
    return !off && !batch_resolves && commands.size() < 512 && !batch_has_sync() && renderer_behind();
}

// Whether a query's result still to be written lies over the block at `at`.
bool core::zpd_waits_over(u32 at) const {
    const auto over = [&](const zpd_wait &w) { return w.at < at + 32 && at < w.at + 32; };
    for (u32 line = at / 32; line <= (at + 28) / 32; ++line)
        if (const auto *l = zpd_lines.find(line)) {
            if (over({l->last})) return true;
            // (Blocks at places that are no multiple of 32, beside each other in the line.)
            if (std::any_of(zpd_waiting.begin(), zpd_waiting.end(), over)) return true;
        }
    return false;
}

void core::zpd_waits(u32 at) {
    zpd_waiting.push_back({at, 0});
    for (u32 line = at / 32; line <= (at + 28) / 32; ++line) zpd_lines.add(line, at);
}

void core::zpd_waits_no_more() {
    const u32 at = zpd_waiting.front().at;
    zpd_waiting.pop_front();
    for (u32 line = at / 32; line <= (at + 28) / 32; ++line) zpd_lines.take(line);
}

namespace {
struct wait_reason {
    u64 count{}, ticks{};
};
std::mutex wait_reasons_lock;
std::map<std::string, wait_reason> wait_reasons;

// The reason with its hex numbers (4 digits or more) blanked: one line per kind of wait.
std::string reason_kind(const char *reason) {
    std::string out;
    for (const char *p = reason; *p;) {
        size_t n = 0;
        while (std::isxdigit(static_cast<unsigned char>(p[n]))) ++n;
        if (n >= 4 && (p == reason || !std::isalnum(static_cast<unsigned char>(p[-1])))) {
            out += '#';
            p += n;
        } else if (n) {
            out.append(p, n);
            p += n;
        } else out += *p++;
    }
    return out;
}
} // namespace

void core::clear_wait_reasons() {
    const std::lock_guard held(wait_reasons_lock);
    wait_reasons.clear();
}

void core::print_wait_reasons(double seconds) {
    const std::lock_guard held(wait_reasons_lock);
    if (wait_reasons.empty()) return;
    std::vector<std::pair<std::string, wait_reason>> v(wait_reasons.begin(), wait_reasons.end());
    std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second.ticks > b.second.ticks; });
    u64 hz;
    hz = emu_rdtsc_hz();
    for (size_t i = 0; i < v.size() && i < 25; ++i)
        std::fprintf(stderr, "[xbox360 profile]   wait: %.1f a second, %.0f us each: %s\n", v[i].second.count / seconds,
                     1e6 * v[i].second.ticks / hz / v[i].second.count, v[i].first.c_str());
    wait_reasons.clear();
}

bool core::flush_batch(u32 why) {
    if (commands.empty()) return true;
    // XBOX360_FLUSH_CENSUS: batches handed over by why, and those ending on a draw (the renderer's pass open at its
    // end, broken there): a line each 3,000.
    static const bool flush_census = test_env("XBOX360_FLUSH_CENSUS") != nullptr;
    if (flush_census) {
        static std::array<u64, 8> count{}, open{};
        static u64 total = 0;
        ++count[why & 7];
        if (commands.size() && commands.back().what == render_command::kind::draw) ++open[why & 7];
        if (++total % 3000 == 0) {
            static const char *names[8] = {"other", "a release of kept resolves", "a settle", "a memory write after the renderer",
                                           "query writes at the ring's end", "resolves or exports held", "an interrupt", "a hand-over"};
            std::fprintf(stderr, "[xenos flush census] last 3000 batches by why (ending on a draw):");
            for (u32 k = 0; k < 8; ++k)
                if (count[k]) std::fprintf(stderr, " %s %llu (%llu)", names[k], (unsigned long long)count[k], (unsigned long long)open[k]);
            std::fprintf(stderr, "\n");
            count.fill(0), open.fill(0);
        }
    }
    u64 f0, f1;
    f0 = emu_rdtsc();
    const bool writes_ram = batch_writes_ram(), resolves = batch_resolves;
    u8 sync_kind = 0;
    for (auto c = commands.rbegin(); c != commands.rend() && !sync_kind; ++c)
        sync_kind = c->what == render_command::kind::resolve && !c->keep ? 1 : c->what == render_command::kind::memory_export && !c->keep ? 2 : 0;
    u8 kind = 0;
    if (writes_ram)
        for (size_t n = commands.size(); !kind; --n) {
            if (!commands.queries.empty() && commands.queries.back().before >= n) kind = 3;
            if (kind || !n) break;
            const render_command &c = commands[n - 1];
            kind = c.what == render_command::kind::resolve && !c.keep ? 1 : c.what == render_command::kind::memory_export && !c.keep ? 2 : 0;
        }
    pending_job = renderer.flush(renderer.context, commands);
    handed_job = std::max(handed_job, pending_job);
    if (writes_ram) ram_job = data_job = pending_job, ram_job_kind = data_job_kind = kind;
    if (sync_kind) sync_job = pending_job, sync_job_kind = sync_kind;
    f1 = emu_rdtsc();
    renderer_ticks.fetch_add(f1 - f0, std::memory_order_relaxed);
    renderer_calls[1].fetch_add(1, std::memory_order_relaxed);
    renderer_call_ticks[1].fetch_add(f1 - f0, std::memory_order_relaxed);
    commands.clear();
    batch_resolves = false;
    if (zpd_unhanded)
        for (auto w = zpd_waiting.rbegin(); w != zpd_waiting.rend() && !w->job; ++w) w->job = pending_job;
    zpd_unhanded = false;
    for (auto w = late_writes.rbegin(); w != late_writes.rend() && !w->job; ++w) w->job = pending_job;
    for (auto w = event_writes.rbegin(); w != event_writes.rend() && !w->job; ++w) w->job = pending_job;
    if (resolves) resolve_job = pending_job;
    if (std::exchange(waited_batch, false)) waited_job = pending_job;
    resolves_held = 0;
    return true;
}

// XBOX360_RESOLVE_CENSUS=from,to[,every]: each resolve in those frames (every `every`th of them),
// as the resolve trace prints it, its path left alone (a traced resolve is converted on the CPU),
// and each texture their draws read and how (xenos_draw.cpp texture_census_now).
bool census_on(u64 f) {
    static const std::array<u64, 3> census_frames = [] {
        const char *e = test_env("XBOX360_RESOLVE_CENSUS");
        if (!e) return std::array<u64, 3>{~0ull, 0, 1};
        char *end{};
        const u64 from = std::strtoull(e, &end, 0);
        const u64 to = *end == ',' ? std::strtoull(end + 1, &end, 0) : from;
        const u64 every = *end == ',' ? std::max<u64>(1, std::strtoull(end + 1, nullptr, 0)) : 1;
        return std::array<u64, 3>{from, to, every};
    }();
    return f >= census_frames[0] && f <= census_frames[1] && f % census_frames[2] == 0;
}
