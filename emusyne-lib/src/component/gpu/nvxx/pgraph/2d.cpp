#include "../nvxx.h"
#include "../texture/swizzle.h"
#include "helpers/report_unmodelled.h"

#include <algorithm>
#include <cstring>

namespace NVxx {
namespace {
constexpr u32 NOP = 0x100, NOTIFY = 0x104, WAIT_FOR_IDLE = 0x108, DMA_NOTIFY = 0x180;
// Methods 180h-1FCh name objects (DMA objects and context objects); PFIFO hands them to PGRAPH
// already translated from handles to instances through RAMHT.
constexpr bool object_reference(u32 method) { return method >= 0x180 && method < 0x200; }

// Classes (envytools rnndb fifo/nv_object.xml).
constexpr u32 BETA = 0x012, COLOR_KEY_NV1 = 0x017, CLIP = 0x019, M2MF = 0x039, SURF2D_NV4 = 0x042, ROP = 0x043, PATTERN = 0x044, GDI = 0x04a,
              SWZSURF_NV4 = 0x052, COLOR_KEY_NV4 = 0x057, BLIT = 0x05f, IIFC_NV4 = 0x060, IFC = 0x061, SURF2D = 0x062, SIFM_NV5 = 0x063,
              IIFC = 0x064, IFC_NV5 = 0x065, SIFC = 0x066, SIFC_NV4 = 0x076, SIFM_NV4 = 0x077, TEXUP = 0x07b,
              SIFM = 0x089, IFC_NV10 = 0x08a, SWZSURF = 0x09e, BLIT_NV15 = 0x09f;

// M2MF (NV3_M2MF and later): copy LINE_COUNT lines of LINE_LENGTH_IN bytes between two DMA
// buffers, then write the M2MF notifier, which cannot be turned off.
constexpr u32 M2MF_DMA_BUFFER_IN = 0x184, M2MF_DMA_BUFFER_OUT = 0x188;
constexpr u32 M2MF_OFFSET_IN = 0x30c, M2MF_OFFSET_OUT = 0x310, M2MF_PITCH_IN = 0x314,
              M2MF_PITCH_OUT = 0x318, M2MF_LINE_LENGTH_IN = 0x31c, M2MF_LINE_COUNT = 0x320,
              M2MF_FORMAT = 0x324, M2MF_BUFFER_NOTIFY = 0x328;

// Context objects (rnndb graph/nv1_ctxobj.xml). SURF2D: FORMAT, PITCH (source in the low half,
// destination in the high), and the two offsets into the DMA objects at 184h/188h.
constexpr u32 SURF_DMA_SOURCE = 0x184, SURF_DMA_DESTIN = 0x188, SURF_FORMAT = 0x300, SURF_PITCH = 0x304,
              SURF_OFFSET_SOURCE = 0x308, SURF_OFFSET_DESTIN = 0x30c;
// SWZSURF: DMA_IMAGE, FORMAT (the colour format in bits 7:0, log2 width and height in 23:16 and
// 31:24) and OFFSET of a swizzled surface, a texture's level.
constexpr u32 SWZ_DMA_IMAGE = 0x184, SWZ_FORMAT = 0x300, SWZ_OFFSET = 0x304;
constexpr u32 ROP_VALUE = 0x300;
constexpr u32 PATT_COLOR_FORMAT = 0x300, PATT_BITMAP_FORMAT = 0x304, PATT_SHAPE = 0x308, PATT_SELECT = 0x30c,
              PATT_BITMAP_COLOR = 0x310, PATT_BITMAP = 0x318;
constexpr u32 CLIP_POINT = 0x300, CLIP_SIZE = 0x304;
// BETA1D31: a signed fraction of which blending uses bits 30:23, and zero when it is negative.
constexpr u32 BETA_VALUE = 0x300;

// Source objects share OPERATION: SRCCOPY_AND, ROP_AND, BLEND_AND, SRCCOPY, then the
// premultiplied pair. The _AND operations discard source pixels whose alpha is zero.
constexpr u32 OPERATION = 0x2fc;
enum : u32 { SRCCOPY_AND, ROP_AND, BLEND_AND, SRCCOPY };

// GDI (rnndb graph/nv3_gdi.xml, NV4_GDI): the methods that hold state for the drawing methods.
constexpr u32 GDI_COLOR_FORMAT = 0x300, GDI_MONO_FORMAT = 0x304, GDI_COLOR1 = 0x3fc, GDI_CLIP0 = 0x5f4,
              GDI_CLIP1 = 0x5f8, GDI_SIZE_C = 0x7f8, GDI_POINT_C = 0x7fc, GDI_COLOR0_E = 0xbec,
              GDI_SIZE_IN_E = 0xbf4, GDI_SIZE_OUT_E = 0xbf8, GDI_POINT_E = 0xbfc;
// IFC (rnndb graph/nv1_ifc.xml) and BLIT (nv1_blit.xml).
constexpr u32 IFC_COLOR_FORMAT = 0x300, IFC_POINT = 0x304, IFC_SIZE_OUT = 0x308, IFC_SIZE_IN = 0x30c;
constexpr u32 BLIT_POINT_IN = 0x300, BLIT_POINT_OUT = 0x304, BLIT_SIZE = 0x308;
// SIFC: SIZE_IN, the scale as destination pixels per source pixel (12.20), a clip rectangle and
// the image's top-left corner in 12.4.
constexpr u32 SIFC_COLOR_FORMAT = 0x300, SIFC_SIZE_IN = 0x304, SIFC_DX_DU = 0x308, SIFC_DY_DV = 0x30c,
              SIFC_CLIP_POINT = 0x310, SIFC_CLIP_SIZE = 0x314, SIFC_POINT = 0x318;
// TEXUP (NV10_TEXTURE_FROM_CPU): texels straight into a surface, a swizzled one for textures, with
// no ROP or OPERATION; the clip comes as x/width and y/height pairs.
constexpr u32 TEXUP_COLOR_FORMAT = 0x300, TEXUP_POINT = 0x304, TEXUP_SIZE = 0x308, TEXUP_CLIP_HORIZONTAL = 0x30c,
              TEXUP_CLIP_VERTICAL = 0x310;
// SIFM (scaled image from memory; rnndb's methods, as Mesa's nv01_2d.xml.h lists them): an image
// in memory through DMA_IMAGE (OFFSET, FORMAT's pitch, SIZE) sampled into OUT_POINT/OUT_SIZE
// within its clip, POINT in 12.4 and the steps per destination pixel in 12.20. OPERATION follows
// COLOR_FORMAT at 304h; 2FCh is COLOR_CONVERSION (NV5 on). Writing POINT draws.
constexpr u32 SIFM_DMA_IMAGE = 0x184, SIFM_COLOR_FORMAT = 0x300, SIFM_OPERATION = 0x304, SIFM_CLIP_POINT = 0x308,
              SIFM_CLIP_SIZE = 0x30c, SIFM_OUT_POINT = 0x310, SIFM_OUT_SIZE = 0x314, SIFM_DU_DX = 0x318,
              SIFM_DV_DY = 0x31c, SIFM_SIZE = 0x400, SIFM_FORMAT = 0x404, SIFM_OFFSET = 0x408, SIFM_POINT = 0x40c;
// IIFC (NV4_INDEX and later): indices into a colour table (LUT) read through DMA_LUT. Its methods
// sit below the colour data: OPERATION and COLOR_FORMAT (the table's format) move up to 3E4h.
constexpr u32 IIFC_DMA_LUT = 0x184, IIFC_OPERATION = 0x3e4, IIFC_COLOR_FORMAT = 0x3e8, IIFC_INDEX_FORMAT = 0x3ec,
              IIFC_LUT_OFFSET = 0x3f0, IIFC_POINT = 0x3f4, IIFC_SIZE_OUT = 0x3f8, IIFC_SIZE_IN = 0x3fc;

// Where a source class takes its context objects and its OPERATION from.
struct context_slots { u32 color_key, clip, pattern, rop, beta, surface, operation; };
constexpr context_slots slots_of(u32 cls) {
    switch (cls) {
        case GDI: return {0, 0, 0x188, 0x18c, 0x190, 0x198, 0x2fc};
        case IFC: case IFC_NV5: case IFC_NV10: case BLIT: case BLIT_NV15: return {0x184, 0x188, 0x18c, 0x190, 0x194, 0x19c, 0x2fc};
        case SIFC: case SIFC_NV4: return {0x184, 0, 0x188, 0x18c, 0x190, 0x198, 0x2fc};
        case IIFC: case IIFC_NV4: return {0x188, 0x18c, 0x190, 0x194, 0x198, 0x1a0, 0x3e4};
        case SIFM: case SIFM_NV4: case SIFM_NV5: return {0, 0, 0x188, 0x18c, 0x190, 0x198, SIFM_OPERATION};
        case TEXUP: return {0, 0, 0, 0, 0, 0x184, 0};
        default: return {};
    }
}

enum class colour { native, r5g6b5, x1r5g5b5, a1r5g5b5, x8r8g8b8, a8r8g8b8 };
// nv4_solid_color_format (GDI and the solid shapes).
colour solid_colour(u32 format) {
    return format == 1 ? colour::r5g6b5 : format == 2 ? colour::x1r5g5b5 : colour::x8r8g8b8;
}

// nv4_ifc_color_format.
colour ifc_colour(u32 format) {
    switch (format) {
        case 1: return colour::r5g6b5;
        case 2: return colour::a1r5g5b5;
        case 3: return colour::x1r5g5b5;
        case 4: return colour::a8r8g8b8;
        default: return colour::x8r8g8b8;
    }
}

// nv4_ctx_color_format (PATTERN).
colour context_colour(u32 format) {
    return format == 1 ? colour::r5g6b5 : format == 2 ? colour::a1r5g5b5 : colour::a8r8g8b8;
}

u32 colour_bytes(colour c) { return c == colour::x8r8g8b8 || c == colour::a8r8g8b8 ? 4 : 2; }

u32 expand5(u32 v) { return v << 3 | v >> 2; }
u32 expand6(u32 v) { return v << 2 | v >> 4; }

u32 to_argb(colour from, u32 v) {
    switch (from) {
        case colour::r5g6b5:
            return 0xff000000u | expand5(v >> 11 & 31) << 16 | expand6(v >> 5 & 63) << 8 | expand5(v & 31);
        case colour::x1r5g5b5: case colour::a1r5g5b5: {
            const u32 alpha = from == colour::x1r5g5b5 || (v & 0x8000) ? 0xff000000u : 0;
            return alpha | expand5(v >> 10 & 31) << 16 | expand5(v >> 5 & 31) << 8 | expand5(v & 31);
        }
        case colour::x8r8g8b8: return v | 0xff000000u;
        default: return v;
    }
}

// SURF2D formats (nv4_surface2d_format): Y8 (1), X1R5G5B5 (2, 3), R5G6B5 (4), Y16 (5),
// X8R8G8B8 (6, 7), X1A7R8G8B8 (8, 9), A8R8G8B8 (10) and Y32 (11).
u32 surface_bytes(u32 format) {
    if (format == 1) return 1;
    if (format >= 2 && format <= 5) return 2;
    return format >= 6 && format <= 11 ? 4 : 0;
}

u32 from_argb(u32 format, u32 argb) {
    const u32 r = argb >> 16 & 0xff, g = argb >> 8 & 0xff, b = argb & 0xff;
    switch (format) {
        case 2: case 3: return (r >> 3) << 10 | (g >> 3) << 5 | b >> 3;
        case 4: return (r >> 3) << 11 | (g >> 2) << 5 | b >> 3;
        case 6: case 7: return argb & 0xffffff;
        case 8: case 9: return (argb >> 25) << 24 | (argb & 0xffffff);
        default: return argb;
    }
}

// The bits a surface format does not use are written as zeros in its first (Z) form and as ones in its
// second (O), whatever the source's hold: on a console a SRCCOPY to format 6 leaves alpha 0 under a source
// of alpha FFh, and a blend to format 7 leaves FFh over a destination of F0h.
struct spare_bits { u32 mask, value; };
constexpr spare_bits spare_of(u32 format) {
    switch (format) {
        case 2: return {0x8000, 0};
        case 3: return {0x8000, 0x8000};
        case 6: return {0xff000000, 0};
        case 7: return {0xff000000, 0xff000000};
        case 8: return {0x80000000, 0};
        case 9: return {0x80000000, 0x80000000};
        default: return {};
    }
}

// BLEND_AND on the 8-bit channels: (source * beta + destination * (255 - beta)) / 255 to the nearest, the
// console's result in all 884,736 channels of published captures at six betas.
u32 blend_bytes(u32 s, u32 d, u32 beta) {
    u32 out = 0;
    for (u32 shift = 0; shift < 32; shift += 8)
        out |= (((s >> shift & 0xff) * beta + (d >> shift & 0xff) * (255 - beta) + 127) / 255) << shift;
    return out;
}

// Windows ternary raster operation: bit (P << 2 | S << 1 | D) of the code gives each result bit.
u32 rop3(u32 rop, u32 p, u32 s, u32 d) {
    u32 result = 0;
    for (u32 i = 0; i < 8; ++i)
        if (rop >> i & 1) result |= (i & 4 ? p : ~p) & (i & 2 ? s : ~s) & (i & 1 ? d : ~d);
    return result;
}

// A page list pages the object from its adjust on.
u32 page_room(const dma_object &object, u32 offset) { return 0x1000u - ((object.adjust + offset) & 0xfffu); }


const object_2d *find_object(core &gpu, u32 instance) {
    if (!instance) return nullptr;
    const auto it = gpu.g2d.objects.find(instance);
    return it == gpu.g2d.objects.end() ? nullptr : &it->second;
}

bool swizzled(const object_2d &surface) { return surface.cls == SWZSURF || surface.cls == SWZSURF_NV4; }

const object_2d *surface_of(core &gpu, const object_2d &source) {
    const object_2d *surface = find_object(gpu, source.method[slots_of(source.cls).surface >> 2]);
    return surface && (surface->cls == SURF2D || surface->cls == SURF2D_NV4 || swizzled(*surface)) ? surface : nullptr;
}

u32 surface_format(const object_2d &surface) {
    return swizzled(surface) ? surface.method[SWZ_FORMAT >> 2] & 0xff : surface.method[SURF_FORMAT >> 2];
}


struct target {
    core &gpu;
    dma_object dma{};
    u32 offset{}, format{}, bytes{};
    s32 pitch{};
    // Y8, Y16 and Y32 hold palette indices or plain data: colours keep their low bits.
    bool raw{};
    s32 x0{0}, y0{0}, x1{0x8000}, y1{0x8000};
    bool swizzle{};
    swizzle_masks masks{};
    u32 operation{ROP_AND}, rop{0xcc}, beta{};
    spare_bits spare{};
    bool patterned{}, pattern_msb{true};
    u32 pattern_shape{}, pattern_colour[2]{}, pattern_bits[2]{};

