#include "../nvxx.h"
#include <algorithm>
#include "../regs.h"
#include <cstdio>

namespace NVxx {
bool core::pcrtc_read(u32 offset, u8 width, u32 &value) {
    if ((width != 1 && width != 2 && width != 4) || (offset & 3) + width > 4) return false;
    u32 word{};
    switch (offset & ~3u) {
        case regs::PCRTC_START: word = pcrtc.start; break;
        case regs::PCRTC_RASTER: word = pcrtc.raster++; break;
        case regs::PCRTC_INTR: word = pcrtc.pending; break;
        case regs::PCRTC_INTR_ENABLE: word = pcrtc.enable; break;
        case regs::PCRTC_RASTER_STATUS: {
            u32 line;
            bool vblank;
            if (!port.beam || !port.beam(port.context, line, vblank)) return false;
            word = (line & 0x7ff) | (vblank ? 1u << 16 : 0);
            break;
        }
        case regs::PCRTC_CURSOR_ADDRESS: word = pcrtc.cursor_address; break;
        case regs::PCRTC_CURSOR_CONFIG: word = pcrtc.cursor_config; break;
        default: return false;
    }
    const u32 bits = width * 8, shift = (offset & 3) * 8;
    value = (word >> shift) & (bits == 32 ? 0xffffffffu : (1u << bits) - 1);
    return true;
}

bool core::pcrtc_write(u32 offset, u8 width, u32 value) {
    if ((width != 1 && width != 2 && width != 4) || (offset & 3) + width > 4) return false;
    const u32 bits = width * 8, shift = (offset & 3) * 8;
    const u32 lane = (bits == 32 ? 0xffffffffu : (1u << bits) - 1) << shift;
    const u32 written = (value << shift) & lane;
    switch (offset & ~3u) {
        case regs::PCRTC_START: {
            const u32 start = ((pcrtc.start & ~lane) | written) & 0x07ffffff;
            const bool moved = start != pcrtc.start;
            if (moved) {
                ++scanout_starts;
                self_flipped = guest_flips == scanout_flips;
                if (!self_flipped) callback_changes = callback_count = 0;
                else {
                    ++callback_changes;
                    callback_count += callbacks_since_change;
                    if (callback_changes >= 64) {
                        callback_changes /= 2;
                        callback_count /= 2;
                    }
                }
                callbacks_since_change = 0;
                callback_streak = callback_changes >= 8 && callback_count * 4 >= callback_changes * 3 && callback_count * 4 <= callback_changes * 5 ? 8 : 0;
                scanout_flips = guest_flips;
                scanout_vblank = vblanks;
                if (host.flipped_at == ~0u) host.flipped_at = static_cast<u32>(host.render_commands.size());
                if (host.flushes_at_flip()) {
                    if (!host.render_commands.empty()) flush_render_commands();
                    else if (host.renderer.flush) host.renderer.flush(host.renderer.context); // ends the frame with nothing to draw
                }
            }
            pcrtc.start = start;
            if (moved && port.scanout_moved) port.scanout_moved(port.context);
            return true;
        }
        case regs::PCRTC_RASTER: return true;
        case regs::PCRTC_INTR: pcrtc.pending &= ~(written & regs::pcrtc_vblank); return true;
        case regs::PCRTC_INTR_ENABLE: pcrtc.enable = ((pcrtc.enable & ~lane) | written) & regs::pcrtc_vblank; return true;
        case regs::PCRTC_CURSOR_ADDRESS: pcrtc.cursor_address = (pcrtc.cursor_address & ~lane) | written; return true;
        case regs::PCRTC_CURSOR_CONFIG: pcrtc.cursor_config = (pcrtc.cursor_config & ~lane) | written; return true;
        default: return false;
    }
}

void core::vblank(bool flush) {
    take_commands_left();
    if (flush) flush_render_commands();
    ++vblanks;
    complete_reports_at_vblank();
    advance_renderer();
    draw_waiting_upload();
    pvideo.vblank();
    pcrtc.pending |= regs::pcrtc_vblank;
}
}
