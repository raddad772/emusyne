#include "voice_render.h"
#include "helpers/report_unmodelled.h"
#include <algorithm>
#include <limits>
#include <bitset>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>
#if defined(__x86_64__) && !defined(__SSE4_1__)
#include <emmintrin.h>
#endif
// x86-64's baseline has no FMA.
#pragma clang fp contract(off)

namespace XBOX::APU::VOICE {
namespace {
typedef f32 f32x4 __attribute__((ext_vector_type(4)));
typedef i32 mask32x4 __attribute__((ext_vector_type(4)));
f32x4 min4(f32x4 a, f32x4 b) {
    const mask32x4 take_a = a < b;
    return (f32x4)((take_a & (mask32x4)a) | (~take_a & (mask32x4)b));
}

// The x86-64 baseline, SSE2, has no ROUNDPS/ROUNDSS. From 2^23 up a float is whole already.
f32x4 floor4(f32x4 v) {
#if defined(__x86_64__) && !defined(__SSE4_1__)
    const __m128 x = (__m128)v, sign = _mm_set1_ps(-0.0f);
    const __m128 t = _mm_cvtepi32_ps(_mm_cvttps_epi32(x));
    const __m128 down = _mm_or_ps(_mm_sub_ps(t, _mm_and_ps(_mm_cmpgt_ps(t, x), _mm_set1_ps(1.0f))), _mm_and_ps(x, sign));
    const __m128 whole = _mm_cmplt_ps(_mm_andnot_ps(sign, x), _mm_set1_ps(8388608.0f));
    return (f32x4)_mm_or_ps(_mm_and_ps(whole, down), _mm_andnot_ps(whole, x));
#else
    return __builtin_elementwise_floor(v);
#endif
}

f32 floor1(f32 v) {
#if defined(__x86_64__) && !defined(__SSE4_1__)
    if (!(std::fabs(v) < 8388608.0f)) return v;
    const f32 t = f32(i32(v));
    return std::copysign(t > v ? t - 1.0f : t, v);
#else
    return std::floor(v);
#endif
}

// The 128-byte voice record (32 dwords).
u32 get(const std::array<u32, 32> &r, u32 byte, u32 shift, u32 mask) { return (r[byte / 4] >> shift) & mask; }

void set(std::array<u32, 32> &r, u32 byte, u32 shift, u32 mask, u32 value) {
    r[byte / 4] = (r[byte / 4] & ~(mask << shift)) | ((value & mask) << shift);
}

// Envelope generator. A and F share a register layout but live in different record words: A
// (amplitude) in ENV0/ENVA/TAR_LFO_ENV and PAR_OFFSET, F (pitch and filter) in ENV1/ENVF/MISC and
// PAR_NEXT. The COUNT register counts at 1500 Hz, one 32-sample frame, through
// OFF/DELAY/ATTACK/HOLD/DECAY/SUSTAIN/RELEASE, the level in 2048ths of full scale:
// - Each phase steps before its frame plays: attack rate 2 gives 1/32 on its first frame and full
//   on its 32nd, rate times sixteen frames, decay and release a step down on theirs.
// - Delay and hold last sixteen frames a unit plus one: delay 1 then attack 1 first rose on frame
//   17; hold 1 after attack 0 first decayed on frame 18. A decay rate of 0 holds one more frame at
//   the level, then sustains.
// - Decay and release fall exponentially, e^(-1/(2 rate)) a frame, e^-8, 69.5 dB, over the rate's
//   sixteen frames a unit, decay from full down to the sustain level, where it stops.
// - The sustain level reads as level/255: FF full, FE 2039, 7F 1019, 10 128, 01 8. A release
//   holds the level byte as 256ths for its first frame, FF released from 2040, 80 from 1024, falls
//   from there, and from 11 frames a unit on runs down in a straight line to nothing at 15, when
//   the voice ends; the line's slope follows the start, 80h's half FFh's.
// The F envelope reads zero while OFF, its level byte 00.
f64 step_envelope(std::array<u32, 32> &r, bool a) {
    const u32 cur_shift = a ? 28 : 24, count_shift = a ? 0 : 16, lvl_byte = a ? 0x58 : 0x5c;
    const u32 rate_byte = a ? 0x8 : 0x10, time_byte = a ? 0xc : 0x14, rel_byte = a ? 0x6c : 0x18;
    u32 cur = (r[0x54 / 4] >> cur_shift) & 0xf;
    const u32 attack_rate = get(r, rate_byte, 0, 0xfff);
    const u32 decay_rate = get(r, time_byte, 0, 0xfff);
    const u32 hold_time = get(r, time_byte, 12, 0xfff);
    const u32 sustain_level = get(r, time_byte, 24, 0xff);
    const u32 release_rate = get(r, rel_byte, 0, 0xfff);
    const f64 sustain = std::floor(static_cast<f64>(sustain_level) * 2048.0 / 255.0);
    const auto count = [&] { return get(r, 0x34, count_shift, 0xffff); };
    const auto set_count = [&](u32 v) { set(r, 0x34, count_shift, 0xffff, v); };
    const auto set_cur = [&](u32 v) { set(r, 0x54, cur_shift, 0xf, v); };
    const auto level = [&](f64 units) {
        set(r, lvl_byte, 24, 0xff, std::min(255u, static_cast<u32>(units) / 8));
        return units / 2048.0;
    };
    switch (cur) {
        case 0: // OFF
            set_count(0);
            return level(a ? 2048.0 : 0.0);
        case 1: { // DELAY
            u32 counter = count();
            if (counter == 0) set_cur(2);
            else --counter;
            set_count(counter);
            return level(0.0);
        }
        case 2: { // ATTACK
            const u32 counter = std::min(count() + 1, 0xffffu);
            const f64 units = attack_rate == 0 ? 2048.0 : std::min(2048.0, std::floor(2048.0 * static_cast<f64>(counter) / static_cast<f64>(attack_rate * 16)));
            if (attack_rate == 0 || counter >= attack_rate * 16) {
                set_cur(3);
                set_count(hold_time * 16);
            } else set_count(counter);
            return level(units);
        }
        case 3: { // HOLD
            u32 counter = count();
            if (counter == 0) set_cur(4);
            else --counter;
            set_count(counter);
            return level(2048.0);
        }
        case 4: { // DECAY
            if (decay_rate == 0) {
                set_cur(5);
                set_count(0);
                return level(2048.0);
            }
            const u32 counter = std::min(count() + 1, 0xffffu);
            f64 units = std::floor(2048.0 * std::exp(-static_cast<f64>(counter) / static_cast<f64>(2 * decay_rate)));
            if (units <= sustain) {
                units = sustain;
                set_cur(5);
                set_count(0);
            } else set_count(counter);
            return level(units);
        }
        case 5: // SUSTAIN
            set_count(0);
            set(r, lvl_byte, 24, 0xff, sustain_level);
            return sustain / 2048.0;
        case 6: { // RELEASE
            const u32 counter = count(), t = release_rate * 16 > counter ? release_rate * 16 - counter : 0;
            if (release_rate == 0 || t >= release_rate * 15) {
                set_cur(7);
                set_count(0);
                return 0.0;
            }
            set_count(counter ? counter - 1 : 0);
            const f64 start = static_cast<f64>(get(r, lvl_byte, 24, 0xff)) * 8.0;
            const f64 fall = std::floor(start * std::exp(-static_cast<f64>(t) / static_cast<f64>(2 * release_rate)));
            const f64 tail = std::floor(start * 2.0 * static_cast<f64>(release_rate * 15 - t) / (2048.0 * static_cast<f64>(release_rate)) + 0.5);
            return (t < release_rate * 11 ? std::max(fall, tail) : tail) / 2048.0;
        }
        default: // FORCE_RELEASE
            return 0.0;
    }
}

// The two LFOs: A (the multi LFO: amplitude, pitch and cutoff) and F (pitch), as Xbox DirectSound's
// SetLFO packs them: TAR_LFO_ENV (6Ch) holds A's delta in 21:12 and F's in 31:22, TAR_LFO_MOD (70h)
// the signed amounts, A's amplitude, pitch and cutoff in bytes 0-2 and F's pitch in byte 3, and 50h
// the delays (A 14:0, F 30:16), each enabled by MISC bit 14 (A) or 15 (F). Each LFO's phase,
// sixteen bits, advances by its delta a frame from zero, its value rising to 1 at a quarter turn,
// delta 10h: 1024 frames. At full value a unit of amount is 32 pitch units (a 128th of an octave),
// 256 cutoff units or 8 attenuation units (an eighth of a decibel); a negative amplitude amount
// can't raise a route above its own level.
struct lfo_bend { f32 attenuation{}, pitch{}, cutoff{}; };
lfo_bend step_lfos(const std::array<u32, 32> &r, voice_state &state) {
    const u32 misc = r[0x18 / 4], delays = r[0x50 / 4], deltas = r[0x6c / 4], amounts = r[0x70 / 4];
    if (!state.lfo_set) {
        state.lfo_wait = {static_cast<u16>((misc >> 14) & 1 ? delays & 0x7fff : 0), static_cast<u16>((misc >> 15) & 1 ? (delays >> 16) & 0x7fff : 0)};
        state.lfo_set = true;
    }
    std::array<f32, 2> value{};
    for (u32 k = 0; k < 2; ++k) {
        if (state.lfo_wait[k]) {
            --state.lfo_wait[k];
            continue;
        }
        state.lfo_phase[k] = static_cast<u16>(state.lfo_phase[k] + ((deltas >> (k ? 22 : 12)) & 0x3ff));
        const i32 p = state.lfo_phase[k];
        value[k] = static_cast<f32>(p < 0x4000 ? p : p < 0xc000 ? 0x8000 - p : p - 0x10000) / 16384.0f;
    }
    return {static_cast<f32>(static_cast<i8>(amounts)) * 8.0f * value[0],
            (static_cast<f32>(static_cast<i8>(amounts >> 8)) * value[0] + static_cast<f32>(static_cast<i8>(amounts >> 24)) * value[1]) * 32.0f,
            static_cast<f32>(static_cast<i8>(amounts >> 16)) * 256.0f * value[0]};
}

// Pitch: 4096ths of an octave from 48 kHz, bent by the F envelope's pitch scale, 32 units a step at
// full, and the LFOs.
struct voice_controls { f64 ea{}, ef{}; lfo_bend lfo{}; f64 pitch{}; };
voice_controls step_controls(std::array<u32, 32> &record, voice_state &state) {
    voice_controls controls;
    controls.ef = step_envelope(record, false);
    controls.ea = step_envelope(record, true);
    controls.lfo = step_lfos(record, state);
    controls.pitch = static_cast<f64>(static_cast<i16>(record[0x7c / 4] >> 16)) + static_cast<f64>(static_cast<i8>(record[2] >> 24)) * 32.0 * controls.ef + static_cast<f64>(controls.lfo.pitch);
    return controls;
}

// A filter coefficient's exponential, 2^(x/4096) in 65536ths, as the hardware takes it: to a 1024th
// of an octave, then to the nearest 65536th. A console's coefficient for D97Eh was 3043h. The
// cursor's step does not come from it: pitches -1 to -4 each moved a console's cursor differently.
u64 exponential(f64 x) {
    static const std::array<f64, 1024> octave = [] {
        std::array<f64, 1024> t{};
        for (u32 k = 0; k < 1024; ++k) t[k] = std::exp2(static_cast<f64>(k) / 1024.0) * 65536.0;
        return t;
    }();
    const i64 k = static_cast<i64>(std::floor(x / 4.0));
    return static_cast<u64>(std::llround(std::ldexp(octave[static_cast<u64>(k) & 1023], static_cast<i32>(k >> 10))));
}

// The cursor's step, 16.16: 2^(pitch/4096) source samples. The pitch moves from the last frame's to
// this frame's across the frame in its log form, as the gains do: pitch 0 to -1000h advanced the
// cursor 23 samples on that frame, the sum of 2^(-n/32).
u64 cursor_step(f64 pitch) { return static_cast<u64>(std::exp2(pitch / 4096.0) * 65536.0); }

void cursor_steps(voice_state &state, f64 pitch, std::array<u64, 32> &steps) {
    const f64 from = state.pitched ? static_cast<f64>(state.pitch) : pitch;
    if (from == pitch) steps.fill(cursor_step(pitch));
    else for (u32 n = 0; n < 32; ++n) steps[n] = cursor_step(from + (pitch - from) * static_cast<f64>(n) / 32.0);
    state.pitch = static_cast<f32>(pitch);
    state.pitched = true;
}

// A 24-bit sample fills its 32-bit container's top three bytes, as a 32-bit one does: the GP writes
// the samples DirectSound plays through 24-bit voices with DMA format 2, the 24-bit word in the top
// three bytes.
i32 pcm_value(const u8 *data, u32 bytes, u32 format) {
    u32 value = 0;
    for (u32 k = 0; k < bytes; ++k) value |= static_cast<u32>(data[k]) << (k * 8);
    switch (format) {
        case 0: return (static_cast<i32>(value) - 128) << 16;
        case 1: return static_cast<i32>(static_cast<i16>(value)) << 8;
        default: return static_cast<i32>(value) >> 8;
    }
}

// IMA ADPCM step sizes and step-index changes, from the IMA standard.
constexpr std::array<i32, 89> ima_steps{
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130,
    143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166,
    1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132,
    7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
constexpr std::array<i32, 8> ima_index_changes{-1, -1, -1, -1, 2, 4, 6, 8};
// Xbox ADPCM: IMA ADPCM in blocks of 36 bytes a channel holding 64 samples. A block opens with each
// channel's 4-byte header (the first sample, then the step index), then 4-byte chunks of eight 4-bit
// codes, low nibble first, taking turns between the channels. The header sample is sample 0 and the
// codes follow it; a block's last code is not played. Cursors count samples.
struct adpcm_block {
    u32 block = ~0u;
    std::array<std::array<i16, 2>, 64> samples{};
    bool load(void *context, sample_reader read, u64 base, u32 wanted, u32 channels) {
        if (wanted == block) return true;
        std::array<u8, 72> raw{};
        if (!read(context, base + static_cast<u64>(wanted) * 36 * channels, raw.data(), 36 * channels)) return false;
        for (u32 ch = 0; ch < channels; ++ch) {
            i32 predictor = static_cast<i16>(raw[ch * 4] | (raw[ch * 4 + 1] << 8)), step = std::min<i32>(raw[ch * 4 + 2], 88);
            samples[0][ch] = static_cast<i16>(predictor);
            for (u32 n = 1; n < 64; ++n) {
                const u32 code_index = n - 1;
                const u8 byte = raw[channels * 4 + ((code_index / 8) * channels + ch) * 4 + (code_index % 8) / 2];
                const u32 code = (code_index & 1) ? byte >> 4 : byte & 15;
                const i32 size = ima_steps[step];
                i32 difference = size >> 3;
                if (code & 4) difference += size;
                if (code & 2) difference += size >> 1;
                if (code & 1) difference += size >> 2;
                predictor = std::clamp(predictor + ((code & 8) ? -difference : difference), -32768, 32767);
                step = std::clamp(step + ima_index_changes[code & 7], 0, 88);
                samples[n][ch] = static_cast<i16>(predictor);
            }
        }
        block = wanted;
        return true;
    }
};
struct voice_frame {
    std::array<u32, 32> record;
    voice_state state;
#ifdef EMUSYNE_AUDIO_CAPTURE
    bool starved{};
#endif
    alignas(16) std::array<std::array<f32, 32>, 2> samples;
    u32 channels{}, played{};
    bool ended{}, audible{};
    f64 amplitude{};
    f32 lfo_attenuation{};
    bool filtered{};
    std::array<f32, 2> f_from{}, f{}, q{};
    bool three_d{}, spatial{};
    alignas(16) std::array<std::array<f32, 32>, 2> ears;
    bool i3dl2{};
    std::array<f32, 2> i3dl2_a{};
    bool peq{};
    std::array<f32, 2> peq_f_from{}, peq_f{}, peq_q{}, peq_g{};
    alignas(16) std::array<std::array<f32, 32>, 2> room;
};
void finish_source(voice_frame &out, const voice_controls &controls);
// The resampler: 8-point Lagrange interpolation, each output from the step's source sample, the
// three before it and the four after, each weight rounded to 65536ths as a console's are. A
// console's response to an impulse at half a sample, pitch -1000h, is 1225, -245, 49 and -5 2048ths
// each side.
using taps8 = std::array<f32, 8>;
const std::array<taps8, 257> &lagrange_rows() {
    static const std::array<taps8, 257> rows = [] {
        std::array<taps8, 257> table{};
        for (u32 r = 0; r <= 256; ++r) for (i32 k = -3; k <= 4; ++k) {
            f64 w = 1.0;
            for (i32 j = -3; j <= 4; ++j) if (j != k) w *= (static_cast<f64>(r) / 256.0 - static_cast<f64>(j)) / static_cast<f64>(k - j);
            table[r][k + 3] = static_cast<f32>(std::round(w * 65536.0) / 65536.0);
        }
        return table;
    }();
    return rows;
}

struct lagrange_row { f32x4 low[2], step[2]; };
const std::array<lagrange_row, 256> &lagrange_steps() {
    static const std::array<lagrange_row, 256> steps = [] {
        const auto &rows = lagrange_rows();
        std::array<lagrange_row, 256> table{};
        for (u32 r = 0; r < 256; ++r) for (u32 k = 0; k < 8; ++k) {
            table[r].low[k / 4][k % 4] = rows[r][k];
            table[r].step[k / 4][k % 4] = rows[r + 1][k] - rows[r][k];
        }
        return table;
    }();
    return steps;
}

f32 lagrange(const std::array<lagrange_row, 256> &steps, const f32 *t, f32 fraction) {
    const f32 x = fraction * 256.0f;
    const u32 r = static_cast<u32>(x);
    const f32 a = x - static_cast<f32>(r);
    const auto &row = steps[r];
    const f32x4 w0 = row.low[0] + row.step[0] * a, w1 = row.low[1] + row.step[1] * a;
    f32 sum = 0.0f;
    for (u32 k = 0; k < 4; ++k) sum += w0[k] * t[k];
    for (u32 k = 0; k < 4; ++k) sum += w1[k] * t[4 + k];
    return sum;
}

void interpolate(voice_frame &out, const std::array<std::array<taps8, 32>, 2> &taps,
                 const std::array<f32, 32> &fraction, u32 played) {
    const auto &steps = lagrange_steps();
    for (u32 ch = 0; ch < out.channels; ++ch) for (u32 n = 0; n < 32; ++n) {
        if (n >= played) {
            out.samples[ch][n] = 0.0f;
            continue;
        }
        const auto &t = taps[ch][n];
        out.samples[ch][n] = fraction[n] == 0.0f ? t[3] : lagrange(steps, t.data(), fraction[n]);
    }
}

constexpr u32 window_samples = 288;
using source_window = std::array<std::array<f32, window_samples>, 2>;
void interpolate_window(voice_frame &out, const source_window &window, const std::array<u32, 32> &base,
                        const std::array<f32, 32> &fraction, u32 played) {
    const auto &steps = lagrange_steps();
    for (u32 ch = 0; ch < out.channels; ++ch) for (u32 n = 0; n < 32; ++n) {
        if (n >= played) {
            out.samples[ch][n] = 0.0f;
            continue;
        }
        const f32 *t = window[ch].data() + base[n];
        out.samples[ch][n] = fraction[n] == 0.0f ? t[3] : lagrange(steps, t, fraction[n]);
    }
}

// A 3D voice plays its channel 0 alone: a console's stereo 3D voice through an HRTF entry gave both
// ears and routes 4-7 the left channel only, filtered as a mono 3D voice's: mode 1 DLS2 from FCA,
// mode 2 the ParaEQ from FCA, mode 3 the I3DL2 filter.
void mono_3d(voice_frame &out) {
    if (!out.three_d || out.channels != 2) return;
    if (static_cast<u16>(out.record[0x1c / 4]) == 0xffff) report_unmodelled("Xbox APU", "stereo 3D voice without an HRTF entry (channel 0 alone assumed)");
    out.channels = 1;
}

constexpr u32 bulk_samples = 512;
// The source stage: envelopes, the cursor's 32 steps, the source samples those steps touch (each
// step's eight taps), and the interpolation between them.
// A stream voice (CFG_FMT bit 24) plays the segments its SSL lists name: list A (CUR_PSL_START:
// segment count 7:0, the SSL table page of its first segment 23:8), then list B (PAR_NEXT alike),
// then A again, each list reported done as playback leaves it. With the next list empty the voice
// turns off, unless it persists (CFG_FMT bit 23): it then waits, still on, at the start of that list
// and plays on once the driver fills it. A starved DSound stream is refilled that way, with no
// second VOICE_ON, and its driver ignores the idle-voice trap for such a voice.
// Its cursor is the current list's page and segment (CUR_PSH_SAMPLE: CSSL 23:8, CSI 7:0)
// and the sample within the segment (PAR_OFFSET 23:0). A table entry, eight bytes a page from
// VPSSLADDR, is the segment's physical address, then its length: samples 15:0, container size
// 17:16, samples per block less one 22:18, stereo 23 (xemu's VP and xboxpy's record layout, as
// documentation). PCM streams in their voice's own format, and ADPCM streams (a segment holds whole
// blocks, 36 bytes a channel and 64 samples each, decoded as a buffer voice's are), are modelled.
struct ssl_segment { u32 address{}, samples{}; };
struct adpcm_stream_cache {
    std::array<u64, 2> address{~0ull, ~0ull};
    std::array<adpcm_block, 2> blocks{};
    u32 victim{};
    const adpcm_block *load(void *context, sample_reader physical, u64 at, u32 channels) {
        for (u32 n = 0; n < 2; ++n) if (address[n] == at) return &blocks[n];
        const u32 n = victim;
        victim ^= 1;
        blocks[n].block = ~0u;
        address[n] = ~0ull;
        if (!blocks[n].load(context, physical, at, 0, channels)) return nullptr;
        address[n] = at;
        return &blocks[n];
    }
};
enum class stream_at { sample, dry, bad };
struct held_page {
    u64 page{~0ull};
    const u8 *bytes{};
    const u8 *at(void *context, page_map map, u64 address, u32 n) {
        if (!map || (address & 4095) + n > 4096) return nullptr;
        if ((address >> 12) != page) {
            page = address >> 12;
            bytes = map(context, page << 12);
        }
        return bytes ? bytes + (address & 4095) : nullptr;
    }
};
bool prepare_stream(const voice_job &job, voice_frame &out, void *context, sample_reader physical, page_map map,
                    u32 ssl_table, u8 &done) {
    out.record = job.record;
    out.state = *job.state;
    out.ended = false;
    out.audible = false;
    out.filtered = false;
    out.peq = false;
    out.three_d = job.three_d;
    out.spatial = false;
    out.i3dl2 = false;
    auto &record = out.record;
    auto &state = out.state;
    const u32 fmt = record[1], format = (fmt >> 28) & 3, container = fmt >> 30;
    const u32 channels = (fmt & 0x08000000) ? 2 : 1, stride = ((fmt >> 16) & 31) + 1;
    const u32 bytes = container == 0 ? 1 : container == 1 ? 2 : container == 3                                  ? 4 : 0;
    const bool adpcm = container == 2;
    const bool persist = (fmt >> 23) & 1;
    if (!physical || !ssl_table || (adpcm ? stride != channels : (!bytes || stride < channels ||
       (format == 0 && bytes != 1) || (format == 1 && bytes != 2) || (format >= 2 && bytes != 4))) ||
       (fmt & 0x04200000)) return false;
    out.channels = channels;
    if (((record[0x54 / 4] >> 28) & 0xf) == 7) {
        set(record, 0x54, 21, 1, 0);
        out.ended = true;
        return true;
    }
    const auto list_base = [&](u32 list) { return (record[(list ? 0x5c : 0x20) / 4] >> 8) & 0xffff; };
    const auto list_count = [&](u32 list) { return record[(list ? 0x5c : 0x20) / 4] & 0xff; };
    held_page table_page, sample_page;
    const auto entry = [&](u32 page, ssl_segment &segment) {
        const u64 at = static_cast<u64>(ssl_table) + static_cast<u64>(page) * 8;
        std::array<u8, 8> raw{};
        const u8 *bytes = table_page.at(context, map, at, 8);
        if (!bytes) {
            if (!physical(context, at, raw.data(), 8)) return false;
            bytes = raw.data();
        }
        u32 length;
        std::memcpy(&segment.address, bytes, 4);
        std::memcpy(&length, bytes + 4, 4);
        segment.samples = length & 0xffff;
        // The voice's format decodes its segments: a segment whose own format bits differ (NBA Inside Drive 2002
        // hands a mono ADPCM voice a stereo stream's packets as it switches streams, and leaves zeroed entries in
        // a list it counts as 127 long) plays as the voice's.
        if (segment.samples && (((length >> 16) & 3) != container || (((length >> 23) & 1) ? 2u : 1u) != channels ||
                                ((length >> 18) & 31) + 1 != stride))
            report_unmodelled("Xbox APU", "a stream segment whose format differs from its voice's (the voice's is used)");
        return true;
    };
    struct cursor { u32 list, segment, index; };
    // A finished list is spent: its count goes to zero. DirectSound hands the list it was told is
    // done new packets if it has any, and if it has none leaves it as it was and pauses the voice a
    // few milliseconds later.
    const auto seek = [&](cursor &position, ssl_segment &segment, u8 *finished) {
        for (u32 guard = 0; guard < 1024; ++guard) {
            if (position.segment >= list_count(position.list)) {
                if (!list_count(position.list)) return stream_at::dry;
                if (finished) *finished |= static_cast<u8>(1u << position.list);
                position.list ^= 1;
                position.segment = 0;
                if (!list_count(position.list) || (finished && (*finished >> position.list) & 1)) return stream_at::dry;
                continue;
            }
            if (!entry(list_base(position.list) + position.segment, segment)) return stream_at::bad;
            if (position.index < segment.samples) return stream_at::sample;
            position.index -= segment.samples;
            ++position.segment;
        }
        return stream_at::bad;
    };
    const u32 frame_bytes = stride * bytes;
    adpcm_stream_cache adpcm_cache; // the driver refills packet buffers in place
    const auto fetch = [&](const ssl_segment &segment, u32 index, u32 channel, f32 &value) {
        if (adpcm) { // a 16-bit sample, in the voice's 24-bit range as a PCM16 voice's
            const adpcm_block *block = adpcm_cache.load(context, physical, static_cast<u64>(segment.address) + static_cast<u64>(index / 64) * 36 * channels, channels);
            if (!block) return false;
            value = static_cast<f32>(static_cast<i32>(block->samples[index % 64][channel]) << 8);
            return true;
        }
        const u64 address = static_cast<u64>(segment.address) + static_cast<u64>(index) * frame_bytes + channel * bytes;
        std::array<u8, 4> raw{};
        const u8 *data = sample_page.at(context, map, address, bytes);
        if (!data) {
            if (!physical(context, address, raw.data(), bytes)) return false;
            data = raw.data();
        }
        value = static_cast<f32>(pcm_value(data, bytes, format));
        return true;
    };
    const voice_controls controls = step_controls(record, state);
    out.amplitude = controls.ea;
    out.lfo_attenuation = controls.lfo.attenuation;
    std::array<u64, 32> steps;
    cursor_steps(state, controls.pitch, steps);
    const cursor from{state.ssl_list & 1u, record[0x24 / 4] & 0xff, record[0x58 / 4] & 0xffffff};
    cursor read_cursor = from;
    u32 phase = state.phase;
    std::array<u32, 32> offset{};
    alignas(16) std::array<f32, 32> fraction{};
    u32 played = 32;
    u64 travelled = 0;
    for (u32 n = 0; n < 32; ++n) {
        ssl_segment segment;
        const stream_at at = seek(read_cursor, segment, &done);
        if (at == stream_at::bad) return false;
        if (at == stream_at::dry) {
            played = n;
#ifdef EMUSYNE_AUDIO_CAPTURE
            out.starved = persist;
#endif
            if (persist) {
                read_cursor.index = 0;
                phase = 0;
            } else {
                set(record, 0x54, 21, 1, 0);
                out.ended = true;
            }
            break;
        }
        offset[n] = static_cast<u32>(travelled);
        fraction[n] = static_cast<f32>(phase) * (1.0f / 65536.0f);
        const u64 position = static_cast<u64>(phase) + steps[n];
        read_cursor.index += static_cast<u32>(position >> 16);
        travelled += position >> 16;
        phase = static_cast<u32>(position & 0xffff);
    }
    std::array<u32, 32 * 8 + 3> wanted;
    u32 count = 0;
    std::array<u32, 33> first{};
    i64 unlisted = 0;
    const auto list = [&](i64 from, i64 to) {
        const i64 low = std::max<i64>(from, 0);
        const u32 index = static_cast<u32>(static_cast<i64>(count) - (unlisted - std::min(low, unlisted)));
        for (i64 path = std::max(low, unlisted); path <= to; ++path) wanted[count++] = static_cast<u32>(path);
        unlisted = std::max(unlisted, to + 1);
        return index;
    };
    for (u32 n = 0; n < played; ++n) first[n] = list(static_cast<i64>(offset[n]) - 3, static_cast<i64>(offset[n]) + 4);
    if (!out.ended) first[32] = list(static_cast<i64>(travelled) - 3, static_cast<i64>(travelled) - 1);
    std::array<std::array<f32, 32 * 8 + 3>, 2> values;
    {
        cursor w = from;
        u64 at = 0;
        bool dry = false;
        u8 walked = 0;
        ssl_segment segment;
        bool in_segment = false;
        std::array<f32, 2> last{state.past[0][2], state.past[1][2]};
        for (u32 i = 0; i < count; ++i) {
            if (!dry) {
                w.index += wanted[i] - static_cast<u32>(at);
                at = wanted[i];
                if (!in_segment || w.index >= segment.samples) {
                    const stream_at where = seek(w, segment, &walked);
                    if (where == stream_at::bad) return false;
                    in_segment = where == stream_at::sample;
                }
                if (in_segment) {
                    for (u32 ch = 0; ch < channels; ++ch) {
                        if (!fetch(segment, w.index, ch, values[ch][i])) return false;
                        last[ch] = values[ch][i];
                    }
                    continue;
                }
                dry = true;
            }
            for (u32 ch = 0; ch < channels; ++ch) values[ch][i] = last[ch];
        }
    }
    const auto value = [&](u32 channel, i64 path, u32 index, i64 low) {
        if (path < 0) return state.past[channel][3 + path];
        return values[channel][index + static_cast<u32>(path - low)];
    };
    std::array<std::array<f32, 3>, 2> past{};
    const i64 first_path = played ? static_cast<i64>(offset[0]) - 3 : static_cast<i64>(travelled) - 3;
    const i64 listed_from = std::max<i64>(first_path, 0);
    const bool windowed = count == 0 ? false : static_cast<i64>(wanted[0]) == listed_from && static_cast<i64>(wanted[count - 1]) - listed_from + 1 == static_cast<i64>(count) &&
                        static_cast<u64>(listed_from - first_path) + count <= window_samples;
    if (windowed) {
        alignas(16) source_window window;
        const u32 before = static_cast<u32>(listed_from - first_path);
        for (u32 ch = 0; ch < channels; ++ch) {
            for (u32 i = 0; i < before; ++i) window[ch][i] = state.past[ch][3 + (first_path + static_cast<i64>(i))];
            std::copy_n(values[ch].data(), count, window[ch].data() + before);
            if (!out.ended) for (u32 k = 0; k < 3; ++k) past[ch][k] = window[ch][static_cast<u32>(static_cast<i64>(travelled) + static_cast<i64>(k) - 3 - first_path)];
        }
        std::array<u32, 32> tap_base{};
        for (u32 n = 0; n < played; ++n) tap_base[n] = static_cast<u32>(static_cast<i64>(offset[n]) - 3 - first_path);
        interpolate_window(out, window, tap_base, fraction, played);
    } else {
        alignas(16) std::array<std::array<taps8, 32>, 2> taps;
        for (u32 ch = 0; ch < channels; ++ch) {
            for (u32 n = 0; n < played; ++n) {
                const i64 low = std::max<i64>(static_cast<i64>(offset[n]) - 3, 0);
                for (u32 k = 0; k < 8; ++k) taps[ch][n][k] = value(ch, static_cast<i64>(offset[n]) + static_cast<i64>(k) - 3, first[n], low);
            }
            if (!out.ended) {
                const i64 low = std::max<i64>(static_cast<i64>(travelled) - 3, 0);
                for (u32 k = 0; k < 3; ++k) past[ch][k] = value(ch, static_cast<i64>(travelled) + static_cast<i64>(k) - 3, first[32], low);
            }
        }
        interpolate(out, taps, fraction, played);
    }
    mono_3d(out);
    finish_source(out, controls);
    record[0x24 / 4] = (record[0x24 / 4] & 0xff000000) | (list_base(read_cursor.list) << 8) | (read_cursor.segment & 0xff);
    record[0x58 / 4] = (record[0x58 / 4] & 0xff000000) | (read_cursor.index & 0xffffff);
    for (u32 list = 0; list < 2; ++list) if ((done >> list) & 1) record[(list ? 0x5c : 0x20) / 4] &= ~0xffu;
    state.phase = static_cast<u16>(phase);
    state.ssl_list = static_cast<u8>(read_cursor.list);
    state.past = past;
    out.played = played;
    out.audible = played != 0;
    return true;
}

bool prepare(const voice_job &job, voice_frame &out, void *context, sample_reader read) {
    out.record = job.record;
    out.state = *job.state;
    out.ended = false;
    out.audible = false;
    out.filtered = false;
    out.peq = false;
    out.three_d = job.three_d;
    out.spatial = false;
    out.i3dl2 = false;
    auto &record = out.record;
    auto &state = out.state;
    const u32 fmt = record[1], format = (fmt >> 28) & 3, container = fmt >> 30;
    const u32 channels = (fmt & 0x08000000) ? 2 : 1, stride = ((fmt >> 16) & 31) + 1;
    const u32 bytes = container == 0 ? 1 : container == 1 ? 2 : container == 3                                  ? 4 : 0;
    const bool adpcm = container == 2;
    // A PCM sample step is a block of samples-per-block samples, the voice's channels first (the other
    // voices of an interleaved multichannel source start further in); an ADPCM block holds one
    // 36-byte block a channel.
    if (!read || (adpcm ? stride != channels : stride < channels) ||
       (!adpcm && ((format == 0 && bytes != 1) || (format == 1 && bytes != 2) || (format >= 2 && bytes != 4))) ||
       (fmt & 0x04200000)) return false;
    out.channels = channels;
    const bool looping = (fmt & 0x02000000) != 0;
    const u32 base = record[0x20 / 4] & 0xffffff, end = record[0x5c / 4] & 0xffffff;
    u32 loop = record[0x24 / 4] & 0xffffff;
    const u32 cursor = record[0x58 / 4] & 0xffffff;
    if (loop > end) {
        if (looping) report_unmodelled("Xbox APU", "a looping voice whose loop offset is past its end (restarted from 0)");
        loop = 0;
    }
    // An amplitude envelope that has finished its release turns the voice off, as does a one-shot
    // cursor already past its buffer (its end moved below it). So does an empty one-shot sound: Xbox
    // DirectSound writes its last sample, its length less one, as FFFFFFh. Nickelodeon Party Blast blanks
    // its scoring sound with a WAV file of no samples and plays it for every point, which would be heard
    // as all of its sound memory, another voice of it a point (not yet measured on a console).
    if (((record[0x54 / 4] >> 28) & 0xf) == 7 || ((cursor > end || end == 0xffffff) && !looping)) {
        set(record, 0x54, 21, 1, 0);
        out.ended = true;
        return true;
    }
    const voice_controls controls = step_controls(record, state);
    out.amplitude = controls.ea;
    out.lfo_attenuation = controls.lfo.attenuation;
    std::array<u64, 32> steps;
    cursor_steps(state, controls.pitch, steps);
    // The cursor is 16.16: its fraction carries from frame to frame, and a loop keeps it. Past a
    // one-shot's end the resampler reads silence.
    const u32 start = std::min(cursor, end), span = end - loop + 1;
    const auto sample_at = [&](u64 path) -> i64 {
        const u64 at = static_cast<u64>(start) + path;
        if (at <= end) return static_cast<i64>(at);
        if (!looping) return -1;
        return static_cast<i64>(loop + static_cast<u32>((at - end - 1) % span));
    };
    u64 walk = state.phase;
    std::array<u32, 32> offset{};
    alignas(16) std::array<f32, 32> fraction{};
    u32 played = 32;
    for (u32 n = 0; n < 32; ++n) {
        if (!looping && static_cast<u64>(start) + (walk >> 16) > end) {
            played = n;
            set(record, 0x54, 21, 1, 0);
            out.ended = true;
            break;
        }
        offset[n] = static_cast<u32>(walk >> 16);
        fraction[n] = static_cast<f32>(walk & 0xffff) * (1.0f / 65536.0f);
        walk += steps[n];
    }
    const u64 travelled = walk >> 16;
    if (!looping && !out.ended && static_cast<u64>(start) + travelled > end) {
        set(record, 0x54, 21, 1, 0);
        out.ended = true;
    }
    i64 low = std::numeric_limits<i64>::max(), high = -1;
    const auto note = [&](i64 path) {
        if (path < 0) return;
        const i64 at = sample_at(static_cast<u64>(path));
        if (at >= 0) {
            low = std::min(low, at);
            high = std::max(high, at);
        }
    };
    const i64 first_path = played ? static_cast<i64>(offset[0]) - 3 : static_cast<i64>(travelled) - 3;
    i64 last_path = played ? static_cast<i64>(offset[played - 1]) + 4 : first_path - 1;
    if (!out.ended) last_path = std::max(last_path, static_cast<i64>(travelled) - 1);
    const bool windowed = last_path >= first_path && last_path - first_path < static_cast<i64>(window_samples);
    if (windowed) for (i64 path = first_path; path <= last_path; ++path) note(path);
    else {
        for (u32 n = 0; n < played; ++n) for (i64 k = -3; k <= 4; ++k) note(static_cast<i64>(offset[n]) + k);
        if (!out.ended) for (i64 k = 1; k <= 3; ++k) note(static_cast<i64>(travelled) - k);
    }
    const u32 frame_bytes = stride * bytes;
    std::array<adpcm_block, 2> blocks{};
    std::array<u8, bulk_samples * 8> raw;
    std::array<std::array<f32, bulk_samples>, 2> converted;
    const bool whole = !adpcm && high >= 0 && high - low < bulk_samples && static_cast<u64>(high - low + 1) * frame_bytes <= raw.size();
    if (whole) {
        const u32 count = static_cast<u32>(high - low + 1);
        if (!read(context, base + static_cast<u64>(low) * frame_bytes, raw.data(), count * frame_bytes)) return false;
        for (u32 ch = 0; ch < channels; ++ch) {
            const u8 *at = raw.data() + ch * bytes;
            f32 *to = converted[ch].data();
            switch (format) {
                case 0: for (u32 k = 0; k < count; ++k) to[k] = static_cast<f32>((static_cast<i32>(at[k * frame_bytes]) - 128) << 16); break;
                case 1: for (u32 k = 0; k < count; ++k) { i16 v; std::memcpy(&v, at + k * frame_bytes, 2); to[k] = static_cast<f32>(static_cast<i32>(v) << 8); } break;
                default: for (u32 k = 0; k < count; ++k) to[k] = static_cast<f32>(pcm_value(at + k * frame_bytes, bytes, format)); break;
            }
        }
    }
    const auto value = [&](u32 channel, i64 path, f32 &v) {
        if (path < 0) {
            v = state.past[channel][3 + path];
            return true;
        }
        const i64 at = sample_at(static_cast<u64>(path));
        if (at < 0) {
            v = 0.0f;
            return true;
        }
        if (adpcm) {
            auto &block = blocks[(at / 64) & 1];
            if (!block.load(context, read, base, static_cast<u32>(at / 64), channels)) return false;
            v = static_cast<f32>(static_cast<i32>(block.samples[at % 64][channel]) << 8);
            return true;
        }
        if (whole) {
            v = converted[channel][at - low];
            return true;
        }
        if (!read(context, base + static_cast<u64>(at) * frame_bytes + channel * bytes, raw.data(), bytes)) return false;
        v = static_cast<f32>(pcm_value(raw.data(), bytes, format));
        return true;
    };
    std::array<std::array<f32, 3>, 2> past{};
    if (windowed) {
        alignas(16) source_window window;
        const u32 count = static_cast<u32>(last_path - first_path + 1);
        for (u32 ch = 0; ch < channels; ++ch) {
            for (u32 i = 0; i < count; ++i) if (!value(ch, first_path + static_cast<i64>(i), window[ch][i])) return false;
            if (!out.ended) for (u32 k = 0; k < 3; ++k) past[ch][k] = window[ch][static_cast<u32>(static_cast<i64>(travelled) + static_cast<i64>(k) - 3 - first_path)];
        }
        std::array<u32, 32> tap_base{};
        for (u32 n = 0; n < played; ++n) tap_base[n] = static_cast<u32>(static_cast<i64>(offset[n]) - 3 - first_path);
        interpolate_window(out, window, tap_base, fraction, played);
    } else {
        alignas(16) std::array<std::array<taps8, 32>, 2> taps;
        for (u32 ch = 0; ch < channels; ++ch) {
            for (u32 n = 0; n < played; ++n) for (u32 k = 0; k < 8; ++k) if (!value(ch, static_cast<i64>(offset[n]) + static_cast<i64>(k) - 3, taps[ch][n][k])) return false;
            if (!out.ended) for (u32 k = 0; k < 3; ++k) if (!value(ch, static_cast<i64>(travelled) + static_cast<i64>(k) - 3, past[ch][k])) return false;
        }
        interpolate(out, taps, fraction, played);
    }
    mono_3d(out);
    finish_source(out, controls);
    const u64 at = looping ? static_cast<u64>(sample_at(travelled)) : static_cast<u64>(start) + travelled;
    record[0x58 / 4] = (record[0x58 / 4] & 0xff000000) | (static_cast<u32>(at) & 0xffffff);
    record[0x5c / 4] = (record[0x5c / 4] & 0xff000000) | end;
    state.phase = static_cast<u16>(walk);
    state.past = past;
    out.played = played;
    out.audible = played != 0;
    return true;
}

// A 3D voice with an HRTF entry has the 3D filters; one without (FFFFh) filters as a 2D voice, with
// no I3DL2: mode 3 ran DLS2 from FCA then the ParaEQ from FCB on routes 4-7 alike, mode 2 the
// ParaEQ from FCB, mode 1 DLS2 alone.
// Each filter's frequency coefficient is the hardware's sixteen-bit fraction, at most FFFFh: FC0 0
// (f = 1) passed 3FFF80h and C0h for an impulse of 400000h. The F envelope, by ENV1's signed FC
// scale, and the A LFO move both filters' frequencies, 256 units (a sixteenth of an octave) a step
// at full. The coefficient moves from the last frame's to this frame's across the frame, a
// straight line in f.
void finish_source(voice_frame &out, const voice_controls &controls) {
    auto &record = out.record;
    auto &state = out.state;
    const u32 channels = out.channels;
    // Filter mode: 0 bypass, 1 DLS2, 2 ParaEQ, 3 DLS2 and ParaEQ (a stereo voice bypasses mode 3).
    // A 3D voice's modes add the I3DL2 filter instead: 1 DLS2 and I3DL2, 2 ParaEQ and I3DL2, 3 I3DL2
    // alone.
    const u32 mode = (record[0x18 / 4] >> 16) & 3;
    const bool spatial = out.three_d && static_cast<u16>(record[0x1c / 4]) != 0xffff;
    const f64 bend = static_cast<f64>(static_cast<i8>(record[4] >> 24)) * 256.0 * controls.ef + static_cast<f64>(controls.lfo.cutoff);
    const auto coefficient = [&](u32 word) { return static_cast<f32>(std::min(65535.0, static_cast<f64>(exponential(static_cast<f64>(static_cast<i16>(word)) + bend))) / 65536.0); };
    // The I3DL2 filter: two one-pole low-passes, y = (1 - a) x + a y', on the voice after its DLS2
    // filter, the direct path's coefficient in FCB 15:0 and the room path's in FCB 31:16, sixteenths of
    // a sixteen-bit fraction. Xbox DirectSound sets each so the path's power gain at the listener's HF
    // reference f (5 kHz by default) is g = 10^(L/1000), L the path's HF level in millibels (DirectHF,
    // or RoomHF, with the obstruction's and occlusion's HF beyond their LF parts): with c =
    // cos(2 pi f / 48000), a = (1 - g c - sqrt(2 g (1 - c) - g^2 (1 - c^2))) / (1 - g), FFFFh at 1 and
    // 0 for no filter (Halo's DSOUND section, the routine that fills the voice's FCB from its I3DL2
    // source parameters). The direct path feeds the voice's routes 0-3 (its HRTF submixes), the room
    // path its other routes (its sends). On a console (the APU probe, v6 and v7) each path is this
    // one-pole with a the half's sixteen-bit fraction exactly (2000h gave 0.875 0.125^n, C000h
    // 0.25 0.75^n), and the paths split by route: FCB 15:0 filters routes 0-4 and 6 (route 4 is
    // DirectSound's I3DL2 send, bin 10), FCB 31:16 routes 5 and 7, in modes 1, 2 and 3 alike.
    out.i3dl2 = spatial && mode != 0;
    if (out.i3dl2) {
        const u32 fcb = record[0x78 / 4];
        out.i3dl2_a = {static_cast<f32>(fcb & 0xffff) / 65536.0f, static_cast<f32>(fcb >> 16) / 65536.0f};
    }
    // The ParaEQ, mode 2, and mode 3 after the DLS2 filter on a mono 2D voice: a peaking filter, the
    // same state-variable filter as the DLS2 one with y = x + G q band. Its word's 15:0 is the
    // frequency in the DLS2 log form, f = 2^(FC/4096), 31:16 its signed gain G in 8192ths (0 flat, -4
    // to +4), MISC 20:18 its Q as q = 2^-Q (DirectSound's dwQCoefficient). The word is FCB for a mono
    // 2D voice, FCA for a 3D voice, whose FCB is the I3DL2's, and for a stereo voice FCA for channel
    // 0 and FCB for channel 1, as the DLS2 filter's.
    const bool peq = spatial ? mode == 2 && channels == 1 : mode == 2 || (mode == 3 && channels == 1);
    if (peq) {
        const u32 q_field = (record[0x18 / 4] >> 18) & 7;
        const f32 q = std::ldexp(1.0f, -static_cast<i32>(q_field));
        out.peq = true;
        for (u32 ch = 0; ch < channels; ++ch) {
            const u32 word = record[(spatial ? 0x74 : channels == 2 ? 0x74 + ch * 4 : 0x78) / 4];
            out.peq_f[ch] = coefficient(word);
            out.peq_f_from[ch] = state.peq_set ? state.peq_f[ch] : out.peq_f[ch];
            state.peq_f[ch] = out.peq_f[ch];
            out.peq_q[ch] = q;
            out.peq_g[ch] = static_cast<f32>(static_cast<i16>(word >> 16)) / 8192.0f * q;
        }
    }
    state.peq_set = peq;
    const bool dls2 = spatial ? mode == 1 : mode == 1 || (mode == 3 && channels == 1);
    if (dls2) {
        // The DLS2 low-pass, a two-pole state-variable filter. FCx holds the filter's frequency
        // coefficient in the pitch register's log form, f = 2^(FC0/4096) = 2 sin(pi*fc/48000), so 0
        // is DLS2's 8 kHz ceiling, and its damping in FC1, q = FC1/32768, to 0; FC1 0 oscillated on a
        // console. Its gain below the cutoff stays 1 whatever the resonance, with no gain
        // compensation. FC1 above 8000h is q = FC1/32768 too, up to FFFFh (q = 2), where the filter is
        // stable at f = 1/4 and 1/2. At f = 1 (FC0 0) it is not, and a console's FC1 A000h, C000h and
        // FFFFh each damp as 8001h does. The filter stage stops q at 3 - 2f (FC1 + 65536 f at most
        // 18000h) each sample.
        out.filtered = true;
        for (u32 ch = 0; ch < channels; ++ch) {
            const u32 coefficients = record[(0x74 + ch * 4) / 4];
            out.f[ch] = coefficient(coefficients);
            out.f_from[ch] = state.dls2_set ? state.dls2_f[ch] : out.f[ch];
            state.dls2_f[ch] = out.f[ch];
            out.q[ch] = static_cast<f32>(coefficients >> 16) / 32768.0f;
        }
    }
    state.dls2_set = dls2;
}

// A route's gain from its attenuation in 64ths of a decibel, in 16384ths: straight lines between
// the whole decibels, rounded down, through a table of twelve-bit entries round(4095 10^(-k/20))
// (4095, 3650, 3253, ...; 410 at 20 dB, 103 at 32, 41 at 40, 16 at 48), below 48 dB a straight line
// to nothing at 63 dB (F00h gave 12/16384, F80h 4, FB0h 1, FBFh 0). Attenuation 0 is unity.
u32 attenuation_gain(i32 attenuation) {
    static const std::array<u32, 65> nodes = [] {
        std::array<u32, 65> table{};
        for (u32 k = 0; k <= 48; ++k) table[k] = static_cast<u32>(std::floor(4095.0 * std::pow(10.0, -static_cast<f64>(k) / 20.0) + 0.5));
        for (u32 k = 49; k < 63; ++k) table[k] = table[48] * (63 - k) / 15;
        return table;
    }();
    if (attenuation <= 0) return 16384;
    if (attenuation >= 63 * 64) return 0;
    const u32 k = static_cast<u32>(attenuation) >> 6, f = static_cast<u32>(attenuation) & 63;
    return (256 * nodes[k] - 4 * (nodes[k] - nodes[k + 1]) * f) >> 6;
}

// Each step takes the high-pass from the input first, then the band, then the low-pass, so a
// sample is heard in its own step: a console's response to an impulse starts at the impulse. Each
// of the three rounds to a sixteenth of the 24-bit sample, halves up, as does the ParaEQ's output.
struct filter_lane { f32 *samples; f32 *low, *band; f32 f_from, f, q, band_gain; bool peaking; };
void run_filters(std::span<filter_lane> lanes) {
    static const std::array<f32, 32> along = [] {
        std::array<f32, 32> a{};
        for (u32 n = 0; n < 32; ++n) a[n] = static_cast<f32>(n) / 32.0f;
        return a;
    }();
    const auto round16 = [](f32x4 v) { return floor4(v * 0.0625f + 0.5f) * 16.0f; };
    for (size_t at = 0; at < lanes.size(); at += 8) {
        const size_t width = std::min<size_t>(8, lanes.size() - at);
        alignas(16) std::array<std::array<f32, 8>, 32> x;
        alignas(16) std::array<f32, 8> f_from{}, f_to{}, q{}, low{}, band{}, keep_low{}, keep_x{}, band_gain{};
        if (width < 8) for (auto &step : x) std::fill(step.begin() + width, step.end(), 0.0f);
        for (size_t lane = 0; lane < width; ++lane) {
            const auto &lane_state = lanes[at + lane];
            f_from[lane] = lane_state.f_from;
            f_to[lane] = lane_state.f;
            q[lane] = lane_state.q;
            low[lane] = *lane_state.low;
            band[lane] = *lane_state.band;
            keep_low[lane] = lane_state.peaking ? 0.0f : 1.0f;
            keep_x[lane] = lane_state.peaking ? 1.0f : 0.0f;
            band_gain[lane] = lane_state.peaking ? lane_state.band_gain : 0.0f;
            for (u32 n = 0; n < 32; ++n) x[n][lane] = lane_state.samples[n];
        }
        const auto load = [](const f32 *p) { return *reinterpret_cast<const f32x4 *>(p); };
        const f32x4 fa0 = load(&f_from[0]), fa1 = load(&f_from[4]), fd0 = load(&f_to[0]) - fa0, fd1 = load(&f_to[4]) - fa1;
        const f32x4 q0 = load(&q[0]), q1 = load(&q[4]);
        const f32x4 kl0 = load(&keep_low[0]), kl1 = load(&keep_low[4]), kx0 = load(&keep_x[0]), kx1 = load(&keep_x[4]);
        const f32x4 g0 = load(&band_gain[0]), g1 = load(&band_gain[4]);
        f32x4 low0 = load(&low[0]), low1 = load(&low[4]), band0 = load(&band[0]), band1 = load(&band[4]);
        for (u32 n = 0; n < 32; ++n) {
            const f32x4 in0 = load(&x[n][0]), in1 = load(&x[n][4]);
            const f32x4 f0 = fa0 + fd0 * along[n], f1 = fa1 + fd1 * along[n];
            const f32x4 d0 = min4(q0, 3.0f - 2.0f * f0), d1 = min4(q1, 3.0f - 2.0f * f1);
            const f32x4 high0 = round16(in0 - low0 - d0 * band0), high1 = round16(in1 - low1 - d1 * band1);
            band0 = round16(band0 + f0 * high0);
            band1 = round16(band1 + f1 * high1);
            low0 = round16(low0 + f0 * band0);
            low1 = round16(low1 + f1 * band1);
            *reinterpret_cast<f32x4 *>(&x[n][0]) = kl0 * low0 + kx0 * round16(in0 + g0 * band0);
            *reinterpret_cast<f32x4 *>(&x[n][4]) = kl1 * low1 + kx1 * round16(in1 + g1 * band1);
        }
        *reinterpret_cast<f32x4 *>(&low[0]) = low0;
        *reinterpret_cast<f32x4 *>(&low[4]) = low1;
        *reinterpret_cast<f32x4 *>(&band[0]) = band0;
        *reinterpret_cast<f32x4 *>(&band[4]) = band1;
        for (size_t lane = 0; lane < width; ++lane) {
            const auto &lane_state = lanes[at + lane];
            *lane_state.low = low[lane];
            *lane_state.band = band[lane];
            for (u32 n = 0; n < 32; ++n) lane_state.samples[n] = x[n][lane];
        }
    }
}

f32 round16(f32 v) { return floor1(v * 0.0625f + 0.5f) * 16.0f; }
}

// The HRTF filter of a 3D voice. Each ear convolves the voice with its 31 taps, and the far ear
// hears it later by the interaural delay. The entry is the sixteen words SET_HRIR and SET_HRIR_X
// wrote: word n holds left and right taps 2n and 2n+1 (15 words), the last tap 30 of each ear and
// the delay, a signed 6.9 count of samples. A fractional delay interpolates between its two
// samples. Tap n lands n samples late, routes 0 and 1 hear the left ear, the entry's first byte of
// each pair, 2 and 3 the right, and a positive delay holds the LEFT ear back: +3.0 delays route 0
// three samples; +2.5 splits it half and half across samples 2 and 3. A voice moved to another
// entry, or an entry rewritten, moves its taps from the last frame's to the new ones across the
// frame, a 32nd of the way a sample.
void hrtf(voice_frame &frame, const std::array<u8, 64> &entry) {
    // A tap is sign and magnitude (bit 7 the sign), its size a small float: three bits of exponent e
    // and four of mantissa m, (16 + m) 2^(e-1) / 2048, or m / 2048 when e is 0, from 1/2048 to 31/32.
    // Measured with DC through single taps: 01h gave 1/2048, 20h 1/64, 40h 1/16, 7Fh 31/32, and 81h
    // and C0h the negatives of 01h and 40h.
    const auto size = [](u8 tap) {
        const u32 e = (tap >> 4) & 7, m = tap & 15;
        const f32 value = static_cast<f32>(e ? (16 + m) << (e - 1) : m) / 2048.0f;
        return tap & 0x80 ? -value : value;
    };
    std::array<std::array<f32, 31>, 2> taps;
    for (u32 word = 0; word < 16; ++word) for (u32 half = 0; half < (word < 15 ? 2u : 1u); ++half)
        for (u32 ear = 0; ear < 2; ++ear) taps[ear][word * 2 + half] = size(entry[word * 4 + half * 2 + ear]);
    const f32 delay = static_cast<f32>(static_cast<i16>(static_cast<u16>(entry[62] | (entry[63] << 8)))) / 512.0f;
    auto &state = frame.state;
    const bool moving = state.hrtf_set && (state.hrtf_taps != taps || state.hrtf_delay != delay);
    const auto from = state.hrtf_taps;
    const f32 from_delay = state.hrtf_delay;
    auto &history = state.hrtf_history;
    constexpr u32 kept = std::tuple_size<decltype(voice_state::hrtf_history)>::value;
    std::array<f32, kept + 32> line;
    std::copy(history.begin(), history.end(), line.begin());
    std::copy(frame.samples[0].begin(), frame.samples[0].end(), line.begin() + kept);
    for (u32 ear = 0; ear < 2; ++ear) {
        if (!moving) {
            const f32 lag = std::max(0.0f, ear ? -delay : delay);
            const u32 whole = static_cast<u32>(lag);
            const f32 part = lag - static_cast<f32>(whole);
            const u32 low = kept - 30 - whole;
            alignas(16) std::array<f32, 62> delayed;
            for (u32 i = 0; i < 62; ++i) {
                const u32 at = low + i;
                delayed[i] = line[at] + (line[at - 1] - line[at]) * part;
            }
            for (u32 n = 0; n < 32; n += 4) {
                f32x4 sum = 0.0f;
                for (u32 tap = 0; tap < 31; ++tap) {
                    f32x4 at;
                    std::memcpy(&at, &delayed[n + 30 - tap], sizeof at);
                    sum += taps[ear][tap] * at;
                }
                *reinterpret_cast<f32x4 *>(&frame.ears[ear][n]) = sum;
            }
            continue;
        }
        for (u32 n = 0; n < 32; ++n) {
            const f32 w = moving ? static_cast<f32>(n) / 32.0f : 1.0f;
            const f32 d = moving ? from_delay + (delay - from_delay) * w : delay;
            const f32 lag = std::max(0.0f, ear ? -d : d);
            const u32 whole = static_cast<u32>(lag);
            const f32 part = lag - static_cast<f32>(whole);
            f32 sum = 0;
            for (u32 tap = 0; tap < 31; ++tap) {
                const u32 at = kept + n - tap - whole;
                const f32 t = moving ? from[ear][tap] + (taps[ear][tap] - from[ear][tap]) * w : taps[ear][tap];
                sum += t * (line[at] + (line[at - 1] - line[at]) * part);
            }
            frame.ears[ear][n] = sum;
        }
    }
    state.hrtf_taps = taps;
    state.hrtf_delay = delay;
    state.hrtf_set = true;
    std::copy(line.end() - kept, line.end(), history.begin());
    frame.spatial = true;
}

// A multipass voice (CFG_FMT bit 21) reads no memory: its source is a mix bin (CFG_FMT 20:16, the
// field a memory voice's samples per block occupy) as the voices rendered before it left that bin
// this frame, a sample per output sample. CLEAR_MIX (bit 26) empties the bin once read, so the
// submix reaches the output only through the voice. Its envelopes, filter and routes are a memory
// voice's, and one of the first 64 voices is a 3D voice as a memory voice there is, though the
// multipass list holds it: DirectSound's 3D submix names an HRTF entry and sets a 3D voice's
// filter, mode 3 with FCA 0 and the I3DL2's words in FCB. Filtered as a 2D voice, that mode 3 is
// DLS2 from FCA 0 (f = 1, q = 0), an undamped fs/6 oscillator.
bool prepare_multipass(const voice_job &job, voice_frame &out, const std::array<i64, 1024> &mix) {
    out.record = job.record;
    out.state = *job.state;
    out.ended = false;
    out.audible = false;
    out.filtered = false;
    out.peq = false;
    out.three_d = job.three_d;
    out.spatial = false;
    out.i3dl2 = false;
    auto &record = out.record;
    const u32 fmt = record[1];
    if (fmt & 0x08000000) {
        report_unmodelled("Xbox APU", "stereo multipass voice (silent)");
        return false;
    }
    out.channels = 1;
    if (((record[0x54 / 4] >> 28) & 0xf) == 7) {
        set(record, 0x54, 21, 1, 0);
        out.ended = true;
        return true;
    }
    const voice_controls controls = step_controls(record, out.state);
    out.amplitude = controls.ea;
    out.lfo_attenuation = controls.lfo.attenuation;
    // The voice-format headroom (13:15) scales the bin up 2^headroom, undoing the bin headroom its
    // voices mixed in with. A memory voice's is ignored.
    const u32 bin = (fmt >> 16) & 31;
    const f32 scale = static_cast<f32>(1u << ((fmt >> 13) & 7));
    for (u32 n = 0; n < 32; ++n) out.samples[0][n] = static_cast<f32>(std::clamp(mix[bin * 32 + n], static_cast<i64>(-0x800000), static_cast<i64>(0x7fffff))) * scale;
    finish_source(out, controls);
    out.played = 32;
    out.audible = true;
    return true;
}

bool render_frame(std::span<voice_job> jobs, std::array<i64, 1024> &mix, const std::array<u8, 32> &headroom,
                  void *context, sample_reader read, size_t &failed, sample_reader physical, u32 ssl_table,
                  const three_d_setup *three_d, page_map map) {

    thread_local std::vector<voice_frame> frames;
    thread_local std::vector<filter_lane> lanes;
    if (frames.size() < jobs.size()) frames.resize(jobs.size());
    lanes.clear();
    thread_local std::vector<u8> done;
    done.assign(jobs.size(), 0);
    for (size_t n = 0; n < jobs.size(); ++n) {
        const bool stream = (jobs[n].record[1] >> 24) & 1, multipass = (jobs[n].record[1] >> 21) & 1;
#ifdef EMUSYNE_AUDIO_CAPTURE
        frames[n].starved = false;
#endif
        if ((jobs[n].three_d && !three_d) ||
            !(multipass      ? prepare_multipass(jobs[n], frames[n], mix)
              : stream ? prepare_stream(jobs[n], frames[n], context, physical, map, ssl_table, done[n])
              : prepare(jobs[n], frames[n], context, read))) {
            failed = n;
            return false;
        }
    }
    for (size_t n = 0; n < jobs.size(); ++n) {
        auto &frame = frames[n];
        if (!frame.filtered || !frame.audible) continue;
        for (u32 ch = 0; ch < frame.channels; ++ch)
            lanes.push_back({frame.samples[ch].data(), &frame.state.low[ch], &frame.state.band[ch], frame.f_from[ch], frame.f[ch], frame.q[ch], 0.0f, false});
    }
    run_filters(lanes);
    // The ParaEQ, after the DLS2 filter where a voice has both.
    lanes.clear();
    for (size_t n = 0; n < jobs.size(); ++n) {
        auto &frame = frames[n];
        if (!frame.peq || !frame.audible) continue;
        for (u32 ch = 0; ch < frame.channels; ++ch)
            lanes.push_back({frame.samples[ch].data(), &frame.state.peq_low[ch], &frame.state.peq_band[ch],
                             frame.peq_f_from[ch], frame.peq_f[ch], frame.peq_q[ch], frame.peq_g[ch], true});
    }
    run_filters(lanes);
    // The I3DL2 filter of a 3D voice: each path keeps its output to a sixteenth, halves up, as the
    // other filters: an impulse through a = 8000h on a console came out 200010h, 100010h, ... and
    // settled at 10h for good.
    for (size_t n = 0; n < jobs.size(); ++n) {
        auto &frame = frames[n];
        if (!frame.i3dl2) continue;
        if (!frame.audible) {
            frame.state.i3dl2 = {};
            continue;
        }
        const f32 a_direct = frame.i3dl2_a[0], a_room = frame.i3dl2_a[1];
        for (u32 ch = 0; ch < frame.channels; ++ch) {
            f32 direct = frame.state.i3dl2[ch][0], room = frame.state.i3dl2[ch][1];
            for (u32 k = 0; k < 32; ++k) {
                const f32 x = frame.samples[ch][k];
                room = round16(x + (room - x) * a_room);
                direct = round16(x + (direct - x) * a_direct);
                frame.room[ch][k] = room;
                frame.samples[ch][k] = direct;
            }
            frame.state.i3dl2[ch] = {direct, room};
        }
    }
    // A 3D voice naming an HRTF entry: the entry is read from the table each frame.
    for (size_t n = 0; n < jobs.size(); ++n) {
        auto &frame = frames[n];
        const u16 entry = static_cast<u16>(frame.record[0x1c / 4]);
        if (!frame.three_d || entry == 0xffff) continue;
        if (!frame.audible) {
            frame.state.hrtf_history = {};
            continue;
        }
        std::array<u8, 64> raw{};
        if (!three_d->hrtf_table || !physical ||
            !physical(context, static_cast<u64>(three_d->hrtf_table) + static_cast<u64>(entry) * 64, raw.data(), 64)) {
            failed = n;
            return false;
        }
        hrtf(frame, raw);
    }
    // A voice that ended inside the frame contributes only the samples it played; its filter's
    // ringing past that point is not heard.
    for (size_t n = 0; n < jobs.size(); ++n) {
        auto &frame = frames[n];
        if (frame.audible && frame.played < 32) {
            for (u32 ch = 0; ch < frame.channels; ++ch) std::fill(frame.samples[ch].begin() + frame.played, frame.samples[ch].end(), 0.0f);
            if (frame.spatial) for (auto &ear : frame.ears) std::fill(ear.begin() + frame.played, ear.end(), 0.0f);
        }
    }
    // Routes 0-5 take their bins from VBIN and their attenuations from the TAR_VOL words' twelve-bit
    // fields; routes 6-7 take their bins from FMT and their attenuations from three nibbles. A 3D
    // voice's routes 0-3 go to the HRTF submixes instead, hearing its left ear (routes 0, 1) and
    // right ear (2, 3) when it has them; its other routes hear the voice itself. DirectSound's 3D
    // mix bins name the submixes in that order: crosstalk front left, back left, front right, back
    // right, 6 8 7 9; a 3D voice in front sends to routes 0 and 2.
    // A route's gain, in 16384ths, is its attenuation's, with the amplitude LFO's, times the
    // envelope's level in 2048ths, rounded down, less the bin's headroom. It moves across the frame a
    // sample at a time, from where the last frame ended toward this frame's, each sample's rounded
    // down. A voice's first audible frame fades in from silence; a route turned off fades out across
    // the frame.
    for (const auto &job : jobs) {
        const u32 fmt = job.record[1];
        if (((fmt >> 21) & 1) && ((fmt >> 26) & 1)) std::fill_n(mix.begin() + ((fmt >> 16) & 31) * 32, 32, static_cast<i64>(0));
    }
    static const std::array<f32x4, 8> ramp = [] {
        std::array<f32x4, 8> r{};
        for (u32 k = 0; k < 32; ++k) r[k / 4][k % 4] = static_cast<f32>(k) / 32.0f;
        return r;
    }();
    alignas(16) std::array<f32, 1024> bins;
    std::bitset<32> touched;
    for (size_t n = 0; n < jobs.size(); ++n) {
        auto &frame = frames[n];
        if (!frame.audible) {
            frame.state.route_gain = {};
            frame.state.gains = false;
            continue;
        }
        const auto &record = frame.record;
        // FFFh turns a route off whatever the amplitude LFO does. The LFO's part is whole units.
        const i32 lfo = static_cast<i32>(std::floor(frame.lfo_attenuation));
        const u64 level = static_cast<u64>(std::lround(frame.amplitude * 2048.0));
        for (u32 route = 0; route < 8; ++route) {
            const bool submix = frame.three_d && route < 4;
            const u32 bin = submix ? three_d->submixes[route] & 31u :
                route < 6 ? (record[0] >> ((route / 3) * 16 + (route % 3) * 5)) & 31 : (record[1] >> ((route - 6) * 5)) & 31;
            u32 attenuation;
            if (route < 6) attenuation = (record[24 + route / 2] >> (route % 2 ? 20 : 4)) & 0xfff;
            else {
                attenuation = 0;
                for (u32 k = 0; k < 3; ++k) attenuation |= ((record[24 + k] >> ((route - 6) * 16)) & 15) << (k * 4);
            }
            // A bin's headroom attenuates whatever reaches it. The HRTF headroom (SET_HRTF_HEADROOM)
            // does not, and the voice-format headroom field changed nothing in 2D voices. A 3D voice
            // without an HRTF entry (FFFFh) is silent on its submix routes.
            if (submix && !frame.spatial) {
                frame.state.route_gain[route] = 0.0f;
                continue;
            }
            const u32 shift = headroom[bin];
            const f32 to = attenuation == 0xfff ? 0.0f : static_cast<f32>((static_cast<u64>(attenuation_gain(static_cast<i32>(attenuation) + lfo)) * level) >> 11);
            const f32 from = frame.state.gains ? frame.state.route_gain[route] : 0.0f;
            frame.state.route_gain[route] = to;
            if (from == 0.0f && to == 0.0f) continue;
            const f32 scale = 1.0f / (16384.0f * static_cast<f32>(1u << shift));
            const f32 *source = submix && frame.spatial ? frame.ears[route / 2].data() :
                                frame.i3dl2 && (route == 5 || route == 7) ? frame.room[route % frame.channels].data() :
                                frame.samples[route % frame.channels].data();
            f32 *target = &bins[bin * 32];
            const bool first = !touched[bin];
            touched.set(bin);
            for (u32 k = 0; k < 32; k += 4) {
                const f32x4 gain = floor4(from + (to - from) * ramp[k / 4]);
                const f32x4 value = *reinterpret_cast<const f32x4 *>(source + k) * (gain * scale);
                if (first) *reinterpret_cast<f32x4 *>(target + k) = value;
                else *reinterpret_cast<f32x4 *>(target + k) += value;
            }
        }
        frame.state.gains = true;
    }
    // Rounding halves up, as the filters do: a console's HRTF output of -3297702.5 was -3297702.
    typedef i32 i32x4 __attribute__((ext_vector_type(4)));
    for (u32 bin = 0; bin < 32; ++bin) if (touched[bin])
        for (u32 k = 0; k < 32; k += 4) {
            const i32x4 rounded = __builtin_convertvector(floor4(*reinterpret_cast<const f32x4 *>(&bins[bin * 32 + k]) + 0.5f), i32x4);
            for (u32 lane = 0; lane < 4; ++lane) mix[bin * 32 + k + lane] += rounded[lane];
        }
    for (size_t n = 0; n < jobs.size(); ++n) {
        jobs[n].record = frames[n].record;
        *jobs[n].state = frames[n].state;
        jobs[n].ended = frames[n].ended;
        jobs[n].ssl_done = done[n];
#ifdef EMUSYNE_AUDIO_CAPTURE
        jobs[n].starved = frames[n].starved;
        jobs[n].played = static_cast<u8>(frames[n].played);
#endif
    }
    return true;
}

bool render_pcm(std::array<u32, 32> &record, std::array<i64, 1024> &mix,
                const std::array<u8, 32> &headroom, voice_state &state, bool &ended, void *context,
                sample_reader read) {
    voice_job job{record, &state, false};
    size_t failed = 0;
    if (!render_frame(std::span<voice_job>(&job, 1), mix, headroom, context, read, failed)) return false;
    record = job.record;
    ended = job.ended;
    return true;
}
}
