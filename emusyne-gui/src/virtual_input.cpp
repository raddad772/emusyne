#include "virtual_input.h"
#include "full_sys.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <vector>

#include "app_settings.h"
#include "gamepad_input.h"
#include "imgui.h"
#include "keymap_translate.h"
#include "helpers/physical_io.h"
#include "helpers/enums.h"
#include "helpers/hardware_catalog.h"
#include "helpers/hardware_session.h"

// ─────────────────────────────────────────────────────────────────────────────
// Shared helpers
// ─────────────────────────────────────────────────────────────────────────────

static const ImVec4 COLOR_LIT    {0.90f, 0.68f, 0.05f, 1.0f};
static const ImVec4 COLOR_LIT_HV {0.98f, 0.78f, 0.18f, 1.0f};
static const ImVec4 COLOR_LIT_AC {1.00f, 0.88f, 0.30f, 1.0f};

// Global scale for all virtual controllers and keyboards.
// 1.0 = original sizes; 0.70 ≈ two-thirds (compact default).
static float g_virt_scale = 0.70f;

// Per-port visibility for the virtual controller windows: passed to ImGui::Begin as p_open so each window
// gets a close [X], and toggled by the numbered "Virtual Controller N" items in the View menu. Default
// shown; index by 1-based port (0 / out-of-range -> a throwaway that stays open).
static bool g_vctrl_open[5] = { true, true, true, true, true };
bool* vctrl_open_ptr(int port) {
    if (port < 1 || port > 4) { static bool always_open = true; return &always_open; }
    return &g_vctrl_open[port];
}

void sync_virtual_controller_visibility(AppSettings &settings) {
    static bool initialized = false;
    static bool saved[5]{};
    for (int port = 1; port <= 4; port++) {
        char key[48];
        snprintf(key, sizeof key, "virtual_controller_%d_open", port);
        if (!initialized) {
            g_vctrl_open[port] = settings.get_setting_bool(key, true);
            saved[port] = g_vctrl_open[port];
        } else if (g_vctrl_open[port] != saved[port]) {
            settings.set_setting_bool(key, g_vctrl_open[port]);
            saved[port] = g_vctrl_open[port];
        }
    }
    initialized = true;
}

// Set a first-use-ever default position for a virtual input window.
// Controllers: P1 bottom-left, P2 bottom-right of the viewport.
// Keyboards: wider, positioned a bit higher.
static void vi_first_pos(int port, bool kbd = false)
{
    ImVec2 vp = ImGui::GetMainViewport()->Size;
    float x = kbd ? vp.x * 0.05f : (port <= 1 ? vp.x * 0.05f : vp.x * 0.55f);
    float y = kbd ? vp.y * 0.55f : vp.y * 0.65f;
    ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_FirstUseEver);
}

void set_virtual_scale(float s) { g_virt_scale = s; }
float get_virtual_scale()       { return g_virt_scale; }

// Render one pressable key/button.
//   label        – displayed text (may include ##id suffix for uniqueness)
//   sz           – button size in pixels
//   lit          – true when the button is pressed from any real input source
//   virtual_state - persistent virtual-press flag for this key
static void vkey(const char *label, ImVec2 sz, bool lit, u32 &virtual_state)
{
    bool show_lit = lit || (virtual_state != 0);
    if (show_lit) {
        ImGui::PushStyleColor(ImGuiCol_Button,        COLOR_LIT);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, COLOR_LIT_HV);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive,  COLOR_LIT_AC);
    }
    ImGui::Button(label, sz);
    virtual_state = ImGui::IsItemActive() ? 1u : 0u;
    if (show_lit) ImGui::PopStyleColor(3);
}

// Toggle variant for modifier keys (Shift, Ctrl, C=).
// One click locks the key down; a second click releases it.
// Shows as lit whenever the virtual source is set, even between clicks.
static void vkey_toggle(const char *label, ImVec2 sz, bool lit, u32 &virtual_state)
{
    bool show_lit = lit || (virtual_state != 0);
    if (show_lit) {
        ImGui::PushStyleColor(ImGuiCol_Button,        COLOR_LIT);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, COLOR_LIT_HV);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive,  COLOR_LIT_AC);
    }
    ImGui::Button(label, sz);
    if (ImGui::IsItemClicked())
        virtual_state = virtual_state ? 0u : 1u;
    if (show_lit) ImGui::PopStyleColor(3);
}

// Invisible spacer of given size (SameLine-compatible)
// Dead-zone elimination for the current game (AppSettings::get_game_input_dead_zone): the game's own
// stick dead zone, which a pad's sticks then skip.
static void dead_zone_slider(AppSettings &settings, const char *core_key, const char *game_id, int port, bool right,
                             const char *label)
{
    int percent = settings.get_game_input_dead_zone(core_key, game_id, port, right);
    ImGui::SetNextItemWidth(120.0f);
    if (ImGui::SliderInt(label, &percent, 0, 95, percent ? "%d%%" : "Off"))
        settings.set_game_input_dead_zone(core_key, game_id, port, right, percent);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Dead-zone elimination for the current game: this stick's smallest push reaches this far,\n"
                          "past the game's own dead zone, so the game answers it (full push stays full).\n"
                          "Raise it until a gentle push moves; Off leaves the stick as it is.");
}

static void trigger_dead_zone_slider(AppSettings &settings, const char *core_key, const char *game_id, int port, bool right,
                                     const char *label)
{
    int percent = settings.get_game_input_trigger_dead_zone(core_key, game_id, port, right);
    ImGui::SetNextItemWidth(120.0f);
    if (ImGui::SliderInt(label, &percent, 0, 95, percent ? "%d%%" : "Off"))
        settings.set_game_input_trigger_dead_zone(core_key, game_id, port, right, percent);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Dead-zone elimination for the current game: this trigger's smallest press reaches this far,\n"
                          "past the game's own dead zone, so the game answers it (full press stays full).\n"
                          "Raise it until a light press registers; Off leaves the trigger as it is.");
}

// A per-game switch or percent of one controller (AppSettings::get_game_input_flag / _percent).
static void game_input_checkbox(AppSettings &settings, const char *core_key, const char *game_id, int port,
                                const std::string &key, const char *label, const char *tip)
{
    bool on = settings.get_game_input_flag(core_key, game_id, port, key);
    if (ImGui::Checkbox(label, &on)) settings.set_game_input_flag(core_key, game_id, port, key, on);
    if (tip && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip);
}

static void vgap(float w, float h = 0) {
    ImGui::Dummy(ImVec2(w, h > 0 ? h : ImGui::GetFrameHeight()));
}

// ─────────────────────────────────────────────────────────────────────────────
// Controller helpers  (shared by all gamepad renderers)
// ─────────────────────────────────────────────────────────────────────────────

