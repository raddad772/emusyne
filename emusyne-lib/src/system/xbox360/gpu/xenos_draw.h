#pragma once
#include <algorithm>
#include <functional>
#include <queue>
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <deque>
#include <iterator>
#include <memory>
#include <span>
#include <list>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include <utility>
#include <vector>

#include "helpers/int.h"
#include "xenos_resolve_texel.h"
#include "xenos_texture.h"
#include "xenos_ucode.h"

// Draw capture for the renderer (XENOS_GPU_PLAN.md, "The renderer"), as NV2X's render commands: the
// command processor records each draw and resolve with the state it uses and the guest memory it
// reads, and hands them to the host renderer (emusyne-vulkan, xenos_host_renderer_vk.*) through
// function-pointer slots. emusyne-lib knows nothing of Vulkan.
//
// What the capture does not model yet stops the machine at the draw that uses it (capture's `why`).
#include <atomic>
namespace XBOX360::XENOS {
extern std::atomic<bool> texture_census_now;
// XBOX360_STORE_CHECK=1 (a debugging aid): every device transfer into RAM (the disk's DMA) noted with
// a tick, and every store the renderer makes into RAM (a read-back resolve's retirement, a kept
// resolve's release) checked against them: one landing on bytes a transfer wrote after its resolve
// was recorded overwrites newer data. A read-back resolve's store is also checked against the CPU's writes: the
// bytes it changes that RAM no longer holds as when the resolve was recorded. store_check_tick: the tick now (0 when
// off).
u64 store_check_tick();
void note_device_write(u32 begin, u32 end);
void check_renderer_store(u32 begin, u32 end, u64 recorded, const char *what);
extern u32 census_at;
extern std::vector<std::string> census_tokens;
extern std::set<u32> census_dests;

// A shader as IM_LOAD left it: its words, and its parse (or why it cannot be).
struct shader {
    bool pixel{};
    std::vector<u32> words;
    UCODE::program program;
    UCODE::open_layout layout; // a vertex program's: what it is but for its vertices' layout, and that layout as a table
    bool parsed{};
    char refused[240]{};
    // The texture slots its fetches sample (query 0, a result from the image): a bit each.
    u32 fetch_slots{};
    u32 fetch_parts{}; // the parts of the fetch constants its fetches read (command_registers::take_fetch)
    u32 filter_slots{}; // those with a filter of the shader's own (UCODE::program::slot_filters)
    // Whether it may discard a pixel (a kill among its instructions).
    bool kills{};
    // The float constants it reads of its 256: those before this one (all where it indexes them by a register).
    u32 constants{};
    // The constants it reads, a bit each (all where it indexes them by a register), and those as runs (first, count): a
    // draw captures and hands on only these (in Red Dead Redemption's town a draw's shaders read ~14 of the ~228 below
    // their highest, in ~5 runs; copying all of them twice, the command processor's and the renderer's, had been ~7%
    // of each thread).
    std::array<u64, 4> constants_read{};
    std::vector<std::pair<u16, u16>> constant_runs;
    // The words of those it reads by name, as they lie in its runs (render_command::take_constants), each once: not what a
    // register indexes, nor a component no instruction takes, which may hold anything.
    std::vector<u16> constant_words;
    // The steps (by their place in the program) that fetch vertices, fetch textures, and export a colour: the capture asks for
    // each at every draw, and a shader has a few of them among tens of steps.
    std::vector<u16> vertex_steps, texture_steps, colour_steps;
    // What a capture reads of each, together: a step is a few lines of 64 bytes, and tens of them were read for every draw.
    struct vertex_read {
        i32 guard;
        u32 offset, stride, format;
        u32 slot;
    };
    struct texture_read {
        i32 guard;
        u8 slot, dimension, query;
    };
    struct colour_write {
        i32 guard;
        u32 target;
    };
    std::vector<vertex_read> vertex_reads;
    std::vector<texture_read> texture_reads;
    std::vector<colour_write> colour_writes;
    // The guards the boolean constants meet (UCODE::guards_met), and the last ones asked for (the command processor's thread's
    // alone, or a replay's).
    [[nodiscard]] u64 met(const u32 *booleans) const {
        if (program.guards.empty()) return 0;
        if (!met_known || std::memcmp(met_for.data(), booleans, sizeof met_for)) {
            std::memcpy(met_for.data(), booleans, sizeof met_for);
            last_met = UCODE::guards_met(program, std::span<const u32, UCODE::BOOL_COUNT>(met_for));
            met_known = true;
        }
        return last_met;
    }
    static bool runs(i32 guard, u64 met) { return guard < 0 || ((met >> guard) & 1); }
    mutable std::array<u32, UCODE::BOOL_COUNT> met_for{};
    mutable u64 last_met{};
    mutable bool met_known{};
    // fetch_indices' last answer (a kind a vertex_reads entry), and the guards met it was for (the command processor's
    // thread's alone).
    mutable u64 fetch_index_met{};
    mutable bool fetch_index_known{};
    mutable std::vector<struct fetch_index> fetch_index;
    mutable std::vector<struct index_term> index_terms; // (BY_TERM's)
    u64 hash{};
};
// How a vertex fetch's index is known, for the part of its buffer a draw can reach.
//  - BY_VERTEX: the vertex's own (r0.x as the vertex shader starts, nothing written to it before the fetch): the draw's
//    index range.
//  - BY_FLAG: a comparison's result (seq, sgt, sge or sne, vector or scalar: 0.0 or 1.0), so elements 0 and 1. Far Cry 3
//    reads each object's record so, by an index its compiler made as sgt(-|x|, 0), from wherever in a 128 KB buffer of
//    such records the fetch constant points. Taken whole, every draw copied what was left of that buffer, and the
//    records written since made each copy a new one: 650 MB a second, 276 of the 442 ms a second its recording took.
//    A component a fetch does not have (0, 0, 0 and 1), a ZERO or ONE of its swizzle, and one of an unsigned normalised
//    whole-number format (0 to 1) are flags as well.
//  - BY_FETCHED: a component of an earlier fetch that was itself by the vertex's own index, of a whole-number format read
//    as integers (8:8:8:8, 16:16, 16:16:16:16, 32 to 32:32:32:32): the least and greatest of that component over the
//    draw's vertices (fetched_extent). Far Cry 3 draws several objects in one batch, each vertex carrying its object's
//    number beside its position (the fourth 16-bit word), and reads that object's record by it.
//  - BY_SCALED: the vertex's own index times a float constant of the shader's (a vector mul of r0.x, still the index, and a
//    constant's component, neither negated nor absolute, the constant not addressed by a0 or aL): between the products of
//    the draw's least and greatest index with the constant's value as the draw has it, one element more either way for
//    the product's and the fetch's rounding. Fable II draws its particles as quads, four corners to a record
//    (mul r0.yz, r0.xxxx, c255.xxyy, then three fetches by r0.y), each draw's fetch constant pointing at its records in
//    a 512 KB buffer with what is left of the buffer as its size: 40 records wanted, up to 512 KB copied, 80 times a
//    picture (623 MB a second in its first scene).
//  - BY_TERM: other arithmetic on the vertex's own index, comparisons and float constants (index_term): between the bounds
//    index_ranges works out for the draw. Saints Row: Gat out of Hell (and IV) draws many of a mesh at once: the instance is
//    trunc((index + 0.5) * (1 / vertices)), the vertex what is left of it (index - instance * vertices), and its instances'
//    records and the scene's particles lie in rings of 0.5 and 5 MB whose fetch constants reach to their ends. Taken whole,
//    a picture's thousand draws copied 1 GB, a third of the command processor's thread's 70 ms.
//  - BY_OTHER: not known (a value fetched as a float, a fetch in a loop, a constant by a0 or aL): the buffer whole.
enum : u8 { FETCH_BY_VERTEX, FETCH_BY_FLAG, FETCH_BY_FETCHED, FETCH_BY_OTHER, FETCH_BY_SCALED, FETCH_BY_TERM };
struct fetch_index {
    u8 kind{FETCH_BY_OTHER};
    u8 component{}; // BY_FETCHED: which of the earlier fetch's own components (0 x to 3 w); BY_SCALED: which of the constant's
    u16 from{};     // BY_FETCHED: that fetch's number among the program's vertex fetches; BY_SCALED: the constant's number; BY_TERM: its term
    bool operator==(const fetch_index &) const = default;
};
// A value a fetch's index is made of: the vertex's own index, a flag (0 to 1), a constant's component, or an operation on
// earlier terms.
struct index_term {
    enum class op : u8 { INDEX, FLAG, CONSTANT, ADD, MUL, MAD, MAX, MIN, FLOOR, TRUNC, EITHER } what{};
    struct operand {
        u8 at{}; // the term
        bool negate{}, absolute{};
        bool operator==(const operand &) const = default;
    };
    std::array<operand, 3> in{};
    bool clamp{};   // to 0..1
    u8 component{}; // CONSTANT's
    u16 constant{};
    bool operator==(const index_term &) const = default;
};
// A term's bounds over a draw's vertices, and the same about a line through them (value = slope * index + rest), which keeps
// what is left of a division (index - floor(index / n) * n) within n however many vertices the draw has.
struct index_span {
    double least{}, most{}, slope{}, rest_least{}, rest_most{};
    bool known{};
};
// The bounds of `terms` over the vertex indices lo to hi; `constants` a value a term (a CONSTANT's; not finite: not known).
void index_ranges(std::span<const index_term> terms, std::span<const float> constants, u32 lo, u32 hi, std::span<index_span> out);
constexpr size_t INDEX_TERMS = 48; // at most, a program
// Each vertex fetch step's index, in the program's order (one a step, those that do not run under `met` too: BY_OTHER).
// `terms`: BY_TERM's, those the fetches need alone; none is traced without it.
void fetch_indices(const UCODE::program &p, u64 met, std::vector<fetch_index> &kinds, std::vector<index_term> *terms = nullptr);
// The least and greatest of component `component` of a stream's elements lo to hi, as the vertex shader's fetch reads them
// (xenos_vertex_fetch.glsl: integers, x from the first word's low end; past the stream's `words`, 0): the stream at `ram`,
// its fetch constant's endian mode. False where the format is not one of BY_FETCHED's or the elements are too many.
bool fetched_extent(const u8 *ram, u64 ram_bytes, u32 words, u32 endian, u32 stride, u32 offset, u32 format, bool is_signed, u32 component, u32 lo, u32 hi,
                    i64 &least, i64 &most);

// The machine's: parsed once, kept and shared (xenos_draw.cpp). parse_shader: a parse of one's own,
// for a host thread (a shader pack's), whose blocks must not be freed in the VM.
std::shared_ptr<shader> load_shader(bool pixel, std::vector<u32> words);
// shader::hash of a program's words.
u64 shader_hash(bool pixel, std::span<const u32> words);
std::shared_ptr<shader> parse_shader(bool pixel, std::vector<u32> words);

// Context registers by dword index (Xenia's register names).
// The machine's bitmap of the RAM pages kept copies hold the newest bytes of (a bit a 4 KB page): a pending kept resolve
// stands only for the pages of its range still set there, the CPU having taken the others back.
void set_kept_bits(const std::atomic<u64> *bits);
// Whether the resolves captured next will be kept on the GPU (the command processor's keep_resolves, not paused): a
// resolve's capture may then leave its destination's old bytes to the renderer's copy (render_command::dest_left).
void resolves_will_be_kept(bool kept);
extern std::atomic<u64> textures_gathered; // decodes from the renderer's copies and RAM together (render_command::gathered)
// Whether a kept copy holds the newest bytes of any page of [begin, end).
bool any_page_kept(u64 begin, u64 end);

namespace CTX {
constexpr u32 RB_SURFACE_INFO = 0x2000, RB_COLOR_INFO = 0x2001, RB_DEPTH_INFO = 0x2002, RB_STENCILREFMASK = 0x210d, RB_STENCILREFMASK_BF = 0x210c,
              PA_SC_WINDOW_OFFSET = 0x2080,
              PA_SC_WINDOW_SCISSOR_TL = 0x2081, PA_SC_WINDOW_SCISSOR_BR = 0x2082, VGT_INDX_OFFSET = 0x2102,
              RB_COLOR_MASK = 0x2104, PA_CL_VPORT_XSCALE = 0x210f, SQ_PROGRAM_CNTL = 0x2180, RB_DEPTHCONTROL = 0x2200,
              RB_BLENDCONTROL0 = 0x2201, RB_COLORCONTROL = 0x2202, PA_CL_CLIP_CNTL = 0x2204, PA_SU_SC_MODE_CNTL = 0x2205,
              PA_SU_POLY_OFFSET_FRONT_SCALE = 0x2380, // then the front's offset, the back's scale and offset
              PA_CL_VTE_CNTL = 0x2206, RB_MODECONTROL = 0x2208, PA_SU_VTX_CNTL = 0x2302, RB_COPY_CONTROL = 0x2318,
              RB_COPY_DEST_BASE = 0x2319, RB_COPY_DEST_PITCH = 0x231a, RB_COPY_DEST_INFO = 0x231b, RB_DEPTH_CLEAR = 0x231d,
              RB_COLOR_CLEAR = 0x231e, RB_COLOR_CLEAR_LO = 0x231f, VGT_MULTI_PRIM_IB_RESET_INDX = 0x2103, RB_ALPHA_REF = 0x210e, RB_COLOR1_INFO = 0x2003,
              RB_BLENDCONTROL1 = 0x2209, SQ_CONTEXT_MISC = 0x2181, PA_SC_SCREEN_SCISSOR_TL = 0x200e, RB_BLEND_RED = 0x2105,
              VGT_OUTPUT_PATH_CNTL = 0x2284;
// Render target i's RB_COLOR_INFO (RB_COLOR1_INFO-RB_COLOR3_INFO from 1) and RB_BLENDCONTROL (RB_BLENDCONTROL1-3 at 0x2209).
constexpr u32 color_info(u32 i) { return i ? RB_COLOR1_INFO - 1 + i : RB_COLOR_INFO; }
constexpr u32 blend_control(u32 i) { return i ? RB_BLENDCONTROL1 - 1 + i : RB_BLENDCONTROL0; }
} // namespace CTX

// Guest memory a command reads, copied when it is recorded.
struct memory_copy {
    u32 address{};
    std::vector<u8> bytes;
};

// A command as the capture leaves it, in four parts, so that its next use clears no more than its last one set
// (render_command::reset): there are thousands a picture, of ~5 KB.
//
// By fetch slot, empty but at the slots marked used (vertex_slots, texture_slots), which are marked before anything is put there.
struct command_slots {
    template <size_t N>
    static constexpr std::array<i32, N> none_of() {
        std::array<i32, N> a{};
        a.fill(-1);
        return a;
    }
    // The draw's vertex buffers (an index into `memory`, -1 none).
    std::array<i32, 96> vertices = none_of<96>();
    // A vertex slot's words left out before its copy's first (the draw reaches only part of the
    // buffer): the renderer moves the slot's base back by them.
    std::array<u32, 96> vertex_skip{};
    // A vertex slot's kept buffer (texture_index's held_buffers; 0 none): an XXH3 hash of its bytes
    // and length. With no copy (vertices -1) the renderer has those bytes already; with one, it keeps
    // them under the key from this command on. Its copy's length in bytes, kept or not (screen_extent
    // reads a kept one's from RAM at the capture).
    std::array<u64, 96> vertex_keys{};
    std::array<u32, 96> vertex_bytes{};
    // The slots the draw's shaders fetch from, a bit each: the renderer looks at no others.
    std::array<u32, 3> vertex_slots{};
    // The texture slots its shaders fetch from; its textures (an index into `memory`, -1 none).
    u32 texture_slots{};
    std::array<i32, 32> textures = none_of<32>();
    // A texture's mip levels stored on their own (xenos_texture.h mip_levels), their bytes from the
    // mip address: its memory entry (-1 none: the base level alone).
    std::array<i32, 32> texture_mips = none_of<32>();
    // A texture's cache key (its layout and an XXH3 hash of its bytes, texture_index): with no copy
    // (textures -1) the renderer has it already.
    std::array<u64, 32> texture_keys{};
    // A texture read from a resolve not yet in RAM (pending_surface): its destination's address +
    // 1 (0 none). The renderer binds the picture it keeps of that resolve.
    std::array<u32, 32> texture_links{};
    // With a link: the texels the texture reads from the picture's origin (bits 0-13 its width, 14-27 its height; the
    // picture is the destination surface's whole size, so a smaller texture is cut from it) and bit 31 its bytes
    // read in the other order of 32 (8in32 against the resolve's none, or the reverse: the components reversed).
    std::array<u32, 32> texture_link_view{};
    // A texture whose bytes lie in a pending resolve's destination, which the renderer keeps a copy
    // of in GPU memory (gpu_memory): its address + 1 (0 none). Decoded there, not waited for.
    std::array<u32, 32> texture_pending{};
    // Where such a texture runs past the range its region's pending resolves span: its bytes copied
    // as any texture's (textures[slot]), and [texture_overlay_begin, _end) the addresses within it
    // whose bytes the renderer takes from its GPU copy instead (0, 0: all of them from the copy).
    std::array<u32, 32> texture_overlay_begin{}, texture_overlay_end{};
    // A texture gathered (its overlay its whole range): the parts of it whose newest bytes are the renderer's copies' of kept
    // resolves, however many copies hold them, in order and apart; textures[slot] has the rest, RAM's, one part after another.
    struct gathered_part {
        u32 slot, begin, end;
    };
    std::vector<gathered_part> gathered;
    void clear_slots() {
        for (u32 w = 0; w < 3; ++w)
            for (u32 left = std::exchange(vertex_slots[w], 0); left; left &= left - 1) {
                const u32 n = 32 * w + static_cast<u32>(std::countr_zero(left));
                vertices[n] = -1, vertex_skip[n] = 0, vertex_keys[n] = 0, vertex_bytes[n] = 0;
            }
        for (u32 left = std::exchange(texture_slots, 0); left; left &= left - 1) {
            const u32 n = static_cast<u32>(std::countr_zero(left));
            textures[n] = texture_mips[n] = -1, texture_keys[n] = 0;
            texture_links[n] = texture_link_view[n] = texture_pending[n] = texture_overlay_begin[n] = texture_overlay_end[n] = 0;
        }
        gathered.clear();
    }
};

// The capture's parts timed for XBOX360_GUEST_PROFILE's report: a build of one's own (the counter read some twenty times a draw
// was a thirtieth of the command processor's time).
inline constexpr bool CAPTURE_TIMES = false;

[[gnu::error("a register a command does not keep: command_registers::KEPT")]] void register_not_kept();
// The registers at the command, written whole by each capture that has any.
struct command_registers {
    // The registers at the command: of the context (0x2000-0x23FF) those anything reads of a command (KEPT: a draw's whole
    // context, 2 KB copied and read back from as many places, was a twentieth of the command processor's time), the float
    // constants (0x4000-0x47FF: the vertex shader's 0-255, the pixel shader's 256-511) and the fetch
    // constants (0x4800-0x48BF: 32 texture slots of six dwords, 96 vertex slots of two).
    static constexpr u32 CONTEXT_BASE = 0x2000, ALU_BASE = 0x4000, ALU_COUNT = 0x800,
                         FETCH_BASE = 0x4800, FETCH_COUNT = 0xc0;
    struct run {
        u32 first, count;
    };
    static constexpr std::array<run, 11> KEPT{{
        {CTX::RB_SURFACE_INFO, 6}, // to RB_COLOR3_INFO
        {CTX::PA_SC_SCREEN_SCISSOR_TL, 2},
        {CTX::PA_SC_WINDOW_OFFSET, 3},
        {CTX::VGT_INDX_OFFSET, 7}, // VGT_MULTI_PRIM_IB_RESET_INDX, RB_COLOR_MASK, RB_BLEND_RED to RB_BLEND_ALPHA
        {CTX::RB_STENCILREFMASK_BF, 9}, // RB_STENCILREFMASK, RB_ALPHA_REF, the viewport's six
        {CTX::SQ_PROGRAM_CNTL, 2},
        {CTX::RB_DEPTHCONTROL, 12}, // to RB_BLENDCONTROL3
        {CTX::VGT_OUTPUT_PATH_CNTL, 1},
        {CTX::PA_SU_VTX_CNTL, 1},
        {CTX::RB_COPY_CONTROL, 8}, // to RB_COLOR_CLEAR_LO
        {CTX::PA_SU_POLY_OFFSET_FRONT_SCALE, 4},
    }};
    static constexpr u32 KEPT_COUNT = [] {
        u32 n = 0;
        for (const run &r : KEPT) n += r.count;
        return n;
    }();
    static constexpr u8 NOT_KEPT = 0xff;
    // Where each register of the context is among those kept.
    static constexpr std::array<u8, 0x400> KEPT_AT = [] {
        std::array<u8, 0x400> at{};
        at.fill(NOT_KEPT);
        u8 n = 0;
        for (const run &r : KEPT)
            for (u32 i = 0; i < r.count; ++i) at[r.first + i - CONTEXT_BASE] = n++;
        return at;
    }();
    static constexpr u32 context_at(u32 index) { return KEPT_AT[index - CONTEXT_BASE]; }
    std::array<u32, KEPT_COUNT> context{};
    void take_context(const u32 *file) {
        u32 *to = context.data();
        [&]<size_t... R>(std::index_sequence<R...>) {
            ((__builtin_memcpy(to, file + KEPT[R].first, 4 * KEPT[R].count), to += KEPT[R].count), ...);
        }(std::make_index_sequence<KEPT.size()>{});
    }
    // Sixteen words a part, a bit each: a draw's are those its shaders' slots lie in (shader::fetch_parts), the rest as an
    // earlier use of the place left them.
    static constexpr u32 FETCH_PART = 16, ALL_FETCH_PARTS = (1u << FETCH_COUNT / FETCH_PART) - 1;
    std::array<u32, FETCH_COUNT> fetch{};
    void take_fetch(const u32 *file, u32 parts) {
        for (; parts; parts &= parts - 1) {
            const u32 at = FETCH_PART * static_cast<u32>(std::countr_zero(parts));
            __builtin_memcpy(fetch.data() + at, file + FETCH_BASE + at, 4 * FETCH_PART);
        }
    }
    // The loop constants (UCODE::LOOP_BASE), which both shaders' loops read.
    std::array<u32, 32> loops{};
    [[nodiscard, gnu::always_inline]] u32 reg(u32 index) const {
        if (__builtin_constant_p(context_at(index) == NOT_KEPT) && context_at(index) == NOT_KEPT) register_not_kept();
        return context[context_at(index)];
    }
    [[nodiscard, gnu::always_inline]] u32 &reg_of(u32 index) {
        if (__builtin_constant_p(context_at(index) == NOT_KEPT) && context_at(index) == NOT_KEPT) register_not_kept();
        return context[context_at(index)];
    }
};

// Words written once each, none cleared first, their memory kept for the next use.
class word_list {
public:
    word_list() = default;
    word_list(const word_list &o) { *this = o; }
    word_list(word_list &&o) noexcept : words(std::move(o.words)), count(std::exchange(o.count, 0)), room(std::exchange(o.room, 0)) {}
    word_list &operator=(const word_list &o) {
        if (this != &o) std::copy_n(o.data(), o.count, remake(o.count));
        return *this;
    }
    word_list &operator=(word_list &&o) noexcept {
        words = std::move(o.words), count = std::exchange(o.count, 0), room = std::exchange(o.room, 0);
        return *this;
    }
    // `n` words to be written, what was there gone.
    u32 *remake(u32 n) {
        if (n > room) room = std::max(n, 2 * room), words.reset(new u32[room]);
        count = n;
        return words.get();
    }
    [[nodiscard]] const u32 *data() const { return words.get(); }
    u32 operator[](size_t n) const { return words[n]; }
    [[nodiscard]] size_t size() const { return count; }
    [[nodiscard]] bool empty() const { return !count; }
    void clear() { count = 0; }
    [[nodiscard]] size_t capacity() const { return room; }

private:
    std::unique_ptr<u32[]> words;
    u32 count{}, room{};
};

// What few commands have, apart from the rest: neither cleared, nor asked of memory, nor read of the others
// (render_command::rare, rare_to_set). (Among the fields of every draw they were six of its eleven lines.)
struct command_rare {
    // Textures the renderer drops once this command's batch is recorded (texture_index's choice).
    std::vector<u64> drop_textures;
    // Kept buffers the renderer lets go once this command is recorded (texture_index's choice).
    std::vector<u64> drop_buffers;
    // Ranges (first address, one past the last) whose kept copies nothing needs any more, every page of them RAM's again
    // (core::tidy_pending): let go before this command, nothing waited for.
    std::vector<std::pair<u32, u32>> drop_kept;
    // Carried on (chain): pages of its destination the CPU had taken back from the GPU copy (cp_port::keep_pages), with
    // RAM's bytes as they were trapped again: newer than the copy's, laid over them before it is encoded.
    struct ram_page {
        u32 address{};
        std::array<u8, 4096> bytes;
    };
    std::vector<ram_page> taken_pages;
    // XBOX360_STORE_CHECK: for a resolve read back into RAM, its destination's bytes in RAM as it was recorded.
    std::vector<u8> ram_then;
    // A memory export's vertices (kind::memory_export), each once, in order; and its destination as the CPU left it (export_verify).
    std::vector<u32> export_indices;
    std::vector<u8> export_expected;
    // Its vertex slots whose stream lies in one of the renderer's copies of kept resolves, each with the stream's address:
    // read there, not put into RAM first (vertex_bytes its length, no memory entry).
    std::vector<std::pair<u32, u32>> export_streams;
    // The ranges (first address, one past the last) of its destination whose old bytes are a kept resolve's, taken from the
    // renderer's copy, which then goes: the command processor has let that resolve go (core::leave_to_export).
    std::vector<std::pair<u32, u32>> export_over;
    // What it reads of memory exports of the GPU's not in RAM yet (pending_surface::exported), in their order: `bytes` from RAM
    // address `address`, written by the export `serial`, laid over its captured bytes `to` bytes into its stream of `slot` (as
    // captured: from vertex_skip on), or (slot -1, an export's) into its own destination. Copied on the GPU, nothing waited for.
    struct export_read {
        i32 slot{};
        u32 address{}, to{}, bytes{};
        u64 serial{};
    };
    std::vector<export_read> export_reads;
    // Float constants loaded from memory an export of the GPU's had still to write (core::constants_coming): `words` of them
    // from word `to` of the 512 of four, from RAM address `address` of the export `serial`'s result, each word's bytes
    // reversed. Laid over the captured ones on the GPU.
    struct constant_read {
        u32 to{}, words{}, address{};
        u64 serial{};
    };
    std::vector<constant_read> constant_reads;
};

inline const command_rare NO_RARE;

// The rest, put back to these values for each use, a draw's first.
struct command_fields {
    // encode: the kept copies from export_begin on for export_bytes given their put-off conversions with this batch (a
    // CPU or the command processor wants pages of them: core::take_back); it draws nothing.
    enum class kind : u8 { draw, resolve, memory_export, encode } what{};
    bool has_rare{}; // any of its command_rare set (render_command::rare_to_set)
    // A draw inside an occlusion query (core::zpd_open): the renderer counts the samples that pass
    // its depth and stencil tests into the running count the next query write writes.
    bool count{};
    std::shared_ptr<const shader> vs, ps;
    u32 fetch_taken{}; // the parts of the fetch constants it has (command_registers::take_fetch)
    // The float constants the shaders read (shader::constants): the vertex shader's, alu_vs words, then the pixel shader's.
    // (All 8 KB copied for each draw, twice, had been a tenth of the command processor's time in Red Dead Redemption's town.)
    word_list alu;
    u32 alu_vs{};
    // Appended, not resized and copied over: resize's zero fill was ~8% of the command processor's thread in the town.
    // The shaders the constants were taken for (their runs say where each lies): put_constants follows these, not vs and ps.
    const shader *taken_vs{}, *taken_ps{};
    void take_constants(const u32 *file, const shader *vs_of, const shader *ps_of) {
        taken_vs = vs_of, taken_ps = ps_of;
        const u32 *vs_from = file + command_registers::ALU_BASE, *ps_from = vs_from + command_registers::ALU_COUNT / 2;
        u32 words = 0;
        for (const shader *s : {vs_of, ps_of})
            if (s)
                for (const auto &[first, count] : s->constant_runs) words += 4u * count;
        u32 *to = alu.remake(words);
        // (Four words at a time: the runs are a few constants long, too short to call for.)
        const auto take = [&](const shader *s, const u32 *from) {
            for (const auto &[first, count] : s->constant_runs)
                for (const u32 *at = from + 4 * first, *end = at + 4 * count; at < end; at += 4, to += 4) __builtin_memcpy(to, at, 16);
        };
        if (vs_of) take(vs_of, vs_from);
        alu_vs = static_cast<u32>(to - alu.data());
        if (ps_of) take(ps_of, ps_from);
    }
    // Into 512 of four words each, the vertex shader's first, each run at its place (those neither reads left as they are
    // there).
    void put_constants(void *to) const {
        auto *const block = static_cast<u8 *>(to);
        const u32 *from = alu.data();
        if (taken_vs)
            for (const auto &[first, count] : taken_vs->constant_runs) {
                for (u32 i = 0; i < count; ++i) __builtin_memcpy(block + 16 * (size_t{first} + i), from + 4 * i, 16);
                from += 4 * count;
            }
        if (taken_ps)
            for (const auto &[first, count] : taken_ps->constant_runs) {
                for (u32 i = 0; i < count; ++i) __builtin_memcpy(block + 2 * size_t{command_registers::ALU_COUNT} + 16 * (size_t{first} + i), from + 4 * i, 16);
                from += 4 * count;
            }
    }
    // Which of each shader's guards the boolean constants meet at the command (UCODE::guards_met).
    u64 vs_met{}, ps_met{};
    u32 initiator{};
    // A draw: its vertex buffers and textures, by fetch slot (an index into `memory`, -1 none).
    std::vector<memory_copy> memory;
    // A screen-space draw under Direct3D's unbounded window scissor: the pixels its positions reach,
    // x and y from 0 (exclusive; 0 where none was found: the scissor bounds it). screen_extent.
    u32 extent_x1{}, extent_y1{};
    // A draw of one upright rectangle in screen space: the pixels it covers whole, every sample, [x0, x1) by [y0, y1) (empty
    // where it is no such draw, or could not be read). Direct3D's clears: what they write over need not be carried over.
    i32 cover_x0{}, cover_y0{}, cover_x1{}, cover_y1{};
    // That rectangle found through the viewport transform (a game's own full-screen pass, not one of Direct3D's clears):
    // what it writes over need not be carried over, and it is drawn as any draw (never held as a fill).
    bool cover_transformed{};
    // The rectangle reaches no pixel outside its cover (its edges on pixel edges, or between every sample of a pixel).
    bool cover_exact{};
    // That rectangle no pixel partly in, and one depth over it (FLAT_DEPTH, flat_z), one colour that its pixel shader hands on
    // (FLAT_COLOR, flat_color): Direct3D's clears.
    static constexpr u32 FLAT_DEPTH = 1, FLAT_COLOR = 2;
    u32 flat{};
    float flat_z{};
    std::array<float, 4> flat_color{};
    // Indices from memory (the initiator's source 0): their copy in `memory` (-1: generated), 32
    // bits each or 16, and their endian swap (VGT_DMA_SIZE bits 30-31).
    i32 indices{-1};
    bool index_32{};
    u32 index_endian{};
    // Indices the renderer keeps, as a kept vertex buffer (texture_index's held_buffers; 0: none): a hash of their bytes
    // and of how they are read (their count's bytes, 16 or 32 bits, byte order, reset index). With their copy in `memory`
    // (indices >= 0) the renderer makes its buffer of them; without it, it has them. Their least and greatest index (a
    // reset index left out; least over greatest: none), kept with the key for index_range.
    // (Red Dead Redemption's town: ~170,000 index buffers copied a second, 305 MB of each GB the command processor
    // copied, of 1,400 distinct ones; each copied again, converted, into a buffer of its own by the render worker.)
    u64 index_key{};
    u32 index_least{~0u}, index_most{};
    u32 strip_wanted{}; // a draw's: the address + 1 of such a strip that one of its textures begins at (0: none)
    // XBOX360_TARGET_DUMP: the draw's order + 1 where its targets are read back before it draws.
    u32 dump{};
    // (To here a draw's; from here on the others'.)
    // A resolve: the rectangle of the render target it copies (whole pixels), and the destination's
    // memory as it was (memory[0]), which the renderer writes the rectangle into. Its extent in
    // bytes from memory[0]'s address: memory[0]'s bytes hold it as it was, or are left out (empty)
    // where the rectangle covers every texel of it (nothing of the old surface is kept).
    u32 rect_x{}, rect_y{}, rect_w{}, rect_h{};
    u32 dest_extent{};
    // memory[0]'s bytes left out though the rectangle does not cover them: the renderer's one copy of the pending resolves
    // it carries on (chain) already holds its whole extent, so it is written into that copy in place and the old bytes
    // are the copy's. Should the renderer find otherwise (a new copy to make), it reads them from RAM then: the
    // destination's pages are kept from the CPU until the copy is let go. (Red Dead Redemption resolves its picture in
    // tiles: four 5 MB surfaces copied whole a picture, 697 MB of each GB the command processor copied, and compared
    // again once their pages were taken; none of it read by the renderer.)
    bool dest_left{};
    // A resolve's copy (copy command 3 makes none), and its clears of the rectangle afterwards:
    // colour (RB_COLOR_CLEAR, the target's own bits) and depth and stencil (RB_DEPTH_CLEAR, D24S8:
    // depth in bits 8-31, stencil in 0-7), as Xenia's resolve clears write them.
    bool copy{true}, clear_color{}, clear_depth{};
    // Recorded while the CP's traces were on (XBOX360_GPU_TRACE_FRAMES): the renderer writes a
    // traced resolve's picture where XBOX360_RESOLVE_DUMP names a folder.
    bool traced{};
    // Memory the command reads overlaps a pending resolve it cannot read from the renderer's
    // picture: the CP waits for the resolves and records it again.
    bool needs_settle{};
    const char *needs_settle_why{""};
    // The bytes it wanted (the CP releases the kept resolves there first: core::keep_resolves).
    u32 needs_settle_begin{}, needs_settle_end{};
    // A resolve the renderer keeps a picture of, for texture_links: an 8:8:8:8 target's copy
    // (RB_COPY_DEST_INFO's red and blue swap applied by the view it binds).
    bool keep_picture{};
    // Its rectangle is also part of a pending resolve's picture (place_strip): that surface's address + 1 (0: none), and where
    // this destination's origin lies in it.
    u32 strip_of{}, strip_x{}, strip_y{};
    bool strip_only{}; // it goes into that picture alone: no texture has begun at its own address (core::strips_wanted)
    // A resolve that also writes its rectangle into the renderer's GPU copy of its destination
    // (memory[0]'s address and extent), as its retirement writes RAM; `chain`: its destination
    // overlaps pending resolves' (all GPU-kept), whose copies it joins into one region over their
    // union, else the renderer starts a copy from memory[0]'s bytes. `serial`: the CP's count of
    // resolves, which the renderer reports as each retires. `retired_seen`: the serials the CP had
    // stopped counting pending when it recorded this (the renderer's copies holding none newer go).
    bool gpu_memory{}, chain{};
    // Kept on the GPU (the CP's keep_resolves): its copy stays its range's newest bytes and nothing
    // is read back for RAM until the CP asks (renderer_port::release_kept). A memory export's too, where draws sample what
    // such ones wrote (core::exports_sampled).
    bool keep{};
    // Kept, and the CPU keeps coming back for this memory (core::early_encode): its bytes made in RAM's layout with its
    // batch, not put off until something reads them, so a release waits only for that batch.
    bool encode_now{};
    u64 serial{}, retired_seen{};
    // A vertex shader's memory exports run on the GPU (kind::memory_export, xenos_cp.cpp gpu_export):
    // the shader over these vertices (each once, in order), its exports into the copy of RAM from
    // export_begin (export_bytes long, its bytes as captured in memory[export_memory]), which the
    // renderer puts into RAM when the batch retires. export_verify (XBOX360_EXPORT_VERIFY): the CPU
    // made them too; the renderer compares its copy with theirs (export_expected: the destination as
    // the CPU left it) and writes nothing.
    u32 export_begin{}, export_bytes{};
    i32 export_memory{-1};
    bool export_verify{};
    // XBOX360_STORE_CHECK: the tick when the command processor recorded it (store_check_tick).
    u64 recorded_tick{};
    // Its capture's time (the counter's ticks) by part, for the profile: vertex buffers, textures, the index buffer, a
    // resolve's destination; the command's set-up (registers, fetch constants); the shaders' constants; a draw's
    // capture whole (its vertex buffers and textures within it); a resolve's capture whole.
    std::array<u32, 8> capture_parts{}; // (CAPTURE_TIMES)
};

// A line asked of memory to be written: this core's alone when it comes. (A compiler without the processor's word for it makes a
// read's of `__builtin_prefetch(at, 1)`: the line comes shared with the core that read it last, and the first store waits for that
// one to let go of it. Every x86-64 processor takes the instruction; the oldest do nothing for it.)
inline void ahead_to_write_line(const void *at) {
#if defined(__x86_64__)
    __asm__ volatile("prefetchw %0" : : "m"(*static_cast<const char *>(at)));
#else
    __builtin_prefetch(at, 1);
#endif
}

struct render_command : command_slots, command_registers, command_fields {
    // What few commands have: to read (none's, all empty, where it has none), and to set.
    [[nodiscard]] const command_rare &rare() const {
        return has_rare ? rare_held : NO_RARE;
    }
    command_rare &rare_to_set() { return has_rare = true, rare_held; }
    // The colour targets it uses, bit i for target i: a draw's target 0 and each its colour mask
    // writes; a resolve's source (RB_COPY_CONTROL bits 0-2).
    [[nodiscard]] u32 color_targets() const {
        if (what == kind::resolve) return resolve_source() < 4 ? 1u << resolve_source() : 0u;
        u32 used = 1;
        for (u32 i = 1; i < 4; ++i)
            if ((reg(CTX::RB_COLOR_MASK) >> (4 * i)) & 0xf) used |= 1u << i;
        return used;
    }
    // A resolve's source (RB_COPY_CONTROL bits 0-2): colour targets 0-3, or 4 the depth target (its
    // raw words: depth in bits 8-31, stencil 0-7). The capture refused the rest.
    [[nodiscard]] u32 resolve_source() const { return reg(CTX::RB_COPY_CONTROL) & 7; }
    // Its triangles or quads are drawn as their edges alone: PA_SU_SC_MODE_CNTL's poly_mode (bits 3-4) 1, and the faces that are not
    // culled of a kind (bits 5-7 the front's, 8-10 the back's) that is not filled (2): lines (1), or points at the corners (0), which
    // the host draws as lines too. Rectangle lists stay whole (inferred; Direct3D's clears and a game's full-screen passes).
    [[nodiscard]] bool as_edges() const {
        const u32 su = reg(CTX::PA_SU_SC_MODE_CNTL), prim = initiator & 0x3f;
        return (su >> 3 & 3) == 1 && prim >= 4 && prim != 8 && (su >> (su & 1 ? 8 : 5) & 7) < 2;
    }
    [[nodiscard]] bool depth_resolve() const { return what == kind::resolve && resolve_source() == 4; }
    // As new but for the registers, the memory of its lists kept.
    void reset() {
        if (!std::exchange(fresh, false)) clear();
    }
    void clear() {
        if (has_rare) rare_held = {};
        clear_slots();
        auto constants = std::move(alu);
        auto copies = std::move(memory);
        static_cast<command_fields &>(*this) = {};
        constants.clear(), copies.clear();
        alu = std::move(constants), memory = std::move(copies);
    }
    render_command *next_spare{}; // command_list's
    // Cleared by whoever gave it back (command_list), and not captured into since: the capture's reset has nothing to clear.
    bool fresh{};
    command_rare rare_held;

