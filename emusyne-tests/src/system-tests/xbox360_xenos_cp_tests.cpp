// Xenos's command processor (system/xbox360/gpu/xenos_cp.h), set up as the 1888 kernel sets it (a 32 KB
// ring, the read pointer written back with swap mode 2, the micro-engine released) and fed PM4
// packets as Direct3D writes them: register writes, an indirect buffer, MEM_WRITE, scratch
// writeback, a coherency request, and a WAIT_REG_MEM that holds the ring until memory changes.
#include <algorithm>
#include <bit>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "system/xbox360/gpu/xenos_cp.h"
#include "system/xbox360/gpu/xenos_dump.h"

namespace {

int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

namespace REG = XBOX360::XENOS::REG;
char why[240];
std::vector<u8> ram(1u << 20);
constexpr u32 RING = 0x10000, RPTR_AT = 0x8000, IB = 0x20000, SCRATCH = 0x9000;

void put(u32 at, u32 v) { // as the CPU stores it: big-endian
    for (u32 i = 0; i < 4; ++i) ram[at + i] = static_cast<u8>(v >> (24 - 8 * i));
}
u32 get(u32 at) { return u32{ram[at]} << 24 | u32{ram[at + 1]} << 16 | u32{ram[at + 2]} << 8 | ram[at + 3]; }

bool mmio(XBOX360::XENOS::core &cp, u32 index, u32 value) {
    bool handled = false;
    const bool ok = cp.mmio(index, true, value, handled, why, sizeof why);
    if (!ok) std::printf("refused: %s\n", why);
    return ok && handled;
}
u32 mmio_read(XBOX360::XENOS::core &cp, u32 index) {
    bool handled = false;
    u32 v = 0;
    if (!cp.mmio(index, false, v, handled, why, sizeof why)) std::printf("refused: %s\n", why);
    return v;
}

u32 type0(u32 reg, u32 count) { return ((count - 1) << 16) | reg; }
u32 type3(u32 op, u32 count) { return 0xc0000000u | ((count - 1) << 16) | (op << 8); }

// The pictures of surfaces resolved in EDRAM strips, each strip to its own first tile's address.
// Polygons drawn as their edges, by PA_SU_SC_MODE_CNTL (render_command::as_edges).
void polygon_mode_tests() {
    namespace X = XBOX360::XENOS;
    const auto edges = [](u32 mode, u32 prim) {
        X::render_command c;
        c.reg_of(X::CTX::PA_SU_SC_MODE_CNTL) = mode;
        c.initiator = prim;
        return c.as_edges();
    };
    constexpr u32 LINES = 1, TRIANGLES = 2, DUAL = 1 << 3;
    const auto faces = [](u32 front, u32 back) { return front << 5 | back << 8; };
    check(edges(0x0001012e, 4) && edges(0x0001012e, 6) && edges(0x0001012e, 13), "Far Cry Instincts Predator's lines");
    check(!edges(0x0001012e, 8) && !edges(0x0001012e, 1) && !edges(0x0001012e, 2), "not a rectangle list, points or lines");
    check(!edges(faces(LINES, LINES), 4), "only with the mode on");
    check(!edges(DUAL | faces(TRIANGLES, TRIANGLES), 4) && edges(DUAL | faces(0, 0), 4), "filled, and points as the edges");
    check(edges(DUAL | 2 | faces(LINES, TRIANGLES), 4) && !edges(DUAL | 2 | faces(TRIANGLES, LINES), 4), "the back faces culled: the front's kind");
    check(edges(DUAL | 1 | faces(TRIANGLES, LINES), 4) && !edges(DUAL | 1 | faces(LINES, TRIANGLES), 4), "the front faces culled: the back's kind");
}

// Shapes the host has not.

// Draws left out as they can change nothing (X::changes_nothing): depth control, mode, colour mask, counted, memory written.
void draws_that_change_nothing() {
    namespace X = XBOX360::XENOS;
    constexpr u32 BOTH = 4, DEPTH_ALONE = 5, NEVER = 0x00700702, NEVER_WRITING = 0x00700706, ALWAYS_WRITING = 0x00000076;
    check(X::changes_nothing(NEVER, DEPTH_ALONE, 0, false, false), "never, depth alone (Grand Theft Auto IV's)");
    check(X::changes_nothing(NEVER, BOTH, 0xffff, false, false) && X::changes_nothing(NEVER_WRITING, BOTH, 0xf, false, false), "never: no colour, no depth whatever is switched on");
    check(!X::changes_nothing(NEVER | 1, DEPTH_ALONE, 0, false, false), "never with the stencil on: its fail operations write");
    check(!X::changes_nothing(NEVER, DEPTH_ALONE, 0, true, false), "a draw whose samples are counted");
    check(!X::changes_nothing(NEVER, DEPTH_ALONE, 0, false, true), "one whose pixel shader writes memory");
    check(!X::changes_nothing(ALWAYS_WRITING, DEPTH_ALONE, 0, false, false), "a clear of the depth");
    check(X::changes_nothing(0x00000072, DEPTH_ALONE, 0xf, false, false) && X::changes_nothing(0, BOTH, 0, false, false), "neither colour nor depth written");
    check(!X::changes_nothing(0, BOTH, 0x8, false, false) && !X::changes_nothing(0x00000072, BOTH, 0x0f00, false, false), "one component of one target written");
    check(!X::changes_nothing(NEVER, 6, 0, false, false) && !X::changes_nothing(0, 0, 0, false, false), "a resolve, and a mode not known: left alone");
}

void shape_tests() {
    namespace X = XBOX360::XENOS;
    const auto draw = [](u32 prim, u32 count) { return count << 16 | 2 << 6 | prim; }; // (its indices its corners' numbers)
    check(X::plain_shape(draw(14, 8)) == draw(6, 8) && X::plain_shape(draw(14, 7)) == draw(6, 6), "a quad strip, and one with a corner too many");
    check(X::plain_shape(draw(15, 5)) == draw(5, 5), "a polygon");
    check(X::plain_shape(draw(13, 10)) == draw(13, 8) && X::plain_shape(draw(8, 5)) == draw(8, 3) && X::plain_shape(draw(8, 2)) == draw(8, 0), "what lacks corners");
    bool same = true;
    for (const u32 prim : {1, 2, 3, 4, 5, 6, 7, 12, 16}) same &= X::plain_shape(draw(prim, 7) | 1 << 11) == (draw(prim, 7) | 1 << 11);
    check(same && X::plain_shape(draw(13, 8)) == draw(13, 8) && X::plain_shape(draw(8, 3)) == draw(8, 3), "others as they are");
    using list = std::vector<u32>;
    check(X::closed_loops(list{4, 5, 6}, ~0u) == list{4, 5, 6, 4}, "a line loop");
    check(X::closed_loops(list{1, 2, 3, 99, 7, 8, 99, 5, 99}, 99) == list{1, 2, 3, 1, 99, 7, 8, 7}, "loops with a reset index, one of a single corner");
    check(X::closed_loops(list{}, ~0u).empty() && X::closed_loops(list{3}, ~0u).empty(), "nothing to close");
    const std::vector<u8> halves{0, 1, 0, 2, 0, 3}, words{0xff, 0, 0, 1, 0, 0, 1, 2};
    check(X::index_at(halves, 0, false, 1) == 1 && X::index_at(halves, 1, false, 1) == 2 && X::index_at(halves, 2, false, 1) == 3, "16-bit indices, swapped in halves");
    check(X::index_at(words, 0, true, 2) == 1 && X::index_at(words, 1, true, 2) == 0x102, "32-bit indices, 24 bits of them");
}

void strip_tests() {
    using namespace XBOX360::XENOS;
    constexpr u32 AT = 0x13884000, BAND = 11 * 40 * 4096; // 352 rows of a surface 1280 wide
    const auto resolve = [](std::vector<pending_surface> &list, u32 at, u32 pitch, u32 height, u32 w, u32 h, bool band = false) {
        pending_surface p;
        const u32 across = pitch / 32;
        p.begin = at, p.end = at + (((h + 31) / 32 - 1) * across + (band ? across : (w + 31) / 32)) * 4096;
        p.pitch = pitch, p.height = height, p.rect_w = w, p.rect_h = h, p.endian = 2, p.picture = p.kept = p.gpu = true;
        const strip_place strip = place_strip(list, p);
        note_rects(list, p, strip);
        std::erase_if(list, [&](const pending_surface &q) { return q.begin == at; });
        list.push_back(p);
        return strip;
    };
    const auto linked = [](const std::vector<pending_surface> &list, u32 at, u32 w, u32 h) {
        const auto q = std::find_if(list.rbegin(), list.rend(), [&](const pending_surface &p) { return p.begin == at; });
        return q != list.rend() && q->rects_n && rects_cover(*q, w, h);
    };
    {
        std::vector<pending_surface> list;
        resolve(list, AT, 1280, 704, 1280, 352);
        check(!linked(list, AT, 1280, 704), "strips: the first alone is not the surface");
        const strip_place second = resolve(list, AT + BAND, 1280, 704, 1280, 352);
        check(second.of == AT + 1 && !second.x && second.y == 352, "strips: one under the other");
        check(linked(list, AT, 1280, 704), "strips: both are the surface");
        auto over = list;
        resolve(over, AT + BAND + 0x40000, 640, 64, 640, 64);
        check(!linked(over, AT, 1280, 704), "strips: another resolve over the second alone");
        over = list;
        written_over(over, AT + BAND + 0x40000, AT + BAND + 0x41000);
        check(!linked(over, AT, 1280, 704), "strips: a write over the second alone");
        over = list;
        resolve(over, AT, 1280, 704, 1280, 352);
        check(linked(over, AT, 1280, 704), "strips: the first again, the second still there");
        resolve(over, AT + BAND + 0x40000, 640, 64, 640, 64);
        check(!linked(over, AT, 1280, 704), "strips: the first again, then another resolve over the second alone");
        over = list;
        resolve(over, AT + 2 * BAND, 640, 64, 640, 64);
        check(linked(over, AT, 1280, 704), "strips: another resolve behind the surface");
    }
    {
        // Side by side, three surfaces one behind the other (Far Cry 3's).
        std::vector<pending_surface> list;
        for (u32 n = 0; n < 3; ++n) resolve(list, AT + n * 2 * BAND, 1280, 704, 864, 704);
        for (u32 n = 0; n < 3; ++n) {
            const strip_place second = resolve(list, AT + n * 2 * BAND + 27 * 4096, 1280, 704, 416, 704, n == 2);
            check(second.of == AT + n * 2 * BAND + 1 && second.x == 864 && !second.y, "strips: side by side");
        }
        for (u32 n = 0; n < 3; ++n) check(linked(list, AT + n * 2 * BAND, 1280, 704), "strips: each surface behind the other");
        resolve(list, AT + 6 * BAND, 640, 352, 640, 352);
        check(linked(list, AT + 4 * BAND, 1280, 704), "strips: another resolve in the rest of the last one's band");
        check(!resolve(list, AT + 27 * 4096, 1312, 704, 416, 704).of, "strips: another pitch");
        check(!linked(list, AT, 1280, 704), "strips: another pitch over the second alone");
    }
    {
        // A whole surface, then more small parts of it than are kept apart: whole still. Without it they are not the surface.
        const auto part = [](std::vector<pending_surface> &list, u32 x, u32 y, u32 w, u32 h) {
            pending_surface p;
            p.begin = AT, p.end = AT + 11 * 20 * 4096;
            p.pitch = 640, p.height = 352, p.rect_x = x, p.rect_y = y, p.rect_w = w, p.rect_h = h, p.endian = 2, p.picture = p.kept = p.gpu = true;
            note_rects(list, p, {});
            std::erase_if(list, [&](const pending_surface &q) { return q.begin == p.begin; });
            list.push_back(p);
        };
        std::vector<pending_surface> list, parts;
        part(list, 0, 0, 640, 352);
        for (u32 n = 0; n < 20; ++n) part(list, n * 32, n % 5 * 64, 32, 64), part(parts, n * 32, n % 5 * 64, 32, 64);
        check(linked(list, AT, 640, 352), "parts: a surface resolved whole, then twenty parts of it again");
        check(!linked(parts, AT, 640, 352), "parts: the twenty parts alone");
        for (u32 n = 0; n < 4; ++n) part(parts, n % 2 * 320, n / 2 * 176, 320, 176);
        check(linked(parts, AT, 640, 352), "parts: its four quarters over them");
        written_over(list, AT + 4096, AT + 8192);
        check(!linked(list, AT, 640, 352), "parts: a write over it");
        // One resolved in part within what a larger surface of another kind left there: the rest is that surface's.
        constexpr u32 WHOLE = 11 * 20 * 4096; // 640x352 of 4 bytes a texel
        u64 serial = 0;
        const auto put = [&](std::vector<pending_surface> &list, u32 at, u32 end, u32 pitch, u32 w, u32 h, bool mixed = false) {
            pending_surface p;
            p.begin = at, p.end = end, p.serial = ++serial, p.mixed = mixed;
            p.pitch = pitch, p.height = 352, p.rect_w = w, p.rect_h = h, p.endian = 2, p.picture = p.kept = p.gpu = true;
            note_rects(list, p, {});
            std::erase_if(list, [&](const pending_surface &q) { return q.begin == p.begin; });
            list.push_back(p);
        };
        const auto left = [](const std::vector<pending_surface> &list) {
            const auto q = std::find_if(list.rbegin(), list.rend(), [](const pending_surface &p) { return p.begin == AT; });
            return q != list.rend() && !rects_cover(*q, 640, 352) && rest_is_anothers(list, *q);
        };
        std::vector<pending_surface> over;
        put(over, AT, AT + WHOLE, 640, 424, 96);
        check(!left(over), "leftovers: nothing known under it");
        put(over, AT - WHOLE, AT + WHOLE, 640, 640, 352); // (8 bytes a texel)
        check(!left(over), "leftovers: the other surface came after it");
        put(over, AT, AT + WHOLE, 640, 424, 96);
        check(left(over), "leftovers: a part over another surface's");
        put(over, AT, AT + WHOLE, 640, 416, 192);
        check(left(over), "leftovers: a second part");
        auto then = over;
        put(then, AT + WHOLE - 4096, AT + WHOLE, 32, 32, 32);
        check(!left(then), "leftovers: a third surface over the rest");
        then = over;
        put(then, AT, AT + WHOLE, 640, 32, 32, true);
        put(then, AT, AT + WHOLE, 640, 64, 32);
        check(!left(then), "leftovers: the CPU's bytes among them");
        then.clear();
        put(then, AT - WHOLE, AT + WHOLE, 640, 640, 176); // (its own rows not all written)
        put(then, AT, AT + WHOLE, 640, 424, 96);
        check(!left(then), "leftovers: the other surface written in part");
        then.clear();
        put(then, AT - WHOLE, AT, 640, 640, 352);
        put(then, AT, AT + WHOLE, 640, 424, 96);
        check(!left(then), "leftovers: the other surface ends before it");
    }
}

// The core's list of what is pending, private: a memory export put there without the draw and the renderer one takes.
template <auto MEMBER> struct pending_of {
    friend XBOX360::XENOS::pending_list &pending_in(XBOX360::XENOS::core &cp) { return cp.*MEMBER; }
};
XBOX360::XENOS::pending_list &pending_in(XBOX360::XENOS::core &cp);
template struct pending_of<&XBOX360::XENOS::core::pending>;

} // namespace

