#include "steel_battalion_panel.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "emusyne_build_config.h"
#include "app_settings.h"
#include "full_sys.h"
#include "imgui.h"
#include <SDL3/SDL_misc.h>
#include "imgui_internal.h"
#include "virtual_input.h"
#include "host_usb_steel_battalion.h"
#include "helpers/device_report_link.h"
#include "helpers/hardware_session.h"
#include "helpers/physical_io.h"
#if EMUSYNE_HAS_CORE(xbox)
#include "system/xbox/usb/xbox_steel_battalion.h"
#endif

namespace {
std::optional<bool> open_flag;
bool open_flag_loaded{};
// Frames left to keep a just-opened panel above the windows that appear with a starting machine (its picture),
// until the pointer is used.
u32 raise_frames{};

std::optional<bool> &open_value(const AppSettings &settings) {
    if (!open_flag_loaded) {
        open_flag = settings.get_steel_battalion_panel_open();
        open_flag_loaded = true;
        if (open_flag.value_or(false)) raise_frames = 300;
    }
    return open_flag;
}

bool is_steel_battalion(const emulation_session &session, const device_interface_instance &interface) {
    const device_instance *owner = session.find_device(interface.owner_id);
    return owner && owner->type && owner->type->id.value == "xbox.steel_battalion";
}
}

bool steel_battalion_panel_open(const AppSettings &settings) {
    return open_value(settings).value_or(false);
}

void set_steel_battalion_panel_open(AppSettings &settings, bool open) {
    open_value(settings) = open;
    settings.set_steel_battalion_panel_open(open);
    raise_frames = open ? 300 : 0;
}

bool steel_battalion_controls(const full_system *fsys, const physical_io_device *pio) {
    if (!fsys || !pio || !fsys->machine || !fsys->machine->devices) return false;
    const emulation_session &session = *fsys->machine->devices;
    const device_interface_instance *interface = session.find_interface(HID_CONTROLLER, pio);
    return interface && is_steel_battalion(session, *interface);
}

// The wiki's guide to a real controller: the Xbox-to-USB cable, and per OS what lets Emusyne use it (Zadig's WinUSB
// on Windows, nothing on macOS, a udev rule on Linux).
void open_real_steel_battalion_guide() {
    SDL_OpenURL("https://github.com/raddad772/emusyne/wiki/Real-Steel-Battalion-Controller");
}