    // Its lines asked for ahead of their use, all at once. A record is ~100 lines of 64 bytes, long out of the caches when the
    // renderer comes to it (the capturing thread runs a queue of batches ahead), and used again for the next capture as late:
    // each line was waited for by itself, from memory that the GPU keeps busy too (a flag read of each of a batch's commands
    // took 1,300 cycles a command, Red Dead Redemption's town).
    // For the renderer: what it reads of a draw. The slots' lines are those a draw's own slots are in, so its masks are read:
    // ask for those (ahead_masks) a few commands sooner.
    void ahead_masks() const {
        __builtin_prefetch(&vertex_slots);
        ask(static_cast<const command_fields *>(this), static_cast<size_t>(reinterpret_cast<const u8 *>(&rect_x) - reinterpret_cast<const u8 *>(static_cast<const command_fields *>(this))));
    }
    void ahead() const {
        ask(&context, sizeof context);
        for (u32 w = 0; w < 3; ++w)
            if (vertex_slots[w])
                for (const u32 n : {32 * w + static_cast<u32>(std::countr_zero(vertex_slots[w])), 32 * w + 31 - static_cast<u32>(std::countl_zero(vertex_slots[w]))})
                    __builtin_prefetch(&vertices[n]), __builtin_prefetch(&vertex_skip[n]), __builtin_prefetch(&vertex_keys[n]), __builtin_prefetch(&vertex_bytes[n]);
        if (!memory.empty()) __builtin_prefetch(memory.data());
    }
    // What binding its textures reads: the masks, then the slots and their fetch constants.
    void ahead_texture_masks() const { __builtin_prefetch(&vertex_slots), __builtin_prefetch(&fetch_taken); }
    void ahead_textures() const {
        for (u32 left = fetch_taken; left; left &= left - 1) __builtin_prefetch(&fetch[FETCH_PART * static_cast<u32>(std::countr_zero(left))]);
        if (!texture_slots) return;
        const u32 top = 31 - static_cast<u32>(std::countl_zero(texture_slots));
        for (u32 n = 0; n <= top; n += 8) __builtin_prefetch(&texture_keys[n]);
        for (u32 n = 0; n <= top; n += 16)
            for (const void *at : std::initializer_list<const void *>{&textures[n], &texture_mips[n], &texture_links[n], &texture_link_view[n], &texture_pending[n],
                                                                      &texture_overlay_begin[n], &texture_overlay_end[n]})
                __builtin_prefetch(at);
    }
    // For whoever writes a draw's constants block (by the renderer's commands' thread, long after they were captured and on another
    // core than the one that goes through the rest): first its fields, a few draws later the constants they point at.
    void ahead_of_block() const {
        ask(&context, sizeof context), ask(&loops, sizeof loops);
        __builtin_prefetch(&fetch_taken), __builtin_prefetch(&alu), __builtin_prefetch(&vs_met);
    }
    void ahead_constants() const {
        for (u32 left = fetch_taken; left; left &= left - 1) __builtin_prefetch(&fetch[FETCH_PART * static_cast<u32>(std::countr_zero(left))]);
        ask(alu.data(), std::min<size_t>(4 * alu.size(), 1024));
    }
    // For the capture: what it writes of any draw.
    void ahead_to_write() const {
        ask<1>(&context, sizeof context), ask<1>(&loops, sizeof loops);
        for (const u32 n : {0u, 16u, 32u, 160u, 176u}) ahead_to_write_line(&fetch[n]); // (where most draws' are)
        ask<1>(static_cast<const command_fields *>(this), sizeof(command_fields));
        ask<1>(&vertex_slots, 64);
        for (const void *at : std::initializer_list<const void *>{&vertices[80], &vertex_skip[80], &vertex_keys[88], &vertex_bytes[80], &textures, &texture_mips, &texture_keys,
                                                                  &texture_keys[8], &texture_links, &texture_link_view, &texture_pending, &texture_overlay_begin, &texture_overlay_end})
            ahead_to_write_line(at);
        ahead_to_write_line(&next_spare);
    }
    // The constants' own place: known once the lines above have come, so asked for as the capture is about to begin.
    void ahead_to_write_constants() const {
        for (size_t n = 0; n < std::min<size_t>(alu.capacity(), 128); n += 16) ahead_to_write_line(alu.data() + n);
    }

private:
    template <int Write = 0>
    static void ask(const void *from, size_t bytes) {
        for (auto at = reinterpret_cast<uintptr_t>(from) & ~uintptr_t{63}, end = reinterpret_cast<uintptr_t>(from) + bytes; at < end; at += 64)
            if constexpr (Write) ahead_to_write_line(reinterpret_cast<const void *>(at));
            else __builtin_prefetch(reinterpret_cast<const void *>(at));
    }
};

// An occlusion query's write (EVENT_WRITE_ZPD), where the renderer counts samples (renderer_port::counts_samples): after the first
// `before` commands of its list. (A command of its own once, 5 KB captured and gone through: Saints Row: Gat out of Hell asks
// about each of a picture's 2,300 draws, one write before it and one after.)
struct query_write {
    u32 before{};
    // Its block's RAM offset, the GPU's endian swap for it (the block address's low bits), and samples added to the running
    // count before it, for draws since the last write that the renderer did not count (every query they are in ends visible);
    // the frame the CP met it in (XBOX360_ZPD_COUNTS's lines).
    u32 at{}, endian{}, extra{}, frame{};
    // The block's words as the command processor met the event, and whether the result is written only where they still stand
    // (`compare`): the GPU here writes it later than the Xenos, and a game told of the work's end by an interrupt, which does not
    // wait for a query's result, may have the memory in use for something else by then (Far Cry 3: a vertex shader).
    // `earlier`: another result for the block was still to come at the event, which then is no change either.
    bool compare{}, earlier{};
    std::array<u32, 8> was{};
};

// What a round over a whole list asks of each of its commands, beside them, one line each and one after another. (A record's
// own lines are in memory when the renderer comes to them, and a batch's are more than its caches hold: gone through for its
// targets, for its textures and to be drawn, and from each pass begun on to the last draw that may share it, each was fetched
// from memory every time, 76 lines a draw in all in Red Dead Redemption's town.)
struct alignas(64) command_note {
    command_fields::kind what{};
    u8 targets{}, source{};                // color_targets(); resolve_source()
    bool count{}, copies{}, flat{};        // a draw counted for a query; a resolve that copies; command_fields::flat
    bool reads_exports{};                  // a memory export, or a draw that reads one's result
    bool drops{};                          // any of drop_textures, drop_buffers, drop_kept, export_over
    u32 surface{}, depth{};                // RB_SURFACE_INFO, RB_DEPTH_INFO
    std::array<u16, 4> colors{};           // each RB_COLOR_INFO's base, and its format in bits 12-15
    u32 rows{};                            // to the end of the window scissor, or of a resolve's rectangle
    u32 extent_x1{}, extent_y1{};          // command_fields'
    u32 scissor_tl{}, scissor_br{}, offset{}; // PA_SC_WINDOW_SCISSOR_TL and _BR, PA_SC_WINDOW_OFFSET
    u32 texture_slots{};
    u64 retired_seen{};
    command_note() = default;
    explicit command_note(const render_command &c)
        : what(c.what), targets(static_cast<u8>(c.color_targets())), source(static_cast<u8>(c.resolve_source())), count(c.count),
          copies(c.what == command_fields::kind::resolve && c.copy), flat(c.flat != 0),
          reads_exports(c.what == command_fields::kind::memory_export || !c.rare().export_reads.empty() || !c.rare().constant_reads.empty()),
          drops(!c.rare().drop_textures.empty() || !c.rare().drop_buffers.empty() || !c.rare().drop_kept.empty() || !c.rare().export_over.empty()), surface(c.reg(CTX::RB_SURFACE_INFO)),
          depth(c.reg(CTX::RB_DEPTH_INFO)), rows(c.what == command_fields::kind::draw ? (c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR) >> 16) & 0x7fff : c.rect_y + c.rect_h),
          extent_x1(c.extent_x1), extent_y1(c.extent_y1), scissor_tl(c.reg(CTX::PA_SC_WINDOW_SCISSOR_TL)), scissor_br(c.reg(CTX::PA_SC_WINDOW_SCISSOR_BR)),
          offset(c.reg(CTX::PA_SC_WINDOW_OFFSET)), texture_slots(c.texture_slots), retired_seen(c.retired_seen) {
        const u32 infos[4] = {c.reg(CTX::color_info(0)), c.reg(CTX::color_info(1)), c.reg(CTX::color_info(2)), c.reg(CTX::color_info(3))};
        for (u32 i = 0; i < 4; ++i) colors[i] = static_cast<u16>((infos[i] & 0xfff) | ((infos[i] >> 16) & 0xf) << 12);
    }
    [[nodiscard]] bool draws() const { return what == command_fields::kind::draw; }
};
static_assert(sizeof(command_note) == 64);