// Find a digital button by common_id (DBCID_co_* / DBCID_ch_*).
static HID_digital_button* find_btn(JSM_CONTROLLER &ctr, JKEYS id)
{
    for (auto &b : ctr.digital_buttons)
        if (b.common_id == id) return &b;
    return nullptr;
}

// Render a virtual controller button.
// btn == nullptr → invisible spacer of the same size (keeps layout intact).
// ORs virtual state into the resolved state immediately.
static void vbtn(const char *label, ImVec2 sz, HID_digital_button *btn, int port)
{
    if (!btn) { vgap(sz.x, sz.y); return; }
    char lbl[32];
    snprintf(lbl, sizeof(lbl), "%s##vb_%d_%d", label, port, (int)btn->common_id);
    vkey(lbl, sz, btn->state != 0, btn->virtual_state);
    btn->resolve_input();
}

static HID_analog_axis *find_axis(JSM_CONTROLLER &controller, u32 id);
static void vanalog_stick(HID_analog_axis *ax, HID_analog_axis *ay, int port, int stick, float size, float skip = 0.0f);
static void vtrigger(HID_analog_axis *axis, int port, const char *label, ImVec2 size, const float skip[2]);

static const hid_control_description *find_catalog_control(const device_interface_description &interface,
    catalog_id control_id) {
    for (const hid_control_description &control : interface.controls)
        if (control.id == control_id) return &control;
    return nullptr;
}