#if EMUSYNE_HAS_CORE(xbox)
namespace {
using sbc = XBOX::USB::steel_battalion;

// The buttons and switches by their catalog ids, in the controller's HID order.
enum button : u32 {
    main_weapon, fire, lock_on, eject, cockpit_hatch, ignition, start, open_close, map_zoom, mode_select,
    sub_monitor, zoom_in, zoom_out, fss, manipulator, line_color, washing, extinguisher, chaff, tank_detach,
    override_button, night_scope, f1, f2, f3, weapon_main, weapon_sub, magazine_change, comm_1, comm_2, comm_3,
    comm_4, comm_5, sight_change, filter_control, oxygen_supply, fuel_flow_rate, buffer_material, vt_location,
    panel_buttons
};
static_assert(panel_buttons == sbc::momentary_buttons + sbc::toggles);
constexpr const char *button_ids[panel_buttons]{
    "main_weapon", "fire", "lock_on", "eject", "cockpit_hatch", "ignition", "start", "open_close", "map_zoom",
    "mode_select", "sub_monitor", "zoom_in", "zoom_out", "fss", "manipulator", "line_color", "washing",
    "extinguisher", "chaff", "tank_detach", "override", "night_scope", "f1", "f2", "f3", "weapon_main",
    "weapon_sub", "magazine_change", "comm_1", "comm_2", "comm_3", "comm_4", "comm_5", "sight_change",
    "filter_control", "oxygen_supply", "fuel_flow_rate", "buffer_material", "vt_location"};
constexpr const char *axis_ids[sbc::axis_count]{
    "aim_x", "aim_y", "rotation", "sight_x", "sight_y", "pedal_left", "pedal_middle", "pedal_right", "tuner", "gear"};
// The lit panel buttons, EJECT to COMM 5, light the lamp of output nibble button + 1; the gear lamps R, N, 1-5 are
// nibbles 35-41.
constexpr u32 gear_lamps = 35;
constexpr u32 gear_count = 7;
constexpr const char *gear_names[gear_count]{"R", "N", "1", "2", "3", "4", "5"};

// The device takes presses at a frame's start (latch_input): a press held until the frame count has moved on twice
// spanned a whole frame, and so did a release.
constexpr u64 press_frames = 2;
bool frames_passed(u64 now, u64 since) {
    return now < since || now >= since + press_frames;
}

// A switch's presses, one a click: pressing, then released, a frame each at least.
struct switch_presses {
    u32 queued{};
    u8 phase{}; // 0 idle, 1 pressing, 2 released
    u64 at{};
    u8 before{}; // its position as the press began
};

// The tuner's or gear lever's position the panel sets outright, held on its axis until the device took it.
struct position_set {
    i32 target{-1};
    u64 at{};
};

struct panel_state {
    const physical_io_device *pio{};
    std::array<HID_digital_button *, panel_buttons> buttons{};
    std::array<std::string_view, panel_buttons> labels{};
    std::array<HID_analog_axis *, sbc::axis_count> axes{};
    std::array<bool, panel_buttons> mouse{}; // held by the pointer this frame
    std::array<u64, panel_buttons> pressed_at{};
    std::array<bool, panel_buttons> pressed_once{};
    std::array<switch_presses, sbc::toggles> toggles{};
    position_set tuner{}, gear{};
    // The aiming lever stays where it was put, until a bound key or pad axis moves it.
    bool aim_held{};
    std::array<u32, 2> aim{32768, 32768};
    std::array<i64, sbc::axis_count> drag{}; // a spring axis's value while the pointer holds it, else -1
    u8 grip_mode{}; // the rotation lever's grip: 1 the lever, 2 the sight stick, 3 the stick pressed
    ImVec2 grab{};
    bool cover_open{};
    bool seen{};
    // A real controller on the host's USB feeding the device: its latest report, shown in place of the controls.
    bool real_live{};
    std::array<u8, sbc::report_size> real{};
    int port{};
};

void bind(panel_state &state, const device_interface_instance &interface, const physical_io_device *pio) {
    state = {};
    state.pio = pio;
    for (u32 b = 0; b < panel_buttons; ++b)
        state.buttons[b] = static_cast<HID_digital_button *>(interface.resolved_control(button_ids[b]));
    for (u32 a = 0; a < sbc::axis_count; ++a)
        state.axes[a] = static_cast<HID_analog_axis *>(interface.resolved_control(axis_ids[a]));
    if (interface.description)
        for (const hid_control_description &control : interface.description->controls)
            for (u32 b = 0; b < panel_buttons; ++b)
                if (control.id.value == button_ids[b]) state.labels[b] = control.label;
}

u8 indicator(const JSM_CONTROLLER &controller, u32 index) {
    return index < controller.indicators.size() ? controller.indicators[index] : 0;
}

// An axis's value as shown: a real controller's, else the device's (centered, or released, without either).
u32 shown_value(const panel_state &state, u32 a) {
    if (state.real_live) return sbc::report_axis(state.real, a);
    if (state.axes[a]) return state.axes[a]->value;
    return a <= sbc::sight_y ? 32768u : 0u;
}

// A toggle as it is about to be: its position, flipped by a press the device has not taken yet and by each click
// still waiting.
bool toggle_shown(const panel_state &state, const JSM_CONTROLLER &controller, u32 t) {
    const switch_presses &presses = state.toggles[t];
    bool on = indicator(controller, sbc::toggle_indicator + t) != 0;
    if (presses.phase == 1 && on == (presses.before != 0)) on = !on;
    if (presses.queued & 1) on = !on;
    return on;
}

u32 position_shown(const position_set &set, const JSM_CONTROLLER &controller, u32 index) {
    return set.target >= 0 ? static_cast<u32>(set.target) : indicator(controller, index);
}

void request_position(position_set &set, u32 value, u32 current, u64 frames) {
    if (set.target < 0 && value == current) return;
    if (set.target == static_cast<i32>(value)) return;
    set.target = static_cast<i32>(value);
    set.at = frames;
}

// The panel's presses and positions into the controls' virtual sources, before the frame's input resolves.
void service(panel_state &state, const JSM_CONTROLLER &controller, u64 frames) {
    for (u32 b = 0; b <= sight_change; ++b) {
        HID_digital_button *button = state.buttons[b];
        if (!button) continue;
        const bool held = state.mouse[b] || (state.pressed_once[b] && !frames_passed(frames, state.pressed_at[b]));
        button->virtual_state = held ? 1u : 0u;
        button->resolve_input();
    }
    for (u32 t = 0; t < sbc::toggles; ++t) {
        switch_presses &presses = state.toggles[t];
        if (presses.phase == 1 && frames_passed(frames, presses.at)) {
            presses.phase = 2;
            presses.at = frames;
        } else if (presses.phase == 2 && frames_passed(frames, presses.at)) {
            presses.phase = 0;
        }
        if (presses.phase == 0 && presses.queued) {
            --presses.queued;
            presses.phase = 1;
            presses.at = frames;
            presses.before = indicator(controller, sbc::toggle_indicator + t);
        }
        if (HID_digital_button *button = state.buttons[sbc::momentary_buttons + t]) {
            button->virtual_state = presses.phase == 1 ? 1u : 0u;
            button->resolve_input();
        }
    }
    // A bound key or pad axis that moves the aiming lever takes it back from the panel.
    for (u32 a : {sbc::aim_x, sbc::aim_y})
        if (state.axes[a] && state.axes[a]->physical_value != state.axes[a]->neutral) state.aim_held = false;
    for (u32 a = 0; a < sbc::axis_count; ++a) {
        HID_analog_axis *axis = state.axes[a];
        if (!axis) continue;
        if (a == sbc::aim_x || a == sbc::aim_y) {
            axis->virtual_active = state.aim_held ? 1u : 0u;
            axis->virtual_value = state.aim[a == sbc::aim_y];
        } else if (a == sbc::tuner_axis || a == sbc::gear_axis) {
            position_set &set = a == sbc::tuner_axis ? state.tuner : state.gear;
            if (set.target >= 0 && frames_passed(frames, set.at)) set.target = -1;
            axis->virtual_active = set.target >= 0 ? 1u : 0u;
            if (set.target >= 0) axis->virtual_value = static_cast<u32>(set.target);
        } else {
            axis->virtual_active = state.drag[a] >= 0 ? 1u : 0u;
            if (state.drag[a] >= 0) axis->virtual_value = static_cast<u32>(state.drag[a]);
        }
        axis->resolve_input();
    }
}

// Drawing: a 1000 x 570 canvas, scaled to fit the window.
constexpr f32 canvas_w = 1000.0f, canvas_h = 570.0f;
constexpr f32 pi = 3.14159265358979f;

struct canvas {
    ImDrawList *dl{};
    ImVec2 origin{};
    f32 scale{1.0f};
    ImU32 lamp{};
    [[nodiscard]] ImVec2 at(f32 x, f32 y) const { return {origin.x + x * scale, origin.y + y * scale}; }
    [[nodiscard]] f32 len(f32 v) const { return v * scale; }
    [[nodiscard]] ImVec2 pointer() const {
        const ImVec2 m = ImGui::GetIO().MousePos;
        return {(m.x - origin.x) / scale, (m.y - origin.y) / scale};
    }
};

constexpr ImU32 block_fill = IM_COL32(58, 62, 66, 255);
constexpr ImU32 block_edge = IM_COL32(96, 101, 106, 255);
constexpr ImU32 block_bevel = IM_COL32(84, 89, 94, 255);
constexpr ImU32 recess = IM_COL32(38, 41, 44, 255);
constexpr ImU32 slot_fill = IM_COL32(20, 22, 24, 255);
constexpr ImU32 print = IM_COL32(218, 222, 226, 255);
constexpr ImU32 print_dim = IM_COL32(150, 156, 162, 255);
constexpr ImU32 cap_fill = IM_COL32(44, 49, 47, 255);
constexpr ImU32 cap_edge = IM_COL32(112, 119, 115, 255);
constexpr ImU32 pressed_edge = IM_COL32(255, 255, 255, 235);
constexpr ImU32 metal = IM_COL32(150, 155, 160, 255);
constexpr ImU32 metal_light = IM_COL32(205, 210, 214, 255);
constexpr ImU32 metal_dark = IM_COL32(78, 82, 86, 255);
constexpr ImU32 grip_fill = IM_COL32(34, 36, 38, 255);
constexpr ImU32 lamp_green = IM_COL32(120, 255, 150, 255);
constexpr ImU32 lamp_blue = IM_COL32(96, 178, 255, 255);

ImU32 mix(ImU32 a, ImU32 b, f32 t) {
    const auto channel = [&](u32 shift) {
        const f32 x = static_cast<f32>((a >> shift) & 0xff), y = static_cast<f32>((b >> shift) & 0xff);
        return static_cast<u32>(std::lround(x + (y - x) * t)) << shift;
    };
    return channel(IM_COL32_R_SHIFT) | channel(IM_COL32_G_SHIFT) | channel(IM_COL32_B_SHIFT) | channel(IM_COL32_A_SHIFT);
}

ImU32 with_alpha(ImU32 color, f32 alpha) {
    return (color & ~IM_COL32_A_MASK) | (static_cast<u32>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f) << IM_COL32_A_SHIFT);
}

f32 text_width(const canvas &c, f32 size, std::string_view text) {
    if (text.empty()) return 0.0f;
    const f32 px = std::max(1.0f, c.len(size));
    return ImGui::GetFont()->CalcTextSizeA(px, FLT_MAX, 0.0f, text.data(), text.data() + text.size()).x / c.scale;
}

// Text at (x, y) in canvas units; align 0 left, 0.5 centered, 1 right.
void text(const canvas &c, f32 x, f32 y, f32 size, ImU32 color, std::string_view line, f32 align = 0.0f) {
    if (line.empty()) return;
    const f32 width = text_width(c, size, line);
    c.dl->AddText(ImGui::GetFont(), std::max(1.0f, c.len(size)), c.at(x - width * align, y), color, line.data(),
                  line.data() + line.size());
}

// Lines split at '\n', centered on (cx, top), shrunk to fit max_width; returns the height drawn.
f32 lines_centered(const canvas &c, f32 cx, f32 top, f32 size, f32 max_width, ImU32 color, std::string_view lines) {
    std::array<std::string_view, 4> parts{};
    u32 count = 0;
    for (size_t start = 0; start <= lines.size() && count < parts.size();) {
        const size_t end = std::min(lines.find('\n', start), lines.size());
        parts[count++] = lines.substr(start, end - start);
        start = end + 1;
    }
    f32 widest = 0.0f;
    for (u32 n = 0; n < count; ++n) widest = std::max(widest, text_width(c, size, parts[n]));
    if (widest > max_width) size *= max_width / widest;
    for (u32 n = 0; n < count; ++n) text(c, cx, top + n * size * 1.05f, size, color, parts[n], 0.5f);
    return count * size * 1.05f;
}