// Commands in order, each in a place of its own that it is captured into and never moved from; places are used again once
// whoever took the list (the renderer) is done with them. The queries' writes among them stand beside.
class command_list {
    // The places given back, linked by next_spare; any thread gives, the capturing one takes them all.
    struct given {
        std::atomic<render_command *> first{};
        ~given() { free_all(first.exchange(nullptr)); }
        static void free_all(render_command *c) {
            while (c) delete std::exchange(c, c->next_spare);
        }
    };
    std::shared_ptr<given> back_of;
    std::vector<render_command *> list;
    std::vector<command_note> notes; // each one's, as it was put into the list
    render_command *spares{}, *next{};
    // What was left of the spares when newer ones were taken: used once those are gone, the newest first. (Gone through in one
    // round, all the places a loading screen's longest queue had made were used by turns: each capture and each reading of it
    // missed the caches at every line.)
    std::vector<render_command *> older;

    render_command *take() {
        if (!back_of) back_of = std::make_shared<given>();
        if (!spares || (list.empty() && back_of->first.load(std::memory_order_relaxed))) {
            render_command *const newer = back_of->first.exchange(nullptr, std::memory_order_acquire);
            if (newer && spares) older.push_back(spares);
            if (newer) spares = newer;
        }
        if (!spares && !older.empty()) spares = older.back(), older.pop_back();
        if (!spares) return new render_command;
        render_command *c = spares;
        spares = std::exchange(c->next_spare, nullptr);
        if (spares) spares->ahead_to_write();
        c->ahead_to_write_constants();
        return c;
    }
    void give_back(size_t from) {
        if (from >= list.size()) return;
        render_command *first = nullptr, *last = list[from];
        for (size_t n = from; n < list.size(); ++n) {
            if (n + 4 < list.size()) list[n + 4]->ahead_masks();
            list[n]->clear(), list[n]->fresh = true, list[n]->next_spare = first, first = list[n];
        }
        list.resize(from), notes.resize(from);
        render_command *old = back_of->first.load(std::memory_order_relaxed);
        do last->next_spare = old;
        while (!back_of->first.compare_exchange_weak(old, first, std::memory_order_release, std::memory_order_relaxed));
    }
    template <typename T, typename P>
    struct place {
        using iterator_category = std::bidirectional_iterator_tag;
        using value_type = render_command;
        using difference_type = std::ptrdiff_t;
        using pointer = T *;
        using reference = T &;
        P at{};
        T &operator*() const { return **at; }
        T *operator->() const { return *at; }
        place &operator++() { return ++at, *this; }
        place operator++(int) { return {at++}; }
        place &operator--() { return --at, *this; }
        place operator--(int) { return {at--}; }
        bool operator==(const place &) const = default;
    };

public:
    using iterator = place<render_command, render_command *const *>;
    using const_iterator = place<const render_command, render_command *const *>;
    command_list() = default;
    command_list(command_list &&from) noexcept : back_of(from.back_of), list(std::move(from.list)), notes(std::move(from.notes)), queries(std::move(from.queries)) {
        from.list.clear(), from.notes.clear(), from.queries.clear();
    }
    command_list &operator=(command_list &&) = delete;
    ~command_list() {
        clear();
        given::free_all(spares);
        for (render_command *c : older) given::free_all(c);
        delete next;
    }
    [[nodiscard]] size_t size() const { return list.size(); }
    [[nodiscard]] bool empty() const { return list.empty() && queries.empty(); }
    std::vector<query_write> queries;
    query_write &query() {
        queries.emplace_back().before = static_cast<u32>(list.size());
        return queries.back();
    }
    render_command &operator[](size_t n) { return *list[n]; }
    const render_command &operator[](size_t n) const { return *list[n]; }
    [[nodiscard]] const command_note &note(size_t n) const { return notes[n]; }
    render_command &back() { return *list.back(); }
    iterator begin() { return {list.data()}; }
    iterator end() { return {list.data() + list.size()}; }
    const_iterator begin() const { return {list.data()}; }
    const_iterator end() const { return {list.data() + list.size()}; }
    auto rbegin() { return std::reverse_iterator(end()); }
    auto rend() { return std::reverse_iterator(begin()); }
    // The place the next command is captured into, as new; push_next puts it at the end.
    render_command &next_place() {
        if (!next) next = take();
        return *next;
    }
    void push_next() {
        if (!list.capacity()) list.reserve(256), notes.reserve(256);
        notes.emplace_back(*next);
        list.push_back(std::exchange(next, nullptr));
    }
    void push_back(render_command &&c) {
        render_command *const to = take();
        *to = std::move(c);
        to->next_spare = nullptr, to->fresh = false;
        notes.emplace_back(*to);
        list.push_back(to);
    }
    void swap_places(size_t a, size_t b) { std::swap(list[a], list[b]), std::swap(notes[a], notes[b]); }
    // For whoever goes through them in order, at command n: those to come asked for (render_command::ahead).
    void look_ahead(size_t n) const {
        if (n + 8 < list.size()) list[n + 8]->ahead_masks();
        if (n + 4 < list.size()) list[n + 4]->ahead();
    }
    // For whoever asks of each only its textures.
    void look_ahead_textures(size_t n) const {
        if (n + 8 < list.size() && notes[n + 8].texture_slots) list[n + 8]->ahead_texture_masks();
        if (n + 4 < list.size() && notes[n + 4].texture_slots) list[n + 4]->ahead_textures();
    }
    void cut(size_t size) { give_back(size); } // those from `size` on given back
    void clear() { give_back(0), queries.clear(); }
};

