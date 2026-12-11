#pragma once
#include "helpers/int.h"
#include <algorithm>
#include <atomic>

namespace DYNAMIC {
// Board time on a dynamic clock is the host's counter from the anchor on: frame n falls at the anchor plus n frames
// of wall time, as a console's or a PC's video refreshes whatever its CPU does. Nothing moves it: a host wait, a
// compile or a stall costs the guest CPU cycles (it runs fewer in that frame), never board time. Only an anchor
// (power on, a resume from a pause, a new frame rate) starts the cadence again, or a suspension: the machine's thread
// not seen for longer than suspend_limit (the host asleep, the process stopped) is not a slow host, and board time
// goes on from where it stood, the cadence's phase kept.
struct clock {
    u64 counter_hz{}, board_hz{}, board_frame{};
    u64 anchor_counter{}, anchor_board{}, target_counter{}, target_board{};
    bool anchored{};
    u64 epoch_counter{}, epoch_board{};
    bool between_slices{};
    bool fresh{};
    u64 boundaries{};
    u64 charges{}, charged_counter{};
    u64 seen_counter{}, suspend_limit{}, suspensions{}, suspended_counter{};
    // Host work shorter than this inside a slice is not reported (host_work): the CPU's tick is not worth it.
    u64 host_work_min{};

    // Board time runs at board_ticks_hz per second of the host's counter, exactly; a frame is frame_board_ticks of
    // it (the frame rate's numbers are those ticks' own).
    void configure(u64 host_hz, u64 board_ticks_hz, u64 frame_board_ticks, u64, u64) {
        counter_hz = host_hz;
        board_hz = board_ticks_hz;
        board_frame = frame_board_ticks;
        host_work_min = host_hz / 4000;
        suspend_limit = host_hz / 2;
    }

    // A gap since the machine's thread was last seen longer than suspend_limit: the counter's mapping moves on by it.
    void resume_after_suspension(u64 now) {
        if (anchored && !fresh && seen_counter && now > seen_counter && now - seen_counter > suspend_limit) {
            const u64 gap = now - seen_counter;
            epoch_counter += gap;
            anchor_counter += gap;
            target_counter += gap;
            suspensions++;
            suspended_counter += gap;
        }
        seen_counter = now;
    }

    [[nodiscard]] u64 due_counter(u64 b) const { return counter_at(b); }
    void anchor(u64 now, u64 board) {
        anchor_counter = epoch_counter = now;
        anchor_board = epoch_board = board;
        target_board = (board / board_frame + 1) * board_frame;
        target_counter = due_counter(target_board);
        anchored = true;
        between_slices = true;
        fresh = true;
        seen_counter = 0;
    }

    [[nodiscard]] u64 board_at(u64 c) const { return mapped(c); }

    [[nodiscard]] u64 mapped(u64 c) const {
        if (c <= epoch_counter) return epoch_board;
        return epoch_board + static_cast<u64>(static_cast<unsigned __int128>(c - epoch_counter) * board_hz / counter_hz);
    }

    // The first counter at which board time has reached b (board_at(counter_at(b)) >= b).
    [[nodiscard]] u64 counter_at(u64 b) const {
        if (b <= epoch_board) return epoch_counter;
        return epoch_counter + static_cast<u64>((static_cast<unsigned __int128>(b - epoch_board) * counter_hz + board_hz - 1) / board_hz);
    }

    // The first slice after an anchor starts the cadence: board time stands where it was anchored until then.
    bool slice_begins(u64 now) {
        if (anchored && fresh) {
            anchor(now, anchor_board);
            between_slices = fresh = false;
            seen_counter = now;
            return true;
        }
        resume_after_suspension(now);
        between_slices = false;
        return anchored && advance(now);
    }

    void slice_ends(u64 now) {
        resume_after_suspension(now);
        between_slices = true;
    }

