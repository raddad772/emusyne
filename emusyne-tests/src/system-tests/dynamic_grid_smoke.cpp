// DYNAMIC::clock: board time is the host's counter from the anchor on. Frame boundary n is due at the epoch plus n
// frames of wall time, and nothing the host does (waits, compiles, stalls between slices, work charged) moves it.
#include <algorithm>
#include <cstdio>
#include "component/timing/dynamic_clock.h"

namespace {
unsigned failures = 0;
void check(bool ok, const char *what) {
    if (!ok) { ++failures; std::printf("FAIL %s\n", what); }
}

// A minute of boundaries: the last one is due at the epoch plus 3600 frames, to the tick.
void minute() {
    constexpr u64 hz = 1'000'000'000, frames = 3600;
    DYNAMIC::clock clock;
    clock.configure(hz, hz, hz / 60, 60, 1);
    const u64 epoch = 5'000'000;
    clock.anchor(epoch, 0);
    u64 shortest = ~u64{0}, longest = 0, last = clock.target_counter;
    for (u64 n = 1; n < frames; ++n) {
        clock.advance(clock.target_counter);
        shortest = std::min(shortest, clock.target_counter - last);
        longest = std::max(longest, clock.target_counter - last);
        last = clock.target_counter;
    }
    std::printf("a minute: boundary %llu at %.6f s, frames %.4f..%.4f ms\n", (unsigned long long)frames,
                double(last - epoch) / 1e9, double(shortest) / 1e6, double(longest) / 1e6);
    check(clock.boundaries == frames - 1, "every boundary is passed once");
    check(last == epoch + frames * (hz / 60), "the last boundary is due 3600 frames after the epoch, to the tick");
    for (u64 b = 1; b < 4'000'000; b += 997)
        if (clock.board_at(clock.counter_at(b)) < b || (clock.counter_at(b) > epoch && clock.board_at(clock.counter_at(b) - 1) >= b)) {
            check(false, "counter_at is the first counter at which board time reaches a board time");
            break;
        }
}

// Board time configured as the Xbox does (its rate the host's; the vblanks step through it at 60000/1001 or 50 a
// second) or as the PC does (60 frames a second of its own board ticks): slices with stalls between them (up to
// 40 ms), waits and compiles inside them and work charged between them, and board time is still the host's counter
// from where the first slice began, and the frame boundaries due where they were.
void pinned(const char *name, u64 host_hz, u64 board_hz, u64 frame_board, u64 num, u64 den) {
    DYNAMIC::clock clock;
    clock.configure(host_hz, board_hz, frame_board, num, den);
    u64 now = host_hz / 200;
    clock.anchor(now, 0);
    now += host_hz / 50; // the first slice comes later than the anchor: the cadence starts with it
    clock.slice_begins(now);
    const u64 epoch = now;
    const auto want = [&](u64 c) { return static_cast<u64>(static_cast<unsigned __int128>(c - epoch) * board_hz / host_hz); };
    (void)num;
    (void)den;
    u64 worst = 0;
    for (int s = 0; s < 6000; ++s) {
        const u64 began = now;
        now += host_hz / 333;
        if (s % 7 == 0) clock.host_work(began, now);
        if (s % 5 == 0) clock.slip(began + host_hz / 2000, now);
        clock.slice_ends(now);
        const u64 ended = now;
        now += s % 11 == 0 ? host_hz / 25 : host_hz / 5000;
        clock.charge(ended, now);
        clock.slice_begins(now);
        const u64 got = clock.board_at(now), w = want(now);
        worst = std::max(worst, got > w ? got - w : w - got);
    }
    const u64 frames = clock.target_board / frame_board;
    const u64 due = epoch + static_cast<u64>((static_cast<unsigned __int128>(frames) * frame_board * host_hz + board_hz - 1) / board_hz);
    const u64 boundary_off = clock.target_counter > due ? clock.target_counter - due : due - clock.target_counter;
    std::printf("%s: board time off the host's by at most %llu ticks over %.1f s; boundary %llu off by %llu\n", name,
                (unsigned long long)worst, double(now - epoch) / double(host_hz), (unsigned long long)frames,
                (unsigned long long)boundary_off);
    check(worst <= 1, name);
    check(boundary_off <= 1, "the frame boundaries stay where the cadence put them");
}

// A gap of 100 ms between slices is a slow host: board time is the wall clock's through it. One of 2 s is a
// suspension (the host asleep): board time goes on from where it stood, the frame boundaries' phase kept, nothing owed.
void suspension(u64 host_hz, u64 board_hz, u64 frame_board) {
    DYNAMIC::clock clock;
    clock.configure(host_hz, board_hz, frame_board, 0, 0);
    u64 now = host_hz;
    clock.anchor(now, 0);
    clock.slice_begins(now);
    const u64 epoch = now;
    for (int s = 0; s < 100; ++s) {
        now += host_hz / 1000;
        clock.slice_ends(now);
        clock.slice_begins(now);
    }
    clock.slice_ends(now);
    now += host_hz / 10;
    clock.slice_begins(now);
    const u64 wall = static_cast<u64>(static_cast<unsigned __int128>(now - epoch) * board_hz / host_hz);
    check(clock.board_at(now) == wall && !clock.suspensions, "a 100 ms stall stays on the wall clock");
    const u64 before = clock.board_at(now), phase = clock.target_counter - now;
    clock.slice_ends(now);
    now += host_hz * 2;
    clock.slice_begins(now);
    std::printf("suspension: board %.3f s after a 2 s gap at %.3f s, %llu suspension(s); next boundary %.3f ms ahead\n",
                double(clock.board_at(now)) / double(board_hz), double(before) / double(board_hz),
                (unsigned long long)clock.suspensions, double(clock.target_counter - now) * 1e3 / double(host_hz));
    check(clock.suspensions == 1 && clock.board_at(now) == before, "a 2 s gap is a suspension: board time stands");
    check(clock.target_counter - now == phase, "the frame boundaries keep their phase over a suspension");
    now += host_hz / 1000;
    clock.slice_ends(now);
    check(clock.board_at(now) == before + board_hz / 1000, "board time runs on from there");
    // A gap inside a slice (the host asleep while the guest ran) is one too.
    now += host_hz * 3;
    clock.slice_ends(now);
    check(clock.suspensions == 2, "a 3 s gap inside a slice is a suspension");
}
}

int main() {
    minute();
    pinned("Xbox NTSC, ns counter", 1'000'000'000, 1'000'000'000, 16'683'333, 1'000'000'000, 16'683'333);
    pinned("Xbox PAL, ns counter", 1'000'000'000, 1'000'000'000, 20'000'000, 1'000'000'000, 20'000'000);
    pinned("Xbox NTSC, 10 MHz counter", 10'000'000, 1'000'000'000, 16'683'333, 1'000'000'000, 16'683'333);
    pinned("PC, 60 frames a second", 10'000'000, 1'000'000'000, 1'000'000'000 / 60, 60, 1);
    suspension(1'000'000'000, 733'333'333, 12'233'333);
    suspension(10'000'000, 1'000'000'000, 1'000'000'000 / 60);
    std::printf("dynamic grid: %u failures\n", failures);
    return failures ? 1 : 0;
}