// A resolve handed to the renderer and not waited for (real time): the bytes its store will write,
// and what a texture must match to read the renderer's picture of it instead (texture_links).
struct pending_surface {
    u32 begin{}, end{};
    u32 pitch{}, height{}, rect_x{}, rect_y{}, rect_w{}, rect_h{}, endian{};
    bool picture{}, is_float{};
    bool spared{}; // a strip without a picture of its own (render_command::strip_only)
    // Its bytes are not its picture's: samples averaged and the bytes made of them at once, where the picture is the
    // host's own resolve of them, a step of 255 apart in some ties (an encode put off converts the picture instead).
    // Or an earlier resolve's in the same picture were so.
    bool unlike{};
    // Pages the CPU had written lie among its bytes (render_command::taken_pages), its own resolve's or an earlier one's in the
    // same picture.
    bool mixed{};
    // A depth resolve's (its picture one float a texel, as a 24:8 texture of its bytes decodes them): 1 its depth
    // 24-bit unsigned normalised, 2 20e4 (D24FS8); 0 a colour resolve's.
    u8 depth{};
    // Its picture's red and blue swap (RB_COPY_DEST_INFO bit 24), and the rectangles of the resolves into this
    // destination the picture holds while it stands for their bytes (the same surface, byte order, format and swap,
    // nothing else written over them since: a resolve over the range that is not one of them empties the list). A
    // texture within their union reads the picture (composed links); the oldest dropped past 8.
    bool swap{};
    u8 source{}; // the resolved target's colour format (RB_COLOR_INFO; 8:8:8:8 for its gamma form)
    u8 rects_n{};
    u32 rects_end{}; // where the rectangles' bytes end: past `end` where a strip's are among them, short of it in a band's rest
    std::array<std::array<u16, 4>, 8> rects{};
    // The renderer keeps the destination in GPU memory (render_command::gpu_memory); the resolve's
    // serial (the entry goes once it has retired). `region`: the renderer's copy it is in, shared by
    // pending resolves whose destinations overlapped (render_command::chain), which span one range.
    bool gpu{};
    // Kept on the GPU (render_command::keep): pending until released, not once retired.
    bool kept{};
    // Stands for parts of its region no newer entry needs one for (core::tidy_pending): its range alone.
    bool hollow{};
    // A memory export's destination (kind::memory_export): later streams read the renderer's copy (export_reads).
    bool exported{};
    u64 exporter{}; // its vertex shader (shader::hash)
    u64 serial{};
    u32 region{};
    u64 frame{}; // the machine's frame as it was recorded (XBOX360_KEPT_CENSUS)
};