static void render_catalog_controller_layout(const device_interface_description &interface, JSM_CONTROLLER &controller,
    int port, std::string_view window_id, std::string_view title_override = {},
    const ImVec2 *default_position = nullptr, const device_interface_instance *instance = nullptr,
    full_system *fsys = nullptr) {
    if (!interface.layout) return;
    const hid_layout_description &layout = *interface.layout;
    std::string title(title_override.empty() ? (interface.label.empty() ? layout.label : interface.label) :
        title_override);
    if (title_override.empty()) title += " " + std::to_string(port);
    title += "##" + std::string(window_id);
    if (default_position) ImGui::SetNextWindowPos(*default_position, ImGuiCond_FirstUseEver);
    else vi_first_pos(port);
    bool *open = default_position ? nullptr : vctrl_open_ptr(port);
    if (open && !*open) return;
    if (!ImGui::Begin(title.c_str(), open, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }

    const float unit = 32.0f * g_virt_scale;
    const ImVec2 origin = ImGui::GetCursorPos();
    // An analog control's axis: the interface's resolved one, else the controller's axis of that name.
    const auto axis_for = [&](const hid_control_description &control) -> HID_analog_axis * {
        if (instance) return static_cast<HID_analog_axis *>(instance->resolved_control(control.id.value));
        for (HID_analog_axis &axis : controller.analog_axes)
            if (axis.enabled && control.id.value == axis.name) return &axis;
        return nullptr;
    };
    // The game's dead zone each stick skips (dead-zone elimination), as a pad's input has it: left, right.
    float skip[2] = {}, trigger_skip[2] = {};
    if (fsys && fsys->sys && fsys->app_settings) {
        const std::string game_id = fsys->game_settings_id();
        const char *core_key = AppSettings::sys_to_core_key(fsys->sys->kind);
        for (int right = 0; right < 2; ++right) {
            skip[right] = fsys->app_settings->get_game_input_dead_zone(core_key, game_id.c_str(), port, right != 0) / 100.0f;
            trigger_skip[right] = fsys->app_settings->get_game_input_trigger_dead_zone(core_key, game_id.c_str(), port, right != 0) / 100.0f;
        }
    }
    int sticks = 0;
    for (const hid_layout_item_description &item : layout.items) {
        const hid_control_description *control = find_catalog_control(interface, item.control_id);
        if (!control) continue;
        std::string label = item.label.empty() ? std::string(control->label) : std::string(item.label);
        ImGui::SetCursorPos({origin.x + item.x * unit, origin.y + item.y * unit});
        if (control->kind == HCK_analog_axis) {
            // Analog shoulders are triggers. A stick is placed by its X axis and drawn with the
            // control carrying its Y semantic.
            const std::string_view semantic = control->semantic_id.value;
            if (semantic == "controller.shoulder_left" || semantic == "controller.shoulder_right") {
                vtrigger(axis_for(*control), port, label.c_str(), {item.width * unit, item.height * unit}, trigger_skip);
            } else if (semantic == "controller.stick_x" || semantic == "controller.right_stick_x") {
                const std::string_view y_semantic =
                    semantic == "controller.stick_x" ? "controller.stick_y" : "controller.right_stick_y";
                HID_analog_axis *y_axis = nullptr;
                for (const hid_control_description &candidate : interface.controls)
                    if (candidate.kind == HCK_analog_axis && candidate.semantic_id.value == y_semantic)
                        y_axis = axis_for(candidate);
                vanalog_stick(axis_for(*control), y_axis, port, sticks++, item.width * unit,
                              skip[semantic == "controller.right_stick_x"]);
            }
            continue;
        }
        HID_digital_button *button = instance
            ? static_cast<HID_digital_button *>(instance->resolved_control(control->id.value))
            : find_btn(controller, jkey_for_hid_semantic(control->semantic_id.value));
        vbtn(label.c_str(), {item.width * unit, item.height * unit}, button, port);
    }
    ImGui::SetCursorPos(origin);
    ImGui::Dummy({
        layout.width * unit,
        layout.height * unit,
    });
    // A layout that places no stick has its controller's first stick (axes 0 and 1) below it.
    if (!sticks && find_axis(controller, 0) && find_axis(controller, 1)) {
        vanalog_stick(find_axis(controller, 0), find_axis(controller, 1), port, 0, 78.0f * g_virt_scale, skip[0]);
    }
    if (fsys && fsys->sys && fsys->sys->kind == jsm::systems::DREAMCAST && fsys->app_settings) {
        const std::string game_id = fsys->game_settings_id();
        bool invert_y = fsys->app_settings->get_game_input_invert_y("dreamcast", game_id.c_str(), port);
        if (ImGui::Checkbox("Invert Y", &invert_y))
            fsys->app_settings->set_game_input_invert_y("dreamcast", game_id.c_str(), port, invert_y);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Invert this controller's analog-stick Y axis for the current game.");
        dead_zone_slider(*fsys->app_settings, "dreamcast", game_id.c_str(), port, false, "Stick dead zone to skip");
        trigger_dead_zone_slider(*fsys->app_settings, "dreamcast", game_id.c_str(), port, false, "Left trigger dead zone to skip");
        trigger_dead_zone_slider(*fsys->app_settings, "dreamcast", game_id.c_str(), port, true, "Right trigger dead zone to skip");
    }
    if (fsys && fsys->sys && fsys->sys->kind == jsm::systems::XBOX && fsys->app_settings) {
        const std::string game_id = fsys->game_settings_id();
        const char *core_key = AppSettings::sys_to_core_key(jsm::systems::XBOX);
        // Each stick's X and Y for the current game: the right stick is the look axis, and some early games turn
        // the camera the other way.
        bool invert_y = fsys->app_settings->get_game_input_invert_y(core_key, game_id.c_str(), port);
        game_input_checkbox(*fsys->app_settings, core_key, game_id.c_str(), port, "invert_x", "Invert left stick X", nullptr);
        ImGui::SameLine();
        if (ImGui::Checkbox("Invert left stick Y", &invert_y))
            fsys->app_settings->set_game_input_invert_y(core_key, game_id.c_str(), port, invert_y);
        bool invert_right_y = fsys->app_settings->get_game_input_invert_right_y(core_key, game_id.c_str(), port);
        game_input_checkbox(*fsys->app_settings, core_key, game_id.c_str(), port, "invert_right_x", "Invert right stick X",
                            "Invert this controller's right-stick X axis (turning) for the current game.");
        ImGui::SameLine();
        if (ImGui::Checkbox("Invert right stick Y", &invert_right_y))
            fsys->app_settings->set_game_input_invert_right_y(core_key, game_id.c_str(), port, invert_right_y);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Invert this controller's right-stick Y axis (looking up and down) for the current game.");
        dead_zone_slider(*fsys->app_settings, core_key, game_id.c_str(), port, false, "Left stick dead zone to skip");
        dead_zone_slider(*fsys->app_settings, core_key, game_id.c_str(), port, true, "Right stick dead zone to skip");
        trigger_dead_zone_slider(*fsys->app_settings, core_key, game_id.c_str(), port, false, "Left trigger dead zone to skip");
        trigger_dead_zone_slider(*fsys->app_settings, core_key, game_id.c_str(), port, true, "Right trigger dead zone to skip");
    }
    ImGui::End();
}

int catalog_port_number(const device_type_description &parent, std::string_view port_id) {
    const size_t separator = port_id.rfind('.');
    if (separator == std::string_view::npos || separator + 1 == port_id.size()) return 0;
    int port = 0;
    for (char digit : port_id.substr(separator + 1)) {
        if (digit < '0' || digit > '9') {
            port = 0;
            break;
        }
        port = port * 10 + (digit - '0');
    }
    if (port > 0) return port;
    int ordinal = 1;
    for (const device_port_description &candidate : parent.ports) {
        if (candidate.id.value == port_id) return ordinal;
        ++ordinal;
    }
    return 0;
}

int catalog_interface_port(const emulation_session &session, const device_interface_instance &interface) {
    for (const device_relationship &relationship : session.relationships()) {
        if (relationship.relation == DR_contained || relationship.child_id != interface.owner_id) continue;
        const device_instance *parent = session.find_device(relationship.parent_id);
        if (!parent || !parent->type) continue;
        if (const int port = catalog_port_number(*parent->type, relationship.port_id); port > 0) return port;
    }
    const device_instance *owner = session.find_device(interface.owner_id);
    if (owner) {
        int ordinal = 1;
        for (const device_interface_instance &candidate : owner->interfaces) {
            if (candidate.kind != interface.kind) continue;
            if (&candidate == &interface) return ordinal;
            ++ordinal;
        }
    }
    return 1;
}

// A device type a player holds: one with a controller or light gun interface.
static bool player_device(const device_type_description &type) {
    for (const device_interface_description &interface : type.interfaces)
        if (interface.kind == HID_CONTROLLER || interface.kind == HID_LIGHTGUN) return true;
    return false;
}

bool light_gun_type(const device_type_description &type) {
    for (const device_interface_description &interface : type.interfaces)
        if (interface.kind == HID_LIGHTGUN) return true;
    return false;
}

static bool player_controller(const device_type_description &type) {
    for (const device_interface_description &interface : type.interfaces)
        if (interface.kind == HID_CONTROLLER) return true;
    return false;
}

static void add_controller_ports(const device_type_description &parent_type, const device_instance *parent,
                                 const emulation_session *session, std::vector<controller_port> &out) {
    const hardware_catalog &catalog = get_hardware_catalog();
    for (const device_port_description &port : parent_type.ports) {
        if (port.attach_phase != CAP_runtime) continue;
        bool takes_player = false;
        const device_type_description *standard = nullptr, *gun = nullptr;
        for (const attachment_compatibility &candidate : catalog.find_compatible_endpoints(port)) {
            if (!candidate.device || !player_device(*candidate.device)) continue;
            takes_player = true;
            if (!standard && candidate.device->factory && player_controller(*candidate.device))
                standard = candidate.device;
            if (!gun && candidate.device->factory && light_gun_type(*candidate.device)) gun = candidate.device;
        }
        if (!takes_player) continue;
        const device_instance *child = nullptr;
        if (parent && session)
            for (const device_relationship &relationship : session->relationships())
                if (relationship.relation != DR_contained && relationship.parent_id == parent->id &&
                    relationship.port_id == port.id.value) {
                    child = session->find_device(relationship.child_id);
                    break;
                }
        // A hub (a TurboTap): its own ports are the players'.
        if (child && child->type && !player_device(*child->type)) {
            const size_t before = out.size();
            add_controller_ports(*child->type, child, session, out);
            if (out.size() != before) continue;
        }
        const int number = catalog_port_number(parent_type, port.id.value);
        controller_port entry;
        entry.number = number > 0 ? number : 1;
        entry.label = std::string(port.label);
        entry.parent = parent ? parent->id : 0;
        entry.port_id = std::string(port.id.value);
        entry.occupant = child ? child->type : nullptr;
        entry.standard = standard;
        entry.gun = gun;
        if (entry.number > 4) continue;
        if (std::none_of(out.begin(), out.end(), [&](const controller_port &p) { return p.number == entry.number; }))
            out.push_back(std::move(entry));
    }
}

std::vector<controller_port> controller_ports(const char *core_key, const emulation_session *session,
                                              device_instance_id root_id) {
    std::vector<controller_port> ports;
    const device_instance *root = session ? session->find_device(root_id) : nullptr;
    const device_type_description *root_type = root ? root->type : nullptr;
    if (!root_type && core_key) {
        const hardware_catalog &catalog = get_hardware_catalog();
        if (const core_mode_description *mode = catalog.find_core_mode({core_key}))
            root_type = catalog.find_device_type(mode->root_device_type_id);
    }
    if (!root_type) return ports;
    // Controls built into the machine (a Game Boy's) are player 1's.
    for (const device_interface_description &interface : root_type->interfaces)
        if (interface.kind == HID_CONTROLLER) {
            ports.push_back({.number = 1, .label = "Built-in controls", .built_in = true});
            break;
        }
    add_controller_ports(*root_type, root, root ? session : nullptr, ports);
    // A running machine's controllers on ports fixed when it was built (a PC's gameport joystick): by their number.
    if (root)
        for (const device_interface_instance *interface : session->interfaces()) {
            if (interface->kind != HID_CONTROLLER && interface->kind != HID_LIGHTGUN) continue;
            const int number = catalog_interface_port(*session, *interface);
            const device_instance *owner = session->find_device(interface->owner_id);
            if (number < 1 || number > 4 || !owner || !owner->type || owner->root) continue;
            if (std::any_of(ports.begin(), ports.end(), [&](const controller_port &p) { return p.number == number; }))
                continue;
            ports.push_back({.number = number, .label = std::string(owner->type->label), .occupant = owner->type,
                             .built_in = true});
        }
    std::sort(ports.begin(), ports.end(), [](const controller_port &a, const controller_port &b) {
        return a.number < b.number;
    });
    return ports;
}

static bool render_catalog_controller_surfaces(full_system *fsys) {
    if (!fsys->machine || !fsys->machine->devices) return false;

    bool has_layout = false;
    for (const device_interface_instance *interface : fsys->machine->devices->interfaces(HID_CONTROLLER)) {
        if (!interface->description || !interface->description->layout) continue;
        has_layout = true;

        auto *pio = static_cast<physical_io_device *>(interface->resolved_object());
        if (!pio || !pio->connected || !pio->enabled) continue;
        const int port = catalog_interface_port(*fsys->machine->devices, *interface);
        render_catalog_controller_layout(*interface->description, pio->controller, port,
            "catalog_controller_" + std::to_string(interface->owner_id) + "_" + interface->id,
            {}, nullptr, interface, fsys);
    }
    return has_layout;
}

static int catalog_keyboard_key_index(JSM_KEYBOARD &keyboard, JKEYS key) {
    for (u32 index = 0; index < keyboard.num_keys; ++index)
        if (keyboard.key_defs[index] == key) return static_cast<int>(index);
    return -1;
}

static bool catalog_keyboard_key_active(JSM_KEYBOARD &keyboard, JKEYS key) {
    const int index = catalog_keyboard_key_index(keyboard, key);
    return index >= 0 && keyboard.key_states[index] != 0;
}

static void render_catalog_keyboard_layout(const device_interface_description &interface, JSM_KEYBOARD &keyboard,
    int port, std::string_view window_id, std::string_view title_override = {},
    const ImVec2 *default_position = nullptr, bool *open = nullptr) {
    if (!interface.layout) return;
    const hid_layout_description &layout = *interface.layout;
    std::string title(title_override.empty() ? (interface.label.empty() ? layout.label : interface.label) :
        title_override);
    if (title_override.empty()) title += " " + std::to_string(port);
    title += "##" + std::string(window_id);
    if (default_position) ImGui::SetNextWindowPos(*default_position, ImGuiCond_FirstUseEver);
    else vi_first_pos(port, true);
    if (open && !*open) return;
    if (!ImGui::Begin(title.c_str(), open, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }

    const float unit = 26.0f * g_virt_scale;
    const ImVec2 origin = ImGui::GetCursorPos();
    const bool shift_active =
        catalog_keyboard_key_active(keyboard, JK_SHIFT) || catalog_keyboard_key_active(keyboard, JK_RSHIFT);
    const bool caps_active = catalog_keyboard_key_active(keyboard, JK_CAPS);
    for (const hid_layout_item_description &item : layout.items) {
        const hid_control_description *control = find_catalog_control(interface, item.control_id);
        if (!control) continue;
        const int index = control->key_id == JK_NONE ? -1 : catalog_keyboard_key_index(keyboard, control->key_id);
        if (index < 0) continue;

        std::string_view legend = item.label.empty() ? control->label : item.label;
        if (caps_active && !item.caps_label.empty()) legend = item.caps_label;
        else if (shift_active && !item.shifted_label.empty()) legend = item.shifted_label;
        std::string label(legend);
        label += "##catalog_keyboard_";
        label += std::to_string(interface.kind);
        label += "_";
        label += std::to_string(port);
        label += "_";
        label += std::to_string(index);
        ImGui::SetCursorPos({
            origin.x + item.x * unit,
            origin.y + item.y * unit,
        });
        const ImVec2 size{
            item.width * unit,
            item.height * unit,
        };
        if (item.virtual_toggle) {
            vkey_toggle(label.c_str(), size, keyboard.key_states[index] != 0, keyboard.virtual_key_states[index]);
        } else {
            vkey(label.c_str(), size, keyboard.key_states[index] != 0, keyboard.virtual_key_states[index]);
        }
        keyboard.resolve_key(index);
    }
    ImGui::SetCursorPos(origin);
    ImGui::Dummy({
        layout.width * unit,
        layout.height * unit,
    });
    ImGui::End();
}

static bool render_catalog_keyboard_surfaces(full_system *fsys, bool *open) {
    if (!fsys->machine || !fsys->machine->devices) return false;

    bool has_layout = false;
    for (const device_interface_instance *interface : fsys->machine->devices->interfaces(HID_KEYBOARD)) {
        if (!interface->description || !interface->description->layout) continue;
        has_layout = true;

        auto *pio = static_cast<physical_io_device *>(interface->resolved_object());
        if (!pio || !pio->connected || !pio->enabled) continue;
        const int port = catalog_interface_port(*fsys->machine->devices, *interface);
        render_catalog_keyboard_layout(*interface->description, pio->keyboard, port,
            "catalog_keyboard_" + std::to_string(interface->owner_id), {}, nullptr, open);
    }
    return has_layout;
}

struct lightgun_virtual_controls {
    u32 *trigger{};
    u32 *reload{};
    u32 *start{};
    u32 *b{};
    u32 *up{};
    u32 *down{};
    u32 *left{};
    u32 *right{};
};

template<typename T>
static lightgun_virtual_controls catalog_lightgun_controls(T &state) {
    return {
        .trigger = &state.trigger,
        .reload = &state.reload,
        .start = &state.start,
        .b = &state.b,
        .up = &state.up,
        .down = &state.down,
        .left = &state.left,
        .right = &state.right,
    };
}

static u32 *catalog_virtual_lightgun_control(const lightgun_virtual_controls &controls,
    std::string_view semantic) {
    if (semantic == "lightgun.up") return controls.up;
    if (semantic == "lightgun.down") return controls.down;
    if (semantic == "lightgun.left") return controls.left;
    if (semantic == "lightgun.right") return controls.right;
    if (semantic == "lightgun.trigger") return controls.trigger;
    if (semantic == "lightgun.start") return controls.start;
    if (semantic == "lightgun.b") return controls.b;
    if (semantic == "lightgun.reload") return controls.reload;
    return nullptr;
}

static bool catalog_lightgun_control_pressed(const JSM_LIGHTGUN &gun, std::string_view semantic) {
    if (semantic == "lightgun.up") return gun.aim.up != 0;
    if (semantic == "lightgun.down") return gun.aim.down != 0;
    if (semantic == "lightgun.left") return gun.aim.left != 0;
    if (semantic == "lightgun.right") return gun.aim.right != 0;
    if (semantic == "lightgun.trigger") return gun.aim.trigger != 0;
    if (semantic == "lightgun.start") return gun.aim.start != 0;
    if (semantic == "lightgun.b") return gun.aim.b != 0;
    // A reload is the trigger pulled with the aim off the picture.
    if (semantic == "lightgun.reload") return gun.aim.trigger != 0 && !gun.aim.onscreen;
    return false;
}

static void render_catalog_lightgun_layout(const lightgun_virtual_controls &controls,
    const device_interface_description &interface, JSM_LIGHTGUN &gun, int port, std::string_view window_id,
    std::string_view title_override = {}, const ImVec2 *default_position = nullptr) {
    if (!interface.layout) return;
    const hid_layout_description &layout = *interface.layout;
    std::string title(title_override.empty() ? (interface.label.empty() ? layout.label : interface.label) :
        title_override);
    if (title_override.empty()) title += " " + std::to_string(port);
    title += "##" + std::string(window_id);
    if (default_position) ImGui::SetNextWindowPos(*default_position, ImGuiCond_FirstUseEver);
    else vi_first_pos(port);
    bool *open = default_position ? nullptr : vctrl_open_ptr(port);
    if (open && !*open) return;
    if (!ImGui::Begin(title.c_str(), open, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }

    const float unit = 34.0f * g_virt_scale;
    const ImVec2 origin = ImGui::GetCursorPos();
    for (const hid_layout_item_description &item : layout.items) {
        const hid_control_description *control = find_catalog_control(interface, item.control_id);
        if (!control) continue;
        u32 *virtual_state = catalog_virtual_lightgun_control(controls, control->semantic_id.value);
        if (!virtual_state) continue;
        std::string label = item.label.empty() ? std::string(control->label) : std::string(item.label);
        label += "##catalog_lightgun_";
        label += std::to_string(port);
        label += "_";
        label += std::string(control->id.value);
        ImGui::SetCursorPos({
            origin.x + item.x * unit,
            origin.y + item.y * unit,
        });
        vkey(label.c_str(), {item.width * unit, item.height * unit},
            catalog_lightgun_control_pressed(gun, control->semantic_id.value), *virtual_state);
    }
    ImGui::SetCursorPos(origin);
    ImGui::Dummy({
        layout.width * unit,
        layout.height * unit,
    });
    ImGui::End();
}

static bool render_catalog_lightgun_surfaces(full_system *fsys) {
    if (!fsys->machine || !fsys->machine->devices) return false;

    bool has_layout = false;
    for (const device_interface_instance *interface : fsys->machine->devices->interfaces(HID_LIGHTGUN)) {
        if (!interface->description || !interface->description->layout) continue;
        has_layout = true;
        auto *pio = static_cast<physical_io_device *>(interface->resolved_object());
        if (!pio || !pio->connected || !pio->enabled) continue;
        const int port = catalog_interface_port(*fsys->machine->devices, *interface);
        const int slot = fsys->lightgun_port(pio);
        if (!slot) continue;
        const lightgun_virtual_controls controls = catalog_lightgun_controls(fsys->gun_virtual[slot - 1]);
        render_catalog_lightgun_layout(controls, *interface->description, pio->lightgun, port,
            "catalog_lightgun_" + std::to_string(interface->owner_id));
    }
    return has_layout;
}

static bool render_catalog_auxiliary_displays(full_system *fsys) {
    if (!fsys->machine || !fsys->machine->devices) return false;

    static std::map<device_instance_id, my_texture> textures;
    bool found = false;
    for (const device_interface_instance *interface : fsys->machine->devices->interfaces(HID_DISPLAY)) {
        auto *pio = static_cast<physical_io_device *>(interface->resolved_object());
        if (!pio || !pio->display.auxiliary) continue;
        found = true;
        JSM_DISPLAY &display = pio->display;
        if (!pio->connected || !pio->enabled || !display.output[0]) continue;
        const u32 width = display.cur_output_width;
        const u32 height = display.cur_output_height;
        if (!width || !height || display.output_size[0] < static_cast<size_t>(width) * height * sizeof(u32)) continue;

        std::string title = (interface->description && !interface->description->label.empty())
            ? std::string(interface->description->label)
            : std::string(display.label);
        title += "##catalog_aux_display_";
        title += std::to_string(interface->owner_id);
        vi_first_pos(catalog_interface_port(*fsys->machine->devices, *interface));
        if (!ImGui::Begin(title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::End();
            continue;
        }
        my_texture &texture = textures[interface->owner_id];
        if (!texture.is_good) texture.setup(fsys->device, title.c_str(), width, height);
        texture.upload_data(display.output[0], width * height * sizeof(u32), width, height);
        const float scale = 2.5f * g_virt_scale;
        ImGui::Image(texture.for_image(), ImVec2(width * scale, height * scale));
        ImGui::End();
    }
    return found;
}

// Find an analog axis by its id.
static HID_analog_axis* find_axis(JSM_CONTROLLER &ctr, u32 id)
{
    for (auto &a : ctr.analog_axes) if (a.enabled && a.id == id) return &a;
    return nullptr;
}

// Analog thumbstick pad. Click to set the position; held mouse drags it (clamped to the circle);
// release recentres the virtual source; other sources remain active. axis_x/axis_y
// are 16-bit, 0x8000 = centre, 0x0000/0xFFFF = full deflection (DC convention: +x right, +y down).
// With a game dead zone to skip (skip, a fraction of full deflection), the area it covers is drawn red and a
// drag skips it as a pad's stick does (AppSettings::dead_zone_reach): the knob shows where the game is told.
static void vanalog_stick(HID_analog_axis *ax, HID_analog_axis *ay, int port, int stick, float size, float skip)
{
    if (!ax || !ay) { vgap(size, size); return; }

    ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImVec2 c = { p0.x + size * 0.5f, p0.y + size * 0.5f };
    float r = size * 0.5f;
    float grab_r = r * 0.30f + 6.0f; // grabbable radius = the knob (r*0.30, drawn below) + a few px tolerance

    char id[32]; snprintf(id, sizeof(id), "##vstick_%d_%d", port, stick);
    ImGui::InvisibleButton(id, ImVec2(size, size));
    // Deflect ONLY during a drag whose mouse-press actually landed on the KNOB (its small centre circle + a
    // few px). Latch that on the activation frame -- IsItemActivated() is true only when the press just
    // STARTED on this item -- and hold it until release. So a click that begins anywhere else (a debug window,
    // the d-pad, empty space) can never make the stick read the cursor and snap to an edge. Once grabbed,
    // dragging outside still works.
    static bool grabbed[8][2] = {};
    const int pi = (port >= 0 && port < 8) ? port : 0, si = stick == 1 ? 1 : 0;
    if (ImGui::IsItemActivated()) {
        ImVec2 cp = ImGui::GetIO().MouseClickedPos[0];
        float gx = cp.x - c.x, gy = cp.y - c.y;
        grabbed[pi][si] = (gx * gx + gy * gy <= grab_r * grab_r);
    }
    if (!ImGui::IsItemActive()) grabbed[pi][si] = false;
    bool active = grabbed[pi][si];

    float nx, ny; // -1..1 knob offset
    if (active) {
        ImVec2 m = ImGui::GetIO().MousePos;
        nx = (m.x - c.x) / r; ny = (m.y - c.y) / r;
        float len = std::sqrt(nx * nx + ny * ny);
        if (len > 1.0f) { nx /= len; ny /= len; } // clamp into the circle
        if (skip > 0.0f) {
            const float reach = AppSettings::dead_zone_reach(len, skip);
            nx = reach > 0.0f ? nx * reach / std::min(len, 1.0f) : 0.0f;
            ny = reach > 0.0f ? ny * reach / std::min(len, 1.0f) : 0.0f;
        }
        auto enc = [](float n) { float v = 0x8000 + n * 0x7FFF; return static_cast<u32>(v < 0 ? 0 : v > 0xFFFF ? 0xFFFF : v); };
        ax->virtual_value = enc(nx);
        ax->virtual_active = 1;
        ay->virtual_value = enc(ny);
        ay->virtual_active = 1;
    } else {
        ax->virtual_active = ay->virtual_active = 0;
        nx = (static_cast<float>(ax->value) - 0x8000) / 0x7FFF; // still reflect a keyboard-driven value
        ny = (static_cast<float>(ay->value) - 0x8000) / 0x7FFF;
    }
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImU32 base = ImGui::GetColorU32(ImGuiCol_FrameBg), bord = ImGui::GetColorU32(ImGuiCol_Border);
    dl->AddCircleFilled(c, r, base, 32);
    dl->AddLine({ c.x - r, c.y }, { c.x + r, c.y }, bord);
    dl->AddLine({ c.x, c.y - r }, { c.x, c.y + r }, bord);
    if (skip > 0.0f) {
        dl->AddCircleFilled(c, skip * r, IM_COL32(220, 50, 50, 70), 32);
        dl->AddCircle(c, skip * r, IM_COL32(230, 60, 60, 220), 32, 1.5f);
    }
    dl->AddCircle(c, r, bord, 32);
    ImVec2 knob = { c.x + nx * r, c.y + ny * r };
    dl->AddCircleFilled(knob, r * 0.30f, ImGui::GetColorU32(active ? COLOR_LIT_AC : COLOR_LIT), 20);
}

static void vtrigger(HID_analog_axis *a, int port, const char *label, ImVec2 sz, const float skip[2])
{
    if (!a) { vgap(sz.x, sz.y); return; }

    ImVec2 p0 = ImGui::GetCursorScreenPos();
    char id[48]; snprintf(id, sizeof(id), "##vtrig_%d_%s", port, a->name);
    ImGui::InvisibleButton(id, sz);
    bool active = ImGui::IsItemActive();
    float frac;
    if (active) {
        const bool horizontal = sz.x > sz.y;
        float f = horizontal
            ? (ImGui::GetIO().MousePos.x - p0.x) / sz.x
            : (p0.y + sz.y - ImGui::GetIO().MousePos.y) / sz.y;
        frac = f < 0 ? 0 : f > 1 ? 1 : f;
        const float trigger_skip = skip[strstr(a->name, "right") != nullptr]; // as a pad's press does: the bar shows where the game is told
        if (trigger_skip > 0.0f) frac = AppSettings::dead_zone_reach(frac, trigger_skip);
        a->virtual_value = static_cast<u32>(frac * 0xFFFF);
        a->virtual_active = 1;
    } else {
        a->virtual_active = 0;
        frac = static_cast<float>(a->value) / 0xFFFF;
    }

    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p1 = { p0.x + sz.x, p0.y + sz.y };
    dl->AddRectFilled(p0, p1, ImGui::GetColorU32(ImGuiCol_FrameBg), 3.0f);
    if (sz.x > sz.y)
        dl->AddRectFilled(p0, {p0.x + sz.x * frac, p1.y},
            ImGui::GetColorU32(active ? COLOR_LIT_AC : COLOR_LIT), 3.0f);
    else
        dl->AddRectFilled({p0.x, p0.y + sz.y * (1.0f - frac)}, p1,
            ImGui::GetColorU32(active ? COLOR_LIT_AC : COLOR_LIT), 3.0f);
    dl->AddRect(p0, p1, ImGui::GetColorU32(ImGuiCol_Border), 3.0f);
    ImVec2 ts = ImGui::CalcTextSize(label);
    dl->AddText({p0.x + (sz.x - ts.x) * 0.5f, p0.y + (sz.y - ts.y) * 0.5f},
        ImGui::GetColorU32(ImGuiCol_Text), label);
}

#ifndef NDEBUG
struct controller_catalog_surface {
    const device_type_description *device{};
    const device_interface_description *interface{};
    const core_mode_description *mode{};
};

static i32 catalog_id_affinity(std::string_view left, std::string_view right) {
    const size_t count = std::min(left.size(), right.size());
    i32 score = 0;
    for (size_t index = 0; index < count; ++index) {
        const char a = left[index];
        const char b = right[index];
        const bool separators = (a == '.' || a == '_') && (b == '.' || b == '_');
        if (a != b && !separators) break;
        ++score;
    }
    return score;
}

static const core_mode_description *catalog_device_mode(const hardware_catalog &catalog,
    const device_type_description &device) {
    const core_mode_description *best{};
    i32 best_score = -1;
    for (const core_family_description *family : catalog.core_families()) {
        for (const core_mode_description &mode : family->modes) {
            const device_type_description *root = catalog.find_device_type(mode.root_device_type_id);
            if (!root) continue;
            const bool integrated = root == &device;
            bool compatible = false;
            for (const device_port_description &port : root->ports) {
                if (catalog.find_compatible_endpoint(port, device)) {
                    compatible = true;
                    break;
                }
            }
            if (!integrated && !compatible) continue;
            const i32 score = integrated ? 10000 : 100 + catalog_id_affinity(device.id.value, family->id.value);
            if (score <= best_score) continue;
            best = &mode;
            best_score = score;
        }
    }
    return best;
}

static void initialize_controller_catalog_state(JSM_CONTROLLER &controller) {
    pio_new_button(&controller, "up", DBCID_co_up);
    pio_new_button(&controller, "down", DBCID_co_down);
    pio_new_button(&controller, "left", DBCID_co_left);
    pio_new_button(&controller, "right", DBCID_co_right);
    pio_new_button(&controller, "fire1", DBCID_co_fire1);
    pio_new_button(&controller, "fire2", DBCID_co_fire2);
    pio_new_button(&controller, "fire3", DBCID_co_fire3);
    pio_new_button(&controller, "fire4", DBCID_co_fire4);
    pio_new_button(&controller, "fire5", DBCID_co_fire5);
    pio_new_button(&controller, "fire6", DBCID_co_fire6);
    pio_new_button(&controller, "face_north", DBCID_co_face_north);
    pio_new_button(&controller, "face_east", DBCID_co_face_east);
    pio_new_button(&controller, "face_south", DBCID_co_face_south);
    pio_new_button(&controller, "face_west", DBCID_co_face_west);
    pio_new_button(&controller, "start", DBCID_co_start);
    pio_new_button(&controller, "select", DBCID_co_select);
    pio_new_button(&controller, "left_shoulder", DBCID_co_shoulder_left);
    pio_new_button(&controller, "right_shoulder", DBCID_co_shoulder_right);
    pio_new_button(&controller, "left_shoulder2", DBCID_co_shoulder_left2);
    pio_new_button(&controller, "right_shoulder2", DBCID_co_shoulder_right2);
}

static bool configure_controller_catalog_axes(JSM_CONTROLLER &controller,
    const device_interface_description &interface) {
    controller.analog_axes.clear();
    for (const hid_control_description &control : interface.controls) {
        if (control.kind != HCK_analog_axis) continue;

        u32 id{};
        u32 neutral{};
        if (control.id == catalog_id{"stick_x"}) {
            id = 0;
            neutral = 0x8000;
        } else if (control.id == catalog_id{"stick_y"}) {
            id = 1;
            neutral = 0x8000;
        } else if (control.id == catalog_id{"trigger_left"}) {
            id = 2;
        } else if (control.id == catalog_id{"trigger_right"}) {
            id = 3;
        } else {
            continue;
        }

        HID_analog_axis &axis = controller.analog_axes.emplace_back();
        snprintf(axis.name, sizeof(axis.name), "%.*s",
            static_cast<int>(control.id.value.size()), control.id.value.data());
        axis.id = id;
        axis.min = 0;
        axis.max = 0xffff;
        axis.neutral = neutral;
        axis.physical_value = neutral;
        axis.value = neutral;
    }
    return !controller.analog_axes.empty();
}

static void drive_controller_catalog_state(JSM_CONTROLLER &controller, jsm::systems system,
    const AppSettings &settings) {
    const char *core_key = AppSettings::sys_to_core_key(system);
    for (HID_digital_button &button : controller.digital_buttons) {
        button.physical_state = 0;
        button.virtual_state = 0;
        const Binding keyboard = settings.get_default_kbd(core_key, button.common_id);
        if (!keyboard.is_none() && keyboard.is_held()) button.physical_state = 1;
        const i32 gamepad_button = jk_to_sdl_gp_button_sys(system, button.common_id);
        if (gamepad_button >= 0 && gp::button_for_game(0, gamepad_button)) button.physical_state = 1;
        const i32 trigger_axis = jk_to_sdl_gp_trigger_axis(button.common_id);
        if (trigger_axis >= 0 && gp::axis_idx(trigger_axis) >= .2f) button.physical_state = 1;
        button.resolve_input();
    }
    for (HID_analog_axis &axis : controller.analog_axes) {
        JKEYS semantic = JK_NONE;
        if (axis.id == 2) semantic = DBCID_co_shoulder_left;
        if (axis.id == 3) semantic = DBCID_co_shoulder_right;
        const Binding keyboard = settings.get_default_kbd(core_key, semantic);
        axis.physical_value = !keyboard.is_none() && keyboard.is_held() ? 0xffff : axis.neutral;
        axis.resolve_input();
    }
}

void render_controller_catalog_comparison(const AppSettings &settings) {
    const hardware_catalog &catalog = get_hardware_catalog();
    std::vector<controller_catalog_surface> surfaces;
    for (const device_type_description *device : catalog.device_types()) {
        const core_mode_description *mode = catalog_device_mode(catalog, *device);
        if (!mode) continue;
        for (const device_interface_description &interface : device->interfaces) {
            if (interface.kind != HID_CONTROLLER || !interface.layout) continue;
            surfaces.push_back({.device = device, .interface = &interface, .mode = mode});
        }
    }
    std::sort(surfaces.begin(), surfaces.end(),
        [](const controller_catalog_surface &left, const controller_catalog_surface &right) {
            if (left.device->label != right.device->label) return left.device->label < right.device->label;
            return left.interface->label < right.interface->label;
        });

    static JSM_CONTROLLER controller;
    static bool initialized{};
    if (!initialized) {
        initialize_controller_catalog_state(controller);
        initialized = true;
    }

    const ImVec2 viewport = ImGui::GetMainViewport()->Size;
    const ImGuiStyle &style = ImGui::GetStyle();
    constexpr f32 spacing = 8;
    f32 x = 20;
    f32 y = 70;
    f32 row_height = 0;
    for (size_t index = 0; index < surfaces.size(); ++index) {
        const controller_catalog_surface &surface = surfaces[index];
        const bool has_analog = configure_controller_catalog_axes(controller, *surface.interface);
        drive_controller_catalog_state(controller, surface.mode->system, settings);
        const hid_layout_description &layout = *surface.interface->layout;
        const f32 unit = 32.0f * g_virt_scale;
        const char *title_start = surface.device->label.data();
        const f32 title_width = ImGui::CalcTextSize(title_start, title_start + surface.device->label.size()).x + 40;
        const f32 window_width = std::max(layout.width * unit + style.WindowPadding.x * 2, title_width);
        const f32 analog_height = has_analog ? 110.0f * g_virt_scale : 0;
        const f32 window_height =
            layout.height * unit + analog_height + style.WindowPadding.y * 2 + ImGui::GetFrameHeight();
        if (x > 20 && x + window_width > viewport.x - 20) {
            x = 20;
            y += row_height + spacing;
            row_height = 0;
        }
        const ImVec2 position{
            x,
            y,
        };
        const std::string window_id =
            "controller_catalog_" + std::string(surface.device->id.value) + "_" + std::string(surface.interface->id.value);
        render_catalog_controller_layout(*surface.interface, controller, 1, window_id,
            surface.device->label, &position);
        x += window_width + spacing;
        row_height = std::max(row_height, window_height);
    }
}

struct lightgun_catalog_surface {
    const device_type_description *device{};
    const device_interface_description *interface{};
};

void render_lightgun_catalog_comparison() {
    const hardware_catalog &catalog = get_hardware_catalog();
    std::vector<lightgun_catalog_surface> surfaces;
    for (const device_type_description *device : catalog.device_types()) {
        if (!catalog_device_mode(catalog, *device)) continue;
        for (const device_interface_description &interface : device->interfaces)
            if (interface.kind == HID_LIGHTGUN && interface.layout)
                surfaces.push_back({.device = device, .interface = &interface});
    }
    std::sort(surfaces.begin(), surfaces.end(),
        [](const lightgun_catalog_surface &left, const lightgun_catalog_surface &right) {
            if (left.device->label != right.device->label) return left.device->label < right.device->label;
            return left.interface->label < right.interface->label;
        });

    static JSM_LIGHTGUN lightgun;
    struct lightgun_catalog_state {
        u32 trigger{}, reload{}, start{}, b{};
        u32 up{}, down{}, left{}, right{};
    };
    static lightgun_catalog_state state;
    const lightgun_virtual_controls controls = catalog_lightgun_controls(state);
    const ImVec2 viewport = ImGui::GetMainViewport()->Size;
    const ImGuiStyle &style = ImGui::GetStyle();
    const f32 unit = 34.0f * g_virt_scale;
    constexpr f32 spacing = 8;
    f32 x = 20;
    f32 y = 70;
    f32 row_height = 0;
    for (const lightgun_catalog_surface &surface : surfaces) {
        const hid_layout_description &layout = *surface.interface->layout;
        const char *title_start = surface.device->label.data();
        const f32 title_width = ImGui::CalcTextSize(title_start, title_start + surface.device->label.size()).x + 40;
        const f32 window_width = std::max(layout.width * unit + style.WindowPadding.x * 2, title_width);
        const f32 window_height = layout.height * unit + style.WindowPadding.y * 2 + ImGui::GetFrameHeight();
        if (x > 20 && x + window_width > viewport.x - 20) {
            x = 20;
            y += row_height + spacing;
            row_height = 0;
        }
        const ImVec2 position{x, y};
        const std::string window_id =
            "lightgun_catalog_" + std::string(surface.device->id.value) + "_" + std::string(surface.interface->id.value);
        render_catalog_lightgun_layout(controls, *surface.interface, lightgun, 1, window_id,
            surface.device->label, &position);
        x += window_width + spacing;
        row_height = std::max(row_height, window_height);
    }
}

struct keyboard_catalog_surface {
    const device_type_description *device{};
    const device_interface_description *interface{};
};

static void configure_keyboard_catalog_state(JSM_KEYBOARD &keyboard,
    const device_interface_description &interface) {
    keyboard = {};
    for (const hid_control_description &control : interface.controls) {
        if (control.key_id == JK_NONE || keyboard.num_keys >= std::size(keyboard.key_defs)) continue;
        bool duplicate = false;
        for (u32 index = 0; index < keyboard.num_keys; ++index)
            if (keyboard.key_defs[index] == control.key_id) {
                duplicate = true;
                break;
            }
        if (!duplicate) keyboard.key_defs[keyboard.num_keys++] = control.key_id;
    }
}

static void drive_keyboard_catalog_state(JSM_KEYBOARD &keyboard) {
    const bool *host_keys = SDL_GetKeyboardState(nullptr);
    for (u32 index = 0; index < keyboard.num_keys; ++index) {
        const int scancode = jk_to_sdl_scancode(keyboard.key_defs[index]);
        keyboard.physical_key_states[index] = scancode > 0 && host_keys[scancode];
        keyboard.resolve_key(index);
    }
}

void render_keyboard_catalog_comparison() {
    const hardware_catalog &catalog = get_hardware_catalog();
    std::vector<keyboard_catalog_surface> surfaces;
    for (const device_type_description *device : catalog.device_types()) {
        if (!catalog_device_mode(catalog, *device)) continue;
        for (const device_interface_description &interface : device->interfaces)
            if (interface.kind == HID_KEYBOARD && interface.layout)
                surfaces.push_back({.device = device, .interface = &interface});
    }
    std::sort(surfaces.begin(), surfaces.end(),
        [](const keyboard_catalog_surface &left, const keyboard_catalog_surface &right) {
            if (left.device->label != right.device->label) return left.device->label < right.device->label;
            return left.interface->label < right.interface->label;
        });

    static std::map<std::string, JSM_KEYBOARD> keyboards;
    const ImVec2 viewport = ImGui::GetMainViewport()->Size;
    const ImGuiStyle &style = ImGui::GetStyle();
    const f32 unit = 26.0f * g_virt_scale;
    constexpr f32 spacing = 8;
    f32 x = 20;
    f32 y = 70;
    f32 row_height = 0;
    for (const keyboard_catalog_surface &surface : surfaces) {
        const std::string keyboard_id =
            std::string(surface.device->id.value) + "/" + std::string(surface.interface->id.value);
        JSM_KEYBOARD &keyboard = keyboards[keyboard_id];
        if (!keyboard.num_keys) configure_keyboard_catalog_state(keyboard, *surface.interface);
        drive_keyboard_catalog_state(keyboard);
        const hid_layout_description &layout = *surface.interface->layout;
        const char *title_start = surface.device->label.data();
        const f32 title_width = ImGui::CalcTextSize(title_start, title_start + surface.device->label.size()).x + 40;
        const f32 window_width = std::max(layout.width * unit + style.WindowPadding.x * 2, title_width);
        const f32 window_height = layout.height * unit + style.WindowPadding.y * 2 + ImGui::GetFrameHeight();
        if (x > 20 && x + window_width > viewport.x - 20) {
            x = 20;
            y += row_height + spacing;
            row_height = 0;
        }
        const ImVec2 position{x, y};
        const std::string window_id =
            "keyboard_catalog_" + std::string(surface.device->id.value) + "_" + std::string(surface.interface->id.value);
        render_catalog_keyboard_layout(*surface.interface, keyboard, 1, window_id, surface.device->label, &position);
        x += window_width + spacing;
        row_height = std::max(row_height, window_height);
    }
}
#endif

bool render_virtual_inputs(full_system *fsys, bool show, bool show_controller, bool show_keyboard) {
    if (!show || !fsys || !fsys->sys) return true;
    if (show_controller) {
        render_catalog_controller_surfaces(fsys);
        render_catalog_lightgun_surfaces(fsys);
        render_catalog_auxiliary_displays(fsys);
    }
    bool keyboard_open = true;
    if (show_keyboard) render_catalog_keyboard_surfaces(fsys, &keyboard_open);
    return keyboard_open;
}