// Indices in the draw packet itself: the same ones, in their order, read from the packet's place in RAM as an index buffer's are.
void packet_index_tests() {
    using namespace XBOX360::XENOS;
    constexpr u32 AT = 0x7000;
    const auto read = [](const packet_indices &p, u32 n) {
        return index_at({ram.data() + p.base, 4 * size_t{p.words}}, n, (p.initiator >> 11) & 1, p.size >> 30);
    };
    put(AT, 2u << 16 | 7), put(AT + 4, 65000u << 16 | 3), put(AT + 8, 5);
    const packet_indices narrow = indices_in_packet(5u << 16 | 1u << 6 | 4, AT, 2);
    check(narrow.words == 3 && narrow.base == AT && (narrow.size & 0xffffff) == 5 && (narrow.initiator & 0xc0) == 0 && (narrow.initiator & 0x3f) == 4, "a packet's 16-bit indices");
    check(read(narrow, 0) == 7 && read(narrow, 1) == 2 && read(narrow, 2) == 3 && read(narrow, 3) == 65000 && read(narrow, 4) == 5, "the low half's first");
    put(AT, 0x00012345), put(AT + 4, 9);
    const packet_indices wide = indices_in_packet(2u << 16 | 1u << 11 | 1u << 6 | 4, AT, 2);
    check(wide.words == 2 && read(wide, 0) == 0x12345 && read(wide, 1) == 9, "a packet's 32-bit indices");
}