// A surface too large for EDRAM is drawn in strips, and Direct3D resolves each to the address of its own first tile. Where in a
// pending resolve's surface `p` lies so: that surface's address + 1 (0: in none), and p's origin in it.
struct strip_place {
    u32 of{}, x{}, y{};
};
strip_place place_strip(std::span<const pending_surface> pending, const pending_surface &p);
// The pictures' rectangles once `p` is resolved: it goes on from the one at its address, a surface it is a strip of gets its
// rectangle, and every other picture with bytes in its range stands for them no more.
void note_rects(std::vector<pending_surface> &pending, pending_surface &p, const strip_place &strip);
// Whether what lies outside q's rectangles, in its surface, is left from another surface: a resolve that began before it, with
// texels of another size or another pitch, wrote all of it, and nothing but q's own rectangles since. Such texels mean nothing as q's.
bool rest_is_anothers(std::span<const pending_surface> pending, const pending_surface &q);
// The same after a write that has no picture.
void written_over(std::vector<pending_surface> &pending, u32 begin, u32 end);
// Whether a texture of this size at its address reads its picture's rectangles alone.
bool rects_cover(const pending_surface &q, u32 width, u32 height);

// The command processor's pending resolves, in the order they were recorded. Read freely (its entries are const); every
// change goes through change, push_back, erase_if or clear, so what is worked out from the list (below) is made again
// before its next use and cannot fall behind it. Each texture, stream and constant load of each draw asked what was
// pending over it by walking all of it, ~100 entries of 144 bytes a walk: ten such walks were ~30% of the command
// processor's thread in Red Dead Redemption's town (a line-level sample, 2026-12-19).
class pending_list {
public:
    // The fields the walks test, 24 bytes an entry, in the list's order (the same index).
    struct slim {
        u32 begin, end, region;
        bool kept, gpu, exported;
        u64 serial;
    };
    using const_iterator = std::vector<pending_surface>::const_iterator;
    [[nodiscard]] const_iterator begin() const { return list.begin(); }
    [[nodiscard]] const_iterator end() const { return list.end(); }
    [[nodiscard]] bool empty() const { return list.empty(); }
    [[nodiscard]] size_t size() const { return list.size(); }
    [[nodiscard]] const pending_surface &operator[](size_t i) const { return list[i]; }
    [[nodiscard]] std::span<const pending_surface> all() const { return list; }
    // The list itself, to change in `f`: what is derived is stale from before `f` until after it.
    template<class F>
    decltype(auto) change(F &&f) {
        struct after {
            bool &stale;
            ~after() { stale = true; }
        } mark{stale};
        stale = true;
        return f(list);
    }
    void push_back(const pending_surface &p) {
        list.push_back(p);
        stale = true;
    }
    template<class P>
    size_t erase_if(P &&gone) {
        const size_t n = std::erase_if(list, [&](const pending_surface &p) { return gone(p); });
        if (n) stale = true;
        return n;
    }
    void clear() {
        list.clear();
        stale = true;
    }
    // Derived. The slim copies:
    [[nodiscard]] const std::vector<slim> &slims() const {
        if (stale) derive();
        return slims_;
    }
    // Whether an entry may reach into [from, to): by 4 KB page, so false is exact (none does).
    [[nodiscard]] bool covers(u64 from, u64 to) const {
        if (stale) derive();
        if (to <= from || from >= (u64{1} << 32) || first_word > last_word) return false;
        const u64 a = from >> 12, b = (std::min<u64>(to, u64{1} << 32) - 1) >> 12;
        for (u64 w = std::max<u64>(a >> 6, first_word); w <= std::min<u64>(b >> 6, last_word); ++w) {
            u64 bits = covered[w];
            if (w == a >> 6) bits &= ~u64{0} << (a & 63);
            if (w == b >> 6) bits &= ~u64{0} >> (63 - (b & 63));
            if (bits) return true;
        }
        return false;
    }
    // What the capture asks about a texture among pending resolves' destinations, kept until the list next changes (a
    // scene's few render targets are read by draw after draw; each read had walked the list four times): the entries
    // that begin at `address` (their indices, in the list's order; `more`: over 8 of them, not all listed), whether
    // every entry reaching into [address, address + bytes) is of one region of the renderer's copies (`one` and
    // `region`, 0 where none reaches), and that region's span. And every entry reaching into the range (`over`, in the
    // list's order; `over_more`: over 8, not all listed), for the questions asked of each stream and texture of each draw
    // (overlaps_pending, partly_taken, land_pending: each had walked the whole list, ~13% of the command processor's
    // thread in Red Dead Redemption's town).
    struct answer {
        u32 address{}, bytes{};
        u64 version{};
        u32 region{};
        bool one{}, more{}, over_more{};
        u8 starts_n{}, over_n{};
        std::array<u32, 8> starts{}, over{};
        u64 lo{}, hi{};
    };
    [[nodiscard]] const answer &about(u32 address, u32 bytes) const {
        if (stale) derive();
        answer &a = answers[((address ^ bytes << 5) * 0x9E3779B1u) >> 24];
        if (a.version == version && a.address == address && a.bytes == bytes) return a;
        a = {};
        a.address = address, a.bytes = bytes, a.version = version, a.one = true;
        for (u32 i = 0; i < slims_.size(); ++i) {
            const slim &p = slims_[i];
            if (p.begin == address) {
                if (a.starts_n < a.starts.size()) a.starts[a.starts_n++] = i;
                else a.more = true;
            }
            if (u64{address} < p.end && u64{address} + bytes > p.begin) {
                a.one &= p.gpu && p.region && (!a.region || p.region == a.region);
                a.region = p.region;
                if (a.over_n < a.over.size()) a.over[a.over_n++] = i;
                else a.over_more = true;
            }
        }
        a.lo = ~0ull, a.hi = 0;
        if (a.one && a.region)
            for (const slim &p : slims_)
                if (p.region == a.region) a.lo = std::min<u64>(a.lo, p.begin), a.hi = std::max<u64>(a.hi, p.end);
        return a;
    }
    // Counted up as the list changes: what was asked of it stands while this does.
    [[nodiscard]] u64 version_now() const {
        if (stale) derive();
        return version;
    }
    // Those not kept on the GPU (their bytes are RAM's once their job retires): whether any, the range they span, and the
    // least serial among them (~0: none): none has retired while the renderer's retired serial is below it.
    [[nodiscard]] bool any_unkept() const {
        if (stale) derive();
        return unkept;
    }
    [[nodiscard]] u64 unkept_from() const { return any_unkept() ? unkept_lo : ~0ull; }
    [[nodiscard]] u64 unkept_to() const { return any_unkept() ? unkept_hi : 0; }
    // Whether any is a memory export's.
    [[nodiscard]] bool any_exported() const {
        if (stale) derive();
        return exports;
    }
    [[nodiscard]] u64 least_unkept_serial() const {
        if (stale) derive();
        return least_serial;
    }

private:
    std::vector<pending_surface> list;
    mutable bool stale{true};
    mutable std::vector<slim> slims_;
    mutable std::array<u64, 16384> covered{}; // a bit a 4 KB page of the 4 GB an address can name (RAM's: the first 2,048 words)
    mutable u64 first_word{1}, last_word{0};  // the words of `covered` with bits set (first > last: none)
    mutable bool unkept{}, exports{};
    mutable u64 unkept_lo{}, unkept_hi{}, least_serial{~0ull};
    // Another as the list's derived things are made again: an answer is of one version. Of one count for every list, so that what
    // is kept outside one (pictured_at) never takes an ended machine's for this one's: each list had counted from 0, and a
    // replay's second round read the first one's shadow maps.
    mutable u64 version{};
    static inline std::atomic<u64> versions{};
    mutable std::array<answer, 256> answers{};
    void derive() const {
        version = versions.fetch_add(1, std::memory_order_relaxed) + 1;
        for (u64 w = first_word; w <= last_word; ++w) covered[w] = 0;
        first_word = 1, last_word = 0;
        slims_.clear();
        unkept = false, unkept_lo = ~0ull, unkept_hi = 0, least_serial = ~0ull, exports = false;
        for (const auto &p : list) {
            exports |= p.exported;
            slims_.push_back({p.begin, p.end, p.region, p.kept, p.gpu, p.exported, p.serial});
            if (!p.kept) {
                unkept = true, unkept_lo = std::min<u64>(unkept_lo, p.begin), unkept_hi = std::max<u64>(unkept_hi, p.end);
                if (p.serial) least_serial = std::min(least_serial, p.serial);
            }
            if (p.end <= p.begin) continue;
            const u64 a = p.begin >> 12, b = (u64{p.end} - 1) >> 12;
            for (u64 w = a >> 6; w <= b >> 6; ++w) {
                u64 bits = ~u64{0};
                if (w == a >> 6) bits &= ~u64{0} << (a & 63);
                if (w == b >> 6) bits &= ~u64{0} >> (63 - (b & 63));
                covered[w] |= bits;
            }
            first_word = first_word > last_word ? a >> 6 : std::min(first_word, a >> 6);
            last_word = std::max(last_word, b >> 6);
        }
        stale = false;
    }
};