    void clip(s32 left, s32 top, s32 right, s32 bottom) {
        x0 = std::max(x0, left);
        y0 = std::max(y0, top);
        x1 = std::min(x1, right);
        y1 = std::min(y1, bottom);
    }

    u32 in_format(colour from, u32 value) const {
        return from == colour::native || raw ? value : from_argb(format, to_argb(from, value));
    }

    // In the surface's own format the _AND operations keep every source pixel, none discarded
    // for its alpha.
    bool draws_all(colour from) const { return from == colour::native || operation > BLEND_AND; }
    bool discarded(colour from, u32 value) const { return !draws_all(from) && !(to_argb(from, value) >> 24); }
    u32 pattern_at(s32 x, s32 y) const {
        u32 bit;
        switch (pattern_shape) {
            case 1: bit = x & 63; break; // 64x1
            case 2: bit = y & 63; break; // 1x64
            default: bit = (y & 7) * 8 + (x & 7); break;
        }
        // Rows are bytes; CGA6 order puts each byte's leftmost pixel in its top bit.
        const u32 word = pattern_bits[bit >> 5], at = bit & 31;
        const u32 set = (pattern_msb ? word >> ((at & ~7u) + 7 - (at & 7)) : word >> at) & 1;
        return pattern_colour[set];
    }

    // What a source pixel leaves over the destination's.
    template<u32 kind, bool spares>
    u32 over(const u8 *destination, u32 s, s32 px, s32 y) const {
        if constexpr (kind == ROP_AND || kind == BLEND_AND) {
            u32 d = 0;
            std::memcpy(&d, destination, bytes);
            s = kind == BLEND_AND ? blend_bytes(s, d, beta) : rop3(rop, patterned ? pattern_at(px, y) : 0, s, d);
        }
        return spares ? (s & ~spare.mask) | spare.value : s;
    }

    template<u32 kind, bool spares>
    void store_pixel(u32 at, s32 px, s32 y, u32 s) {
        dma_address address;
        const u8 *memory = nullptr;
        if (!gpu.dma_translate(dma, at, bytes, address) || !(memory = gpu.dma_bytes(address, bytes))) return;
        s = over<kind, spares>(memory, s, px, y);
        gpu.dma_store(address, &s, bytes);
    }

    void span(s32 x, s32 y, u32 count, const u32 *source, u32 step, const u8 *drawn, colour from) {
        const auto draw = [&]<bool spares>() {
            if (operation == ROP_AND) span_of<ROP_AND, spares>(x, y, count, source, step, drawn, from);
            else if (operation == BLEND_AND) span_of<BLEND_AND, spares>(x, y, count, source, step, drawn, from);
            else span_of<SRCCOPY, spares>(x, y, count, source, step, drawn, from);
        };
        if (spare.mask) draw.template operator()<true>();
        else draw.template operator()<false>();
    }