// Lines centered in a box, shrunk to fit it.
void label_in(const canvas &c, f32 x, f32 y, f32 w, f32 h, f32 size, ImU32 color, std::string_view lines) {
    const u32 count = 1 + static_cast<u32>(std::count(lines.begin(), lines.end(), '\n'));
    size = std::min(size, (h - 3.0f) / (static_cast<f32>(count) * 1.05f));
    f32 widest = 0.0f;
    for (size_t start = 0; start <= lines.size();) {
        const size_t end = std::min(lines.find('\n', start), lines.size());
        widest = std::max(widest, text_width(c, size, lines.substr(start, end - start)));
        start = end + 1;
    }
    if (widest > w - 5.0f) size *= (w - 5.0f) / widest;
    const f32 height = static_cast<f32>(count) * size * 1.05f;
    lines_centered(c, x + w * 0.5f, y + (h - height) * 0.5f, size, FLT_MAX, color, lines);
}

void block(const canvas &c, f32 x0, f32 y0, f32 x1, f32 y1) {
    c.dl->AddRectFilled(c.at(x0, y0), c.at(x1, y1), block_fill, c.len(12.0f));
    c.dl->AddLine(c.at(x0 + 10, y0 + 2), c.at(x1 - 10, y0 + 2), block_bevel, c.len(2.0f));
    c.dl->AddRect(c.at(x0, y0), c.at(x1, y1), block_edge, c.len(12.0f), 0, c.len(1.5f));
}

// A lit push button's cap: its lamp's brightness (0-15) through the cap, pressed shown by a bright rim.
void lamp_cap(const canvas &c, f32 x, f32 y, f32 w, f32 h, f32 rounding, u32 brightness, bool pressed,
              std::string_view label, f32 size = 10.5f) {
    const f32 lit = static_cast<f32>(std::min(brightness, 15u)) / 15.0f;
    if (lit > 0.0f) {
        c.dl->AddRectFilled(c.at(x - 7, y - 7), c.at(x + w + 7, y + h + 7), with_alpha(c.lamp, 0.10f * lit),
                            c.len(rounding + 7));
        c.dl->AddRectFilled(c.at(x - 3, y - 3), c.at(x + w + 3, y + h + 3), with_alpha(c.lamp, 0.25f * lit),
                            c.len(rounding + 3));
    }
    const f32 inset = pressed ? 1.5f : 0.0f;
    c.dl->AddRectFilled(c.at(x + inset, y + inset), c.at(x + w - inset, y + h - inset), mix(cap_fill, c.lamp, lit),
                        c.len(rounding));
    c.dl->AddRect(c.at(x, y), c.at(x + w, y + h), pressed ? pressed_edge : cap_edge, c.len(rounding), 0,
                  c.len(pressed ? 2.5f : 1.2f));
    label_in(c, x, y, w, h, size, lit > 0.55f ? IM_COL32(14, 30, 22, 255) : print, label);
}

// A dark, unlit push button (the aiming lever's).
void plain_cap(const canvas &c, f32 x, f32 y, f32 w, f32 h, f32 rounding, bool pressed, std::string_view label) {
    c.dl->AddRectFilled(c.at(x, y), c.at(x + w, y + h), pressed ? IM_COL32(88, 94, 98, 255) : grip_fill,
                        c.len(rounding));
    c.dl->AddRect(c.at(x, y), c.at(x + w, y + h), pressed ? pressed_edge : metal_dark, c.len(rounding), 0,
                  c.len(pressed ? 2.5f : 1.5f));
    label_in(c, x, y, w, h, 9.5f, print, label);
}