// Bytes for guest RAM, as the GPU's bus writes them (the destination's endian swap applied).
struct ram_store {
    u32 address{};
    std::vector<u8> bytes;
};

// What became of a picture asked for (present below).
enum class present_result : u8 {
    no,     // not taken: the machine draws it from RAM itself
    queued,
    full,   // every one of the renderer's display pictures being made or read: the last one stays shown, this one not made
};

// The scan-out's picture as the host renderer composes it on the GPU (core::scan_out): the primary
// surface (32 bits a pixel, B, G, R, A in memory, tiled in 32x32 blocks), its window from the
// viewport, through the scaler where it is on, inside the borders, black round it.
struct present_request {
    u32 address{}, pitch{};     // the surface's first byte and its pitch in pixels
    u32 x{}, y{}, width{}, height{}; // its window into the surface
    u32 view_x{}, view_y{};     // the viewport's start in the window
    float h_ratio{}, v_ratio{}; // source pixels an output pixel along each axis; 0: 1:1
    u32 out_width{}, out_height{};           // the picture (the CRTC's active area)
    u32 pic_x{}, pic_y{}, pic_w{}, pic_h{};  // the part inside the borders
    u64 frame{};                             // the scan-out's number (XBOX360_FILM)
    // The game's flips up to the one this picture is of, and when that one was (steady clock, ns).
    u64 flips{}, flip_at{};
    // When it is to be seen (steady clock, ns): flip_catcher's.
    u64 due{};
    // None of the surface's pages is a kept resolve's any more (the CPU or a device had them back, and may have written them
    // since): its bytes are RAM's, whatever copy of them the renderer still has.
    bool in_ram{};
    // A number of the machine's own for a picture composed before its flip (hold: kept back until renderer_port::show).
    u64 ticket{};
    bool hold{};
    // The same picture of the same memory: where, how it is read, scaled and looked up.
    [[nodiscard]] bool same_picture(const present_request &o) const {
        return address == o.address && pitch == o.pitch && x == o.x && y == o.y && width == o.width && height == o.height && view_x == o.view_x &&
               view_y == o.view_y && h_ratio == o.h_ratio && v_ratio == o.v_ratio && out_width == o.out_width && out_height == o.out_height &&
               pic_x == o.pic_x && pic_y == o.pic_y && pic_w == o.pic_w && pic_h == o.pic_h && format == o.format && lut == o.lut;
    }
    // The surface's 32-bit format (D1GRPH_CONTROL bits 8-10, AVIVO's): 0 ARGB8888, 1 ARGB2101010
    // (Halo 3's: red bits 20-29, green 10-19, blue 0-9 of the little-endian word).
    u32 format{};
    // The display's colour lookup table (xbox360_gpu.h core::lut): each pixel's 8-bit red, green and
    // blue looked up in it, before the scaler: 10-bit red in bits 20-29, green 10-19, blue 0-9. A
    // straight line unless the machine gives its own.
    std::array<u32, 256> lut = [] {
        std::array<u32, 256> t{};
        for (u32 i = 0; i < 256; ++i) {
            const u32 v = (i * 1023 + 127) / 255;
            t[i] = v << 20 | v << 10 | v;
        }
        return t;
    }();
};