    // Host work between slices (the GPU's fences): counted, as the guest CPU pays for it.
    bool charge(u64 began, u64 now) {
        if (!anchored || fresh || !between_slices || now <= began) return false;
        charges++;
        charged_counter += now - began;
        return true;
    }

    bool advance(u64 now) {
        if (now < target_counter) return false;
        do {
            anchor_counter = target_counter;
            anchor_board = target_board;
            target_board += board_frame;
            target_counter = due_counter(target_board);
            boundaries++;
        } while (now >= target_counter);
        return true;
    }

    // A compile or a wait inside a slice: board time goes on; only the frame boundaries it crossed are noted.
    bool host_work(u64, u64 now) {
        if (!anchored || fresh || between_slices) return false;
        return advance(now);
    }

    bool slip(u64, u64 now) { return host_work(0, now); }

    // The guest's TSC from here: at the board's rate, never stepping back from what it has shown (carry); one shown
    // ahead of board time runs slower until it meets the board at the next frame boundary.
    void tsc_parameters(u64 now, u64 tsc_hz, u64 carry, u64 &start, u64 &base, u64 &per_tick) const {
        const auto tsc = [&](u64 b) { return static_cast<u64>(static_cast<unsigned __int128>(b) * tsc_hz / board_hz); };
        start = now;
        const u64 board_tsc = tsc(board_at(now));
        if (carry <= board_tsc || now >= target_counter) {
            base = std::max(board_tsc, carry);
            per_tick = static_cast<u64>((static_cast<unsigned __int128>(tsc_hz) << 32) / counter_hz);
            return;
        }
        base = carry;
        const u64 meet = tsc(target_board);
        per_tick = meet > carry ? static_cast<u64>((static_cast<unsigned __int128>(meet - carry) << 32) / (target_counter - now)) : 0;
        if (tsc_floor_shift && counter_hz)
            per_tick = std::max(per_tick, static_cast<u64>((static_cast<unsigned __int128>(tsc_hz) << 32) / counter_hz) >>
                                              tsc_floor_shift);
    }
    u32 tsc_floor_shift{};
};

struct pacer {
    u64 nominal_hz{};
    u64 frame_key{}, frame_board{}, frame_cycles{};
    u64 holds{}, hold_ticks{}, event_holds{}, frames{}, unused_cycles{};
    u64 forgiven{}, forgiven_cycles{};
    [[nodiscard]] u64 allowed(const clock &c, u64 b) const {
        return static_cast<u64>(static_cast<unsigned __int128>(b - frame_board) * nominal_hz / c.board_hz);
    }

    void begin(const clock &c, u64 now_board, u64 cycles) {
        const u64 start = now_board / c.board_frame * c.board_frame;
        if (frames && start == frame_key) return;
        u64 base = cycles;
        if (frames) {
            const u64 end = frame_cycles + allowed(c, frame_key + c.board_frame);
            if (end > cycles) unused_cycles += end - cycles;
            else base = end;
        }
        frame_board = frames ? start : now_board;
        frame_key = start;
        frame_cycles = base;
        frames++;
    }

    u64 forgive(const clock &c, u64 now_board, u64 cycles, u64 waited) {
        const u64 used = cycles - frame_cycles, now = allowed(c, now_board);
        if (!waited || used <= now) return 0;
        const u64 lead = std::min(used - now, waited);
        forgiven++;
        forgiven_cycles += lead;
        return lead;
    }

    [[nodiscard]] u64 resume_board(const clock &c, u64 now_board, u64 cycles) const {
        const u64 used = cycles - frame_cycles;
        if (used <= allowed(c, now_board)) return 0;
        return frame_board + static_cast<u64>((static_cast<unsigned __int128>(used) * c.board_hz + nominal_hz - 1) / nominal_hz);
    }

    [[nodiscard]] u64 deadline(const clock &c, u64 until_board) const {
        return frame_cycles + allowed(c, until_board);
    }
};
}