    template<u32 kind, bool spares>
    void span_of(s32 x, s32 y, u32 count, const u32 *source, u32 step, const u8 *drawn, colour from) {
        if (y < y0 || y >= y1) return;
        const s32 first = std::max(x, x0);
        const s32 last = static_cast<s32>(std::min<s64>(static_cast<s64>(x) + count, x1));
        if (first >= last) return;
        if (swizzle) {
            for (s32 px = first; px < last; ++px) {
                const u32 k = static_cast<u32>(px - x), value = source[k * step];
                if ((drawn && !drawn[k]) || discarded(from, value)) continue;
                const u32 at = offset + swizzled_index(masks, static_cast<u32>(px), static_cast<u32>(y)) * bytes;
                store_pixel<kind, spares>(at, px, y, in_format(from, value));
            }
            return;
        }
        const s64 start = static_cast<s64>(offset) + static_cast<s64>(y) * pitch + static_cast<s64>(first) * bytes;
        if (start < 0 || start % bytes || start + static_cast<s64>(last - first) * bytes > 0x100000000ll) return;
        u8 buffer[0x1000];
        u32 position = static_cast<u32>(start), remaining = static_cast<u32>(last - first) * bytes;
        s32 px = first;
        while (remaining) {
            u32 chunk = std::min(remaining, page_room(dma, position));
            chunk -= chunk % bytes;
            if (!chunk) return;
            dma_address at;
            const u8 *memory = nullptr;
            if (!gpu.dma_translate(dma, position, chunk, at) || !(memory = gpu.dma_bytes(at, chunk))) return;
            std::memcpy(buffer, memory, chunk);
            for (u32 i = 0; i < chunk; i += bytes, ++px) {
                const u32 k = static_cast<u32>(px - x), value = source[k * step];
                if ((drawn && !drawn[k]) || discarded(from, value)) continue;
                const u32 s = over<kind, spares>(buffer + i, in_format(from, value), px, y);
                std::memcpy(buffer + i, &s, bytes);
            }
            gpu.dma_store(at, buffer, chunk);
            position += chunk;
            remaining -= chunk;
        }
    }