// The host renderer's slots, filled by its attach (xenos_host_renderer_vk.cpp).
struct renderer_port {
    void *context{};
    // When the current field's picture is to be seen (steady clock, ns): the pictures' grid, whatever each one's own time
    // (present_request::due). Set at each vertical blank in real time; 0: none.
    std::atomic<u64> *field_due{};
    // The recorded commands handed over (taken from the vector): the job's number.
    u64 (*flush)(void *context, command_list &commands){};
    // Waits for a job and writes its resolves' bytes into RAM (on the renderer's side: nothing it
    // allocates reaches the machine's thread, which on EL1 cannot free it). False with `why`
    // where the renderer failed.
    bool (*settle)(void *context, u64 job, u8 *ram, u64 ram_size, char *why, size_t why_size){};
    // A word for RAM at `at` (its bytes as RAM holds them), written once every job handed over
    // before it is done, as a GPU's fence lands when the GPU gets there: the job's number.
    u64 (*write_later)(void *context, u32 at, u32 stored){};
    // For a profiler on the host: the render worker's time drawing jobs (nanoseconds), the jobs
    // drawn, and the time hand-overs waited for room in its queue.
    void (*times)(void *context, u64 &busy_ns, u64 &jobs, u64 &queue_wait_ns){};
    // The host GPU's time on the batches done so far (nanoseconds; counted where XBOX360_RENDER_TIMES is 4 or 5).
    u64 (*gpu_busy)(void *context){};
    // The serial of the newest resolve whose bytes are in RAM (render_command::serial; retired in
    // order): pending resolves up to it are pending no more.
    u64 (*retired_serial)(void *context){};
    // Whether a job has finished (its batch retired, its resolves in RAM): not waited for.
    bool (*finished)(void *context, u64 job){};
    // Whether the render worker has recorded and submitted a job (its own part: the host GPU may
    // still be on it): not waited for.
    bool (*recorded)(void *context, u64 job){};
    // Whether the host GPU's device is lost (its driver or system reset it), with `why`: nothing is drawn after that. Not
    // waited for.
    bool (*lost)(void *context, char *why, size_t why_size){};
    // EDRAM as it stands written to `path` (edram_seeds, xenos_dump.h) once every job handed over is
    // done: a dump's seeds. Waited for; false with `why` where it could not be written.
    bool (*snapshot)(void *context, const char *path, char *why, size_t why_size){};
    // The scan-out's picture composed on the GPU, after every job handed over before it (from the
    // GPU's copy of the surface's memory where it holds one, else from RAM).
    present_result (*present)(void *context, const present_request &r){};
    // A picture composed and held (present_request::hold) shown now, or as soon as the GPU has made it. From any thread; it
    // waits for nothing (neither the render worker nor room in its queue). False where that picture is not there any more.
    bool (*show)(void *context, u64 ticket, u64 flips, u64 flip_at, u64 due, u64 frame){};
    // The newest composed picture's pixels (0xAARRGGBB) into `out`, `stride` pixels a row, black past
    // it; `wait`: the one presented last, waited for. False where none is ready.
    bool (*take_picture)(void *context, u32 *out, u32 stride, u32 width, u32 height, bool wait){};
    // Resolves kept on the GPU: the renderer's copies that overlap [begin, end) written into RAM
    // (after every job handed over before) and let go; [*out_begin, *out_end) the span they covered
    // (empty: none). Waited for.
    bool (*release_kept)(void *context, u32 begin, u32 end, u32 *out_begin, u32 *out_end, char *why, size_t why_size){};
    // Single pages of kept copies put into RAM, on the calling thread (any), neither the command processor's lock nor the
    // render worker waited for: those whose newest resolve (`serials`, by page) the GPU has finished. `done` says which;
    // each is the copy's no more (no release puts it into RAM again until a resolve writes it).
    // What keeps the others, in `wait_for`: 0 nothing that passes (a copy ending inside the page); TAKE_UNRECORDED a newest
    // resolve the render worker has not recorded yet; TAKE_PUT_OFF its conversion put off until something reads it
    // (kind::encode asks for it); else the submission still in flight, for wait_finished.
    static constexpr u64 TAKE_UNRECORDED = ~0ull, TAKE_PUT_OFF = ~0ull - 1;
    void (*take_back)(void *context, u8 *ram, const u32 *pages, const u64 *serials, u32 count, bool *done, u64 *wait_for){};
    // Waits for that submission alone, from any thread: false where it had not finished after `most_us`.
    bool (*wait_finished)(void *context, u64 submission, u32 most_us){};
    // The renderer counts occlusion queries' samples (render_command::count, query_write): it writes
    // each query block's running counts once the draws before it are done. Else the CP writes them.
    bool counts_samples{};
    // The renderer keeps the formats of texture_bc as blocks: they are counted so (texture_index).
    bool keeps_blocks{};
};

// Records the draw or resolve the register file describes (RB_MODECONTROL). `recorded` false where
// it has no effect (no colour written, no depth or stencil). False with `why` where the machine stops.
// dma_base and dma_size: VGT_DMA_BASE and VGT_DMA_SIZE, for indices from memory.
// The textures the renderer holds, as the command processor counts them: it alone decides what
// the renderer drops (drop_textures, applied after the batch that carries it), so a key found here
// is in the renderer's cache when the draw that names it is drawn. Kept under the GPU's lock.
struct texture_index {
    // What the renderer holds under a key: its bytes, its last use (`use`, counted up), and an index buffer's least and greatest
    // index (render_command::index_least).
    struct entry {
        u64 key{}, bytes{}, used{};
        u32 least{~0u}, most{};
    };
    // By key, open addressing in one array of 16 bytes a slot. An entry stays where it is until it is let go, and its memory
    // after that: whoever kept its address asks whether its key is still the one it knew (recent_key::held). No key is 0.
    class held_table {
    public:
        [[nodiscard]] entry *find(u64 key) {
            if (slots_.empty()) return nullptr;
            for (size_t i = home(key);; i = (i + 1) & mask_) {
                if (slots_[i].key == key) return &items_[slots_[i].at];
                if (!slots_[i].key) return nullptr;
            }
        }
        // A new one, or the one there.
        entry &at(u64 key) {
            if (entry *e = find(key)) return *e;
            if (2 * (size_ + 1) > slots_.size()) grow();
            u32 n = static_cast<u32>(items_.size());
            if (spare_.empty()) items_.emplace_back();
            else n = spare_.back(), spare_.pop_back();
            place(key, n), ++size_;
            entry &e = items_[n];
            e = {};
            e.key = key;
            return e;
        }
        void erase(u64 key) {
            if (slots_.empty()) return;
            size_t i = home(key);
            while (slots_[i].key != key) {
                if (!slots_[i].key) return;
                i = (i + 1) & mask_;
            }
            items_[slots_[i].at] = {}, spare_.push_back(slots_[i].at), --size_;
            // Those after it that would no longer be reached move back.
            for (size_t j = (i + 1) & mask_; slots_[j].key; j = (j + 1) & mask_)
                if (((j - home(slots_[j].key)) & mask_) >= ((j - i) & mask_)) slots_[i] = slots_[j], i = j;
            slots_[i] = {};
        }
        [[nodiscard]] size_t size() const { return size_; }
        template <typename F>
        void each(F &&f) const {
            for (const entry &e : items_)
                if (e.key) f(e);
        }