void tooltip(std::string_view tip) {
    if (!tip.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("%.*s", static_cast<int>(tip.size()), tip.data());
}

// An invisible item over a control's area, for the pointer.
bool hit(const canvas &c, const char *id, f32 x, f32 y, f32 w, f32 h, ImGuiButtonFlags flags = 0) {
    ImGui::SetCursorScreenPos(c.at(x, y));
    return ImGui::InvisibleButton(id, {std::max(1.0f, c.len(w)), std::max(1.0f, c.len(h))}, flags);
}

void momentary(panel_state &state, const canvas &c, u32 b, f32 x, f32 y, f32 w, f32 h, u64 frames) {
    hit(c, button_ids[b], x, y, w, h);
    if (ImGui::IsItemActivated()) {
        state.pressed_at[b] = frames;
        state.pressed_once[b] = true;
    }
    if (ImGui::IsItemActive()) state.mouse[b] = true;
    tooltip(state.labels[b]);
}

bool shown_pressed(const panel_state &state, u32 b) {
    return state.mouse[b] || (state.buttons[b] && state.buttons[b]->state) ||
           (state.real_live && sbc::report_button(state.real, b));
}

struct lamp_key {
    button b;
    const char *label;
    f32 x, y, w, h;
};
// The center block's and right block's lit buttons, as the panel groups them.
constexpr lamp_key lamp_keys[]{
    {comm_1, "1", 366, 40, 26, 42},
    {comm_2, "2", 398, 40, 26, 42},
    {comm_3, "3", 430, 40, 26, 42},
    {comm_4, "4", 462, 40, 26, 42},
    {comm_5, "5", 494, 40, 26, 42},
    {f1, "F1", 536, 40, 42, 40},
    {tank_detach, "TANK\nDETACH", 582, 40, 42, 40},
    {fss, "F.S.S.", 628, 40, 42, 40},
    {f2, "F2", 536, 86, 42, 40},
    {override_button, "OVER-\nRIDE", 582, 86, 42, 40},
    {manipulator, "MANIPU-\nLATOR", 628, 86, 42, 40},
    {f3, "F3", 536, 132, 42, 40},
    {night_scope, "NIGHT\nSCOPE", 582, 132, 42, 40},
    {line_color, "LINE\nCOLOR\nCHANGE", 628, 132, 42, 40},
    {washing, "WASHING", 372, 268, 94, 32},
    {extinguisher, "EXTINGUISHER", 474, 268, 94, 32},
    {chaff, "CHAFF", 576, 268, 94, 32},
    {weapon_main, "MAIN", 372, 316, 94, 32},
    {weapon_sub, "SUB", 474, 316, 94, 32},
    {magazine_change, "MAGAZINE\nCHANGE", 576, 316, 94, 32},
    {open_close, "OPEN/CLOSE", 702, 256, 94, 28},
    {map_zoom, "MAP ZOOM\nIN/OUT", 804, 256, 94, 28},
    {mode_select, "MODE\nSELECT", 702, 290, 94, 28},
    {sub_monitor, "SUB MONITOR\nMODE SELECT", 804, 290, 94, 28},
    {zoom_in, "IN", 702, 336, 94, 28},
    {zoom_out, "OUT", 804, 336, 94, 28},
    {cockpit_hatch, "COCKPIT\nHATCH", 920, 128, 56, 44},
    {ignition, "IGNITION", 920, 186, 56, 44},
    {start, "START", 920, 244, 56, 44},
};

// The gear lever's detent for a gear (0 R, 1 N, 2-6 first to fifth): fifth farthest from the player, at the top.
f32 gear_y(u32 gear) {
    return 64.0f + static_cast<f32>(gear_count - 1 - std::min(gear, gear_count - 1)) * 46.0f;
}

void gear_lever(panel_state &state, const canvas &c, const JSM_CONTROLLER &controller, u64 frames) {
    text(c, 14, 18, 12, print, "GEAR LEVER");
    hit(c, "gear", 8, 40, 104, 326);
    const u32 current = indicator(controller, sbc::gear_indicator);
    if (ImGui::IsItemActive()) {
        const f32 y = c.pointer().y;
        u32 nearest = 0;
        for (u32 g = 1; g < gear_count; ++g)
            if (std::fabs(gear_y(g) - y) < std::fabs(gear_y(nearest) - y)) nearest = g;
        request_position(state.gear, nearest, current, frames);
    }
    if (ImGui::IsItemHovered()) {
        const f32 wheel = ImGui::GetIO().MouseWheel;
        const u32 shown = position_shown(state.gear, controller, sbc::gear_indicator);
        if (wheel > 0.0f && shown + 1 < gear_count) request_position(state.gear, shown + 1, current, frames);
        if (wheel < 0.0f && shown > 0) request_position(state.gear, shown - 1, current, frames);
    }
    tooltip("Gear lever: click a gear or scroll (R, N, 1-5)");
    c.dl->AddRectFilled(c.at(26, 42), c.at(54, 362), slot_fill, c.len(14));
    c.dl->AddRect(c.at(26, 42), c.at(54, 362), block_edge, c.len(14), 0, c.len(1.2f));
    for (u32 g = 0; g < gear_count; ++g) {
        const f32 y = gear_y(g);
        c.dl->AddLine(c.at(12, y), c.at(22, y), print_dim, c.len(1.5f));
        const f32 lit = static_cast<f32>(std::min<u32>(indicator(controller, gear_lamps + g), 15)) / 15.0f;
        if (lit > 0.0f)
            c.dl->AddRectFilled(c.at(70, y - 11), c.at(92, y + 11), with_alpha(c.lamp, 0.22f * lit), c.len(5));
        c.dl->AddRectFilled(c.at(74, y - 7), c.at(88, y + 7), mix(cap_fill, c.lamp, lit), c.len(2));
        c.dl->AddRect(c.at(74, y - 7), c.at(88, y + 7), cap_edge, c.len(2), 0, c.len(1.0f));
        text(c, 96, y - 7, 13, print, gear_names[g]);
    }
    const u32 shown = std::min(position_shown(state.gear, controller, sbc::gear_indicator), gear_count - 1);
    const f32 y = gear_y(shown);
    c.dl->AddRectFilled(c.at(16, y - 12), c.at(64, y + 12), metal, c.len(5));
    c.dl->AddLine(c.at(20, y - 9), c.at(60, y - 9), metal_light, c.len(2));
    c.dl->AddRect(c.at(16, y - 12), c.at(64, y + 12), metal_dark, c.len(5), 0, c.len(1.5f));
    text(c, 40, y - 8, 14, IM_COL32(28, 30, 32, 255), gear_names[shown], 0.5f);
}

// The rotation lever's grip slides left and right in its slot; the sight-change stick is the thumb stick on its top.
void rotation_lever(panel_state &state, const canvas &c, u64 frames) {
    constexpr f32 slot_center = 230.0f, slot_y = 104.0f, travel = 64.0f, stick_well = 22.0f;
    text(c, 128, 18, 12, print, "ROTATION LEVER");
    const auto deflection = [&](u32 a) {
        return std::clamp((static_cast<f32>(shown_value(state, a)) - 32768.0f) / 32767.0f, -1.0f, 1.0f);
    };
    const ImVec2 grip{slot_center + deflection(sbc::rotation) * travel, slot_y};
    hit(c, "grip", 124, 60, 212, 90, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
    const ImVec2 m = c.pointer();
    if (ImGui::IsItemActivated()) {
        const bool on_stick = std::hypot(m.x - grip.x, m.y - grip.y) <= stick_well;
        const bool right = ImGui::IsMouseDown(ImGuiMouseButton_Right) && !ImGui::IsMouseDown(ImGuiMouseButton_Left);
        state.grip_mode = right ? (on_stick ? 3 : 0) : (on_stick ? 2 : 1);
        state.grab = {grip.x - m.x, grip.y - m.y};
        if (state.grip_mode == 3) {
            state.pressed_at[sight_change] = frames;
            state.pressed_once[sight_change] = true;
        }
    }
    if (!ImGui::IsItemActive()) state.grip_mode = 0;
    const auto encode = [](f32 v) {
        return static_cast<i64>(std::clamp(32768.0f + v * 32767.0f, 0.0f, 65535.0f));
    };
    if (state.grip_mode == 1) {
        state.drag[sbc::rotation] = encode(std::clamp((m.x + state.grab.x - slot_center) / travel, -1.0f, 1.0f));
    } else if (state.grip_mode == 2) {
        f32 dx = (m.x + state.grab.x - grip.x) / stick_well, dy = (m.y + state.grab.y - grip.y) / stick_well;
        const f32 length = std::hypot(dx, dy);
        if (length > 1.0f) {
            dx /= length;
            dy /= length;
        }
        state.drag[sbc::sight_x] = encode(dx);
        state.drag[sbc::sight_y] = encode(dy);
    } else if (state.grip_mode == 3) {
        state.mouse[sight_change] = true;
    }
    tooltip("Rotation lever: drag the grip left or right.\nSight change stick: drag it to look; right-click to press it.");

    c.dl->AddRectFilled(c.at(142, slot_y - 7), c.at(318, slot_y + 7), slot_fill, c.len(7));
    for (f32 x = 150.0f; x <= 311.0f; x += 23.0f)
        c.dl->AddLine(c.at(x, slot_y - 16), c.at(x, slot_y - 11), print_dim, c.len(1.2f));
    c.dl->AddLine(c.at(slot_center, slot_y - 20), c.at(slot_center, slot_y - 11), print, c.len(1.8f));
    // The grip's octagonal top plate.
    std::array<ImVec2, 8> plate{};
    for (u32 k = 0; k < plate.size(); ++k) {
        const f32 a = pi / 8.0f + static_cast<f32>(k) * pi / 4.0f;
        plate[k] = c.at(grip.x + std::cos(a) * 38.0f, grip.y + std::sin(a) * 38.0f);
    }
    c.dl->AddConvexPolyFilled(plate.data(), static_cast<int>(plate.size()), grip_fill);
    c.dl->AddPolyline(plate.data(), static_cast<int>(plate.size()), state.grip_mode == 1 ? pressed_edge : metal_dark,
                      ImDrawFlags_Closed, c.len(state.grip_mode == 1 ? 2.5f : 2.0f));
    c.dl->AddCircleFilled(c.at(grip.x, grip.y), c.len(stick_well), slot_fill);
    const ImVec2 cap{grip.x + deflection(sbc::sight_x) * 9.0f, grip.y + deflection(sbc::sight_y) * 9.0f};
    const bool pressed = shown_pressed(state, sight_change);
    c.dl->AddCircleFilled(c.at(cap.x, cap.y), c.len(14), pressed ? metal_light : metal);
    c.dl->AddCircle(c.at(cap.x, cap.y), c.len(14), state.grip_mode >= 2 || pressed ? pressed_edge : metal_dark, 0,
                    c.len(state.grip_mode >= 2 || pressed ? 2.5f : 1.5f));
    c.dl->AddLine(c.at(cap.x - 7, cap.y), c.at(cap.x + 7, cap.y), metal_dark, c.len(1.5f));
    c.dl->AddLine(c.at(cap.x, cap.y - 7), c.at(cap.x, cap.y + 7), metal_dark, c.len(1.5f));
    text(c, slot_center, 150, 10, print_dim, "SIGHT CHANGE", 0.5f);
}

struct toggle_place {
    f32 x, y;
    const char *caption;
};
// Staggered, rising to the right: FUEL FLOW RATE lowest, VT-LOCATION MEASUREMENT highest.
constexpr toggle_place toggle_places[sbc::toggles]{
    {148, 270, "FILT\nCONTROL\nSYSTEM"},
    {190, 247, "OXYGEN\nSUPPLY\nSYSTEM"},
    {232, 283, "FUEL\nFLOW\nRATE"},
    {274, 257, "BUFFER\nMATERIAL"},
    {316, 236, "VT-\nLOCATION\nMEASURE-\nMENT"},
};

void toggle_switches(panel_state &state, const canvas &c, const JSM_CONTROLLER &controller) {
    c.dl->AddRectFilled(c.at(122, 188), c.at(336, 374), recess, c.len(8));
    c.dl->AddRect(c.at(122, 188), c.at(336, 374), block_edge, c.len(8), 0, c.len(1.2f));
    text(c, 132, 194, 11, print, "TOGGLE SWITCHES");
    for (u32 t = 0; t < sbc::toggles; ++t) {
        const toggle_place &place = toggle_places[t];
        hit(c, button_ids[sbc::momentary_buttons + t], place.x - 15, place.y - 23, 30, 46);
        if (ImGui::IsItemClicked()) ++state.toggles[t].queued;
        tooltip(state.labels[sbc::momentary_buttons + t]);
        const bool hovered = ImGui::IsItemHovered();
        const bool on = toggle_shown(state, controller, t);
        c.dl->AddEllipseFilled(c.at(place.x, place.y), {c.len(12), c.len(21)}, slot_fill);
        c.dl->AddEllipse(c.at(place.x, place.y), {c.len(12), c.len(21)}, hovered ? print : block_edge, 0.0f, 0,
                         c.len(1.5f));
        const f32 tip = on ? place.y - 15.0f : place.y + 15.0f;
        c.dl->AddCircleFilled(c.at(place.x, place.y), c.len(6), metal_dark);
        c.dl->AddLine(c.at(place.x, place.y), c.at(place.x, tip), metal, c.len(5));
        c.dl->AddCircleFilled(c.at(place.x, tip), c.len(5), metal_light);
        text(c, place.x, place.y - 34, 8, on ? print : print_dim, on ? "ON" : "OFF", 0.5f);
        lines_centered(c, place.x, place.y + 25, 8.5f, 44, print, place.caption);
    }
}

void tuner_dial(panel_state &state, const canvas &c, const JSM_CONTROLLER &controller, u64 frames) {
    constexpr f32 cx = 443.0f, cy = 168.0f;
    hit(c, "tuner", cx - 62, cy - 62, 124, 124);
    const u32 current = indicator(controller, sbc::tuner_indicator) & 15;
    // Detent 0 is at nine o'clock; the detents count clockwise.
    const auto angle = [](u32 detent) { return pi + static_cast<f32>(detent) * pi / 8.0f; };
    if (ImGui::IsItemActive()) {
        const ImVec2 m = c.pointer();
        if (std::hypot(m.x - cx, m.y - cy) >= 12.0f) {
            f32 a = std::atan2(m.y - cy, m.x - cx) - pi;
            while (a < 0.0f) a += 2.0f * pi;
            const u32 detent = static_cast<u32>(std::lround(a / (pi / 8.0f))) & 15;
            request_position(state.tuner, detent, current, frames);
        }
    }
    if (ImGui::IsItemHovered()) {
        const f32 wheel = ImGui::GetIO().MouseWheel;
        const u32 shown = position_shown(state.tuner, controller, sbc::tuner_indicator) & 15;
        if (wheel > 0.0f) request_position(state.tuner, (shown + 1) & 15, current, frames);
        if (wheel < 0.0f) request_position(state.tuner, (shown + 15) & 15, current, frames);
    }
    const u32 shown = position_shown(state.tuner, controller, sbc::tuner_indicator) & 15;
    char tip[64];
    std::snprintf(tip, sizeof tip, "Tuner dial: detent %u. Click a detent, drag or scroll.", shown);
    tooltip(tip);
    c.dl->AddCircleFilled(c.at(cx, cy), c.len(60), recess);
    for (u32 detent = 0; detent < 16; ++detent) {
        const f32 a = angle(detent), inner = detent % 4 == 0 ? 48.0f : 52.0f;
        c.dl->AddLine(c.at(cx + std::cos(a) * inner, cy + std::sin(a) * inner),
                      c.at(cx + std::cos(a) * 58.0f, cy + std::sin(a) * 58.0f), detent % 4 == 0 ? print : print_dim,
                      c.len(detent % 4 == 0 ? 2.2f : 1.4f));
    }
    c.dl->AddCircleFilled(c.at(cx, cy), c.len(44), metal_dark, 48);
    for (u32 k = 0; k < 40; ++k) {
        const f32 a = static_cast<f32>(k) * pi / 20.0f;
        c.dl->AddLine(c.at(cx + std::cos(a) * 39.0f, cy + std::sin(a) * 39.0f),
                      c.at(cx + std::cos(a) * 44.0f, cy + std::sin(a) * 44.0f), IM_COL32(48, 51, 54, 255),
                      c.len(1.4f));
    }
    c.dl->AddCircleFilled(c.at(cx, cy), c.len(34), IM_COL32(66, 70, 74, 255), 48);
    c.dl->AddCircle(c.at(cx, cy), c.len(44), ImGui::IsItemActive() ? pressed_edge : metal, 48, c.len(1.5f));
    const f32 a = angle(shown);
    c.dl->AddLine(c.at(cx + std::cos(a) * 8.0f, cy + std::sin(a) * 8.0f),
                  c.at(cx + std::cos(a) * 41.0f, cy + std::sin(a) * 41.0f), IM_COL32(236, 240, 244, 255),
                  c.len(4.0f));
    text(c, cx, 234, 11, print, "TUNER DIAL", 0.5f);
}

void aiming_lever(panel_state &state, const canvas &c) {
    constexpr f32 x0 = 702.0f, y0 = 36.0f, size = 160.0f, inset = 12.0f;
    text(c, x0, 18, 12, print, "AIMING LEVER");
    const auto place = [&](u32 a) {
        return inset + static_cast<f32>(std::min<u32>(shown_value(state, a), 65535)) / 65535.0f * (size - 2.0f * inset);
    };
    const ImVec2 knob{x0 + place(sbc::aim_x), y0 + place(sbc::aim_y)};
    hit(c, "aim", x0, y0, size, size);
    const ImVec2 m = c.pointer();
    if (ImGui::IsItemActivated())
        state.grab = std::hypot(m.x - knob.x, m.y - knob.y) <= 18.0f ? ImVec2{knob.x - m.x, knob.y - m.y} : ImVec2{};
    if (ImGui::IsItemActive()) {
        const auto value = [&](f32 at, f32 origin) {
            return static_cast<u32>(std::clamp((at - origin - inset) / (size - 2.0f * inset), 0.0f, 1.0f) * 65535.0f);
        };
        state.aim = {value(m.x + state.grab.x, x0), value(m.y + state.grab.y, y0)};
        state.aim_held = true;
    }
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        state.aim = {32768, 32768};
        state.aim_held = true;
    }
    tooltip("Aiming lever: drag it; it stays where it is let go. Double-click centers it.");
    c.dl->AddRectFilled(c.at(x0, y0), c.at(x0 + size, y0 + size), recess, c.len(6));
    c.dl->AddLine(c.at(x0 + size * 0.5f, y0 + 8), c.at(x0 + size * 0.5f, y0 + size - 8), IM_COL32(70, 75, 80, 255),
                  c.len(1.0f));
    c.dl->AddLine(c.at(x0 + 8, y0 + size * 0.5f), c.at(x0 + size - 8, y0 + size * 0.5f), IM_COL32(70, 75, 80, 255),
                  c.len(1.0f));
    for (u32 corner = 0; corner < 4; ++corner) {
        const f32 x = corner & 1 ? x0 + size - 4 : x0 + 4, y = corner & 2 ? y0 + size - 4 : y0 + 4;
        const f32 sx = corner & 1 ? -16.0f : 16.0f, sy = corner & 2 ? -16.0f : 16.0f;
        c.dl->AddLine(c.at(x, y), c.at(x + sx, y), print_dim, c.len(2));
        c.dl->AddLine(c.at(x, y), c.at(x, y + sy), print_dim, c.len(2));
    }
    // The grip from above, where it was put.
    const ImVec2 shown{x0 + place(sbc::aim_x), y0 + place(sbc::aim_y)};
    const bool active = ImGui::IsItemActive();
    c.dl->AddLine(c.at(x0 + size * 0.5f, y0 + size * 0.5f), c.at(shown.x, shown.y), IM_COL32(100, 106, 112, 255),
                  c.len(3.0f));
    c.dl->AddCircleFilled(c.at(shown.x, shown.y), c.len(17), grip_fill);
    c.dl->AddCircle(c.at(shown.x, shown.y), c.len(17), active ? pressed_edge : metal, 0, c.len(active ? 2.5f : 2.0f));
    c.dl->AddCircleFilled(c.at(shown.x, shown.y), c.len(6), metal_dark);
}

void grip_buttons(panel_state &state, const canvas &c, u64 frames) {
    momentary(state, c, lock_on, 706, 205, 28, 28, frames);
    const bool lock = shown_pressed(state, lock_on);
    c.dl->AddCircleFilled(c.at(720, 219), c.len(14), lock ? IM_COL32(88, 94, 98, 255) : grip_fill);
    c.dl->AddCircle(c.at(720, 219), c.len(14), lock ? pressed_edge : metal_dark, 0, c.len(lock ? 2.5f : 1.5f));
    label_in(c, 708, 207, 24, 24, 8, print, "LOCK\nON");
    momentary(state, c, main_weapon, 742, 207, 78, 24, frames);
    plain_cap(c, 742, 207, 78, 24, 12, shown_pressed(state, main_weapon), "MAIN WEAPON");
    momentary(state, c, fire, 828, 207, 64, 24, frames);
    plain_cap(c, 828, 207, 64, 24, 4, shown_pressed(state, fire), "FIRE");
}

// EJECT-CMD sits under a hinged cover in a striped surround: the first click lifts the cover.
void eject_button(panel_state &state, const canvas &c, const JSM_CONTROLLER &controller, u64 frames) {
    constexpr f32 x0 = 904.0f, y0 = 32.0f, x1 = 990.0f, y1 = 112.0f;
    text(c, (x0 + x1) * 0.5f, 12, 10, print, "EJECT-CMD", 0.5f);
    c.dl->AddRectFilled(c.at(x0, y0), c.at(x1, y1), IM_COL32(226, 186, 40, 255), c.len(4));
    c.dl->PushClipRect(c.at(x0, y0), c.at(x1, y1), true);
    for (f32 x = x0 - (y1 - y0); x < x1; x += 16.0f) {
        const ImVec2 quad[4]{c.at(x, y1), c.at(x + 8, y1), c.at(x + 8 + (y1 - y0), y0), c.at(x + (y1 - y0), y0)};
        c.dl->AddConvexPolyFilled(quad, 4, IM_COL32(24, 24, 24, 255));
    }
    c.dl->PopClipRect();
    c.dl->AddRectFilled(c.at(916, 41), c.at(978, 103), recess, c.len(4));
    const u32 lamp = indicator(controller, eject + 1);
    if (!state.cover_open) {
        hit(c, "eject_cover", x0, y0, x1 - x0, y1 - y0);
        if (ImGui::IsItemClicked()) state.cover_open = true;
        tooltip("Eject: click to lift the cover");
        lamp_cap(c, 924, 49, 46, 46, 5, lamp, false, "EJECT");
        c.dl->AddRectFilled(c.at(918, 43), c.at(976, 101), IM_COL32(140, 150, 160, 120), c.len(4));
        c.dl->AddRect(c.at(918, 43), c.at(976, 101), IM_COL32(200, 206, 212, 200), c.len(4), 0, c.len(1.5f));
        c.dl->AddRectFilled(c.at(916, 40), c.at(978, 45), metal, c.len(2));
        return;
    }
    momentary(state, c, eject, 924, 49, 46, 46, frames);
    lamp_cap(c, 924, 49, 46, 46, 5, lamp, shown_pressed(state, eject), "EJECT");
    // The lifted cover, seen edge-on above its hinge.
    hit(c, "eject_cover_open", 918, 24, 58, 19);
    if (ImGui::IsItemClicked()) state.cover_open = false;
    tooltip("Click to close the cover");
    c.dl->AddRectFilled(c.at(918, 26), c.at(976, 41), IM_COL32(150, 160, 170, 170), c.len(3));
    c.dl->AddRectFilled(c.at(916, 40), c.at(978, 45), metal, c.len(2));
}

void dashed_box(const canvas &c, f32 x0, f32 y0, f32 x1, f32 y1) {
    const auto dashes = [&](ImVec2 a, ImVec2 b) {
        const f32 length = std::hypot(b.x - a.x, b.y - a.y);
        for (f32 t = 0.0f; t < length; t += 10.0f) {
            const f32 e = std::min(t + 5.0f, length);
            c.dl->AddLine(c.at(a.x + (b.x - a.x) * t / length, a.y + (b.y - a.y) * t / length),
                          c.at(a.x + (b.x - a.x) * e / length, a.y + (b.y - a.y) * e / length), print_dim,
                          c.len(1.3f));
        }
    };
    dashes({x0, y0}, {x1, y0});
    dashes({x1, y0}, {x1, y1});
    dashes({x1, y1}, {x0, y1});
    dashes({x0, y1}, {x0, y0});
}

struct pedal_place {
    u32 axis;
    f32 x0, y0, x1, y1;
    const char *label;
};
constexpr pedal_place pedal_places[3]{
    {sbc::pedal_left, 326, 404, 446, 538, "SLIDE STEP"},
    {sbc::pedal_middle, 474, 432, 550, 538, "BRAKE"},
    {sbc::pedal_right, 578, 404, 652, 538, "ACCELERATOR"},
};

// The pedals spring back: a drag down presses one as far as the pointer goes.
void pedals(panel_state &state, const canvas &c) {
    block(c, 300, 392, 700, 566);
    for (const pedal_place &pedal : pedal_places) {
        const f32 height = pedal.y1 - pedal.y0;
        hit(c, axis_ids[pedal.axis], pedal.x0, pedal.y0, pedal.x1 - pedal.x0, height);
        const bool active = ImGui::IsItemActive();
        if (active) {
            const f32 depth = std::clamp((c.pointer().y - pedal.y0) / (height * 0.9f), 0.0f, 1.0f);
            state.drag[pedal.axis] = static_cast<i64>(depth * 65535.0f);
        }
        tooltip("Drag down to press; it springs back when let go");
        const f32 depth = state.drag[pedal.axis] >= 0 ? static_cast<f32>(state.drag[pedal.axis]) / 65535.0f
                        : static_cast<f32>(std::min<u32>(shown_value(state, pedal.axis), 65535)) / 65535.0f;
        const f32 top = pedal.y0 + depth * height * 0.35f;
        c.dl->AddRectFilled(c.at(pedal.x0 - 3, pedal.y0 - 3), c.at(pedal.x1 + 3, pedal.y1 + 3), recess, c.len(10));
        c.dl->AddRectFilled(c.at(pedal.x0, top), c.at(pedal.x1, pedal.y1),
                            mix(IM_COL32(96, 101, 106, 255), IM_COL32(60, 64, 68, 255), depth), c.len(8));
        for (f32 y = top + 12.0f; y < pedal.y1 - 8.0f; y += 11.0f)
            c.dl->AddLine(c.at(pedal.x0 + 10, y), c.at(pedal.x1 - 10, y), IM_COL32(52, 56, 60, 255), c.len(2.5f));
        c.dl->AddRect(c.at(pedal.x0, top), c.at(pedal.x1, pedal.y1), active ? pressed_edge : metal_dark, c.len(8),
                      0, c.len(active ? 2.5f : 1.5f));
        c.dl->AddRectFilled(c.at(pedal.x1 + 7, pedal.y0), c.at(pedal.x1 + 12, pedal.y1), slot_fill, c.len(2));
        if (depth > 0.0f)
            c.dl->AddRectFilled(c.at(pedal.x1 + 7, pedal.y1 - depth * height), c.at(pedal.x1 + 12, pedal.y1),
                                c.lamp, c.len(2));
        text(c, (pedal.x0 + pedal.x1) * 0.5f, 546, 11, print, pedal.label, 0.5f);
    }
}

// A real controller on the host's USB (host_usb_steel_battalion): a port takes one unless its setting says not.
std::string usb_key(int port) {
    return "steel_battalion_usb_port" + std::to_string(port);
}

bool usb_wanted(const AppSettings &settings, int port) {
    return settings.get_setting_bool(usb_key(port).c_str(), true);
}

constexpr const char *usb_raw_key = "steel_battalion_usb_raw_log";

// The menu bar's Real controller menu and the USB status after it, details in its tooltip.
void usb_menu(const panel_state &state, AppSettings &settings, const JSM_CONTROLLER &controller) {
    const host_usb::steel_battalion_status status = host_usb::steel_battalion_status_now();
    const bool wanted = usb_wanted(settings, state.port);
    const host_usb::steel_battalion_device *mine{}, *failed{};
    u32 claimed = 0;
    for (const host_usb::steel_battalion_device &d : status.devices) {
        if (d.feeds && d.feeds == controller.report_link.get()) mine = &d;
        if (d.now == host_usb::steel_battalion_device::state::failed && !failed) failed = &d;
        if (d.now == host_usb::steel_battalion_device::state::claimed) ++claimed;
    }
    char line[128];
    std::string tip;
    ImU32 color = IM_COL32(170, 176, 182, 255);
    if (!status.built) {
        std::snprintf(line, sizeof line, "USB: not in this build");
        tip = "This build has no libusb, so it cannot use a real Steel Battalion controller.";
    } else if (!wanted) {
        std::snprintf(line, sizeof line, "USB: off");
        tip = "This port does not take a real controller (Real controller menu).";
    } else if (mine) {
        std::snprintf(line, sizeof line, "USB: real controller, %u reports/s", mine->reports_per_second);
        color = IM_COL32(120, 230, 140, 255);
        char counts[160];
        std::snprintf(counts, sizeof counts, "\n%llu input reports, %llu lamp reports, %llu errors",
                      static_cast<unsigned long long>(mine->reports),
                      static_cast<unsigned long long>(mine->lamp_reports),
                      static_cast<unsigned long long>(mine->errors));
        tip = "Claimed at " + mine->where + counts;
        if (!mine->last_report.empty()) {
            tip += "\nLast report: " + host_usb::hex_bytes(mine->last_report);
            if (const std::string check = host_usb::check_steel_battalion_report(mine->last_report); !check.empty())
                tip += "\nNot as documented: " + check;
        }
    } else if (failed) {
        std::snprintf(line, sizeof line, "USB: found, cannot use it");
        color = IM_COL32(255, 140, 110, 255);
        tip = failed->where + ": " + failed->detail;
    } else if (!status.error.empty()) {
        std::snprintf(line, sizeof line, "USB: error");
        color = IM_COL32(255, 140, 110, 255);
        tip = status.error;
    } else if (claimed) {
        std::snprintf(line, sizeof line, "USB: each real controller is in use");
        tip = "Every real controller found feeds a lower-numbered port.";
    } else {
        std::snprintf(line, sizeof line, "USB: searching");
        tip = "Plug the controller in through an Xbox-to-USB adapter.";
    }
    if (ImGui::BeginMenu("Real controller")) {
        if (ImGui::MenuItem("Use a real controller on this port (USB)", nullptr, wanted, status.built))
            settings.set_setting_bool(usb_key(state.port).c_str(), !wanted);
        const bool raw = settings.get_setting_bool(usb_raw_key, false);
        if (ImGui::MenuItem("Log raw reports", nullptr, raw, status.built))
            settings.set_setting_bool(usb_raw_key, !raw);
        if (ImGui::MenuItem("How to plug in a real controller")) open_real_steel_battalion_guide();
        ImGui::Separator();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%s", line);
        ImGui::TextUnformatted(tip.c_str());
        ImGui::EndMenu();
    }
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%s", line);
    tooltip(tip);
    if (!mine && ImGui::SmallButton("How to plug in a real controller")) open_real_steel_battalion_guide();
}

// The menu bar's This game menu: each analog control's switch and dead zone for the running game (sb.<axis>.*,
// AppSettings::get_game_input_flag / _percent, by port).
void game_menu(AppSettings &settings, const std::string &game_id, int port) {
    if (!ImGui::BeginMenu("This game", !game_id.empty())) return;
    const char *core_key = AppSettings::sys_to_core_key(jsm::systems::XBOX);
    static constexpr std::pair<const char *, const char *> controls[]{
        {"aim_x", "Aiming lever X"}, {"aim_y", "Aiming lever Y"}, {"rotation", "Rotation lever"},
        {"sight_x", "Sight change X"}, {"sight_y", "Sight change Y"}, {"pedal_left", "Left pedal"},
        {"pedal_middle", "Middle pedal"}, {"pedal_right", "Right pedal"}};
    for (const auto &[name, label] : controls) {
        const std::string key = std::string("sb.") + name;
        const bool pedal = std::string_view(name).starts_with("pedal");
        if (!ImGui::BeginMenu(label)) continue;
        bool inverted = settings.get_game_input_flag(core_key, game_id.c_str(), port, key + ".invert");
        if (ImGui::MenuItem("Invert", nullptr, inverted)) settings.set_game_input_flag(core_key, game_id.c_str(), port, key + ".invert", !inverted);
        tooltip(pedal ? "Reverse this pedal's travel (a pedal read the other way round)." : "Invert this control.");
        int percent = settings.get_game_input_percent(core_key, game_id.c_str(), port, key + ".dead_zone");
        ImGui::SetNextItemWidth(140.0f);
        if (ImGui::SliderInt("Dead zone", &percent, 0, 95, percent ? "%d%%" : "Off"))
            settings.set_game_input_percent(core_key, game_id.c_str(), port, key + ".dead_zone", percent);
        tooltip(pedal ? "Dead-zone elimination at the pedal's rest end: its lightest press reaches this far, past the "
                        "game's own dead zone. Off leaves the pedal as it is."
                      : "Dead-zone elimination around the centre: the smallest move reaches this far, past the game's "
                        "own dead zone. Off leaves the control as it is.");
        ImGui::EndMenu();
    }
    ImGui::EndMenu();
}

void draw_panel(panel_state &state, AppSettings &settings, const JSM_CONTROLLER &controller, int port, u64 frames,
                const std::string &game_id) {
    char title[96];
    std::snprintf(title, sizeof title, "Steel Battalion Controller %d##steel_battalion_panel_%d", port, port);
    // Where the window was left, by port: placed from the settings the first time this run shows it.
    static std::map<int, std::array<f32, 4>> kept;
    f32 rect[4]{};
    if (!kept.contains(port) && settings.get_steel_battalion_panel_rect(port, rect)) {
        ImGui::SetNextWindowPos({rect[0], rect[1]}, ImGuiCond_Once);
        ImGui::SetNextWindowSize({rect[2], rect[3]}, ImGuiCond_Once);
        kept[port] = {rect[0], rect[1], rect[2], rect[3]};
    } else if (!kept.contains(port)) {
        const ImGuiViewport *viewport = ImGui::GetMainViewport();
        const f32 w = std::min(viewport->Size.x * 0.68f, 1020.0f);
        const f32 h = w * canvas_h / canvas_w + ImGui::GetFrameHeight() * 2.0f + ImGui::GetStyle().WindowPadding.y * 2.0f;
        ImGui::SetNextWindowPos({viewport->Pos.x + (viewport->Size.x - w) * 0.5f,
                                 viewport->Pos.y + std::max(0.0f, viewport->Size.y - h - 8.0f)}, ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize({w, h}, ImGuiCond_FirstUseEver);
    }
    ImGui::SetNextWindowSizeConstraints({260.0f, 180.0f}, {FLT_MAX, FLT_MAX});
    bool open = true;
    const bool drawn = ImGui::Begin(title, &open,
        ImGuiWindowFlags_MenuBar | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (!open) set_steel_battalion_panel_open(settings, false);
    if (raise_frames && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId))
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    if (drawn) {
        if (ImGui::BeginMenuBar()) {
            if (ImGui::BeginMenu("Panel")) {
                const int lamps = settings.get_steel_battalion_panel_lamps();
                if (ImGui::MenuItem("Green lamps (2002 controller)", nullptr, lamps == 0))
                    settings.set_steel_battalion_panel_lamps(0);
                if (ImGui::MenuItem("Blue lamps (2004 controller)", nullptr, lamps == 1))
                    settings.set_steel_battalion_panel_lamps(1);
                ImGui::Separator();
                if (ImGui::MenuItem("Center the aiming lever")) {
                    state.aim = {32768, 32768};
                    state.aim_held = true;
                }
                if (ImGui::MenuItem("Close the eject cover", nullptr, false, state.cover_open)) state.cover_open = false;
                ImGui::EndMenu();
            }
            game_menu(settings, game_id, port);
            usb_menu(state, settings, controller);
            ImGui::EndMenuBar();
        }
        const ImVec2 start = ImGui::GetCursorScreenPos(), avail = ImGui::GetContentRegionAvail();
        const f32 scale = std::min(avail.x / canvas_w, avail.y / canvas_h);
        if (scale > 0.0f) {
            canvas c;
            c.dl = ImGui::GetWindowDrawList();
            c.scale = scale;
            c.origin = {start.x + (avail.x - canvas_w * scale) * 0.5f, start.y + (avail.y - canvas_h * scale) * 0.5f};
            c.lamp = settings.get_steel_battalion_panel_lamps() == 1 ? lamp_blue : lamp_green;

            block(c, 4, 4, 340, 380);
            block(c, 350, 4, 680, 380);
            block(c, 690, 4, 996, 380);
            gear_lever(state, c, controller, frames);
            rotation_lever(state, c, frames);
            toggle_switches(state, c, controller);

            text(c, 366, 18, 12, print, "COMMUNICATION");
            text(c, 536, 18, 12, print, "FUNCTION");
            tuner_dial(state, c, controller, frames);
            text(c, 372, 352, 11, print, "WEAPON CONTROLS");
            c.dl->AddLine(c.at(372, 312), c.at(670, 312), print_dim, c.len(1.0f));

            aiming_lever(state, c);
            grip_buttons(state, c, frames);
            eject_button(state, c, controller, frames);
            text(c, 702, 242, 11, print, "MULTI MONITOR");
            text(c, 702, 322, 11, print, "MAIN MONITOR ZOOM");
            dashed_box(c, 912, 120, 984, 296);
            for (const lamp_key &key : lamp_keys) {
                momentary(state, c, key.b, key.x, key.y, key.w, key.h, frames);
                const f32 rounding = key.h > 40.0f ? 5.0f : 3.0f;
                lamp_cap(c, key.x, key.y, key.w, key.h, rounding, indicator(controller, key.b + 1),
                         shown_pressed(state, key.b), key.label);
            }
            pedals(state, c);
        }
        ImGui::SetCursorScreenPos(start);
        ImGui::Dummy({std::max(1.0f, avail.x), std::max(1.0f, avail.y)});
    }
    // Where the window is and how big, kept once the pointer lets go of it.
    const ImVec2 position = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
    const std::array<f32, 4> now{position.x, position.y, size.x, size.y};
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) && (!kept.contains(port) || kept[port] != now)) {
        kept[port] = now;
        settings.set_steel_battalion_panel_rect(port, now.data());
    }
    ImGui::End();
}
}