int main() {
    packet_index_tests();
    polygon_mode_tests();
    shape_tests();
    draws_that_change_nothing();
    strip_tests();
    XBOX360::XENOS::core cp;
    cp.reset();
    cp.port.ram = ram.data();
    cp.port.ram_size = ram.size();

    // The kernel's ring set-up (its values as the CPU wrote them).
    check(mmio(cp, REG::CP_RB_CNTL, 0x80000000u) && mmio(cp, REG::CP_RB_RPTR_WR, 0) && mmio(cp, REG::CP_RB_WPTR, 0), "the pointers reset");
    check(mmio(cp, REG::CP_RB_CNTL, 0x0002000c) && mmio(cp, REG::CP_RB_BASE, RING) && mmio(cp, REG::CP_RB_RPTR_ADDR, RPTR_AT | 2),
          "the ring and its writeback set");
    check(mmio(cp, REG::CP_ME_CNTL, 0x0000ffff), "the micro-engine released");

    // Register writes, scratch writeback, a memory write and an indirect buffer.
    u32 n = 0;
    auto ring = [&](u32 v) { put(RING + 4 * n++, v); };
    ring(type0(REG::SCRATCH_ADDR, 1)); ring(SCRATCH);
    ring(type0(REG::SCRATCH_UMSK, 1)); ring(0x4);
    ring(type0(REG::SCRATCH_REG0 + 2, 1)); ring(0x12345678);
    ring(type3(0x3d, 3)); ring(0x4000 | 2); ring(0xcafef00d); ring(0x0badbeef); // MEM_WRITE, 8-in-32
    put(IB, type0(0x2000, 2)); put(IB + 4, 7); put(IB + 8, 9);
    ring(type3(0x3f, 2)); ring(IB); ring(3);                                     // INDIRECT_BUFFER
    ring(type0(REG::COHER_STATUS_HOST, 1)); ring(0x83000000u);
    check(mmio(cp, REG::CP_RB_WPTR, n), "the ring runs");
    check(get(SCRATCH + 8) == 0x12345678, "scratch register 2 written back");
    check(get(0x4000) == 0xcafef00d && get(0x4004) == 0x0badbeef, "MEM_WRITE writes big-endian with mode 2");
    check(cp.file[0x2000] == 7 && cp.file[0x2001] == 9, "the indirect buffer's registers written");
    check(!(cp.file[REG::COHER_STATUS_HOST] & 0x80000000u), "the coherency request done at once");
    check(mmio_read(cp, REG::CP_RB_RPTR) == n && get(RPTR_AT) == n, "the read pointer at the write pointer, and written back");
    check(cp.idle(), "idle");

    // A WAIT_REG_MEM on memory holds the ring until the word changes.
    put(0x5000, 0);
    ring(type3(0x3c, 5)); ring(0x13); ring(0x5000 | 2); ring(1); ring(0xffffffffu); ring(0x10); // memory == 1
    ring(type0(0x2002, 1)); ring(5);
    check(mmio(cp, REG::CP_RB_WPTR, n), "the wait written");
    check(!cp.idle() && cp.file[0x2002] == 0, "the ring held at the wait");
    check(cp.retry(why, sizeof why) && !cp.idle(), "still held while memory differs");
    put(0x5000, 1);
    check(cp.retry(why, sizeof why) && cp.idle() && cp.file[0x2002] == 5, "the wait passes once memory matches");

    // A WAIT_REG_MEM inside an indirect buffer holds the buffer; the ring goes on after it, and the
    // buffer's rest runs first once memory matches.
    put(0x5000, 0);
    put(IB + 0x100, type3(0x3c, 5)); put(IB + 0x104, 0x13); put(IB + 0x108, 0x5000 | 2); put(IB + 0x10c, 2);
    put(IB + 0x110, 0xffffffffu); put(IB + 0x114, 0x10);
    put(IB + 0x118, type0(0x2003, 1)); put(IB + 0x11c, 6);
    ring(type3(0x3f, 2)); ring(IB + 0x100); ring(8);
    ring(type0(0x2004, 1)); ring(7);
    check(mmio(cp, REG::CP_RB_WPTR, n), "the buffer's wait written");
    check(!cp.idle() && cp.file[0x2003] == 0 && cp.file[0x2004] == 0, "the buffer held at its wait, the ring too");
    put(0x5000, 2);
    check(cp.retry(why, sizeof why) && cp.idle() && cp.file[0x2003] == 6 && cp.file[0x2004] == 7,
          "the buffer's rest, then the ring's, once memory matches");

    // A wait in a buffer that a buffer called (Goat Simulator's): the inner one's rest, then the outer one's, which may wait too,
    // then the ring's.
    {
        u32 at = IB + 0x200;
        const auto buffer = [&](std::initializer_list<u32> words) {
            const u32 from = at;
            for (const u32 v : words) put(at, v), at += 4;
            return from;
        };
        constexpr u32 INNER = 0x5010, OUTER = 0x5014, FIRST = 0x2000;
        put(INNER, 0), put(OUTER, 0);
        for (u32 k = 0; k < 5; ++k) cp.file[FIRST + k] = 0;
        const u32 inner = buffer({type0(FIRST + 1, 1), 1, type3(0x3c, 5), 0x13, INNER | 2, 1, 0xffffffffu, 0x10, type0(FIRST + 2, 1), 2});
        const u32 inner_words = (at - inner) / 4;
        const u32 outer = buffer({type0(FIRST, 1), 1, type3(0x3f, 2), inner, inner_words, type3(0x3c, 5), 0x13, OUTER | 2, 1, 0xffffffffu, 0x10,
                                  type0(FIRST + 3, 1), 3});
        ring(type3(0x3f, 2)); ring(outer); ring((at - outer) / 4);
        ring(type0(FIRST + 4, 1)); ring(4);
        const auto written = [&](u32 count) {
            for (u32 k = 0; k < 5; ++k)
                if ((cp.file[FIRST + k] != 0) != (k < count)) return false;
            return true;
        };
        check(mmio(cp, REG::CP_RB_WPTR, n) && !cp.idle() && written(2), "a wait two buffers deep holds both and the ring");
        check(cp.retry(why, sizeof why) && !cp.idle() && written(2), "and still does");
        put(INNER, 1);
        check(cp.retry(why, sizeof why) && !cp.idle() && written(3), "past it the outer buffer's own wait holds");
        put(OUTER, 1);
        check(cp.retry(why, sizeof why) && cp.idle() && written(5), "then the rest, in its order");
        put(INNER, 0), put(OUTER, 1);
        ring(type3(0x3f, 2)); ring(outer); ring((at - outer) / 4);
        check(mmio(cp, REG::CP_RB_WPTR, n) && !cp.idle(), "the same again");
        put(INNER, 1);
        check(cp.retry(why, sizeof why) && cp.idle(), "the outer one's wait passing at once");
    }

    // Occlusion queries with a renderer still at work (its jobs finished up to `gpu_done`). Direct3D marks a query's end
    // block (0xFFFFFEED) by MEM_WRITE, then has the GPU write its counts there: the mark must be in RAM before them, however
    // late the CP's writes are made. After them, the query reads unfinished for ever and the game waits on it.
    {
        static u64 jobs = 0, gpu_done = 0;
        auto &r = cp.renderer;
        r.flush = [](void *, XBOX360::XENOS::command_list &commands) { commands.clear(); return ++jobs; };
        r.finished = [](void *, u64 job) { return job <= gpu_done; };
        r.settle = [](void *, u64, u8 *, u64, char *, size_t) { gpu_done = jobs; return true; };
        r.counts_samples = true;
        cp.async_resolves = true;
        constexpr u32 BEGIN = 0x6000, END = 0x6020, MARK = 0xfffffeedu, FENCE = 0x6100;
        const auto query = [&](u32 block) { ring(type0(0x2325, 1)); ring(block | 2); ring(type3(0x5b, 1)); ring(0x15); };
        const auto write = [&](u32 at, u32 v) { ring(type3(0x3d, 2)); ring(at | 2); ring(v); };
        query(BEGIN);
        write(FENCE, 1); // after the first query's counts: waits for them
        write(END + 16, MARK);
        query(END);
        write(FENCE + 4, 1);
        check(mmio(cp, REG::CP_RB_WPTR, n), "two queries in the ring");
        check(get(FENCE) == 0, "a fence waits for the query before it");
        check(get(END + 16) == MARK, "a query's mark is in RAM before the GPU may write its counts");
        put(END + 16, 123); // the GPU's count
        gpu_done = jobs;
        check(cp.retry(why, sizeof why), "the GPU done");
        check(get(FENCE) == 1 && get(FENCE + 4) == 1, "the fences written once it is");
        check(get(END + 16) == 123, "and nothing written over the count");
        // Words made leave the list of those to come: a poll of one the CPU has changed since reads RAM.
        query(BEGIN);
        write(FENCE, 5);
        check(mmio(cp, REG::CP_RB_WPTR, n), "a fence behind a query");
        gpu_done = jobs;
        check(cp.retry(why, sizeof why) && get(FENCE) == 5, "written");
        put(FENCE, 0);
        ring(type3(0x3c, 5)); ring(0x13); ring(FENCE | 2); ring(5); ring(0xffffffffu); ring(0x10);
        ring(type0(0x2005, 1)); ring(1);
        check(mmio(cp, REG::CP_RB_WPTR, n) && !cp.idle() && cp.file[0x2005] == 0, "a wait on a word the CPU took back holds");
        put(FENCE, 5);
        check(cp.retry(why, sizeof why) && cp.idle() && cp.file[0x2005] == 1, "until it is there again");
        cp.async_resolves = false;
    }

    // A game whose pictures go straight into the buffer on screen: its waits do not pass with two of them still at the GPU, but for
    // a while at most.
    {
        static u64 handed = 0, drawn = 0, clock = 1000;
        const auto port_was = cp.port;
        cp.renderer.flush = [](void *, XBOX360::XENOS::command_list &commands) { commands.clear(); return ++handed; };
        cp.renderer.finished = [](void *, u64 job) { return job <= drawn; };
        cp.port.gpu_clocks = [](void *) { return clock; };
        handed = cp.jobs_handed(), drawn = handed;
        cp.async_resolves = true;
        constexpr u32 CALLED = 0x6200;
        put(CALLED, 0);
        u32 pictures = 0;
        // Each: the picture, a job, then the wait for the swap's callback, which has been.
        const auto picture = [&] {
            cp.picture_recorded();
            ring(type0(0x2325, 1)); ring(0x6000 | 2); ring(type3(0x5b, 1)); ring(0x15); // (a query's counts: the job)
            ring(type3(0x3c, 5)); ring(0x13); ring(CALLED | 2); ring(0); ring(0xffffffffu); ring(0x10);
            ring(type0(0x2005, 1)); ring(100 + ++pictures);
            return mmio(cp, REG::CP_RB_WPTR, n);
        };
        const auto past = [&] { return cp.idle() && cp.file[0x2005] == 100 + pictures; };
        const auto blank = [&] { cp.frame.fetch_add(1); };
        cp.frame = 100;
        check(picture() && past(), "a picture ahead of the GPU");
        blank();
        check(picture() && !past(), "the second's wait holds while the first is not drawn");
        check(cp.retry(why, sizeof why) && !past(), "and still does");
        ++drawn;
        check(cp.retry(why, sizeof why) && past(), "until it is");
        blank();
        check(picture() && !past(), "the third's holds for the second");
        clock += 30'000'000;
        check(cp.retry(why, sizeof why) && past(), "but not for ever");
        // Its wait two buffers deep.
        {
            cp.picture_recorded();
            ring(type0(0x2325, 1)); ring(0x6000 | 2); ring(type3(0x5b, 1)); ring(0x15);
            put(IB + 0x400, type3(0x3f, 2)); put(IB + 0x404, IB + 0x440); put(IB + 0x408, 6);
            put(IB + 0x440, type3(0x3c, 5)); put(IB + 0x444, 0x13); put(IB + 0x448, CALLED | 2); put(IB + 0x44c, 0); put(IB + 0x450, 0xffffffffu); put(IB + 0x454, 0x10);
            ring(type3(0x3f, 2)); ring(IB + 0x400); ring(3);
            ring(type0(0x2005, 1)); ring(100 + ++pictures);
            check(mmio(cp, REG::CP_RB_WPTR, n) && !past(), "a picture's wait two buffers deep holds");
            drawn = handed;
            check(cp.retry(why, sizeof why) && past(), "and passes");
        }
        drawn = handed + 100; // a GPU faster than the display
        check(picture() && past() && picture() && past() && picture() && past(), "none for a GPU that is done");
        // A frame limit: no more pictures than vertical blanks.
        cp.picture_blanks = 1;
        blank(), blank();
        check(picture() && past() && picture() && past(), "with a limit, two in a blank");
        for (u32 k = 0; k < 3; ++k) {
            check(picture() && !past() && cp.retry(why, sizeof why) && !past(), "one more than the display shows holds");
            blank();
            check(cp.retry(why, sizeof why) && past(), "for its vertical blank");
        }
        for (u32 k = 0; k < 5; ++k) blank();
        check(picture() && past() && picture() && past() && picture() && !past(), "after blanks without one, two and no more");
        blank();
        check(cp.retry(why, sizeof why) && past(), "and one a blank from there");
        for (u32 k = 0; k < 20; ++k) check((blank(), picture()) && past(), "a game that paces itself never waits");
        cp.frame = 7;
        check(picture() && past(), "none with the count gone back");
        // One every two (30 a second).
        cp.picture_blanks = 2;
        cp.frame = 200;
        check(picture() && past(), "one every two blanks");
        u32 passed = 0;
        for (u32 k = 0, held = 0; k < 20; ++k) {
            if (!held) picture();
            else cp.retry(why, sizeof why);
            held = !past();
            passed += !held;
            blank();
        }
        check(passed == 10, "ten in twenty");
        cp.retry(why, sizeof why), blank(), blank(), cp.retry(why, sizeof why);
        cp.picture_blanks = 0;
        check(past() && picture() && past() && picture() && past() && picture() && past(), "and no limit again");
        cp.async_resolves = false;
        cp.port = port_was;
    }

    // Constants loaded from memory an export has still to write: each is the export's once that has landed, but those a packet has
    // written since keep what it wrote, however it came: many words in place, or one register alone.
    {
        static u64 retired = 0;
        cp.renderer.retired_serial = [](void *) { return retired; };
        constexpr u32 EXPORTED = 0x7000, WORDS = 8, CONSTANTS = 0x4000, ONE_REGISTER = 0x8000;
        const auto load = [&](u32 from, u32 first) { ring(type3(0x2f, 3)); ring(from); ring(first); ring(WORDS); }; // LOAD_ALU_CONSTANT
        ring(type0(CONSTANTS, WORDS)); // (each reported as written: from here on the command processor's shorter ways)
        for (u32 k = 0; k < WORDS; ++k) ring(k);
        check(mmio(cp, REG::CP_RB_WPTR, n), "constants written");
        XBOX360::XENOS::pending_surface p;
        p.serial = 1u << 20, p.begin = EXPORTED, p.end = EXPORTED + 4 * WORDS, p.exported = true;
        pending_in(cp).push_back(p);
        load(EXPORTED, 0);
        ring(type0(CONSTANTS + 1, 2)); ring(101); ring(102);
        ring(type0(CONSTANTS + 5, 1) | ONE_REGISTER); ring(105);
        check(mmio(cp, REG::CP_RB_WPTR, n) && cp.idle(), "constants of an export to come loaded, three written over them");
        for (u32 k = 0; k < WORDS; ++k) put(EXPORTED + 4 * k, 200 + k);
        retired = p.serial; // the export has landed: seen at the next load from there
        load(EXPORTED, 0x100);
        check(mmio(cp, REG::CP_RB_WPTR, n) && cp.idle(), "loaded again once it has landed");
        check(cp.file[CONSTANTS] == 200 && cp.file[CONSTANTS + 3] == 203 && cp.file[CONSTANTS + 7] == 207, "a constant loaded before is the export's");
        check(cp.file[CONSTANTS + 1] == 101 && cp.file[CONSTANTS + 2] == 102, "one written since in a run of words keeps its value");
        check(cp.file[CONSTANTS + 5] == 105, "one written since by itself keeps its value");
        check(cp.file[CONSTANTS + 0x100] == 200 && cp.file[CONSTANTS + 0x107] == 207, "the later load is RAM's");
        cp.renderer.retired_serial = nullptr;
    }

    // A capture of whole pictures ends once two more than asked for are shown, however long each takes, or where none is shown.
    {
        const auto path = std::filesystem::temp_directory_path() / "emusyne_capture_end_test.x3d";
        {
            using XBOX360::XENOS::dump_writer;
            dump_writer d;
            std::string error;
            check(d.open(path.string(), 100, 0, {}, REG::REGISTER_COUNT, error), "a capture opens");
            d.pictures = 3, d.seeded = true, d.shown_from = d.shown_last = 7, d.frame_from = 100;
            bool early = false;
            for (u64 frame = 100, shown = 7; shown < 12; frame += 70, ++shown) early = early || d.pictures_over(frame, shown);
            check(!early, "a capture lasts through slow pictures");
            check(d.pictures_over(450, 12), "until two more than asked for are shown");
            d.shown_from = d.shown_last = 7, d.frame_from = 100;
            check(!d.pictures_over(100 + dump_writer::PICTURE_WAIT - 1, 7) && d.pictures_over(100 + dump_writer::PICTURE_WAIT, 7),
                  "a capture ends where no picture is shown");
        }
        std::error_code gone;
        std::filesystem::remove(path, gone);
    }

    // Reads with a key: the same one again is the blob written before, whatever RAM holds by then; a new key's bytes are
    // written; one that meets a pending resolve's destination keeps its parts outside it.
    {
        namespace X = XBOX360::XENOS;
        const auto path = std::filesystem::temp_directory_path() / "emusyne_capture_keyed_test.x3d";
        std::vector<u8> memory(1 << 16, 1);
        std::vector<u32> registers(REG::REGISTER_COUNT);
        {
            X::dump_writer d;
            std::string error;
            check(d.open(path.string(), 0, 0, {}, REG::REGISTER_COUNT, error), "a keyed capture opens");
            const auto event = [&](u64 key, const std::vector<std::pair<u32, u32>> &owned) {
                d.set_ram(memory.data(), memory.size());
                d.begin(0, registers.data(), {}, {}, 0, 0, 0, 0);
                X::note_read_keyed(0x1000, 0x800, key);
                X::note_read_keyed(0x1000, 0x800, key);
                X::note_read(0x4000, 16);
                d.finish(memory.data(), memory.size(), true, nullptr, owned);
            };
            event(5, {});
            memory[0x1000] = 2;
            event(5, {});
            event(6, {});
            event(6, {{0x1400, 0x100}});
        }
        X::dump_file r;
        std::string error;
        check(r.load(path.string(), error) && r.events.size() == 4, "a keyed capture loads");
        if (r.events.size() == 4) {
            const auto first = [&](size_t n) -> const X::dump_event::read & { return r.events[n].reads.front(); };
            check(r.events[0].reads.size() == 2 && first(0).address == 0x1000 && first(0).bytes == 0x800, "a keyed read once an event");
            check(first(1).blob == first(0).blob && r.blobs[first(0).blob][0] == 1, "the same key is the same bytes");
            check(first(2).blob != first(0).blob && r.blobs[first(2).blob][0] == 2, "a new key's bytes are read");
            const auto &cut = r.events[3].reads;
            check(cut.size() == 3 && cut[0].bytes == 0x400 && cut[1].address == 0x1500 && cut[1].bytes == 0x300, "a pending destination is left out");
        }
        std::error_code gone;
        std::filesystem::remove(path, gone);
    }

    // Where a game's pictures end, learned from its flips: by the last resolve into a display buffer before it is shown.
    {
        namespace X = XBOX360::XENOS;
        constexpr u32 A = 0x14b58000, B = 0x147c0000, C = 0x15000000, SIZE = 0x398000, SCRATCH = 0x10000000;
        // Far Cry 3's picture: a G-buffer resolve elsewhere, depth into the display buffer in two tiles, the picture over them;
        // the flip comes after the next picture's first resolve.
        const auto run = [&](std::vector<u32> buffers, bool twice, u32 most) {
            X::picture_ends ends;
            std::vector<u32> found;
            u64 flips = 7;
            u32 display = buffers.back(), at = 0;
            const auto resolve = [&](u32 base, u32 bytes, u32 how) {
                ends.flipped(flips, display, SIZE);
                if (ends.resolved({base, bytes, how})) found.push_back(at);
                ++at;
            };
            for (u32 picture = 0; picture < most; ++picture) {
                const u32 to = buffers[picture % buffers.size()];
                if (!picture) resolve(SCRATCH, 0x1000, 0);
                resolve(SCRATCH + 0x100000, SIZE, 0);
                resolve(to, SIZE, 4);
                resolve(to + 0x1b000, 0x1b000, 4);
                if (twice) resolve(to, SIZE, 0); // the scene, then the same again with the HUD over it
                resolve(to, SIZE, 0);
                resolve(SCRATCH, 0x1000, 0); // the next picture's first
                ++flips, display = to;
            }
            return found;
        };
        // (The packet each picture's last resolve is: 5 a picture and one before, 6 where the scene is resolved twice.)
        check(run({B, A}, false, 6) == std::vector<u32>{14, 19, 24, 29}, "two buffers: known from the third picture's end");
        check(run({B, A}, true, 6) == std::vector<u32>{17, 23, 29, 35}, "a buffer resolved twice alike a picture: its second ends it");
        check(run({B, A, C}, false, 7) == std::vector<u32>{19, 24, 29, 34}, "three buffers: once one is shown again");
        check(run({A}, false, 6).empty(), "one buffer always on display: not known");
    }

    // A resolve's rectangle and the window scissor, as a picture drawn in strips moves them: one the scissor leaves nothing of copies and clears
    // nothing, and the machine goes on.
    {
        namespace X = XBOX360::XENOS;
        const auto vs = std::make_shared<X::shader>();
        X::UCODE::step first{};
        first.what = X::UCODE::step::kind::vertex_fetch;
        first.vfetch.format = 37; // k_32_32_FLOAT
        first.vfetch.stride = 2;
        vs->program.steps.push_back(first);
        vs->parsed = true;
        vs->fetch_slots = vs->fetch_parts = 1;
        enum class outcome { stopped, nothing, recorded };
        struct rectangle {
            float x0, y0, x1, y1;
        };
        const auto corner = [&](u32 v, float x, float y) { put(0x40000 + 8 * v, std::bit_cast<u32>(x)), put(0x40004 + 8 * v, std::bit_cast<u32>(y)); };
        X::render_command c;
        const auto resolve = [&](const rectangle &r, i32 offset_y, u32 scissor_w, u32 scissor_h, u32 control, u32 pitch = 64) {
            std::vector<u32> file(0x8000);
            corner(0, r.x0, r.y0), corner(1, r.x1, r.y0), corner(2, r.x0, r.y1);
            file[0x4800] = 0x40000 | 3, file[0x4801] = 2 | 6 << 2; // (the corners, big-endian)
            file[X::CTX::RB_MODECONTROL] = 6;
            file[X::CTX::RB_SURFACE_INFO] = pitch;
            file[X::CTX::PA_SU_VTX_CNTL] = 1;
            file[X::CTX::PA_SU_SC_MODE_CNTL] = 1u << 16;
            file[X::CTX::PA_SC_WINDOW_OFFSET] = (static_cast<u32>(offset_y) & 0x7fff) << 16;
            file[X::CTX::PA_SC_WINDOW_SCISSOR_TL] = 1u << 31;
            file[X::CTX::PA_SC_WINDOW_SCISSOR_BR] = scissor_w | scissor_h << 16;
            file[X::CTX::RB_COPY_CONTROL] = control;
            file[X::CTX::RB_COPY_DEST_INFO] = 6u << 7 | 2;
            file[X::CTX::RB_COPY_DEST_BASE] = 0x50000;
            file[X::CTX::RB_COPY_DEST_PITCH] = 64 | 64 << 16;
            bool recorded = false;
            why[0] = 0;
            if (!X::capture(file.data(), ram.data(), ram.size(), vs, nullptr, 3u << 16 | 2u << 6 | 8, 0, 0, c, recorded, why, sizeof why)) return outcome::stopped;
            return recorded ? outcome::recorded : outcome::nothing;
        };
        constexpr u32 CONVERT = 1u << 20, CLEARS = 3u << 8;
        check(resolve({0, 32, 64, 64}, -32, 64, 32, CONVERT) == outcome::recorded && c.rect_y == 0 && c.rect_h == 32 && c.rect_w == 64, "a strip's own resolve");
        check(resolve({0, 0, 64, 32}, -32, 64, 32, CONVERT) == outcome::nothing, "one past the scissor's rows");
        check(resolve({32, 0, 64, 32}, 0, 32, 32, CONVERT) == outcome::nothing, "one past the scissor's columns");
        check(resolve({0, 0, 64, 32}, -32, 64, 32, CONVERT | CLEARS) == outcome::nothing, "one past the scissor that clears");
        check(resolve({0, 0, 64, 32}, 0, 64, 32, CONVERT, 4) == outcome::stopped, "one its surface's pitch leaves nothing of stops");
    }

    // An opcode with no model stops the machine.
    ring(type3(0x7e, 1)); ring(1); // no such packet (VIZ_QUERY, 23h, had stood here until it was modelled)
    bool handled = false;
    u32 w = n;
    check(!cp.mmio(REG::CP_RB_WPTR, true, w, handled, why, sizeof why), "an unmodelled packet stops");

    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("xbox360 Xenos CP: all passed\n");
    return 0;
}
