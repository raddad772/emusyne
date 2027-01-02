#include "folder_disc.h"
#include "console_ui.h"

#include "host_memory.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <climits>
#include <ctime>
#include <filesystem>
#include <iterator>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include <SDL3/SDL.h>
#include "imgui.h"
#include "imgui_internal.h"
#include "tinyfiledialogs.h"
#include "ui_script.h"
#include "folder_dialog.h"
#include "xbox360_console_setup.h"
#include "launch_extension.h"
#include "xbox360_game_content.h"

#include "application.h"
#include "emusyne_build_config.h"
#include "render/vk_context.h"
#include "gamepad_input.h"
#include "input_layers.h"
#include "virtual_input.h"
#include "helpers/hardware_catalog.h"
#include "helpers/hardware_configuration.h"
#include "helpers/sys_interface.h"
#include "app_trace.h"
#include "audio_ui_strings.h"
#include "audio_signal_diagram.h"

namespace {

// Laid out for the Steam Deck's 1280x800 and scaled to the window from there.
constexpr float DESIGN_HEIGHT = 800.0f;

constexpr ImU32 rgba(int r, int g, int b, int a = 255) { return IM_COL32(r, g, b, a); }
const ImU32 COL_BACKGROUND = rgba(14, 16, 20);
const ImU32 COL_PANEL = rgba(25, 28, 36);
const ImU32 COL_PANEL_FOCUS = rgba(38, 43, 56);
const ImU32 COL_TEXT = rgba(232, 234, 240);
const ImU32 COL_DIM = rgba(138, 144, 160);

// Each family's color (the tiles, the focus marks and the headings of its screens), the other names the
// search finds it by, '|' between them (its label, its models' and its maker's are found too), and whether it
// is heavy (family_scan_pauses).
struct family_look { std::string_view id; ImVec4 color; std::string_view synonyms; bool heavy{}; };
constexpr ImVec4 default_family_color{0.30f, 0.58f, 0.98f, 1};
constexpr family_look family_looks[] = {
    {"xbox", {0.42f, 0.74f, 0.27f, 1}, "xbox|og xbox|original xbox", true},
    {"xbox360", default_family_color, "x360|xbox 360|360", true},
    {"dreamcast", {0.95f, 0.52f, 0.18f, 1}, "dc|dreamcast", true},
    {"genesis", {0.26f, 0.46f, 0.94f, 1}, "genesis|sega genesis|mega drive|megadrive|md"},
    {"sega_8bit", {0.22f, 0.60f, 0.88f, 1}, "sms|master system|sega master system|gg|game gear|mark iii|sega mark iii"},
    {"snes", {0.58f, 0.48f, 0.88f, 1}, "snes|super nes|super nintendo|super famicom|sfc"},
    {"nes", {0.86f, 0.26f, 0.26f, 1}, "nes|famicom|fc"},
    {"game_boy", {0.55f, 0.74f, 0.34f, 1}, "gb|gbc|game boy color"},
    {"game_boy_advance", {0.45f, 0.40f, 0.86f, 1}, "gba|game boy advance"},
    {"nintendo_ds", {0.66f, 0.68f, 0.76f, 1}, "nds|ds"},
    {"playstation", {0.36f, 0.50f, 0.86f, 1}, "ps1|psx|ps one|playstation"},
    {"tg16", {0.90f, 0.40f, 0.30f, 1}, "tg16|turbografx|turbografx 16|pc engine|pce"},
    {"neogeo", {0.85f, 0.70f, 0.25f, 1}, "neo geo|neogeo|aes|mvs"},
    {"pc", {0.55f, 0.60f, 0.66f, 1}, "pc|dos|ms dos|windows|win95|win98|ibm pc", true},
    {"mac", {0.72f, 0.72f, 0.74f, 1}, "mac|macintosh"},
    {"apple2", {0.42f, 0.68f, 0.40f, 1}, "apple 2|apple ii|apple iie|a2"},
    {"ngp", {0.80f, 0.60f, 0.30f, 1}, "ngp|ngpc|neo geo pocket color"},
    {"atari_2600", {0.82f, 0.36f, 0.20f, 1}, "vcs|2600|atari vcs"},
    {"c64", {0.46f, 0.42f, 0.78f, 1}, "c64|commodore"},
    {"zx_spectrum", {0.86f, 0.28f, 0.46f, 1}, "speccy|zx|spectrum"},
    {"pv1000", {0.32f, 0.66f, 0.70f, 1}, "pv1000|casio"},
    {"cosmac_vip", {0.74f, 0.34f, 0.34f, 1}, "chip8|chip 8|vip|cosmac"},
    {"galaksija", {0.40f, 0.66f, 0.52f, 1}, "galaksija"},
};
ImVec4 family_color(std::string_view id) {
    for (const family_look &e : family_looks)
        if (e.id == id) return e.color;
    return default_family_color;
}
// A heavy system (a JIT or the hypervisor, a big disc image): the game list scan waits while its game runs.
bool family_scan_pauses(std::string_view id) {
    for (const family_look &e : family_looks)
        if (e.id == id) return e.heavy;
    return false;
}
std::string_view family_synonyms(std::string_view id) {
    for (const family_look &e : family_looks)
        if (e.id == id) return e.synonyms;
    return {};
}
// A maker's color: one of its systems' (Nintendo's the NES's), else its first system's.
ImVec4 maker_color(std::string_view maker, const core_family_description &first) {
    struct entry { std::string_view maker, family; };
    static constexpr entry systems[] = {
        {"Apple", "mac"}, {"IBM", "pc"},       {"Microsoft", "xbox"}, {"NEC", "tg16"},
        {"Nintendo", "nes"}, {"Sega", "genesis"}, {"SNK", "neogeo"},   {"Sony", "playstation"},
    };
    for (const entry &e : systems)
        if (e.maker == maker) return family_color(e.family);
    return family_color(first.id.value);
}
const ImU32 COL_STAR = rgba(245, 198, 64);
ImU32 scaled(ImVec4 c, float k, float alpha = 1.0f) {
    return ImGui::ColorConvertFloat4ToU32({c.x * k, c.y * k, c.z * k, alpha});
}

// A favorite's mark: a five-pointed star around `c`, `r` from its middle to a point; filled, or its outline.
void draw_star(ImDrawList *dl, ImVec2 c, float r, ImU32 color, bool filled, float thickness) {
    ImVec2 points[10];
    for (int i = 0; i < 10; ++i) {
        const float angle = -IM_PI * 0.5f + static_cast<float>(i) * IM_PI / 5.0f;
        const float reach = i % 2 ? r * 0.42f : r;
        points[i] = {c.x + std::cos(angle) * reach, c.y + std::sin(angle) * reach};
    }
    if (filled) dl->AddConcavePolyFilled(points, 10, color);
    else dl->AddPolyline(points, 10, color, ImDrawFlags_Closed, thickness);
}
// The letter strip's mark for the games played lately: a clock face.
void draw_clock(ImDrawList *dl, ImVec2 c, float r, ImU32 color, float thickness) {
    dl->AddCircle(c, r, color, 0, thickness);
    dl->AddLine(c, {c.x, c.y - r * 0.62f}, color, thickness);
    dl->AddLine(c, {c.x + r * 0.48f, c.y}, color, thickness);
}

bool ci_equal(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
    });
}

ImVec2 text_size(float size, const char *text, float wrap = 0.0f) {
    return ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, wrap, text);
}
void text(ImDrawList *dl, float size, ImVec2 at, ImU32 color, const char *t, float wrap = 0.0f) {
    dl->AddText(ImGui::GetFont(), size, at, color, t, nullptr, wrap);
}
// Text cut to `width` with an ellipsis.
void text_fit(ImDrawList *dl, float size, ImVec2 at, ImU32 color, const std::string &t, float width) {
    if (text_size(size, t.c_str()).x <= width) { text(dl, size, at, color, t.c_str()); return; }
    std::string cut = t;
    while (!cut.empty() && text_size(size, (cut + "…").c_str()).x > width) cut.pop_back();
    text(dl, size, at, color, (cut + "…").c_str());
}

// A controller button's mark in a hint: a face button's letter in a circle, else its name in a pill.
float button_mark_width(float s, const char *button) {
    const bool face = button[0] && !button[1];
    return face ? 24 * s : text_size(15 * s, button).x + 14 * s;
}
float draw_button_mark(ImDrawList *dl, ImVec2 at, float s, const char *button) {
    const float h = 24 * s, font = 15 * s;
    const bool face = button[0] && !button[1];
    ImU32 fill = rgba(70, 76, 92);
    if (face) {
        switch (button[0]) {
        case 'A': fill = rgba(70, 160, 80); break;
        case 'B': fill = rgba(200, 70, 70); break;
        case 'X': fill = rgba(60, 120, 210); break;
        case 'Y': fill = rgba(210, 170, 50); break;
        }
    }
    const ImVec2 size = text_size(font, button);
    const float w = button_mark_width(s, button);
    dl->AddRectFilled(at, {at.x + w, at.y + h}, fill, h * 0.5f);
    text(dl, font, {at.x + (w - size.x) * 0.5f, at.y + (h - size.y) * 0.5f}, COL_TEXT, button);
    return w;
}

// A panel's hints, left to right from `at`, each one a button for the mouse; the one clicked, or -1.
int clickable_hints(ImDrawList *dl, ImVec2 at, float s, std::initializer_list<std::pair<const char *, const char *>> hints,
                    bool live) {
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = live && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    int chosen = -1, i = 0;
    float x = at.x;
    for (const auto &[button, what] : hints) {
        const float w = button_mark_width(s, button) + 8 * s + text_size(18 * s, what).x;
        const ImVec2 a{x - 10 * s, at.y - 7 * s}, b{x + w + 10 * s, at.y + 31 * s};
        const bool over = live && mouse.x >= a.x && mouse.x < b.x && mouse.y >= a.y && mouse.y < b.y;
        if (over) dl->AddRectFilled(a, b, COL_PANEL_FOCUS, 8 * s);
        x += draw_button_mark(dl, {x, at.y}, s, button) + 8 * s;
        text(dl, 18 * s, {x, at.y + 2 * s}, over ? COL_TEXT : COL_DIM, what);
        x += text_size(18 * s, what).x + 28 * s;
        if (over && click) chosen = i;
        ++i;
    }
    return chosen;
}

bool is_machine(std::string_view ext) { return ci_equal(ext, ".emachine"); }

// The games list's letter strip: where a name files, 0 under & (a symbol, or a letter beyond A-Z), 1 under #
// (a digit), 2 on under A to Z. Out of alphabetical order the strip has a place for the favorites and one for
// the games played lately ahead of the letters, and a saved machine never played files nowhere.
constexpr int strip_letters = 28;
constexpr int strip_favorites = strip_letters, strip_played = strip_letters + 1, strip_nowhere = -1;
std::string strip_label(int letter) {
    return letter == 0 ? "&" : letter == 1 ? "#" : std::string(1, static_cast<char>('A' + letter - 2));
}

// The search's every word somewhere in the name, case aside.
bool matches_search(std::string_view label, std::string_view search) {
    const auto same = [](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
    };
    for (size_t at = 0; at < search.size();) {
        const size_t end = std::min(search.find(' ', at), search.size());
        const std::string_view word = search.substr(at, end - at);
        if (!word.empty() && std::search(label.begin(), label.end(), word.begin(), word.end(), same) == label.end())
            return false;
        at = end + 1;
    }
    return true;
}

// A name as the search of every system's games matches it: lower case, punctuation gone ("Spider-Man":
// spiderman, "Godfather, The": godfather the), a run of spaces one.
std::string fold_name(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (const char ch : name) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c >= 0x80) out += ch;
        else if (std::isalnum(c)) out += static_cast<char>(std::tolower(c));
        else if ((c == ' ' || c == '_') && !out.empty() && out.back() != ' ') out += ' ';
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}
std::string without_spaces(std::string_view folded) {
    std::string out;
    out.reserve(folded.size());
    for (const char c : folded)
        if (c != ' ') out += c;
    return out;
}
// The folded query's every word in the folded name, in any order (so "the godfather" finds "Godfather, The"),
// or the query without its spaces in the name without its ("spiderman" finds "Spider Man").
bool folded_match(std::string_view name, std::string_view name_compact, std::string_view query,
                  std::string_view query_compact) {
    bool all = true;
    for (size_t at = 0; at < query.size() && all;) {
        const size_t end = std::min(query.find(' ', at), query.size());
        all = end == at || name.find(query.substr(at, end - at)) != std::string_view::npos;
        at = end + 1;
    }
    return all || name_compact.find(query_compact) != std::string_view::npos;
}

// A system found by the search: the folded query's every word the start of a word of the folded name ("sup ni"
// finds "super nintendo"), or the query without its spaces the start of the name without its ("chip 8": chip8).
bool system_name_match(std::string_view name, std::string_view name_compact, std::string_view query,
                       std::string_view query_compact) {
    bool all = true;
    for (size_t at = 0; at < query.size() && all;) {
        const size_t end = std::min(query.find(' ', at), query.size());
        const std::string_view word = query.substr(at, end - at);
        all = word.empty();
        for (size_t from = name.find(word); !all && from != std::string_view::npos; from = name.find(word, from + 1))
            all = from == 0 || name[from - 1] == ' ';
        at = end + 1;
    }
    return all || name_compact.starts_with(query_compact);
}

// The search's on-screen keyboard, for a controller (and the mouse, or a touch): its keys by row, each at a
// place and of a width in key widths, typing its character or acting.
enum class osk_action { type, space, erase, clear };
struct osk_key {
    char label[8];
    char ch;
    int row;
    float x, w;
    osk_action action;
};
constexpr float osk_columns = 10.0f;
const std::vector<osk_key> &osk_keys() {
    static const std::vector<osk_key> keys = [] {
        std::vector<osk_key> k;
        const char *const rows[] = {"1234567890", "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM"};
        const float indent[] = {0.0f, 0.0f, 0.5f, 0.0f};
        for (int r = 0; r < 4; ++r)
            for (int i = 0; rows[r][i]; ++i)
                k.push_back({{rows[r][i], 0}, rows[r][i], r, indent[r] + static_cast<float>(i), 1.0f, osk_action::type});
        k.push_back({"Delete", 0, 3, 7.0f, 3.0f, osk_action::erase});
        k.push_back({"Space", 0, 4, 0.0f, 6.0f, osk_action::space});
        k.push_back({"Clear", 0, 4, 6.0f, 4.0f, osk_action::clear});
        return k;
    }();
    return keys;
}
// The key a direction leads to from `from` (dx -1/1 along its row, dy -1/1 to the row above or below, the key
// nearest under its middle), or -1 for none.
int osk_step(int from, int dx, int dy) {
    const std::vector<osk_key> &keys = osk_keys();
    const osk_key &here = keys[static_cast<size_t>(from)];
    const float middle = here.x + here.w * 0.5f;
    int best = -1;
    float best_d = 1e9f;
    for (int i = 0; i < static_cast<int>(keys.size()); ++i) {
        const osk_key &k = keys[static_cast<size_t>(i)];
        float d;
        if (dx) {
            if (k.row != here.row || (dx > 0 ? k.x <= here.x : k.x >= here.x)) continue;
            d = std::fabs(k.x - here.x);
        } else {
            if (k.row != here.row + dy) continue;
            d = std::fabs(k.x + k.w * 0.5f - middle);
        }
        if (d < best_d) { best_d = d; best = i; }
    }
    return best;
}

// A game's stick and trigger dead zones step by this much (percent).
constexpr int dead_zone_step = 5;
// The options a family's quick menu starts with: the Xbox's DSPs, which a slow computer turns off first, and
// how its disc loads.
const char *first_quick_options(std::string_view family) {
    return family == "xbox" ? "xbox_dsp_emulation,chd_mode" : "";
}

// The Hotkeys page's hotkeys, in the full GUI's Hotkeys page's order, and what each does.
struct hotkey_action { hotkey id; const char *label, *help; };
constexpr hotkey_action hotkey_actions[] = {
    {hotkey::fast_forward, "Fast-forward", "Runs the game at the fast-forward speed (Other settings) while it is held."},
    {hotkey::fast_forward_toggle, "Fast-forward on/off", "Fast-forwards until it is pressed again, or the game is left."},
    {hotkey::fullscreen, "Fullscreen", "Fullscreen, or in a window."},
    {hotkey::console_menu, "Menu", "Opens this menu over a game. Under the full GUI it leaves fullscreen."},
    {hotkey::pause, "Play / pause", "Pauses the game, or plays it again."},
    {hotkey::save_state, "Save state", "Saves the game to the state slot the menu shows."},
    {hotkey::load_state, "Load state", "Loads the game from the state slot the menu shows."},
    {hotkey::prev_slot, "Previous slot", "The state slot before."},
    {hotkey::next_slot, "Next slot", "The next state slot."},
    {hotkey::screenshot, "Screenshot", "Saves the game's picture."},
    {hotkey::release_mouse_capture, "Release mouse capture", "Gives a mouse the game captured back to this computer."},
    {hotkey::begin_keyboard_capture, "Begin keyboard capture", "Gives the keyboard to a system that has one."},
    {hotkey::toggle_mouse_capture, "Mouse capture", "Gives the mouse to the game, or takes it back."},
    {hotkey::toggle_input_capture, "Keyboard and mouse capture", "Gives the keyboard and the mouse to the game, or takes both back."},
    {hotkey::recenter_head_tracking, "Recenter head tracking", "Spatial audio's head tracking: the way you face is ahead."},
    {hotkey::perf_overlay, "Performance overlay",
     "Turns the performance overlay on or off. What it shows is the menu's Performance numbers and Frame-time graph."},
    {hotkey::inspector_capture_1, "Render Inspector: 1 frame",
     "An Xbox or Xbox 360 game: saves the next frame it draws for the Render Inspector, in the inspector folder. For reports of "
     "what looks wrong."},
    {hotkey::inspector_capture_3, "Render Inspector: 3 frames", "The same, for the next 3 frames."},
    {hotkey::mic_toggle, "Microphone on/off",
     "Every microphone (a voice device's, such as the Xbox Communicator's) on or off."},
    {hotkey::push_to_talk, "Push to talk",
     "With the microphone in Push-to-talk mode, every microphone sends sound while this is held, silence otherwise."},
    {hotkey::exit, "Exit",
     "Closes the game, its saves written, and then Emusyne. For starting games from another program, with a controller."},
};
const hotkey_action *find_hotkey_action(hotkey id) {
    for (const hotkey_action &h : hotkey_actions)
        if (id == h.id) return &h;
    return nullptr;
}
// A hotkey as a row shows it.
std::string hotkey_name(const key_combination &b) { return b.is_none() ? "None" : b.display_name(); }
// A light gun's button (hotkey::lg_*), or null.
const lightgun_button *find_lightgun_button(hotkey id) {
    for (const lightgun_button &b : lightgun_buttons)
        if (id == b.id) return &b;
    return nullptr;
}
// The binding a Hotkeys row shows: a light gun's button takes its default mouse button while unbound.
key_combination row_binding(const AppSettings &settings, hotkey id) {
    return find_lightgun_button(id) ? settings.get_lightgun_binding(id) : settings.get(id);
}

// The rect the screens fill: the window, or below the menu bar under the full GUI.
struct view_rect { ImVec2 Pos, Size; };
view_rect screen_rect(bool full_gui) {
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    return full_gui ? view_rect{vp->WorkPos, vp->WorkSize} : view_rect{vp->Pos, vp->Size};
}

void request_quit() {
    SDL_Event quit{};
    quit.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&quit);
}

} // namespace

bool family_called(std::string_view family_id, std::string_view name) {
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    std::string_view rest = family_synonyms(family_id);
    while (!rest.empty()) {
        const size_t bar = rest.find('|');
        const std::string_view one = rest.substr(0, bar);
        if (one.size() == name.size() && std::equal(one.begin(), one.end(), name.begin(),
                                                     [&](char a, char b) { return lower(a) == lower(b); }))
            return true;
        if (bar == std::string_view::npos) break;
        rest.remove_prefix(bar + 1);
    }
    return false;
}

bool console_ui::opens_full_gui(imgui_emusyne_app &app) { return app.settings.get_console_value("interface") == "desktop"; }
// Fullscreen on or off: this interface's Window setting (Other settings'), or under the full GUI the
// desktop's own. The menu's Fullscreen and the Fullscreen hotkey both come here.
void console_ui::toggle_fullscreen(imgui_emusyne_app &app) {
    const bool full = !app.fullscreen_mode;
    if (active) {
        windowed = !full;
        app.settings.set_console_value("windowed", windowed ? "1" : "0");
    } else {
        app.settings.set_fullscreen(full);
    }
    app.fullscreen_mode = full;
}
bool console_ui::opens_windowed(imgui_emusyne_app &app) { return app.settings.get_console_value("windowed") == "1"; }
void console_ui::set_full_gui(imgui_emusyne_app &app, bool on) {
    app.settings.set_console_value("interface", on ? "desktop" : "console");
    active = !on;
    if (on) {
        app.fullscreen_mode = app.settings.get_fullscreen();
    } else {
        windowed = windowed || opens_windowed(app);
        app.fullscreen_mode = !windowed;
    }
}

bool console_ui::shows_system(jsm::systems system) const {
    if (!family) return false;
    for (const core_mode_description &mode : family->modes)
        if (mode.system == system) return true;
    return false;
}

bool console_ui::set_scope(std::string_view name) {
    hardware_catalog &catalog = get_hardware_catalog();
    const core_family_description *f = catalog.find_core_family({name});
    if (!f) {
        f = catalog.find_core_family_for_mode({name});
        if (f) scope_mode = std::string(name);
    }
    if (!f) {
        std::fprintf(stderr, "--system: no system or model is named %.*s. Systems:", static_cast<int>(name.size()),
                     name.data());
        for (const core_family_description *each : catalog.core_families())
            std::fprintf(stderr, " %.*s", static_cast<int>(each->id.value.size()), each->id.value.data());
        std::fprintf(stderr, "\n");
        return false;
    }
    scope = family = f;
    current = screen::games;
    return true;
}

std::string console_ui::window_title(imgui_emusyne_app &app, std::string fallback) const {
    if (!scope) return fallback;
    const std::string title = app.family_window_title(*scope);
    if (app.fsys && !app.fsys->display_name().empty()) return app.fsys->display_name() + " — " + title;
    return title;
}

console_ui::nav_input console_ui::read_nav(bool keyboard, bool letters_type) {
    nav_input n;
    bool dir[4]{};
    bool key_used = false;
    if (keyboard) {
        const auto pressed = [&](ImGuiKey key) { const bool p = ImGui::IsKeyPressed(key, false); key_used |= p; return p; };
        dir[0] = ImGui::IsKeyDown(ImGuiKey_UpArrow);
        dir[1] = ImGui::IsKeyDown(ImGuiKey_DownArrow);
        dir[2] = ImGui::IsKeyDown(ImGuiKey_LeftArrow);
        dir[3] = ImGui::IsKeyDown(ImGuiKey_RightArrow);
        key_used |= dir[0] || dir[1] || dir[2] || dir[3];
        // Typing into the search: its characters (Space, Backspace and the letters) are its own.
        const bool typing = search_typing || library_typing;
        letters_type |= typing;
        n.accept = pressed(ImGuiKey_Enter) || pressed(ImGuiKey_KeypadEnter) || (!typing && pressed(ImGuiKey_Space));
        n.back = pressed(ImGuiKey_Escape) || (!typing && pressed(ImGuiKey_Backspace));
        const bool shift = ImGui::IsKeyDown(ImGuiMod_Shift);
        const bool tab = pressed(ImGuiKey_Tab);
        n.tab_prev = pressed(ImGuiKey_PageUp) || (tab && shift) || (!letters_type && pressed(ImGuiKey_Q));
        n.tab_next = pressed(ImGuiKey_PageDown) || (tab && !shift) || (!letters_type && pressed(ImGuiKey_E));
        n.alt = pressed(ImGuiKey_F5) || (!letters_type && pressed(ImGuiKey_R));
        n.alt2 = ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_O) || (!letters_type && pressed(ImGuiKey_F));
        n.search = !typing && (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_F) || pressed(ImGuiKey_Slash));
        n.favorite = ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_D);
        n.sort = ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_J);
        n.content = ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_U) || ImGui::IsKeyChordPressed(ImGuiMod_Shift | ImGuiKey_F10) ||
                    ImGui::IsKeyPressed(ImGuiKey_Menu, false);
        key_used |= n.alt2 || n.search || n.favorite || n.sort || n.content;
    }
    bool pad_used = false;
    for (int p = 0; p < gp::count(); ++p) {
        const bool up = gp::button_idx(p, SDL_GAMEPAD_BUTTON_DPAD_UP) || gp::axis_idx(p, SDL_GAMEPAD_AXIS_LEFTY) < -0.5f;
        const bool down = gp::button_idx(p, SDL_GAMEPAD_BUTTON_DPAD_DOWN) || gp::axis_idx(p, SDL_GAMEPAD_AXIS_LEFTY) > 0.5f;
        const bool left = gp::button_idx(p, SDL_GAMEPAD_BUTTON_DPAD_LEFT) || gp::axis_idx(p, SDL_GAMEPAD_AXIS_LEFTX) < -0.5f;
        const bool right = gp::button_idx(p, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || gp::axis_idx(p, SDL_GAMEPAD_AXIS_LEFTX) > 0.5f;
        dir[0] |= up;
        dir[1] |= down;
        dir[2] |= left;
        dir[3] |= right;
        const auto pressed = [&](int button) { const bool b = gp::button_pressed_idx(p, button); pad_used |= b; return b; };
        pad_used |= up || down || left || right;
        n.accept |= pressed(SDL_GAMEPAD_BUTTON_SOUTH);
        n.back |= pressed(SDL_GAMEPAD_BUTTON_EAST);
        n.alt |= pressed(SDL_GAMEPAD_BUTTON_WEST);
        n.alt2 |= pressed(SDL_GAMEPAD_BUTTON_NORTH);
        n.tab_prev |= pressed(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
        n.tab_next |= pressed(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
        n.search |= pressed(SDL_GAMEPAD_BUTTON_BACK);
        n.favorite |= pressed(SDL_GAMEPAD_BUTTON_START);
        n.sort |= pressed(SDL_GAMEPAD_BUTTON_RIGHT_STICK);
        n.content |= pressed(SDL_GAMEPAD_BUTTON_LEFT_STICK);
        // A trigger pulled past halfway (each pull once).
        const bool lt = gp::axis_idx(p, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 0.5f, rt = gp::axis_idx(p, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 0.5f;
        if (p < 8) {
            n.letter_prev |= lt && !(trigger_was[p] & 1);
            n.letter_next |= rt && !(trigger_was[p] & 2);
            trigger_was[p] = (lt ? 1 : 0) | (rt ? 2 : 0);
        }
        pad_used |= n.letter_prev || n.letter_next;
    }
    if (scripted_any) {
        dir[0] |= scripted.up;
        dir[1] |= scripted.down;
        dir[2] |= scripted.left;
        dir[3] |= scripted.right;
        n.accept |= scripted.accept;
        n.back |= scripted.back;
        n.alt |= scripted.alt;
        n.alt2 |= scripted.alt2;
        n.tab_prev |= scripted.tab_prev;
        n.tab_next |= scripted.tab_next;
        n.search |= scripted.search;
        n.favorite |= scripted.favorite;
        n.sort |= scripted.sort;
        n.content |= scripted.content;
        n.letter_prev |= scripted.letter_prev;
        n.letter_next |= scripted.letter_next;
        pad_used = true;
        scripted = {};
        scripted_any = false;
    }
    // A held direction moves once, then repeats after a pause. Read twice in a frame, by the page and then by the panel over it
    // (show_app_notice), a move is both readers': the page lets go of its own while a panel has the buttons.
    const double now = ImGui::GetTime();
    const bool again = std::exchange(moves_read_at, ImGui::GetFrameCount()) == ImGui::GetFrameCount();
    bool *out[4] = {&n.up, &n.down, &n.left, &n.right};
    for (int d = 0; d < 4; ++d) {
        bool move = again && moved[d];
        if (dir[d] && !held[d]) { move = true; repeat_at[d] = now + 0.35; }
        else if (dir[d] && now >= repeat_at[d]) { move = true; repeat_at[d] = now + 0.07; }
        held[d] = dir[d];
        *out[d] = moved[d] = move;
    }
    // The keys or a controller moving the focus: the view follows it again.
    if (n.up || n.down || n.left || n.right || n.letter_prev || n.letter_next || n.tab_prev || n.tab_next) wheel_view = false;
    // The mouse: moving it focuses what it is over, its back button goes back, a right click steps a setting
    // back, and a hint it clicked last frame is that hint's button.
    const ImGuiIO &io = ImGui::GetIO();
    const bool mouse_valid = ImGui::IsMousePosValid();
    mouse_moved = mouse_valid && mouse_known && (io.MousePos.x != mouse_was_x || io.MousePos.y != mouse_was_y);
    mouse_known = mouse_valid;
    mouse_was_x = io.MousePos.x;
    mouse_was_y = io.MousePos.y;
    n.back |= ImGui::IsMouseClicked(3);
    n.step_back = ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    if (mouse_moved || ImGui::IsMouseClicked(ImGuiMouseButton_Left) || io.MouseWheel != 0.0f) key_used = true;
    n.accept |= clicked.accept;
    n.back |= clicked.back;
    n.alt |= clicked.alt;
    n.alt2 |= clicked.alt2;
    n.tab_prev |= clicked.tab_prev;
    n.tab_next |= clicked.tab_next;
    n.search |= clicked.search;
    n.favorite |= clicked.favorite;
    n.sort |= clicked.sort;
    n.content |= clicked.content;
    clicked = {};
    if (pad_used) keys_last = false;
    else if (key_used) keys_last = true;
    // The Hotkeys page waits for an input: it is the hotkey's. The wait ends on its own, whatever page shows.
    if (waits != wait_for::nothing && ImGui::GetTime() >= binding_until) waits = wait_for::nothing;
    if (waits != wait_for::nothing) n = {};
    return n;
}

bool console_ui::script_pad(std::string_view button) {
    nav_input &n = scripted;
    if (button == "a") n.accept = true;
    else if (button == "b") n.back = true;
    else if (button == "x") n.alt = true;
    else if (button == "y") n.alt2 = true;
    else if (button == "l1") n.tab_prev = true;
    else if (button == "r1") n.tab_next = true;
    else if (button == "lt") n.letter_prev = true;
    else if (button == "rt") n.letter_next = true;
    else if (button == "view") n.search = true;
    else if (button == "menu") n.favorite = true;
    else if (button == "r3") n.sort = true;
    else if (button == "l3") n.content = true;
    else if (button == "up") n.up = true;
    else if (button == "down") n.down = true;
    else if (button == "left") n.left = true;
    else if (button == "right") n.right = true;
    else return false;
    scripted_any = true;
    return true;
}

void console_ui::read_wheel() {
    const ImGuiIO &io = ImGui::GetIO();
    wheel = mouse_here ? io.MouseWheel : 0.0f;
    wheel_h = mouse_here ? io.MouseWheelH : 0.0f;
}

void console_ui::scroll_view(int id, float notches, float &scroll, float follow, float most, float step, float ease) {
    if (wheel_list != id) {
        wheel_list = id;
        wheel_view = bar_drag = false;
    }
    most = std::max(0.0f, most);
    if (notches != 0.0f) {
        if (!wheel_view) wheel_target = scroll;
        wheel_view = true;
        wheel_target -= notches * step;
    }
    wheel_target = std::clamp(wheel_target, 0.0f, most);
    const float target = wheel_view ? wheel_target : follow;
    scroll += (target - scroll) * std::min(1.0f, ImGui::GetIO().DeltaTime * ease);
}

void console_ui::scroll_bar(ImDrawList *dl, float s, int id, float x, float y0, float y1, float content, float &scroll,
                            unsigned int accent) {
    const float view = y1 - y0, most = content - view;
    if (wheel_list != id) {
        wheel_list = id;
        wheel_view = bar_drag = false;
    }
    if (most <= 1.0f) { bar_drag = false; return; }
    const float w = 6 * s, thumb = std::max(36 * s, view * view / content), room = view - thumb;
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool over = mouse_here && mouse.x >= x - 12 * s && mouse.x < x + w + 12 * s && mouse.y >= y0 && mouse.y < y1;
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        bar_drag = false;
    } else if (over && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        const float top = y0 + room * std::clamp(scroll / most, 0.0f, 1.0f);
        bar_drag = true;
        bar_grab = mouse.y >= top && mouse.y < top + thumb ? mouse.y - top : thumb * 0.5f;
    }
    if (bar_drag) {
        wheel_view = true;
        wheel_target = scroll = std::clamp((mouse.y - bar_grab - y0) / room * most, 0.0f, most);
    }
    const float top = y0 + room * std::clamp(scroll / most, 0.0f, 1.0f);
    dl->AddRectFilled({x, y0}, {x + w, y1}, rgba(255, 255, 255, 14), w * 0.5f);
    dl->AddRectFilled({x, top}, {x + w, top + thumb}, over || bar_drag ? accent : rgba(255, 255, 255, 70), w * 0.5f);
}

const char *console_ui::hint_key(const char *button, bool games_keys) const {
    if (!keys_last && gp::count() > 0) return button; // no controller: the keys from the start
    const std::string_view b(button);
    if (current == screen::search_all && b == "X") return "Backspace"; // the letters type the search
    if (current == screen::search_all && b == "Y") return "Space";
    if (b == "A") return "Enter";
    if (b == "B") return "Esc";
    if (b == "X") return games_keys ? "F5" : "R";
#if defined(__APPLE__)
    if (b == "Y") return games_keys ? "Cmd+O" : "F";
    if (b == "Menu") return "Cmd+D";
    if (b == "R3") return "Cmd+J";
    if (b == "L3") return "Cmd+U";
#else
    if (b == "Y") return games_keys ? "Ctrl+O" : "F";
    if (b == "Menu") return "Ctrl+D";
    if (b == "R3") return "Ctrl+J";
    if (b == "L3") return "Ctrl+U";
#endif
    if (b == "L1") return "PgUp";
    if (b == "R1") return "PgDn";
    if (b == "View") return "/";
    return button;
}

void console_ui::press_hint(const char *button) {
    const std::string_view b(button);
    if (b == "A") clicked.accept = true;
    else if (b == "B") clicked.back = true;
    else if (b == "X") clicked.alt = true;
    else if (b == "Y") clicked.alt2 = true;
    else if (b == "L1") clicked.tab_prev = true;
    else if (b == "R1") clicked.tab_next = true;
    else if (b == "View") clicked.search = true;
    else if (b == "Menu") clicked.favorite = true;
    else if (b == "R3") clicked.sort = true;
    else if (b == "L3") clicked.content = true;
}

// The search takes the keys: SDL's text (a Steam Deck shows its keyboard), and `typed` the letter or digit
// that started it, which came before the text did.
void console_ui::start_search(bool typed) {
    search_typing = true;
    in_strip = false;
    start_text(search, typed);
}

void console_ui::start_text(std::string &into, bool typed) {
    SDL_Window *window = SDL_GetKeyboardFocus();
    const bool text_was_on = window && SDL_TextInputActive(window);
    search_skip_text = !typed && text_was_on;
    if (window && !text_was_on) SDL_StartTextInput(window);
    if (!typed || text_was_on) return; // its character is in this frame's text
    const bool shift = ImGui::IsKeyDown(ImGuiMod_Shift);
    for (int k = ImGuiKey_A; k <= ImGuiKey_Z; ++k)
        if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(k), false))
            into += static_cast<char>((shift ? 'A' : 'a') + (k - ImGuiKey_A));
    for (int k = ImGuiKey_0; k <= ImGuiKey_9; ++k)
        if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(k), false)) into += static_cast<char>('0' + (k - ImGuiKey_0));
}

void console_ui::stop_search() {
    search_typing = false;
    stop_text();
}

void console_ui::stop_text() {
    if (SDL_Window *window = SDL_GetKeyboardFocus(); window && SDL_TextInputActive(window) && !ImGui::GetIO().WantTextInput)
        SDL_StopTextInput(window);
}

std::vector<const core_mode_description *> console_ui::offered_modes(imgui_emusyne_app &app,
                                                                     const core_family_description &f) const {
    // A launch for one system (--system) offers it whether or not it is among the chosen systems.
    const bool launched_for = &f == scope && !scope_auto;
    std::vector<const core_mode_description *> modes;
    for (const core_mode_description &mode : f.modes)
        if (launched_for ? app.mode_available(mode) : app.mode_offered(mode)) modes.push_back(&mode);
    return modes;
}

std::vector<const core_family_description *> console_ui::offered_families(imgui_emusyne_app &app) const {
    if (scope) return {scope};
    std::vector<const core_family_description *> families;
    for (const core_family_description *f : get_hardware_catalog().core_families())
        if (!offered_modes(app, *f).empty()) families.push_back(f);
    return families;
}

const core_mode_description *console_ui::model(imgui_emusyne_app &app, const core_family_description &f) const {
    const auto modes = offered_modes(app, f);
    if (modes.empty()) return nullptr;
    std::string chosen = app.settings.get_console_value(("model." + std::string(f.id.value)).c_str());
    if (scope == &f && !scope_mode.empty()) chosen = scope_mode;
    for (const core_mode_description *mode : modes)
        if (mode->id.value == chosen) return mode;
    return modes.front();
}

static std::vector<std::string> games_folders(imgui_emusyne_app &app, const core_family_description &f) {
    std::vector<jsm::systems> systems;
    for (const core_mode_description &mode : f.modes) systems.push_back(mode.system);
    return app.settings.games_folders(f.id.value, systems);
}

static void set_games_folders(imgui_emusyne_app &app, const core_family_description &f,
                              const std::vector<std::string> &folders) {
    std::string list;
    for (const std::string &folder : folders) list += (list.empty() ? "" : "|") + folder;
    const std::string id(f.id.value);
    app.settings.set_console_value(("folders." + id).c_str(), list.empty() ? "|" : list.c_str());
    // An earlier version reads the first.
    app.settings.set_console_value(("folder." + id).c_str(), folders.empty() ? "" : folders.front().c_str());
}

// The first of them: where a file dialog starts, and the Xbox's saves look for .zip files.
static std::string games_folder(imgui_emusyne_app &app, const core_family_description &f) {
    std::vector<std::string> folders = games_folders(app, f);
    return folders.empty() ? std::string() : std::move(folders.front());
}

std::vector<console_ui::game_entry> &console_ui::games(imgui_emusyne_app &app, const core_family_description &f,
                                                       bool rescan) {
    // The list as the scan's thread last gave it (empty until it has), asked for the first time it is wanted.
    const std::string id(f.id.value);
    auto found = std::find(scanned_family_ids.begin(), scanned_family_ids.end(), id);
    if (found == scanned_family_ids.end()) {
        scanned_family_ids.push_back(id);
        scanned_games.emplace_back();
        found = std::prev(scanned_family_ids.end());
        ask_scan(app, f, rescan);
    } else if (rescan) {
        ask_scan(app, f, true);
    }
    return scanned_games[static_cast<size_t>(found - scanned_family_ids.begin())];
}

void console_ui::ask_scan(imgui_emusyne_app &app, const core_family_description &f, bool rescan) {
    if (!scanner) {
        // Beside the settings.
        const std::filesystem::path ini(app.settings.ini_path());
        scanner = std::make_unique<library_scanner>((ini.parent_path() / "console_library.txt").string());
        scanner->set_paused(scan_hold);
    }
    library_request request;
    request.family_id = std::string(f.id.value);
    request.folders = games_folders(app, f);
    request.modes = offered_modes(app, f);
    request.chosen = model(app, f);
    for (const auto &entry : app.settings.get_recent_machines()) request.machines.push_back(entry.path);
    if (std::any_of(request.modes.begin(), request.modes.end(),
                    [](const core_mode_description *m) { return m->system == jsm::systems::XBOX; })) {
        request.xbox_disks.push_back(app.settings.get_xbox_hard_disk());
        request.xbox_disks.push_back(imgui_emusyne_app::own_xbox_machine_path(app.settings));
    }
    request.rescan = rescan;
    if (std::find(scans_pending.begin(), scans_pending.end(), request.family_id) == scans_pending.end())
        scans_pending.push_back(request.family_id);
    scanner->request(std::move(request));
}

void console_ui::take_scans(imgui_emusyne_app &app) {
    // Every offered system's list asked for once (again when the chosen systems change): the home and the search
    // have them all, scanned while nothing waits on them.
    if (scans_asked_systems != app.settings.systems_revision()) {
        scans_asked_systems = app.settings.systems_revision();
        for (const core_family_description *f : offered_families(app)) games(app, *f);
    }
    scans_taken.clear();
    scanner->take(scans_taken);
    for (library_result &r : scans_taken) {
        auto found = std::find(scanned_family_ids.begin(), scanned_family_ids.end(), r.family_id);
        if (found == scanned_family_ids.end()) continue;
        scanned_games[static_cast<size_t>(found - scanned_family_ids.begin())] = std::move(r.games);
        scans_pending.erase(std::remove(scans_pending.begin(), scans_pending.end(), r.family_id), scans_pending.end());
        ++scan_count;
        if (r.rescanned && family && r.family_id == family->id.value && current == screen::games) {
            const size_t n = scanned_games[static_cast<size_t>(found - scanned_family_ids.begin())].size();
            show_toast(n ? "Games folders scanned: " + std::to_string(n) + (n == 1 ? " game" : " games") : "No games found");
        }
    }
}

bool console_ui::scanning(const core_family_description &f) const {
    return std::find(scans_pending.begin(), scans_pending.end(), f.id.value) != scans_pending.end();
}

void console_ui::choose_folder(imgui_emusyne_app &app, const core_family_description &f) {
    std::vector<std::string> folders = games_folders(app, f);
    const std::string title = folders.empty() ? "Choose the folder your " + std::string(f.label) + " games are in"
                                              : "Add a folder of " + std::string(f.label) + " games";
    const std::string start = folders.empty() ? std::string() : folders.back();
    const char *picked = select_folder_dialog(title.c_str(), start.empty() ? nullptr : start.c_str());
    if (!picked || !picked[0]) return;
    std::string folder(picked);
    while (folder.size() > 1 && (folder.back() == '/' || folder.back() == '\\')) folder.pop_back();
    if (std::find(folders.begin(), folders.end(), folder) != folders.end()) {
        show_toast("Already listed: " + folder);
        return;
    }
    folders.push_back(folder);
    set_games_folders(app, f, folders);
    games(app, f, true);
    games_focus = 0;
    show_toast("Games folder added");
}

void console_ui::remove_folder(imgui_emusyne_app &app, const core_family_description &f, int index) {
    std::vector<std::string> folders = games_folders(app, f);
    if (index < 0 || index >= static_cast<int>(folders.size())) return;
    const std::string gone = folders[static_cast<size_t>(index)];
    folders.erase(folders.begin() + index);
    set_games_folders(app, f, folders);
    games(app, f, true);
    show_toast("Games folder removed: " + std::filesystem::path(gone).filename().string());
}

void console_ui::open_file(imgui_emusyne_app &app, const core_family_description &f) {
    namespace fs = std::filesystem;
    const std::string key = "file." + std::string(f.id.value);
    std::string start = app.settings.get_console_value(key.c_str());
    if (start.empty()) start = games_folder(app, f);
    const std::string title = std::string(f.label) + " game";
    // The dialog shows only the files the family's models run, and saved machines.
    const hardware_catalog &catalog = get_hardware_catalog();
    const auto modes = offered_modes(app, f);
    std::vector<std::string> patterns{"*.emachine"};
    for (const core_mode_description *mode : modes)
        for (const resource_reference_description &reference : mode->launch_resources)
            if (const resource_description *resource = catalog.find_resource(reference.device_type_id, reference.resource_id))
                for (std::string_view accepted : resource->accepted_file_extensions) {
                    std::string pattern = "*" + std::string(accepted);
                    if (std::find(patterns.begin(), patterns.end(), pattern) == patterns.end()) patterns.push_back(pattern);
                }
    std::vector<const char *> pattern_list;
    // (An Xbox 360 title's package has no extension of its own: every file is shown there.)
    if (std::find(patterns.begin(), patterns.end(), std::string("*") + xbox360_content::TITLE_EXTENSION) == patterns.end())
        for (const std::string &pattern : patterns) pattern_list.push_back(pattern.c_str());
    const std::string kinds = std::string(f.label) + " games";
    const char *picked = tinyfd_openFileDialog(title.c_str(), start.empty() ? nullptr : start.c_str(),
                                               static_cast<int>(pattern_list.size()), pattern_list.empty() ? nullptr : pattern_list.data(),
                                               kinds.c_str(), 0);
    if (!picked || !picked[0]) return;
    const fs::path path(picked);
    app.settings.set_console_value(key.c_str(), picked); // the dialog opens there next time
    const std::string ext = launch_extension(path);
    if (is_machine(ext)) {
        machine_bundle_manifest manifest;
        const bool ours = read_machine_bundle(picked, manifest) &&
            std::any_of(modes.begin(), modes.end(), [&](const core_mode_description *m) { return m->system == manifest.system; });
        if (ours) launch(app, {manifest.name, picked, "", manifest.system, true});
        else show_toast("Not a saved " + std::string(f.label));
        return;
    }
    // The chosen model when it takes the file, else the first of the family's that does (as the games list).
    const auto accepts = [&](const core_mode_description &mode) {
        return !mode.launch_resources.empty() && catalog.mode_accepts_file_extension(mode, ext);
    };
    const core_mode_description *chosen = model(app, f);
    const core_mode_description *runs = chosen && accepts(*chosen) ? chosen : nullptr;
    for (size_t m = 0; !runs && m < modes.size(); ++m)
        if (accepts(*modes[m])) runs = modes[m];
    if (!runs) { show_toast("The " + std::string(f.label) + " cannot run " + path.filename().string()); return; }
    // An Xbox 360 title's package: its own name.
    xbox360_game_content::title_package game;
    const bool packaged = xbox360_game_content::read_title_package(picked, game) && !game.name.empty();
    // A game's files in a folder: the folder's name, as the games list has it.
    const std::filesystem::path folder = runs->system == jsm::systems::XBOX || runs->system == jsm::systems::XBOX360 ? game_files_folder(path) : std::filesystem::path();
    launch(app, {packaged ? game.name : folder.empty() ? path.stem().string() : folder_game_name(folder, games_folders(app, f)), picked, "", runs->system, false});
}

// ── Orders and favorites ────────────────────────────────────────────────────────────────────────

namespace {

const char *sort_hint(console_ui::sort_mode mode) {
    switch (mode) {
    case console_ui::sort_mode::alphabetical: return "Sort: A to Z";
    case console_ui::sort_mode::favorites: return "Sort: Favorites";
    case console_ui::sort_mode::last_used: break;
    }
    return "Sort: Last used";
}

// A place in a used list (0 the most recent), or INT_MAX for one never used.
int used_rank(const std::vector<std::string> &used, std::string_view id) {
    const auto found = std::find(used.begin(), used.end(), id);
    return found == used.end() ? INT_MAX : static_cast<int>(found - used.begin());
}
bool listed(const std::vector<std::string> &list, std::string_view id) {
    return std::find(list.begin(), list.end(), id) != list.end();
}

// Whether `a` comes before `b` in `mode`'s order: each the favorite or not, its used rank and its name.
bool sorts_before(console_ui::sort_mode mode, bool favorite_a, int rank_a, std::string_view name_a, bool favorite_b,
                  int rank_b, std::string_view name_b) {
    if (mode == console_ui::sort_mode::favorites && favorite_a != favorite_b) return favorite_a;
    if (mode != console_ui::sort_mode::alphabetical && rank_a != rank_b) return rank_a < rank_b;
    return natural_compare(name_a, name_b) < 0;
}

} // namespace

console_ui::sort_mode console_ui::sort_of(imgui_emusyne_app &app, bool systems) {
    int &cached = systems ? systems_sort : games_sort;
    if (cached < 0) {
        const std::string saved = app.settings.get_console_value(systems ? "sort.systems" : "sort.games");
        cached = static_cast<int>(saved == "alphabetical" ? sort_mode::alphabetical
                                  : saved == "favorites"  ? sort_mode::favorites
                                                          : sort_mode::last_used);
    }
    return static_cast<sort_mode>(cached);
}

void console_ui::step_sort(imgui_emusyne_app &app, bool systems) {
    const sort_mode next = sort_of(app, systems) == sort_mode::last_used      ? sort_mode::alphabetical
                           : sort_of(app, systems) == sort_mode::alphabetical ? sort_mode::favorites
                                                                               : sort_mode::last_used;
    (systems ? systems_sort : games_sort) = static_cast<int>(next);
    const char *saved = next == sort_mode::alphabetical ? "alphabetical" : next == sort_mode::favorites ? "favorites"
                                                                                                         : "last_used";
    app.settings.set_console_value(systems ? "sort.systems" : "sort.games", saved);
    const char *what = systems ? "Systems" : "Games";
    const char *order = next == sort_mode::alphabetical ? "A to Z"
                        : next == sort_mode::favorites  ? "favorites first, then the last used"
                                                        : "the last used first, then A to Z";
    show_toast(std::string(what) + ": " + order);
}

std::vector<console_ui::home_item> console_ui::home_items(imgui_emusyne_app &app,
                                                          const std::vector<const core_family_description *> &families) {
    const sort_mode mode = sort_of(app, true);
    const std::vector<std::string> &used = app.settings.get_used_systems();
    const std::vector<std::string> &favorites = app.settings.get_favorite_systems();
    const auto rank = [&](const core_family_description *f) { return used_rank(used, f->id.value); };
    const auto favorite = [&](const core_family_description *f) { return listed(favorites, f->id.value); };
    std::vector<const core_family_description *> systems = families;
    std::stable_sort(systems.begin(), systems.end(), [&](const core_family_description *a, const core_family_description *b) {
        return sorts_before(mode, favorite(a), rank(a), a->label, favorite(b), rank(b), b->label);
    });
    std::vector<home_item> items;
    // More than five systems: a tile for each maker, its systems in the same order; a maker as used as its
    // most recently used system, a favorite when one of its systems is.
    const bool by_maker = systems.size() > 5;
    for (const core_family_description *f : systems) {
        const std::string id(by_maker ? core_family_maker(*f) : f->id.value);
        auto item = std::find_if(items.begin(), items.end(), [&](const home_item &each) { return each.id == id; });
        if (item == items.end()) {
            items.push_back({id, by_maker ? id : std::string(f->label), {}, by_maker, false});
            item = std::prev(items.end());
        }
        item->systems.push_back(f);
        item->favorite |= favorite(f);
    }
    if (by_maker) {
        const auto item_rank = [&](const home_item &item) {
            int best = INT_MAX;
            for (const core_family_description *f : item.systems) best = std::min(best, rank(f));
            return best;
        };
        std::stable_sort(items.begin(), items.end(), [&](const home_item &a, const home_item &b) {
            return sorts_before(mode, a.favorite, item_rank(a), a.label, b.favorite, item_rank(b), b.label);
        });
    }
    return items;
}

void console_ui::toggle_favorite_system(imgui_emusyne_app &app, const core_family_description &f) {
    const std::string id(f.id.value);
    const bool favorite = !listed(app.settings.get_favorite_systems(), id);
    app.settings.set_favorite_system(id, favorite);
    show_toast(std::string(f.label) + (favorite ? ": a favorite" : ": not a favorite"));
}

const console_ui::games_order &console_ui::order_games(imgui_emusyne_app &app, const core_family_description &f,
                                                       const std::vector<game_entry> &list, bool &changed) {
    games_order &o = shown_order;
    const sort_mode mode = sort_of(app, false);
    changed = false;
    if (o.valid && o.family_id == f.id.value && o.mode == mode && o.usage_stamp == app.settings.usage_stamp() &&
        o.scan == scan_count && o.order.size() == list.size())
        return o;
    changed = o.valid && o.family_id == f.id.value;
    o.valid = true;
    o.family_id = std::string(f.id.value);
    o.mode = mode;
    o.usage_stamp = app.settings.usage_stamp();
    o.scan = scan_count;
    std::unordered_map<std::string_view, int> rank;
    const std::vector<std::string> &used = app.settings.get_used_games();
    for (int i = static_cast<int>(used.size()) - 1; i >= 0; --i) rank[used[static_cast<size_t>(i)]] = i;
    const std::unordered_set<std::string_view> favorites(app.settings.get_favorite_games().begin(),
                                                         app.settings.get_favorite_games().end());
    const size_t n = list.size();
    std::vector<int> ranks(n, INT_MAX);
    o.favorite.assign(n, 0);
    o.strip_key.assign(n, strip_nowhere);
    o.order.resize(n);
    for (size_t i = 0; i < n; ++i) {
        const auto found = rank.find(list[i].key);
        if (found != rank.end()) ranks[i] = found->second;
        o.favorite[i] = favorites.count(list[i].key) ? 1 : 0;
        o.order[i] = static_cast<int>(i);
    }
    // The list as scanned is in alphabetical order (the saved machines first): the order the games never
    // played keep.
    if (mode != sort_mode::alphabetical)
        std::stable_sort(o.order.begin(), o.order.end(), [&](int a, int b) {
            if (mode == sort_mode::favorites && o.favorite[a] != o.favorite[b]) return o.favorite[a] > o.favorite[b];
            return ranks[a] < ranks[b];
        });
    for (size_t i = 0; i < n; ++i) {
        if (mode == sort_mode::favorites && o.favorite[i]) o.strip_key[i] = strip_favorites;
        else if (mode != sort_mode::alphabetical && ranks[i] != INT_MAX) o.strip_key[i] = strip_played;
        else if (!list[i].machine) o.strip_key[i] = strip_letter(list[i].label);
    }
    return o;
}

// ── BIOS ────────────────────────────────────────────────────────────────────────────────────────

const std::vector<BIOSCheckResult> &console_ui::bios_files(imgui_emusyne_app &app, jsm::systems system) const {
    bios_sources sources = bios_get_sources(system, app.settings);
    if (bios_results_system != static_cast<int>(system) || sources != bios_results_sources) {
        bios_results = bios_check(system, sources);
        bios_results_system = static_cast<int>(system);
        bios_results_sources = std::move(sources);
    }
    return bios_results;
}

std::string console_ui::bios_row_value(imgui_emusyne_app &app, const settings_row &row, const core_mode_description *mode,
                                       unsigned int &color) const {
    if (!mode) return "";
    if (row.kind == settings_row::bios_folder) {
        // The folder's own name (the help has the whole path).
        const std::string dir = bios_get_dir(mode->system, app.settings);
        const std::string name = std::filesystem::path(dir).filename().string();
        return name.empty() ? dir : name;
    }
    if (row.kind == settings_row::bios_find)
        return bios_scan.active() ? "Searching " + std::to_string(static_cast<int>(bios_scan.progress() * 100.0f)) + "%" : "";
    const std::vector<BIOSCheckResult> &files = bios_files(app, mode->system);
    if (row.index < 0 || row.index >= static_cast<int>(files.size())) return "";
    const BIOSCheckResult &r = files[static_cast<size_t>(row.index)];
    switch (r.status) {
    case bios_status::ok: color = rgba(110, 200, 110); return "Found";
    case bios_status::unknown_hash: color = rgba(220, 190, 80); return "Unknown version";
    case bios_status::bad_hash: color = rgba(220, 190, 80); return "Not supported (can try)";
    case bios_status::missing:
        if (r.file->optional) return "Not there (optional)";
        color = rgba(230, 110, 80);
        return "Missing";
    case bios_status::unchecked: break;
    }
    return "";
}

// Where a file dialog starts: the path itself, else its nearest folder that is there. macOS's dialog opens
// nothing at all when told to start in a folder that does not exist (a new profile's BIOS folder).
static std::string dialog_start(const std::string &path) {
    std::error_code ec;
    std::filesystem::path at(path);
    if (!path.empty() && std::filesystem::exists(at, ec)) return path;
    for (at = at.parent_path(); !at.empty() && at != at.root_path(); at = at.parent_path())
        if (std::filesystem::is_directory(at, ec)) return at.string() + "/";
    return {};
}

void console_ui::choose_bios_folder(imgui_emusyne_app &app, jsm::systems system) {
    const std::string start = dialog_start(bios_get_dir(system, app.settings));
    const std::string title = std::string(AppSettings::sys_to_label(system)) + " BIOS folder";
    const char *picked = select_folder_dialog(title.c_str(), start.empty() ? nullptr : start.c_str());
    if (!picked || !picked[0]) return;
    bios_set_dir(system, picked, app.settings);
    bios_results_system = -1;
    bios_recheck = true;
}

void console_ui::choose_bios_file(imgui_emusyne_app &app, jsm::systems system, int index) {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    const std::vector<BIOSCheckResult> &files = bios_files(app, system);
    if (!mode || !mode->firmware || index < 0 || index >= static_cast<int>(files.size())) return;
    const firmware_file_description &file = *files[static_cast<size_t>(index)].file;
    const std::string slug(mode->firmware->directory_id);
    const std::string own = app.settings.get_bios_file(slug.c_str(), file.filename);
    const std::string start = dialog_start(own.empty() ? bios_get_dir(system, app.settings) + "/" : own);
    const std::string title = std::string(AppSettings::sys_to_label(system)) + " - " + std::string(file.filename);
    const char *picked = tinyfd_openFileDialog(title.c_str(), start.empty() ? nullptr : start.c_str(), 0, nullptr, nullptr, 0);
    if (!picked || !picked[0]) return;
    const firmware_file_location where = bios_file_location(file, picked);
    app.settings.set_bios_file(slug.c_str(), file.filename, where.path.c_str(), where.member.c_str());
    bios_results_system = -1;
    bios_recheck = true;
}

void console_ui::find_bios() {
    if (bios_scan.active()) return;
    const char *root = select_folder_dialog("Find BIOS files in a folder and the folders in it", "");
    if (root && root[0]) bios_scan.start(root);
}

// J-Runner with Extras' release whose files the builder knows, and its zip's name.
static constexpr char xbox360_package_page[] = "https://github.com/J-Runner-With-Extras/J-Runner-with-Extras/releases/tag/V3.4.0-r8";
static constexpr char xbox360_package_name[] = "J-Runner-with-Extras.zip";
// The folder it unpacks to: Safari unpacks a download by itself and leaves no zip.
static constexpr char xbox360_unpacked_name[] = "J-Runner-with-Extras";

static std::string downloads_folder() {
    const char *folder = SDL_GetUserFolder(SDL_FOLDER_DOWNLOADS);
    return folder ? folder : "";
}

void console_ui::open_xbox360_package_page() {
    SDL_OpenURL(xbox360_package_page);
    xbox360_watch = !downloads_folder().empty();
}

void console_ui::choose_xbox360_package(imgui_emusyne_app &app) {
    std::string zip;
    if (!ui_script_answer(zip)) {
        const std::string start = dialog_start(downloads_folder());
        const char *filter[] = {"*.zip"};
        const char *picked = tinyfd_openFileDialog(xbox360_package_name, start.empty() ? nullptr : start.c_str(), 1, filter,
                                                   "J-Runner with Extras (zip)", 0);
        zip = picked ? picked : "";
    }
    if (!zip.empty()) build_xbox360(app, zip);
}

void console_ui::choose_xbox360_folder(imgui_emusyne_app &app) {
    const char *folder = select_folder_dialog("The folder J-Runner with Extras was unpacked into", downloads_folder().c_str());
    if (folder && folder[0]) build_xbox360(app, folder);
}

void console_ui::build_xbox360(imgui_emusyne_app &app, const std::string &zip) {
    if (xbox360_build.valid()) return;
    xbox360_error.clear();
    xbox360_watch = false;
#if EMUSYNE_HAS_CORE(xbox360)
    xbox360_build = std::async(std::launch::async, [zip, folder = bios_get_dir(jsm::systems::XBOX360, app.settings)] {
        std::string error;
        return xbox360_console_setup::install(zip, folder, {}, error) ? std::string() : error;
    });
#else
    (void)app;
    xbox360_error = "this build has no Xbox 360";
#endif
}

void console_ui::poll_xbox360_build(imgui_emusyne_app &app) {
    if (xbox360_build.valid()) {
        if (xbox360_build.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        xbox360_error = xbox360_build.get();
        if (!xbox360_error.empty()) return;
        bios_results_system = -1;
        bios_recheck = true;
        show_toast("Your Xbox 360 is ready");
    } else if (xbox360_watch && ImGui::GetTime() - xbox360_looked >= 1.0) {
        // The zip in the Downloads folder, the same size a second apart: the browser has finished (one may
        // put an empty file of the name there first, and write the download beside it).
        xbox360_looked = ImGui::GetTime();
        std::error_code ec;
        const std::string downloads = downloads_folder();
        const std::filesystem::path in(std::u8string(downloads.begin(), downloads.end()));
        const std::uintmax_t bytes = std::filesystem::file_size(in / xbox360_package_name, ec);
        if (!ec && bytes >= (64u << 20)) {
            if (bytes == xbox360_seen_bytes) build_xbox360(app, downloads + "/" + xbox360_package_name);
            else xbox360_seen_bytes = bytes;
            return;
        }
        xbox360_seen_bytes = 0;
        if (std::filesystem::is_directory(in / xbox360_unpacked_name / "xeBuild", ec))
            build_xbox360(app, downloads + "/" + xbox360_unpacked_name);
    }
}

void console_ui::xbox360_setup_section(imgui_emusyne_app &app) {
    ImGui::Separator();
    ImGui::Spacing();
    ImGui::PushTextWrapPos(560.0f);
    ImGui::TextUnformatted("No Xbox 360 files yet? Emusyne builds a console for you from J-Runner with Extras, a free "
                           "download (233 MB). Get J-Runner-with-Extras.zip, then choose it here (or the folder you "
                           "unpacked it into); nothing in it is run.");
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    if (xbox360_building()) {
        ImGui::TextUnformatted("Building your Xbox 360...");
    } else {
        if (ImGui::Button("Open Download Page", ImVec2(180, 0))) open_xbox360_package_page();
        ImGui::SameLine();
        if (ImGui::Button("Choose the Zip File...", ImVec2(180, 0))) choose_xbox360_package(app);
        ImGui::SameLine();
        if (ImGui::Button("Choose the Folder...", ImVec2(180, 0))) choose_xbox360_folder(app);
        if (xbox360_watch) ImGui::TextDisabled("Waiting for %s in your Downloads folder...", xbox360_package_name);
        if (!xbox360_error.empty()) {
            ImGui::PushTextWrapPos(560.0f);
            ImGui::TextColored(ImVec4(0.9f, 0.43f, 0.31f, 1.0f), "%s", xbox360_error.c_str());
            ImGui::PopTextWrapPos();
        }
    }
    ImGui::Spacing();
}

void console_ui::poll_bios_scan(imgui_emusyne_app &app) {
    if (!bios_scan.results_ready()) return;
    const std::vector<BiosScanMatch> matches = bios_scan.take_results();
    const int systems = bios_scan_apply(matches, app.settings);
    bios_results_system = -1;
    bios_recheck = true;
    show_toast(matches.empty() ? std::string("No BIOS files found there")
                               : "Found " + std::to_string(matches.size()) + " BIOS file" + (matches.size() == 1 ? "" : "s") +
                                 " for " + std::to_string(systems) + (systems == 1 ? " system" : " systems"));
}

void console_ui::render_bios_warning(imgui_emusyne_app &app) {
    poll_bios_scan(app);
    poll_xbox360_build(app);
    if (!app.show_bios_warning) { bios_panel_shown = false; return; }
    const jsm::systems system = app.bios_warning_system;
    const std::string dir = bios_get_dir(system, app.settings);
    // A folder chosen or a search applied: with the files there now, the launch it stopped goes on.
    if (bios_recheck) {
        bios_recheck = false;
        if (bios_ok_to_launch(system, bios_get_sources(system, app.settings))) {
            app.show_bios_warning = false;
            bios_panel_shown = false;
            app.resume_after_bios_download();
            return;
        }
    }
    const nav_input nav = read_nav();
    const bool first = !bios_panel_shown; // the press that launched is not an answer
    if (first) bios_results_system = -1;  // the launch's check just looked: list what it found
    bios_panel_shown = true;

    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const float s = std::max(0.5f, vp->Size.y / DESIGN_HEIGHT);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(vp->Pos, {vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y}, rgba(0, 0, 0, 170));
    const float w = std::min(760 * s, vp->Size.x - 32 * s), h = std::min(480 * s, vp->Size.y - 32 * s);
    const ImVec2 a{vp->Pos.x + (vp->Size.x - w) * 0.5f, vp->Pos.y + (vp->Size.y - h) * 0.5f}, b{a.x + w, a.y + h};
    dl->AddRectFilled(a, b, rgba(14, 16, 20, 250), 14 * s);
    const std::string name = AppSettings::sys_to_label(system);
    const float x = a.x + 32 * s, wrap = w - 64 * s;
    text(dl, 28 * s, {x, a.y + 28 * s}, COL_TEXT, ("The " + name + " needs its BIOS").c_str());
    float y = a.y + 78 * s;
    const std::string where = "Looked in " + dir;
    text(dl, 18 * s, {x, y}, COL_DIM, where.c_str(), wrap);
    y += text_size(18 * s, where.c_str(), wrap).y + 18 * s;
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    const std::vector<BIOSCheckResult> &files = bios_files(app, system);
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    int file_clicked = -1, file_wanted = -1;
    for (size_t i = 0; i < files.size(); ++i) {
        if (y > b.y - 110 * s) break;
        if (file_wanted < 0 && files[i].status != bios_status::ok && !(files[i].file->optional && files[i].status == bios_status::missing))
            file_wanted = static_cast<int>(i);
        if (!first && mouse.x >= x && mouse.x < x + wrap && mouse.y >= y - 4 * s && mouse.y < y + 26 * s) {
            dl->AddRectFilled({x - 10 * s, y - 4 * s}, {x + wrap, y + 26 * s}, COL_PANEL_FOCUS, 8 * s);
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) file_clicked = static_cast<int>(i);
        }
        const settings_row row{settings_row::bios_file, std::string(files[i].file->filename), "", static_cast<int>(i)};
        unsigned int color = COL_DIM;
        const std::string state = bios_row_value(app, row, mode, color);
        text_fit(dl, 20 * s, {x, y}, COL_TEXT, row.label, wrap * 0.6f);
        text(dl, 20 * s, {x + wrap * 0.62f, y}, color, state.c_str());
        y += 30 * s;
    }
    if (bios_scan.active()) {
        const std::string searching = "Searching… " + std::to_string(static_cast<int>(bios_scan.progress() * 100.0f)) + "%";
        text(dl, 18 * s, {x, b.y - 92 * s}, COL_TEXT, searching.c_str());
    } else if (ImGui::GetTime() < toast_until) {
        text(dl, 18 * s, {x, b.y - 92 * s}, COL_TEXT, toast.c_str());
    }
    // An Xbox 360 can be built here: its two hints on a row of their own above the others.
    const bool builds = system == jsm::systems::XBOX360;
    int build_clicked = -1;
    if (builds) {
        const char *about = xbox360_building()             ? "Building your Xbox 360…"
                            : !xbox360_error.empty()      ? xbox360_error.c_str()
                            : xbox360_watch               ? "Waiting for J-Runner-with-Extras.zip in your Downloads folder…"
                                                          : "No files yet? Emusyne builds a console from J-Runner with Extras, a free download.";
        text(dl, 18 * s, {x, b.y - 190 * s}, xbox360_error.empty() || xbox360_building() ? COL_TEXT : rgba(230, 110, 80), about, wrap);
        if (!xbox360_building())
            build_clicked = clickable_hints(dl, {x, b.y - 140 * s}, s, {{"Menu", "Open the download page"}, {"View", "Choose the zip"}}, !first);
    }
    const int clicked = clickable_hints(dl, {x, b.y - 50 * s}, s,
        {{"A", "Choose the BIOS folder"}, {"X", "Choose a file"}, {"Y", "Find BIOS files"}, {"B", "Close"}}, !first);
    if (first) return;
    if (builds && !xbox360_building() && (nav.favorite || build_clicked == 0)) open_xbox360_package_page();
    else if (builds && !xbox360_building() && (nav.search || build_clicked == 1)) choose_xbox360_package(app);
    else if (file_clicked >= 0) choose_bios_file(app, system, file_clicked);
    else if (nav.accept || clicked == 0) choose_bios_folder(app, system);
    else if (nav.alt || clicked == 1) choose_bios_file(app, system, file_wanted >= 0 ? file_wanted : 0);
    else if (nav.alt2 || clicked == 2) find_bios();
    else if (nav.back || clicked == 3) {
        app.show_bios_warning = false;
        app.bios_resume = {};
        bios_panel_shown = false;
    }
}

void console_ui::render_load_error(imgui_emusyne_app &app) {
    if (!app.show_load_error) { load_error_shown = false; return; }
    const nav_input nav = read_nav();
    const bool first = !load_error_shown; // the press that launched is not an answer
    load_error_shown = true;
    const core_mode_description *off_here = app.load_error_enable_mode.empty() ? nullptr :
        get_hardware_catalog().find_core_mode(catalog_id{app.load_error_enable_mode});

    const bool whp = app.load_error_whp;
    if (whp) {
        app.whp_poll();
        app.load_error_message = app.whp_text();
    }

    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const float s = std::max(0.5f, vp->Size.y / DESIGN_HEIGHT);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(vp->Pos, {vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y}, rgba(0, 0, 0, 170));
    const float w = std::min(760 * s, vp->Size.x - 32 * s), h = std::min((whp ? 520 : 320) * s, vp->Size.y - 32 * s);
    const ImVec2 a{vp->Pos.x + (vp->Size.x - w) * 0.5f, vp->Pos.y + (vp->Size.y - h) * 0.5f}, b{a.x + w, a.y + h};
    dl->AddRectFilled(a, b, rgba(14, 16, 20, 250), 14 * s);
    const float x = a.x + 32 * s, wrap = w - 64 * s;
    text(dl, 28 * s, {x, a.y + 28 * s}, COL_TEXT, app.load_error_title.c_str(), wrap);
    const std::string message = off_here
        ? std::string(off_here->label) + " is off by default on this device. Turn it on to play it; "
          "the full GUI's Settings > Experimental Cores turns it off again."
        : whp ? whp_setup::title(app.whp_reason) + "\n\n" + app.load_error_message
              : app.load_error_message;
    text(dl, 20 * s, {x, a.y + 82 * s}, COL_DIM, message.c_str(), wrap);
    if (whp) {
        using whp_setup::job_state;
        const job_state job = app.whp_job.state();
        const bool restart = app.whp_reason == whp_setup::reason::restart_pending && job != job_state::running;
        const bool enable = !restart && job != job_state::running && whp_setup::offers_enable(app.whp_reason, app.whp_known);
        const int clicked = restart ? clickable_hints(dl, {x, b.y - 50 * s}, s, {{"A", "Restart now"}, {"B", "Later"}}, !first)
                          : enable  ? clickable_hints(dl, {x, b.y - 50 * s}, s, {{"A", whp_setup::enable_label}, {"B", "Close"}}, !first)
                                    : clickable_hints(dl, {x, b.y - 50 * s}, s, {{"B", "Close"}}, !first);
        if (first) return;
        if (restart && (nav.accept || clicked == 0)) app.whp_restart();
        else if (enable && (nav.accept || clicked == 0)) whp_setup::start_enable(app.whp_job);
        else if (nav.back || clicked == (restart || enable ? 1 : 0)) app.show_load_error = false;
        if (!app.show_load_error) load_error_shown = false;
        return;
    }
    const int clicked = off_here
        ? clickable_hints(dl, {x, b.y - 50 * s}, s, {{"A", "Turn it on"}, {"B", "Close"}}, !first)
        : clickable_hints(dl, {x, b.y - 50 * s}, s, {{"B", "Close"}}, !first);
    if (first) return;
    if (off_here && (nav.accept || clicked == 0)) {
        app.settings.set_development_mode_enabled(app.load_error_enable_mode.c_str(), true);
        show_toast(std::string(off_here->label) + " is on: start the game again");
        app.show_load_error = false;
    } else if (nav.back || clicked == (off_here ? 1 : 0)) {
        app.show_load_error = false;
    }
    if (!app.show_load_error) load_error_shown = false;
}

void console_ui::render_xbox_disk_choice(imgui_emusyne_app &app) {
    // An app notice over it (Use an xemu hard disk's question) answers first: then this comes back as it was.
    if (!app.xbox_disk_choice.open || app.app_notice_open()) { disk_panel_shown = false; return; }
    using answer_t = imgui_emusyne_app::xbox_disk_answer;
    const bool change = app.xbox_disk_choice.change;
    const std::vector<answer_t> answers = imgui_emusyne_app::xbox_disk_answers(change, app.xbox_disk_choice.x360);
    const int count = static_cast<int>(answers.size());
    const nav_input nav = read_nav();
    const bool first = !disk_panel_shown;
    if (first) disk_focus = 0;
    disk_panel_shown = true;
    if (!first && nav.up) disk_focus = (disk_focus + count - 1) % count;
    if (!first && nav.down) disk_focus = (disk_focus + 1) % count;
    disk_focus = std::clamp(disk_focus, 0, count - 1);

    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const float s = std::max(0.5f, vp->Size.y / DESIGN_HEIGHT);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(vp->Pos, {vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y}, rgba(0, 0, 0, 170));
    const float w = std::min(820 * s, vp->Size.x - 32 * s), h = std::min(620 * s, vp->Size.y - 32 * s);
    const ImVec2 a{vp->Pos.x + (vp->Size.x - w) * 0.5f, vp->Pos.y + (vp->Size.y - h) * 0.5f}, b{a.x + w, a.y + h};
    dl->AddRectFilled(a, b, rgba(14, 16, 20, 250), 14 * s);
    const float x = a.x + 32 * s, wrap = w - 64 * s;
    text(dl, 28 * s, {x, a.y + 28 * s}, COL_TEXT, app.xbox_disk_choice.x360 ? "Xbox 360 hard drive" : "Xbox hard disk");
    float y = a.y + 78 * s;
    const char *body = imgui_emusyne_app::xbox_disk_choice_text(change, app.xbox_disk_choice.x360);
    text(dl, 19 * s, {x, y}, COL_DIM, body, wrap);
    y += text_size(19 * s, body, wrap).y + 18 * s;
    const std::string &error = app.xbox_disk_choice.error;
    if (!error.empty()) {
        text(dl, 19 * s, {x, y}, rgba(255, 140, 90), error.c_str(), wrap);
        y += text_size(19 * s, error.c_str(), wrap).y + 14 * s;
    }
    const ImU32 accent = scaled(family_color("xbox"), 1.0f);
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = !first && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    bool chosen = !first && nav.accept;
    const float row_h = 50 * s;
    for (int i = 0; i < count; ++i, y += row_h) {
        const ImVec2 ra{a.x + 16 * s, y}, rb{b.x - 16 * s, y + row_h - 6 * s};
        const bool over = mouse.x >= ra.x && mouse.x < rb.x && mouse.y >= ra.y && mouse.y < rb.y;
        if (over && mouse_moved) disk_focus = i; // the pointer picks as it moves, as the D-pad does
        if (click && over) {
            chosen = true;
            disk_focus = i;
        }
        const bool focused = i == disk_focus;
        if (focused) {
            dl->AddRectFilled(ra, rb, COL_PANEL_FOCUS, 8 * s);
            dl->AddRectFilled(ra, {ra.x + 5 * s, rb.y}, accent, 8 * s, ImDrawFlags_RoundCornersLeft);
        }
        text(dl, 22 * s, {ra.x + 22 * s, ra.y + (rb.y - ra.y - 22 * s) * 0.5f}, focused ? COL_TEXT : COL_DIM,
             imgui_emusyne_app::xbox_disk_answer_label(answers[i], change, app.xbox_disk_choice.x360));
    }
    const int clicked = clickable_hints(dl, {x, b.y - 50 * s}, s,
        {{"A", "Choose"}, {"B", change ? "Keep this disk" : "Cancel"}}, !first);
    if (first) return;
    answer_t answer{};
    if (chosen || clicked == 0) answer = answers[disk_focus];
    else if (nav.back || clicked == 1) answer = change ? answer_t::new_or_keep : answer_t::cancel;
    else return;
    app.answer_xbox_disk_choice(answer);
    if (app.xbox_disk_choice.open) return;
    if (answer == answer_t::cancel) quit_game(app);
    else if (change && answer == answer_t::new_or_keep && !menu_open) resume_pending = true;
}

void console_ui::render_surround_question(imgui_emusyne_app &app) {
    if (!app.surround_question_open) { surround_panel_shown = false; return; }
    const audio_ui_strings &astr = get_audio_ui_strings();
    const char *answers[2] = {astr.surround_question_yes, astr.surround_question_no};
    const nav_input nav = read_nav();
    const bool first = !surround_panel_shown;
    if (first) surround_focus = app.surround_question_yes ? 0 : 1;
    surround_panel_shown = true;
    if (!first && (nav.up || nav.down)) surround_focus = 1 - surround_focus;

    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const float s = std::max(0.5f, vp->Size.y / DESIGN_HEIGHT);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(vp->Pos, {vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y}, rgba(0, 0, 0, 170));
    const float w = std::min(820 * s, vp->Size.x - 32 * s), h = std::min(460 * s, vp->Size.y - 32 * s);
    const ImVec2 a{vp->Pos.x + (vp->Size.x - w) * 0.5f, vp->Pos.y + (vp->Size.y - h) * 0.5f}, b{a.x + w, a.y + h};
    dl->AddRectFilled(a, b, rgba(14, 16, 20, 250), 14 * s);
    const float x = a.x + 32 * s, wrap = w - 64 * s;
    text(dl, 28 * s, {x, a.y + 28 * s}, COL_TEXT, astr.surround_question_title);
    float y = a.y + 78 * s;
    text(dl, 19 * s, {x, y}, COL_DIM, astr.surround_question_text, wrap);
    y += text_size(19 * s, astr.surround_question_text, wrap).y + 18 * s;
    const ImU32 accent = scaled(family_color("xbox"), 1.0f);
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = !first && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    bool chosen = !first && nav.accept;
    const float row_h = 50 * s;
    for (int i = 0; i < 2; ++i, y += row_h) {
        const ImVec2 ra{a.x + 16 * s, y}, rb{b.x - 16 * s, y + row_h - 6 * s};
        const bool over = mouse.x >= ra.x && mouse.x < rb.x && mouse.y >= ra.y && mouse.y < rb.y;
        if (over && mouse_moved) surround_focus = i; // the pointer picks as it moves, as the D-pad does
        if (click && over) {
            chosen = true;
            surround_focus = i;
        }
        const bool focused = i == surround_focus;
        if (focused) {
            dl->AddRectFilled(ra, rb, COL_PANEL_FOCUS, 8 * s);
            dl->AddRectFilled(ra, {ra.x + 5 * s, rb.y}, accent, 8 * s, ImDrawFlags_RoundCornersLeft);
        }
        text(dl, 22 * s, {ra.x + 22 * s, ra.y + (rb.y - ra.y - 22 * s) * 0.5f}, focused ? COL_TEXT : COL_DIM,
             answers[i]);
    }
    const int clicked = clickable_hints(dl, {x, b.y - 50 * s}, s,
                                        {{"A", "Choose"}, {"X", astr.surround_question_advanced}, {"B", "Skip"}}, !first);
    if (first) return;
    // Skipped: the default stays, and the question is not asked again.
    if (chosen || clicked == 0) app.answer_surround_question(surround_focus == 0 ? 1 : 0);
    else if (nav.alt || clicked == 1) app.answer_surround_question(surround_focus == 0 ? 1 : 0, false);
    else if (nav.back || clicked == 2) app.answer_surround_question(-1);
}

int console_ui::notice_panel_frame(imgui_emusyne_app &app, notice_panel &panel, bool open, const char *title,
                                   const std::string &body, const std::vector<std::string> &answers,
                                   const char *back, float progress, const std::string &progress_text, int back_answer) {
    if (!open) {
        // Closed, or the full GUI's window has it: the game plays again as it was. One that kept running
        // (online) waits all the same for the buttons that answered to come up before it sees the pads again.
        if (panel.paused && panel.paused == app.fsys && app.fsys && app.fsys->run_state == FSS_pause)
            resume_pending = true;
        else if (panel.shown && app.fsys && app.fsys->run_state == FSS_play && app.menus_keep_running())
            resume_pending = true;
        panel.paused = nullptr;
        panel.shown = false;
        return -1;
    }
    const int count = static_cast<int>(answers.size());
    const nav_input nav = read_nav();
    const bool first = !panel.shown;
    if (first) {
        panel.focus = 0;
        // Online the panel opens over the running game: a pause would drop it from its match.
        if (app.fsys && app.fsys->run_state == FSS_play && !app.menus_keep_running()) {
            app.do_pause();
            panel.paused = app.fsys;
        }
    }
    panel.shown = true;
    if (!first && nav.up) panel.focus = (panel.focus + count - 1) % count;
    if (!first && nav.down) panel.focus = (panel.focus + 1) % count;
    panel.focus = std::clamp(panel.focus, 0, count - 1);

    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const float s = std::max(0.5f, vp->Size.y / DESIGN_HEIGHT);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(vp->Pos, {vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y}, rgba(0, 0, 0, 170));
    const float w = std::min(820 * s, vp->Size.x - 32 * s), h = std::min(520 * s, vp->Size.y - 32 * s);
    const ImVec2 a{vp->Pos.x + (vp->Size.x - w) * 0.5f, vp->Pos.y + (vp->Size.y - h) * 0.5f}, b{a.x + w, a.y + h};
    dl->AddRectFilled(a, b, rgba(14, 16, 20, 250), 14 * s);
    const float x = a.x + 32 * s, wrap = w - 64 * s;
    text(dl, 28 * s, {x, a.y + 28 * s}, COL_TEXT, title);
    float y = a.y + 78 * s;
    text(dl, 19 * s, {x, y}, COL_DIM, body.c_str(), wrap);
    y += text_size(19 * s, body.c_str(), wrap).y + 18 * s;
    const ImU32 accent = scaled(family_color("xbox"), 1.0f);
    if (progress >= 0.0f) {
        const float bar_h = 12 * s;
        dl->AddRectFilled({x, y}, {x + wrap, y + bar_h}, rgba(58, 65, 82), bar_h * 0.5f);
        if (const float done = wrap * std::min(progress, 1.0f); done >= bar_h) dl->AddRectFilled({x, y}, {x + done, y + bar_h}, accent, bar_h * 0.5f);
        y += bar_h + 10 * s;
    }
    if (!progress_text.empty()) {
        text(dl, 18 * s, {x, y}, COL_DIM, progress_text.c_str(), wrap);
        y += text_size(18 * s, progress_text.c_str(), wrap).y + 18 * s;
    }
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = !first && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    bool chosen = !first && nav.accept;
    const float row_h = 50 * s;
    for (int i = 0; i < count; ++i, y += row_h) {
        const ImVec2 ra{a.x + 16 * s, y}, rb{b.x - 16 * s, y + row_h - 6 * s};
        const bool over = mouse.x >= ra.x && mouse.x < rb.x && mouse.y >= ra.y && mouse.y < rb.y;
        if (over && mouse_moved) panel.focus = i; // the pointer picks as it moves, as the D-pad does
        if (click && over) {
            chosen = true;
            panel.focus = i;
        }
        const bool focused = i == panel.focus;
        if (focused) {
            dl->AddRectFilled(ra, rb, COL_PANEL_FOCUS, 8 * s);
            dl->AddRectFilled(ra, {ra.x + 5 * s, rb.y}, accent, 8 * s, ImDrawFlags_RoundCornersLeft);
        }
        text(dl, 22 * s, {ra.x + 22 * s, ra.y + (rb.y - ra.y - 22 * s) * 0.5f}, focused ? COL_TEXT : COL_DIM,
             answers[static_cast<size_t>(i)].c_str());
    }
    if (ImGui::GetTime() < toast_until) text(dl, 18 * s, {x, b.y - 92 * s}, COL_TEXT, toast.c_str());
    const int clicked = clickable_hints(dl, {x, b.y - 50 * s}, s, {{"A", "Choose"}, {"B", back}}, !first);
    if (first) return -1;
    if (chosen || clicked == 0) return panel.focus;
    if (nav.back || clicked == 1) return back_answer >= 0 ? back_answer : count - 1;
    return -1;
}

void console_ui::render_microphone_notice(imgui_emusyne_app &app) {
    using answer_t = imgui_emusyne_app::microphone_answer;
    const imgui_emusyne_app::microphone_notice_state &n = app.microphone_notice;
    const bool open = app.microphone_panel_open();
    std::vector<std::pair<answer_t, std::string>> answers;
    std::vector<std::string> labels;
    std::string body;
    if (open) {
        if (n.mic_off) answers.emplace_back(answer_t::turn_on, "Turn the microphone on");
        if (n.can_plug) answers.emplace_back(answer_t::plug_in, std::string("Plug in ") + n.device_label);
        answers.emplace_back(answer_t::guide, "How to set it up");
        answers.emplace_back(answer_t::not_now, "Not now");
        for (const auto &answer : answers) labels.push_back(answer.second);
        body = n.game + " uses a microphone.";
        if (n.mic_off) body += "\nThe microphone is off in Settings.";
        if (n.unplugged) body += "\nNo microphone is plugged into a controller.";
    }
    const int chosen = notice_panel_frame(app, microphone_panel, open, "Microphone", body, labels);
    if (chosen < 0) return;
    const answer_t answer = answers[static_cast<size_t>(chosen)].first;
    app.answer_microphone_notice(answer);
    if (answer == answer_t::turn_on) show_toast("The microphone is on");
    else if (answer == answer_t::plug_in) show_toast(std::string("Plugged in ") + n.device_label);
    else if (answer == answer_t::guide) show_toast("The guide opened in your web browser");
}

void console_ui::render_steel_battalion_notice(imgui_emusyne_app &app) {
    using answer_t = imgui_emusyne_app::steel_battalion_answer;
    static const std::vector<std::string> labels{"How to plug in a real controller", "Not now"};
    const int chosen = notice_panel_frame(app, steel_battalion_panel, app.steel_battalion_notice_panel_open(),
                                          "A real Steel Battalion controller",
                                          "Emusyne can use a real Steel Battalion controller, plugged in through an "
                                          "Xbox-to-USB adapter.", labels);
    if (chosen < 0) return;
    const answer_t answer = chosen == 0 ? answer_t::guide : answer_t::not_now;
    app.answer_steel_battalion_notice(answer);
    if (answer == answer_t::guide) show_toast("The guide opened in your web browser");
}

void console_ui::render_app_notice(imgui_emusyne_app &app) {
    const bool open = app.app_notice_open();
    static const imgui_emusyne_app::app_notice none{};
    const imgui_emusyne_app::app_notice &n = open ? app.app_notices.front() : none;
    const int chosen = notice_panel_frame(app, app_notice_panel, open, n.title.c_str(), n.text, n.answers,
                                          n.back >= 0 ? "Close" : n.answers.size() > 1 || n.progress >= 0.0f ? n.answers.back().c_str() : "Close",
                                          n.progress, n.progress_text, n.back);
    if (chosen < 0) return;
    app_notice_panel.shown = false; // the next one, if any, starts as its own (the game stays paused for it)
    app.answer_app_notice(chosen);
}

void console_ui::open_audio_advanced(imgui_emusyne_app &app) {
    audio_advanced_open = true;
    settings_focus = 0;
    list_scroll = 0;
    if (!app.fsys || !app.fsys->machine) {
        current = screen::audio_settings;
        return;
    }
    // A loaded game: its menu's Audio page; leaving the menu starts the game.
    menu_open = true;
    audio_back = 0;
    menu_page = 7;
    menu_focus = 0;
    resume_on_close = true;
    resume_pending = false;
}

// ── An Xbox 360 game's title updates and downloads ───────────────────────────────

void console_ui::open_x360_content(imgui_emusyne_app &app, const game_entry &game) {
    xbox360_title_updates_page &page = app.xbox360_updates;
    page.message.clear();
    page.failed = false;
    page.choose_disc(app, game.path);
    content_game = game.label;
    content_focus = 0;
    content_scroll = 0;
    current = screen::x360_content;
}

int console_ui::choice_list(ImDrawList *dl, float s, const nav_input &nav, float x0, float y0, float x1, float y1,
                            const std::vector<list_row> &rows, int &focus, float &scroll, int list_id, const std::string &message,
                            bool failed) {
    const int count = static_cast<int>(rows.size());
    const auto focusable = [&](int i) { return i >= 0 && i < count && rows[static_cast<size_t>(i)].kind == list_row::choice; };
    // The rows change under the focus (a listing comes, a download ends): the nearest one that can be chosen.
    focus = std::clamp(focus, 0, std::max(0, count - 1));
    for (int off = 0; off < count && !focusable(focus); ++off) {
        if (focusable(focus + off)) focus += off;
        else if (focusable(focus - off)) focus -= off;
    }
    const auto move = [&](int d) {
        for (int i = focus + d; i >= 0 && i < count; i += d)
            if (focusable(i)) { focus = i; return; }
    };
    if (nav.up) move(-1);
    if (nav.down) move(1);

    const float wrap = x1 - x0 - 48 * s;
    const float message_h = message.empty() ? 0.0f : 30 * s + text_size(19 * s, message.c_str(), wrap).y;
    const float list_y1 = y1 - message_h, view = list_y1 - y0;
    const float row_h = 56 * s, heading_h = 48 * s;
    std::vector<float> tops(rows.size());
    float y = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        tops[i] = y;
        y += rows[i].kind == list_row::heading ? heading_h
             : rows[i].kind == list_row::note  ? std::max(40 * s, text_size(19 * s, rows[i].label.c_str(), wrap).y + 18 * s)
                                               : row_h;
    }
    float follow = scroll;
    if (focusable(focus)) {
        const float top = tops[static_cast<size_t>(focus)], bottom = top + row_h;
        if (top - heading_h < follow) follow = std::max(0.0f, top - heading_h);
        if (bottom > follow + view) follow = bottom - view;
    }
    const ImVec4 accent = family_color("xbox360");
    scroll_bar(dl, s, list_id, x1 - 9 * s, y0, list_y1, y, scroll, scaled(accent, 1.0f));
    scroll_view(list_id, wheel, scroll, follow, y - view, row_h);

    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = left_click();
    bool chosen = nav.accept && focusable(focus);
    dl->PushClipRect({x0, y0}, {x1, list_y1}, true);
    for (int i = 0; i < count; ++i) {
        const list_row &row = rows[static_cast<size_t>(i)];
        const float top = y0 + tops[static_cast<size_t>(i)] - scroll;
        const float bottom = y0 + (i + 1 < count ? tops[static_cast<size_t>(i) + 1] : y) - scroll;
        if (top > list_y1 || bottom < y0) continue;
        if (row.kind == list_row::heading) {
            text(dl, 16 * s, {x0 + 24 * s, top + 22 * s}, scaled(accent, 1.0f), row.label.c_str());
            continue;
        }
        if (row.kind == list_row::note) {
            text(dl, 19 * s, {x0 + 24 * s, top + 8 * s}, COL_DIM, row.label.c_str(), wrap);
            continue;
        }
        const ImVec2 a{x0 + 12 * s, top + 2 * s}, b{x1 - 12 * s, top + row_h - 4 * s};
        const bool over = mouse_here && mouse.x >= a.x && mouse.x < b.x && mouse.y >= a.y && mouse.y < b.y &&
                          mouse.y >= y0 && mouse.y < list_y1;
        if (over && (mouse_moved || wheel_view)) focus = i;
        if (over && click) focus = i, chosen = true;
        const bool focused = i == focus;
        dl->AddRectFilled(a, b, focused ? COL_PANEL_FOCUS : COL_PANEL, 8 * s);
        if (focused) dl->AddRectFilled(a, {a.x + 5 * s, b.y}, scaled(accent, 1.0f), 8 * s, ImDrawFlags_RoundCornersLeft);
        const float text_y = top + (row_h - 2 * s - 22 * s) * 0.5f, value_room = (b.x - a.x) * 0.36f;
        text_fit(dl, 22 * s, {a.x + 22 * s, text_y}, focused ? COL_TEXT : COL_DIM, row.label, b.x - a.x - value_room - 40 * s);
        if (!row.value.empty()) {
            const float w = std::min(text_size(20 * s, row.value.c_str()).x, value_room);
            text_fit(dl, 20 * s, {b.x - 20 * s - w, text_y + 1 * s}, row.on ? scaled(accent, 1.0f) : COL_DIM, row.value, value_room);
        }
    }
    dl->PopClipRect();
    if (!message.empty())
        text(dl, 19 * s, {x0 + 24 * s, list_y1 + 14 * s}, failed ? rgba(255, 140, 90) : rgba(140, 220, 140), message.c_str(), wrap);
    return chosen && focusable(focus) ? focus : -1;
}

void console_ui::render_x360_content(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav, float x0,
                                     float y0, float x1, float y1) {
    using row_t = xbox360_title_updates_page::game_row;
    xbox360_title_updates_page &page = app.xbox360_updates;
    page.collect(app); // a finished listing or download
    const std::vector<row_t> rows = page.game_rows(app);
    std::vector<list_row> shown;
    for (const row_t &row : rows)
        shown.push_back({row.kind == row_t::heading ? list_row::heading : row.kind == row_t::note ? list_row::note : list_row::choice,
                         row.label, row.value, row.on});
    const int chosen = choice_list(dl, s, nav, x0, y0, x1, y1, shown, content_focus, content_scroll, 32, page.message, page.failed);
    const row_t *const at = content_focus >= 0 && content_focus < static_cast<int>(rows.size()) ? &rows[static_cast<size_t>(content_focus)] : nullptr;
    const bool is_switch = at && (at->kind == row_t::download || at->kind == row_t::scan);
    draw_footer(dl, s, {{"B", "Back"}, {"A", !is_switch ? "Choose" : at->on ? "Turn off" : "Turn on"}});
    if (chosen >= 0) page.choose_row(app, rows[static_cast<size_t>(chosen)]);
}

// ── An Xbox 360 game's earlier saves ("Protect my saves") ────────────────────────

void console_ui::render_x360_saves(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav, float x0, float y0, float x1, float y1) {
    using row_t = xbox360_saves_page::row;
    xbox360_saves_page &page = app.xbox360_saves;
    const std::vector<row_t> rows = page.rows(app);
    std::vector<list_row> shown;
    for (const row_t &row : rows)
        shown.push_back({row.kind == row_t::heading ? list_row::heading : row.kind == row_t::note ? list_row::note : list_row::choice, row.label, row.value, false});
    const int chosen = choice_list(dl, s, nav, x0, y0, x1, y1, shown, content_focus, content_scroll, 34, page.message, page.failed);
    const row_t *const at = content_focus >= 0 && content_focus < static_cast<int>(rows.size()) ? &rows[static_cast<size_t>(content_focus)] : nullptr;
    const bool is_switch = at && at->kind == row_t::protect;
    draw_footer(dl, s, {{"B", "Back"}, {"A", is_switch ? "Change" : "Go back to these"}});
    if (is_switch && (nav.left || nav.right)) page.step_protect(app, nav.left ? -1 : 1);
    if (chosen < 0) return;
    if (rows[static_cast<size_t>(chosen)].kind == row_t::protect) page.step_protect(app, 1);
    else page.choose(app, rows[static_cast<size_t>(chosen)].index);
}

// ── The Xbox 360's hard drive and the games on it ────────────────────────────────

void console_ui::open_x360_drive(imgui_emusyne_app &app, screen back) {
    drive_back = back;
    app.xbox360_drives.open(app, family ? games_folders(app, *family) : std::vector<std::string>());
    current = screen::x360_drive;
    drive_focus = 0;
    drive_scroll = 0;
    drive_take_off = -1;
    drive_stop_asked = false;
}

void console_ui::render_x360_drive(imgui_emusyne_app &app, ImDrawList *dl, float s, nav_input nav, float x0, float y0, float x1, float y1) {
    using page_t = xbox360_drive_page;
    page_t &page = app.xbox360_drives;
    const page_t::view_t before = page.view;
    page.collect(app);
    const std::string drive_name = page.drive.empty() ? std::string() : std::filesystem::path(page.drive).filename().string();
    draw_header(dl, s, page.view == page_t::view_t::drives ? "Choose a hard drive" : page.view == page_t::view_t::packages ? "Install games" : "Hard drive",
                page.view == page_t::view_t::packages ? drive_name.c_str() : "Xbox 360", -1);

    if (page.busy()) {
        // What it is at, and how far; the work itself is the page's thread's.
        const bool can_stop = page.job.load() == page_t::job_t::installing && !page.cancel.load();
        if (drive_stop_asked && can_stop) {
            const int answer = question_panel(nav, "Stop installing?", "The games that are on the hard drive already stay there.", "Stop", "Keep going");
            if (answer == 0) page.cancel.store(true);
            if (answer >= 0) drive_stop_asked = false;
            nav = {};
        } else drive_stop_asked = false;
        if (nav.back && can_stop) drive_stop_asked = true;
        if (nav.back && page.job.load() == page_t::job_t::looking) page.cancel.store(true);
        std::string what, detail;
        float part = -1;
        page.progress(what, detail, part);
        if (page.cancel.load()) what = "Stopping…", detail.clear();
        const float w = std::min(820 * s, x1 - x0 - 48 * s), x = x0 + (x1 - x0 - w) * 0.5f, y = y0 + (y1 - y0) * 0.5f - 60 * s;
        text_fit(dl, 26 * s, {x, y}, COL_TEXT, what, w);
        const ImVec2 a{x, y + 48 * s}, b{x + w, y + 64 * s};
        const ImU32 accent = scaled(family_color("xbox360"), 1.0f);
        if (page.changing()) {
            dl->AddRectFilled(a, b, COL_PANEL_FOCUS, 8 * s);
            if (part > 0) dl->AddRectFilled(a, {a.x + std::max(16 * s, w * std::min(part, 1.0f)), b.y}, accent, 8 * s);
        }
        text(dl, 19 * s, {x, y + 80 * s}, COL_DIM, detail.c_str());
        if (can_stop) draw_footer(dl, s, {{"B", "Stop"}});
        else draw_footer(dl, s, {});
        return;
    }
    if (drive_take_off >= 0 && static_cast<size_t>(drive_take_off) < page.summary.titles.size()) {
        const std::string &name = page.summary.titles[static_cast<size_t>(drive_take_off)].info.display_name;
        const int answer = question_panel(nav, "Take " + name + " off the hard drive?",
                                          "Its saves stay on the hard drive. You can install it again from its file.", "Take it off", "Keep it");
        if (answer == 0) page.take_off(app, static_cast<size_t>(drive_take_off));
        if (answer >= 0) drive_take_off = -1;
        nav = {};
    } else drive_take_off = -1;
    if (nav.back) {
        if (page.view == page_t::view_t::drive) {
            current = drive_back; // (the settings as they were left)
            return;
        }
        page.show(app, page_t::view_t::drive);
    }
    if (page.view != before) drive_focus = 0, drive_scroll = 0;
    const std::vector<page_t::row> rows = page.rows();
    std::vector<list_row> shown;
    for (const page_t::row &row : rows)
        shown.push_back({row.kind == page_t::row::heading ? list_row::heading : row.kind == page_t::row::note ? list_row::note : list_row::choice,
                         row.label, row.value, row.on});
    const int chosen = choice_list(dl, s, nav, x0, y0, x1, y1, shown, drive_focus, drive_scroll, 33, page.message, page.failed);
    const page_t::row *const at = drive_focus >= 0 && drive_focus < static_cast<int>(rows.size()) ? &rows[static_cast<size_t>(drive_focus)] : nullptr;
    const char *const does = !at                                  ? "Choose"
                             : at->kind == page_t::row::drive     ? "Change"
                             : at->kind == page_t::row::title     ? "Take off"
                             : at->kind == page_t::row::use_drive ? "Use"
                             : at->kind == page_t::row::make_drive ? "Make"
                             : at->kind == page_t::row::package    ? (at->on ? "Leave out" : "Add")
                             : at->kind == page_t::row::install_chosen ? "Install"
                                                                       : "Choose";
    const bool can_install = page.view == page_t::view_t::packages && page.chosen_count();
    std::vector<std::pair<const char *, const char *>> hints{{"B", "Back"}};
    if (can_install) hints.emplace_back("X", "Install");
    if (!at || !at->settled) hints.emplace_back("A", does);
    draw_footer(dl, s, hints);
    if (can_install && nav.alt) {
        page.install_chosen(app);
        return;
    }
    if (chosen < 0) return;
    const page_t::row row = rows[static_cast<size_t>(chosen)];
    if (row.kind == page_t::row::title) {
        drive_take_off = static_cast<int>(row.index);
        return;
    }
    const size_t had = page.chosen_count();
    page.choose(app, row);
    if (page.view != before) drive_focus = 0, drive_scroll = 0;
    // (The Install row comes and goes above the packages: the focus stays on the one just chosen.)
    else if (page.view == page_t::view_t::packages && !had != !page.chosen_count()) drive_focus += had ? -1 : 1;
}

// ── Game saves (the Xbox's) ─────────────────────────────────────────────────────────────────────

namespace {

struct SAVE_ROW {
    enum kind_t { heading, note, save, import, file, import_all, select_all, export_selected, delete_selected, soundtrack, soundtrack_add } kind{heading};
    std::string label, value;
    size_t title{}, save_index{};
    std::string path;
};

std::string save_size_text(u64 bytes) {
    char out[32];
    if (bytes >= (u64(1) << 20)) std::snprintf(out, sizeof out, "%.1f MB", static_cast<double>(bytes) / (1 << 20));
    else std::snprintf(out, sizeof out, "%llu KB", static_cast<unsigned long long>((bytes + 1023) / 1024));
    return out;
}

// The .zip files in folder and the folders in it (three deep), by name.
void zips_in(const std::string &folder, std::vector<std::string> &out) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (folder.empty() || !fs::is_directory(folder, ec)) return;
    std::vector<std::string> found;
    for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (it.depth() >= 3) it.disable_recursion_pending();
        // macOS keeps "._" files beside each file on exFAT and FAT drives: they are not zips.
        if (it->is_regular_file(ec) && ci_equal(it->path().extension().string(), ".zip") &&
            it->path().filename().string().rfind("._", 0) != 0)
            found.push_back(it->path().string());
    }
    std::sort(found.begin(), found.end(), [](const std::string &a, const std::string &b) {
        return natural_compare(fs::path(a).filename().string(), fs::path(b).filename().string()) < 0;
    });
    for (std::string &path : found)
        if (std::find(out.begin(), out.end(), path) == out.end()) out.push_back(std::move(path));
}

} // namespace

void console_ui::render_xbox_saves(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav, float x0,
                                   float y0, float x1, float y1) {
    xbox_saves_page &page = app.xbox_saves;
    const std::string exports = page.export_folder(app);
    const std::string games_dir = family ? games_folder(app, *family) : std::string();
    std::vector<SAVE_ROW> rows;
    if (saves_importing) {
        if (saves_files.empty()) {
            rows.push_back({SAVE_ROW::note, "There are no .zip files of saves here:"});
            if (!games_dir.empty()) rows.push_back({SAVE_ROW::note, games_dir});
            rows.push_back({SAVE_ROW::note, exports});
            rows.push_back({SAVE_ROW::note, "Put one there, or choose the Xbox games folder in the games list."});
        }
        if (saves_files.size() > 1)
            rows.push_back({SAVE_ROW::import_all, "Import all of them", std::to_string(saves_files.size()) + " files"});
        for (const std::string &path : saves_files) {
            namespace fs = std::filesystem;
            std::error_code ec;
            std::string where = fs::relative(fs::path(path).parent_path(), exports, ec).string();
            if (ec || where.rfind("..", 0) == 0) where = fs::path(path).parent_path().filename().string();
            else where = where == "." ? "Exported saves" : "Exported saves  ·  " + where;
            rows.push_back({SAVE_ROW::file, fs::path(path).stem().string(), where, 0, 0, path});
        }
    } else {
        if (!page.blocked.empty()) rows.push_back({SAVE_ROW::note, page.blocked});
        if (page.listed && page.titles.empty()) rows.push_back({SAVE_ROW::note, "There are no saves on this disk."});
        // Many saves at once: those X selected. The rows stay put as the selection changes, so the focus does too.
        size_t all = 0;
        for (const xbox_saves::title_info &title : page.titles) all += title.saves.size();
        if (all) {
            const size_t chosen = page.selected_saves().size(), games = page.selected_games();
            const std::string what = chosen ? std::to_string(chosen) + (chosen == 1 ? " save of " : " saves of ") +
                                                  std::to_string(games) + (games == 1 ? " game" : " games")
                                            : std::string("None selected");
            rows.push_back({SAVE_ROW::heading, "Many saves", {}, page.titles.size()});
            rows.push_back({SAVE_ROW::select_all, chosen == all ? "Select none" : "Select every save"});
            rows.push_back({SAVE_ROW::export_selected, "Export the selected", what});
            rows.push_back({SAVE_ROW::delete_selected, "Delete the selected", what});
        }
        for (size_t t = 0; t < page.titles.size(); ++t) {
            const xbox_saves::title_info &title = page.titles[t];
            if (title.saves.empty()) continue;
            rows.push_back({SAVE_ROW::heading, title.name.empty() ? title.id : title.name, {}, t});
            for (size_t n = 0; n < title.saves.size(); ++n) {
                const xbox_saves::save_info &save = title.saves[n];
                rows.push_back({SAVE_ROW::save, save.name.empty() ? save.id : save.name,
                                fatx::time_text(save.newest).substr(0, 16) + "   " + save_size_text(save.bytes), t, n});
            }
        }
        rows.push_back({SAVE_ROW::heading, "Import", {}, page.titles.size()});
        rows.push_back({SAVE_ROW::import, "Import saves from a .zip…"});
        // The custom soundtracks (the dashboard's Music): A exports one, X deletes it; WMA songs come in as one.
        if (page.listed) {
            rows.push_back({SAVE_ROW::heading, "Custom soundtracks", {}, page.titles.size()});
            for (const xbox_soundtracks::soundtrack &st : page.soundtracks.soundtracks) {
                char value[64];
                std::snprintf(value, sizeof value, "%zu %s · %u:%02u", st.songs.size(), st.songs.size() == 1 ? "song" : "songs",
                              st.milliseconds / 60000, st.milliseconds / 1000 % 60);
                rows.push_back({SAVE_ROW::soundtrack, st.name, value, page.titles.size(), 0, std::to_string(st.id)});
            }
            rows.push_back({SAVE_ROW::soundtrack_add, "Add WMA songs as a soundtrack…"});
        }
    }
    const auto focusable = [&](int i) {
        return i >= 0 && i < static_cast<int>(rows.size()) && rows[i].kind != SAVE_ROW::heading &&
               rows[i].kind != SAVE_ROW::note;
    };
    if (!focusable(saves_focus)) {
        saves_focus = 0;
        while (saves_focus < static_cast<int>(rows.size()) && !focusable(saves_focus)) ++saves_focus;
    }
    const auto move = [&](int d) {
        for (int i = saves_focus + d; i >= 0 && i < static_cast<int>(rows.size()); i += d)
            if (focusable(i)) { saves_focus = i; return; }
    };
    if (nav.up) move(-1);
    if (nav.down) move(1);

    const float message_h = page.message.empty() ? 0.0f : 30 * s + text_size(19 * s, page.message.c_str(), x1 - x0 - 48 * s).y;
    const float list_y1 = y1 - message_h;
    const float row_h = 56 * s, heading_h = 48 * s, note_h = 34 * s;
    std::vector<float> tops(rows.size());
    float y = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        tops[i] = y;
        y += rows[i].kind == SAVE_ROW::heading ? heading_h : rows[i].kind == SAVE_ROW::note ? note_h : row_h;
    }
    const float view = list_y1 - y0;
    float follow = saves_scroll;
    if (focusable(saves_focus)) {
        const float top = tops[saves_focus], bottom = top + row_h;
        if (top - heading_h < follow) follow = std::max(0.0f, top - heading_h);
        if (bottom > follow + view) follow = bottom - view;
    }
    const ImVec4 accent = family_color("xbox");
    const int list_id = saves_importing ? 31 : 30;
    scroll_bar(dl, s, list_id, x1 - 9 * s, y0, list_y1, y, saves_scroll, scaled(accent, 1.0f));
    scroll_view(list_id, wheel, saves_scroll, follow, y - view, row_h);

    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = left_click();
    bool chosen = nav.accept && focusable(saves_focus);
    dl->PushClipRect({x0, y0}, {x1, list_y1}, true);
    for (size_t i = 0; i < rows.size(); ++i) {
        const SAVE_ROW &row = rows[i];
        const float top = y0 + tops[i] - saves_scroll;
        if (top > list_y1 || top + row_h < y0) continue;
        if (row.kind == SAVE_ROW::heading) {
            // The game's icon before its name.
            float label_x = x0 + 24 * s;
            if (!saves_importing && row.title < page.titles.size())
                if (my_texture *icon = page.title_icon(app, page.titles[row.title])) {
                    dl->AddImage(icon->for_image(false), {label_x, top + 8 * s}, {label_x + 36 * s, top + 44 * s});
                    label_x += 46 * s;
                }
            text(dl, 16 * s, {label_x, top + 22 * s}, scaled(accent, 1.0f), row.label.c_str());
            continue;
        }
        if (row.kind == SAVE_ROW::note) {
            text_fit(dl, 19 * s, {x0 + 24 * s, top + 8 * s}, COL_DIM, row.label, x1 - x0 - 48 * s);
            continue;
        }
        const bool focused = static_cast<int>(i) == saves_focus;
        const ImVec2 a{x0 + 12 * s, top + 2 * s}, b{x1 - 12 * s, top + row_h - 4 * s};
        const bool over = mouse_here && mouse.x >= a.x && mouse.x < b.x && mouse.y >= a.y && mouse.y < b.y &&
                          mouse.y >= y0 && mouse.y < list_y1;
        if (over && (mouse_moved || wheel_view)) saves_focus = static_cast<int>(i);
        if (over && click) {
            saves_focus = static_cast<int>(i);
            chosen = true;
        }
        dl->AddRectFilled(a, b, focused ? COL_PANEL_FOCUS : COL_PANEL, 8 * s);
        if (focused) dl->AddRectFilled(a, {a.x + 5 * s, b.y}, scaled(accent, 1.0f), 8 * s, ImDrawFlags_RoundCornersLeft);
        const float text_y = top + (row_h - 2 * s - 22 * s) * 0.5f;
        const float value_room = (b.x - a.x) * 0.42f;
        // A save's box (filled when it is selected) and its icon at the row's start.
        float label_x = a.x + 22 * s;
        if (row.kind == SAVE_ROW::save && row.title < page.titles.size() &&
            row.save_index < page.titles[row.title].saves.size()) {
            const xbox_saves::title_info &title = page.titles[row.title];
            const bool on = page.is_selected(title.id, title.saves[row.save_index].id);
            const float box = 20 * s, box_y = (a.y + b.y - box) * 0.5f;
            if (on) {
                dl->AddRectFilled({label_x, box_y}, {label_x + box, box_y + box}, scaled(accent, 1.0f), 4 * s);
                const ImVec2 tick[3]{{label_x + 4 * s, box_y + 10 * s}, {label_x + 8.5f * s, box_y + 15 * s},
                                     {label_x + 16 * s, box_y + 5 * s}};
                dl->AddPolyline(tick, 3, COL_TEXT, 0, 2.5f * s);
            } else {
                dl->AddRect({label_x, box_y}, {label_x + box, box_y + box}, COL_DIM, 4 * s, 0, 1.5f * s);
            }
            label_x += box + 14 * s;
        }
        if (row.kind == SAVE_ROW::save && row.title < page.titles.size() &&
            row.save_index < page.titles[row.title].saves.size())
            if (my_texture *icon =
                    page.save_icon(app, page.titles[row.title], page.titles[row.title].saves[row.save_index])) {
                const float side = b.y - a.y - 8 * s;
                dl->AddImage(icon->for_image(false), {label_x, a.y + 4 * s}, {label_x + side, a.y + 4 * s + side});
                label_x += side + 14 * s;
            }
        text_fit(dl, 22 * s, {label_x, text_y}, focused ? COL_TEXT : COL_DIM, row.label,
                 b.x - label_x - value_room - 18 * s);
        if (!row.value.empty()) {
            const float w = std::min(text_size(20 * s, row.value.c_str()).x, value_room);
            text_fit(dl, 20 * s, {b.x - 20 * s - w, text_y + 1 * s}, COL_DIM, row.value, value_room);
        } else if (row.kind == SAVE_ROW::import) {
            text(dl, 22 * s, {b.x - 36 * s, text_y}, COL_DIM, "›");
        }
    }
    dl->PopClipRect();
    if (!page.message.empty())
        text(dl, 19 * s, {x0 + 24 * s, list_y1 + 14 * s}, page.failed ? rgba(255, 140, 90) : rgba(140, 220, 140),
             page.message.c_str(), x1 - x0 - 48 * s);

    const SAVE_ROW *focus = focusable(saves_focus) ? &rows[static_cast<size_t>(saves_focus)] : nullptr;
    const xbox_saves::save_info *focus_save = focus && focus->kind == SAVE_ROW::save
        ? &page.titles[focus->title].saves[focus->save_index] : nullptr;
    const bool focus_selected = focus_save && page.is_selected(page.titles[focus->title].id, focus_save->id);
    if (saves_importing) draw_footer(dl, s, {{"B", "Back"}, {"A", "Import"}});
    else if (focus_save)
        draw_footer(dl, s, {{"B", "Back"}, {"X", focus_selected ? "Unselect" : "Select"}, {"Y", "Export all of the game's"},
                            {"A", "Export"}});
    else draw_footer(dl, s, {{"B", "Back"}, {"A", "Choose"}});
    if (!focus) return;
    if (focus_save && nav.alt) {
        page.select(page.titles[focus->title].id, focus_save->id, !focus_selected);
        return;
    }
    if (focus && focus->kind == SAVE_ROW::soundtrack && nav.alt) {
        page.remove_soundtrack(app, static_cast<u32>(std::strtoul(focus->path.c_str(), nullptr, 10)));
        return;
    }
    // An export goes to the exports folder, named for the game and the save.
    const auto export_now = [&](const std::string &save_id) {
        const xbox_saves::title_info &title = page.titles[focus->title];
        const std::string path = page.export_path(app, title.id, save_id);
        if (page.export_saves(app, title.id, save_id, false, path))
            show_toast("Exported to " + std::filesystem::path(path).filename().string());
    };
    if (focus->kind == SAVE_ROW::save && nav.alt2) {
        export_now({});
        return;
    }
    if (!chosen) return;
    switch (focus->kind) {
    case SAVE_ROW::save:
        export_now(page.titles[focus->title].saves[focus->save_index].id);
        break;
    case SAVE_ROW::import:
        saves_files.clear();
        zips_in(games_dir, saves_files);
        zips_in(exports, saves_files);
        saves_importing = true;
        saves_focus = 0;
        saves_scroll = 0;
        break;
    case SAVE_ROW::file:
    case SAVE_ROW::import_all:
        if (focus->kind == SAVE_ROW::file) page.import(app, focus->path);
        else page.import(app, saves_files);
        if (!page.confirm_wanted) {
            saves_importing = false;
            saves_focus = 0;
        }
        break;
    case SAVE_ROW::select_all: {
        size_t all = 0;
        for (const xbox_saves::title_info &title : page.titles) all += title.saves.size();
        page.select_all(page.selected_saves().size() != all);
        break;
    }
    case SAVE_ROW::export_selected:
    case SAVE_ROW::delete_selected:
        if (page.selected_saves().empty()) {
            show_toast("Select saves first: X selects one");
        } else if (focus->kind == SAVE_ROW::delete_selected) {
            saves_delete_asked = true;
        } else {
            const std::string path = page.selected_export_path(app);
            if (page.export_selected(app, false, path))
                show_toast("Exported to " + std::filesystem::path(path).filename().string());
        }
        break;
    case SAVE_ROW::soundtrack: {
        const std::string folder = (std::filesystem::path(page.export_folder(app)) / "Soundtracks" / focus->label).string();
        page.export_soundtrack(app, static_cast<u32>(std::strtoul(focus->path.c_str(), nullptr, 10)), folder);
        break;
    }
    case SAVE_ROW::soundtrack_add: {
        // WMA files, named for their folder (an album's folder, as music is kept).
        std::string answer;
        if (!ui_script_answer(answer)) {
            const char *patterns[] = {"*.wma"};
            const char *picked = tinyfd_openFileDialog("WMA songs for a new soundtrack", nullptr, 1, patterns, "WMA songs", 1);
            answer = picked ? picked : "";
        }
        std::vector<std::string> files;
        for (size_t at = 0; at < answer.size();) {
            size_t end = answer.find('|', at);
            if (end == std::string::npos) end = answer.size();
            if (end > at) files.push_back(answer.substr(at, end - at));
            at = end + 1;
        }
        if (files.empty()) break;
        std::string name = std::filesystem::path(files[0]).parent_path().filename().string();
        if (name.empty()) name = "My soundtrack";
        page.import_soundtrack(app, name, files);
        break;
    }
    case SAVE_ROW::heading: case SAVE_ROW::note: break;
    }
}

void console_ui::render_xbox_saves_delete(imgui_emusyne_app &app, const nav_input &nav) {
    xbox_saves_page &page = app.xbox_saves;
    static constexpr const char *labels[]{"Delete them", "Cancel"};
    const bool first = !saves_delete_shown;
    saves_delete_shown = true;
    if (first) saves_delete_focus = 1; // Cancel first: a delete cannot be taken back
    if (!first && (nav.up || nav.down)) saves_delete_focus ^= 1;

    const std::vector<std::pair<std::string, std::string>> saves = page.selected_saves();
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const float s = std::max(0.5f, vp->Size.y / DESIGN_HEIGHT);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(vp->Pos, {vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y}, rgba(0, 0, 0, 170));
    const float w = std::min(820 * s, vp->Size.x - 32 * s), h = std::min(520 * s, vp->Size.y - 32 * s);
    const ImVec2 a{vp->Pos.x + (vp->Size.x - w) * 0.5f, vp->Pos.y + (vp->Size.y - h) * 0.5f}, b{a.x + w, a.y + h};
    dl->AddRectFilled(a, b, rgba(14, 16, 20, 250), 14 * s);
    const float x = a.x + 32 * s, wrap = w - 64 * s;
    text(dl, 28 * s, {x, a.y + 28 * s}, COL_TEXT, saves.size() == 1 ? "Delete this save?" : "Delete these saves?");
    float y = a.y + 78 * s;
    const size_t games = page.selected_games();
    std::string body = "Delete " + std::to_string(saves.size()) + (saves.size() == 1 ? " save of " : " saves of ") +
                       std::to_string(games) + (games == 1 ? " game" : " games") + " from the Xbox hard disk:";
    size_t listed = 0;
    for (const xbox_saves::title_info &title : page.titles)
        for (const xbox_saves::save_info &save : title.saves)
            if (page.is_selected(title.id, save.id) && listed++ < 4)
                body += "\n  " + (title.name.empty() ? title.id : title.name) + ": " +
                        (save.name.empty() ? save.id : save.name);
    if (listed > 4) body += "\n  and " + std::to_string(listed - 4) + " more";
    body += "\nThey cannot be brought back. Export them first to keep a copy.";
    text(dl, 19 * s, {x, y}, COL_DIM, body.c_str(), wrap);
    y += text_size(19 * s, body.c_str(), wrap).y + 18 * s;
    const ImU32 accent = scaled(family_color("xbox"), 1.0f);
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = !first && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    bool chosen = !first && nav.accept;
    const float row_h = 50 * s;
    for (int i = 0; i < 2; ++i, y += row_h) {
        const ImVec2 ra{a.x + 16 * s, y}, rb{b.x - 16 * s, y + row_h - 6 * s};
        const bool over = mouse.x >= ra.x && mouse.x < rb.x && mouse.y >= ra.y && mouse.y < rb.y;
        if (over && mouse_moved) saves_delete_focus = i; // the pointer picks as it moves, as the D-pad does
        if (click && over) {
            chosen = true;
            saves_delete_focus = i;
        }
        const bool focused = i == saves_delete_focus;
        if (focused) {
            dl->AddRectFilled(ra, rb, COL_PANEL_FOCUS, 8 * s);
            dl->AddRectFilled(ra, {ra.x + 5 * s, rb.y}, accent, 8 * s, ImDrawFlags_RoundCornersLeft);
        }
        text(dl, 22 * s, {ra.x + 22 * s, ra.y + (rb.y - ra.y - 22 * s) * 0.5f}, focused ? COL_TEXT : COL_DIM,
             i == 0 && saves.size() == 1 ? "Delete it" : labels[i]);
    }
    const int clicked = clickable_hints(dl, {x, b.y - 50 * s}, s, {{"A", "Choose"}, {"B", "Cancel"}}, !first);
    if (first) return;
    int answer = -1;
    if (chosen || clicked == 0) answer = saves_delete_focus;
    else if (nav.back || clicked == 1) answer = 1;
    if (answer < 0) return;
    saves_delete_asked = false;
    saves_delete_shown = false;
    if (answer == 0) page.remove(app, saves);
}

void console_ui::render_xbox_saves_answer(imgui_emusyne_app &app, const nav_input &nav) {
    xbox_saves_page &page = app.xbox_saves;
    static constexpr const char *labels[]{"Replace them", "Keep both", "Cancel"};
    static constexpr xbox_saves::existing_saves modes[]{xbox_saves::ES_replace, xbox_saves::ES_keep_both,
                                                        xbox_saves::ES_refuse};
    const bool first = !saves_answer_shown;
    saves_answer_shown = true;
    if (first) saves_answer_focus = 1;
    if (!first && nav.up) saves_answer_focus = (saves_answer_focus + 2) % 3;
    if (!first && nav.down) saves_answer_focus = (saves_answer_focus + 1) % 3;

    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const float s = std::max(0.5f, vp->Size.y / DESIGN_HEIGHT);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(vp->Pos, {vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y}, rgba(0, 0, 0, 170));
    const float w = std::min(820 * s, vp->Size.x - 32 * s), h = std::min(560 * s, vp->Size.y - 32 * s);
    const ImVec2 a{vp->Pos.x + (vp->Size.x - w) * 0.5f, vp->Pos.y + (vp->Size.y - h) * 0.5f}, b{a.x + w, a.y + h};
    dl->AddRectFilled(a, b, rgba(14, 16, 20, 250), 14 * s);
    const float x = a.x + 32 * s, wrap = w - 64 * s;
    text(dl, 28 * s, {x, a.y + 28 * s}, COL_TEXT, "Saves already on the disk");
    float y = a.y + 78 * s;
    std::string body = "The hard disk has these saves already:";
    for (size_t n = 0; n < page.pending_names.size() && n < 4; ++n) body += "\n  " + page.pending_names[n];
    if (page.pending_names.size() > 4) body += "\n  and " + std::to_string(page.pending_names.size() - 4) + " more";
    body += "\nKeep both puts the imported ones in as new saves.";
    text(dl, 19 * s, {x, y}, COL_DIM, body.c_str(), wrap);
    y += text_size(19 * s, body.c_str(), wrap).y + 18 * s;
    const ImU32 accent = scaled(family_color("xbox"), 1.0f);
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = !first && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    bool chosen = !first && nav.accept;
    const float row_h = 50 * s;
    for (int i = 0; i < 3; ++i, y += row_h) {
        const ImVec2 ra{a.x + 16 * s, y}, rb{b.x - 16 * s, y + row_h - 6 * s};
        const bool over = mouse.x >= ra.x && mouse.x < rb.x && mouse.y >= ra.y && mouse.y < rb.y;
        if (over && mouse_moved) saves_answer_focus = i; // the pointer picks as it moves, as the D-pad does
        if (click && over) {
            chosen = true;
            saves_answer_focus = i;
        }
        const bool focused = i == saves_answer_focus;
        if (focused) {
            dl->AddRectFilled(ra, rb, COL_PANEL_FOCUS, 8 * s);
            dl->AddRectFilled(ra, {ra.x + 5 * s, rb.y}, accent, 8 * s, ImDrawFlags_RoundCornersLeft);
        }
        text(dl, 22 * s, {ra.x + 22 * s, ra.y + (rb.y - ra.y - 22 * s) * 0.5f}, focused ? COL_TEXT : COL_DIM, labels[i]);
    }
    const int clicked = clickable_hints(dl, {x, b.y - 50 * s}, s, {{"A", "Choose"}, {"B", "Cancel"}}, !first);
    if (first) return;
    int answer = -1;
    if (chosen || clicked == 0) answer = saves_answer_focus;
    else if (nav.back || clicked == 1) answer = 2;
    if (answer < 0) return;
    page.answer(app, modes[answer]);
    saves_answer_shown = false;
    saves_importing = false;
    saves_focus = 0;
}

std::string console_ui::recent_toast() const { return ImGui::GetTime() < toast_until ? toast : std::string(); }

void console_ui::show_toast(std::string t) {
    toast = std::move(t);
    toast_until = ImGui::GetTime() + 3.0;
}

void console_ui::launch(imgui_emusyne_app &app, const game_entry &game) {
    // A computer is the full GUI's: in this interface alone, a panel says so instead.
    const hardware_catalog &catalog = get_hardware_catalog();
    if (const core_mode_description *mode = active ? catalog.find_core_mode(game.system) : nullptr)
        if (const core_family_description *f = catalog.find_core_family_for_mode(mode->id); f && f->computer) {
            computer_asked = f;
            return;
        }
    app_trace::mark("the menu launches %s", game.path.c_str());
    // An Xbox hard disk keeps no bundle: it starts as a disk does.
    if (game.machine && is_machine(std::filesystem::path(game.path).extension().string()))
        app.load_machine_bundle(game.path.c_str());
    else app.load_path_for_system(game.system, game.path.c_str(), false);
    hint_until = ImGui::GetTime() + 5.0;
}

void console_ui::quit_game(imgui_emusyne_app &app) {
    menu_open = false;
    resume_pending = false;
    app.do_power_off(false);
    app.close_machine();
    if (quit_with_game) { request_quit(); return; }
    // Back where it was chosen: the search of every system's games stays as it was.
    if (current != screen::search_all) current = family ? screen::games : screen::home;
}

// ── Settings ────────────────────────────────────────────────────────────────────────────────────

std::vector<std::string> console_ui::quick_options(imgui_emusyne_app &app) const {
    std::vector<std::string> keys;
    if (!family) return keys;
    const std::string id(family->id.value);
    std::string list = app.settings.get_console_value(("quick." + id).c_str());
    if (list.empty()) list = first_quick_options(id); // never changed
    for (size_t at = 0; at < list.size();) {
        const size_t comma = std::min(list.find(',', at), list.size());
        if (comma > at && list.compare(at, comma - at, "none") != 0) keys.push_back(list.substr(at, comma - at));
        at = comma + 1;
    }
    return keys;
}

void console_ui::toggle_quick_option(imgui_emusyne_app &app, const std::string &key) {
    if (!family) return;
    std::vector<std::string> keys = quick_options(app);
    if (const auto at = std::find(keys.begin(), keys.end(), key); at != keys.end()) keys.erase(at);
    else keys.push_back(key);
    std::string list;
    for (const std::string &each : keys) list += (list.empty() ? "" : ",") + each;
    // An emptied list stays empty ("none"), not the family's first one.
    app.settings.set_console_value(("quick." + std::string(family->id.value)).c_str(), list.empty() ? "none" : list.c_str());
}

std::vector<jsm_core_option> *console_ui::settings_options(imgui_emusyne_app &app, std::vector<jsm_core_option> &buffer,
                                                           const char *&core_key) {
    if (settings_live && app.fsys && app.fsys->sys) {
        core_key = AppSettings::sys_to_core_key(app.which);
        return &app.fsys->sys->options;
    }
    const core_mode_description *mode = family ? model(app, *family) : nullptr;
    core_key = mode ? AppSettings::sys_to_core_key(mode->system) : nullptr;
    if (!mode || !core_key) return nullptr;
    populate_core_options(mode->system, buffer);
    for (jsm_core_option &opt : buffer) {
        if (opt.kind == jsm_core_option::OPTION_STRING)
            std::snprintf(opt.str_value, sizeof(opt.str_value), "%s",
                          app.settings.get_core_option_str(core_key, opt.key, opt.str_value).c_str());
        else opt.value = app.settings.get_core_option(core_key, opt.key,
                                                      implied_option_default(app.settings, core_key, mode->system,
                                                                             opt.key, opt.value));
    }
    return &buffer;
}

// Debug options are the emulator's, not the system's: they go under Other settings.
static bool developer_option(const jsm_core_option &opt) {
    return opt.description && opt.description->category == "Debug";
}
static bool listed_option(const jsm_core_option &opt, bool live) {
    if (opt.kind == jsm_core_option::OPTION_STRING) return false;
    if (opt.runtime_only && !live) return false; // a running machine's actions
    return true;
}

static bool is_xbox_audio_choice_available(const jsm_core_option &opt, int idx,
                                           const AppSettings &settings, const char *core_key) {
    if (!opt.key[0] || idx < 0 || idx >= opt.num_choices) return true;
    const i32 val = opt.choices[idx].value;
    if (std::strcmp(opt.key, "headphones_spatial") == 0) {
        if (val == 2) return resolve_xbox_audio_route(settings, core_key).os_spatial_available;
        if (val == 3) return resolve_xbox_audio_route(settings, core_key).discrete_51_available;
    } else if (std::strcmp(opt.key, "speakers_layout") == 0) {
        if (val == 2) return resolve_xbox_audio_route(settings, core_key).speakers_51_available;
    } else if (std::strcmp(opt.key, "headphones_downmix") == 0 || std::strcmp(opt.key, "speakers_downmix") == 0) {
        if (val == xbox_audio_route::downmix_os) return resolve_xbox_audio_route(settings, core_key).os_spatial_available;
    }
    return true;
}

static bool option_available(imgui_emusyne_app &app, const jsm_core_option &opt);

// The sticks a running game's own settings cover (AppSettings' input_game sections, the first controller's):
// 2 an Xbox's two, 1 a Dreamcast's one, 0 none (no game, or a system without them).
static int game_sticks(imgui_emusyne_app &app, const char *core_key) {
    if (!app.fsys || !app.fsys->sys || !core_key || app.fsys->game_settings_id().empty()) return 0;
    const jsm::systems kind = app.fsys->sys->kind;
    return kind == jsm::systems::XBOX ? 2 : kind == jsm::systems::DREAMCAST ? 1 : 0;
}

// The microphones' rows, the same for every voice device (on or off, the mode, the recording dot, then the input
// whose gain and level show), and each live voice device's own input and output: in the Audio section, after the
// system's own audio options.
static void add_voice_rows(imgui_emusyne_app &app, std::vector<console_ui::settings_row> &rows) {
    using row_t = console_ui::settings_row;
    std::vector<row_t> voice{
        {row_t::mic_enabled, "Microphone"},
        {row_t::mic_mode, "Microphone mode"},
        {row_t::mic_indicator, "Recording indicator"},
        {row_t::mic_input, "Input"},
        {row_t::mic_gain, "Input gain"},
        {row_t::mic_level, "Input level"},
    };
    for (const std::string &label : app.voice.live_labels()) {
        voice.push_back({row_t::voice_input, label + ": microphone", label});
        if (app.voice.has_earpiece(label)) voice.push_back({row_t::voice_output, label + ": earpiece", label});
    }
    const auto heading = [](const row_t &r) { return r.kind == row_t::heading; };
    auto at = std::find_if(rows.begin(), rows.end(),
                           [](const row_t &r) { return r.kind == row_t::heading && r.label == "Microphone"; });
    if (at == rows.end()) {
        rows.push_back({row_t::heading, "Microphone"});
        at = rows.end();
    } else {
        at = std::find_if(std::next(at), rows.end(), heading);
    }
    rows.insert(at, voice.begin(), voice.end());
}

// The device after `now` in "" (the system default) and `names`, `step` places on.
static std::string next_device(const std::vector<std::string> &names, const std::string &now, int step) {
    const int n = static_cast<int>(names.size()) + 1;
    const auto found = std::find(names.begin(), names.end(), now);
    const int at = now.empty() || found == names.end() ? 0 : static_cast<int>(found - names.begin()) + 1;
    const int next = ((at + step) % n + n) % n;
    return next ? names[static_cast<size_t>(next - 1)] : std::string();
}

// A port of the running machine that takes a device now, and what it takes: the Peripherals page's choices.
struct port_choice {
    device_instance_id parent{};
    std::string port_id, label;
    const device_type_description *attached{};
    std::vector<const device_type_description *> types;
    bool empty_ok{};
};

static void add_live_ports(const emulation_session &session, device_instance_id parent_id, const std::string &prefix,
                           std::vector<port_choice> &out) {
    const device_instance *parent = session.find_device(parent_id);
    if (!parent || !parent->type) return;
    const hardware_catalog &catalog = get_hardware_catalog();
    for (const device_port_description &port : parent->type->ports) {
        if (port.attach_phase != CAP_runtime) continue;
        port_choice choice;
        for (const attachment_compatibility &candidate : catalog.find_compatible_endpoints(port))
            if (candidate.device && candidate.device->factory &&
                std::find(choice.types.begin(), choice.types.end(), candidate.device) == choice.types.end())
                choice.types.push_back(candidate.device);
        if (choice.types.empty()) continue;
        const device_instance *child = nullptr;
        for (const device_relationship &relationship : session.relationships())
            if (relationship.relation != DR_contained && relationship.parent_id == parent_id &&
                relationship.port_id == port.id.value) {
                child = session.find_device(relationship.child_id);
                break;
            }
        choice.parent = parent_id;
        choice.port_id = std::string(port.id.value);
        choice.label = prefix + std::string(port.label);
        choice.attached = child ? child->type : nullptr;
        choice.empty_ok = !port.min_occupants;
        const std::string child_prefix = choice.label + ", ";
        out.push_back(std::move(choice));
        if (child) add_live_ports(session, child->id, child_prefix, out);
    }
}

static std::vector<port_choice> live_ports(imgui_emusyne_app &app) {
    std::vector<port_choice> ports;
    const full_system *fsys = app.fsys;
    if (fsys && fsys->sys && fsys->machine && fsys->machine->devices)
        add_live_ports(*fsys->machine->devices, fsys->machine->root_device_id, "", ports);
    return ports;
}

static const port_choice *find_port(const std::vector<port_choice> &ports, const console_ui::settings_row &row) {
    for (const port_choice &port : ports)
        if (port.parent == row.device && port.port_id == row.key) return &port;
    return nullptr;
}

// The ports the host's inputs are assigned to: the running machine's when it is the system `core_key` names, else
// the catalog's.
static std::vector<controller_port> assignable_ports(imgui_emusyne_app &app, const char *core_key) {
    const full_system *fsys = app.fsys;
    const char *running = fsys && fsys->sys ? AppSettings::sys_to_core_key(fsys->sys->kind) : nullptr;
    if (core_key && running && std::strcmp(running, core_key) == 0 && fsys->machine && fsys->machine->devices)
        return controller_ports(core_key, fsys->machine->devices.get(), fsys->machine->root_device_id);
    return controller_ports(core_key, nullptr, 0);
}

// The system has a keyboard of its own (a computer's), built in or for a port.
static bool system_has_keyboard(const char *core_key) {
    if (!core_key) return false;
    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *mode = catalog.find_core_mode({core_key});
    const device_type_description *root = mode ? catalog.find_device_type(mode->root_device_type_id) : nullptr;
    if (!root) return false;
    for (const device_interface_description &interface : root->interfaces)
        if (interface.kind == HID_KEYBOARD) return true;
    for (const device_port_description &port : root->ports)
        for (const attachment_compatibility &compatible : catalog.find_compatible_endpoints(port))
            for (const device_interface_description &interface : compatible.device->interfaces)
                if (interface.kind == HID_KEYBOARD) return true;
    return false;
}

static std::string port_name(const std::vector<controller_port> &ports, int number) {
    if (number <= 0) return "None";
    for (const controller_port &port : ports)
        if (port.number == number) return port.label;
    return "Port " + std::to_string(number);
}

std::vector<console_ui::settings_row> console_ui::settings_rows(imgui_emusyne_app &app, settings_page page,
                                                                const std::vector<jsm_core_option> *options,
                                                                const char *core_key) const {
    std::vector<settings_row> rows;
    const char *xbox_ck = AppSettings::sys_to_core_key(jsm::systems::XBOX);
    const bool is_xbox_core = (core_key && xbox_ck && std::strcmp(core_key, xbox_ck) == 0);
    const auto add_options = [&](bool developer) {
        if (!options) return;
        std::string_view category{"\x01"};
        bool advanced_emitted = false;
        for (const jsm_core_option &opt : *options) {
            // What this computer cannot do is not offered (AirPods head tracking off a Mac), and
            // conditional Xbox audio options follow the resolved endpoint and sub-mode.
            if (!listed_option(opt, settings_live) || developer_option(opt) != developer ||
                !option_available(app, opt) || !xbox_audio_option_visible(opt.key, app.settings, core_key))
                continue;
            if (is_xbox_core && is_xbox_audio_managed_option(opt))
                continue;
            const std::string_view next = opt.description ? opt.description->category : std::string_view{};
            if (next == "Advanced") {
                if (!advanced_emitted) {
                    advanced_emitted = true;
                    rows.push_back({settings_row::heading, "Advanced"});
                    rows.push_back({settings_row::advanced_toggle, "Advanced options"});
                }
                if (!advanced_options_open) continue;
            } else if (next != category) {
                category = next;
                rows.push_back({settings_row::heading, developer ? "Developer" : next.empty() ? "Options" : std::string(next)});
            }
            rows.push_back({settings_row::option, opt.label, opt.key});
        }
    };
    if (page == settings_page::system) {
        if (!settings_live && family && offered_modes(app, *family).size() > 1) {
            rows.push_back({settings_row::heading, "System"});
            rows.push_back({settings_row::model, "Model"});
        }
        // The model's BIOS: its folder, each file as found there, and a search for them (not over a game).
        if (const core_mode_description *m = !settings_live && family ? model(app, *family) : nullptr; m && m->firmware) {
            rows.push_back({settings_row::heading, "BIOS"});
            rows.push_back({settings_row::bios_folder, "BIOS folder"});
            const std::vector<BIOSCheckResult> &files = bios_files(app, m->system);
            for (size_t i = 0; i < files.size(); ++i)
                rows.push_back({settings_row::bios_file, std::string(files[i].file->filename), "", static_cast<int>(i)});
            rows.push_back({settings_row::bios_find, "Find BIOS files…"});
        }
        // The folders its games list scans (not over a game).
        if (!settings_live && family) {
            rows.push_back({settings_row::heading, "Games folders"});
            const std::vector<std::string> folders = games_folders(app, *family);
            for (size_t i = 0; i < folders.size(); ++i)
                rows.push_back({settings_row::games_folder, folders[i], "", static_cast<int>(i)});
            rows.push_back({settings_row::games_folder_add, folders.empty() ? "Choose a games folder…" : "Add a games folder…"});
        }
        if (family && std::string_view(family->id.value) == "xbox360") {
            rows.push_back({settings_row::heading, "Hard drive"});
            rows.push_back({settings_row::x360_drive, "Hard drive and its games"});
            rows.push_back({settings_row::x360_protect, "Protect my saves"});
        }
        add_options(false);
        if (family && std::string_view(family->id.value) == "xbox") {
            rows.push_back({settings_row::heading, "Saves"});
            rows.push_back({settings_row::xbox_saves, "Game saves"});
            rows.push_back({settings_row::heading, "Hard disk"});
            rows.push_back({settings_row::xbox_disk, "Hard disk"});
            rows.push_back({settings_row::xbox_disk_new, "Make a new hard disk…"});
            rows.push_back({settings_row::xbox_disk_own, "Use Emusyne's own"});
            machine_construction_request request;
            configuration_error error;
            if (app.settings.get_machine_construction_request(jsm::systems::XBOX, request, error) && request.mode &&
                !request.mode->configuration.empty()) {
                rows.push_back({settings_row::heading, "Hardware"});
                for (const config_field_description &field : request.mode->configuration)
                    rows.push_back({settings_row::xbox_hardware, std::string(field.label), std::string(field.id.value)});
            }
        }
        rows.push_back({settings_row::heading, ""});
        rows.push_back({settings_row::audio, get_audio_ui_strings().page_title});
        rows.push_back({settings_row::controllers, "Controllers"});
        rows.push_back({settings_row::other_settings, "Other settings"});
    } else if (page == settings_page::audio) {
        const audio_ui_strings &astr = get_audio_ui_strings();
        if (is_xbox_core && is_xbox_audio_core_available(app.settings)) {
            rows.push_back({settings_row::heading, astr.presets_section});
            rows.push_back({settings_row::audio_preset, "Audio preset"});
            rows.push_back({settings_row::audio_reset, astr.reset_defaults});
            if (options) {
                std::vector<const jsm_core_option *> xbox_audio_opts;
                std::vector<const jsm_core_option *> adv_audio_opts;
                for (const jsm_core_option &opt : *options) {
                    if (!listed_option(opt, settings_live) || developer_option(opt) ||
                        !option_available(app, opt) || !is_xbox_audio_managed_option(opt) ||
                        !xbox_audio_option_visible(opt.key, app.settings, core_key))
                        continue;
                    if (is_xbox_audio_advanced_key(opt.key)) adv_audio_opts.push_back(&opt);
                    else xbox_audio_opts.push_back(&opt);
                }
                if (!xbox_audio_opts.empty()) {
                    rows.push_back({settings_row::heading, astr.xbox_audio_section});
                    for (const jsm_core_option *opt : xbox_audio_opts)
                        rows.push_back({settings_row::option, opt->label, opt->key});
                }
                if (!adv_audio_opts.empty()) {
                    rows.push_back({settings_row::heading, astr.advanced_section});
                    rows.push_back({settings_row::advanced_toggle, astr.advanced_toggle_label});
                    if (audio_advanced_open) {
                        for (const jsm_core_option *opt : adv_audio_opts)
                            rows.push_back({settings_row::option, opt->label, opt->key});
                    }
                }
            }
        }
        rows.push_back({settings_row::heading, astr.host_output_section});
        rows.push_back({settings_row::audio_rate, astr.output_sample_rate});
        rows.push_back({settings_row::audio_ramp, astr.startup_ramp});
        if (family && voice_audio::family_takes_voice(*family)) add_voice_rows(app, rows);
    } else if (page == settings_page::other) {
        rows.push_back({settings_row::heading, "Emulator"});
        // The systems offered: a build of one has none to choose, and they wait while a game runs.
        if (!settings_live && app.available_families().size() > 1) rows.push_back({settings_row::systems, "Systems"});
        rows.push_back({settings_row::fast_forward, "Fast-forward speed"});
        rows.push_back({settings_row::on_boot, "When a game starts"});
        rows.push_back({settings_row::perf_log, "Performance log"});
        rows.push_back({settings_row::inspector_memory, "Render Inspector memory"});
        rows.push_back({settings_row::save_report, "Make a bug report"});
        add_options(true);
        rows.push_back({settings_row::heading, "Interface"});
        rows.push_back({settings_row::window_mode, "Window"});
#if defined(_WIN32) || defined(__APPLE__)
        rows.push_back({settings_row::vrr_display, "Variable refresh rate display"});
#endif
        rows.push_back({settings_row::snap_refresh, "Sync to the display's refresh rate"});
        rows.push_back({settings_row::full_gui, "Full GUI"});
        rows.push_back({settings_row::picture_window, "Picture in its own window"});
#if !defined(__ANDROID__)
        rows.push_back({settings_row::notify_updates, "Notify me of updates to Emusyne"});
#endif
        rows.push_back({settings_row::hotkeys, "Hotkeys"});
        rows.push_back({settings_row::quit, "Quit"});
    } else if (page == settings_page::hotkeys) {
        rows.push_back({settings_row::heading, "Hotkeys"});
        rows.push_back({settings_row::controller_hotkeys, "Controller hotkeys"});
        for (const hotkey_action &h : hotkey_actions) rows.push_back({.kind = settings_row::hotkey, .label = h.label, .action = h.id});
        rows.push_back({settings_row::heading, "Light gun"});
        for (const lightgun_button &b : lightgun_buttons) rows.push_back({.kind = settings_row::hotkey, .label = b.label, .action = b.id});
        rows.push_back({settings_row::lightgun_border, "White border"});
    } else if (page == settings_page::xbox_patches) {
        if (!patch_why.empty()) {
            rows.push_back({settings_row::note, patch_why});
        } else {
            rows.push_back({settings_row::heading, patch_title});
            if (patch_lines.empty()) rows.push_back({settings_row::note, "No patches for this game yet"});
            for (const patch_line &line : patch_lines) {
                rows.push_back({settings_row::patch, line.file, line.file, line.on ? 1 : 0});
                rows.push_back({settings_row::note, "    " + line.status});
                rows.push_back({settings_row::patch_wide, "    Makes the game widescreen", line.file, line.widescreen ? 1 : 0});
                rows.push_back({settings_row::patch_remove, "    Remove", line.file});
            }
            rows.push_back({settings_row::heading, ""});
            rows.push_back({settings_row::patch_add, "Add a patch…"});
            rows.push_back({settings_row::note, "While a patch is on, the Xbox's network is off"});
        }
    } else if (page == settings_page::systems) {
        rows.push_back({settings_row::heading, "Every system"});
        rows.push_back({settings_row::systems_all, "All"});
        rows.push_back({settings_row::systems_none, "None"});
        // Each maker's systems under its name, the makers and their systems in alphabetical order.
        std::vector<const core_family_description *> families = app.available_families();
        std::sort(families.begin(), families.end(), [](const core_family_description *left, const core_family_description *right) {
            const std::string_view left_maker = core_family_maker(*left), right_maker = core_family_maker(*right);
            const auto less = [](std::string_view a, std::string_view b) {
                return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
                    return std::tolower(static_cast<unsigned char>(x)) < std::tolower(static_cast<unsigned char>(y));
                });
            };
            return left_maker != right_maker ? less(left_maker, right_maker) : less(left->label, right->label);
        });
        std::string_view maker{"\x01"};
        for (const core_family_description *f : families) {
            if (core_family_maker(*f) != maker) {
                maker = core_family_maker(*f);
                rows.push_back({settings_row::heading, maker.empty() ? "Others" : std::string(maker)});
            }
            rows.push_back({settings_row::system, gui_family_list_label(*f), std::string(f->id.value)});
        }
    } else if (page == settings_page::mapping_all) {
        rows.push_back({settings_row::heading, "On a controller"});
        for (int i = 0; i < input_layers::pad_place_count; ++i)
            rows.push_back({settings_row::map_generic_pad, input_layers::pad_places[i].label, "", i});
        rows.push_back({settings_row::heading, "On the keyboard"});
        for (int i = 0; i < input_layers::key_place_count; ++i)
            rows.push_back({settings_row::map_generic_key, input_layers::key_places[i].role, "", i});
        rows.push_back({settings_row::heading, ""});
        rows.push_back({settings_row::map_reset, "Reset all", "generic"});
    } else if (page == settings_page::mapping_type) {
        const std::vector<const device_type_description *> types = input_layers::controller_types(core_key);
        const device_type_description *type = nullptr;
        for (const device_type_description *t : types)
            if (t->id.value == mapping_type_id) type = t;
        const device_interface_description *interface = type ? input_layers::controller_interface(*type) : nullptr;
        if (!interface) {
            rows.push_back({settings_row::note, "This system has no controller to map"});
            return rows;
        }
        if (types.size() > 1) {
            rows.push_back({settings_row::heading, "Controller"});
            rows.push_back({settings_row::map_type_choice, "Controller"});
        }
        rows.push_back({settings_row::heading, "On a controller"});
        for (const hid_control_description &control : interface->controls)
            if (input_layers::mappable(control))
                rows.push_back({settings_row::map_type_pad, std::string(control.label), std::string(control.id.value)});
        rows.push_back({settings_row::heading, "On the keyboard"});
        for (const hid_control_description &control : interface->controls)
            if (input_layers::mappable(control))
                rows.push_back({settings_row::map_type_key, std::string(control.label), std::string(control.id.value)});
        rows.push_back({settings_row::heading, ""});
        rows.push_back({settings_row::map_reset, "Reset all", "type"});
    } else {
        // Each host input's port: port N's controller or light gun is player N.
        rows.push_back({settings_row::heading, "Which port each drives"});
        if (!gp::count()) rows.push_back({settings_row::note, "No controller connected"});
        for (int pad = 0; pad < gp::count(); ++pad) {
            const char *name = gp::name_idx(pad);
            rows.push_back({settings_row::pad_player, name && name[0] ? std::string(name) : "Controller " + std::to_string(pad + 1),
                            "", pad});
        }
        rows.push_back({settings_row::keyboard_player, "Keyboard"});
        // The mouse aims the light gun on its port, on systems that take one.
        {
            const std::vector<controller_port> ports = assignable_ports(app, core_key);
            if (std::any_of(ports.begin(), ports.end(), [](const controller_port &port) { return port.gun; })) {
                rows.push_back({settings_row::mouse_port, "Mouse (light gun)"});
                const int at = core_key ? app.mouse_port(core_key) : 0;
                for (const controller_port &port : ports)
                    if (settings_live && port.number == at && port.gun && port.occupant && !port.built_in &&
                        !light_gun_type(*port.occupant))
                        rows.push_back({settings_row::mouse_gun_replace,
                                        "Replace the " + std::string(port.occupant->label) + " with a light gun", "",
                                        port.number});
            }
        }
        // The running machine's ports: what is plugged into each, a controller's expansion slots under it.
        if (settings_live) {
            const std::vector<port_choice> ports = live_ports(app);
            if (!ports.empty()) rows.push_back({settings_row::heading, "What is plugged in"});
            const std::vector<imgui_emusyne_app::memory_unit_slot> card_slots = app.memory_unit_slots();
            for (const port_choice &port : ports) {
                rows.push_back({settings_row::port_device, port.label, port.port_id, 0, port.parent});
                // An Xbox controller slot's memory unit card: A puts a card file in, and a new one or out beside it.
                for (const imgui_emusyne_app::memory_unit_slot &slot : card_slots) {
                    if (slot.controller != port.parent || slot.port_id != port.port_id || slot.other) continue;
                    // The slot's own name ("Expansion slot B"): the row above names its controller port.
                    const size_t comma = port.label.rfind(", ");
                    const std::string name = comma == std::string::npos ? port.label : port.label.substr(comma + 2);
                    rows.push_back({settings_row::memory_card, name + " card", port.port_id, 0, port.parent});
                    if (app.memory_card_path(slot).empty())
                        rows.push_back({settings_row::memory_card_new, name + ": new card", port.port_id, 0, port.parent});
                    else
                        rows.push_back({settings_row::memory_card_eject, name + ": eject card", port.port_id, 0, port.parent});
                }
            }
            // Where a change is kept: the game's own layout, made by its first change.
            const full_system *running = app.fsys;
            if (!ports.empty() && running && running->sys && !running->port_layout_key.empty() &&
                !app.settings.has_game_peripheral_profile_selection(running->sys->kind,
                                                                    running->peripheral_profile_game_id())) {
                std::string game;
                if (app.port_layout_saved_for_game(&game)) {
                    rows.push_back({settings_row::note, "Saved for " + game});
                    rows.push_back({settings_row::port_layout_reset, "Reset to the default layout"});
                } else {
                    rows.push_back({settings_row::note, "The default layout; a change is saved for " + game});
                }
            }
        }
        // Which host input each button takes: the user's own controller and keys for every system, and one
        // controller type's own.
        rows.push_back({settings_row::heading, "Button mapping"});
        rows.push_back({settings_row::mapping_all, "All systems"});
        if (const std::string type_id = default_mapping_type(app, core_key); !type_id.empty())
            if (const device_type_description *type = get_hardware_catalog().find_device_type({type_id}))
                rows.push_back({settings_row::mapping_type, std::string(type->label)});
        rows.push_back({settings_row::heading, "Every game"});
        rows.push_back({settings_row::stick_dpad, "Left stick as D-pad"});
        // A Steam Deck's own controller: its rumble as Steam plays it, or as two simulated motors (gp::set_deck_rumble).
        if (gp::deck_rumble_available()) rows.push_back({settings_row::deck_rumble, "Rumble"});
        if (settings_live && game_sticks(app, core_key) == 2) {
            // Each controller's own, by port: a pad's sticks and triggers, a Steel Battalion controller's levers,
            // sight stick and pedals.
            for (const controller_port &port : assignable_ports(app, core_key)) {
                if (!port.occupant || light_gun_type(*port.occupant)) continue;
                const int n = port.number;
                rows.push_back({settings_row::heading, "This game: controller " + std::to_string(n)});
                if (port.occupant->id.value == "xbox.steel_battalion") {
                    static constexpr std::pair<const char *, const char *> controls[]{
                        {"aim_x", "Aiming lever X"}, {"aim_y", "Aiming lever Y"}, {"rotation", "Rotation lever"},
                        {"sight_x", "Sight change X"}, {"sight_y", "Sight change Y"}, {"pedal_left", "Left pedal"},
                        {"pedal_middle", "Middle pedal"}, {"pedal_right", "Right pedal"}};
                    for (const auto &[name, label] : controls) {
                        const std::string key = std::string("sb.") + name;
                        rows.push_back({settings_row::game_input_flag, std::string(label) + " invert", key + ".invert", 0, 0, n});
                        rows.push_back({settings_row::game_input_percent, std::string(label) + " dead zone", key + ".dead_zone", 0, 0, n});
                    }
                    continue;
                }
                rows.push_back({settings_row::game_input_flag, "Left stick invert X", "invert_x", 0, 0, n});
                rows.push_back({settings_row::invert_y, "Left stick invert Y", "", 0, 0, n});
                rows.push_back({settings_row::game_input_flag, "Right stick invert X", "invert_right_x", 0, 0, n});
                rows.push_back({settings_row::invert_y, "Right stick invert Y", "", 1, 0, n});
                rows.push_back({settings_row::stick_dead_zone, "Left stick anti-dead zone", "", 0, 0, n});
                rows.push_back({settings_row::stick_dead_zone, "Right stick anti-dead zone", "", 1, 0, n});
                rows.push_back({settings_row::trigger_dead_zone, "Left trigger anti-dead zone", "", 0, 0, n});
                rows.push_back({settings_row::trigger_dead_zone, "Right trigger anti-dead zone", "", 1, 0, n});
            }
        } else if (const int sticks = settings_live ? game_sticks(app, core_key) : 0) {
            const bool two = sticks == 2;
            rows.push_back({settings_row::heading, "This game"});
            rows.push_back({settings_row::invert_y, two ? "Left stick invert Y" : "Stick invert Y", "", 0});
            if (two) rows.push_back({settings_row::invert_y, "Right stick invert Y", "", 1});
            rows.push_back({settings_row::stick_dead_zone, two ? "Left stick anti-dead zone" : "Stick anti-dead zone", "", 0});
            if (two) rows.push_back({settings_row::stick_dead_zone, "Right stick anti-dead zone", "", 1});
            rows.push_back({settings_row::trigger_dead_zone, "Left trigger anti-dead zone", "", 0});
            rows.push_back({settings_row::trigger_dead_zone, "Right trigger anti-dead zone", "", 1});
        }
    }
    return rows;
}

// The controller type player 1 (port 1) has in the running game of the system `core_key` names: its controller's or
// its light gun's; empty without one.
static std::string live_controller_type(imgui_emusyne_app &app, const char *core_key) {
    full_system *fsys = app.fsys;
    if (!core_key || !fsys || !fsys->sys || !fsys->machine || !fsys->machine->devices) return {};
    const char *running = AppSettings::sys_to_core_key(fsys->sys->kind);
    if (!running || std::strcmp(running, core_key) != 0) return {};
    const emulation_session &session = *fsys->machine->devices;
    const device_interface_instance *interface =
        fsys->io.controller1.vec ? session.find_interface(HID_CONTROLLER, &fsys->io.controller1.get()) : nullptr;
    if (!interface && fsys->io.lightguns[0].vec)
        interface = session.find_interface(HID_LIGHTGUN, &fsys->io.lightguns[0].get());
    const device_instance *owner = interface ? session.find_device(interface->owner_id) : nullptr;
    return owner && owner->type ? std::string(owner->type->id.value) : std::string();
}

std::string console_ui::default_mapping_type(imgui_emusyne_app &app, const char *core_key) const {
    const std::vector<const device_type_description *> types = input_layers::controller_types(core_key);
    if (types.empty()) return {};
    const auto offered = [&](std::string_view id) {
        return std::any_of(types.begin(), types.end(), [&](const device_type_description *t) { return t->id.value == id; });
    };
    if (const std::string live = live_controller_type(app, core_key); !live.empty() && offered(live)) return live;
    if (const std::string last = app.settings.get_port_type(core_key, 1); !last.empty() && offered(last)) return last;
    return std::string(types.front()->id.value);
}

jsm::systems console_ui::mapping_system(imgui_emusyne_app &app) const {
    if (settings_live && app.fsys && app.fsys->sys) return app.fsys->sys->kind;
    if (const core_mode_description *mode = family ? model(app, *family) : nullptr) return mode->system;
    return jsm::systems::NES;
}

// The control a "this controller" mapping row names.
static const hid_control_description *mapping_control(std::string_view type_id, std::string_view control_id) {
    const device_type_description *type = get_hardware_catalog().find_device_type({type_id});
    const device_interface_description *interface = type ? input_layers::controller_interface(*type) : nullptr;
    if (!interface) return nullptr;
    for (const hid_control_description &control : interface->controls)
        if (control.id.value == control_id) return &control;
    return nullptr;
}

console_ui::mapping_state console_ui::mapping_row_state(imgui_emusyne_app &app, const settings_row &row,
                                                         const char *core_key) const {
    using input_layers::source;
    mapping_state state;
    switch (row.kind) {
    case settings_row::map_generic_pad: case settings_row::map_generic_key: {
        const bool pad = row.kind == settings_row::map_generic_pad;
        const input_layers::place_binding p = input_layers::generic_place(app.settings, pad, row.index);
        state.set_here = p.set;
        state.value = p.set || p.swapped ? input_layers::binding_name(p.binding)
                    : pad ? input_layers::pad_places[row.index].label : input_layers::key_places[row.index].label;
        state.from = input_layers::source_label(p.set ? source::all_systems : source::built_in, p.swapped,
                                                !p.binding.is_none());
        break;
    }
    case settings_row::map_type_pad: case settings_row::map_type_key: {
        const hid_control_description *control = mapping_control(mapping_type_id, row.key);
        if (!control || !core_key) break;
        const bool pad = row.kind == settings_row::map_type_pad;
        const input_layers::resolved r =
            input_layers::resolve(app.settings, core_key, mapping_system(app), 1, mapping_type_id, *control);
        const source from = pad ? r.pad_from : r.key_from;
        const Binding &b = pad ? r.pad : r.key;
        if (!b.is_none()) state.value = input_layers::binding_name(b);
        else if (pad && r.trigger_axis >= 0)
            state.value = input_layers::pad_places[input_layers::pad_place_for_axis(r.trigger_axis)].label;
        else state.value = "None";
        const bool swapped = pad ? r.pad_swapped : r.key_swapped;
        state.from = from == source::player ? port_name(assignable_ports(app, core_key), 1)
                   : input_layers::source_label(from, swapped, !b.is_none() || (pad && r.trigger_axis >= 0));
        state.set_here = from == source::controller || from == source::player;
        break;
    }
    case settings_row::map_type_choice:
        if (const device_type_description *type = get_hardware_catalog().find_device_type({mapping_type_id}))
            state.value = std::string(type->label);
        break;
    default: break;
    }
    return state;
}

void console_ui::set_mapping(imgui_emusyne_app &app, const settings_row &row, const char *core_key, const Binding &b) {
    switch (row.kind) {
    case settings_row::map_generic_pad: case settings_row::map_generic_key:
        input_layers::set_generic(app.settings, row.kind == settings_row::map_generic_pad, row.index, b);
        break;
    case settings_row::map_type_pad: case settings_row::map_type_key: {
        const hid_control_description *control = mapping_control(mapping_type_id, row.key);
        if (!control || !core_key) break;
        const bool pad = row.kind == settings_row::map_type_pad;
        app.settings.set_type_binding(mapping_type_id, control->id.value, pad, b);
        // It takes the place of the players' own bindings for this button on this system.
        input_layers::clear_player_bindings(app.settings, core_key, mapping_type_id, *control, pad);
        break;
    }
    default: break;
    }
}

void console_ui::clear_mapping(imgui_emusyne_app &app, const settings_row &row, const char *core_key) {
    using input_layers::source;
    bool cleared = false;
    switch (row.kind) {
    case settings_row::map_generic_pad:
        cleared = !app.settings.get_generic_pad(row.index).is_none();
        if (cleared) app.settings.clear_generic_pad(row.index);
        break;
    case settings_row::map_generic_key:
        cleared = !app.settings.get_generic_key(row.index).is_none();
        if (cleared) app.settings.clear_generic_key(row.index);
        break;
    case settings_row::map_type_pad: case settings_row::map_type_key: {
        const hid_control_description *control = mapping_control(mapping_type_id, row.key);
        if (!control || !core_key) break;
        const bool pad = row.kind == settings_row::map_type_pad;
        const input_layers::resolved r =
            input_layers::resolve(app.settings, core_key, mapping_system(app), 1, mapping_type_id, *control);
        const source from = pad ? r.pad_from : r.key_from;
        if (from == source::player) {
            input_layers::clear_player_bindings(app.settings, core_key, mapping_type_id, *control, pad);
            cleared = true;
        } else if (from == source::controller) {
            app.settings.clear_type_binding(mapping_type_id, control->id.value, pad);
            cleared = true;
        }
        break;
    }
    default: break;
    }
    const mapping_state now = mapping_row_state(app, row, core_key);
    show_toast(row.label + (!cleared ? std::string(": nothing set here")
                            : ": " + now.value + (now.from.empty() ? std::string() : " (" + now.from + ")")));
}

static jsm_core_option *find_option(std::vector<jsm_core_option> *options, const std::string &key) {
    if (!options) return nullptr;
    for (jsm_core_option &opt : *options)
        if (key == opt.key) return &opt;
    return nullptr;
}

static bool option_available(imgui_emusyne_app &app, const jsm_core_option &opt) {
    return !opt.description || frontend_capability_available(opt.description->required_capability_id, app.settings,
                                                             app.device && app.device->frag_stores_atomics);
}

// The running game's dead zone a row shows (the first controller's), in percent.
static int game_dead_zone(imgui_emusyne_app &app, const console_ui::settings_row &row, const char *core_key,
                          const std::string &game_id) {
    const bool right = row.index != 0;
    return row.kind == console_ui::settings_row::stick_dead_zone
        ? app.settings.get_game_input_dead_zone(core_key, game_id.c_str(), row.port, right)
        : app.settings.get_game_input_trigger_dead_zone(core_key, game_id.c_str(), row.port, right);
}
static void set_game_dead_zone(imgui_emusyne_app &app, const console_ui::settings_row &row, const char *core_key,
                               const std::string &game_id, int percent) {
    // A value set off the grid elsewhere (the desktop's slider) lands back on it.
    percent = std::clamp(percent / dead_zone_step * dead_zone_step, 0, 95);
    const bool right = row.index != 0;
    if (row.kind == console_ui::settings_row::stick_dead_zone)
        app.settings.set_game_input_dead_zone(core_key, game_id.c_str(), row.port, right, percent);
    else app.settings.set_game_input_trigger_dead_zone(core_key, game_id.c_str(), row.port, right, percent);
}
static bool game_inverted(imgui_emusyne_app &app, const console_ui::settings_row &row, const char *core_key,
                          const std::string &game_id) {
    return row.index ? app.settings.get_game_input_invert_right_y(core_key, game_id.c_str(), row.port)
                     : app.settings.get_game_input_invert_y(core_key, game_id.c_str(), row.port);
}

// An Xbox hardware row's field and its value, as Settings keeps the machine its games start with.
struct xbox_hardware_field {
    machine_construction_request request;
    const config_field_description *field{};
    const configuration_value *value{};
};
static xbox_hardware_field xbox_hardware(imgui_emusyne_app &app, const console_ui::settings_row &row) {
    xbox_hardware_field found;
    configuration_error error;
    if (!app.settings.get_machine_construction_request(jsm::systems::XBOX, found.request, error) || !found.request.mode)
        return found;
    for (const config_field_description &field : found.request.mode->configuration)
        if (field.id.value == row.key) found.field = &field;
    if (const resolved_configuration_entry *entry = found.request.configuration.find(row.key))
        found.value = &entry->value;
    if (!found.value) found.field = nullptr;
    return found;
}

void console_ui::change_setting(imgui_emusyne_app &app, const settings_row &row, int step,
                                std::vector<jsm_core_option> *options, const char *core_key) {
    switch (row.kind) {
    case settings_row::model: {
        if (!family) return;
        const auto modes = offered_modes(app, *family);
        const core_mode_description *now = model(app, *family);
        const auto at = std::find(modes.begin(), modes.end(), now) - modes.begin();
        const auto n = static_cast<std::ptrdiff_t>(modes.size());
        const core_mode_description *next = modes[static_cast<size_t>(((at + step) % n + n) % n)];
        app.settings.set_console_value(("model." + std::string(family->id.value)).c_str(),
                                       std::string(next->id.value).c_str());
        scope_mode.clear(); // the launch's model gives way to the one chosen
        games(app, *family, true);
        break;
    }
    case settings_row::option: {
        jsm_core_option *opt = find_option(options, row.key);
        if (!opt || !core_key || !option_available(app, *opt)) return;
        const bool live = settings_live && app.fsys && app.fsys->sys;
        if (opt->kind == jsm_core_option::OPTION_BUTTON) {
            if (!live || step == 0) return;
            opt->value++; // latch; never persisted (runtime_only)
            if (opt->consumer == COC_core) app.fsys->sys->option_changed(opt->key, opt->value);
            return;
        }
        const i32 prev_value = opt->value;
        if (opt->kind == jsm_core_option::OPTION_BOOL) opt->value = opt->value ? 0 : 1;
        else if (opt->num_choices > 0) {
            const int n = opt->num_choices;
            const int delta = step ? step : 1;
            int idx = opt->choice_index();
            for (int probe = 0; probe < n; ++probe) {
                idx = ((idx + delta) % n + n) % n;
                if (is_xbox_audio_choice_available(*opt, idx, app.settings, core_key)) break;
            }
            opt->value = opt->choices[idx].value;
        }
        if (!opt->runtime_only) {
            app.settings.set_core_option(core_key, opt->key, opt->value);
            if (opt->value != prev_value)
                sync_xbox_audio_option_change(app.settings, core_key, opt->key, opt->value,
                                              live ? app.fsys->sys : nullptr);
        }
        const u32 active_ch = live ? app.fsys->active_audio_ring_channels : 0;
        const bool is_live_audio = xbox_audio_option_live(opt->key, app.settings, core_key, active_ch);
        if (live && opt->consumer == COC_core && !opt->construct_only && is_live_audio)
            app.fsys->sys->option_changed(opt->key, opt->value);
        else if (live && (opt->construct_only || !is_live_audio))
            show_toast("Takes effect the next time the game starts");
        if (live && is_live_audio &&
            (xbox_audio_route_key(opt->key) || std::strcmp(opt->key, "head_tracking") == 0))
            app.fsys->apply_live_xbox_audio(app.settings);
        // Off the default of an option that warns about it.
        if (opt->description && !opt->description->leave_warning.empty() &&
            prev_value == opt->description->default_integer && opt->value != prev_value)
            notify(std::string(opt->description->leave_warning));
        break;
    }
    case settings_row::advanced_toggle: {
        const bool in_audio = settings_live ? (menu_page == 7) : (current == screen::audio_settings);
        if (in_audio) audio_advanced_open = !audio_advanced_open;
        else advanced_options_open = !advanced_options_open;
        break;
    }
    case settings_row::audio:
        if (step) return;
        if (settings_live) { audio_back = menu_page; menu_page = 7; }
        else current = screen::audio_settings;
        settings_focus = 0;
        list_scroll = 0;
        break;
    case settings_row::audio_preset: {
        const audio_ui_strings &astr = get_audio_ui_strings();
        const int cur = detect_xbox_audio_preset(app.settings, app.fsys);
        const int n = static_cast<int>(astr.preset_names.size());
        const int delta = step ? step : 1;
        const int next = cur < 0 ? (delta < 0 ? n - 1 : 0) : ((cur + delta) % n + n) % n;
        const audio_preset_result res = apply_xbox_audio_preset(app.settings, app.fsys, next);
        if (res.applied) show_toast(res.restart_required ? astr.status_restart_eeprom : astr.status_preset_applied);
        break;
    }
    case settings_row::audio_reset: {
        if (step) return;
        const audio_ui_strings &astr = get_audio_ui_strings();
        const audio_preset_result res = reset_xbox_audio_defaults(app.settings, app.fsys);
        if (res.applied) show_toast(res.restart_required ? astr.status_restart_eeprom : astr.status_defaults_restored);
        break;
    }
    case settings_row::audio_rate: {
        const std::vector<u32> &rates = host_audio_rates(app.fsys);
        const u32 cur = app.settings.get_audio_output_rate();
        const int count = static_cast<int>(rates.size()) + 1;
        int idx = 0;
        if (cur != 0) {
            for (size_t i = 0; i < rates.size(); ++i) {
                if (rates[i] == cur) { idx = static_cast<int>(i) + 1; break; }
            }
        }
        const int delta = step ? step : 1;
        const int next = ((idx + delta) % count + count) % count;
        const u32 new_rate = next == 0 ? 0u : rates[static_cast<size_t>(next - 1)];
        app.settings.set_audio_output_rate(new_rate);
        if (app.fsys && app.fsys->sys && new_rate != 0)
            show_toast("Takes effect the next time the game starts");
        break;
    }
    case settings_row::audio_ramp: {
        const int cur = std::clamp(app.settings.get_audio_prime_padding(), 0, 3);
        const int delta = step ? step : 1;
        app.settings.set_audio_prime_padding(((cur + delta) % 4 + 4) % 4);
        break;
    }
    case settings_row::fast_forward: {
        const int speed = std::clamp(app.settings.get_ff_speed_global() + (step ? step : 1) * 100, 200, 1600);
        app.settings.set_ff_speed_global(speed);
        break;
    }
    case settings_row::on_boot: {
        // Without the full GUI a game always starts (Play or the latest save): Pause is the full GUI's.
        const int now = static_cast<int>(app.on_boot_action()), count = active ? 2 : 3;
        app.settings.set_on_boot_action(static_cast<AppSettings::OnBootAction>(((now + (step ? step : 1)) % count + count) % count));
        break;
    }
    case settings_row::stick_dpad: app.settings.set_stick_as_dpad(!app.settings.get_stick_as_dpad()); break;
    case settings_row::controllers:
        if (step) return;
        if (settings_live) { controllers_back = menu_page; menu_page = 3; }
        else current = screen::controllers;
        settings_focus = 0;
        list_scroll = 0;
        break;
    case settings_row::mapping_all: case settings_row::mapping_type:
        if (step) return;
        if (row.kind == settings_row::mapping_type) mapping_type_id = default_mapping_type(app, core_key);
        if (settings_live) menu_page = row.kind == settings_row::mapping_all ? 5 : 6;
        else current = row.kind == settings_row::mapping_all ? screen::mapping_all : screen::mapping_type;
        settings_focus = 0;
        list_scroll = 0;
        break;
    case settings_row::map_type_choice: {
        const std::vector<const device_type_description *> types = input_layers::controller_types(core_key);
        if (types.empty()) return;
        size_t at = 0;
        for (size_t i = 0; i < types.size(); ++i)
            if (types[i]->id.value == mapping_type_id) at = i;
        const auto n = static_cast<std::ptrdiff_t>(types.size());
        mapping_type_id = types[static_cast<size_t>(((static_cast<std::ptrdiff_t>(at) + (step ? step : 1)) % n + n) % n)]->id.value;
        break;
    }
    case settings_row::map_generic_pad: case settings_row::map_generic_key: case settings_row::map_type_pad:
    case settings_row::map_type_key:
        // A waits for the input that becomes the binding (render_settings), from the next frame: this frame's press
        // is A's.
        if (step) return;
        waits = wait_for::mapping;
        binding_row = row;
        binding_label = row.label;
        binding_until = ImGui::GetTime() + 5.0;
        (void)Binding::capture_any();
        break;
    case settings_row::map_reset:
        if (step) return;
        if (row.key == "generic") {
            app.settings.clear_generic_all();
            show_toast("Every system's buttons are on their default places");
        } else {
            app.settings.clear_type_all(mapping_type_id);
            if (const device_type_description *type = get_hardware_catalog().find_device_type({mapping_type_id}))
                if (const device_interface_description *interface = input_layers::controller_interface(*type))
                    for (const hid_control_description &control : interface->controls)
                        if (input_layers::mappable(control))
                            for (const bool pad : {false, true})
                                input_layers::clear_player_bindings(app.settings, core_key, mapping_type_id, control, pad);
            show_toast("This controller's buttons follow All systems again");
        }
        break;
    case settings_row::pad_player: case settings_row::keyboard_player: {
        if (!core_key) return;
        // None, then the system's ports in order; an empty port of the running machine gets its controller.
        const int pad = row.kind == settings_row::pad_player ? row.index : -1;
        std::vector<int> choices{0};
        for (const controller_port &port : assignable_ports(app, core_key)) choices.push_back(port.number);
        const int now = pad >= 0 ? app.pad_port(core_key, pad) : app.settings.get_kbd_player(core_key);
        const auto at = std::find(choices.begin(), choices.end(), now) - choices.begin();
        const auto n = static_cast<std::ptrdiff_t>(choices.size());
        const std::ptrdiff_t from = at == n ? 0 : at;
        app.assign_input_port(core_key, pad, choices[static_cast<size_t>(((from + (step ? step : 1)) % n + n) % n)]);
        break;
    }
    case settings_row::mouse_port: {
        if (!core_key) return;
        // None, then the ports that take a light gun; an empty port of the running machine gets one.
        std::vector<int> choices{0};
        for (const controller_port &port : assignable_ports(app, core_key))
            if (port.gun) choices.push_back(port.number);
        const auto at = std::find(choices.begin(), choices.end(), app.mouse_port(core_key)) - choices.begin();
        const auto n = static_cast<std::ptrdiff_t>(choices.size());
        const std::ptrdiff_t from = at == n ? 0 : at;
        app.assign_mouse_port(core_key, choices[static_cast<size_t>(((from + (step ? step : 1)) % n + n) % n)], false);
        break;
    }
    case settings_row::port_layout_reset:
        if (step) return;
        app.reset_port_layout();
        show_toast("This game's ports follow the default layout again");
        break;
    case settings_row::mouse_gun_replace:
        if (step || !core_key) return;
        app.assign_mouse_port(core_key, row.index, true);
        show_toast(port_name(assignable_ports(app, core_key), row.index) + ": a light gun");
        break;
    case settings_row::port_device: {
        const std::vector<port_choice> ports = live_ports(app);
        const port_choice *port = find_port(ports, row);
        if (!port) return;
        // Its choices in order: nothing (where the port may be empty), then each device it takes.
        std::vector<const device_type_description *> choices;
        if (port->empty_ok) choices.push_back(nullptr);
        choices.insert(choices.end(), port->types.begin(), port->types.end());
        const auto at = std::find(choices.begin(), choices.end(), port->attached) - choices.begin();
        const auto n = static_cast<std::ptrdiff_t>(choices.size());
        const device_type_description *next = choices[static_cast<size_t>(((at + (step ? step : 1)) % n + n) % n)];
        if (next == port->attached) return;
        if (app.change_port_device(port->parent, port->port_id, next ? next->id.value : std::string_view{}))
            show_toast(row.label + ": " + (next ? std::string(next->label) : std::string("None")));
        else
            show_toast(row.label + ": could not plug in " + (next ? std::string(next->label) : std::string("nothing")));
        break;
    }
    case settings_row::deck_rumble:
        app.settings.set<setting::deck_rumble>(app.settings.get<setting::deck_rumble>() == 1 ? 0 : 1);
        break;
    case settings_row::invert_y: {
        const std::string game_id = app.fsys ? app.fsys->game_settings_id() : std::string();
        if (!core_key || game_id.empty()) return;
        const bool now = game_inverted(app, row, core_key, game_id);
        if (row.index) app.settings.set_game_input_invert_right_y(core_key, game_id.c_str(), row.port, !now);
        else app.settings.set_game_input_invert_y(core_key, game_id.c_str(), row.port, !now);
        break;
    }
    case settings_row::game_input_flag: case settings_row::game_input_percent: {
        const std::string game_id = app.fsys ? app.fsys->game_settings_id() : std::string();
        if (!core_key || game_id.empty()) return;
        if (row.kind == settings_row::game_input_flag)
            app.settings.set_game_input_flag(core_key, game_id.c_str(), row.port, row.key,
                                             !app.settings.get_game_input_flag(core_key, game_id.c_str(), row.port, row.key));
        else {
            const int now = app.settings.get_game_input_percent(core_key, game_id.c_str(), row.port, row.key);
            app.settings.set_game_input_percent(core_key, game_id.c_str(), row.port, row.key,
                std::clamp((now / dead_zone_step + (step ? step : 1)) * dead_zone_step, 0, 95));
        }
        break;
    }
    case settings_row::stick_dead_zone: case settings_row::trigger_dead_zone: {
        const std::string game_id = app.fsys ? app.fsys->game_settings_id() : std::string();
        if (!core_key || game_id.empty()) return;
        set_game_dead_zone(app, row, core_key, game_id, game_dead_zone(app, row, core_key, game_id) + (step ? step : 1) * dead_zone_step);
        break;
    }
    case settings_row::memory_card: case settings_row::memory_card_new: case settings_row::memory_card_eject: {
        if (step) return;
        for (const imgui_emusyne_app::memory_unit_slot &slot : app.memory_unit_slots()) {
            if (slot.controller != row.device || slot.port_id != row.key) continue;
            if (row.kind == settings_row::memory_card_eject) {
                app.eject_memory_card(slot);
                show_toast(slot.label + ": the card is out");
                break;
            }
            const bool create = row.kind == settings_row::memory_card_new;
            const std::string path = app.choose_memory_card(slot, create);
            std::string error;
            if (path.empty()) break;
            if (app.insert_memory_card(slot, path, create, error))
                show_toast(slot.label + ": " + std::filesystem::path(path).filename().string() + " is in");
            else show_toast(error);
            break;
        }
        break;
    }
    case settings_row::bios_folder: case settings_row::bios_find: {
        if (step) return;
        const core_mode_description *m = family ? model(app, *family) : nullptr;
        if (!m) return;
        if (row.kind == settings_row::bios_folder) choose_bios_folder(app, m->system);
        else find_bios();
        break;
    }
    case settings_row::bios_file: {
        if (step) return;
        const core_mode_description *m = family ? model(app, *family) : nullptr;
        if (m) choose_bios_file(app, m->system, row.index);
        break;
    }
    case settings_row::games_folder: case settings_row::games_folder_add:
        if (step || !family) return;
        if (row.kind == settings_row::games_folder) remove_folder(app, *family, row.index);
        else choose_folder(app, *family);
        break;
    case settings_row::window_mode:
        windowed = !windowed;
        app.settings.set_console_value("windowed", windowed ? "1" : "0");
        if (active) app.fullscreen_mode = !windowed; // the full GUI's window is the desktop's choice
        break;
    case settings_row::other_settings:
        if (step) return;
        if (settings_live) menu_page = 2;
        else current = screen::other_settings;
        settings_focus = 0;
        list_scroll = 0;
        break;
    case settings_row::full_gui:
        if (active) full_gui_on(app);
        else set_full_gui(app, false);
        break;
    case settings_row::picture_window:
        app.settings.set<setting::picture_window>(!app.settings.get<setting::picture_window>());
        break;
    case settings_row::perf_log:
        app.settings.set<setting::perf_log>(app.settings.get<setting::perf_log>() ? 0 : 1);
        break;
    case settings_row::controller_hotkeys: {
        constexpr int n = static_cast<int>(std::size(imgui_emusyne_app::controller_hotkey_names));
        app.settings.set<setting::controller_hotkeys>(((app.settings.get<setting::controller_hotkeys>() + (step ? step : 1)) % n + n) % n);
        break;
    }
    case settings_row::vrr_display:
        app.vrr_display = !app.vrr_display;
        app.settings.set_setting_bool("vrr_display", app.vrr_display);
        break;
    case settings_row::snap_refresh:
        app.settings.set<setting::display_sync>((app.display_sync(app.settings) + 3 + (step ? step : 1)) % 3);
        break;
    case settings_row::notify_updates:
        app.settings.set<setting::notify_updates>(!app.settings.get<setting::notify_updates>());
        app.settings.set<setting::notify_updates_asked>(true);
        break;
    case settings_row::inspector_memory: {
        const int quarters = std::clamp(app.settings.get<setting::inspector_memory>(), 1, 3);
        app.settings.set<setting::inspector_memory>(((quarters - 1 + (step ? step : 1)) % 3 + 3) % 3 + 1);
        break;
    }
    case settings_row::save_report:
        if (!step) save_bug_report(app);
        break;
    case settings_row::hotkeys:
        if (step) return;
        if (settings_live) menu_page = 4;
        else current = screen::hotkeys;
        settings_focus = 0;
        list_scroll = 0;
        break;
    case settings_row::hotkey:
        // A waits for the input that becomes the hotkey (render_settings), from the next frame: this frame's press
        // is A's. The hotkeys stand down from now (Binding::capturing).
        if (step) return;
        waits = wait_for::hotkey;
        binding_action = row.action;
        binding_wait.begin();
        binding_label = row.label;
        binding_until = ImGui::GetTime() + 5.0;
        (void)Binding::capture_any();
        break;
    case settings_row::xbox_disk: case settings_row::xbox_disk_new: case settings_row::xbox_disk_own: {
        if (step) return;
        std::string error;
        bool changed = true;
        if (row.kind == settings_row::xbox_disk) changed = app.choose_xbox_disk(error);
        else if (row.kind == settings_row::xbox_disk_new) changed = app.make_new_xbox_disk(error);
        else if (app.xbox_default_disk() == imgui_emusyne_app::own_xbox_machine_path(app.settings)) {
            show_toast("The games play on Emusyne's own hard disk already");
            changed = false;
        } else app.use_own_xbox_disk();
        if (!error.empty()) show_toast(error);
        else if (changed && app.fsys) show_toast("The game playing now keeps its hard disk until it starts again");
        break;
    }
    case settings_row::xbox_hardware: {
        const xbox_hardware_field hardware = xbox_hardware(app, row);
        if (!hardware.field) return;
        const config_field_description &field = *hardware.field;
        std::string value;
        if (field.kind == CVK_boolean) value = hardware.value->integer ? "false" : "true";
        else if (field.kind == CVK_integer) {
            i64 number = hardware.value->integer + (step ? step : 1);
            if (field.has_integer_range) number = std::clamp(number, field.minimum_integer, field.maximum_integer);
            value = std::to_string(number);
        } else if (field.kind == CVK_choice && !field.choices.empty()) {
            const config_choice_description *current = find_config_choice(field, {configuration_value_text(*hardware.value)});
            const auto n = static_cast<std::ptrdiff_t>(field.choices.size());
            const auto at = current ? current - field.choices.data() : 0;
            value = field.choices[static_cast<size_t>(((at + (step ? step : 1)) % n + n) % n)].id.value;
        }
        configuration_error error;
        if (value.empty() || !app.settings.set_machine_configuration_value(jsm::systems::XBOX, row.key.c_str(),
                                                                           value.c_str(), error))
            return;
        if (app.fsys) show_toast("The game playing now keeps this until it starts again");
        break;
    }
    case settings_row::x360_protect: app.settings.set<setting::protect_x360_saves>(!app.settings.get<setting::protect_x360_saves>()); break;
    case settings_row::x360_drive:
        if (step) return;
        if (settings_live || app.fsys) {
            show_toast("Quit the game first, then open Hard drive");
            return;
        }
        open_x360_drive(app);
        break;
    case settings_row::xbox_saves:
        if (step) return;
        // A running Xbox keeps its disk's files in memory: its saves wait until the game is quit.
        if (settings_live || app.fsys) {
            show_toast("Quit the game first, then open Game saves");
            return;
        }
        current = screen::xbox_saves;
        saves_focus = 0;
        saves_scroll = 0;
        saves_importing = false;
        saves_delete_asked = false;
        app.xbox_saves.message.clear();
        app.xbox_saves.refresh(app);
        break;
    case settings_row::patch: case settings_row::patch_wide: case settings_row::patch_remove: case settings_row::patch_add: {
        if ((row.kind == settings_row::patch_remove || row.kind == settings_row::patch_add) && step) return;
        using change = imgui_emusyne_app::xbox_patch_change_kind;
        const change kind = row.kind == settings_row::patch ? change::on
                          : row.kind == settings_row::patch_wide ? change::widescreen
                          : row.kind == settings_row::patch_remove ? change::remove : change::add;
        std::string message;
        const bool ok = app.xbox_patch_change(kind, row.key, !row.index, message);
        if (!message.empty()) show_toast(message);
        else if (ok) show_toast(xbox_patches::restart_notice);
        read_patches(app);
        break;
    }
    case settings_row::systems:
        if (step) return;
        current = screen::systems;
        settings_focus = 0;
        list_scroll = 0;
        break;
    case settings_row::system:
        if (const core_family_description *f = get_hardware_catalog().find_core_family({row.key}))
            app.settings.set_system_enabled(row.key, !gui_family_chosen(app.settings, *f));
        break;
    case settings_row::systems_all: case settings_row::systems_none: {
        if (step) return;
        std::vector<std::pair<std::string, bool>> all;
        for (const core_family_description *f : app.available_families())
            all.emplace_back(std::string(f->id.value), row.kind == settings_row::systems_all);
        app.settings.set_systems_enabled(all);
        show_toast(row.kind == settings_row::systems_all ? "Every system is on" : "Every system is off");
        break;
    }
    case settings_row::mic_enabled: app.settings.set_mic_enabled(!app.settings.get_mic_enabled()); break;
    case settings_row::mic_mode: app.settings.set_mic_push_to_talk(!app.settings.get_mic_push_to_talk()); break;
    case settings_row::mic_indicator: app.settings.set_mic_indicator(!app.settings.get_mic_indicator()); break;
    case settings_row::lightgun_border: {
        const int n = static_cast<int>(std::size(lightgun_border_names));
        app.settings.set_lightgun_border(((app.settings.get_lightgun_border() + (step ? step : 1)) % n + n) % n);
        break;
    }
    case settings_row::mic_input:
        app.voice.selected_input = next_device(app.voice.inputs(), app.voice.selected_input, step ? step : 1);
        break;
    case settings_row::mic_gain: {
        const std::string input = app.voice.resolve_input(app.voice.selected_input);
        if (input.empty()) return;
        const f32 db = std::round(app.settings.get_mic_gain_db(input)) + static_cast<f32>(step ? step : 1);
        app.settings.set_mic_gain_db(input, std::clamp(db, voice_audio::min_gain_db, voice_audio::max_gain_db));
        break;
    }
    case settings_row::voice_input: case settings_row::voice_output: {
        const bool output = row.kind == settings_row::voice_output;
        const std::vector<std::string> &names = output ? app.voice.outputs() : app.voice.inputs();
        const std::string now = app.settings.get_voice_device(row.key, output);
        app.settings.set_voice_device(row.key, output, next_device(names, now, step ? step : 1));
        break;
    }
    case settings_row::quit:
        if (!step) request_quit();
        break;
    case settings_row::mic_level: case settings_row::heading: case settings_row::note: break;
    }
}

static std::string setting_value(imgui_emusyne_app &app, const console_ui::settings_row &row,
                                 const core_mode_description *model, std::vector<jsm_core_option> *options,
                                 const char *core_key, bool advanced_open = false) {
    switch (row.kind) {
    case console_ui::settings_row::model: return model ? std::string(model->label) : "";
    case console_ui::settings_row::option: {
        const jsm_core_option *opt = find_option(options, row.key);
        if (!opt) return "";
        if (opt->kind == jsm_core_option::OPTION_BUTTON) return "";
        if (opt->kind == jsm_core_option::OPTION_BOOL) return opt->value ? "On" : "Off";
        return opt->num_choices ? opt->choices[opt->choice_index()].label : "";
    }
    case console_ui::settings_row::advanced_toggle:
        return advanced_open ? "Shown" : "Hidden";
    case console_ui::settings_row::audio_preset: {
        const audio_ui_strings &astr = get_audio_ui_strings();
        const int preset = detect_xbox_audio_preset(app.settings, app.fsys);
        return preset >= 0 && preset < static_cast<int>(astr.preset_names.size())
            ? std::string(astr.preset_names[static_cast<size_t>(preset)])
            : std::string("Custom");
    }
    case console_ui::settings_row::audio_rate: {
        const audio_ui_strings &astr = get_audio_ui_strings();
        const u32 rate = app.settings.get_audio_output_rate();
        return rate == 0 ? std::string(astr.auto_detect) : std::to_string(rate) + " Hz";
    }
    case console_ui::settings_row::audio_ramp: {
        const audio_ui_strings &astr = get_audio_ui_strings();
        const int pad = std::clamp(app.settings.get_audio_prime_padding(), 0,
                                   static_cast<int>(astr.ramp_labels.size()) - 1);
        return std::string(astr.ramp_labels[static_cast<size_t>(pad)]);
    }
    case console_ui::settings_row::fast_forward: {
        char speed[16];
        std::snprintf(speed, sizeof(speed), "%gx", app.settings.get_ff_speed_global() / 100.0);
        return speed;
    }
    case console_ui::settings_row::on_boot: {
        static const char *const actions[] = {"Play", "Load the latest save", "Pause"};
        return actions[std::clamp(static_cast<int>(app.on_boot_action()), 0, 2)];
    }
    case console_ui::settings_row::stick_dpad: return app.settings.get_stick_as_dpad() ? "On" : "Off";
    case console_ui::settings_row::pad_player: case console_ui::settings_row::keyboard_player: {
        if (!core_key) return "";
        const int port = row.kind == console_ui::settings_row::pad_player ? app.pad_port(core_key, row.index)
                                                                         : app.settings.get_kbd_player(core_key);
        return port_name(assignable_ports(app, core_key), port);
    }
    case console_ui::settings_row::mouse_port: {
        if (!core_key) return "";
        const std::vector<controller_port> ports = assignable_ports(app, core_key);
        const int at = app.mouse_port(core_key);
        std::string value = port_name(ports, at);
        for (const controller_port &port : ports)
            if (port.number == at && port.parent && port.occupant && !light_gun_type(*port.occupant))
                value += " (no light gun)";
        return value;
    }
    case console_ui::settings_row::port_device: {
        const std::vector<port_choice> ports = live_ports(app);
        const port_choice *port = find_port(ports, row);
        return port && port->attached ? std::string(port->attached->label) : std::string("None");
    }
    case console_ui::settings_row::deck_rumble:
        return app.settings.get<setting::deck_rumble>() == 1 ? "Simulated motors" : "Standard";
    case console_ui::settings_row::invert_y: case console_ui::settings_row::stick_dead_zone:
    case console_ui::settings_row::trigger_dead_zone: {
        const std::string game_id = app.fsys ? app.fsys->game_settings_id() : std::string();
        if (!core_key || game_id.empty()) return "";
        if (row.kind == console_ui::settings_row::invert_y) return game_inverted(app, row, core_key, game_id) ? "On" : "Off";
        const int percent = game_dead_zone(app, row, core_key, game_id);
        return percent ? std::to_string(percent) + "%" : "Off";
    }
    case console_ui::settings_row::game_input_flag: case console_ui::settings_row::game_input_percent: {
        const std::string game_id = app.fsys ? app.fsys->game_settings_id() : std::string();
        if (!core_key || game_id.empty()) return "";
        if (row.kind == console_ui::settings_row::game_input_flag)
            return app.settings.get_game_input_flag(core_key, game_id.c_str(), row.port, row.key) ? "On" : "Off";
        const int percent = app.settings.get_game_input_percent(core_key, game_id.c_str(), row.port, row.key);
        return percent ? std::to_string(percent) + "%" : "Off";
    }
    case console_ui::settings_row::memory_card:
        for (const imgui_emusyne_app::memory_unit_slot &slot : app.memory_unit_slots())
            if (slot.controller == row.device && slot.port_id == row.key) {
                const std::string card = app.memory_card_path(slot);
                return card.empty() ? std::string("Empty") : std::filesystem::path(card).filename().string();
            }
        return "";
    case console_ui::settings_row::window_mode: return app.console.windowed ? "In a window" : "Fullscreen";
    case console_ui::settings_row::full_gui: return app.console.active ? "Off" : "On";
    case console_ui::settings_row::picture_window: return app.settings.get<setting::picture_window>() ? "On" : "Off";
    case console_ui::settings_row::perf_log: return app.settings.get<setting::perf_log>() ? "On" : "Off";
    case console_ui::settings_row::controller_hotkeys:
        return imgui_emusyne_app::controller_hotkey_names[std::clamp(app.settings.get<setting::controller_hotkeys>(), 0, 4)];
    case console_ui::settings_row::vrr_display: return app.vrr_display ? "On" : "Off";
    case console_ui::settings_row::snap_refresh: return app.display_sync_names[app.display_sync(app.settings)];
    case console_ui::settings_row::notify_updates: return app.settings.get<setting::notify_updates>() ? "On" : "Off";
    case console_ui::settings_row::inspector_memory: {
        static const char *const shares[3] = {"A quarter", "Half", "Three quarters"};
        const u32 quarters = static_cast<u32>(std::clamp(app.settings.get<setting::inspector_memory>(), 1, 3));
        char text[48];
        std::snprintf(text, sizeof text, "%s (%.0f GB)", shares[quarters - 1], double(host_memory_quarters(quarters)) / 1073741824.0);
        return text;
    }
    case console_ui::settings_row::hotkey: return hotkey_name(row_binding(app.settings, row.action));
    case console_ui::settings_row::lightgun_border: return lightgun_border_names[app.settings.get_lightgun_border()];
    case console_ui::settings_row::xbox_saves: return app.fsys ? "After the game" : "";
    case console_ui::settings_row::x360_protect: return app.settings.get<setting::protect_x360_saves>() ? "On" : "Off";
    case console_ui::settings_row::x360_drive: {
        const std::string path = xbox360_drive_page::drive_in_use(app);
        return path.empty() ? std::string("None yet") : std::filesystem::path(path).filename().string();
    }
    case console_ui::settings_row::xbox_disk: {
        const std::string disk = app.xbox_default_disk();
        return disk == imgui_emusyne_app::own_xbox_machine_path(app.settings) ? "Emusyne's own"
                                                                         : std::filesystem::path(disk).filename().string();
    }
    case console_ui::settings_row::xbox_hardware: {
        const xbox_hardware_field hardware = xbox_hardware(app, row);
        if (!hardware.field) return "";
        if (hardware.field->kind == CVK_boolean) return hardware.value->integer ? "On" : "Off";
        if (hardware.field->kind == CVK_choice)
            if (const config_choice_description *choice =
                    find_config_choice(*hardware.field, {configuration_value_text(*hardware.value)}))
                return std::string(choice->label);
        return configuration_value_text(*hardware.value);
    }
    case console_ui::settings_row::system: {
        const core_family_description *f = get_hardware_catalog().find_core_family({row.key});
        return f && gui_family_chosen(app.settings, *f) ? "On" : "Off";
    }
    case console_ui::settings_row::patch: case console_ui::settings_row::patch_wide: return row.index ? "On" : "Off";
    case console_ui::settings_row::systems: {
        const size_t on = app.offered_families().size(), all = app.available_families().size();
        return on == all ? "All" : std::to_string(on) + " of " + std::to_string(all);
    }
    case console_ui::settings_row::mic_enabled: return app.settings.get_mic_enabled() ? "On" : "Off";
    case console_ui::settings_row::mic_mode: return app.settings.get_mic_push_to_talk() ? "Push-to-talk" : "Hot mic";
    case console_ui::settings_row::mic_indicator: return app.settings.get_mic_indicator() ? "Shown" : "Hidden";
    case console_ui::settings_row::mic_input: {
        if (!app.voice.selected_input.empty()) return app.voice.selected_input;
        const std::string &now = app.voice.default_input();
        return now.empty() ? "System default" : "System default (" + now + ")";
    }
    case console_ui::settings_row::mic_gain: {
        const std::string input = app.voice.resolve_input(app.voice.selected_input);
        if (input.empty()) return "No input";
        char db[16];
        std::snprintf(db, sizeof db, "%+.0f dB", static_cast<double>(app.settings.get_mic_gain_db(input)));
        return db;
    }
    case console_ui::settings_row::voice_input: case console_ui::settings_row::voice_output: {
        const bool output = row.kind == console_ui::settings_row::voice_output;
        const std::string chosen = app.settings.get_voice_device(row.key, output);
        return chosen.empty() ? "System default" : chosen;
    }
    default: return "";
    }
}

static bool cycles(const console_ui::settings_row &row, std::vector<jsm_core_option> *options) {
    using row_t = console_ui::settings_row;
    if (row.kind == row_t::option) {
        const jsm_core_option *opt = find_option(options, row.key);
        return opt && opt->kind != jsm_core_option::OPTION_BUTTON;
    }
    switch (row.kind) {
    case row_t::model: case row_t::advanced_toggle: case row_t::audio_preset: case row_t::audio_rate: case row_t::audio_ramp:
    case row_t::fast_forward: case row_t::on_boot: case row_t::stick_dpad: case row_t::pad_player:
    case row_t::keyboard_player: case row_t::mouse_port: case row_t::port_device: case row_t::deck_rumble: case row_t::invert_y: case row_t::stick_dead_zone:
    case row_t::game_input_flag: case row_t::game_input_percent:
    case row_t::trigger_dead_zone: case row_t::window_mode: case row_t::full_gui: case row_t::picture_window: case row_t::perf_log:
    case row_t::inspector_memory: case row_t::system: case row_t::xbox_hardware: case row_t::mic_enabled:
    case row_t::mic_mode: case row_t::mic_indicator: case row_t::mic_input: case row_t::mic_gain:
    case row_t::voice_input: case row_t::voice_output: case row_t::map_type_choice: case row_t::lightgun_border:
    case row_t::patch: case row_t::patch_wide:
        return true;
    default: return false;
    }
}

void console_ui::render_settings(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav, settings_page page,
                                 float x0, float y0, float x1, float y1) {
    std::vector<jsm_core_option> buffer;
    const char *core_key = nullptr;
    std::vector<jsm_core_option> *options = settings_options(app, buffer, core_key);
    const std::vector<settings_row> rows = settings_rows(app, page, options, core_key);
    const core_mode_description *mode = family ? model(app, *family) : nullptr;
    const std::vector<std::string> quick = quick_options(app);
    const auto on_quick_menu = [&](const settings_row &row) {
        return row.kind == settings_row::option && std::find(quick.begin(), quick.end(), row.key) != quick.end();
    };

    const auto focusable = [&](int i) {
        return i >= 0 && i < static_cast<int>(rows.size()) && rows[i].kind != settings_row::heading &&
               rows[i].kind != settings_row::note;
    };
    if (!focusable(settings_focus)) {
        settings_focus = 0;
        while (settings_focus < static_cast<int>(rows.size()) && !focusable(settings_focus)) ++settings_focus;
    }
    const auto move = [&](int d) {
        for (int i = settings_focus + d; i >= 0 && i < static_cast<int>(rows.size()); i += d)
            if (focusable(i)) { settings_focus = i; return; }
    };
    if (nav.up) move(-1);
    if (nav.down) move(1);

    // The Hotkeys page's wait: the next key, mouse button (not the left) or controller button, or those held together,
    // are the hotkey once they are let go; a left click or five seconds of nothing keep the one it has. A stick or a
    // trigger alone is never a hotkey (a hotkey is pressed, which they are not).
    const bool binding = waits != wait_for::nothing;
    const bool mapping_wait = waits == wait_for::mapping;
    if (mapping_wait) {
        // A mapping's wait: on a controller's row, the next button, trigger or stick push is the binding; on a key's
        // row, the next key. Esc, a left click, the other kind of input or five seconds keep the one it has.
        const Binding got = Binding::capture_any();
        const bool pad_row = binding_row.kind == settings_row::map_generic_pad || binding_row.kind == settings_row::map_type_pad;
        // All systems' places are a standard pad's; a controller's row also takes a joystick's input.
        const bool pad_input = binding_row.kind == settings_row::map_type_pad
            ? got.is_device_input()
            : got.source == BindingSource::GamepadButton || got.source == BindingSource::GamepadAxis;
        const bool escape = got.source == BindingSource::Keyboard && got.key == ImGuiKey_Escape;
        if (!escape && (pad_row ? pad_input : got.source == BindingSource::Keyboard)) {
            set_mapping(app, binding_row, core_key, got);
            show_toast(binding_label + ": " + input_layers::binding_name(got));
            waits = wait_for::nothing;
            binding_row = {};
        } else if (escape || (!pad_row && pad_input) || ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
                   ImGui::GetTime() >= binding_until) {
            waits = wait_for::nothing;
            binding_row = {};
        }
    } else if (binding) {
        if (binding_wait.update(false)) {
            app.settings.set(binding_action, binding_wait.so_far());
            show_toast(binding_label + ": " + hotkey_name(binding_wait.so_far()));
            waits = wait_for::nothing;
        } else if (!binding_wait.so_far().is_none()) {
            binding_until = ImGui::GetTime() + 5.0; // held: until they are let go
        } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::GetTime() >= binding_until) {
            waits = wait_for::nothing;
        }
    }

    const float help_h = 78 * s;
    const float row_h = 52 * s, heading_h = 40 * s;
    const char *xbox_ck = AppSettings::sys_to_core_key(jsm::systems::XBOX);
    const bool show_audio_diagram = (page == settings_page::audio && core_key && xbox_ck &&
                                     std::strcmp(core_key, xbox_ck) == 0 &&
                                     is_xbox_audio_core_available(app.settings));
    if (show_audio_diagram) {
        const xbox_audio_route route = resolve_xbox_audio_route(app.settings, xbox_ck);
        const u32 sig = audio_route_signature(route);
        step_audio_route_alpha(sig, audio_route_sig_seen, audio_route_alpha, ImGui::GetIO().DeltaTime);
        const audio_ui_strings &astr = get_audio_ui_strings();
        text(dl, 15 * s, {x0 + 24 * s, y0 + 2 * s}, scaled(family_color(family ? family->id.value : std::string_view{}), 1.0f),
             astr.signal_path_section);
        draw_audio_signal_path(dl, {x0 + 20 * s, y0 + 20 * s}, (x1 - x0) - 40 * s, route,
                               {true, audio_route_alpha, s});
    }
    const float list_y0 = show_audio_diagram ? (y0 + 100 * s) : y0;
    const float list_y1 = y1 - help_h;
    // Rows' tops, and the scroll that keeps the focused one in view.
    std::vector<float> tops(rows.size());
    float y = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        tops[i] = y;
        y += rows[i].kind == settings_row::heading ? heading_h : row_h;
    }
    const float view = list_y1 - list_y0;
    float follow = list_scroll;
    if (focusable(settings_focus)) {
        const float top = tops[settings_focus], bottom = top + row_h;
        if (top - heading_h < follow) follow = std::max(0.0f, top - heading_h);
        if (bottom > follow + view) follow = bottom - view;
    }
    const ImVec4 accent = family_color(family ? family->id.value : std::string_view{});
    const int list_id = 1 + static_cast<int>(page) + (settings_live ? 10 : 0);
    scroll_bar(dl, s, list_id, x1 - 9 * s, list_y0, list_y1, y, list_scroll, scaled(accent, 1.0f));
    scroll_view(list_id, wheel, list_scroll, follow, y - view, row_h);

    // The input level's meter opens its input only while the selection is on that input's rows (its choice, its
    // gain or its level): the Audio section alone never opens a microphone.
    float input_level = -2.0f; // -2: not listening, -1: the microphone is off
    if (focusable(settings_focus)) {
        const settings_row::kind_t on = rows[settings_focus].kind;
        if (on == settings_row::mic_input || on == settings_row::mic_gain || on == settings_row::mic_level)
            input_level = app.voice.meter(app.settings, app.voice.selected_input);
    }

    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = left_click();
    dl->PushClipRect({x0, list_y0}, {x1, list_y1}, true);
    for (size_t i = 0; i < rows.size(); ++i) {
        const settings_row &row = rows[i];
        const float top = list_y0 + tops[i] - list_scroll;
        if (top > list_y1 || top + row_h < list_y0) continue;
        if (row.kind == settings_row::heading) {
            if (!row.label.empty()) text(dl, 16 * s, {x0 + 24 * s, top + 16 * s}, scaled(accent, 1.0f), row.label.c_str());
            continue;
        }
        if (row.kind == settings_row::note) {
            text(dl, 20 * s, {x0 + 24 * s, top + 14 * s}, COL_DIM, row.label.c_str());
            continue;
        }
        const bool focused = static_cast<int>(i) == settings_focus;
        const ImVec2 a{x0 + 12 * s, top + 2 * s}, b{x1 - 12 * s, top + row_h - 4 * s};
        // The mouse over a row focuses it; a click is A, a right click the value before. Not while a hotkey waits.
        const bool over = mouse_here && !binding && mouse.x >= a.x && mouse.x < b.x && mouse.y >= a.y && mouse.y < b.y &&
                          mouse.y >= list_y0 && mouse.y < list_y1;
        if (over && (mouse_moved || wheel_view)) settings_focus = static_cast<int>(i);
        if (over && click) {
            settings_focus = static_cast<int>(i);
            change_setting(app, row, cycles(row, options) ? 1 : 0, options, core_key);
        } else if (over && nav.step_back && cycles(row, options)) {
            settings_focus = static_cast<int>(i);
            change_setting(app, row, -1, options, core_key);
        }
        dl->AddRectFilled(a, b, focused ? COL_PANEL_FOCUS : COL_PANEL, 8 * s);
        if (focused) dl->AddRectFilled(a, {a.x + 5 * s, b.y}, scaled(accent, 1.0f), 8 * s, ImDrawFlags_RoundCornersLeft);
        const jsm_core_option *opt = row.kind == settings_row::option ? find_option(options, row.key) : nullptr;
        const bool available = !opt || option_available(app, *opt);
        const ImU32 label_color = available ? COL_TEXT : COL_DIM;
        const float text_y = top + (row_h - 2 * s - 22 * s) * 0.5f;
        const float value_room = (b.x - a.x) * 0.45f;
        const float label_room = b.x - a.x - value_room - 40 * s;
        text_fit(dl, 22 * s, {a.x + 22 * s, text_y}, label_color, row.label, label_room);
        // On the quick menu: a mark after the label.
        if (on_quick_menu(row)) {
            const float lw = std::min(text_size(22 * s, row.label.c_str()).x, label_room);
            dl->AddCircleFilled({a.x + 22 * s + lw + 14 * s, text_y + 11 * s}, 4.5f * s, scaled(accent, 1.0f));
        }
        const bool adv_state = (page == settings_page::audio) ? audio_advanced_open : advanced_options_open;
        std::string value = setting_value(app, row, mode, options, core_key, adv_state);
        unsigned int value_color = focused ? COL_TEXT : COL_DIM;
        if (row.kind == settings_row::bios_folder || row.kind == settings_row::bios_file || row.kind == settings_row::bios_find)
            value = bios_row_value(app, row, mode, value_color);
        if (waits == wait_for::hotkey && row.kind == settings_row::hotkey && row.action == binding_action) {
            const int left = std::max(1, static_cast<int>(std::ceil(binding_until - ImGui::GetTime())));
            value = binding_wait.so_far().is_none() ? "Press a key or button…  " + std::to_string(left)
                                                    : binding_wait.so_far().display_name() + "…";
            value_color = scaled(accent, 1.0f);
        }
        // A mapping row: its binding, and where it comes from left of it (the page's own in the accent).
        std::string from;
        unsigned int from_color = COL_DIM;
        if (row.kind == settings_row::map_generic_pad || row.kind == settings_row::map_generic_key ||
            row.kind == settings_row::map_type_pad || row.kind == settings_row::map_type_key ||
            row.kind == settings_row::map_type_choice) {
            const mapping_state state = mapping_row_state(app, row, core_key);
            value = state.value;
            from = state.from;
            if (state.set_here) from_color = scaled(accent, 1.0f);
            if (mapping_wait && row.kind == binding_row.kind && row.key == binding_row.key && row.index == binding_row.index) {
                const int left = std::max(1, static_cast<int>(std::ceil(binding_until - ImGui::GetTime())));
                const bool pad_row = row.kind == settings_row::map_generic_pad || row.kind == settings_row::map_type_pad;
                value = std::string(pad_row ? "Press a button…  " : "Press a key…  ") + std::to_string(left);
                value_color = scaled(accent, 1.0f);
                from.clear();
            }
        }
        if (row.kind == settings_row::mic_level) {
            if (input_level >= 0.0f) {
                // The peak on a 60 dB scale: green, yellow from -12 dB, red from -3 dB.
                const float bx1 = b.x - 20 * s, bx0 = bx1 - value_room, by0 = text_y + 4 * s, by1 = text_y + 18 * s;
                dl->AddRectFilled({bx0, by0}, {bx1, by1}, rgba(255, 255, 255, 24), 4 * s);
                const float db = input_level > 0.0f ? 20.0f * std::log10(input_level) : -120.0f;
                const float fill = std::clamp((db + 60.0f) / 60.0f, 0.0f, 1.0f);
                const ImU32 color = db >= -3.0f    ? rgba(230, 60, 50)
                                    : db >= -12.0f ? rgba(230, 200, 60)
                                                   : rgba(70, 200, 90);
                if (fill > 0.0f) dl->AddRectFilled({bx0, by0}, {bx0 + (bx1 - bx0) * fill, by1}, color, 4 * s);
                for (const float mark : {-12.0f, -3.0f}) {
                    const float x = bx0 + (bx1 - bx0) * (mark + 60.0f) / 60.0f;
                    dl->AddLine({x, by0}, {x, by1}, rgba(255, 255, 255, 60), 1.5f * s);
                }
            } else {
                value = input_level < -1.5f ? "Select to test" : "Microphone off";
            }
        }
        if (!value.empty()) {
            const std::string shown = focused && cycles(row, options) ? "‹  " + value + "  ›" : value;
            const float w = std::min(text_size(22 * s, shown.c_str()).x, value_room);
            text_fit(dl, 22 * s, {b.x - 20 * s - w, text_y}, value_color, shown, value_room);
            if (!from.empty()) {
                const float fw = text_size(16 * s, from.c_str()).x;
                text(dl, 16 * s, {b.x - 20 * s - w - 22 * s - fw, text_y + 4 * s}, from_color, from.c_str());
            }
        } else if (row.kind == settings_row::other_settings || row.kind == settings_row::audio ||
                   row.kind == settings_row::controllers || row.kind == settings_row::hotkeys ||
                   row.kind == settings_row::xbox_saves || row.kind == settings_row::systems) {
            text(dl, 22 * s, {b.x - 36 * s, text_y}, COL_DIM, "›");
        }
    }
    dl->PopClipRect();

    // The focused option's help, under the list.
    if (focusable(settings_focus)) {
        const settings_row &row = rows[settings_focus];
        std::string help;
        if (const jsm_core_option *opt = row.kind == settings_row::option ? find_option(options, row.key) : nullptr) {
            if (!option_available(app, *opt)) help = "Not available on this computer.";
            else if (opt->description) help = std::string(opt->description->help);
        } else if (row.kind == settings_row::advanced_toggle) {
            help = get_audio_ui_strings().console_advanced_toggle_help;
        } else if (row.kind == settings_row::audio) {
            help = get_audio_ui_strings().console_audio_row_help;
        } else if (row.kind == settings_row::audio_preset) {
            const audio_ui_strings &astr = get_audio_ui_strings();
            const int preset = detect_xbox_audio_preset(app.settings, app.fsys);
            help = (preset >= 0 && preset < static_cast<int>(astr.preset_helps.size()))
                ? astr.preset_helps[static_cast<size_t>(preset)]
                : "Custom Xbox audio settings. Left/right cycles a built-in preset.";
        } else if (row.kind == settings_row::audio_reset) {
            help = get_audio_ui_strings().reset_help;
        } else if (row.kind == settings_row::audio_rate) {
            help = "Output sample rate sent to the audio device (takes effect when the next core starts; 48000 Hz avoids resampling).";
        } else if (row.kind == settings_row::audio_ramp) {
            help = "Silent-to-audio fade-in length before the first sample when resuming play, preventing a startup click.";
        } else if (row.kind == settings_row::model) {
            help = "The model a game runs on when its file does not decide: a 32X game always runs on a 32X.";
        } else if (row.kind == settings_row::inspector_memory) {
            help = "The share of this computer's memory the Render Inspector may keep an Xbox game's frames in, for its "
                   "window and its capture hotkeys. More keeps more frames of a heavy game.";
        } else if (row.kind == settings_row::controller_hotkeys) {
            help = imgui_emusyne_app::controller_hotkeys_help;
        } else if (row.kind == settings_row::vrr_display) {
            help = imgui_emusyne_app::vrr_display_help;
        } else if (row.kind == settings_row::snap_refresh) {
            help = imgui_emusyne_app::snap_refresh_help;
        } else if (row.kind == settings_row::notify_updates) {
            help = "Once a day, ask GitHub whether a newer version of Emusyne is out, and tell you when you quit.";
        } else if (row.kind == settings_row::perf_log) {
            help = "How each game runs, with this computer's CPU, GPU and system, written to " + app.perf_log_file() +
                   ". Send that file with a report.";
        } else if (row.kind == settings_row::save_report) {
            const std::u8string folder = bug_report::folder(app).u8string();
            help = "One zip to add to a bug report, saved in " + std::string(folder.begin(), folder.end()) +
                   ": this session's log and the one before, the performance log, the settings, the game's newest "
                   "screenshot and, for an Xbox game, a Render Inspector capture of its picture. Your home folder and "
                   "user name are taken out of the text files in it.";
        } else if (row.kind == settings_row::full_gui) {
            help = "The desktop version's menu bar and windows over this interface, which stays: its menu still opens "
                   "over a game, and turns them off again.";
        } else if (row.kind == settings_row::picture_window) {
            help = "The game's picture in a window of its own, nothing else in it (1:1 when 1:1 is on): a recorder (OBS's "
                   "window capture) can pick it. The Xbox's, the Xbox 360's and the Dreamcast's pictures.";
        } else if (row.kind == settings_row::games_folder) {
            help = "Its games are listed, and those in its folders, " + std::to_string(library_folder_depth) +
                   " deep. A takes it off the list (the folder itself stays).";
        } else if (row.kind == settings_row::games_folder_add) {
            help = "Another folder whose games are listed with the rest.";
        } else if ((row.kind == settings_row::bios_folder || row.kind == settings_row::bios_file) && mode) {
            help = "Looked in " + bios_get_dir(mode->system, app.settings) + ".";
            if (row.kind == settings_row::bios_folder) help += " A chooses another folder.";
            const std::vector<BIOSCheckResult> &files = bios_files(app, mode->system);
            if (row.kind == settings_row::bios_file && row.index >= 0 && row.index < static_cast<int>(files.size())) {
                const BIOSCheckResult &r = files[static_cast<size_t>(row.index)];
                if (r.own_location) help = "Found at " + r.found + ".";
                switch (r.status) {
                case bios_status::ok: help += " The right file."; break;
                case bios_status::missing: help += r.file->optional ? " Optional." : " The system cannot start without it."; break;
                case bios_status::bad_hash: help += " Not a version this system supports (another one, or damaged), but the machine can try to start with it."; break;
                case bios_status::unknown_hash: help += " A version this emulator does not know: it may work."; break;
                case bios_status::unchecked: break;
                }
            }
        } else if (row.kind == settings_row::x360_protect) {
            help = "Backs up your saves and profile before each run of a game and each time it saves, and keeps the newest 10 of each. If a game "
                   "doesn't close properly, its next start asks whether to go back to the last good save. Earlier saves, in a game's menu, goes "
                   "back at any time, and can turn this on or off for that game.";
        } else if (row.kind == settings_row::x360_drive) {
            help = app.fsys ? "Quit the game first: a running Xbox 360 has its hard drive to itself."
                            : "Choose the hard drive your Xbox 360 games play on, or make a new one. Install arcade games and demos on it, "
                              "and take them off.";
        } else if (row.kind == settings_row::xbox_saves) {
            help = app.fsys ? "A running Xbox keeps its hard disk's files in memory: quit the game, then open Game "
                              "saves here."
                            : "The saves on the Xbox's hard disk, by game: export one to a .zip, or import a .zip of "
                              "saves from another Xbox, from xemu or from a save site.";
        } else if (row.kind == settings_row::xbox_disk) {
            help = "The Xbox's games play on " + app.xbox_default_disk() + ", from a game's next start. A chooses "
                   "another: Emusyne's, or xemu's (.qcow2 or .bin), played in place.";
        } else if (row.kind == settings_row::xbox_disk_new) {
            help = "A new hard disk with a small dashboard that starts your games, for the games from their next "
                   "start. The one they play on now is kept.";
        } else if (row.kind == settings_row::xbox_hardware) {
            if (const xbox_hardware_field hardware = xbox_hardware(app, row); hardware.field)
                help = std::string(hardware.field->help);
        } else if (row.kind == settings_row::xbox_disk_own) {
            help = "Back to Emusyne's own hard disk, " + imgui_emusyne_app::own_xbox_machine_path(app.settings) + ".";
        } else if (row.kind == settings_row::bios_find) {
            help = "Searches a folder and the folders in it for BIOS files (by their contents), and notes where "
                   "each one is.";
        } else if (row.kind == settings_row::window_mode) {
            help = "This interface fullscreen, or in a window.";
        } else if (row.kind == settings_row::patch) {
            help = "This patch to the game's default.xbe, on or off. " + std::string(xbox_patches::restart_notice) + " " +
                   xbox_patches::network_notice;
        } else if (row.kind == settings_row::patch_wide) {
            help = "The patch makes the game draw 16:9, so the picture is 16:9 while it is on, whatever the console's "
                   "video setting. Guessed from the patch's name; change it if the guess is wrong.";
        } else if (row.kind == settings_row::patch_remove) {
            help = "Removes Emusyne's copy of this patch; the file you added it from stays where it is.";
        } else if (row.kind == settings_row::patch_add) {
            help = std::string("An IPS or BPS file for this game's default.xbe. ") + xbox_patches::release_notice;
        } else if (row.kind == settings_row::systems || row.kind == settings_row::system) {
            help = "The systems this interface and the desktop's menus offer. With only one on, this is that "
                   "system's emulator: it opens on its games.";
        } else if (row.kind == settings_row::systems_all) {
            help = "Turns every system on.";
        } else if (row.kind == settings_row::systems_none) {
            help = "Turns every system off, to turn on only the ones you want. With none on, the first screen "
                   "offers to turn them all on again.";
        } else if (row.kind == settings_row::controllers) {
            help = "Which port each controller and the keyboard drive, the sticks and rumble; over a game, what each "
                   "port has.";
        } else if (row.kind == settings_row::pad_player || row.kind == settings_row::keyboard_player) {
            help = "The port whose controller it drives in this system's games. Over a game, an empty port gets the "
                   "system's controller; leaving a port unplugs nothing.";
            if (row.kind == settings_row::keyboard_player && system_has_keyboard(core_key))
                help += " Only its controller keys go there: the system's own keyboard types while keyboard capture "
                        "is on.";
        } else if (row.kind == settings_row::mouse_port) {
            help = "The port whose light gun the mouse aims: left click fires, right click reloads (a shot off the "
                   "screen). Over a game, an empty port gets the system's light gun; a controller there stays until "
                   "you replace it.";
        } else if (row.kind == settings_row::port_layout_reset) {
            help = "Forgets this game's own layout: its ports go back to the system's default, and connected pads "
                   "get their controllers again.";
        } else if (row.kind == settings_row::mouse_gun_replace) {
            help = "Unplugs what is on the mouse's port and plugs in a light gun there.";
        } else if (row.kind == settings_row::memory_card) {
            help = "The card in this slot, a file of its own: A puts another card file in. The slot keeps it until "
                   "it is ejected; with none in, the game finds the slot empty.";
        } else if (row.kind == settings_row::memory_card_new) {
            help = "A new blank memory unit card, a file where you choose, goes into this slot.";
        } else if (row.kind == settings_row::memory_card_eject) {
            help = "Takes the card out of this slot: the game sees it removed. Its file stays.";
        } else if (row.kind == settings_row::port_device) {
            help = "What is plugged in here (a controller, a light gun, a memory unit...), at once. The game's "
                   "peripheral profile keeps it. A light gun aims with the mouse: left click fires, right click "
                   "reloads (a shot off the screen).";
        } else if (row.kind == settings_row::invert_y || (row.kind == settings_row::game_input_flag &&
                                                          !row.key.starts_with("sb.pedal"))) {
            help = "This game's, for this controller.";
        } else if (row.kind == settings_row::game_input_flag) {
            help = "Reverses this pedal's travel: this game's, for this controller.";
        } else if (row.kind == settings_row::game_input_percent) {
            help = row.key.starts_with("sb.pedal")
                ? "The game's own dead zone at the pedal's rest end, which its lightest press skips: this game's, "
                  "for this controller."
                : "The game's own dead zone around the centre, which the smallest move skips: this game's, for this "
                  "controller.";
        } else if (row.kind == settings_row::stick_dead_zone || row.kind == settings_row::trigger_dead_zone) {
            help = "The game's own dead zone, which the stick or trigger skips (anti-dead zone): this game's, for "
                   "this controller.";
        } else if (row.kind == settings_row::mic_enabled) {
            help = "Every microphone a voice device uses (the Xbox Communicator's). Off: none is open. The Microphone "
                   "on/off hotkey switches it too.";
        } else if (row.kind == settings_row::mic_mode) {
            const key_combination &ptt = app.settings.get(hotkey::push_to_talk);
            help = "Hot mic: every sound goes to the game. Push-to-talk: only while the Push to talk hotkey is held (" +
                   (ptt.is_none() ? std::string("none yet: set one in Other settings, Hotkeys") : ptt.display_name()) +
                   "), silence otherwise.";
        } else if (row.kind == settings_row::mic_indicator) {
            help = "A red dot in the top right corner of the game while a microphone sends sound to it.";
        } else if (row.kind == settings_row::mic_input) {
            help = "The input whose gain and level show below. Each input keeps its own gain; System default's is that "
                   "of the input the system uses now.";
        } else if (row.kind == settings_row::mic_gain) {
            help = "This input's own gain, from -20 to +30 dB.";
        } else if (row.kind == settings_row::mic_level) {
            help = "The input's level after its gain. Speak as you will in the game: loud words reach the yellow, "
                   "never the red.";
        } else if (row.kind == settings_row::voice_input) {
            help = "The input this voice device hears. System default follows the system's choice as it changes "
                   "(a headset plugged in, say).";
        } else if (row.kind == settings_row::voice_output) {
            help = "Where this voice device's earpiece plays. System default follows the system's choice as it "
                   "changes.";
        } else if (row.kind == settings_row::hotkeys) {
            help = "The keys and buttons that act on a game whatever it is: the menu, fullscreen, save states and more.";
        } else if (mapping_wait) {
            const bool pad_row = binding_row.kind == settings_row::map_generic_pad || binding_row.kind == settings_row::map_type_pad;
            help = pad_row ? "Press the controller's button, trigger or stick direction for " + binding_label +
                                 ". Esc, a left click or waiting keeps " + mapping_row_state(app, binding_row, core_key).value + "."
                           : "Press the key for " + binding_label + ". Esc, a controller's button, a left click or waiting "
                                 "keeps " + mapping_row_state(app, binding_row, core_key).value + ".";
        } else if (binding) {
            help = "Press the key, mouse button or controller button for " + binding_label + ", or several held together. A left click, or "
                   "waiting, keeps " + hotkey_name(row_binding(app.settings, binding_action)) + ".";
        } else if (row.kind == settings_row::mapping_all) {
            help = "Your own controller and keys for every system: a button each system puts on South, say, goes "
                   "where you choose.";
        } else if (row.kind == settings_row::mapping_type) {
            help = "This controller's own buttons, for every system and port that has it. They come before All systems.";
        } else if (row.kind == settings_row::map_generic_pad) {
            help = std::string("Every system's button on ") + input_layers::pad_places[row.index].label +
                   " goes here. " + hint_key("Y") + ": back to " + input_layers::pad_places[row.index].label + ".";
        } else if (row.kind == settings_row::map_generic_key) {
            help = std::string("Every system's button on ") + input_layers::key_places[row.index].role + " (the " +
                   input_layers::key_places[row.index].label + " key in their own layouts) goes to this key. " + hint_key("Y") + ": back to " +
                   input_layers::key_places[row.index].label + ".";
        } else if (row.kind == settings_row::map_type_pad || row.kind == settings_row::map_type_key) {
            help = std::string("For every system and port with this controller. ") + hint_key("Y") +
                   ": back to All systems or the default.";
        } else if (row.kind == settings_row::map_type_choice) {
            help = "The controller type whose buttons show: the systems' controllers differ (a six-button pad, Steel "
                   "Battalion's).";
        } else if (row.kind == settings_row::map_reset) {
            help = row.key == "generic" ? "Every place back to itself: each system's own layout."
                                        : "Every button of this controller back to All systems or the default.";
        } else if (row.kind == settings_row::lightgun_border) {
            help = "A white frame around the game's picture while a light gun is connected, for guns whose camera finds "
                   "the screen by it (Sinden). Thin, Medium, Thick: 2, 4, 6% of the picture's height; the picture "
                   "shrinks to fit inside it.";
        } else if (const hotkey_action *h = row.kind == settings_row::hotkey ? find_hotkey_action(row.action) : nullptr) {
            const key_combination d = AppSettings::default_hotkey(h->id);
            help = std::string(h->help) + (d.is_none() ? " None at first." : " At first " + d.display_name() + ".");
        } else if (const lightgun_button *g = row.kind == settings_row::hotkey ? find_lightgun_button(row.action) : nullptr) {
            help = std::string("The light gun's ") + g->label + " button; the mouse or a finger aims it at the picture. "
                   "Unbound: " + g->default_name + "." +
                   (g->id == hotkey::lg_reload ? " IR guns send a right click for a shot off the screen." : "");
        }
        if (!help.empty()) text(dl, 17 * s, {x0 + 24 * s, list_y1 + 14 * s}, COL_DIM, help.c_str(), x1 - x0 - 48 * s);
    }

    if (focusable(settings_focus)) {
        const settings_row &row = rows[settings_focus];
        if (nav.left && cycles(row, options)) change_setting(app, row, -1, options, core_key);
        if (nav.right && cycles(row, options)) change_setting(app, row, 1, options, core_key);
        if (nav.accept) change_setting(app, row, cycles(row, options) ? 1 : 0, options, core_key);
        // Y: the option on the quick menu (the menu over a running game), or off it.
        if (nav.alt2 && row.kind == settings_row::option) {
            toggle_quick_option(app, row.key);
            show_toast(row.label + (on_quick_menu(row) ? ": off the quick menu" : ": on the quick menu"));
        }
        // A mapping: Y back to the layer below.
        if (nav.alt2 && (row.kind == settings_row::map_generic_pad || row.kind == settings_row::map_generic_key ||
                         row.kind == settings_row::map_type_pad || row.kind == settings_row::map_type_key))
            clear_mapping(app, row, core_key);
        // A hotkey: X none, Y its default.
        // A light gun's button has no None: unbound is its default mouse button.
        if (row.kind == settings_row::hotkey && (nav.alt2 || (nav.alt && !find_lightgun_button(row.action)))) {
            if (nav.alt) app.settings.set(row.action, Binding{});
            else app.settings.reset(row.action);
            show_toast(row.label + ": " + hotkey_name(row_binding(app.settings, row.action)));
        }
    }
}

// ── Screens ─────────────────────────────────────────────────────────────────────────────────────

void console_ui::draw_header(ImDrawList *dl, float s, const char *title, const char *subtitle, int tab) {
    const view_rect screen = screen_rect(!active);
    const view_rect *vp = &screen;
    const float x0 = vp->Pos.x, y0 = vp->Pos.y, w = vp->Size.x;
    const ImVec4 accent = family_color(family && current != screen::home ? family->id.value : std::string_view{});
    text(dl, 32 * s, {x0 + 40 * s, y0 + 26 * s}, COL_TEXT, title);
    if (subtitle && subtitle[0]) {
        const float tw = text_size(32 * s, title).x;
        text(dl, 18 * s, {x0 + 56 * s + tw, y0 + 38 * s}, COL_DIM, subtitle);
    }
    if (tab >= 0) {
        static const char *const tabs[] = {"Games", "Settings"};
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        const bool click = left_click();
        const auto over = [&](float xa, float xb) { return mouse_here && mouse.x >= xa && mouse.x < xb && mouse.y >= y0 + 20 * s && mouse.y < y0 + 72 * s; };
        const char *next = hint_key("R1"), *prev = hint_key("L1");
        float x = x0 + w - 40 * s;
        x -= button_mark_width(s, next);
        draw_button_mark(dl, {x, y0 + 32 * s}, s, next);
        if (click && over(x, x + button_mark_width(s, next))) press_hint("R1");
        for (int t = 1; t >= 0; --t) {
            const float tw = text_size(22 * s, tabs[t]).x;
            x -= tw + 26 * s;
            const bool hovered = t != tab && over(x - 8 * s, x + tw + 8 * s);
            text(dl, 22 * s, {x, y0 + 32 * s}, t == tab || hovered ? COL_TEXT : COL_DIM, tabs[t]);
            if (t == tab) dl->AddRectFilled({x, y0 + 62 * s}, {x + tw, y0 + 66 * s}, scaled(accent, 1.0f), 2 * s);
            if (hovered && click) press_hint(t > tab ? "R1" : "L1"); // the other tab
        }
        x -= button_mark_width(s, prev) + 22 * s;
        draw_button_mark(dl, {x, y0 + 32 * s}, s, prev);
        if (click && over(x, x + button_mark_width(s, prev))) press_hint("L1");
    }
    dl->AddRectFilled({x0, y0 + 88 * s}, {x0 + w, y0 + 89 * s}, rgba(255, 255, 255, 18));
}

void console_ui::draw_footer(ImDrawList *dl, float s, const std::vector<std::pair<const char *, const char *>> &hints) {
    const view_rect screen = screen_rect(!active);
    const view_rect *vp = &screen;
    const float y = vp->Pos.y + vp->Size.y - 46 * s;
    dl->AddRectFilled({vp->Pos.x, y - 12 * s}, {vp->Pos.x + vp->Size.x, y - 11 * s}, rgba(255, 255, 255, 18));
    // Each hint is a button for the mouse too, and names its key when the keyboard was used last.
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = left_click();
    float x = vp->Pos.x + vp->Size.x - 40 * s;
    for (auto it = std::rbegin(hints); it != std::rend(hints); ++it) {
        const char *key = hint_key(it->first, current == screen::games);
        const float tw = text_size(18 * s, it->second).x;
        const float right = x;
        x -= tw + 8 * s + button_mark_width(s, key);
        const ImVec2 a{x - 10 * s, y - 7 * s}, b{right + 10 * s, y + 31 * s};
        const bool over = mouse_here && mouse.x >= a.x && mouse.x < b.x && mouse.y >= a.y && mouse.y < b.y;
        if (over) dl->AddRectFilled(a, b, COL_PANEL_FOCUS, 8 * s);
        if (over && click) press_hint(it->first);
        draw_button_mark(dl, {x, y}, s, key);
        text(dl, 18 * s, {right - tw, y + 2 * s}, over ? COL_TEXT : COL_DIM, it->second);
        x -= 28 * s;
    }
    if (ImGui::GetTime() < toast_until)
        text(dl, 18 * s, {vp->Pos.x + 40 * s, y + 2 * s}, COL_TEXT, toast.c_str());
}

void console_ui::render_home(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav) {
    const auto families = offered_families(app);
    const view_rect screen = screen_rect(!active);
    const view_rect *vp = &screen;
    // The product's name, or for the multi-system default product, the window's own "Emusyne Emulators".
    const char *home_title = std::strcmp(EMUSYNE_PRODUCT_ID, "emusyne-emu") ? EMUSYNE_PRODUCT_NAME : "Emusyne Emulators";
    const char *home_subtitle = "Choose a system";
    draw_header(dl, s, home_title, home_subtitle, -1);
    if (families.empty() && !app.available_families().empty()) {
        // Every system turned off (Other settings > Systems): A turns them all on again.
        if (active) draw_footer(dl, s, {{"B", "Quit"}, {"A", "Turn them all on"}});
        else draw_footer(dl, s, {{"A", "Turn them all on"}});
        text(dl, 24 * s, {vp->Pos.x + 40 * s, vp->Pos.y + 140 * s}, COL_DIM, "No system is on.");
        if (nav.accept) {
            std::vector<std::pair<std::string, bool>> all;
            for (const core_family_description *f : app.available_families()) all.emplace_back(std::string(f->id.value), true);
            app.settings.set_systems_enabled(all);
            show_toast("Every system is on");
        }
        return;
    }
    if (families.empty()) {
        if (active) draw_footer(dl, s, {{"B", "Quit"}, {"A", "Open"}});
        else draw_footer(dl, s, {{"A", "Open"}});
        text(dl, 24 * s, {vp->Pos.x + 40 * s, vp->Pos.y + 140 * s}, COL_DIM, "This build offers no systems.");
        return;
    }
    const sort_mode mode = sort_of(app, true);
    const std::vector<home_item> items = home_items(app, families);
    const int n = static_cast<int>(items.size());
    const bool by_maker = items.front().by_maker;
    if (!by_maker) maker_open = false;
    // The focus stays on its tile, and on its system under a maker's, when the order changes.
    for (int i = 0; i < n; ++i)
        if (items[i].id == home_focus_id) home_focus = i;
    home_focus = std::clamp(home_focus, 0, n - 1);
    for (int r = 0; r < static_cast<int>(items[home_focus].systems.size()); ++r)
        if (items[home_focus].systems[r]->id.value == maker_focus_id) maker_focus = r;
    const auto clamp_system = [&] {
        maker_focus = std::clamp(maker_focus, 0, static_cast<int>(items[home_focus].systems.size()) - 1);
    };
    clamp_system();
    const auto focus_tile = [&](int i) {
        if (i == home_focus) return;
        home_focus = i;
        maker_focus = 0;
        maker_focus_id.clear();
    };
    // The tiles run left to right: up and down step through them too, or with a maker's systems
    // listed under it, through those (left and right go on to the next maker's).
    if (nav.left || nav.right || (!maker_open && (nav.up || nav.down))) home_mouse_focus = false;
    if (nav.left || (!maker_open && nav.up)) focus_tile(std::max(0, home_focus - 1));
    if (nav.right || (!maker_open && nav.down)) focus_tile(std::min(n - 1, home_focus + 1));
    if (maker_open && nav.up) maker_focus = std::max(0, maker_focus - 1);
    if (maker_open && nav.down) maker_focus = std::min(static_cast<int>(items[home_focus].systems.size()) - 1, maker_focus + 1);

    const float tile_w = 236 * s, tile_h = 300 * s, gap = 28 * s;
    const float top = vp->Pos.y + 150 * s;
    // A tile the buttons focus comes to the middle; one the mouse focuses stays under it, the row moving only
    // as far as shows all of it.
    const float left = home_focus * (tile_w + gap);
    float target = left - (vp->Size.x - tile_w) * 0.5f + 40 * s;
    if (home_mouse_focus) target = std::min(std::max(home_scroll, left + tile_w + 80 * s - vp->Size.x), left);
    target = std::max(0.0f, target);
    // The wheel, up or left, moves the row back a tile a notch.
    const float row_w = 80 * s + static_cast<float>(n) * (tile_w + gap) - gap;
    scroll_view(100, maker_open ? 0.0f : wheel + wheel_h, home_scroll, target, row_w - vp->Size.x, tile_w + gap, 12.0f);
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = left_click();
    const auto inside = [&](ImVec2 a, ImVec2 b) { return mouse_here && mouse.x >= a.x && mouse.x < b.x && mouse.y >= a.y && mouse.y < b.y; };
    const auto is_favorite = [&](const core_family_description &f) {
        const auto &favorites = app.settings.get_favorite_systems();
        return std::find(favorites.begin(), favorites.end(), f.id.value) != favorites.end();
    };
    bool open = nav.accept, tile_clicked = false, favorite = nav.favorite;
    for (int i = 0; i < n; ++i) {
        const home_item &item = items[i];
        const bool focused = i == home_focus;
        const float grow = focused ? 10 * s : 0;
        const float x = vp->Pos.x + 40 * s + i * (tile_w + gap) - home_scroll;
        if (x > vp->Pos.x + vp->Size.x || x + tile_w < vp->Pos.x) continue;
        const ImVec2 a{x - grow, top - grow}, b{x + tile_w + grow, top + tile_h + grow};
        const bool over = inside(a, b);
        if (over && (mouse_moved || click || (wheel_view && !maker_open))) {
            focus_tile(i);
            home_mouse_focus = true;
        }
        // A system's star, top right: the mouse marks it a favorite there (a maker's when it has one system).
        const bool one_system = item.systems.size() == 1;
        const ImVec2 star{b.x - 30 * s, a.y + 30 * s};
        const bool over_star = one_system && inside({star.x - 22 * s, star.y - 22 * s}, {star.x + 22 * s, star.y + 22 * s});
        if (over && click) (over_star ? favorite : tile_clicked) = true;
        const ImVec4 c = item.by_maker ? maker_color(item.id, *item.systems.front()) : family_color(item.id);
        dl->AddRectFilledMultiColor(a, b, scaled(c, 0.62f), scaled(c, 0.62f), scaled(c, 0.22f), scaled(c, 0.22f));
        if (focused) dl->AddRect({a.x - 3 * s, a.y - 3 * s}, {b.x + 3 * s, b.y + 3 * s}, COL_TEXT, 14 * s, 0, 3 * s);
        if (item.favorite) draw_star(dl, star, 15 * s, COL_STAR, true, 2 * s);
        else if (one_system && (focused || over)) draw_star(dl, star, 15 * s, rgba(255, 255, 255, over_star ? 220 : 110), false, 2 * s);
        const float wrap = tile_w - 32 * s;
        const ImVec2 size = text_size(26 * s, item.label.c_str(), wrap);
        const float label_y = b.y - 24 * s - size.y;
        text(dl, 26 * s, {a.x + 20 * s, label_y}, COL_TEXT, item.label.c_str(), wrap);
        // A maker's tile names its one system, or how many it has.
        if (item.by_maker) {
            const std::string what = one_system ? std::string(item.systems.front()->label)
                                                : std::to_string(item.systems.size()) + " systems";
            text_fit(dl, 18 * s, {a.x + 20 * s, label_y - 26 * s}, rgba(232, 234, 240, 190), what, wrap);
        }
    }
    const home_item &item = items[home_focus];
    clamp_system();
    // A maker with more than one system lists them under its tile (A, or a click on it); a tile of one system
    // opens its games.
    const bool lists = by_maker && item.systems.size() > 1;
    if (tile_clicked && lists) {
        maker_open = !maker_open;
        maker_focus = 0;
        maker_focus_id.clear();
    } else if (tile_clicked) {
        open = true;
    } else if (open && lists && !maker_open) {
        maker_open = true;
        maker_focus = 0;
        maker_focus_id.clear();
        open = false;
    }
    const core_family_description *chosen = maker_open || item.systems.size() == 1 ? item.systems[maker_focus] : nullptr;

    const float under = top + tile_h + 48 * s;
    if (maker_open) {
        // The maker's systems, dropped down from its tile.
        const int count = static_cast<int>(item.systems.size());
        const float w = std::min(440 * s, vp->Size.x - 48 * s);
        const float tile_x = vp->Pos.x + 40 * s + home_focus * (tile_w + gap) - home_scroll - 10 * s;
        const float x = std::clamp(tile_x, vp->Pos.x + 24 * s, vp->Pos.x + vp->Size.x - 24 * s - w);
        const float y = top + tile_h + 24 * s, y_end = vp->Pos.y + vp->Size.y - 66 * s;
        const float row_h = std::min(56 * s, (y_end - y - 16 * s) / static_cast<float>(count));
        const ImVec4 accent = maker_color(item.id, *item.systems.front());
        const ImVec2 pa{x, y}, pb{x + w, y + 16 * s + row_h * static_cast<float>(count)};
        dl->AddRectFilled(pa, pb, COL_PANEL, 12 * s);
        dl->AddRect(pa, pb, scaled(accent, 0.9f), 12 * s, 0, 2 * s);
        for (int r = 0; r < count; ++r) {
            const core_family_description &f = *item.systems[r];
            const ImVec2 ra{x + 8 * s, y + 8 * s + r * row_h}, rb{x + w - 8 * s, y + 8 * s + (r + 1) * row_h - 4 * s};
            const bool over = inside(ra, rb);
            const ImVec2 star{rb.x - 26 * s, (ra.y + rb.y) * 0.5f};
            const bool over_star = over && mouse.x >= star.x - 22 * s;
            if (over && (mouse_moved || click)) maker_focus = r;
            if (over && click) (over_star ? favorite : open) = true;
            const bool focused = r == maker_focus;
            if (focused) {
                dl->AddRectFilled(ra, rb, COL_PANEL_FOCUS, 8 * s);
                dl->AddRectFilled(ra, {ra.x + 5 * s, rb.y}, scaled(family_color(f.id.value), 1.0f), 8 * s,
                                  ImDrawFlags_RoundCornersLeft);
            }
            const float font = std::min(22 * s, row_h * 0.5f);
            float label_w = rb.x - ra.x - 84 * s;
            if (focused) {
                // The focused system's games.
                const size_t games_count = games(app, f).size();
                const std::string many = games_count ? std::to_string(games_count) + (games_count == 1 ? " game" : " games")
                                         : scanning(f) ? std::string("Looking…")
                                                       : std::string("No games yet");
                const float mw = text_size(17 * s, many.c_str()).x;
                text(dl, 17 * s, {star.x - 30 * s - mw, (ra.y + rb.y - 17 * s) * 0.5f}, COL_DIM, many.c_str());
                label_w -= mw + 16 * s;
            }
            text_fit(dl, font, {ra.x + 22 * s, (ra.y + rb.y - font) * 0.5f}, focused || over ? COL_TEXT : COL_DIM,
                     std::string(f.label), label_w);
            if (is_favorite(f)) draw_star(dl, star, 12 * s, COL_STAR, true, 2 * s);
            else if (focused || over) draw_star(dl, star, 12 * s, rgba(255, 255, 255, over_star ? 220 : 110), false, 2 * s);
        }
        chosen = item.systems[maker_focus];
    } else if (chosen) {
        // The focused system's models and its games, under the row.
        std::string models;
        for (const core_mode_description *mode_offered : offered_modes(app, *chosen))
            models += (models.empty() ? "" : "   ·   ") + std::string(mode_offered->label);
        text(dl, 20 * s, {vp->Pos.x + 40 * s, under}, COL_DIM, models.c_str(), vp->Size.x - 80 * s);
        const size_t count = games(app, *chosen).size();
        char line[64];
        std::snprintf(line, sizeof(line), "%zu %s", count, count == 1 ? "game" : "games");
        text(dl, 20 * s, {vp->Pos.x + 40 * s, under + 34 * s}, COL_TEXT,
             count ? line : scanning(*chosen) ? "Looking through its games folders…" : "No games yet");
    } else {
        // A maker's systems, under the row.
        std::string systems;
        for (const core_family_description *f : item.systems)
            systems += (systems.empty() ? "" : "   ·   ") + std::string(f->label);
        text(dl, 20 * s, {vp->Pos.x + 40 * s, under}, COL_DIM, systems.c_str(), vp->Size.x - 80 * s);
        text(dl, 20 * s, {vp->Pos.x + 40 * s, under + 34 * s}, COL_TEXT,
             (std::to_string(item.systems.size()) + " systems").c_str());
    }

    // The search of every system's games: its box at the header's right, opened by a click on it, View, Y, '/'
    // or Ctrl+F, or a letter or digit typed here (which it starts with).
    bool search_all = nav.search || nav.alt2, search_typed = false;
    {
        const float bx1 = vp->Pos.x + vp->Size.x - 40 * s;
        const float bx0 = std::max(bx1 - 400 * s, vp->Pos.x + 80 * s + text_size(32 * s, home_title).x +
                                                      text_size(18 * s, home_subtitle).x);
        if (bx1 - bx0 >= 160 * s) {
            const ImVec2 a{bx0, vp->Pos.y + 24 * s}, b{bx1, vp->Pos.y + 64 * s};
            const bool over = inside(a, b);
            dl->AddRectFilled(a, b, over ? COL_PANEL_FOCUS : COL_PANEL, 8 * s);
            const char *key = hint_key("View");
            draw_button_mark(dl, {a.x + 10 * s, a.y + 8 * s}, s, key);
            text_fit(dl, 20 * s, {a.x + 20 * s + button_mark_width(s, key), a.y + 10 * s}, COL_DIM, "Search every system's games",
                     b.x - a.x - 34 * s - button_mark_width(s, key));
            search_all |= over && click;
        }
    }
    const bool panel_up = quit_asked || computer_asked || full_gui_asked || report_shown || app.show_bios_warning ||
                          app.show_load_error || app.start_question_open();
    if (!search_all && keys_ours && !panel_up && !ImGui::IsKeyDown(ImGuiMod_Ctrl) && !ImGui::IsKeyDown(ImGuiMod_Super)) {
        for (int k = ImGuiKey_A; k <= ImGuiKey_Z && !search_typed; ++k) search_typed = ImGui::IsKeyPressed(static_cast<ImGuiKey>(k), false);
        for (int k = ImGuiKey_0; k <= ImGuiKey_9 && !search_typed; ++k) search_typed = ImGui::IsKeyPressed(static_cast<ImGuiKey>(k), false);
    }

    std::vector<std::pair<const char *, const char *>> hints{{"R3", sort_hint(mode)}};
    if (chosen) hints.push_back({"Menu", is_favorite(*chosen) ? "Unfavorite" : "Favorite"});
    if (!maker_open) hints.push_back({"View", "Search"});
    if (maker_open) hints.push_back({"B", "Close"});
    else if (active) hints.push_back({"B", "Quit"});
    hints.push_back({"A", "Open"});
    draw_footer(dl, s, hints);

    home_focus_id = items[home_focus].id;
    if (maker_open) maker_focus_id = std::string(item.systems[maker_focus]->id.value);
    if (nav.sort) step_sort(app, true);
    if (favorite && chosen) toggle_favorite_system(app, *chosen);
    if (search_all || search_typed) {
        maker_open = false;
        const bool from_keys = search_typed || (search_all && keys_last && !nav.alt2);
        open_library_search(from_keys);
        // The keyboard's text from now; a letter that opened it, its first.
        if (from_keys) start_text(library_query, search_typed);
        library_keys_typed = search_typed;
        return;
    }
    if (open && chosen) {
        family = chosen;
        current = screen::games;
        games_focus = 0;
        focus_game = -1;
        list_scroll = 0;
    }
}

// ── Search of every system's games ──────────────────────────────────────────────────────────────

void console_ui::open_library_search(bool from_keys) {
    current = screen::search_all;
    library_query.clear();
    library_results_stale = true;
    library_focus = 0;
    library_scroll = 0;
    library_keys_typed = false;
    // A controller's search starts on the on-screen keyboard; the keyboard's on the games, its keys typing.
    library_in_keys = !from_keys;
}

void console_ui::leave_library_search() {
    current = screen::home;
    library_query.clear();
    stop_text();
}

void console_ui::gather_library(imgui_emusyne_app &app) {
    // The systems, and their names, again when the chosen ones change.
    if (!library_valid || library_systems_seen != app.settings.systems_revision()) {
        library_valid = true;
        library_families = offered_families(app);
        library_systems_seen = app.settings.systems_revision();
        library_scan_seen = scan_count - 1; // the games again too
        library_systems.clear();
        for (const core_family_description *f : library_families) {
            library_system &sys = library_systems.emplace_back();
            sys.family = f;
            const auto add = [&](std::string_view name) {
                std::string folded = fold_name(name);
                if (folded.empty() || std::find(sys.names.begin(), sys.names.end(), folded) != sys.names.end()) return;
                sys.compacts.push_back(without_spaces(folded));
                sys.names.push_back(std::move(folded));
            };
            add(f->label);
            add(std::string(f->maker) + " " + std::string(core_family_short_label(*f)));
            for (const core_mode_description *mode : offered_modes(app, *f)) {
                add(mode->label);
                sys.models += (sys.models.empty() ? "" : "  ·  ") + std::string(mode->label);
            }
            const std::string_view synonyms = family_synonyms(f->id.value);
            for (size_t at = 0; at < synonyms.size();) {
                const size_t bar = std::min(synonyms.find('|', at), synonyms.size());
                add(synonyms.substr(at, bar - at));
                at = bar + 1;
            }
        }
    }
    // The games again whenever a list came from the scan's thread (the index copies them all: a few thousand).
    if (library_scan_seen == scan_count) return;
    library_scan_seen = scan_count;
    library_index.clear();
    library_gathered = 0;
    for (size_t i = 0; i < library_families.size(); ++i) {
        const core_family_description &f = *library_families[i];
        const std::string system(core_family_short_label(f));
        const std::vector<game_entry> &list = games(app, f);
        const bool looking = scanning(f);
        if (!looking) ++library_gathered;
        for (const game_entry &g : list) {
            std::string folded = fold_name(g.label);
            std::string compact = without_spaces(folded);
            library_index.push_back({g, &f, system, std::move(folded), std::move(compact)});
        }
        // Its row: how many games, then its models.
        library_system &sys = library_systems[i];
        sys.detail = (!list.empty() ? std::to_string(list.size()) + (list.size() == 1 ? " game" : " games")
                      : looking     ? std::string("Looking through its games folders")
                                    : std::string("No games yet")) +
                     (sys.models.empty() ? "" : "  ·  " + sys.models);
    }
    std::stable_sort(library_index.begin(), library_index.end(), [](const library_item &a, const library_item &b) {
        if (const int c = natural_compare(a.game.label, b.game.label)) return c < 0;
        return natural_compare(a.system, b.system) < 0;
    });
    library_results_stale = true;
}

void console_ui::render_library_search(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav) {
    const view_rect screen = screen_rect(!active);
    const view_rect *vp = &screen;
    gather_library(app);
    const bool gathering = library_gathered < library_families.size();

    // The query: the keyboard's text (once a key started it), Backspace or X a character less, Y a space, and the
    // on-screen keyboard's keys.
    bool query_changed = false;
    const auto erase = [&] {
        if (library_query.empty()) return;
        size_t cut = library_query.size() - 1;
        while (cut > 0 && (static_cast<unsigned char>(library_query[cut]) & 0xC0) == 0x80) --cut; // a whole character
        library_query.erase(cut);
        query_changed = true;
    };
    const auto space = [&] {
        if (library_query.empty() || library_query.back() == ' ') return;
        library_query += ' ';
        query_changed = true;
    };
    const bool panel_up = computer_asked || full_gui_asked || report_shown || app.show_bios_warning ||
                          app.show_load_error || app.start_question_open();
    if (keys_ours && !panel_up) {
        ImGuiIO &io = ImGui::GetIO();
        SDL_Window *window = SDL_GetKeyboardFocus();
        if (window && SDL_TextInputActive(window)) {
            if (search_skip_text) search_skip_text = false;
            else
                for (ImWchar c : io.InputQueueCharacters)
                    if (c >= 32 && c != 127) {
                        char utf8[5]{};
                        ImTextCharToUtf8(utf8, c);
                        library_query += utf8;
                        query_changed = library_keys_typed = true;
                    }
            io.InputQueueCharacters.resize(0);
        } else if (!ImGui::IsKeyDown(ImGuiMod_Ctrl) && !ImGui::IsKeyDown(ImGuiMod_Super)) {
            bool letter = false;
            for (int k = ImGuiKey_A; k <= ImGuiKey_Z && !letter; ++k) letter = ImGui::IsKeyPressed(static_cast<ImGuiKey>(k), false);
            for (int k = ImGuiKey_0; k <= ImGuiKey_9 && !letter; ++k) letter = ImGui::IsKeyPressed(static_cast<ImGuiKey>(k), false);
            if (letter) {
                start_text(library_query, true);
                query_changed = library_keys_typed = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_Space, false)) {
                start_text(library_query, false);
                space();
            }
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Backspace, true)) erase();
    }
    if (nav.alt) erase();
    if (nav.alt2) space();
    // The keyboard typed: its keys and the arrows have the games; a controller brings the on-screen keyboard back.
    if (!keys_last) library_keys_typed = false;
    const bool osk_shown = !library_keys_typed;
    if (library_keys_typed) library_in_keys = false;

    const std::vector<osk_key> &keys = osk_keys();
    osk_focus = std::clamp(osk_focus, 0, static_cast<int>(keys.size()) - 1);
    const auto press_key = [&](const osk_key &k) {
        switch (k.action) {
        case osk_action::type: {
            // A word's first letter a capital, the rest small.
            const bool word_start = library_query.empty() || library_query.back() == ' ';
            library_query += static_cast<char>(word_start ? k.ch : std::tolower(static_cast<unsigned char>(k.ch)));
            query_changed = true;
            break;
        }
        case osk_action::space: space(); break;
        case osk_action::erase: erase(); break;
        case osk_action::clear:
            query_changed |= !library_query.empty();
            library_query.clear();
            break;
        }
    };

    // The games the query finds (all of them, with none typed), in the index's order.
    const bool focus_to_top = query_changed;
    if (query_changed) library_results_stale = true;
    if (library_results_stale) {
        library_results_stale = false;
        const std::string query = fold_name(library_query), query_compact = without_spaces(query);
        library_results.clear();
        for (int i = 0; i < static_cast<int>(library_index.size()); ++i) {
            const library_item &item = library_index[static_cast<size_t>(i)];
            if (query.empty() || folded_match(item.folded, item.compact, query, query_compact)) library_results.push_back(i);
        }
        // The systems a query finds, by a name or a synonym (none with no query: the home lists them).
        library_system_results.clear();
        for (int i = 0; !query.empty() && i < static_cast<int>(library_systems.size()); ++i) {
            const library_system &sys = library_systems[static_cast<size_t>(i)];
            for (size_t k = 0; k < sys.names.size(); ++k)
                if (system_name_match(sys.names[k], sys.compacts[k], query, query_compact)) {
                    library_system_results.push_back(i);
                    break;
                }
        }
        std::stable_sort(library_system_results.begin(), library_system_results.end(), [&](int a, int b) {
            return natural_compare(library_systems[static_cast<size_t>(a)].family->label,
                                   library_systems[static_cast<size_t>(b)].family->label) < 0;
        });
    }
    // The rows: the systems found, then the games.
    const int systems_found = static_cast<int>(library_system_results.size());
    const int games_found = static_cast<int>(library_results.size());
    const int n = systems_found + games_found;
    const auto system_at = [&](int row) -> const library_system & {
        return library_systems[static_cast<size_t>(library_system_results[static_cast<size_t>(row)])];
    };
    const auto game_at = [&](int row) -> const library_item & {
        return library_index[static_cast<size_t>(library_results[static_cast<size_t>(row - systems_found)])];
    };
    if (focus_to_top) {
        library_focus = 0;
        library_scroll = 0;
        wheel_view = false;
    }
    library_focus = std::clamp(library_focus, 0, std::max(0, n - 1));

    // The focus: along the on-screen keyboard, off its right edge to the games, and back from them with left.
    bool play = false, favorite = false;
    if (library_in_keys && osk_shown) {
        int to = -1;
        if (nav.up) to = osk_step(osk_focus, 0, -1);
        if (nav.down) to = osk_step(osk_focus, 0, 1);
        if (nav.left) to = osk_step(osk_focus, -1, 0);
        if (nav.right) {
            to = osk_step(osk_focus, 1, 0);
            if (to < 0 && n > 0) library_in_keys = false;
        }
        if (to >= 0) osk_focus = to;
        if (nav.accept) press_key(keys[static_cast<size_t>(osk_focus)]);
        if (nav.favorite && n > 0) library_in_keys = false; // Menu: to the results
    } else {
        if (nav.up) library_focus = std::max(0, library_focus - 1);
        if (nav.down) library_focus = std::min(std::max(0, n - 1), library_focus + 1);
        if (nav.tab_prev) library_focus = std::max(0, library_focus - 8);
        if (nav.tab_next) library_focus = std::min(std::max(0, n - 1), library_focus + 8);
        if (nav.left && osk_shown) library_in_keys = true;
        play = nav.accept && n > 0;
        favorite = nav.favorite && n > 0;
    }

    // The header: the title, the query's box, and how many games it finds.
    const char *title = "Search";
    draw_header(dl, s, title, nullptr, -1);
    const ImVec4 accent = family_color({});
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = left_click();
    const auto inside = [&](ImVec2 a, ImVec2 b) { return mouse_here && mouse.x >= a.x && mouse.x < b.x && mouse.y >= a.y && mouse.y < b.y; };
    {
        char count[96];
        if (gathering)
            std::snprintf(count, sizeof(count), "Looking through %zu of %zu systems…",
                          std::min(library_gathered + 1, library_families.size()), library_families.size());
        else if (library_query.empty()) std::snprintf(count, sizeof(count), "%zu %s", library_index.size(), library_index.size() == 1 ? "game" : "games");
        else std::snprintf(count, sizeof(count), "%d of %zu games", games_found, library_index.size());
        const float cw = text_size(18 * s, count).x;
        text(dl, 18 * s, {vp->Pos.x + vp->Size.x - 40 * s - cw, vp->Pos.y + 36 * s}, COL_DIM, count);
        const float bx0 = vp->Pos.x + 72 * s + text_size(32 * s, title).x;
        const float bx1 = std::min(bx0 + 560 * s, vp->Pos.x + vp->Size.x - 64 * s - cw);
        if (bx1 - bx0 >= 120 * s) {
            const ImVec2 a{bx0, vp->Pos.y + 24 * s}, b{bx1, vp->Pos.y + 64 * s};
            dl->AddRectFilled(a, b, COL_PANEL_FOCUS, 8 * s);
            dl->AddRect(a, b, scaled(accent, 1.0f), 8 * s, 0, 2 * s);
            const float ty = a.y + (b.y - a.y - 20 * s) * 0.5f;
            if (library_query.empty()) {
                text(dl, 20 * s, {a.x + 14 * s, ty}, COL_DIM, "A game's name, on any system");
            } else {
                std::string shown = library_query;
                if (std::fmod(ImGui::GetTime(), 1.0) < 0.6) shown += "|";
                // The end of a long query, where the typing is.
                while (shown.size() > 1 && text_size(20 * s, shown.c_str()).x > b.x - a.x - 28 * s) {
                    size_t cut = 1;
                    while (cut < shown.size() && (static_cast<unsigned char>(shown[cut]) & 0xC0) == 0x80) ++cut;
                    shown.erase(0, cut);
                }
                text(dl, 20 * s, {a.x + 14 * s, ty}, COL_TEXT, shown.c_str());
            }
        }
    }

    const float y0 = vp->Pos.y + 104 * s, y1 = vp->Pos.y + vp->Size.y - 64 * s;
    float x0 = vp->Pos.x + 28 * s;
    const float x1 = vp->Pos.x + vp->Size.x - 28 * s;

    // The on-screen keyboard, on the left.
    if (osk_shown) {
        const float cell = std::min(58 * s, vp->Size.x * 0.42f / osk_columns);
        const float kx0 = vp->Pos.x + 40 * s, ky0 = y0 + 8 * s;
        for (int i = 0; i < static_cast<int>(keys.size()); ++i) {
            const osk_key &k = keys[static_cast<size_t>(i)];
            const ImVec2 a{kx0 + k.x * cell, ky0 + static_cast<float>(k.row) * cell};
            const ImVec2 b{a.x + k.w * cell - 6 * s, a.y + cell - 6 * s};
            const bool over = inside(a, b);
            if (over && (mouse_moved || click)) {
                osk_focus = i;
                library_in_keys = true;
            }
            if (over && click) press_key(k);
            const bool focused = library_in_keys && i == osk_focus;
            dl->AddRectFilled(a, b, focused ? COL_PANEL_FOCUS : over ? rgba(32, 36, 46) : COL_PANEL, 8 * s);
            if (focused) dl->AddRect(a, b, scaled(accent, 1.0f), 8 * s, 0, 2 * s);
            const float size = k.action == osk_action::type ? 24 * s : 18 * s;
            const ImVec2 ts = text_size(size, k.label);
            text(dl, size, {a.x + (b.x - a.x - ts.x) * 0.5f, a.y + (b.y - a.y - ts.y) * 0.5f},
                 focused || over ? COL_TEXT : k.action == osk_action::type ? rgba(200, 204, 214) : COL_DIM, k.label);
        }
        x0 = kx0 + osk_columns * cell + 24 * s;
    }

    // The games found: each with its system, played as its system's own list plays it.
    const float row_h = 72 * s, view = y1 - y0;
    float target = library_scroll;
    if (library_focus * row_h < target) target = library_focus * row_h;
    if ((library_focus + 1) * row_h > target + view) target = (library_focus + 1) * row_h - view;
    if (n > 0) {
        scroll_bar(dl, s, 200, x1 + 11 * s, y0, y1, n * row_h, library_scroll, scaled(accent, 1.0f));
        scroll_view(200, wheel, library_scroll, target, n * row_h - view, row_h);
    }
    const std::vector<std::string> &favorites = app.settings.get_favorite_games();
    const std::vector<std::string> &favorite_systems = app.settings.get_favorite_systems();
    // A row's favorite mark: its system's, or its game's.
    const auto is_favorite = [&](int row) {
        if (row < systems_found) return listed(favorite_systems, system_at(row).family->id.value);
        return listed(favorites, game_at(row).game.key);
    };
    dl->PushClipRect({x0, y0}, {x1, y1}, true);
    if (n == 0) {
        const char *none = gathering                ? "Looking through your games folders…"
                           : library_index.empty() && library_query.empty()
                               ? "No games yet: choose a system, then the folder its games are in."
                               : "No system or game's name has that.";
        text(dl, 22 * s, {x0 + 8 * s, y0 + 16 * s}, COL_DIM, none, x1 - x0 - 16 * s);
    }
    for (int i = 0; i < n; ++i) {
        const float top = y0 + i * row_h - library_scroll;
        if (top > y1 || top + row_h < y0) continue;
        const bool system_row = i < systems_found;
        const ImVec2 a{x0, top + 3 * s}, b{x1, top + row_h - 3 * s};
        // The mouse over a row focuses it; a click plays it, or on its star makes it a favorite or not.
        const bool over = inside(a, b) && mouse.y >= y0 && mouse.y < y1;
        const ImVec2 star{b.x - 34 * s, (a.y + b.y) * 0.5f};
        const bool over_star = over && mouse.x >= star.x - 26 * s;
        if (over && (mouse_moved || wheel_view)) {
            library_focus = i;
            library_in_keys = false;
        }
        if (over && click) {
            library_focus = i;
            library_in_keys = false;
            (over_star ? favorite : play) = true;
        }
        if (over && nav.step_back && !system_row) {
            library_focus = i;
            library_in_keys = false;
            open_game_menu(game_at(i).game, *game_at(i).family, is_favorite(i), mouse, mouse.y);
        }
        const bool focused = i == library_focus && !library_in_keys;
        const core_family_description &f = system_row ? *system_at(i).family : *game_at(i).family;
        const ImVec4 c = family_color(f.id.value);
        dl->AddRectFilled(a, b, system_row ? scaled(c, focused ? 0.34f : 0.22f) : focused ? COL_PANEL_FOCUS : COL_PANEL, 8 * s);
        dl->AddRectFilled(a, {a.x + 5 * s, b.y}, scaled(c, focused ? 1.0f : 0.55f), 8 * s, ImDrawFlags_RoundCornersLeft);
        if (focused && system_row) dl->AddRect(a, b, scaled(c, 1.0f), 8 * s, 0, 2 * s);
        // A game's system by name in its color, left of the star; a system's row says it is one.
        const char *pill = system_row ? "System" : game_at(i).system.c_str();
        const float pw = text_size(15 * s, pill).x + 18 * s;
        const ImVec2 pa{star.x - 30 * s - pw, (a.y + b.y) * 0.5f - 13 * s}, pb{star.x - 30 * s, (a.y + b.y) * 0.5f + 13 * s};
        dl->AddRectFilled(pa, pb, scaled(c, 0.42f), 13 * s);
        text(dl, 15 * s, {pa.x + 9 * s, pa.y + 4 * s}, COL_TEXT, pill);
        const float text_w = pa.x - a.x - 40 * s;
        if (system_row) {
            const library_system &sys = system_at(i);
            text_fit(dl, 24 * s, {a.x + 24 * s, a.y + 9 * s}, COL_TEXT, std::string(f.label), text_w);
            text_fit(dl, 16 * s, {a.x + 24 * s, a.y + 40 * s}, COL_DIM, sys.detail, text_w);
        } else {
            const library_item &item = game_at(i);
            text_fit(dl, 24 * s, {a.x + 24 * s, a.y + 9 * s}, COL_TEXT, item.game.label, text_w);
            text_fit(dl, 16 * s, {a.x + 24 * s, a.y + 40 * s}, item.game.machine ? scaled(c, 1.0f) : COL_DIM, item.game.detail, text_w);
        }
        if (is_favorite(i)) draw_star(dl, star, 13 * s, COL_STAR, true, 2 * s);
        else if (focused || over) draw_star(dl, star, 13 * s, rgba(255, 255, 255, over_star ? 220 : 110), false, 2 * s);
    }
    dl->PopClipRect();

    // The hints: the on-screen keyboard's keys, or the games'.
    const bool focused_system = library_focus < systems_found;
    const bool focused_favorite = n > 0 && is_favorite(library_focus);
    if (library_in_keys && osk_shown)
        draw_footer(dl, s, {{"Y", "Space"}, {"X", "Delete"}, {"Menu", "To the results"}, {"B", "Systems"}, {"A", "Type"}});
    else if (n > 0) {
        std::vector<std::pair<const char *, const char *>> hints;
        if (!focused_system) hints.push_back({"L3", "Options"});
        hints.insert(hints.end(), {{"Menu", focused_favorite ? "Unfavorite" : "Favorite"}, {"X", "Delete"}, {"B", "Systems"},
                                   {"A", focused_system ? "Open" : "Play"}});
        draw_footer(dl, s, hints);
    }
    else draw_footer(dl, s, {{"X", "Delete"}, {"B", "Systems"}});

    if (nav.content && n > 0 && !focused_system && !(library_in_keys && osk_shown)) {
        const float top = y0 + static_cast<float>(library_focus) * row_h - library_scroll;
        open_game_menu(game_at(library_focus).game, *game_at(library_focus).family, focused_favorite, {x0 + 48 * s, top + row_h}, top);
    }
    if (favorite && n > 0) {
        if (focused_system) {
            toggle_favorite_system(app, *system_at(library_focus).family);
        } else {
            const game_entry &g = game_at(library_focus).game;
            app.settings.set_favorite_game(g.path.c_str(), !focused_favorite);
            show_toast(g.label + (!focused_favorite ? ": a favorite" : ": not a favorite"));
        }
        play = false;
    }
    if (play && n > 0 && focused_system) {
        // A system: its games, as the home opens them.
        stop_text();
        family = system_at(library_focus).family;
        current = screen::games;
        games_focus = 0;
        focus_game = -1;
        list_scroll = 0;
    } else if (play && n > 0) {
        // As its system's own list plays it: that system shown (its settings, the menu's), the game on its model.
        const library_item &item = game_at(library_focus);
        stop_text();
        family = item.family;
        launch(app, item.game);
    }
}

void console_ui::render_games(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav_in) {
    const core_family_description &f = *family;
    const view_rect screen = screen_rect(!active);
    const view_rect *vp = &screen;
    const std::string title(f.label);
    nav_input nav = nav_in;
    draw_header(dl, s, title.c_str(), nullptr, 0);

    // The search: typed (its text, Backspace), started by View, '/' or Ctrl+F, a click on its box, or a letter or
    // digit typed on the list; B or Esc clears it, Enter plays the game it found.
    bool search_changed = false;
    if (search_typing) {
        ImGuiIO &io = ImGui::GetIO();
        if (search_skip_text) search_skip_text = false;
        else
            for (ImWchar c : io.InputQueueCharacters)
                if (c >= 32 && c != 127) {
                    char utf8[5]{};
                    ImTextCharToUtf8(utf8, c);
                    search += utf8;
                    search_changed = true;
                }
        io.InputQueueCharacters.resize(0);
        if (ImGui::IsKeyPressed(ImGuiKey_Backspace, true) && !search.empty()) {
            size_t cut = search.size() - 1;
            while (cut > 0 && (static_cast<unsigned char>(search[cut]) & 0xC0) == 0x80) --cut; // a whole character
            search.erase(cut);
            search_changed = true;
        }
    } else if (nav.search) {
        start_search(false);
    } else if (keys_ours && !ImGui::IsKeyDown(ImGuiMod_Ctrl) && !ImGui::IsKeyDown(ImGuiMod_Super)) {
        bool letter = false;
        for (int k = ImGuiKey_A; k <= ImGuiKey_Z && !letter; ++k) letter = ImGui::IsKeyPressed(static_cast<ImGuiKey>(k), false);
        for (int k = ImGuiKey_0; k <= ImGuiKey_9 && !letter; ++k) letter = ImGui::IsKeyPressed(static_cast<ImGuiKey>(k), false);
        if (letter) {
            start_search(true);
            search_changed = true;
        }
    }
    if (nav.back && (search_typing || !search.empty())) {
        search.clear();
        stop_search();
        search_changed = true;
        nav.back = false;
    }

    std::vector<game_entry> &list = games(app, f, nav.alt);
    if (nav.alt) {
        focus_game = -1;
        show_toast("Looking through the games folders…"); // take_scans says what it found
    }
    const bool looking = scanning(f);
    if (nav.alt2) { choose_folder(app, f); return; }
    bool order_changed = false;
    const games_order &order = order_games(app, f, list, order_changed);
    // The games the search finds, then a file from anywhere; with none listed, first the folder they would come from.
    const std::vector<std::string> folders = games_folders(app, f);
    constexpr int open_file_row = -1, folder_row = -2, looking_row = -3;
    std::vector<int> rows; // a game's index in the list, or one of those
    if (list.empty()) rows.push_back(looking ? looking_row : folder_row);
    for (const int i : order.order)
        if (search.empty() || matches_search(list[i].label, search)) rows.push_back(i);
    const bool none_found = !search.empty() && rows.empty();
    rows.push_back(open_file_row);
    const int n = static_cast<int>(rows.size());
    if (search_changed) {
        // The focused game stays focused while the search still finds it (cleared, it is where the search
        // found it), at the list's top.
        games_focus = 0;
        for (int r = 0; r < n; ++r)
            if (rows[r] >= 0 && rows[r] == focus_game) games_focus = r;
        list_top_row = games_focus;
    } else if (order_changed && focus_game >= 0) {
        // In a new order (another sort, a favorite, a game played) the focused game stays focused.
        for (int r = 0; r < n; ++r)
            if (rows[r] == focus_game) games_focus = r;
        list_top_row = -1;
    }

    // The letter strip: the letters the listed games begin with (a saved machine files under none), and each
    // one's first row; out of alphabetical order, the favorites' place and the played games' ahead of them.
    std::vector<int> letters, letter_row;
    for (int r = 0; r < n; ++r) {
        if (rows[r] < 0 || order.strip_key[rows[r]] == strip_nowhere) continue;
        const int letter = order.strip_key[rows[r]];
        if (letters.empty() || letters.back() != letter) {
            letters.push_back(letter);
            letter_row.push_back(r);
        }
    }
    const bool strip = letters.size() > 1;
    const auto letter_at = [&](int row) {
        // The strip's place for a row: its game's letter, the first letter above the games.
        int at = 0;
        for (int l = 0; l < static_cast<int>(letters.size()); ++l)
            if (letter_row[l] <= row) at = l;
        return at;
    };
    if (!strip) in_strip = false;
    games_focus = std::clamp(games_focus, 0, n - 1);
    if (strip && (nav.letter_prev || nav.letter_next)) {
        // The next letter's first game; back, the start of this letter's, or from there the letter before's.
        const int here = letter_at(games_focus);
        int at = here + 1;
        if (nav.letter_prev) at = games_focus > letter_row[here] ? here : here - 1;
        at = std::clamp(at, 0, static_cast<int>(letters.size()) - 1);
        games_focus = list_top_row = letter_row[at];
        strip_focus = at;
    }
    if (in_strip) {
        strip_focus = std::clamp(strip_focus, 0, static_cast<int>(letters.size()) - 1);
        if (nav.up) strip_focus = std::max(0, strip_focus - 1);
        if (nav.down) strip_focus = std::min(static_cast<int>(letters.size()) - 1, strip_focus + 1);
        if (nav.up || nav.down) list_top_row = letter_row[strip_focus];
        games_focus = letter_row[strip_focus];
        if (nav.right || nav.accept || nav.back) in_strip = false;
        nav.accept = nav.back = false;
    } else {
        if (nav.up || nav.down) list_top_row = -1;
        if (nav.up) games_focus = std::max(0, games_focus - 1);
        if (nav.down) games_focus = std::min(n - 1, games_focus + 1);
        if (nav.left && strip && !search_typing) {
            in_strip = true;
            strip_focus = letter_at(games_focus);
        }
    }
    games_focus = std::clamp(games_focus, 0, n - 1);

    // The list's own keys (not the search's or the strip's): its order, and the focused game a favorite or not.
    const bool list_keys = !search_typing && !in_strip;
    const int focused_game = rows[games_focus];
    if (search_typing) draw_footer(dl, s, {{"B", "Clear search"}, {"A", "Play"}});
    else if (in_strip) draw_footer(dl, s, {{"B", "Back"}, {"A", "To the games"}});
    else {
        std::vector<std::pair<const char *, const char *>> hints{{"R3", sort_hint(sort_of(app, false))}};
        if (focused_game >= 0) hints.push_back({"L3", "Options"});
        if (focused_game >= 0) hints.push_back({"Menu", order.favorite[focused_game] ? "Unfavorite" : "Favorite"});
        hints.insert(hints.end(), {{"Y", "Add folder"}, {"X", "Rescan"}, {"View", "Search"}});
        if (!scope) hints.push_back({"B", "Systems"});
        else if (active) hints.push_back({"B", "Quit"});
        hints.push_back({"A", "Play"});
        draw_footer(dl, s, hints);
    }

    const ImVec4 accent = family_color(f.id.value);
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = left_click();
    const auto inside = [&](ImVec2 a, ImVec2 b) { return mouse_here && mouse.x >= a.x && mouse.x < b.x && mouse.y >= a.y && mouse.y < b.y; };

    // The search's box, in the header between the title and the tabs.
    {
        const float bx0 = vp->Pos.x + 72 * s + text_size(32 * s, title.c_str()).x;
        const float bx1 = std::min(bx0 + 440 * s, vp->Pos.x + vp->Size.x - 380 * s);
        if (bx1 - bx0 >= 120 * s) {
            const ImVec2 a{bx0, vp->Pos.y + 24 * s}, b{bx1, vp->Pos.y + 64 * s};
            const bool over = inside(a, b);
            dl->AddRectFilled(a, b, search_typing || over ? COL_PANEL_FOCUS : COL_PANEL, 8 * s);
            if (search_typing) dl->AddRect(a, b, scaled(accent, 1.0f), 8 * s, 0, 2 * s);
            const float ty = a.y + (b.y - a.y - 20 * s) * 0.5f;
            if (search.empty() && !search_typing) {
                const char *key = hint_key("View");
                const float kw = button_mark_width(s, key);
                draw_button_mark(dl, {a.x + 10 * s, a.y + 8 * s}, s, key);
                text(dl, 20 * s, {a.x + 20 * s + kw, ty}, COL_DIM, "Search");
            } else {
                std::string shown = search;
                if (search_typing && std::fmod(ImGui::GetTime(), 1.0) < 0.6) shown += "|";
                // The end of a long search, where the typing is.
                while (shown.size() > 1 && text_size(20 * s, shown.c_str()).x > b.x - a.x - 28 * s) {
                    size_t cut = 1;
                    while (cut < shown.size() && (static_cast<unsigned char>(shown[cut]) & 0xC0) == 0x80) ++cut;
                    shown.erase(0, cut);
                }
                text(dl, 20 * s, {a.x + 14 * s, ty}, COL_TEXT, shown.c_str());
            }
            if (over && click && !search_typing) start_search(false);
        }
    }

    const float row_h = 72 * s, y0 = vp->Pos.y + 104 * s, y1 = vp->Pos.y + vp->Size.y - 64 * s;
    const float strip_w = strip ? 40 * s : 0.0f;
    const float x0 = vp->Pos.x + 28 * s + strip_w, x1 = vp->Pos.x + vp->Size.x - 28 * s;

    // The strip: each letter a step, the focused game's lit; the mouse jumps to one.
    if (strip) {
        const float cell = std::min(34 * s, (y1 - y0) / static_cast<float>(letters.size()));
        const int lit = in_strip ? strip_focus : letter_at(games_focus);
        for (int l = 0; l < static_cast<int>(letters.size()); ++l) {
            const ImVec2 a{vp->Pos.x + 22 * s, y0 + l * cell}, b{vp->Pos.x + 22 * s + strip_w - 4 * s, y0 + (l + 1) * cell};
            const bool over = inside(a, b);
            if (in_strip && l == strip_focus) dl->AddRectFilled(a, b, COL_PANEL_FOCUS, 6 * s);
            else if (over) dl->AddRectFilled(a, b, COL_PANEL, 6 * s);
            const float size = std::min(18 * s, cell * 0.8f);
            const ImU32 color = l == lit ? scaled(accent, 1.0f) : over ? COL_TEXT : COL_DIM;
            const ImVec2 middle{(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f};
            if (letters[l] == strip_favorites) {
                draw_star(dl, middle, size * 0.55f, color, true, 1.5f * s);
            } else if (letters[l] == strip_played) {
                draw_clock(dl, middle, size * 0.42f, color, 1.5f * s);
            } else {
                const std::string label = strip_label(letters[l]);
                const ImVec2 ts = text_size(size, label.c_str());
                text(dl, size, {a.x + (b.x - a.x - ts.x) * 0.5f, a.y + (b.y - a.y - ts.y) * 0.5f}, color, label.c_str());
            }
            if (over && click) {
                games_focus = list_top_row = letter_row[l];
                strip_focus = l;
                in_strip = false;
                wheel_view = false;
            }
        }
    }

    // The list follows the focus as far as shows it; a letter's first game (and the search's) comes to the top.
    const float view = y1 - y0;
    if (search_changed) wheel_view = false;
    if (wheel != 0.0f) list_top_row = -1;
    float target = list_scroll;
    if (list_top_row >= 0) {
        target = std::clamp(list_top_row * row_h, 0.0f, std::max(0.0f, n * row_h - view));
        if (search_changed || std::fabs(target - list_scroll) < 0.5f) {
            list_scroll = target;
            list_top_row = -1;
        }
    } else {
        if (games_focus * row_h < target) target = games_focus * row_h;
        if ((games_focus + 1) * row_h > target + view) target = (games_focus + 1) * row_h - view;
    }
    scroll_bar(dl, s, 0, x1 + 11 * s, y0, y1, n * row_h, list_scroll, scaled(accent, 1.0f));
    scroll_view(0, wheel, list_scroll, target, n * row_h - view, row_h);

    bool play = nav.accept;
    bool favorite = list_keys && nav.favorite && focused_game >= 0;
    if (search_typing && nav.accept) stop_search(); // Enter: the game found, the search kept
    dl->PushClipRect({x0, y0}, {x1, y1}, true);
    for (int i = 0; i < n; ++i) {
        const float top = y0 + i * row_h - list_scroll;
        if (top > y1 || top + row_h < y0) continue;
        const ImVec2 a{x0, top + 3 * s}, b{x1, top + row_h - 3 * s};
        // The mouse over a row focuses it; a click plays it, or on its star makes it a favorite or not.
        const bool over = inside(a, b) && mouse.y >= y0 && mouse.y < y1;
        const ImVec2 star{b.x - 34 * s, (a.y + b.y) * 0.5f};
        const bool over_star = over && rows[i] >= 0 && mouse.x >= star.x - 26 * s;
        if (over && (mouse_moved || wheel_view) && !in_strip && list_top_row < 0) games_focus = i;
        if (over && click) {
            games_focus = i;
            in_strip = false;
            (over_star ? favorite : play) = true;
        }
        if (over && nav.step_back && rows[i] >= 0) {
            games_focus = i;
            in_strip = false;
            open_game_menu(list[rows[i]], f, order.favorite[rows[i]], mouse, mouse.y);
        }
        const bool focused = i == games_focus && !in_strip;
        dl->AddRectFilled(a, b, focused ? COL_PANEL_FOCUS : COL_PANEL, 8 * s);
        if (focused) dl->AddRectFilled(a, {a.x + 5 * s, b.y}, scaled(accent, 1.0f), 8 * s, ImDrawFlags_RoundCornersLeft);
        std::string label, detail;
        bool machine = false;
        if (rows[i] >= 0) {
            const game_entry &g = list[rows[i]];
            label = g.label;
            detail = g.detail;
            machine = g.machine;
        } else if (rows[i] == looking_row) {
            label = "Looking through your games folders…";
            detail = folders.size() == 1 ? folders.front() : std::to_string(folders.size()) + " folders";
        } else if (rows[i] == folder_row) {
            label = folders.empty() ? "Choose your games folder…" : "Add another games folder…";
            detail = folders.empty() ? "The folder your " + title + " games are in: they are listed here"
                     : folders.size() == 1 ? "Nothing in " + folders.front() + " runs on this system"
                                           : "Nothing in your games folders runs on this system";
        } else {
            label = "Open a file…";
            detail = none_found ? "No game's name has \"" + search + "\": a disc image or a saved machine from anywhere"
                                : "A disc image or a saved machine, wherever it is on this computer";
        }
        const float text_w = b.x - a.x - (rows[i] >= 0 ? 96 * s : 48 * s); // a game's row: its star on the right
        text_fit(dl, 24 * s, {a.x + 24 * s, a.y + 9 * s}, rows[i] >= 0 ? COL_TEXT : scaled(accent, 1.0f), label, text_w);
        text_fit(dl, 16 * s, {a.x + 24 * s, a.y + 40 * s}, machine ? scaled(accent, 1.0f) : COL_DIM, detail, text_w);
        if (rows[i] >= 0 && order.favorite[rows[i]]) draw_star(dl, star, 13 * s, COL_STAR, true, 2 * s);
        else if (rows[i] >= 0 && (focused || over))
            draw_star(dl, star, 13 * s, rgba(255, 255, 255, over_star ? 220 : 110), false, 2 * s);
    }
    dl->PopClipRect();
    focus_game = rows[games_focus];
    if (list_keys && nav.sort) step_sort(app, false);
    if (list_keys && nav.content && focused_game >= 0) {
        const float top = y0 + static_cast<float>(games_focus) * row_h - list_scroll;
        open_game_menu(list[focused_game], f, order.favorite[focused_game], {x0 + 48 * s, top + row_h}, top);
    }
    if (favorite && rows[games_focus] >= 0) {
        const game_entry &g = list[rows[games_focus]];
        const bool now = !order.favorite[rows[games_focus]];
        app.settings.set_favorite_game(g.path.c_str(), now);
        show_toast(g.label + (now ? ": a favorite" : ": not a favorite"));
        play = false;
    }
    if (play && !in_strip) {
        const int row = rows[games_focus];
        if (search_typing) stop_search();
        if (row >= 0) launch(app, list[row]);
        else if (row == looking_row) {} // its games come when the scan has them
        else if (row == folder_row) choose_folder(app, f);
        else open_file(app, f);
    }
}

void console_ui::note_mouse(const SDL_Event &event) {
    if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && event.button.button == SDL_BUTTON_LEFT) left_press_at = event.button.timestamp;
}

void console_ui::follow_page() {
    const page_id now{current, family, maker_open, menu_open, menu_page};
    if (now != page_shown) {
        page_shown = now;
        page_frames = 0;
        page_opened_by = left_press_at;
    } else if (++page_frames == 1) page_on_at = SDL_GetTicksNS();
    constexpr u64 double_click = 500'000'000;
    page_takes_clicks = page_frames > 0 && left_press_at >= page_on_at && left_press_at - page_opened_by >= double_click;
}

bool console_ui::left_click() const {
    return mouse_here && page_takes_clicks && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
}

void console_ui::render(imgui_emusyne_app &app) {
    poll_bios_scan(app);
    scan_hold = false; // no game runs
    if (scanner) scanner->set_paused(scan_hold);
    take_scans(app);
    follow_page();
    // Under the full GUI its windows are over these screens: the keys are the screens' while they have the focus
    // (or no window has it), and the mouse while it is over them.
    keys_ours = active || home_focused || !ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow);
    // On the games list the letters type its search; on the home and the search of every system's, that one.
    library_typing = current == screen::search_all;
    letters_are_text = keys_ours && (current == screen::games || current == screen::home || library_typing);
    nav_input nav = read_nav(keys_ours, letters_are_text);
    if (app.hotkey_state.combination_held()) nav = {}; // a hotkey's buttons
    // The panel over this answers the buttons: the BIOS's, a load error's, an app notice's (show_app_notice).
    if (app.show_bios_warning || app.show_load_error || app.app_notice_open()) nav = {};
    const bool asking_quit = quit_asked;  // asked on an earlier frame: the press that asked is not its answer
    const bool asking_computer = computer_asked, asking_full_gui = full_gui_asked, showing_report = report_shown;
    const nav_input quit_nav = nav;
    const bool in_game_menu = game_menu.open;
    if (asking_quit || asking_computer || asking_full_gui || showing_report || in_game_menu) nav = {};
    if (in_game_menu) keys_ours = false; // a letter typed is not the search's
    follow_bug_report(app);
    const view_rect screen = screen_rect(!active);
    const view_rect *vp = &screen;
    const float s = std::max(0.5f, vp->Size.y / DESIGN_HEIGHT);
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, COL_BACKGROUND);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoScrollWithMouse;
    ImGui::Begin("##console", nullptr, flags);
    if (!active) ImGui::BringWindowToDisplayBack(ImGui::GetCurrentWindow()); // under the full GUI's windows
    home_focused = !active && ImGui::IsWindowFocused();
    mouse_here = (active || ImGui::IsWindowHovered()) && !app.show_bios_warning && !app.show_load_error &&
                 !app.app_notice_open() &&
                 !app.start_question_open() && !quit_asked && !computer_asked && !full_gui_asked && !report_shown && !game_menu.open &&
                 !(current == screen::xbox_saves && (app.xbox_saves.confirm_wanted || saves_delete_asked));
    read_wheel();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    settings_live = false;
    // A build of one system (EMUSYNE_CORES=xbox) is that system's emulator: its games, no home screen. So is a
    // build of more with one of them chosen (Settings > Systems), followed when the choice changes, back on the
    // home or games screen.
    if ((!scope || scope_auto) && systems_seen != app.settings.systems_revision() &&
        (current == screen::home || current == screen::games)) {
        systems_seen = app.settings.systems_revision();
        const auto families = app.offered_families();
        if (scope_auto && (families.size() != 1 || families.front() != scope)) {
            scope = family = nullptr;
            scope_auto = false;
            current = screen::home;
        }
        if (!scope && families.size() == 1) {
            scope = family = families.front();
            scope_auto = true;
            current = screen::games;
        }
    }
    // A system turned off has no games or settings here.
    if (family && family != scope && (current == screen::home || current == screen::games) &&
        offered_modes(app, *family).empty())
        family = nullptr;
    if (!family && current != screen::home && current != screen::search_all) current = screen::home;
    // A launch for one system has no home to search from.
    if (scope && current == screen::search_all) {
        leave_library_search();
        current = screen::games;
    }
    if (current != screen::games) list_top_row = -1;

    switch (current) {
    case screen::home:
        if (nav.back && maker_open) maker_open = false; // B closes a maker's systems first
        else if (nav.back && active) quit_asked = true; // the first screen: B leaves the app, once asked
        render_home(app, dl, s, nav);
        break;
    case screen::search_all:
        if (nav.back) { leave_library_search(); break; } // B or Esc: back to the systems, whatever is typed
        render_library_search(app, dl, s, nav);
        break;
    case screen::games: {
        if (nav.tab_next || nav.tab_prev) {
            current = screen::settings;
            settings_focus = 0;
            list_scroll = 0;
            bios_results_system = -1; // files may have gone into the BIOS folder since
            break;
        }
        // B clears a search, or leaves the letter strip, before it leaves the list.
        const bool list_takes_back = search_typing || !search.empty() || in_strip;
        if (nav.back && !scope && !list_takes_back) { current = screen::home; break; }
        if (nav.back && active && !list_takes_back) quit_asked = true; // a one-system app's first screen
        render_games(app, dl, s, nav);
        break;
    }
    case screen::settings:
        if (nav.tab_next || nav.tab_prev) { current = screen::games; list_scroll = 0; break; }
        if (nav.back) { current = scope ? screen::games : screen::home; list_scroll = 0; break; }
        draw_header(dl, s, std::string(family->label).c_str(), nullptr, 1);
        draw_footer(dl, s, {{"B", "Back"}, {"Y", "Quick menu"}, {"A", "Change"}});
        render_settings(app, dl, s, nav, settings_page::system, vp->Pos.x + 16 * s, vp->Pos.y + 100 * s,
                        vp->Pos.x + vp->Size.x - 16 * s, vp->Pos.y + vp->Size.y - 64 * s);
        break;
    case screen::audio_settings:
        if (nav.back) { current = screen::settings; settings_focus = 0; list_scroll = 0; break; }
        draw_header(dl, s, get_audio_ui_strings().page_title, std::string(family->label).c_str(), -1);
        draw_footer(dl, s, {{"B", "Back"}, {"Y", "Quick menu"}, {"A", "Change"}});
        render_settings(app, dl, s, nav, settings_page::audio, vp->Pos.x + 16 * s, vp->Pos.y + 100 * s,
                        vp->Pos.x + vp->Size.x - 16 * s, vp->Pos.y + vp->Size.y - 64 * s);
        break;
    case screen::other_settings:
        if (nav.back) { current = screen::settings; settings_focus = 0; list_scroll = 0; break; }
        draw_header(dl, s, "Other settings", std::string(family->label).c_str(), -1);
        draw_footer(dl, s, {{"B", "Back"}, {"Y", "Quick menu"}, {"A", "Change"}});
        render_settings(app, dl, s, nav, settings_page::other, vp->Pos.x + 16 * s, vp->Pos.y + 100 * s,
                        vp->Pos.x + vp->Size.x - 16 * s, vp->Pos.y + vp->Size.y - 64 * s);
        break;
    case screen::systems:
        if (nav.back) { current = screen::other_settings; settings_focus = 0; list_scroll = 0; break; }
        draw_header(dl, s, "Systems", nullptr, -1);
        draw_footer(dl, s, {{"B", "Back"}, {"A", "Change"}});
        render_settings(app, dl, s, nav, settings_page::systems, vp->Pos.x + 16 * s, vp->Pos.y + 100 * s,
                        vp->Pos.x + vp->Size.x - 16 * s, vp->Pos.y + vp->Size.y - 64 * s);
        break;
    case screen::controllers:
        if (nav.back) { current = screen::settings; settings_focus = 0; list_scroll = 0; break; }
        draw_header(dl, s, "Controllers", std::string(family->label).c_str(), -1);
        draw_footer(dl, s, {{"B", "Back"}, {"A", "Change"}});
        render_settings(app, dl, s, nav, settings_page::controllers, vp->Pos.x + 16 * s, vp->Pos.y + 100 * s,
                        vp->Pos.x + vp->Size.x - 16 * s, vp->Pos.y + vp->Size.y - 64 * s);
        break;
    case screen::xbox_saves: {
        if (app.xbox_saves.confirm_wanted) {
            render_xbox_saves_answer(app, nav);
            nav = {};
        } else {
            saves_answer_shown = false;
        }
        if (saves_delete_asked && !app.xbox_saves.confirm_wanted) {
            render_xbox_saves_delete(app, nav);
            nav = {};
        }
        if (nav.back) {
            if (saves_importing) saves_importing = false;
            else current = screen::settings;
            saves_focus = 0;
            saves_scroll = 0;
            break;
        }
        const std::string disk_name = app.xbox_saves.disk.empty()
            ? std::string() : std::filesystem::path(app.xbox_saves.disk).filename().string();
        draw_header(dl, s, saves_importing ? "Import saves" : "Game saves", disk_name.c_str(), -1);
        render_xbox_saves(app, dl, s, nav, vp->Pos.x + 16 * s, vp->Pos.y + 100 * s, vp->Pos.x + vp->Size.x - 16 * s,
                          vp->Pos.y + vp->Size.y - 64 * s);
        break;
    }
    case screen::x360_content:
        if (nav.back) { current = screen::games; break; }
        draw_header(dl, s, "Updates and DLC", content_game.c_str(), -1);
        render_x360_content(app, dl, s, nav, vp->Pos.x + 16 * s, vp->Pos.y + 100 * s, vp->Pos.x + vp->Size.x - 16 * s,
                            vp->Pos.y + vp->Size.y - 64 * s);
        break;
    case screen::x360_saves:
        if (nav.back) { current = screen::games; break; }
        draw_header(dl, s, "Earlier saves", content_game.c_str(), -1);
        render_x360_saves(app, dl, s, nav, vp->Pos.x + 16 * s, vp->Pos.y + 100 * s, vp->Pos.x + vp->Size.x - 16 * s,
                          vp->Pos.y + vp->Size.y - 64 * s);
        break;
    case screen::x360_drive:
        render_x360_drive(app, dl, s, nav, vp->Pos.x + 16 * s, vp->Pos.y + 100 * s, vp->Pos.x + vp->Size.x - 16 * s,
                          vp->Pos.y + vp->Size.y - 64 * s);
        break;
    case screen::mapping_all: case screen::mapping_type: {
        if (nav.back) { current = screen::controllers; settings_focus = 0; list_scroll = 0; break; }
        const device_type_description *type = current == screen::mapping_type
            ? get_hardware_catalog().find_device_type({mapping_type_id}) : nullptr;
        const std::string subtitle = current == screen::mapping_all ? "All systems" : type ? std::string(type->label) : "";
        draw_header(dl, s, "Button mapping", subtitle.c_str(), -1);
        if (waits == wait_for::nothing) draw_footer(dl, s, {{"B", "Back"}, {"Y", "Clear"}, {"A", "Change"}});
        else draw_footer(dl, s, {});
        render_settings(app, dl, s, nav, current == screen::mapping_all ? settings_page::mapping_all : settings_page::mapping_type,
                        vp->Pos.x + 16 * s, vp->Pos.y + 100 * s, vp->Pos.x + vp->Size.x - 16 * s,
                        vp->Pos.y + vp->Size.y - 64 * s);
        break;
    }
    case screen::hotkeys:
        if (nav.back) { current = screen::other_settings; settings_focus = 0; list_scroll = 0; break; }
        draw_header(dl, s, "Hotkeys", std::string(family->label).c_str(), -1);
        if (waits == wait_for::nothing) draw_footer(dl, s, {{"B", "Back"}, {"X", "None"}, {"Y", "Default"}, {"A", "Change"}});
        else draw_footer(dl, s, {});
        render_settings(app, dl, s, nav, settings_page::hotkeys, vp->Pos.x + 16 * s, vp->Pos.y + 100 * s,
                        vp->Pos.x + vp->Size.x - 16 * s, vp->Pos.y + vp->Size.y - 64 * s);
        break;
    }
    if (current != screen::games && search_typing) stop_search();
    if (asking_quit) render_quit_question(app, quit_nav);
    else if (asking_computer) render_computer_question(app, quit_nav);
    else if (asking_full_gui) render_full_gui_notice(app, quit_nav);
    else if (showing_report) render_bug_report_panel(app, quit_nav);
    else if (game_menu.open) render_game_menu(app, quit_nav);
    ImGui::End();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

void console_ui::open_game_menu(const game_entry &game, const core_family_description &f, bool favorite, ImVec2 at, float over) {
    game_menu = {.open = true, .first = true, .game = game, .family = &f, .favorite = favorite, .at = at, .over = over, .focus = 0};
}

void console_ui::render_game_menu(imgui_emusyne_app &app, const nav_input &nav) {
    game_menu_state &menu = game_menu;
    const bool first = std::exchange(menu.first, false);
    const bool x360 = menu.family->id.value == "xbox360";
    std::vector<std::pair<game_action, const char *>> items{{game_action::play, "Play"},
                                                            {game_action::favorite, menu.favorite ? "Not a favorite" : "Favorite"}};
    if (x360 && !menu.game.machine) items.emplace_back(game_action::content, "Updates and DLC");
    if (x360 && !menu.game.machine) items.emplace_back(game_action::saves, "Earlier saves");
    if (x360) items.emplace_back(game_action::drive, "Hard drive");
    items.emplace_back(game_action::settings, "Settings");
    const int count = static_cast<int>(items.size());
    if (!first && nav.up) menu.focus = (menu.focus + count - 1) % count;
    if (!first && nav.down) menu.focus = (menu.focus + 1) % count;
    menu.focus = std::clamp(menu.focus, 0, count - 1);

    const view_rect screen = screen_rect(!active);
    const float s = std::max(0.5f, screen.Size.y / DESIGN_HEIGHT);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(screen.Pos, {screen.Pos.x + screen.Size.x, screen.Pos.y + screen.Size.y}, rgba(0, 0, 0, 120));
    const float row_h = 48 * s, title_h = 48 * s, hints_h = 50 * s, w = std::min(400 * s, screen.Size.x - 32 * s);
    const float h = title_h + static_cast<float>(count) * row_h + hints_h, edge = 12 * s;
    // At the mouse, or under the game: wholly on the screen, above the game where there is no room under it.
    ImVec2 a{std::clamp(menu.at.x, screen.Pos.x + edge, screen.Pos.x + screen.Size.x - edge - w), menu.at.y};
    if (a.y + h > screen.Pos.y + screen.Size.y - edge)
        a.y = menu.over - h >= screen.Pos.y + edge ? menu.over - h : screen.Pos.y + screen.Size.y - edge - h;
    const ImVec2 b{a.x + w, a.y + h};
    const ImU32 accent = scaled(family_color(menu.family->id.value), 1.0f);
    dl->AddRectFilled(a, b, rgba(18, 21, 27, 252), 10 * s);
    dl->AddRect(a, b, rgba(58, 65, 82), 10 * s, 0, 1.0f);
    text_fit(dl, 18 * s, {a.x + 20 * s, a.y + 16 * s}, COL_DIM, menu.game.label, w - 40 * s);

    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const auto inside = [&](ImVec2 p, ImVec2 q) { return mouse.x >= p.x && mouse.x < q.x && mouse.y >= p.y && mouse.y < q.y; };
    const bool click = !first && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    int chosen = !first && nav.accept ? menu.focus : -1;
    for (int i = 0; i < count; ++i) {
        const ImVec2 ra{a.x + 8 * s, a.y + title_h + static_cast<float>(i) * row_h}, rb{b.x - 8 * s, ra.y + row_h - 4 * s};
        const bool over = inside(ra, rb);
        if (over && mouse_moved) menu.focus = i;
        if (over && click) chosen = menu.focus = i;
        const bool focused = i == menu.focus;
        if (focused) {
            dl->AddRectFilled(ra, rb, COL_PANEL_FOCUS, 7 * s);
            dl->AddRectFilled(ra, {ra.x + 4 * s, rb.y}, accent, 7 * s, ImDrawFlags_RoundCornersLeft);
        }
        text(dl, 21 * s, {ra.x + 16 * s, ra.y + (rb.y - ra.y - 21 * s) * 0.5f}, focused ? COL_TEXT : rgba(200, 204, 214), items[static_cast<size_t>(i)].second);
    }
    const int hint = clickable_hints(dl, {a.x + 20 * s, b.y - 40 * s}, s, {{hint_key("A"), "Choose"}, {hint_key("B"), "Close"}}, !first);
    if (hint == 0) chosen = menu.focus;
    const bool away = !first && (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)) && !inside(a, b);
    if (chosen < 0) {
        if (!first && (nav.back || hint == 1 || away)) menu.open = false;
        return;
    }
    // (Copied: what it leads to may open another.)
    const game_menu_state of = std::exchange(menu, {});
    const game_action action = items[static_cast<size_t>(chosen)].first;
    if (action == game_action::favorite) {
        app.settings.set_favorite_game(of.game.path.c_str(), !of.favorite);
        show_toast(of.game.label + (of.favorite ? ": not a favorite" : ": a favorite"));
        return;
    }
    // The rest is done on the game's system, as from its own list.
    if (current == screen::search_all) stop_text();
    if (search_typing) stop_search();
    family = of.family;
    switch (action) {
    case game_action::play: launch(app, of.game); break;
    case game_action::content: open_x360_content(app, of.game); break;
    case game_action::saves:
        app.xbox360_saves.open(app, of.game.path);
        content_game = of.game.label;
        content_focus = 0;
        content_scroll = 0;
        current = screen::x360_saves;
        break;
    case game_action::drive: open_x360_drive(app, screen::games); break;
    case game_action::settings:
        current = screen::settings;
        settings_focus = 0;
        list_scroll = 0;
        bios_results_system = -1; // files may have gone into the BIOS folder since
        break;
    case game_action::favorite: break;
    }
}

void console_ui::render_quit_question(imgui_emusyne_app &app, const nav_input &nav) {
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const float s = std::max(0.5f, vp->Size.y / DESIGN_HEIGHT);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(vp->Pos, {vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y}, rgba(0, 0, 0, 170));
    // An update to tell (update_notice.cpp): its words under the question, and X for its page (Y skips a newer
    // release that isn't urgent). Each answer quits but B's.
    const imgui_emusyne_app::update_news news = app.update_news_now();
    const bool told = news.kind != imgui_emusyne_app::update_news::none;
    if (told) app.update_quit_told = true; // the quit this panel asks tells it here, not again
    const bool skippable = news.kind == imgui_emusyne_app::update_news::newer;
    const float w = std::min(told ? 720 * s : 520 * s, vp->Size.x - 32 * s);
    const float wrap = w - 64 * s;
    const float body_h = told ? text_size(22 * s, news.text.c_str(), wrap).y + 70 * s : 0.0f;
    const float h = 170 * s + body_h;
    const ImVec2 a{vp->Pos.x + (vp->Size.x - w) * 0.5f, vp->Pos.y + (vp->Size.y - h) * 0.5f}, b{a.x + w, a.y + h};
    dl->AddRectFilled(a, b, rgba(14, 16, 20, 250), 14 * s);
    text(dl, 28 * s, {a.x + 32 * s, a.y + 28 * s}, COL_TEXT, "Quit " EMUSYNE_PRODUCT_NAME "?");
    if (told) {
        text(dl, 24 * s, {a.x + 32 * s, a.y + 82 * s}, news.kind == imgui_emusyne_app::update_news::urgent ? rgba(255, 196, 64) : COL_TEXT,
             news.title.c_str());
        text(dl, 22 * s, {a.x + 32 * s, a.y + 118 * s}, COL_DIM, news.text.c_str(), wrap);
    }
    const auto quit_answering = [&](int chosen) {
        quit_asked = false;
        app.answer_update_news(news, chosen);
        request_quit();
    };
    const ImVec2 hints_at{a.x + 32 * s, b.y - 50 * s};
    const char *page = told ? news.answers.front().c_str() : "";
    const int clicked = !told       ? clickable_hints(dl, hints_at, s, {{"A", "Quit"}, {"B", "Stay"}}, true)
                        : skippable ? clickable_hints(dl, hints_at, s, {{"A", "Quit"}, {"X", page}, {"Y", "Skip this version"}, {"B", "Stay"}}, true)
                                    : clickable_hints(dl, hints_at, s, {{"A", "Quit"}, {"X", page}, {"B", "Stay"}}, true);
    const int stay = !told ? 1 : skippable ? 3 : 2;
    if (nav.accept || clicked == 0) quit_answering(static_cast<int>(news.answers.size()) - 1); // Later / OK
    else if (told && (nav.alt || clicked == 1)) quit_answering(0);
    else if (skippable && (nav.alt2 || clicked == 2)) quit_answering(1);
    else if (nav.back || clicked == stay) quit_asked = false;
}

// A question over the whole window: its title, its words, and two answers, A's and B's (each a key when the
// keyboard was used last); 0 or 1 for the one chosen (a button, or a click), -1 for none yet.
int console_ui::question_panel(const nav_input &nav, const std::string &title, const std::string &message,
                               const char *yes, const char *no) {
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const float s = std::max(0.5f, vp->Size.y / DESIGN_HEIGHT);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(vp->Pos, {vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y}, rgba(0, 0, 0, 170));
    const float w = std::min(760 * s, vp->Size.x - 32 * s), wrap = w - 64 * s;
    const float h = std::min(196 * s + text_size(20 * s, message.c_str(), wrap).y, vp->Size.y - 32 * s);
    const ImVec2 a{vp->Pos.x + (vp->Size.x - w) * 0.5f, vp->Pos.y + (vp->Size.y - h) * 0.5f}, b{a.x + w, a.y + h};
    dl->AddRectFilled(a, b, rgba(14, 16, 20, 250), 14 * s);
    const float x = a.x + 32 * s;
    text(dl, 28 * s, {x, a.y + 28 * s}, COL_TEXT, title.c_str(), wrap);
    text(dl, 20 * s, {x, a.y + 82 * s}, COL_DIM, message.c_str(), wrap);
    const int clicked = no ? clickable_hints(dl, {x, b.y - 50 * s}, s, {{hint_key("A"), yes}, {hint_key("B"), no}}, true)
                           : clickable_hints(dl, {x, b.y - 50 * s}, s, {{hint_key("A"), yes}}, true);
    if (nav.accept || clicked == 0) return 0;
    if (nav.back || clicked == 1) return no ? 1 : 0;
    return -1;
}

void console_ui::save_bug_report(imgui_emusyne_app &app) {
    if (!app.bug_reports.make(app, true, false)) {
        show_toast("A bug report is being made");
        return;
    }
    report_shown = report_waiting = true;
}

void console_ui::render_bug_report_panel(imgui_emusyne_app &app, const nav_input &nav) {
    int answer;
    if (app.bug_reports.capturing())
        answer = question_panel(nav, "Making a bug report…", "Capturing the game's next frame for the Render Inspector.",
                                "OK", nullptr);
    else if (app.bug_reports.busy())
        answer = question_panel(nav, "Making a bug report…", "Its zip goes in the bug-reports folder beside the settings.",
                                "OK", nullptr);
    else if (app.bug_reports.failed())
        answer = question_panel(nav, "The bug report was not saved", app.bug_reports.result(), "OK", nullptr);
    else
        answer = question_panel(nav, "Bug report saved", app.bug_reports.result() + "\n\n" + app.bug_reports.advice(),
                                "OK", nullptr);
    if (answer >= 0) report_shown = false;
}

void console_ui::follow_bug_report(imgui_emusyne_app &app) {
    if (!report_waiting || app.bug_reports.busy()) return;
    report_waiting = false;
    if (report_shown) return;
    const std::string &result = app.bug_reports.result();
    if (app.bug_reports.failed()) show_toast("The bug report was not saved");
    else show_toast("Bug report saved: " + result.substr(result.find_last_of("/\\") + 1));
}

void console_ui::render_computer_question(imgui_emusyne_app &app, const nav_input &nav) {
    const std::string name(computer_asked->label);
    const int answer = question_panel(nav, "The " + name + " is a computer",
        "A computer is used with a keyboard and a mouse, which the full GUI is made for. Turn on the full GUI to use "
        "the " + name + "; Full GUI in Other settings turns it off again.", "Turn on the full GUI", "Close");
    if (answer >= 0) computer_asked = nullptr;
    if (answer == 0) full_gui_on(app, "The full GUI is on: start the game again");
}

void console_ui::full_gui_on(imgui_emusyne_app &app, std::string toast_after) {
    if (app.settings.get_console_value("full_gui_noticed") != "1") {
        full_gui_asked = true;
        full_gui_toast = std::move(toast_after);
        return;
    }
    set_full_gui(app, true);
    if (!toast_after.empty()) show_toast(std::move(toast_after));
}

void console_ui::render_full_gui_notice(imgui_emusyne_app &app, const nav_input &nav) {
    const int answer = question_panel(nav, "The full GUI is for advanced users",
        "The full GUI is meant for advanced users and for working on the emulation cores: the desktop version's menu "
        "bar, windows and debugging tools, over this interface. Games play best without it. Its View menu, or Full "
        "GUI in Other settings, turns it off again.", "OK, turn it on", "Back");
    if (answer < 0) return;
    full_gui_asked = false;
    app.settings.set_console_value("full_gui_noticed", "1"); // asked once
    if (answer == 0) full_gui_on(app, std::move(full_gui_toast));
    full_gui_toast.clear();
}

// ── Over a running game ─────────────────────────────────────────────────────────────────────────

// The controller's buttons that open it. View + Menu do not where a hotkey of the user's has the two (Exit, say).
static std::string menu_buttons(const imgui_emusyne_app &app) {
    for (size_t i = 0; i < hotkey_count; ++i) {
        u32 pair = 0;
        const key_combination &c = app.settings.get(static_cast<hotkey>(i));
        for (const Binding &b : c.parts)
            if (b.source == BindingSource::GamepadButton)
                pair |= b.gamepad_btn == SDL_GAMEPAD_BUTTON_BACK ? 1u : b.gamepad_btn == SDL_GAMEPAD_BUTTON_START ? 2u : 0u;
        if (c.parts.size() == 2 && pair == 3u) return "Press Guide or hold L4 + R4";
    }
    return "Hold View + Menu or L4 + R4";
}

// The keys that open the menu over a game: the menu hotkey (Esc) and F1.
static std::string menu_keys(imgui_emusyne_app &app) {
#if defined(__ANDROID__)
    // A phone's Back is the app's Escape (application.cpp), and it has no F1.
    (void)app;
    return "Back";
#endif
    const key_combination &key = app.settings.get(hotkey::console_menu);
    if (key.is_none() || key.is_key(ImGuiKey_F1)) return "F1";
    return key.display_name() + " or F1";
}

static bool any_button_held() {
    if (ImGui::IsKeyDown(ImGuiKey_Enter) || ImGui::IsKeyDown(ImGuiKey_Escape) || ImGui::IsKeyDown(ImGuiKey_Space))
        return true;
    // The click that closed the menu is not a light gun's shot.
    for (int b = 0; b < ImGuiMouseButton_COUNT; ++b)
        if (ImGui::IsMouseDown(b)) return true;
    for (int p = 0; p < gp::count(); ++p)
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b)
            if (gp::button_idx(p, b)) return true;
    return false;
}

void console_ui::render_state_slots(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav, float left, float top,
                                    float right, float bottom) {
    const ImVec2 a{left, top}, b{right, bottom};
    const char *core_key = AppSettings::sys_to_core_key(app.which);
    if (!core_key || !app.fsys) return;
    app.load_state_slot_previews();
    const int current = app.settings.get_state_slot(core_key);
    const ImU32 accent = scaled(family_color(family ? family->id.value : std::string_view{}), 1.0f);
    // Two rows of five, each a slot's screenshot over its number and time.
    constexpr int columns = 5, rows = 2;
    if (nav.left) slots_focus = (slots_focus + 9) % 10;
    if (nav.right) slots_focus = (slots_focus + 1) % 10;
    if (nav.up || nav.down) slots_focus = (slots_focus + columns) % 10;
    slots_focus = std::clamp(slots_focus, 0, 9);
    const float gap = 14 * s, cell_w = (b.x - a.x - gap * (columns - 1)) / columns;
    const float text_h = 52 * s, cell_h = std::min((b.y - a.y - gap * (rows - 1)) / rows, cell_w * 0.75f + text_h);
    const float image_h = cell_h - text_h;
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = left_click();
    bool chosen = nav.accept;
    for (int slot = 0; slot < 10; ++slot) {
        const ImVec2 ca{a.x + (slot % columns) * (cell_w + gap), a.y + (slot / columns) * (cell_h + gap)};
        const ImVec2 cb{ca.x + cell_w, ca.y + cell_h};
        const bool over = mouse_here && mouse.x >= ca.x && mouse.x < cb.x && mouse.y >= ca.y && mouse.y < cb.y;
        if (over && mouse_moved) slots_focus = slot;
        if (over && click) {
            slots_focus = slot;
            chosen = true;
        }
        const bool focused = slot == slots_focus;
        dl->AddRectFilled(ca, cb, focused ? COL_PANEL_FOCUS : COL_PANEL, 8 * s);
        if (focused) dl->AddRect(ca, cb, accent, 8 * s, 0, 3 * s);
        const auto &preview = app.save_manager_slot_cache[static_cast<size_t>(slot)];
        // The screenshot, its shape kept, in the cell's top.
        const ImVec2 ia{ca.x + 8 * s, ca.y + 8 * s}, ib{cb.x - 8 * s, ca.y + image_h};
        if (preview.thumb && preview.thumb->is_good && preview.thumb->width && preview.thumb->height) {
            const float fit = std::min((ib.x - ia.x) / preview.thumb->width, (ib.y - ia.y) / preview.thumb->height);
            const float w = preview.thumb->width * fit, h = preview.thumb->height * fit;
            const ImVec2 pa{ia.x + (ib.x - ia.x - w) * 0.5f, ia.y + (ib.y - ia.y - h) * 0.5f};
            dl->AddImage(preview.thumb->for_image(false), pa, {pa.x + w, pa.y + h});
        } else {
            dl->AddRectFilled(ia, ib, rgba(10, 11, 14), 6 * s);
        }
        const std::string label = "Slot " + std::to_string(slot) + (slot == current ? "  (in use)" : "");
        text_fit(dl, 18 * s, {ca.x + 10 * s, cb.y - text_h + 4 * s}, focused ? COL_TEXT : COL_DIM, label, cell_w - 20 * s);
        // The time it was saved, as "2026-12-08 19:42".
        std::string when = preview.populated ? preview.timestamp : std::string("Empty");
        if (preview.populated) {
            std::replace(when.begin(), when.end(), 'T', ' ');
            if (when.size() > 16) when.resize(16);
            if (when.empty()) when = "Saved";
        }
        text_fit(dl, 15 * s, {ca.x + 10 * s, cb.y - text_h + 26 * s}, COL_DIM, when, cell_w - 20 * s);
    }
    if (chosen) {
        app.settings.set_state_slot(core_key, slots_focus);
        show_toast("Slot " + std::to_string(slots_focus));
        menu_page = 0;
    } else if (nav.alt) {
        if (!app.save_manager_slot_cache[static_cast<size_t>(slots_focus)].populated) {
            show_toast("Slot " + std::to_string(slots_focus) + " is empty");
            return;
        }
        app.settings.set_state_slot(core_key, slots_focus);
        {
            EmuThread::Guard guard(app.emu_thread);
            app.fsys->load_state_from_slot(slots_focus);
        }
        show_toast("Loaded");
        menu_page = 0;
    }
}

void console_ui::render_menu(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav) {
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const char *core_key = AppSettings::sys_to_core_key(app.which);
    const int slot = core_key ? app.settings.get_state_slot(core_key) : 0;
    const ImVec4 accent = family_color(family ? family->id.value : std::string_view{});
    dl->AddRectFilled(vp->Pos, {vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y}, rgba(0, 0, 0, 150));
    settings_live = true; // the running machine's options

    const float panel_w = (menu_page ? 780 : 500) * s;
    const ImVec2 a = vp->Pos, b{vp->Pos.x + std::min(panel_w, vp->Size.x), vp->Pos.y + vp->Size.y};
    dl->AddRectFilled(a, b, rgba(14, 16, 20, 245));
    const std::string game = app.fsys ? app.fsys->display_name() : std::string();
    std::string system = family ? std::string(family->label) : std::string();
    // The button mapping pages: what they map, under their title.
    if (menu_page == 5) system = "All systems";
    if (const device_type_description *type = menu_page == 6 ? get_hardware_catalog().find_device_type({mapping_type_id}) : nullptr)
        system = std::string(type->label);
    text_fit(dl, 28 * s, {a.x + 32 * s, a.y + 28 * s}, COL_TEXT,
             menu_page == 9 ? "Patches"
             : menu_page == 8 ? "Save slots"
             : menu_page == 7 ? get_audio_ui_strings().page_title
             : menu_page >= 5 ? "Button mapping" : menu_page == 4 ? "Hotkeys" : menu_page == 3 ? "Controllers"
             : menu_page == 2 ? "Other settings" : game,
             b.x - a.x - 64 * s);
    text(dl, 17 * s, {a.x + 32 * s, a.y + 66 * s}, scaled(accent, 1.0f), system.c_str());

    const float hint_y = b.y - 46 * s;
    float hx = a.x + 32 * s;
    // A hint: its key when the keyboard was used last, and a button for the mouse.
    const auto hint = [&](const char *button, const char *what) {
        const char *key = hint_key(button);
        const ImVec2 ha{hx - 10 * s, hint_y - 7 * s}, hb{hx + button_mark_width(s, key) + 18 * s + text_size(18 * s, what).x, hint_y + 31 * s};
        const ImVec2 m = ImGui::GetIO().MousePos;
        const bool over = mouse_here && m.x >= ha.x && m.x < hb.x && m.y >= ha.y && m.y < hb.y;
        if (over) dl->AddRectFilled(ha, hb, COL_PANEL_FOCUS, 8 * s);
        if (over && left_click()) press_hint(button);
        hx += draw_button_mark(dl, {hx, hint_y}, s, key) + 8 * s;
        text(dl, 18 * s, {hx, hint_y + 2 * s}, over ? COL_TEXT : COL_DIM, what);
        hx += text_size(18 * s, what).x + 24 * s;
    };

    if (menu_page == 8) {
        if (nav.back) {
            menu_page = 0;
            return;
        }
        render_state_slots(app, dl, s, nav, a.x + 32 * s, a.y + 110 * s, b.x - 32 * s, hint_y - 16 * s);
        hint("A", "Use this slot");
        hint("X", "Load");
        hint("B", "Back");
        return;
    }
    if (menu_page) {
        if (nav.back) {
            menu_page = menu_page == 9 ? 0 : menu_page == 7 ? audio_back : menu_page >= 5 ? 3 : menu_page == 4 ? 2 : menu_page == 3 ? controllers_back : menu_page == 2 ? 1 : 0;
            settings_focus = 0;
            list_scroll = 0;
            return;
        }
        const settings_page page = menu_page == 9 ? settings_page::xbox_patches
                                 : menu_page == 7 ? settings_page::audio
                                 : menu_page == 6 ? settings_page::mapping_type
                                 : menu_page == 5 ? settings_page::mapping_all
                                 : menu_page == 4 ? settings_page::hotkeys
                                 : menu_page == 3 ? settings_page::controllers
                                 : menu_page == 2 ? settings_page::other : settings_page::system;
        render_settings(app, dl, s, nav, page, a.x, a.y + 100 * s, b.x, hint_y - 16 * s);
        if (waits != wait_for::nothing) return; // the wait's help says what answers it
        hint("A", "Change");
        if (page == settings_page::hotkeys) {
            hint("Y", "Default");
            hint("X", "None");
        } else if (page == settings_page::mapping_all || page == settings_page::mapping_type) {
            hint("Y", "Clear");
        } else if (page != settings_page::controllers && page != settings_page::xbox_patches) {
            hint("Y", "Quick menu");
        }
        hint("B", "Back");
        return;
    }

    // header: a section's title (empty: a divider), which the focus passes over.
    enum menu_action { resume, save_state, load_state, view_slots, header, quick_option, present_option, rumble, fullscreen, full_gui, keep_running, game_scale, frame_limit, gpu_timing, picture_shape, tiny_targets, render_scale, scaling, stats, stats_numbers, stats_graph, stats_average, hard_disk, music_folder, audio, controllers, settings, save_report, patches, game_select, quit };
    const std::string game_id = app.fsys ? app.fsys->game_settings_id() : std::string();
    // The render scale, this game's own (Default: every game's) or every game's: Auto (Performance, Quality), or a
    // fixed multiple of the resolution, here up to 4x (xbox_catalog.cpp's values; 99 Auto (Quality), 109 1.5x and
    // 110 1.67x, the Deck's screen for 16:9 and 4:3).
    const std::string every_game;
    const auto step_scale = [&](bool game, int step) {
        static constexpr int steps[] = {-1, 0, 99, 1, 109, 110, 2, 3, 4};
        const int first = game ? 0 : 1, count = int(std::size(steps)) - first;
        const std::string &id = game ? game_id : every_game;
        const int chosen = xbox_render_scale_setting(app.settings, id);
        int at = 0;
        for (int n = 0; n < count; ++n)
            if (steps[first + n] == chosen) at = n;
        set_xbox_render_scale_setting(app.settings, id, steps[first + (at + count + step) % count]);
    };
    char save[48], load[48];
    std::snprintf(save, sizeof(save), "Save state  ‹ slot %d ›", slot);
    std::snprintf(load, sizeof(load), "Load state  ‹ slot %d ›", slot);
    struct menu_item { menu_action action; std::string label; std::string key{}; };
    std::vector<menu_item> items{{resume, "Resume"}};
    if (app.fsys->sys && app.fsys->sys->has.save_state) { // an Xbox has none: its disk would have to go with them
        items.push_back({save_state, save});
        items.push_back({load_state, load});
        items.push_back({view_slots, "View slots"});
    }
    // The quick menu's options: fullscreen and the full GUI, always here, then the running machine's own (Y on
    // one in the settings puts it here), changed here as in the settings.
    items.push_back({header, "Quick options"});
    items.push_back({fullscreen, "Fullscreen"});
    items.push_back({full_gui, "Full GUI"});
    items.push_back({stats, "Performance overlay"});
    if (perf_overlay_shown(app)) { // what it shows, asked only while it is on
        items.push_back({stats_numbers, "Performance numbers"});
        items.push_back({stats_graph, "Frame-time graph"});
        items.push_back({stats_average, "Frame rate average"});
    }
    items.push_back({keep_running, "Keep running with menus open"});
    std::vector<jsm_core_option> *live_options = app.fsys->sys ? &app.fsys->sys->options : nullptr;
    for (const std::string &key : quick_options(app)) {
        const jsm_core_option *opt = find_option(live_options, key);
        if (!opt || !listed_option(*opt, true) || !option_available(app, *opt) ||
            !xbox_audio_option_visible(opt->key, app.settings, core_key))
            continue;
        items.push_back({quick_option, opt->label, key});
    }
    // The running machine's picture options (the Dreamcast's perceptual color, which the desktop has beside the
    // picture), without the system's name, and a Steam Deck's rumble.
    // The system's name: the label's first words while each is a word of it ("Dreamcast" of "Sega Dreamcast").
    const std::string system_name = family ? " " + std::string(family->label) + " " : std::string();
    const auto system_word = [&](std::string_view word) {
        for (size_t at = system_name.find(' '); at + 1 < system_name.size(); at = system_name.find(' ', at + 1)) {
            const size_t end = system_name.find(' ', at + 1);
            const std::string_view w = std::string_view(system_name).substr(at + 1, end - at - 1);
            if (w.size() == word.size() &&
                std::equal(w.begin(), w.end(), word.begin(), [](char a, char b) { return std::tolower(a) == std::tolower(b); }))
                return true;
        }
        return false;
    };
    for (const full_system::present_widget &pw : app.fsys->present_widgets) {
        std::string label = pw.widget.kind == JSMD_radiogroup ? pw.widget.radiogroup.title : pw.widget.checkbox.text;
        for (size_t space = label.find(' '); space != std::string::npos && system_word(std::string_view(label).substr(0, space));
             space = label.find(' '))
            label.erase(0, space + 1);
        if (!label.empty()) label[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(label[0])));
        items.push_back({present_option, label, pw.ini_key});
    }
    if (gp::deck_rumble_available()) items.push_back({rumble, "Rumble"});
    const auto quick_row = [](const menu_item &item) { return settings_row{settings_row::option, item.label, item.key}; };
    const auto find_present = [&](const std::string &key) -> full_system::present_widget * {
        for (full_system::present_widget &pw : app.fsys->present_widgets)
            if (key == pw.ini_key) return &pw;
        return nullptr;
    };
    // A picture option's next (or previous) value, kept as the desktop keeps it.
    const auto step_present = [&](const std::string &key, int step) {
        full_system::present_widget *pw = find_present(key);
        if (!pw) return;
        u32 value = 0;
        if (pw->widget.kind == JSMD_radiogroup) {
            debugger_widget_radiogroup &group = pw->widget.radiogroup;
            const int n = static_cast<int>(group.buttons.size());
            if (!n) return;
            int at = 0;
            for (int i = 0; i < n; ++i)
                if (group.buttons[i].checkbox.value == group.value) at = i;
            value = group.value = group.buttons[(at + n + step) % n].checkbox.value;
        } else {
            value = pw->widget.checkbox.value = pw->widget.checkbox.value ? 0 : 1;
        }
        if (core_key) app.settings.set_core_option(core_key, pw->ini_key, static_cast<i32>(value));
    };
    const auto present_value = [&](const std::string &key) -> std::string {
        const full_system::present_widget *pw = find_present(key);
        if (!pw) return {};
        if (pw->widget.kind != JSMD_radiogroup) return pw->widget.checkbox.value ? "On" : "Off";
        for (const debugger_widget &button : pw->widget.radiogroup.buttons)
            if (button.checkbox.value == pw->widget.radiogroup.value) return button.checkbox.text;
        return {};
    };
    // This game's own settings, then every game's.
    const bool xbox = app.which == jsm::systems::XBOX, game_scale_row = xbox && !game_id.empty();
    if (game_scale_row) {
        items.push_back({header, "This game"});
        items.push_back({game_scale, "Resolution"});
        items.push_back({frame_limit, "Frame limit"});
        items.push_back({picture_shape, "Picture shape"});
        items.push_back({tiny_targets, "Tiny blur targets"});
        items.push_back({patches, "Patches…"});
    }
    // A 360 game's; the limit where one holds it, or was chosen for it.
    if (app.which == jsm::systems::XBOX360 && !game_id.empty()) {
        items.push_back({header, "This game"});
        if (x360_game_never_flips(app.fsys) || xbox_frame_limit_setting(app.settings, app.which, game_id)) items.push_back({frame_limit, "Frame limit"});
        items.push_back({gpu_timing, "GPU timing"});
    }
    if (xbox) {
        items.push_back({header, "All games"});
        items.push_back({render_scale, "Resolution"});
        items.push_back({scaling, "Scaling"});
        if (app.can_change_xbox_disk()) items.push_back({hard_disk, "Change hard disk…"});
        if (active) items.push_back({music_folder, "Put in a music folder as an audio CD…"});
    }
    items.push_back({header, ""});
    items.push_back({audio, get_audio_ui_strings().page_title});
    items.push_back({controllers, "Controllers"});
    items.push_back({settings, "Settings"});
    items.push_back({save_report, "Make a bug report"});
    // A game picked here goes back to the list. One another program started ends Emusyne with it, as that program waits
    // for, or goes to the list too.
    items.push_back({game_select, "Exit to game select"});
    if (quit_with_game) items.push_back({quit, "Quit " EMUSYNE_PRODUCT_NAME});
    const int count = static_cast<int>(items.size());
    menu_focus = std::clamp(menu_focus, 0, count - 1);
    while (items[menu_focus].action == header) menu_focus = (menu_focus + 1) % count;
    if (nav.up) do menu_focus = (menu_focus + count - 1) % count; while (items[menu_focus].action == header);
    if (nav.down) do menu_focus = (menu_focus + 1) % count; while (items[menu_focus].action == header);
    // An item's value a step on or back: left and right, A on the items with values, and a right click.
    const auto step_item = [&](const menu_item &item, int step) {
        const menu_action action = item.action;
        if ((action == save_state || action == load_state) && core_key)
            app.settings.set_state_slot(core_key, (slot + (step > 0 ? 1 : 9)) % 10);
        else if (action == stats) app.settings.set<setting::perf_overlay_shown>(!perf_overlay_shown(app));
        else if (action == stats_numbers) app.settings.set<setting::perf_numbers>((perf_numbers(app) + 4 + step) % 4);
        else if (action == stats_graph) app.settings.set<setting::perf_graph>((perf_graph(app) + 4 + step) % 4);
        else if (action == stats_average) app.settings.set<setting::perf_average>((perf_average(app) + 4 + step) % 4);
        else if (action == game_scale || action == render_scale) step_scale(action == game_scale, step);
        else if (action == scaling) set_xbox_scaling_setting(app.settings, (xbox_scaling_setting(app.settings) + 3 + step) % 3);
        else if (action == frame_limit) set_xbox_frame_limit_setting(app.settings, app.which, game_id, (xbox_frame_limit_setting(app.settings, app.which, game_id) + 4 + step) % 4);
        else if (action == gpu_timing) set_x360_gpu_timing_setting(app.settings, game_id, (x360_gpu_timing_setting(app.settings, game_id) + 3 + step) % 3);
        else if (action == picture_shape) set_xbox_picture_shape_setting(app.settings, game_id, (xbox_picture_shape_setting(app.settings, game_id) + 3 + step) % 3);
        else if (action == tiny_targets) {
            // Global first, then the choices from Off on.
            constexpr int choices = 1 + xbox_tiny_targets_shrink;
            const int now = std::max(xbox_tiny_targets_setting(app.settings, game_id), 0), next = (now + choices + step) % choices;
            set_xbox_tiny_targets_setting(app.settings, game_id, next ? next : -1);
        }
        else if (action == quick_option) change_setting(app, quick_row(item), step, live_options, core_key);
        else if (action == present_option) step_present(item.key, step);
        else if (action == rumble) app.settings.set<setting::deck_rumble>(app.settings.get<setting::deck_rumble>() == 1 ? 0 : 1);
        else if (action == fullscreen) toggle_fullscreen(app);
        else if (action == keep_running)
            app.settings.set<setting::keep_running_with_menus>(!app.settings.get<setting::keep_running_with_menus>());
    };
    if (nav.left || nav.right) {
        if (items[menu_focus].action == full_gui) active ? full_gui_on(app) : set_full_gui(app, false);
        else step_item(items[menu_focus], nav.right ? 1 : -1);
    }

    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool click = left_click();
    bool chosen = nav.accept;
    const float rows_top = a.y + 110 * s;
    const float row_h = std::min(62 * s, (hint_y - 8 * s - rows_top) / static_cast<float>(count));
    const float row_gap = std::min(6 * s, row_h * 0.1f); // (many rows on a small screen: less between them, and smaller text)
    for (int i = 0; i < count; ++i) {
        const float top = rows_top + static_cast<float>(i) * row_h;
        const ImVec2 ra{a.x + 16 * s, top}, rb{b.x - 16 * s, top + row_h - row_gap};
        if (items[i].action == header) {
            // A section's title over a rule, or the rule alone.
            const float title = std::min(18 * s, row_h * 0.65f), rule_y = top + row_h - std::min(10 * s, row_h * 0.17f);
            dl->AddLine({ra.x + 22 * s, rule_y}, {rb.x - 18 * s, rule_y}, COL_DIM, 1.5f * s);
            if (!items[i].label.empty())
                text(dl, title, {ra.x + 22 * s, rule_y - title * 4 / 3}, scaled(accent, 1.0f), items[i].label.c_str());
            continue;
        }
        // The mouse over an item focuses it; a click chooses it, a right click steps its value back.
        const bool over = mouse_here && mouse.x >= ra.x && mouse.x < rb.x && mouse.y >= ra.y && mouse.y < rb.y;
        if (over && mouse_moved) menu_focus = i;
        if (over && click) {
            chosen = true;
            menu_focus = i;
        } else if (over && nav.step_back && items[i].action != full_gui) {
            menu_focus = i;
            step_item(items[i], -1);
        }
        const bool focused = i == menu_focus;
        if (focused) {
            dl->AddRectFilled(ra, rb, COL_PANEL_FOCUS, 8 * s);
            dl->AddRectFilled(ra, {ra.x + 5 * s, rb.y}, scaled(accent, 1.0f), 8 * s, ImDrawFlags_RoundCornersLeft);
        }
        std::string value;
        const menu_action action = items[i].action;
        if (action == stats) {
            value = perf_overlay_shown(app) ? "On" : "Off";
            // The hotkey that turns it on or off.
            if (const key_combination &key = app.settings.get(hotkey::perf_overlay); !key.is_none())
                value += " (" + key.display_name() + ")";
        } else if (action == stats_numbers) {
            static constexpr const char *levels[]{"Off", "FPS", "FPS and CPU", "Everything"};
            value = levels[perf_numbers(app)];
        } else if (action == stats_graph) {
            static constexpr const char *levels[]{"Off", "Displayed frames", "Displayed frames, lows",
                                                  "Produced frames, lows"};
            value = levels[perf_graph(app)];
        } else if (action == stats_average) {
            value = perf_average_names[perf_average(app)];
        }
        else if (action == scaling) {
            static constexpr const char *names[]{"Sharp bilinear", "Bilinear", "Nearest neighbour"};
            value = names[std::clamp(xbox_scaling_setting(app.settings), 0, 2)];
        }
        else if (action == frame_limit)
            value = xbox_frame_limit_name(xbox_frame_limit_setting(app.settings, app.which, game_id),
                                          app.fsys && app.fsys->output.display ? app.fsys->output.display->fps : 0.0,
                                          xbox_title_pictures_a_vblank(app.fsys));
        else if (action == gpu_timing) {
            static constexpr const char *names[]{"Every game's", "Simulated (instant)", "Your GPU"};
            value = names[x360_gpu_timing_setting(app.settings, game_id)];
        }
        else if (action == picture_shape) value = xbox_picture_shape_name(xbox_picture_shape_setting(app.settings, game_id));
        else if (action == tiny_targets) value = xbox_tiny_targets_name(app.settings, xbox_tiny_targets_setting(app.settings, game_id));
        else if (action == game_scale) value = xbox_render_scale_name(app.settings, game_id, xbox_render_scale_setting(app.settings, game_id));
        else if (action == render_scale) value = xbox_render_scale_name(app.settings, game_id, xbox_render_scale_setting(app.settings, every_game));
        else if (action == quick_option) value = setting_value(app, quick_row(items[i]), nullptr, live_options, core_key);
        else if (action == present_option) value = present_value(items[i].key);
        else if (action == rumble) value = app.settings.get<setting::deck_rumble>() == 1 ? "Simulated motors" : "Standard";
        else if (action == full_gui) value = active ? "Off" : "On";
        else if (action == fullscreen) value = app.fullscreen_mode ? "On" : "Off";
        else if (action == keep_running) value = app.settings.get<setting::keep_running_with_menus>() ? "On" : "Off";
        // The label at the left and the value at the right, smaller when the two do not fit the row, and cut
        // short beyond that: never over each other.
        if (!value.empty() && focused) value = "‹ " + value + " ›";
        const float left = ra.x + 22 * s, right = rb.x - 18 * s, room = right - left, gap = 18 * s;
        float size = std::min(24 * s, row_h * 0.88f);
        const float need = text_size(size, items[i].label.c_str()).x + (value.empty() ? 0.0f : gap + text_size(size, value.c_str()).x);
        if (need > room) size = std::max(std::min(18 * s, size), size * room / need);
        const float label_y = top + (row_h - row_gap - size) * 0.5f;
        const float value_w = value.empty() ? 0.0f : std::min(text_size(size, value.c_str()).x, room * 0.6f);
        const ImU32 color = focused ? COL_TEXT : COL_DIM;
        text_fit(dl, size, {left, label_y}, color, items[i].label, room - (value.empty() ? 0.0f : value_w + gap));
        if (!value.empty()) text_fit(dl, size, {right - value_w, label_y}, color, value, value_w);
    }
    hint("A", "Select");
    hint("B", "Resume");

    const menu_item &item = items[std::clamp(menu_focus, 0, count - 1)];
    const menu_action action = item.action;
    if (nav.back || (chosen && action == resume)) {
        menu_open = false;
        // Once the buttons are up, so the game does not see them. Alone, this interface's Resume is its Play.
        resume_pending = resume_on_close || active;
        return;
    }
    if (!chosen) return;
    switch (action) {
    case save_state: {
        EmuThread::Guard guard(app.emu_thread);
        app.fsys->save_state_to_slot(slot);
        app.invalidate_save_manager_cache();
        show_toast("Saved");
        break;
    }
    case load_state: {
        EmuThread::Guard guard(app.emu_thread);
        app.fsys->load_state_from_slot(slot);
        show_toast("Loaded");
        break;
    }
    case view_slots:
        menu_page = 8;
        slots_focus = slot;
        break;
    case stats: case stats_numbers: case stats_graph: case stats_average: step_item(item, 1); break;
    case game_scale: case render_scale: step_scale(action == game_scale, 1); break;
    case frame_limit: case gpu_timing: case picture_shape: case tiny_targets: step_item(item, 1); break;
    case scaling: set_xbox_scaling_setting(app.settings, (xbox_scaling_setting(app.settings) + 1) % 3); break;
    case quick_option: case present_option: case rumble: case fullscreen: case keep_running: step_item(item, 1); break;
    case full_gui: active ? full_gui_on(app) : set_full_gui(app, false); break;
    case hard_disk: app.open_xbox_disk_change(); break;
    case music_folder: {
        // The dashboard plays the CD, and copies it into a soundtrack.
        std::string folder;
        if (!ui_script_answer(folder)) {
            const char *picked = tinyfd_selectFolderDialog("A folder of songs (WAV, FLAC, MP3) as an audio CD", nullptr);
            folder = picked ? picked : "";
        }
        std::string message;
        if (!folder.empty()) {
            app.insert_music_folder(folder, message);
            show_toast(message);
        }
        break;
    }
    case audio:
        audio_back = 0;
        menu_page = 7;
        settings_focus = 0;
        list_scroll = 0;
        break;
    case controllers:
        controllers_back = 0;
        menu_page = 3;
        settings_focus = 0;
        list_scroll = 0;
        break;
    case patches:
        read_patches(app);
        menu_page = 9;
        settings_focus = 0;
        list_scroll = 0;
        break;
    case settings:
        menu_page = 1;
        settings_focus = 0;
        list_scroll = 0;
        break;
    case save_report: save_bug_report(app); break;
    case game_select:
        quit_with_game = false; // from here on a session as any other
        quit_game(app);
        break;
    case quit: quit_game(app); break;
    default: break;
    }
}

namespace {
// The overlay's one setting before it had three ([settings] perf_overlay): 0 totally disabled, 1 hidden, 2 the frame
// rate, 3 with the CPU's, 4 everything.
int old_perf_overlay(const imgui_emusyne_app &app) {
#if defined(__ANDROID__)
    constexpr int shown_first = 2; // the frame rate, on a phone with no keyboard to show it
#else
    constexpr int shown_first = 0;
#endif
    return std::clamp(app.settings.is_set(setting::perf_overlay) ? app.settings.get<setting::perf_overlay>() : shown_first, 0, 4);
}
} // namespace

bool console_ui::perf_overlay_shown(const imgui_emusyne_app &app) {
    return app.settings.is_set(setting::perf_overlay_shown) ? app.settings.get<setting::perf_overlay_shown>() : old_perf_overlay(app) >= 2;
}

int console_ui::perf_numbers(const imgui_emusyne_app &app) {
    const int old = old_perf_overlay(app);
    return std::clamp(app.settings.is_set(setting::perf_numbers) ? app.settings.get<setting::perf_numbers>() : old >= 2 ? old - 1 : 1, 0, 3);
}

int console_ui::perf_graph(const imgui_emusyne_app &app) {
    return std::clamp(app.settings.get<setting::perf_graph>(), 0, 3);
}

int console_ui::perf_average(const imgui_emusyne_app &app) {
    return std::clamp(app.settings.get<setting::perf_average>(), 0, 3);
}

double console_ui::perf_average_seconds(int choice) {
    static constexpr double seconds[]{1.0 / 15.0, 0.5, 1.0, 10.0};
    return seconds[std::clamp(choice, 0, 3)];
}

void console_ui::step_perf_overlay(imgui_emusyne_app &app) {
    app.settings.set<setting::perf_overlay_shown>(!perf_overlay_shown(app));
}

void console_ui::update_marks(imgui_emusyne_app &app, ImDrawList *dl, float s, double now) {
    if (!marks_tried) {
        marks_tried = true;
        if (const char *path = std::getenv("EMUSYNE_MARKS"); path && *path) {
            marks = std::fopen(path, "w");
            if (marks) std::fprintf(marks, "mark,edge,frame,unix_ns\n");
            else std::fprintf(stderr, "[marks] cannot open %s\n", path);
        }
    }
    if (!marks) return;
    const bool held = gp::mark_button_held();
    const bool pressed = (held && !mark_held) || ImGui::IsKeyPressed(ImGuiKey_F9, false);
    mark_held = held;
    if (pressed && app.fsys->sys) {
        mark_open = !mark_open;
        if (mark_open) ++mark_number;
        framevars fv{};
        app.fsys->sys->get_framevars(fv);
        timespec at{};
        clock_gettime(CLOCK_REALTIME, &at); // the clock the profile's samples are stamped with
        std::fprintf(marks, "%u,%s,%llu,%llu\n", mark_number, mark_open ? "start" : "end",
                     static_cast<unsigned long long>(fv.master_frame),
                     static_cast<unsigned long long>(at.tv_sec) * 1000000000ull + at.tv_nsec);
        std::fflush(marks);
        mark_note_until = now + 2.0;
    }
    if (!mark_open && now >= mark_note_until) return;
    char line[48];
    std::snprintf(line, sizeof(line), mark_open ? "Marking %u (R5 ends it)" : "Mark %u saved", mark_number);
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const ImVec2 size = text_size(18 * s, line);
    const ImVec2 at{vp->Pos.x + 40 * s, vp->Pos.y + 32 * s};
    dl->AddRectFilled({at.x - 16 * s, at.y - 10 * s}, {at.x + size.x + 16 * s, at.y + size.y + 10 * s},
                      rgba(14, 16, 20, 200), 10 * s);
    text(dl, 18 * s, at, COL_TEXT, line);
}

void console_ui::update_capture(imgui_emusyne_app &app, ImDrawList *dl, float s, double now) {
    auto &c = app.xbox_capture;
    if (c.finished_count != capture_seen) {
        capture_seen = c.finished_count;
        capture_note_until = now + 5.0;
    }
    if (!c.wanted && now >= capture_note_until) return;
    const std::string line = c.wanted ? "Capturing " + std::to_string(c.wanted) + (c.wanted == 1 ? " frame" : " frames") : c.message;
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const ImVec2 size = text_size(18 * s, line.c_str());
    const ImVec2 at{vp->Pos.x + 40 * s, vp->Pos.y + 88 * s};
    dl->AddRectFilled({at.x - 16 * s, at.y - 10 * s}, {at.x + size.x + 16 * s, at.y + size.y + 10 * s},
                      rgba(14, 16, 20, 200), 10 * s);
    text(dl, 18 * s, at, COL_TEXT, line.c_str());
}

float console_ui::menu_strip_height() const {
    return !menu_open && ImGui::GetTime() < strip_until ? 48 * std::max(0.5f, ImGui::GetMainViewport()->Size.y / DESIGN_HEIGHT) : 0.0f;
}

bool console_ui::menu_strip(imgui_emusyne_app &app, ImDrawList *dl, float s, double now) {
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const ImVec2 m = ImGui::GetIO().MousePos;
    const bool panel = app.show_bios_warning || app.show_load_error || app.start_question_open() ||
                       app.notice_panel_open();
    // Not while a light gun aims at the picture: its mouse reaches the top edge as it aims (the strip opens from the
    // edge off the picture: a border's, a letterbox's).
    const bool mouse_ok = ImGui::IsMousePosValid() && !app.guest_has_mouse() && !app.gun_over_picture() && !panel;
    const float h = 48 * s;
    const bool across = m.x >= vp->Pos.x && m.x < vp->Pos.x + vp->Size.x && m.y >= vp->Pos.y;
    const bool at_edge = mouse_ok && across && m.y < vp->Pos.y + std::max(2.0f, 6 * s);
    const bool over = mouse_ok && across && m.y < vp->Pos.y + h;
    if (!mouse_ok) strip_until = 0.0;
    else if (mouse_moved && (at_edge || (over && now < strip_until))) strip_until = now + 3.0;
    if (now >= strip_until) return false;
    // A window under the strip: the game's picture (a light gun's, a touch screen's) does not take its click.
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize({vp->Size.x, h});
    ImGui::Begin("##console_menu_strip", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav);
    ImGui::End();
    const ImVec2 a = vp->Pos, b{vp->Pos.x + vp->Size.x, vp->Pos.y + h};
    dl->AddRectFilled(a, b, over ? rgba(38, 43, 56, 240) : rgba(14, 16, 20, 225));
    dl->AddRectFilled({a.x, b.y - 1 * s}, b, rgba(255, 255, 255, 30));
    const char *line = "Click to open menu";
    const ImVec2 size = text_size(20 * s, line);
    const float icon = 18 * s, x = a.x + (vp->Size.x - size.x - icon - 12 * s) * 0.5f, y = a.y + (h - size.y) * 0.5f;
    // A menu's mark (three bars), then the words.
    for (int bar = 0; bar < 3; ++bar) {
        const float by = a.y + h * 0.5f + (static_cast<float>(bar) - 1.0f) * 6 * s;
        dl->AddRectFilled({x, by - 1 * s}, {x + icon, by + 1 * s}, over ? COL_TEXT : COL_DIM, 1 * s);
    }
    text(dl, 20 * s, {x + icon + 12 * s, y}, over ? COL_TEXT : COL_DIM, line);
    return over && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
}

void console_ui::render_paused_notice(imgui_emusyne_app &app) {
    full_system *fsys = app.fsys;
    if (!fsys || fsys->run_state != FSS_pause || menu_open || resume_pending || app.benchmark_mode) return;
    if (app.online()) return; // nothing pauses a game online, and a notice over it would cover the match
    if (app.show_bios_warning || app.show_load_error || app.start_question_open() || app.notice_panel_open() ||
        fsys->is_loading())
        return;
    if (!fsys->machine || !fsys->machine->devices || fsys->machine->devices->power_state() == SPS_off) return;
    if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) return; // a dialog says why
    std::string how;
    if (const key_combination &pause = app.settings.get(hotkey::pause); !pause.is_none()) how = pause.display_name() + ": play";
    if (!how.empty()) how += "      ";
    if (active) how += (gp::any() ? menu_buttons(app) : menu_keys(app)) + ": Emulator menu";
    else if (const key_combination &full = app.settings.get(hotkey::fullscreen); !full.is_none())
        how += full.display_name() + ": leave full screen";
    else how += "The menu bar, at the top: play or leave";

    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const float s = std::max(0.5f, vp->Size.y / DESIGN_HEIGHT);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    const char *title = "PAUSED";
    const ImVec2 title_size = text_size(40 * s, title), how_size = text_size(19 * s, how.c_str());
    const float w = std::max(title_size.x, how_size.x) + 64 * s, h = title_size.y + how_size.y + 52 * s;
    const ImVec2 a{vp->Pos.x + (vp->Size.x - w) * 0.5f, vp->Pos.y + (vp->Size.y - h) * 0.5f};
    dl->AddRectFilled(a, {a.x + w, a.y + h}, rgba(14, 16, 20, 225), 14 * s);
    text(dl, 40 * s, {a.x + (w - title_size.x) * 0.5f, a.y + 20 * s}, COL_TEXT, title);
    text(dl, 19 * s, {a.x + (w - how_size.x) * 0.5f, a.y + 32 * s + title_size.y}, COL_DIM, how.c_str());
}

void console_ui::render_in_game(imgui_emusyne_app &app) {
    if (!app.fsys) return;
    follow_page();
    gp::set_menu_chord(true);
    // A machine that starts (from this interface's lists, the desktop's recent list or a command line)
    // shows how to open the menu for its first seconds.
    if (app.fsys != hinted_machine) { hinted_machine = app.fsys; hint_until = ImGui::GetTime() + 5.0; }
    // The menu's: a full GUI's windows under it are shut out while it is open. Not while the full GUI's notice is up.
    mouse_here = !app.show_bios_warning && !app.start_question_open() && !app.notice_panel_open() && !full_gui_asked &&
                 !report_shown;
    // The running machine's console, not the one browsed last (a game started from the desktop's recent
    // list or a command line): the menu's quick options, settings and controllers are that console's only.
    if (const core_mode_description *mode = get_hardware_catalog().find_core_mode(app.which))
        if (const core_family_description *running = get_hardware_catalog().find_core_family_for_mode(mode->id))
            family = running;
    library_typing = letters_are_text = false;
    // A heavy system's game running (not paused, no menu over it): the scan waits.
    scan_hold = app.core_told_running && family && family_scan_pauses(family->id.value);
    if (scanner) scanner->set_paused(scan_hold);
    take_scans(app);
    nav_input nav = app.start_question_open() || app.notice_panel_open() || app.hotkey_state.combination_held() ? nav_input{} : read_nav();
    if (app.show_bios_warning) nav = {};
    // The full GUI's notice, asked on an earlier frame from the menu, answers the buttons over it.
    const bool asking_full_gui = full_gui_asked, showing_report = report_shown;
    const nav_input notice_nav = nav;
    if (asking_full_gui || showing_report) nav = {};
    follow_bug_report(app);
    read_wheel();
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const float s = std::max(0.5f, vp->Size.y / DESIGN_HEIGHT);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    const double now = ImGui::GetTime();

    if (resume_pending && !any_button_held()) {
        resume_pending = false;
        // A game that kept running (online) has nothing to play again: a play would only restart its sound.
        if (!app.fsys || app.fsys->run_state != FSS_play) app.do_play();
    }
    update_marks(app, dl, s, now);
    update_capture(app, dl, s, now);
    // L5 turns the performance overlay on or off, as its hotkey does (application.cpp).
    const u32 hotkey_pads = app.hotkey_pads(); // ("Controller hotkeys")
    const bool stats_held = gp::stats_button_held(hotkey_pads);
    if (stats_held && !stats_button_was) step_perf_overlay(app);
    stats_button_was = stats_held;
    // F1 unless the keys are the guest's (captured) or a text field's: its F1 is its own.
    const bool host_keys = !ImGui::GetIO().WantTextInput && !app.guest_has_keyboard();
    const bool asked = menu_asked;
    menu_asked = false;
    if (!menu_open && app.notice_panel_open()) return; // its panel answers the buttons; B or Not now closes it
    if (!menu_open) {
        // View + Menu or L4 + R4 held together, the Guide button, F1, the menu hotkey (Esc) or a click on the strip
        // at the top opens the menu.
        const bool strip_clicked = active && menu_strip(app, dl, s, now);
#if defined(__ANDROID__)
        // An Xbox game has no use for a phone's screen: a tap on it opens the menu.
        // Not with a light gun connected: a tap aims and shoots it.
        const bool tapped = active && !app.show_bios_warning && !app.show_load_error && !app.start_question_open() &&
                            !app.lightgun_connected() && ImGui::GetIO().MouseSource == ImGuiMouseSource_TouchScreen &&
                            left_click();
        if (tapped) app_trace::mark("a tap opens the menu");
#else
        const bool tapped = false;
#endif
        bool chord = false, guide = asked || strip_clicked || tapped || (host_keys && ImGui::IsKeyPressed(ImGuiKey_F1, false));
        for (int p = 0; p < gp::count(); ++p) {
            if (p >= 32 || !(hotkey_pads >> p & 1)) continue;
            chord |= gp::button_idx(p, SDL_GAMEPAD_BUTTON_BACK) && gp::button_idx(p, SDL_GAMEPAD_BUTTON_START);
            guide |= gp::button_pressed_idx(p, SDL_GAMEPAD_BUTTON_GUIDE);
        }
        if (app.hotkey_state.combination_held()) chord = false; // a hotkey of several buttons, perhaps these
        chord |= gp::rear_buttons_held(hotkey_pads);
        if (!chord) hold_since = -1.0;
        else if (hold_since < 0) hold_since = now;
        if (guide || (chord && now - hold_since >= 0.4)) {
            hold_since = -1.0;
            menu_open = true;
            menu_page = 0;
            menu_focus = 0;
            // Online the menu opens over the running game: a pause would drop it from its match.
            const bool pause = app.fsys->run_state == FSS_play && !app.menus_keep_running();
            resume_on_close = pause || resume_pending;
            resume_pending = false;
            if (pause) app.do_pause();
            nav = {}; // the press that opened it is not the menu's (Esc is its back)
        }
        if (!menu_open && now < hint_until) {
#if defined(__ANDROID__)
            const std::string keys = gp::any() ? menu_buttons(app) + " for the menu"
                                   : app.lightgun_connected() ? "Press Back for the menu"
                                                              : "Tap the screen or press Back for the menu";
#else
            const std::string keys = gp::any() ? menu_buttons(app) + " for the menu"
                                               : "Press " + menu_keys(app) + " for the menu";
#endif
            const char *line = keys.c_str();
            const ImVec2 size = text_size(18 * s, line);
            const ImVec2 at{vp->Pos.x + vp->Size.x - size.x - 40 * s, vp->Pos.y + vp->Size.y - size.y - 32 * s};
            dl->AddRectFilled({at.x - 16 * s, at.y - 10 * s}, {at.x + size.x + 16 * s, at.y + size.y + 10 * s},
                              rgba(14, 16, 20, 200), 10 * s);
            text(dl, 18 * s, at, COL_TEXT, line);
        }
        // A notice over the game (notify), below the performance overlay.
        if (!menu_open && now < toast_until && !toast.empty()) {
            const ImVec2 size = text_size(20 * s, toast.c_str());
            const ImVec2 at{vp->Pos.x + vp->Size.x - size.x - 40 * s, vp->Pos.y + 96 * s};
            dl->AddRectFilled({at.x - 16 * s, at.y - 10 * s}, {at.x + size.x + 16 * s, at.y + size.y + 10 * s},
                              rgba(14, 16, 20, 220), 10 * s);
            text(dl, 20 * s, at, COL_TEXT, toast.c_str());
        }
        if (!menu_open) return;
    }
    if (!active) {
        // The full GUI's windows under the menu: neither the mouse nor the keys reach them while it is open.
        ImGui::SetNextWindowPos(vp->Pos);
        ImGui::SetNextWindowSize(vp->Size);
        ImGui::SetNextWindowFocus();
        ImGui::Begin("##console_menu", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav);
        ImGui::End();
    }
    render_menu(app, dl, s, nav);
    if (asking_full_gui) render_full_gui_notice(app, notice_nav);
    else if (showing_report) render_bug_report_panel(app, notice_nav);
    if (now < toast_until) {
        const ImVec2 size = text_size(20 * s, toast.c_str());
        text(dl, 20 * s, {vp->Pos.x + vp->Size.x - size.x - 40 * s, vp->Pos.y + 32 * s}, COL_TEXT, toast.c_str());
    }
}

void console_ui::read_patches(imgui_emusyne_app &app) {
    patch_lines.clear();
    patch_title.clear();
    patch_why.clear();
#if EMUSYNE_HAS_CORE(xbox)
    const imgui_emusyne_app::xbox_patch_view view = app.xbox_patch_view_now();
    if (!view.ok) {
        patch_why = view.why;
        return;
    }
    patch_title = view.title_name;
    for (const xbox_patches::entry &entry : view.entries)
        patch_lines.push_back({entry.file, imgui_emusyne_app::xbox_patch_status_text(view, entry), entry.on, entry.widescreen});
#else
    (void)app;
    patch_why = "This build has no Xbox.";
#endif
}