    void copy_row(s32 x, s32 y, u32 count, const u8 *source) {
        if (y < y0 || y >= y1) return;
        const s32 first = std::max(x, x0);
        const s32 last = static_cast<s32>(std::min<s64>(static_cast<s64>(x) + count, x1));
        if (first >= last) return;
        const s64 start = static_cast<s64>(offset) + static_cast<s64>(y) * pitch + static_cast<s64>(first) * bytes;
        if (start < 0 || start % bytes || start + static_cast<s64>(last - first) * bytes > 0x100000000ll) return;
        u32 position = static_cast<u32>(start), remaining = static_cast<u32>(last - first) * bytes;
        const u8 *from = source + static_cast<size_t>(first - x) * bytes;
        while (remaining) {
            u32 chunk = std::min(remaining, page_room(dma, position));
            chunk -= chunk % bytes;
            if (!chunk) return;
            dma_address at;
            if (!gpu.dma_translate(dma, position, chunk, at) || !gpu.dma_bytes(at, chunk)) return;
            gpu.dma_store(at, from, chunk);
            position += chunk;
            remaining -= chunk;
            from += chunk;
        }
    }
};

bool prepare(core &gpu, const object_2d &object, target &t) {
    const context_slots slots = slots_of(object.cls);
    const object_2d *surface = surface_of(gpu, object);
    if (!surface) return false;
    t.format = surface_format(*surface);
    t.bytes = surface_bytes(t.format);
    u32 dma;
    if (swizzled(*surface)) {
        const u32 format = surface->method[SWZ_FORMAT >> 2], log_w = format >> 16 & 0xff, log_h = format >> 24;
        if (log_w > 12 || log_h > 12) return false;
        dma = surface->method[SWZ_DMA_IMAGE >> 2];
        t.offset = surface->method[SWZ_OFFSET >> 2];
        t.swizzle = true;
        t.masks = swizzle_for(1u << log_w, 1u << log_h);
        t.clip(0, 0, static_cast<s32>(1u << log_w), static_cast<s32>(1u << log_h));
    } else {
        dma = surface->method[SURF_DMA_DESTIN >> 2];
        t.offset = surface->method[SURF_OFFSET_DESTIN >> 2];
        t.pitch = static_cast<s16>(surface->method[SURF_PITCH >> 2] >> 16);
    }
    if (!t.bytes || !dma) return false;
    t.dma = gpu.dma_decode(dma);
    // A surface in one of the frame buffer's tile regions ends with it: what is drawn there is clipped to the region,
    // its rows to the region's last line and each row to the pitch. Inferred, not measured on a console: WWE
    // WrestleMania 21 blits 1023x511 into a 640x480 surface whose region the pushbuffer follows, and runs on one.
    if (!t.swizzle && t.pitch > 0) {
        dma_address at;
        if (gpu.dma_translate(t.dma, t.offset, 1, at) && (at.target == dma_target::local || at.target == dma_target::local_tiled))
            for (const auto &r : gpu.pfb.tiles.regions) {
                if (!(r.base & 1) || at.address < (r.base & ~0x3fffu) || at.address > r.limit) continue;
                t.clip(0, 0, t.pitch / static_cast<s32>(t.bytes), static_cast<s32>((r.limit - at.address + 1) / static_cast<u32>(t.pitch)));
                break;
            }
    }
    t.raw = t.format == 1 || t.format == 5 || t.format == 11;
    // TEXUP's texels are a texture's own format, not the surface's.
    if (object.cls != TEXUP) t.spare = spare_of(t.format);
    t.operation = slots.operation ? object.method[slots.operation >> 2] : SRCCOPY;
    if (t.operation > SRCCOPY) {
        report_unmodelled(gpu.model.name, "2D blend operation", t.operation);
        return false;
    }
    if (t.operation == BLEND_AND) {
        const object_2d *beta = find_object(gpu, object.method[slots.beta >> 2]);
        if (!slots.beta || !beta || beta->cls != BETA || t.bytes != 4 || t.raw) {
            report_unmodelled(gpu.model.name, "2D blend in a surface format (bits 7:0) or without a beta object (bit 8)",
                              t.format | (beta && beta->cls == BETA ? 0 : 0x100));
            return false;
        }
        const u32 value = beta->method[BETA_VALUE >> 2];
        t.beta = value >> 31 ? 0 : value >> 23;
    }
    // A colour key object applies in the _AND operations' stage alone. SRCCOPY and the
    // premultiplied operations copy whatever key is bound. Xbox Direct3D binds the null object.
    if (t.operation <= BLEND_AND && slots.color_key)
        if (const object_2d *key = find_object(gpu, object.method[slots.color_key >> 2]);
            key && (key->cls == COLOR_KEY_NV1 || key->cls == COLOR_KEY_NV4)) {
            report_unmodelled(gpu.model.name, "2D colour key");
            return false;
        }
    if (slots.clip)
        if (const object_2d *clip = find_object(gpu, object.method[slots.clip >> 2])) {
            const u32 point = clip->method[CLIP_POINT >> 2], size = clip->method[CLIP_SIZE >> 2];
            const s32 x = static_cast<s16>(point), y = static_cast<s16>(point >> 16);
            t.clip(x, y, x + static_cast<s32>(size & 0xffff), y + static_cast<s32>(size >> 16));
        }
    if (t.operation != ROP_AND) return true;
    if (const object_2d *rop = find_object(gpu, object.method[slots.rop >> 2])) t.rop = rop->method[ROP_VALUE >> 2] & 0xff;
    // The pattern matters only where the ROP's result depends on it.
    if (!((t.rop ^ t.rop >> 4) & 0x0f)) return true;
    const object_2d *pattern = find_object(gpu, object.method[slots.pattern >> 2]);
    if (!pattern || pattern->method[PATT_SELECT >> 2] == 2) {
        report_unmodelled(gpu.model.name, "2D colour pattern");
        return false;
    }
    t.patterned = true;
    t.pattern_shape = pattern->method[PATT_SHAPE >> 2];
    t.pattern_msb = pattern->method[PATT_BITMAP_FORMAT >> 2] != 2;
    const colour from = context_colour(pattern->method[PATT_COLOR_FORMAT >> 2]);
    for (u32 i = 0; i < 2; ++i) {
        t.pattern_colour[i] = t.in_format(from, pattern->method[(PATT_BITMAP_COLOR >> 2) + i]);
        t.pattern_bits[i] = pattern->method[(PATT_BITMAP >> 2) + i];
    }
    return true;
}

// The clip rectangle GDI's clipped variants share: left-top, then exclusive right-bottom.
void gdi_clip(const object_2d &gdi, target &t) {
    const u32 lt = gdi.method[GDI_CLIP0 >> 2], rb = gdi.method[GDI_CLIP1 >> 2];
    t.clip(static_cast<s16>(lt), static_cast<s16>(lt >> 16), static_cast<s16>(rb), static_cast<s16>(rb >> 16));
}

bool gdi_rectangle(core &gpu, const object_2d &gdi, s32 x, s32 y, s32 w, s32 h, bool clipped) {
    target t{gpu};
    if (!prepare(gpu, gdi, t)) return false;
    if (clipped) gdi_clip(gdi, t);
    const u32 colour1 = gdi.method[GDI_COLOR1 >> 2];
    const colour from = solid_colour(gdi.method[GDI_COLOR_FORMAT >> 2]);
    for (s32 row = 0; row < h && w > 0; ++row) t.span(x, y + row, static_cast<u32>(w), &colour1, 0, nullptr, from);
    return true;
}

// Pixel uploads through data methods: IFC and SIFC colour data and GDI's transparent C and
// two-colour E bitmaps. The source image is in_w x in_h pixels arriving as one continuous stream,
// rows not padded. It is drawn from (x, y), and anything beyond out_w x out_h is dropped.
enum class stream : u32 { none, ifc, iifc, sifc, texup, gdi_c, gdi_e };
struct upload { s32 x, y; u32 in_w, in_h, out_w, out_h; };
upload geometry(const object_2d &object, stream kind) {
    u32 point, in, out;
    switch (kind) {
        case stream::ifc:
            point = object.method[IFC_POINT >> 2];
            in = object.method[IFC_SIZE_IN >> 2];
            out = object.method[IFC_SIZE_OUT >> 2];
            break;
        case stream::iifc:
            point = object.method[IIFC_POINT >> 2];
            in = object.method[IIFC_SIZE_IN >> 2];
            out = object.method[IIFC_SIZE_OUT >> 2];
            break;
        case stream::texup:
            point = object.method[TEXUP_POINT >> 2];
            in = out = object.method[TEXUP_SIZE >> 2];
            break;
        case stream::sifc:
            point = 0;
            in = out = object.method[SIFC_SIZE_IN >> 2];
            break;
        case stream::gdi_c:
            point = object.method[GDI_POINT_C >> 2];
            in = out = object.method[GDI_SIZE_C >> 2];
            break;
        default:
            point = object.method[GDI_POINT_E >> 2];
            in = object.method[GDI_SIZE_IN_E >> 2];
            out = object.method[GDI_SIZE_OUT_E >> 2];
            break;
    }
    return {static_cast<s16>(point), static_cast<s16>(point >> 16), in & 0xffff, in >> 16, out & 0xffff, out >> 16};
}

constexpr u64 stretched_pixels = 1u << 22;

void read_row(core &gpu, const dma_object &dma, u32 offset, s32 pitch, u32 bytes, s32 x, s32 y, u32 count,
              u32 *out, u8 *readable);

// IIFC's colour table: 16 or 256 entries in COLOR_FORMAT, four bytes for the 32-bit formats, two
// otherwise, from LUT_OFFSET of the DMA_LUT object.
void load_palette(core &gpu, object_2d &object) {
    const u32 entries = object.method[IIFC_INDEX_FORMAT >> 2] == 1 ? 16 : 256;
    const u32 bytes = colour_bytes(ifc_colour(object.method[IIFC_COLOR_FORMAT >> 2]));
    object.palette.assign(256, 0);
    const u32 dma = object.method[IIFC_DMA_LUT >> 2];
    if (!dma) return;
    std::vector<u32> values(entries);
    std::vector<u8> readable(entries);
    read_row(gpu, gpu.dma_decode(dma), object.method[IIFC_LUT_OFFSET >> 2], 0, bytes, 0, 0, entries, values.data(),
             readable.data());
    for (u32 i = 0; i < entries; ++i)
        if (readable[i]) object.palette[i] = values[i];
}

void begin_upload(core &gpu, object_2d &object, stream kind) {
    const upload u = geometry(object, kind);
    object.upload_kind = static_cast<u32>(kind);
    object.taken = object.row_done = 0;
    const u64 pixels = kind == stream::sifc ? static_cast<u64>(u.in_w) * u.in_h : u.in_w;
    object.row.assign(pixels <= stretched_pixels ? pixels : 0, 0);
    object.row_drawn.assign(kind == stream::sifc ? 0 : u.in_w, 0);
    if (kind == stream::iifc) {
        load_palette(gpu, object);
        return;
    }
    if (kind != stream::ifc && kind != stream::sifc && kind != stream::texup) return;
    // Uploads to a Y8 surface carry a byte per pixel whatever COLOR_FORMAT says: the NVIDIA
    // driver's 8 bpp desktop sends X8R8G8B8 IFCs and SIFCs sized that way, and its OpenGL driver
    // 8-bit textures as R5G6B5 TEXUPs.
    const object_2d *surface = surface_of(gpu, object);
    object.pixel_bytes = surface && surface_format(*surface) == 1
                        ? 1 : colour_bytes(ifc_colour(object.method[IFC_COLOR_FORMAT >> 2]));
}

// SIFC: the uploaded image stretched by DX_DU and DY_DV from the corner at POINT12D4, inside the
// object's own clip rectangle; each destination pixel takes the source pixel under its centre.
void draw_stretched(core &gpu, const object_2d &object) {
    target t{gpu};
    if (!prepare(gpu, object, t)) return;
    const u32 size = object.method[SIFC_SIZE_IN >> 2], w = size & 0xffff, h = size >> 16;
    const s64 dxdu = static_cast<s32>(object.method[SIFC_DX_DU >> 2]), dydv = static_cast<s32>(object.method[SIFC_DY_DV >> 2]);
    if (dxdu <= 0 || dydv <= 0) {
        report_unmodelled(gpu.model.name, "2D mirrored stretch (SIFC)");
        return;
    }
    const u32 clip_point = object.method[SIFC_CLIP_POINT >> 2], clip_size = object.method[SIFC_CLIP_SIZE >> 2];
    const s32 cx = static_cast<s16>(clip_point), cy = static_cast<s16>(clip_point >> 16);
    t.clip(cx, cy, cx + static_cast<s32>(clip_size & 0xffff), cy + static_cast<s32>(clip_size >> 16));
    const u32 point = object.method[SIFC_POINT >> 2];
    const s64 x0 = static_cast<s64>(static_cast<s16>(point)) << 16, y0 = static_cast<s64>(static_cast<s16>(point >> 16)) << 16; // 12.4 to 12.20
    const s32 left = static_cast<s32>(std::max<s64>(t.x0, x0 >> 20)), right = static_cast<s32>(std::min<s64>(t.x1, ((x0 + w * dxdu) >> 20) + 1));
    const s32 top = static_cast<s32>(std::max<s64>(t.y0, y0 >> 20)), bottom = static_cast<s32>(std::min<s64>(t.y1, ((y0 + h * dydv) >> 20) + 1));
    if (left >= right || top >= bottom) return;
    const colour from = object.pixel_bytes == 1 ? colour::native : ifc_colour(object.method[SIFC_COLOR_FORMAT >> 2]);
    std::vector<u32> line(static_cast<size_t>(right - left));
    std::vector<u8> drawn(static_cast<size_t>(right - left));
    for (s32 y = top; y < bottom; ++y) {
        const s64 dv = (static_cast<s64>(y) << 20) + (1 << 19) - y0;
        if (dv < 0 || dv / dydv >= h) continue;
        const u32 v = static_cast<u32>(dv / dydv);
        for (s32 x = left; x < right; ++x) {
            const s64 du = (static_cast<s64>(x) << 20) + (1 << 19) - x0;
            const bool inside = du >= 0 && du / dxdu < w;
            drawn[static_cast<size_t>(x - left)] = inside;
            line[static_cast<size_t>(x - left)] = inside ? object.row[static_cast<size_t>(v) * w + static_cast<size_t>(du / dxdu)] : 0;
        }
        t.span(left, y, static_cast<u32>(right - left), line.data(), 1, drawn.data(), from);
    }
}

void draw_row(core &gpu, const object_2d &object, stream kind, const upload &u, u32 row, u32 first, u32 end) {
    if (row >= u.out_h || first >= end) return;
    target t{gpu};
    if (!prepare(gpu, object, t)) return;
    colour from;
    if (kind == stream::ifc) {
        from = object.pixel_bytes == 1 ? colour::native : ifc_colour(object.method[IFC_COLOR_FORMAT >> 2]);
    } else if (kind == stream::iifc) {
        from = ifc_colour(object.method[IIFC_COLOR_FORMAT >> 2]);
    } else if (kind == stream::texup) {
        // Texels are copied as they come when their size matches the surface's: a texture's own
        // format (A1R5G5B5, A4R4G4B4...) is Kelvin's to read, not the surface format's.
        const u32 h = object.method[TEXUP_CLIP_HORIZONTAL >> 2], v = object.method[TEXUP_CLIP_VERTICAL >> 2];
        t.clip(static_cast<s16>(h), static_cast<s16>(v), static_cast<s16>(h) + static_cast<s32>(h >> 16), static_cast<s16>(v) + static_cast<s32>(v >> 16));
        from = object.pixel_bytes == t.bytes ? colour::native : ifc_colour(object.method[TEXUP_COLOR_FORMAT >> 2]);
    } else {
        gdi_clip(object, t);
        from = solid_colour(object.method[GDI_COLOR_FORMAT >> 2]);
    }
    t.span(u.x + static_cast<s32>(first), u.y + static_cast<s32>(row), end - first, object.row.data() + first, 1, object.row_drawn.data() + first, from);
}

u32 arrived(const object_2d &object, const upload &u) {
    const stream kind = static_cast<stream>(object.upload_kind);
    if (kind == stream::none || kind == stream::sifc || !u.in_w || object.row.size() != u.in_w) return 0;
    if (object.taken >= static_cast<u64>(u.in_w) * u.in_h || object.taken / u.in_w >= u.out_h) return 0;
    return std::min(object.taken % u.in_w, std::min(u.in_w, u.out_w));
}

bool pixels_waiting(const object_2d &object) {
    return arrived(object, geometry(object, static_cast<stream>(object.upload_kind))) > object.row_done;
}

void draw_waiting(core &gpu, object_2d &object) {
    const stream kind = static_cast<stream>(object.upload_kind);
    const upload u = geometry(object, kind);
    const u32 end = arrived(object, u);
    if (end <= object.row_done) return;
    draw_row(gpu, object, kind, u, object.taken / u.in_w, object.row_done, end);
    object.row_done = end;
}

bool upload_word(core &gpu, object_2d &object, stream kind, u32 word) {
    const upload u = geometry(object, kind);
    const u64 total = static_cast<u64>(u.in_w) * u.in_h;
    if (!u.in_w || object.row.size() != (kind == stream::sifc ? total : u.in_w)) return false;
    auto take = [&](u32 value, bool drawn) {
        if (object.taken >= total) return;
        if (kind == stream::sifc) {
            object.row[object.taken] = value;
            if (++object.taken == total) draw_stretched(gpu, object);
            return;
        }
        // The row is drawn once its last pixel inside SIZE_OUT is in: drivers may send only those
        // (NVIDIA 45.23 uploads a 255-colour table as 510 of a 512-pixel row).
        const u32 column = object.taken % u.in_w, visible = std::min(u.in_w, u.out_w);
        object.row[column] = value;
        object.row_drawn[column] = drawn;
        if (column + 1 == visible) {
            draw_row(gpu, object, kind, u, object.taken / u.in_w, object.row_done, visible);
            object.row_done = visible;
        }
        if (column + 1 == u.in_w) object.row_done = 0;
        ++object.taken;
    };
    if (kind == stream::iifc) {
        // Four-bit indices put the first pixel in each byte's high nibble, as Windows DIBs do;
        // eight-bit ones take a byte each, first in the low byte.
        if (object.method[IIFC_INDEX_FORMAT >> 2] == 1) {
            for (u32 b = 0; b < 4; ++b) {
                const u32 byte = word >> (b * 8) & 0xff;
                take(object.palette[byte >> 4], true);
                take(object.palette[byte & 15], true);
            }
        } else {
            for (u32 b = 0; b < 4; ++b) take(object.palette[word >> (b * 8) & 0xff], true);
        }
        return true;
    }
    if (kind == stream::ifc || kind == stream::sifc || kind == stream::texup) {
        if (object.pixel_bytes == 4) take(word, true);
        else if (object.pixel_bytes)
            for (u32 shift = 0; shift < 32; shift += object.pixel_bytes * 8) take(word >> shift & ((1u << object.pixel_bytes * 8) - 1), true);
        return object.pixel_bytes != 0;
    }
    // MONOCHROME_FORMAT CGA6, the default, puts the first pixel in each byte's top bit; LE (2) in
    // its bottom bit.
    const bool msb = object.method[GDI_MONO_FORMAT >> 2] != 2;
    const u32 colour1 = object.method[GDI_COLOR1 >> 2], colour0 = object.method[GDI_COLOR0_E >> 2];
    for (u32 b = 0; b < 32; ++b) {
        const bool set = (msb ? word >> ((b & ~7u) + 7 - (b & 7)) : word >> b) & 1;
        if (kind == stream::gdi_c) take(colour1, set);
        else take(set ? colour1 : colour0, true);
    }
    return true;
}

// GDI (NV4_GDI): solid rectangles (A unclipped, B clipped) and monochrome bitmaps (C transparent,
// E two-colour). The clip rectangle and colour-1 methods of every variant load one shared PGRAPH
// state: the NVIDIA driver sets them through the F variant's methods before drawing C bitmaps.
bool gdi_method(core &gpu, object_2d &gdi, u32 method, u32 parameter) {
    switch (method) {
        case OPERATION: case GDI_COLOR_FORMAT: case GDI_MONO_FORMAT: case GDI_COLOR0_E:
        case 0xff0: case 0x17f0: // FONT_F, FONT_G: held for the character methods
            return true;
        case 0x3fc: case 0x5fc: case 0x7f4: case 0xbf0: case 0xffc: case 0x17fc:
            gdi.method[GDI_COLOR1 >> 2] = parameter;
            return true;
        case 0x5f4: case 0x7ec: case 0xbe4: case 0xff4: case 0x17f4:
            gdi.method[GDI_CLIP0 >> 2] = parameter;
            return true;
        case 0x5f8: case 0x7f0: case 0xbe8: case 0xff8: case 0x17f8:
            gdi.method[GDI_CLIP1 >> 2] = parameter;
            return true;
        case GDI_SIZE_C: case GDI_POINT_C:
            begin_upload(gpu, gdi, stream::gdi_c);
            return true;
        case GDI_SIZE_IN_E: case GDI_SIZE_OUT_E: case GDI_POINT_E:
            begin_upload(gpu, gdi, stream::gdi_e);
            return true;
        default:
            break;
    }
    if (method >= 0x400 && method < 0x500) {
        // UNCLIPPED_RECTANGLE: point, then size; unlike the other variants X and the width
        // are in the high halves.
        if (!(method & 4)) return true;
        const u32 point = gdi.method[(method - 4) >> 2];
        return gdi_rectangle(gpu, gdi, static_cast<s16>(point >> 16), static_cast<s16>(point), static_cast<s32>(parameter >> 16), static_cast<s32>(parameter & 0xffff), false);
    }
    if (method >= 0x600 && method < 0x700) {
        // CLIPPED_RECTANGLE: left-top, then exclusive right-bottom.
        if (!(method & 4)) return true;
        const u32 lt = gdi.method[(method - 4) >> 2];
        const s32 left = static_cast<s16>(lt), top = static_cast<s16>(lt >> 16);
        return gdi_rectangle(gpu, gdi, left, top, static_cast<s16>(parameter) - left, static_cast<s16>(parameter >> 16) - top, true);
    }
    if (method >= 0x800 && method < 0xa00) return upload_word(gpu, gdi, stream::gdi_c, parameter);
    if (method >= 0xc00 && method < 0xe00) return upload_word(gpu, gdi, stream::gdi_e, parameter);
    return false;
}

bool ifc_method(core &gpu, object_2d &ifc, u32 method, u32 parameter) {
    switch (method) {
        case 0x2f8: case OPERATION: case IFC_COLOR_FORMAT: // 2F8h: COLOR_CONVERSION, NV5 on
            return true;
        case IFC_POINT: case IFC_SIZE_OUT: case IFC_SIZE_IN:
            begin_upload(gpu, ifc, stream::ifc);
            return true;
        default:
            return method >= 0x400 && method < 0x2000 && upload_word(gpu, ifc, stream::ifc, parameter);
    }
}

bool texup_method(core &gpu, object_2d &texup, u32 method, u32 parameter) {
    switch (method) {
        case TEXUP_COLOR_FORMAT: case TEXUP_CLIP_HORIZONTAL: case TEXUP_CLIP_VERTICAL:
            return true;
        case TEXUP_POINT: case TEXUP_SIZE:
            begin_upload(gpu, texup, stream::texup);
            return true;
        default:
            return method >= 0x400 && method < 0x2000 && upload_word(gpu, texup, stream::texup, parameter);
    }
}

bool iifc_method(core &gpu, object_2d &iifc, u32 method, u32 parameter) {
    switch (method) {
        case 0x3e0: case IIFC_OPERATION: case IIFC_COLOR_FORMAT: case IIFC_LUT_OFFSET: // 3E0h: COLOR_CONVERSION
            return true;
        case IIFC_INDEX_FORMAT:
            return parameter <= 1;
        case IIFC_POINT: case IIFC_SIZE_OUT: case IIFC_SIZE_IN:
            begin_upload(gpu, iifc, stream::iifc);
            return true;
        default:
            return method >= 0x400 && method < 0x2000 && upload_word(gpu, iifc, stream::iifc, parameter);
    }
}

bool sifc_method(core &gpu, object_2d &sifc, u32 method, u32 parameter) {
    switch (method) {
        case 0x2f8: case OPERATION: case SIFC_COLOR_FORMAT: case SIFC_DX_DU: case SIFC_DY_DV:
        case SIFC_CLIP_POINT: case SIFC_CLIP_SIZE: // 2F8h: COLOR_CONVERSION, NV5 on
            return true;
        case SIFC_SIZE_IN: case SIFC_POINT:
            begin_upload(gpu, sifc, stream::sifc);
            return true;
        default:
            return method >= 0x400 && method < 0x2000 && upload_word(gpu, sifc, stream::sifc, parameter);
    }
}

void read_row(core &gpu, const dma_object &dma, u32 offset, s32 pitch, u32 bytes, s32 x, s32 y, u32 count,
              u32 *out, u8 *readable) {
    std::fill_n(readable, count, static_cast<u8>(0));
    s64 position = static_cast<s64>(offset) + static_cast<s64>(y) * pitch + static_cast<s64>(x) * bytes;
    for (u32 i = 0; i < count;) {
        if (position < 0 || position % bytes || position + bytes > 0x100000000ll) {
            ++i;
            position += bytes;
            continue;
        }
        const u32 n = std::min(count - i, page_room(dma, static_cast<u32>(position)) / bytes);
        if (!n) {
            ++i;
            position += bytes;
            continue;
        }
        dma_address at;
        const u8 *memory = nullptr;
        if (gpu.dma_translate(dma, static_cast<u32>(position), n * bytes, at) && (memory = gpu.dma_bytes(at, n * bytes)))
            for (u32 k = 0; k < n; ++k) {
                u32 value = 0;
                std::memcpy(&value, memory + k * bytes, bytes);
                out[i + k] = value;
                readable[i + k] = 1;
            }
        i += n;
        position += static_cast<s64>(n) * bytes;
    }
}

// SIFM's source formats (nv3_sifm_color_format): A1R5G5B5 (1), X1R5G5B5 (2), A8R8G8B8 (3),
// X8R8G8B8 (4), two YUV 4:2:2 layouts (5, 6), R5G6B5 (7), Y8 (8) and AY8 (9), the last two plain
// bytes for a Y8 surface.
bool sifm_colour(u32 format, colour &c, u32 &bytes) {
    switch (format) {
        case 1: c = colour::a1r5g5b5; break;
        case 2: c = colour::x1r5g5b5; break;
        case 3: c = colour::a8r8g8b8; break;
        case 4: c = colour::x8r8g8b8; break;
        case 7: c = colour::r5g6b5; break;
        case 8: case 9: c = colour::native; bytes = 1; return true;
        default: return false;
    }
    bytes = colour_bytes(c);
    return true;
}

// SIFM: each destination pixel of OUT_POINT/OUT_SIZE inside the clip samples the source at POINT
// plus its offset times DU_DX/DV_DY, taken at the pixel's centre or corner, FORMAT's ORIGIN 1 or
// 2: the texel under it, or with FILTER 1 the four around it blended. Into swizzled surfaces, as
// for TEXUP, texels the surface's size are copied as they are: the texture's own format is
// Kelvin's to read. Positions outside the image clamp to its edge.
bool draw_scaled_from_memory(core &gpu, const object_2d &object) {
    target t{gpu};
    if (!prepare(gpu, object, t)) return false;
    colour from;
    u32 bytes;
    if (!sifm_colour(object.method[SIFM_COLOR_FORMAT >> 2], from, bytes) || (from == colour::native && t.bytes != 1)) {
        report_unmodelled(gpu.model.name, "2D SIFM source format", object.method[SIFM_COLOR_FORMAT >> 2]);
        return false;
    }
    const u32 dma = object.method[SIFM_DMA_IMAGE >> 2], size = object.method[SIFM_SIZE >> 2], format = object.method[SIFM_FORMAT >> 2];
    const u32 w = size & 0xffff, h = size >> 16;
    if (!dma || !w || !h) return true;
    if (t.swizzle && bytes == t.bytes) from = colour::native;
    const bool centre = (format >> 16 & 0xff) != 2, bilinear = (format >> 24) == 1 && from != colour::native;
    const u32 clip_point = object.method[SIFM_CLIP_POINT >> 2], clip_size = object.method[SIFM_CLIP_SIZE >> 2];
    const u32 out_point = object.method[SIFM_OUT_POINT >> 2], out_size = object.method[SIFM_OUT_SIZE >> 2];
    const s32 cx = static_cast<s16>(clip_point), cy = static_cast<s16>(clip_point >> 16), ox = static_cast<s16>(out_point), oy = static_cast<s16>(out_point >> 16);
    t.clip(cx, cy, cx + static_cast<s32>(clip_size & 0xffff), cy + static_cast<s32>(clip_size >> 16));
    t.clip(ox, oy, ox + static_cast<s32>(out_size & 0xffff), oy + static_cast<s32>(out_size >> 16));
    if (t.x0 >= t.x1 || t.y0 >= t.y1) return true;
    const s64 du = static_cast<s32>(object.method[SIFM_DU_DX >> 2]), dv = static_cast<s32>(object.method[SIFM_DV_DY >> 2]);
    const u32 point = object.method[SIFM_POINT >> 2];
    const s64 u0 = static_cast<s64>(point & 0xffff) << 16, v0 = static_cast<s64>(point >> 16) << 16; // 12.4 to 12.20
    const dma_object source = gpu.dma_decode(dma);
    const u32 offset = object.method[SIFM_OFFSET >> 2];
    const s32 pitch = static_cast<s16>(format & 0xffff);
    std::vector<u32> rows[2]{std::vector<u32>(w), std::vector<u32>(w)};
    std::vector<u8> readable[2]{std::vector<u8>(w), std::vector<u8>(w)};
    s64 loaded[2]{-1, -1};
    const auto row_of = [&](s64 v, u32 keep) -> u32 {
        v = std::clamp<s64>(v, 0, static_cast<s64>(h) - 1);
        for (u32 k = 0; k < 2; ++k)
            if (loaded[k] == v) return k;
        const u32 k = keep == 0 ? 1 : 0;
        read_row(gpu, source, offset, pitch, bytes, 0, static_cast<s32>(v), w, rows[k].data(), readable[k].data());
        loaded[k] = v;
        return k;
    };
    const s64 half = centre ? 1 << 19 : 0;
    std::vector<u32> line(static_cast<size_t>(t.x1 - t.x0));
    std::vector<u8> drawn(static_cast<size_t>(t.x1 - t.x0));
    for (s32 y = t.y0; y < t.y1; ++y) {
        const s64 v = v0 + static_cast<s64>(y - oy) * dv + (half ? dv / 2 : 0);
        for (s32 x = t.x0; x < t.x1; ++x) {
            const s64 u = u0 + static_cast<s64>(x - ox) * du + (half ? du / 2 : 0);
            const size_t i = static_cast<size_t>(x - t.x0);
            if (!bilinear) {
                const u32 k = row_of(v >> 20, 2);
                const u32 column = static_cast<u32>(std::clamp<s64>(u >> 20, 0, w - 1));
                line[i] = rows[k][column];
                drawn[i] = readable[k][column];
                continue;
            }
            const s64 su = u - half, sv = v - half;
            const u32 fu = static_cast<u32>(su >> 12 & 0xff), fv = static_cast<u32>(sv >> 12 & 0xff);
            const u32 c0 = static_cast<u32>(std::clamp<s64>(su >> 20, 0, w - 1)), c1 = static_cast<u32>(std::clamp<s64>((su >> 20) + 1, 0, w - 1));
            const u32 top = row_of(sv >> 20, 2);
            const u32 t0 = to_argb(from, rows[top][c0]), t1 = to_argb(from, rows[top][c1]);
            const bool top_readable = readable[top][c0] && readable[top][c1];
            const u32 bottom = row_of((sv >> 20) + 1, top);
            const u32 b0 = to_argb(from, rows[bottom][c0]), b1 = to_argb(from, rows[bottom][c1]);
            u32 argb = 0;
            for (u32 shift = 0; shift < 32; shift += 8) {
                const u32 a = t0 >> shift & 0xff, b = t1 >> shift & 0xff, c = b0 >> shift & 0xff, d = b1 >> shift & 0xff;
                const u32 upper = a * (256 - fu) + b * fu, lower = c * (256 - fu) + d * fu;
                argb |= ((upper * (256 - fv) + lower * fv) >> 16) << shift;
            }
            line[i] = argb;
            drawn[i] = top_readable && readable[bottom][c0] && readable[bottom][c1];
        }
        t.span(t.x0, y, static_cast<u32>(t.x1 - t.x0), line.data(), 1, drawn.data(), bilinear ? colour::a8r8g8b8 : from);
    }
    return true;
}

bool sifm_method(core &gpu, object_2d &sifm, u32 method, u32 parameter) {
    switch (method) {
        case 0x2fc: case SIFM_OPERATION: case SIFM_CLIP_POINT: case SIFM_CLIP_SIZE: case SIFM_OUT_POINT:
        case SIFM_OUT_SIZE: case SIFM_DU_DX: case SIFM_DV_DY: case SIFM_SIZE: case SIFM_FORMAT: case SIFM_OFFSET:
            return true;
        case SIFM_COLOR_FORMAT: {
            colour c;
            u32 bytes;
            return sifm_colour(parameter, c, bytes);
        }
        case SIFM_POINT: return draw_scaled_from_memory(gpu, sifm);
        default: return false;
    }
}

bool blit_on_renderer(core &gpu, const target &t, const object_2d &surface, const dma_object &source, s32 in_x,
                      s32 in_y, s32 out_x, s32 out_y, u32 w, u32 h) {
    if (!gpu.host.capture_render_commands || !gpu.host.renderer.blit_source || t.swizzle || t.patterned ||
        (t.operation == ROP_AND && t.rop != 0xcc) || (t.bytes != 2 && t.bytes != 4) || t.spare.mask == 0x80000000)
        return false;
    const s32 source_pitch = static_cast<s16>(surface.method[SURF_PITCH >> 2]);
    if (source_pitch <= 0 || t.pitch <= 0 || source_pitch % static_cast<s32>(t.bytes) || t.pitch % static_cast<s32>(t.bytes)) return false;
    const s32 x0 = std::max({out_x, t.x0, 0}), y0 = std::max({out_y, t.y0, 0});
    const s32 x1 = static_cast<s32>(std::min<s64>(static_cast<s64>(out_x) + w, t.x1)), y1 = static_cast<s32>(std::min<s64>(static_cast<s64>(out_y) + h, t.y1));
    const s32 source_x = in_x + (x0 - out_x), source_y = in_y + (y0 - out_y);
    if (x0 >= x1 || y0 >= y1 || source_x < 0 || source_y < 0) return false;
    const u32 width = static_cast<u32>(x1 - x0), height = static_cast<u32>(y1 - y0);
    struct span { u32 local; u64 begin, end; };
    const auto reach = [&](const dma_object &dma, u32 offset, s32 pitch, s32 x, s32 y, span &out) {
        const u64 first = static_cast<u64>(y) * static_cast<u32>(pitch) + static_cast<u64>(x) * t.bytes, length = first + static_cast<u64>(height - 1) * static_cast<u32>(pitch) + static_cast<u64>(width) * t.bytes;
        dma_address at;
        if (static_cast<u64>(offset) + length > 0xffffffffull || !gpu.dma_translate(dma, offset, static_cast<u32>(length), at) ||
            (at.target != dma_target::local && at.target != dma_target::local_tiled))
            return false;
        const u64 base = gpu.port.backing_address ? gpu.port.backing_address(gpu.port.context, at.address) : at.address;
        out = {at.address, base + first, base + length};
        return out.end <= gpu.memory_size;
    };
    span from, to;
    if (!reach(source, surface.method[SURF_OFFSET_SOURCE >> 2], source_pitch, source_x, source_y, from) ||
        !reach(t.dma, t.offset, t.pitch, x0, y0, to) || (from.begin < to.end && to.begin < from.end))
        return false;
    const auto &host = gpu.host;
    if (!host.recorded_writes.touches(from.begin, from.end) &&
        !(from.begin < host.store_end && from.end > host.store_begin && gpu.stores_pending(static_cast<u32>(from.begin), static_cast<u32>(from.end))))
        return false;
    u32 format = 0;
    if (!host.renderer.blit_source(host.renderer.context, from.local, static_cast<u32>(source_pitch), t.bytes, static_cast<u32>(source_x) + width,
                                   static_cast<u32>(source_y) + height, format))
        return false;
    graphics::blit_capture_t blit;
    auto &surface_state = blit.surface_state;
    surface_state.color_offset = to.local;
    surface_state.pitch = static_cast<u32>(t.pitch);
    // The source's colour (and zeta) format, one sample a pixel, in rows.
    surface_state.format = (format & 0xff) | 0x100;
    surface_state.type = 1;
    surface_state.clip_w = static_cast<u32>(x1);
    surface_state.clip_h = static_cast<u32>(y1);
    blit.source_offset = from.local;
    blit.source_pitch = static_cast<u32>(source_pitch);
    blit.source_x = static_cast<u32>(source_x);
    blit.source_y = static_cast<u32>(source_y);
    blit.x = static_cast<u32>(x0);
    blit.y = static_cast<u32>(y0);
    blit.width = width;
    blit.height = height;
    if (t.operation == BLEND_AND) blit.beta = t.beta;
    if (t.spare.mask) blit.alpha = t.spare.value ? blit.ones : blit.zeros;
    gpu.note_recorded(surface_state, true, nullptr, 0);
    if (gpu.host.recorded_reads.add(from.begin, from.end, gpu.memory_size)) gpu.publish_pending();
    if (gpu.keep_texture_versions.load(std::memory_order_relaxed)) gpu.host.recorded_other_reads.add(from.begin, from.end, gpu.memory_size);
    gpu.host.render_commands.emplace_back(blit);
    return true;
}

void discard_covered(core &gpu, const target &t, s32 out_x, s32 out_y, u32 w, u32 h, const std::vector<u8> &readable) {
    if (!gpu.host.renderer.discard || !t.draws_all(colour::native) || t.swizzle || t.patterned ||
        (t.operation == ROP_AND && t.rop != 0xcc) || t.operation == BLEND_AND || t.pitch <= 0)
        return;
    const s32 x0 = std::max({out_x, t.x0, 0}), y0 = std::max({out_y, t.y0, 0});
    const s32 x1 = static_cast<s32>(std::min<s64>(static_cast<s64>(out_x) + w, t.x1)), y1 = static_cast<s32>(std::min<s64>(static_cast<s64>(out_y) + h, t.y1));
    if (x0 >= x1 || y0 >= y1 || (y1 - y0 > 1 && static_cast<s64>(x1 - x0) * t.bytes != t.pitch)) return;
    for (s32 y = y0; y < y1; ++y)
        if (std::memchr(&readable[static_cast<size_t>(y - out_y) * w + static_cast<size_t>(x0 - out_x)], 0, static_cast<size_t>(x1 - x0))) return;
    const s64 start = static_cast<s64>(t.offset) + static_cast<s64>(y0) * t.pitch + static_cast<s64>(x0) * t.bytes;
    const s64 length = static_cast<s64>(y1 - y0 - 1) * t.pitch + static_cast<s64>(x1 - x0) * t.bytes;
    dma_address at;
    if (start % t.bytes || start + length > 0xffffffffll || !gpu.dma_translate(t.dma, static_cast<u32>(start), static_cast<u32>(length), at) ||
        (at.target != dma_target::local && at.target != dma_target::local_tiled))
        return;
    const u64 base = gpu.port.backing_address ? gpu.port.backing_address(gpu.port.context, at.address) : at.address;
    if (base + length > gpu.memory_size) return;
    gpu.hand_over_for(base, base + length, true);
    gpu.host.renderer.discard(gpu.host.renderer.context, static_cast<u32>(base), static_cast<u32>(base + length));
}

// Overlapping copies see the original pixels, as the hardware's direction-aware copy does.
bool blit_bytes(core &gpu, target &t, const object_2d &surface, const dma_object &source, s32 in_x, s32 in_y,
                s32 out_x, s32 out_y, u32 w, u32 h) {
    if (t.swizzle || t.patterned || t.spare.mask || !(t.operation == SRCCOPY || (t.operation == ROP_AND && t.rop == 0xcc)))
        return false;
    const u32 bytes = t.bytes;
    const u64 row_bytes = static_cast<u64>(w) * bytes;
    const s32 pitch = static_cast<s16>(surface.method[SURF_PITCH >> 2]);
    const u32 offset = surface.method[SURF_OFFSET_SOURCE >> 2];
    const u64 total = row_bytes * h;
    if (!total) return false;
    std::vector<u8> pixels(total);
    const auto whole = [&](const dma_object &dma, s64 start, dma_address &at) {
        return start >= 0 && !(start % bytes) && start + static_cast<s64>(total) <= 0x100000000ll && total <= 0xffffffffu &&
               gpu.dma_translate(dma, static_cast<u32>(start), static_cast<u32>(total), at) &&
               (at.target == dma_target::local || at.target == dma_target::local_tiled);
    };
    const s64 source_start = static_cast<s64>(offset) + static_cast<s64>(in_y) * pitch + static_cast<s64>(in_x) * bytes;
    dma_address at;
    const u8 *memory = nullptr;
    const bool source_whole = static_cast<u64>(pitch) == row_bytes && whole(source, source_start, at) &&
                              (memory = gpu.dma_bytes(at, static_cast<u32>(total)));
    if (source_whole) std::memcpy(pixels.data(), memory, total);
    for (u32 row = 0; row < h && !source_whole; ++row) {
        s64 position = static_cast<s64>(offset) + (static_cast<s64>(in_y) + row) * pitch + static_cast<s64>(in_x) * bytes;
        u8 *into = &pixels[row * row_bytes];
        for (u64 done = 0; done < row_bytes;) {
            if (position < 0 || position % bytes || position + bytes > 0x100000000ll) return false;
            const u32 room = page_room(source, static_cast<u32>(position));
            const u32 n = static_cast<u32>(std::min<u64>(row_bytes - done, room - room % bytes));
            if (!n) return false;
            if (!gpu.dma_translate(source, static_cast<u32>(position), n, at) || !(memory = gpu.dma_bytes(at, n))) return false;
            std::memcpy(into + done, memory, n);
            done += n;
            position += n;
        }
    }
    discard_covered(gpu, t, out_x, out_y, w, h, std::vector<u8>(static_cast<size_t>(w) * h, 1));
    const s64 destination_start = static_cast<s64>(t.offset) + static_cast<s64>(out_y) * t.pitch + static_cast<s64>(out_x) * bytes;
    if (static_cast<u64>(t.pitch) == row_bytes && out_x >= t.x0 && out_y >= t.y0 && static_cast<s64>(out_x) + w <= t.x1 &&
        static_cast<s64>(out_y) + h <= t.y1 && whole(t.dma, destination_start, at) && gpu.dma_bytes(at, static_cast<u32>(total))) {
        gpu.dma_store(at, pixels.data(), static_cast<u32>(total));
        return true;
    }
    for (u32 row = 0; row < h; ++row) t.copy_row(out_x, out_y + static_cast<s32>(row), w, &pixels[row * row_bytes]);
    return true;
}

// BLIT: a rectangle from the surface's source to its destination, in the surface format.
bool blit(core &gpu, const object_2d &object) {
    target t{gpu};
    if (!prepare(gpu, object, t)) return false;
    const object_2d &surface = *surface_of(gpu, object);
    const u32 dma = surface.method[SURF_DMA_SOURCE >> 2];
    if (!dma) return false;
    const dma_object source = gpu.dma_decode(dma);
    const u32 in = object.method[BLIT_POINT_IN >> 2], out = object.method[BLIT_POINT_OUT >> 2], size = object.method[BLIT_SIZE >> 2];
    const u32 w = size & 0xffff, h = size >> 16;
    if (blit_on_renderer(gpu, t, surface, source, static_cast<s16>(in), static_cast<s16>(in >> 16), static_cast<s16>(out), static_cast<s16>(out >> 16), w, h)) return true;
    if (blit_bytes(gpu, t, surface, source, static_cast<s16>(in), static_cast<s16>(in >> 16), static_cast<s16>(out),
                   static_cast<s16>(out >> 16), w, h))
        return true;
    // Overlapping copies see the original pixels, as the hardware's direction-aware copy does.
    std::vector<u32> pixels(static_cast<size_t>(w) * h);
    std::vector<u8> readable(static_cast<size_t>(w) * h);
    for (u32 row = 0; row < h; ++row)
        read_row(gpu, source, surface.method[SURF_OFFSET_SOURCE >> 2], static_cast<s16>(surface.method[SURF_PITCH >> 2]), t.bytes,
                 static_cast<s16>(in), static_cast<s16>(in >> 16) + static_cast<s32>(row), w, &pixels[static_cast<size_t>(row) * w], &readable[static_cast<size_t>(row) * w]);
    discard_covered(gpu, t, static_cast<s16>(out), static_cast<s16>(out >> 16), w, h, readable);
    for (u32 row = 0; row < h; ++row)
        t.span(static_cast<s16>(out), static_cast<s16>(out >> 16) + static_cast<s32>(row), w, &pixels[static_cast<size_t>(row) * w], 1, &readable[static_cast<size_t>(row) * w], colour::native);
    return true;
}

bool blit_method(core &gpu, object_2d &object, u32 method) {
    switch (method) {
        case OPERATION: case BLIT_POINT_IN: case BLIT_POINT_OUT: return true;
        case BLIT_SIZE: return blit(gpu, object);
        default: return false;
    }
}

// Context objects only hold state for the drawing that reads it.
bool context_method(u32 cls, u32 method) {
    switch (cls) {
        case BETA: return method == BETA_VALUE;
        case CLIP: return method == CLIP_POINT || method == CLIP_SIZE;
        case ROP: return method == ROP_VALUE;
        case PATTERN: return (method >= 0x300 && method <= 0x31c) || (method >= 0x400 && method < 0x800);
        case SURF2D_NV4: case SURF2D: return method >= 0x300 && method <= 0x30c;
        case SWZSURF_NV4: case SWZSURF: return method == SWZ_FORMAT || method == SWZ_OFFSET;
        default: return false;
    }
}

bool m2mf_copy(core &gpu, const object_2d &object) {
    const u32 in = object.method[M2MF_DMA_BUFFER_IN >> 2], out = object.method[M2MF_DMA_BUFFER_OUT >> 2];
    const u32 length = object.method[M2MF_LINE_LENGTH_IN >> 2], lines = object.method[M2MF_LINE_COUNT >> 2];
    // The plain byte-for-byte format: both multipliers 1.
    if (!in || !out || (object.method[M2MF_FORMAT >> 2] & 0x707) != 0x101) return false;
    const dma_object source = gpu.dma_decode(in), destination = gpu.dma_decode(out);
    for (u32 line = 0; line < lines; ++line) {
        const u32 from = object.method[M2MF_OFFSET_IN >> 2] + line * object.method[M2MF_PITCH_IN >> 2];
        const u32 to = object.method[M2MF_OFFSET_OUT >> 2] + line * object.method[M2MF_PITCH_OUT >> 2];
        for (u32 done = 0; done < length;) {
            const u32 chunk = std::min({length - done, page_room(source, from + done), page_room(destination, to + done)});
            dma_address src, dst;
            const u8 *bytes = nullptr;
            if (!gpu.dma_translate(source, from + done, chunk, src) || !gpu.dma_translate(destination, to + done, chunk, dst) ||
                !(bytes = gpu.dma_bytes(src, chunk)) || !gpu.dma_store(dst, bytes, chunk))
                break;
            done += chunk;
        }
    }
    return true;
}

bool continues_upload(const object_2d &object, u32 method) {
    switch (static_cast<stream>(object.upload_kind)) {
        case stream::ifc: case stream::iifc: case stream::sifc: case stream::texup: return method >= 0x400 && method < 0x2000;
        case stream::gdi_c: return method >= 0x800 && method < 0xa00;
        case stream::gdi_e: return method >= 0xc00 && method < 0xe00;
        default: return false;
    }
}
}

// A notifier is 16 bytes at a fixed slot of the notify DMA object: the PTIMER time as of the
// write, then two zero words; software waits for the last one to become zero. Ordinary
// notifications use slot 0 and M2MF slot 10h (envytools graph/intro).
void core::write_notifier(u32 dma, u32 slot) {
    dma_address at;
    if (dma && dma_translate(dma_decode(dma), slot, 16, at)) write_notifier_at(at);
}

void core::write_notifier_at(const dma_address &at) {
    u32 words[4]{};
    if (!ptimer.read(0x400, words[0])) words[0] = 0;
    if (!ptimer.read(0x410, words[1])) words[1] = 0;
    dma_store(at, words, sizeof words);
}

void core::place(deferred_completion &completion, u32 bytes) {
    completion.placed = completion.dma && dma_translate(dma_decode(completion.dma), completion.offset, bytes, completion.at);
}

void core::notify_interrupt(u32 subchannel, u32 method, u32 parameter) {
    pgraph.trapped_addr = ((pfifo.cache.push1 & 0x1f) << 20) | ((subchannel & 7) << 16) | (method & 0x1fff);
    pgraph.trapped_data = parameter;
    pgraph.nsource |= 1;
    pgraph.pending |= graphics::intr_notify;
}

void core::draw_waiting_upload() {
    if (!g2d.pending) return;
    const auto it = g2d.objects.find(g2d.pending);
    g2d.pending = 0;
    if (it != g2d.objects.end()) draw_waiting(*this, it->second);
}

bool core::continues_waiting_upload(u32 subchannel, u32 method) const {
    if (pgraph.context_cache[subchannel & 7][4] != g2d.pending) return false;
    const auto it = g2d.objects.find(g2d.pending);
    return it != g2d.objects.end() && continues_upload(it->second, method);
}

bool core::waits_for_renderer_2d(u32 subchannel, u32, u32 method) const {
    const auto it = g2d.objects.find(pgraph.context_cache[subchannel & 7][4]);
    return (method == WAIT_FOR_IDLE && port.wait_for_idle_holds) ||
           (it != g2d.objects.end() && it->second.notify_pending && method != NOTIFY);
}

bool core::pgraph_2d_method(u32 subchannel, u32 cls, u32 method, u32 parameter) {
    const u32 instance = pgraph.context_cache[subchannel & 7][4];
    object_2d &object = g2d.objects[instance];
    object.cls = cls;
    if (object_reference(method) && parameter) {
        u32 resolved, engine;
        parameter = ramht_lookup(parameter, pfifo.cache.push1 & 0x1f, resolved, engine) ? resolved : 0;
    }
    object.method[(method >> 2) & 0x7ff] = parameter;
    bool implemented = true;
    if (method == NOTIFY) {
        implemented = parameter <= 1;
        if (implemented) object.notify_type = parameter;
    } else if (method != NOP && method != WAIT_FOR_IDLE && !object_reference(method)) {
        switch (cls) {
            case M2MF:
                if (method != M2MF_BUFFER_NOTIFY) {
                    implemented = method >= M2MF_OFFSET_IN && method < M2MF_BUFFER_NOTIFY;
                } else if ((implemented = m2mf_copy(*this, object))) {
                    write_notifier(object.method[DMA_NOTIFY >> 2], 0x10);
                    if (parameter == 1) notify_interrupt(subchannel, method, parameter);
                }
                break;
            case GDI: implemented = gdi_method(*this, object, method, parameter); break;
            case IFC: case IFC_NV5: case IFC_NV10: implemented = ifc_method(*this, object, method, parameter); break;
            case BLIT: case BLIT_NV15: implemented = blit_method(*this, object, method); break;
            case SIFC: case SIFC_NV4: implemented = sifc_method(*this, object, method, parameter); break;
            case IIFC: case IIFC_NV4: implemented = iifc_method(*this, object, method, parameter); break;
            case SIFM: case SIFM_NV4: case SIFM_NV5: implemented = sifm_method(*this, object, method, parameter); break;
            case TEXUP: implemented = texup_method(*this, object, method, parameter); break;
            case PATTERN:
                // PGRAPH holds the bound pattern's state in its own registers, where the CPU can read
                // it: the first monochrome colour is PATT_COLOR0. The RXDK demo's Direct3D sends its
                // pushbuffer progress through it and polls the register.
                if (method == PATT_BITMAP_COLOR) {
                    const deferred_completion progress{deferred_completion::kind::pattern_colour, 0, 0, 0, parameter};
                    if (!defer_completion(progress)) complete(progress);
                }
                implemented = context_method(cls, method);
                break;
            default: implemented = context_method(cls, method); break;
        }
    }
    // A NOTIFY takes effect once the next method on the object completes (envytools graph/intro).
    if (method != NOTIFY && object.notify_pending) {
        object.notify_pending = false;
        write_notifier(object.method[DMA_NOTIFY >> 2], 0);
        if (object.notify_type == 1) notify_interrupt(subchannel, method, parameter);
        else pgraph.notify = 0;
    }
    if (method == NOTIFY && implemented) {
        object.notify_pending = true;
        pgraph.notify = graphics::notify_armed | (parameter == 1 ? graphics::notify_awaken : 0u);
    }
    if (pixels_waiting(object)) g2d.pending = instance;
    else if (g2d.pending == instance) g2d.pending = 0;
    return implemented;
}
}