    private:
        struct slot {
            u64 key{};
            u32 at{};
        };
        [[nodiscard]] size_t home(u64 key) const { return static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> 20) & mask_; }
        void place(u64 key, u32 at) {
            size_t i = home(key);
            while (slots_[i].key) i = (i + 1) & mask_;
            slots_[i] = {key, at};
        }
        void grow() {
            std::vector<slot> old(std::max<size_t>(1024, 2 * slots_.size()));
            old.swap(slots_), mask_ = slots_.size() - 1;
            for (const slot &s : old)
                if (s.key) place(s.key, s.at);
        }
        std::vector<slot> slots_;
        std::deque<entry> items_;
        std::vector<u32> spare_;
        size_t size_{}, mask_{};
    };
    held_table held;
    u64 held_bytes{}, use{};
    // Keys by address and layout: a texture read again is not hashed again. With the RAM write log
    // (helpers/ram_write_log.h) a key stands while the log says its pages are unwritten since its
    // stamp; without it, only within a run of the ring (cleared then, and at each resolve).
    struct seen_key {
        u64 key{}, stamp{};
    };
    // seen_key by a region's 64-bit place (kept_one_key's `where`), open addressing in one array, cleared past `limit`
    // keys: a lookup is one miss where the node map's had been two or three (buffer_run holds up to a million, each a
    // miss to DRAM: the lookup ~8% of the command processor's thread in Red Dead Redemption's town). Its slots made at
    // the first key; twice the limit, a power of two.
    class seen_table {
    public:
        explicit seen_table(size_t limit) : limit_(limit) {}
        [[nodiscard]] const seen_key *find(u64 where) const {
            if (slots_.empty()) return nullptr;
            where = where ? where : NONZERO;
            for (size_t i = index(where);; i = (i + 1) & mask_) {
                const slot &s = slots_[i];
                if (s.where == where) return &s.value;
                if (!s.where) return nullptr;
            }
        }
        void put(u64 where, seen_key value) {
            if (slots_.empty()) {
                slots_.resize(std::bit_ceil(2 * limit_));
                mask_ = slots_.size() - 1;
                shift_ = 64 - static_cast<u32>(std::countr_zero(slots_.size()));
            }
            if (size_ >= limit_) clear();
            where = where ? where : NONZERO;
            for (size_t i = index(where);; i = (i + 1) & mask_) {
                slot &s = slots_[i];
                if (s.where == where || !s.where) {
                    size_ += !s.where;
                    s = {where, value};
                    return;
                }
            }
        }
        void clear() {
            if (size_) std::fill(slots_.begin(), slots_.end(), slot{});
            size_ = 0;
        }
        [[nodiscard]] size_t size() const { return size_; }

    private:
        static constexpr u64 NONZERO = 0x9E3779B97F4A7C15ull; // where 0 is (0 marks an empty slot)
        struct slot {
            u64 where{};
            seen_key value{};
        };
        [[nodiscard]] size_t index(u64 where) const { return static_cast<size_t>((where * 0xD6E8FEB86659FD93ull) >> shift_); }
        std::vector<slot> slots_;
        size_t size_{}, limit_, mask_{};
        u32 shift_{};
    };
    seen_table run{65536};
    // The RAM write log's session for this run of the ring: opened by its first texture.
    bool session_open{};
    // Textures hashed, kept by the log, and kept by it wrongly (XBOX360_VERIFY_WRITE_LOG).
    u64 hashed{}, log_kept{}, log_missed{};
    // kept_region_key's calls, their chunks (a large region's 64 KB pieces) and its time (the counter's ticks), for the profile.
    u64 key_calls{}, key_chunks{}, key_ticks{};
    // Keys the write log has vouched for, by region (kept_region_key's `where`), each good while the log's count of changes and
    // this index's of what it forgot stand: a picture asks for a key of the same few thousand regions tens of thousands of
    // times, and each had been looked up and its pages asked for one by one. XBOX360_RECENT_KEYS=0 (a test switch): none.
    // Where the log's count has moved on, the region's own pages are asked about, by its key's stamp (0: none; ask as before).
    // Two in a set, the newer first; a line of the cache each, with what the key leads to: a draw's buffer had been looked up
    // in this, in buffer_run (48 MB), in the held buffers' node map, and moved in a list of all of them.
    struct alignas(64) recent_key {
        u64 where{}, changes{~u64{}}, key{}, stamp{};
        entry *held{}; // what is held under the key its region was last asked for with (held_of), if its key is still that
        u32 bytes{}, forgotten{};
    };
    static constexpr u32 RECENT_SETS_LOG2 = 13;
    std::vector<recent_key> recent;
    // The entry of `table` under `key`, by the region's record where that knows it.
    static entry *held_of(held_table &table, u64 key, recent_key *region) {
        if (region && region->held && region->held->key == key) return region->held;
        entry *const e = table.find(key);
        if (region && e) region->held = e;
        return e;
    }
    u32 forgotten{};
    u64 key_recent{};
    // A scan's answer (fetched_extent: the least and greatest of a stream's component over a draw's vertices), good while the
    // write log vouches for the bytes scanned, as a region's key is (recent_key): by the stream, the component and the draw's
    // index range, two in a set. A mesh is drawn picture after picture with the same vertices, and each draw had scanned
    // them: 14% of the command processor's time on Rise of the Tomb Raider's ridge.
    struct known_extent {
        u64 where{}, changes{~u64{}}, stamp{};
        i64 least{}, most{};
        u32 forgotten{};
        bool known{};
    };
    static constexpr u32 EXTENT_SETS_LOG2 = 12;
    std::vector<known_extent> extents;
    u64 extents_scanned{}, extents_kept{};
    // What a fetch constant's texture comes to where its bytes are RAM's: their extent (its mips' too), its layout's hash and
    // what is held under the key it last had. A picture's thousands of draws name the same few hundred constants again and
    // again, and each had been worked out from its fields: a sixth of the command processor's time in Red Dead Redemption's
    // town. By the constant and the fetch's own dimension, one in a set.
    struct alignas(64) known_texture {
        std::array<u32, 6> words{};
        u32 bytes{}, mip_bytes{}; // (bytes 0: none here)
        u64 seed{};
        entry *held{}; // (if its key is still that)
        u32 map{};     // its texel_map in texel_maps, one on (0: none)
        u8 dimension{}, mip_count{};
        u64 epoch{}; // while this is the index's, it is what `held` holds, under its key (0: not known to be)
    };
    static_assert(sizeof(known_texture) == 64);
    // Moved on by whatever may change a known texture's answer: a store the write log saw, another pending resolve, a texture
    // let go. Between most draws nothing does, and each texture of each draw had asked the pending resolves, the log and the
    // regions' records again, waiting for memory each time.
    u64 epoch{1}, epoch_changes{~u64{}};
    u64 epoch_pending{};
    u64 epoch_now(u64 changes, u64 pending) {
        if (changes != epoch_changes || pending != epoch_pending) epoch_changes = changes, epoch_pending = pending, ++epoch;
        return epoch;
    }
    u64 known_asked{}, known_stood{}; // known textures looked up; those the epoch answered
    // Which bytes each shape of texture's texels come from (xenos_texture.h texel_map), by the shape's hash: made once each.
    std::deque<texel_map> texel_maps;
    std::unordered_map<u64, u32> texel_map_of; // (one on; 0: a shape whose bytes all count)
    // Textures the renderer lacked: their bytes copied for it.
    u64 textures_copied{}, texture_bytes_copied{};
    // Regions hashed by their texels' ranges alone.
    u64 ranges_hashed{};
    static constexpr u32 KNOWN_LOG2 = 12;
    std::vector<known_texture> known;
    known_texture &known_at(const u32 *words, u32 dimension) {
        if (known.empty()) known.resize(size_t{1} << KNOWN_LOG2);
        u64 w[3];
        __builtin_memcpy(w, words, sizeof w);
        return known[((w[0] ^ std::rotl(w[1] * 0x9E3779B97F4A7C15ull, 23) ^ w[2] * 0xC2B2AE3D27D4EB4Full ^ dimension) * 0xD6E8FEB86659FD93ull) >> (64 - KNOWN_LOG2)];
    }
    // What to drop first past the limit: (last use, key), the least first, each last use as it was when put here (a use since
    // is found as it comes up, and goes back in with that).
    std::priority_queue<std::pair<u64, u64>, std::vector<std::pair<u64, u64>>, std::greater<>> by_use;
    // What the picture it was made in and the next few used and none after (a film's planes, a table a game writes anew for each
    // picture: 940 MB of them at BioShock Infinite's title) goes before the limit asks for it, looked for every ONCE_AGE / 2
    // pictures. A picture is one of the guest's flips, or a resolve into its front buffer where it never flips (Just Cause 2,
    // Halo 3); `use` as each began tells a last use's. One that comes back once it was let go is left to the limit from then
    // on: a flipbook's would be decoded again each time round.
    static constexpr u64 ONCE = 5, ONCE_AGE = 16;
    std::deque<std::pair<u64, u64>> fresh; // key, the picture it was made in
    u64 picture{}, flips_seen{}, resolves_seen{};
    std::array<u64, 64> use_at{};
    std::vector<u64> let_go = std::vector<u64>(size_t{1} << 14); // keys, each in the place its low bits say
    void pictures_shown(u64 flips, u64 front_resolves) {
        const u64 by = std::max(flips - std::min(flips, flips_seen), front_resolves - std::min(front_resolves, resolves_seen));
        flips_seen = flips, resolves_seen = front_resolves;
        for (u64 n = 0; n < by; ++n) begin_picture();
    }
    void begin_picture() {
        use_at[++picture % use_at.size()] = use;
        if (picture % (ONCE_AGE / 2)) return;
        bool any = false;
        for (; !fresh.empty() && fresh.front().second + ONCE_AGE <= picture; fresh.pop_front()) {
            const auto [key, made] = fresh.front();
            const entry *const e = held.find(key);
            if (!e || e->used > use_at[(made + ONCE) % use_at.size()]) continue;
            held_bytes -= e->bytes;
            dropped.push_back(key);
            let_go[key % let_go.size()] = key;
            held.erase(key);
            any = true;
        }
        if (any) ++epoch;
        if (by_use.size() > 2 * held.size() + 4096) { // (those let go here are still in it)
            by_use = {};
            held.each([&](const entry &e) { by_use.emplace(e.used, e.key); });
        }
    }
    void hold(u64 key, u64 bytes) {
        auto &e = held.at(key);
        e.bytes = bytes, e.used = ++use;
        held_bytes += bytes;
        by_use.emplace(use, key);
        added.push_back(key);
        if (let_go[key % let_go.size()] != key) fresh.emplace_back(key, picture);
        if (const auto again = std::find(dropped.begin(), dropped.end(), key); again != dropped.end()) dropped.erase(again);
        while (held_bytes > LIMIT && held.size() > 1 && !by_use.empty()) {
            const auto [used, oldest] = by_use.top();
            const entry *const it = held.find(oldest);
            if (it && it->used == used && oldest == key) break;
            by_use.pop();
            if (!it) continue; // taken back
            if (it->used != used) {
                by_use.emplace(it->used, oldest);
                continue;
            }
            held_bytes -= it->bytes;
            dropped.push_back(oldest);
            held.erase(oldest);
            ++epoch;
        }
    }
    // Dropped since the last command recorded: carried by the next one.
    std::vector<u64> dropped;
    // Counted as held by the capture in progress (its bytes in its copy): taken back where that
    // capture is made again (needs_settle), its copy gone.
    std::vector<u64> added;
    // Vertex buffers kept the same way (copy_vertices): a draw copies a buffer's bytes only where the
    // renderer lacks them. A game draws the same buffers frame after frame (Tomb Raider's storm:
    // ~750 MB of vertex copies a gigabyte copied, ~30 MB of them distinct); every draw had copied
    // its own, on the device thread and again on the render worker. Their keys, the bytes they
    // hold, and those dropped and added as above.
    // They are many (tens of thousands: a draw's copy is the part of a buffer its indices reach): their
    // keys by place a map of their own, cleared past a million. What to drop first as the textures' (by_use):
    // a use is a number written, not a move in a list of them all (four or five waits for memory, twice a draw).
    held_table held_buffers;
    std::priority_queue<std::pair<u64, u64>, std::vector<std::pair<u64, u64>>, std::greater<>> buffers_by_use;
    u64 held_buffer_bytes{};
    std::vector<u64> buffers_dropped, buffers_added;
    static constexpr size_t BUFFER_RUN_LIMIT = size_t{1} << 20;
    seen_table buffer_run{BUFFER_RUN_LIMIT};
    // Keys seen once and not kept: a buffer is kept from its second sight. Dynamic vertex data
    // (rain, particles: new bytes every frame) is never drawn twice, and keeping each had made and
    // dropped a GPU buffer for it (Tomb Raider's storm: 122,000 in 17 s, the cache at its limit).
    std::unordered_set<u64> buffers_seen_once;
    // Vertex buffers kept by the RAM write log, and hashed.
    u64 buffers_kept{}, buffers_hashed{};
    static constexpr u64 BUFFER_LIMIT = u64{256} << 20;
    void touch_buffer(entry &e) { e.used = ++use; }
    // RAM may have changed where the log cannot say: every region's key made again at its next read.
    void forget_reads() {
        ++forgotten, ++epoch;
        run.clear();
        buffer_run.clear();
    }
    void take_back() {
        for (u64 key : added)
            if (const entry *e = held.find(key)) {
                held_bytes -= e->bytes;
                held.erase(key);
                ++epoch;
            }
        added.clear();
        for (u64 key : buffers_added)
            if (const entry *e = held_buffers.find(key)) {
                held_buffer_bytes -= e->bytes;
                held_buffers.erase(key);
            }
        buffers_added.clear();
    }
    // The decoded bytes the renderer may hold before the least recently used go.
    static constexpr u64 LIMIT = u64{1} << 30;
    bool blocks{}; // (renderer_port::keeps_blocks)
};

// Shapes the host has not (xenos_draw/shapes.inc): an initiator with a type the renderer draws; a line loop's indices as a strip's;
// an index of a buffer in memory.
[[nodiscard]] u32 plain_shape(u32 initiator);
[[nodiscard]] std::vector<u32> closed_loops(std::span<const u32> in, u32 reset);
[[nodiscard]] u32 index_at(std::span<const u8> bytes, u32 n, bool wide, u32 endian);
// A draw that can change nothing, by its registers alone: no stencil (its fail operations write too), and every pixel fails the depth test
// (never), or neither colour nor depth is written. Not one whose samples are counted or whose pixel shader writes memory.
[[nodiscard]] constexpr bool changes_nothing(u32 depth_control, u32 mode, u32 colour_mask, bool counted, bool writes_memory) {
    constexpr u32 STENCIL = 1, TEST = 2, TEST_AND_WRITE = 6, COLOUR_AND_DEPTH = 4, DEPTH_ALONE = 5;
    if ((depth_control & STENCIL) || counted || writes_memory || (mode != COLOUR_AND_DEPTH && mode != DEPTH_ALONE)) return false;
    const bool never = (depth_control & TEST) && !((depth_control >> 4) & 7);
    return never || ((depth_control & TEST_AND_WRITE) != TEST_AND_WRITE && (mode == DEPTH_ALONE || !(colour_mask & 0xffff)));
}
// A part of a tessellated draw: each point's r0.xyz and r1.xyz (xenos_tessellation.h), which its vertex shader fetches from `slot`, and
// its triangles' corners (at most 65,535). draw_as_patches: the next captures are of it, each a line loop's (12) initiator; null: none.
// `as`: its primitive type; no corners: the points in order (a rectangle list, each with its own index).
struct patches_draw {
    u32 slot{}, as{4}, point_words{6};
    std::vector<float> points;
    std::vector<u16> corners;
};
void draw_as_patches(const patches_draw *part);
// The capture just refused was of a rectangle list whose indices are in no order: to be drawn so. (Asked once.)
[[nodiscard]] bool rectangles_in_no_order();
constexpr u32 MADE_STREAM = 1; // a vertex fetch constant's first word for such a stream (type 1: no fetch constant's)
// A draw whose indices are in its packet, from `at` on in RAM (the words after its initiator: two 16-bit ones in each, the first in its low
// half, or one of 32 bits), as a draw with indices from memory: that initiator, VGT_DMA_BASE and VGT_DMA_SIZE. `swap` is the packet's.
struct packet_indices {
    u32 initiator{}, base{}, size{}, words{};
};
[[nodiscard]] constexpr packet_indices indices_in_packet(u32 initiator, u32 at, u32 swap) {
    const u32 count = initiator >> 16;
    return {initiator & ~0xc0u, at, count | (swap & 3) << 30, (initiator >> 11) & 1 ? count : (count + 1) / 2};
}

// `pending`: resolves not in RAM yet; where the command reads their bytes it is linked to their
// pictures or marked needs_settle (and not recorded). `textures`: the renderer's textures, where
// the command processor keeps count (a draw's copy is then made only of those it lacks).
// Draws captured so far, by the order XBOX360_EXTENT_LOG and XBOX360_TARGET_DUMP number them (a
// replay's results.txt gives each draw event its number so).
[[nodiscard]] long captured_draws();
// XBOX360_TARGET_DUMP's draws numbered from this captured draw on (as a dump's replay numbers them from its first).
void dump_draws_from(long draw);
bool capture(const u32 *file, const u8 *ram, u64 ram_size, const std::shared_ptr<const shader> &vs,
             const std::shared_ptr<const shader> &ps, u32 initiator, u32 dma_base, u32 dma_size, render_command &out,
             bool &recorded, char *why, size_t why_size, const pending_list *pending = nullptr,
             texture_index *textures = nullptr);
// A resolve's pair of formats goes by the general conversion. XBOX360_RESOLVE_GENERAL=1 (a test's): one with a path of its own too, whose
// bytes must come out the same.
[[nodiscard]] bool resolve_goes_general(const resolve_pair &p);
// A memory export for the GPU (render_command::kind::memory_export): the vertex shader's state and
// vertex streams as a draw's, the destination's bytes from `begin` (`bytes` long), the vertices
// `indices`. needs_settle where a stream or the destination is in a pending resolve. `keep`: its destination may stay in the
// renderer's GPU copy as a kept resolve's does (render_command::gpu_memory and chain set where it can: nothing but kept
// resolves pending there).
bool capture_export(const u32 *file, const u8 *ram, u64 ram_size, const std::shared_ptr<const shader> &vs, u32 initiator, u32 begin,
                    u32 bytes, std::vector<u32> indices, render_command &out, char *why, size_t why_size,
                    const pending_list *pending = nullptr, bool keep = false);

} // namespace XBOX360::XENOS