void steel_battalion_panels(full_system *fsys, AppSettings &settings, bool draw) {
    static std::map<device_instance_id, panel_state> panels;
    if (!fsys || !fsys->sys || !fsys->machine || !fsys->machine->devices) {
        panels.clear();
        host_usb::steel_battalion_route({});
        return;
    }
    // The ports whose controller takes a real one, in port order.
    std::vector<std::pair<int, std::shared_ptr<device_report_link>>> usb;
    const emulation_session &session = *fsys->machine->devices;
    const u64 frames = fsys->get_framevars().master_frame;
    for (auto &[id, state] : panels) state.seen = false;
    for (const device_interface_instance *interface : session.interfaces(HID_CONTROLLER)) {
        if (!is_steel_battalion(session, *interface)) continue;
        auto *pio = static_cast<physical_io_device *>(interface->resolved_object());
        if (!pio || !pio->connected || !pio->enabled) continue;
        // The first controller attached opens the panel; after that it stays as it was left.
        if (!open_value(settings).has_value()) set_steel_battalion_panel_open(settings, true);
        panel_state &state = panels[interface->owner_id];
        if (state.pio != pio) bind(state, *interface, pio);
        state.seen = true;
        state.mouse.fill(false);
        state.drag.fill(-1);
        state.port = catalog_interface_port(session, *interface);
        const std::shared_ptr<device_report_link> &link = pio->controller.report_link;
        if (link && usb_wanted(settings, state.port)) usb.emplace_back(state.port, link);
        state.real_live = link && link->input(state.real) >= sbc::report_size;
        if (draw && steel_battalion_panel_open(settings))
            draw_panel(state, settings, pio->controller, state.port, frames, fsys->game_settings_id());
        service(state, pio->controller, frames);
    }
    std::erase_if(panels, [](const auto &entry) { return !entry.second.seen; });
    std::sort(usb.begin(), usb.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    std::vector<std::shared_ptr<device_report_link>> links;
    for (auto &[port, link] : usb) links.push_back(std::move(link));
    host_usb::steel_battalion_route(links);
    if (!links.empty()) host_usb::steel_battalion_raw_log(settings.get_setting_bool(usb_raw_key, false));
    if (raise_frames) {
        const bool used = ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right);
        raise_frames = used ? 0 : raise_frames - 1;
    }
}
#else
void steel_battalion_panels(full_system *, AppSettings &, bool) {}
#endif
