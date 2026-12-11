#include "app_settings.h"
#include "emusyne_build_config.h"
#include "bios_service.h"
#include "host_profile.h"

#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <algorithm>
#include <filesystem>
#include <system_error>
#include <iterator>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#include "helpers/physical_io.h"
#include "input_layers.h"

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static std::string machine_section(std::string_view mode_id)
{
    return "machine." + std::string(mode_id);
}

static std::string machine_profile_section(std::string_view mode_id,
                                           std::string_view profile_name)
{
    return machine_section(mode_id) + ".profile." + std::string(profile_name);
}

static std::string peripheral_section(std::string_view mode_id) {
    return "peripheral." + std::string(mode_id);
}

static std::string resource_section(std::string_view mode_id) {
    return "resources." + std::string(mode_id);
}

// The per-core option sections of the modes with the x87_note_publication option (the PCs').
static std::vector<std::string> x87_note_option_sections() {
    std::vector<std::string> sections;
    const hardware_catalog &catalog = get_hardware_catalog();
    for (const core_family_description *family : catalog.core_families())
        for (const core_mode_description &mode : family->modes)
            if (catalog.find_core_option(mode, {"x87_note_publication"}))
                sections.push_back("core_opts." + std::string(mode.id.value));
    return sections;
}

// mINI lower-cases every section name it stores, so a profile saved as "Default" comes back as
// "default". Comparing case-sensitively meant the built-in profile was never recognised in the
// stored list, and a second synthetic "Default" was added beside it -- the same profile listed
// twice, in two spellings.
static bool is_default_profile_name(std::string_view name) {
    static constexpr std::string_view builtin = "default";
    if (name.size() != builtin.size()) return false;
    for (size_t i = 0; i < name.size(); ++i)
        if (static_cast<char>(std::tolower(static_cast<unsigned char>(name[i]))) != builtin[i]) return false;
    return true;
}

static std::string peripheral_profile_section(std::string_view mode_id, std::string_view profile_name) {
    return peripheral_section(mode_id) + ".profile." + std::string(profile_name);
}

static std::string peripheral_game_selection_key(std::string_view game_id) {
    u64 hash = 1469598103934665603ULL;
    for (const unsigned char byte : std::string(game_id)) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    }
    char text[17]{};
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
    return text;
}

static void write_peripheral_profile(mINI::INIStructure &ini, const std::string &section,
    const peripheral_profile &profile) {
    ini.remove(section);
    for (const peripheral_profile_entry &entry : profile.entries)
        ini[section][entry.port_path] = entry.device_type_id.empty() ? "none" : entry.device_type_id;
}

static bool settings_configuration_fail(
        configuration_error &error, configuration_error_kind kind,
        std::string_view field_id, std::string_view message)
{
    error.kind = kind;
    error.field_id = field_id;
    error.message = message;
    return false;
}

static bool read_machine_request(
        const mINI::INIStructure &ini, const core_family_description &family,
        const core_mode_description &mode, const std::string &section,
        machine_construction_request &request, configuration_error &error)
{
    std::vector<configuration_assignment> assignments;
    if (ini.has(section)) {
        auto values = ini.get(section);
        if (values.has("schema_version")) {
            try {
                if (static_cast<u32>(std::stoul(values.get("schema_version")))
                    != mode.config_schema_version)
                    return settings_configuration_fail(
                            error, CFE_schema_mismatch, mode.id.value,
                            "saved machine configuration schema does not match this mode");
            } catch (...) {
                return settings_configuration_fail(
                        error, CFE_invalid_value, "schema_version",
                        "saved machine configuration schema is invalid");
            }
        }
        for (const config_field_description &field : mode.configuration) {
            std::string field_id(field.id.value);
            if (!values.has(field_id)) continue;
            configuration_assignment assignment;
            if (!make_configuration_assignment(
                        mode, field.id, values.get(field_id),
                        assignment, error))
                return false;
            assignments.push_back(std::move(assignment));
        }
    }
    return make_machine_construction_request(
            get_hardware_catalog(), family.id, mode.id,
            assignments, request, error);
}

static void write_machine_request(
        mINI::INIStructure &ini, const std::string &section,
        const machine_construction_request &request)
{
    ini.remove(section);
    auto &values = ini[section];
    values["schema_version"] =
            std::to_string(request.configuration.schema_version);
    values["config_hash"] = std::to_string(request.configuration.hash);
    values["construction_hash"] = std::to_string(request.hash);
    for (const resolved_configuration_entry &entry
            : request.configuration.entries)
        values[entry.field_id] = configuration_value_text(entry.value);
}

// Each product keeps its own settings, named by its id (cmake/EmusyneProduct.cmake).
static const std::string product_dir = EMUSYNE_PRODUCT_ID;
static const std::string product_ini = EMUSYNE_PRODUCT_ID ".ini";
// A Flatpak's, the same for every product (installed_ini_path).
static const std::string flatpak_dir = "emusyne";
static const std::string flatpak_ini = "emusyne.ini";

std::string AppSettings::installed_ini_path() const
{
#if defined(_WIN32)
    const char* appdata = getenv("APPDATA");
    std::string base = appdata ? appdata : ".";
    return base + "\\" + product_dir + "\\" + product_ini;
#elif defined(__APPLE__)
    const char* home = getenv("HOME");
    std::string base = home ? home : ".";
    return base + "/Library/Application Support/" + product_dir + "/" + product_ini;
#else
    // XDG Base Directory spec. A Flatpak's settings are its app's, one folder whatever product it was built
    // as: the app keeps its ID when the cores it carries change, and its users keep their settings.
    const std::string &dir = host().flatpak ? flatpak_dir : product_dir;
    const std::string &ini = host().flatpak ? flatpak_ini : product_ini;
    const char* xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0]) return std::string(xdg) + "/" + dir + "/" + ini;
    const char* home = getenv("HOME");
    std::string base = home ? home : ".";
    return base + "/.config/" + dir + "/" + ini;
#endif
}

// The folder the program is in: an app bundle's folder on a Mac; empty where there is none to speak of.
static std::filesystem::path program_folder()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path exe;
#if defined(_WIN32)
    wchar_t buffer[32768];
    const DWORD n = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    if (n && n < std::size(buffer)) exe = fs::path(std::wstring(buffer, n));
#elif defined(__APPLE__)
    char buffer[4096];
    uint32_t size = sizeof(buffer);
    if (_NSGetExecutablePath(buffer, &size) == 0) exe = fs::canonical(buffer, ec);
#elif defined(__ANDROID__)
    return {};
#else
    exe = fs::read_symlink("/proc/self/exe", ec);
#endif
    if (exe.empty() || ec) return {};
    fs::path folder = exe.parent_path();
#if defined(__APPLE__)
    // Emusyne.app/Contents/MacOS/emusyne-gui: the folder the bundle is in.
    if (folder.filename() == "MacOS" && folder.parent_path().filename() == "Contents" &&
        folder.parent_path().parent_path().extension() == ".app")
        folder = folder.parent_path().parent_path().parent_path();
#endif
    return folder;
}

std::string AppSettings::portable_ini_path() const
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path program = program_folder();
    const fs::path beside = program.empty() ? fs::path() : program / product_ini;
    const fs::path cwd = fs::current_path(ec);
    const fs::path earlier = ec ? fs::path(product_ini) : cwd / product_ini;
    if (beside.empty()) return earlier.string();
    if (!fs::exists(beside, ec) && fs::exists(earlier, ec)) return earlier.string();
    return beside.string();
}

void AppSettings::set_profile_mode(ProfileMode m) { m_mode = m; }

std::string AppSettings::portable_saves_dir() const
{
    return (std::filesystem::path(portable_ini_path()).parent_path() / "saves").string();
}

bool AppSettings::move_profile(ProfileMode to, bool copy_saves, std::string &error)
{
    namespace fs = std::filesystem;
    if (to == m_mode) return true;
    std::error_code ec;
    const fs::path from_ini = ini_path();
    const std::string from_saves = saves_dir_in_use();
    const ProfileMode from = m_mode;
    set_profile_mode(to);
    const fs::path to_ini = ini_path();
    fs::create_directories(to_ini.parent_path(), ec);
    if (ec) {
        error = "cannot make " + to_ini.parent_path().string() + ": " + ec.message();
        set_profile_mode(from);
        return false;
    }
    // The saves: copied to the new place's folder (portable: beside the ini; installed: the default one), or
    // left where they are, the ini naming that folder.
    if (copy_saves) {
        const std::string to_saves = to == ProfileMode::Portable ? portable_saves_dir() : default_saves_dir();
        if (fs::is_directory(from_saves, ec) && fs::path(from_saves) != fs::path(to_saves)) {
            fs::create_directories(to_saves, ec);
            fs::copy(from_saves, to_saves, fs::copy_options::recursive | fs::copy_options::skip_existing, ec);
            if (ec) {
                error = "the saves could not all be copied: " + ec.message();
                set_profile_mode(from);
                return false;
            }
        }
        if (to == ProfileMode::Portable) m_ini["settings"]["saves_dir"] = stored_path(to_saves);
        else if (m_ini.has("settings")) m_ini["settings"].remove("saves_dir");
    } else {
        m_ini["settings"]["saves_dir"] = stored_path(from_saves);
    }
    save();
    if (!fs::exists(to_ini, ec)) {
        error = "cannot write " + to_ini.string();
        set_profile_mode(from);
        return false;
    }
    if (from == ProfileMode::Portable) fs::rename(from_ini, fs::path(from_ini.string() + ".was-portable"), ec);
    return true;
}

std::string AppSettings::ini_path() const
{
    return m_mode == ProfileMode::Portable ? portable_ini_path() : installed_ini_path();
}

std::string AppSettings::section_for(jsm::systems sys)
{
    const char* cli = sys_to_cli(sys);
    if (!cli || cli[0] == '\0') return "";
    return std::string("system.") + cli;
}

// ---------------------------------------------------------------------------
// Catalog identity helpers
// ---------------------------------------------------------------------------

const char* AppSettings::sys_to_cli(jsm::systems sys)
{
    if (const core_mode_description *mode = get_hardware_catalog().find_core_mode(sys)) return mode->id.value.data();
    return "";
}

const char* AppSettings::sys_to_label(jsm::systems sys)
{
    if (const core_mode_description *mode =
                get_hardware_catalog().find_core_mode(sys))
        return mode->label.data();
    return "Unavailable";
}


std::string AppSettings::default_saves_dir()
{
#if defined(_WIN32)
    const char* home = getenv("USERPROFILE");
#else
    const char* home = getenv("HOME");
#endif
    if (!home || !home[0]) home = ".";
    return std::string(home) + "/Documents/saves";
}

std::string AppSettings::ini_folder_path() const
{
    // Windows' paths separate with '\': std::filesystem takes either separator there.
    const std::filesystem::path folder = std::filesystem::path(ini_path()).parent_path();
    return folder.empty() ? std::string(".") : folder.string();
}

std::optional<jsm::systems> AppSettings::cli_to_sys(const std::string &cli) {
    for (const core_family_description *family : get_hardware_catalog().core_families())
        for (const core_mode_description &mode : family->modes)
            if (mode.id.value == cli) return mode.system;
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// load / save
// ---------------------------------------------------------------------------

static bool is_valid_rom_path(const char* path)
{
    if (!path || path[0] != '/') return false;  // must be absolute
    size_t len = strlen(path);
    if (len < 4) return false;                  // too short to be real
    if (strchr(path, '\n') || strchr(path, '\r')) return false;
    return true;
}

// The most each used and favorite list keeps (the oldest entry goes first): the systems many times over,
// and the games of a large library.
constexpr size_t used_systems_limit = 64;
constexpr size_t used_games_limit = 500;
constexpr size_t favorite_systems_limit = 64;
constexpr size_t favorite_games_limit = 1000;

// A used or favorite list: an entry a key (0, 1, ...), its family id or file the value (mINI lowercases
// keys, never values).
static void read_usage_list(mINI::INIStructure &ini, const char *section, size_t limit,
                            std::vector<std::string> &out)
{
    out.clear();
    if (!ini.has(section)) return;
    auto &entries = ini[section];
    for (size_t i = 0; i < limit; i++) {
        const std::string key = std::to_string(i);
        if (!entries.has(key)) continue;
        std::string value = entries.get(key);
        if (!value.empty()) out.push_back(std::move(value));
    }
}

static void write_usage_list(mINI::INIStructure &ini, const char *section, const std::vector<std::string> &list)
{
    if (list.empty()) {
        ini.remove(section);
        return;
    }
    ini[section].clear();
    for (size_t i = 0; i < list.size(); i++) ini[section][std::to_string(i)] = list[i];
}

// `value` first in `list`, once, the list cut to `limit`.
static void move_to_front(std::vector<std::string> &list, std::string value, size_t limit)
{
    list.erase(std::remove(list.begin(), list.end(), value), list.end());
    list.insert(list.begin(), std::move(value));
    if (list.size() > limit) list.resize(limit);
}

void AppSettings::load()
{
    ++m_input_revision;
    namespace fs = std::filesystem;
    const std::string path     = ini_path();
    const std::string tmp_path = path + ".tmp";
    std::error_code ec;

    // Recovery: a .tmp means a previous save() was either interrupted mid-write
    // or succeeded but couldn't delete the backup.
    if (fs::exists(tmp_path, ec) && !ec) {
        bool main_exists = fs::exists(path, ec) && !ec;
        if (!main_exists) {
            // Main file is missing — recover from backup
            fs::rename(tmp_path, path, ec);
        } else {
            // Both exist: write succeeded but backup delete failed.
            // Main is the good copy; just remove the stale backup.
            fs::remove(tmp_path, ec);
        }
    }

    recent_entries.clear();
    recent_machine_entries.clear();
    m_ini.clear();

    mINI::INIFile file(path);
    file.read(m_ini);

    const int recent_limit = get_recent_limit();

    // Parse recent entries out of m_ini
    if (m_ini.has("recent")) {
        auto& sec = m_ini["recent"];
        for (int i = 0; i < recent_limit; i++) {
            std::string key = std::to_string(i);
            if (!sec.has(key)) continue;
            const std::string val = sec.get(key);
            size_t colon = val.find(':');
            if (colon == std::string::npos) continue;
            std::string cli  = val.substr(0, colon);
            std::string path = val.substr(colon + 1);
            if (cli.empty() || !is_valid_rom_path(path.c_str())) continue;
            const std::optional<jsm::systems> sys = cli_to_sys(cli);
            if (!sys) continue;
            RecentEntry e;
            e.cli_name = cli;
            e.path     = path;
            e.system = *sys;
            recent_entries.push_back(e);
        }
    }
    if (m_ini.has("recent_machines")) {
        auto &section = m_ini["recent_machines"];
        for (int i = 0; i < recent_limit; i++) {
            const std::string key = std::to_string(i);
            if (!section.has(key)) continue;
            const std::string path = section.get(key);
            std::error_code error;
            if (!path.empty() && std::filesystem::is_regular_file(path, error) && !error)
                recent_machine_entries.push_back({.path = path});
        }
    }
    read_usage_list(m_ini, "used_systems", used_systems_limit, used_systems);
    read_usage_list(m_ini, "used_games", used_games_limit, used_games);
    read_usage_list(m_ini, "favorite_systems", favorite_systems_limit, favorite_systems);
    read_usage_list(m_ini, "favorite_games", favorite_games_limit, favorite_games);
    ++m_usage_stamp;

    ensure_defaults();
}

// A machine section saved under a mode may name a choice the mode has handed to another of its family
// (core_mode_description::moved_choices: a pc.lle 8086-486 is a PC (Early)). That section, or profile,
// becomes the other mode's, which keeps its own where it has one; with the active machine go copies of
// the mode's resource bindings, peripheral profiles and system settings. Returns whether any moved.
static bool move_saved_machine_sections(mINI::INIStructure &ini)
{
    const hardware_catalog &catalog = get_hardware_catalog();
    bool moved_any = false;
    for (const core_family_description *family : catalog.core_families())
        for (const core_mode_description &mode : family->modes) {
            if (mode.moved_choices.empty()) continue;
            const std::string active = machine_section(mode.id.value);
            std::vector<std::string> sections;
            for (const auto &section : ini)
                if (section.first == active || section.first.rfind(active + ".profile.", 0) == 0)
                    sections.push_back(section.first);
            for (const std::string &name : sections) {
                const auto values = ini.get(name);
                std::vector<saved_configuration_value> saved;
                for (const auto &[key, text] : values) saved.push_back({key, text});
                const core_mode_description &target = saved_configuration_mode(catalog, mode, saved);
                if (&target == &mode) continue;
                const std::string target_name = machine_section(target.id.value) + name.substr(active.size());
                machine_construction_request request;
                configuration_error error;
                if (ini.has(target_name) || !read_machine_request(ini, *family, target, name, request, error))
                    continue;
                write_machine_request(ini, target_name, request);
                ini.remove(name);
                moved_any = true;
                if (name != active) continue;
                std::vector<std::pair<std::string, std::string>> copies;
                for (const std::string &prefix : {resource_section(mode.id.value), peripheral_section(mode.id.value),
                                                  std::string("system.") + std::string(mode.id.value)})
                    for (const auto &section : ini)
                        if (section.first == prefix || section.first.rfind(prefix + ".", 0) == 0) {
                            const std::string tail = section.first.substr(prefix.size());
                            const std::string head = prefix.substr(0, prefix.size() - mode.id.value.size());
                            copies.emplace_back(section.first, head + std::string(target.id.value) + tail);
                        }
                for (const auto &[from, to] : copies)
                    if (!ini.has(to)) {
                        const auto copy = ini.get(from);
                        ini[to] = copy;
                    }
            }
        }
    return moved_any;
}

void AppSettings::ensure_defaults()
{
    bool wrote_defaults = move_saved_machine_sections(m_ini);

    // A deprecated core option's setting (xbox_audio_dsp) becomes its replacement's, once; the
    // replacement's own setting, where there is one, stands.
    std::vector<std::pair<std::string, std::string>> deprecated_settings;
    for (const auto &section : m_ini)
        if (section.first.rfind("core_opts.", 0) == 0)
            for (const auto &entry : section.second)
                if (!deprecated_core_option_replacement(entry.first).empty())
                    deprecated_settings.emplace_back(section.first, entry.first);
    for (const auto &[section, deprecated] : deprecated_settings) {
        std::string key = deprecated;
        i32 value = 0;
        try { value = std::stoi(m_ini[section][deprecated]); } catch (...) { value = -1; }
        const i32 old_value = value;
        core_option_replace_deprecated(key, value, true, "the settings");
        // "Spatial audio (5.1)" Automatic (2) leaves 5.1 surround sound at the platform's default.
        const bool keep_default = deprecated == "spatial_audio" && old_value != 0 && old_value != 1;
        if (value >= 0 && !keep_default && !m_ini[section].has(key)) m_ini[section][key] = std::to_string(value);
        m_ini[section].remove(deprecated);
        wrote_defaults = true;
    }

    // Native x87 precision is no setting any more: the PC keeps FP32 with wide sources.
    if (m_ini.has("compatibility") && m_ini["compatibility"].has("x87_native_precision")) {
        m_ini["compatibility"].remove("x87_native_precision");
        wrote_defaults = true;
    }
    if (!m_ini.has("compatibility") || !m_ini["compatibility"].has("x87_note_publication")) {
        m_ini["compatibility"]["x87_note_publication"] = "packed";
        wrote_defaults = true;
    }
    // The catalogue option makes recordings/benchmark bundles self-describing. Mirror the
    // global Compatibility choice into each PC machine's ordinary per-core option store so normal
    // launches and the custom Settings view cannot disagree.
    const std::string policy = m_ini["compatibility"].get("x87_note_publication");
    const std::string core_policy = policy == "none" ? "1" : "0";
    for (const std::string &pc_opts : x87_note_option_sections()) {
        if (!m_ini.has(pc_opts) || !m_ini[pc_opts].has("x87_note_publication") ||
            m_ini[pc_opts].get("x87_note_publication") != core_policy) {
            m_ini[pc_opts]["x87_note_publication"] = core_policy;
            wrote_defaults = true;
        }
    }

    // Global fast-forward speed
    if (!m_ini.has("settings") || !m_ini["settings"].has("ff_speed"))
        m_ini["settings"]["ff_speed"] = "800";

    // On-boot action (0 = Play Game)
    if (!m_ini.has("settings") || !m_ini["settings"].has("on_boot"))
        m_ini["settings"]["on_boot"] = "0";

    if (!m_ini.has("settings") || !m_ini["settings"].has("fullscreen"))
        m_ini["settings"]["fullscreen"] = "0";
    if (!m_ini.has("settings") || !m_ini["settings"].has("recent_limit"))
        m_ini["settings"]["recent_limit"] = "20";

    // Default hotkey bindings
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("fast_forward"))
        m_ini["hotkeys"]["fast_forward"] = Binding::default_fast_forward().to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("fullscreen"))
        m_ini["hotkeys"]["fullscreen"] = Binding::make_keyboard(ImGuiKey_F11).to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("save_state"))
        m_ini["hotkeys"]["save_state"] = Binding::make_keyboard(ImGuiKey_F5).to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("load_state"))
        m_ini["hotkeys"]["load_state"] = Binding::make_keyboard(ImGuiKey_F7).to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("prev_slot"))
        m_ini["hotkeys"]["prev_slot"] = Binding::make_keyboard(ImGuiKey_F6).to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("next_slot"))
        m_ini["hotkeys"]["next_slot"] = Binding::make_keyboard(ImGuiKey_F8).to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("screenshot"))
        m_ini["hotkeys"]["screenshot"] = Binding::make_keyboard(ImGuiKey_F12).to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("release_mouse_capture"))
        m_ini["hotkeys"]["release_mouse_capture"] = Binding::make_keyboard(ImGuiKey_ScrollLock).to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("begin_keyboard_capture"))
        m_ini["hotkeys"]["begin_keyboard_capture"] = Binding::make_keyboard(ImGuiKey_Enter).to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("toggle_input_capture")) {
        // The combined keyboard+mouse toggle owns the Back side button by default; the
        // mouse-only toggle exists unbound for users who want the split behaviour. One-time
        // migration: earlier builds seeded the mouse-only toggle with this same button.
        m_ini["hotkeys"]["toggle_input_capture"] = Binding::make_mouse_button(3).to_ini();
        m_ini["hotkeys"]["toggle_mouse_capture"] = Binding{}.to_ini();
    }
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("toggle_mouse_capture"))
        m_ini["hotkeys"]["toggle_mouse_capture"] = Binding{}.to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("pause"))
        m_ini["hotkeys"]["pause"] = Binding::make_keyboard(ImGuiKey_Space).to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("layout_cycle"))
        m_ini["hotkeys"]["layout_cycle"] = Binding{}.to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("layout_fav1"))
        m_ini["hotkeys"]["layout_fav1"] = Binding{}.to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("layout_fav2"))
        m_ini["hotkeys"]["layout_fav2"] = Binding{}.to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("recenter_head_tracking"))
        m_ini["hotkeys"]["recenter_head_tracking"] = Binding{}.to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("console_menu"))
        m_ini["hotkeys"]["console_menu"] = default_hotkey("console_menu").to_ini();
    if (!m_ini.has("hotkeys") || !m_ini["hotkeys"].has("perf_overlay"))
        m_ini["hotkeys"]["perf_overlay"] = default_hotkey("perf_overlay").to_ini();

    // Chassis hotkeys are stored per-core in [chassis.{core_key}] — no global defaults needed.

    for (const core_family_description *family : get_hardware_catalog().core_families()) {
        for (const core_mode_description &mode : family->modes) {
            if (!mode.firmware) continue;
            const std::string directory_id(mode.firmware->directory_id);
            const std::string section = "bios." + directory_id;
            if (!m_ini.has(section) || !m_ini[section].has("dir")) {
                m_ini[section]["dir"] = bios_default_dir(directory_id.c_str());
                wrote_defaults = true;
            }
        }
    }
    // Every catalog mode has one canonical active construction section. Configurable modes also
    // start with a reusable Default core profile; profile storage is mode-generic.
    {
        const hardware_catalog &catalog = get_hardware_catalog();
        for (const core_family_description *family
                : catalog.core_families()) {
            for (const core_mode_description &mode : family->modes) {
                configuration_error error;
                machine_construction_request request;
                const std::string active =
                        machine_section(mode.id.value);
                if (!m_ini.has(active)
                    && make_machine_construction_request(
                            catalog, family->id, mode.id, {},
                            request, error)) {
                    write_machine_request(m_ini, active, request);
                    wrote_defaults = true;
                }
                if (mode.in_development) {
                    const std::string mode_id(mode.id.value);
                    if (!m_ini.has("development_modes")
                        || !m_ini["development_modes"].has(mode_id)) {
                        m_ini["development_modes"][mode_id] = "0";
                        wrote_defaults = true;
                    }
                }
                for (const config_field_description &field : mode.configuration)
                    for (const config_choice_description &choice : field.choices) {
                        if (!choice.in_development) continue;
                        const std::string hardware_id = development_hardware_id(mode, field, choice);
                        if (!m_ini.has("development_hardware")
                            || !m_ini["development_hardware"].has(hardware_id)) {
                            m_ini["development_hardware"][hardware_id] = "0";
                            wrote_defaults = true;
                        }
                    }
                if (mode.configuration.empty()) continue;
                const std::string default_profile =
                        machine_profile_section(
                                mode.id.value, "Default");
                if (!m_ini.has(default_profile)
                    && read_machine_request(
                            m_ini, *family, mode, active,
                            request, error)) {
                    write_machine_request(
                            m_ini, default_profile, request);
                    wrote_defaults = true;
                }
            }
        }
    }

    if (wrote_defaults) save();
}

void AppSettings::save()
{
    namespace fs = std::filesystem;
    const std::string path     = ini_path();
    const std::string tmp_path = path + ".tmp";

    // m_ini is a complete in-memory mirror of the ini (load() does file.read(m_ini) over the whole file),
    // so it is the source of truth -- write it directly. Do NOT re-read the old file and overlay m_ini on
    // top: that merge is additive-only, so a key removed in memory (e.g. a cleared input binding) is absent
    // from the overlay and the stale on-disk value survives -- clears/rebinds would never persist.
    mINI::INIFile file(path);
    mINI::INIStructure on_disk = m_ini;
    // A transient value lives in memory only: the ini keeps what it replaced.
    for (const auto &[id, persisted] : m_transient_shadow) {
        if (persisted) on_disk[id.first][id.second] = *persisted;
        else if (on_disk.has(id.first)) on_disk[id.first].remove(id.second);
    }

    // Sync recent entries
    on_disk["recent"].clear();
    const int recent_limit = get_recent_limit();
    for (int i = 0; i < static_cast<int>(recent_entries.size()) && i < recent_limit; i++) {
        on_disk["recent"][std::to_string(i)] =
            recent_entries[i].cli_name + ":" + recent_entries[i].path;
    }
    on_disk["recent_machines"].clear();
    for (int i = 0; i < static_cast<int>(recent_machine_entries.size()) && i < recent_limit; i++)
        on_disk["recent_machines"][std::to_string(i)] = recent_machine_entries[i].path;
    write_usage_list(on_disk, "used_systems", used_systems);
    write_usage_list(on_disk, "used_games", used_games);
    write_usage_list(on_disk, "favorite_systems", favorite_systems);
    write_usage_list(on_disk, "favorite_games", favorite_games);

    // Ensure the config directory exists (important on first run)
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);

    // Back up the existing ini before overwriting.
    // If we crash during the write, .tmp is the last-known-good copy.
    ec = {};
    if (fs::exists(path, ec) && !ec) {
        fs::copy_file(path, tmp_path, fs::copy_options::overwrite_existing, ec);
        // Backup failure is non-fatal — proceed with write regardless
    }

    // Write the new ini (ofstream opened inside generate(), closed on return)
    bool ok = file.generate(on_disk);

    // Backup no longer needed once the new file is confirmed written
    if (ok) {
        ec = {};
        fs::remove(tmp_path, ec);
    }
}

// ---------------------------------------------------------------------------
// last_dir
// ---------------------------------------------------------------------------

std::string AppSettings::get_last_dir(jsm::systems sys) const
{
    std::string sec = section_for(sys);
    if (sec.empty() || !m_ini.has(sec)) return "";
    auto s = m_ini.get(sec);
    if (!s.has("last_dir")) return "";
    return s.get("last_dir");
}

void AppSettings::set_last_dir(jsm::systems sys, const char* dir)
{
    std::string sec = section_for(sys);
    if (sec.empty()) return;
    m_ini[sec]["last_dir"] = dir ? dir : "";
    save();
}

// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------

std::string AppSettings::get_bios_dir(const char* slug) const
{
    std::string sec = std::string("bios.") + slug;
    if (!m_ini.has(sec)) return "";
    auto s = m_ini.get(sec);
    if (!s.has("dir")) return "";
    return s.get("dir");
}

void AppSettings::set_bios_dir(const char* slug, const char* dir)
{
    std::string sec = std::string("bios.") + slug;
    m_ini[sec]["dir"] = dir ? dir : "";
    save();
}

std::string AppSettings::get_bios_file(const char *slug, std::string_view filename, std::string *member) const
{
    if (member) member->clear();
    const std::string sec = std::string("bios_files.") + slug, key(filename);
    if (!m_ini.has(sec)) return "";
    const auto &s = m_ini.get(sec);
    if (!s.has(key)) return "";
    if (member && s.has(key + "|member")) *member = s.get(key + "|member");
    return s.get(key);
}

void AppSettings::set_bios_file(const char *slug, std::string_view filename, const char *path, const char *member)
{
    const std::string sec = std::string("bios_files.") + slug, key(filename);
    if (!path || !path[0]) {
        if (m_ini.has(sec)) {
            m_ini[sec].remove(key);
            m_ini[sec].remove(key + "|member");
            if (!m_ini[sec].size()) m_ini.remove(sec);
        }
    } else {
        m_ini[sec][key] = path;
        if (member && member[0]) m_ini[sec][key + "|member"] = member;
        else m_ini[sec].remove(key + "|member");
    }
    save();
}

std::string AppSettings::get_slot_rom_path(jsm::systems sys, int slot) const
{
    std::string sec = section_for(sys);
    if (sec.empty()) return {};
    std::string key = std::string("slot") + std::to_string(slot) + "_rom";
    mINI::INIFile file(ini_path());
    mINI::INIStructure ini;
    if (!file.read(ini)) return {};
    if (!ini.has(sec)) return {};
    auto& s = ini[sec];
    if (!s.has(key)) return {};
    return s.get(key);
}

void AppSettings::set_slot_rom_path(jsm::systems sys, int slot, const char* path)
{
    std::string sec = section_for(sys);
    if (sec.empty()) return;
    std::string key = std::string("slot") + std::to_string(slot) + "_rom";
    m_ini[sec][key] = path ? path : "";
    save();
}

// ---------------------------------------------------------------------------
// push_recent
// ---------------------------------------------------------------------------

void AppSettings::push_recent(jsm::systems sys, const char* path)
{
    if (!is_valid_rom_path(path)) return;
    const char* cli = sys_to_cli(sys);
    if (!cli || cli[0] == '\0') return;

    // Copy path into a std::string NOW, before erasing anything from
    // recent_entries. If `path` is entry.path.c_str() for an entry already
    // in the list (e.g. re-opening from the Recent menu), the erase below
    // would destroy that string and leave `path` dangling.
    std::string path_str(path);

    // Remove existing entry with same path
    recent_entries.erase(
        std::remove_if(recent_entries.begin(), recent_entries.end(),
            [&path_str](const RecentEntry& e){ return e.path == path_str; }),
        recent_entries.end());

    // Insert at front
    RecentEntry entry;
    entry.cli_name = cli;
    entry.path     = path_str;
    entry.system   = sys;
    recent_entries.insert(recent_entries.begin(), entry);

    const size_t recent_limit = static_cast<size_t>(get_recent_limit());
    if (recent_entries.size() > recent_limit)
        recent_entries.resize(recent_limit);

    save();
}

void AppSettings::push_recent_machine(const char *path)
{
    if (!path || !path[0]) return;
    const std::string owned(path);
    recent_machine_entries.erase(std::remove_if(recent_machine_entries.begin(), recent_machine_entries.end(),
        [&](const RecentMachineEntry &entry) { return entry.path == owned; }), recent_machine_entries.end());
    recent_machine_entries.insert(recent_machine_entries.begin(), {.path = owned});
    const size_t recent_limit = static_cast<size_t>(get_recent_limit());
    if (recent_machine_entries.size() > recent_limit) recent_machine_entries.resize(recent_limit);
    save();
}

std::string AppSettings::usage_path(const char *path)
{
    if (!path || !path[0]) return {};
    try {
        return std::filesystem::path(path).lexically_normal().string();
    } catch (...) {
        return path;
    }
}

std::string AppSettings::stored_path(const std::string &path) const
{
    if (path.empty() || m_mode != ProfileMode::Portable) return path;
    std::error_code ec;
    const std::filesystem::path folder = std::filesystem::absolute(ini_folder_path(), ec).lexically_normal();
    const std::filesystem::path full = std::filesystem::absolute(path, ec).lexically_normal();
    if (ec) return path;
    const std::filesystem::path relative = full.lexically_relative(folder);
    if (relative.empty() || *relative.begin() == "..") return path;
    return relative.generic_string();
}

std::string AppSettings::resolved_path(const std::string &stored) const
{
    if (stored.empty()) return stored;
    const std::filesystem::path path(stored);
    const std::filesystem::path folder(ini_folder_path());
    if (path.is_relative()) return (folder / path).lexically_normal().string();
    std::error_code ec;
    if (m_mode != ProfileMode::Portable || std::filesystem::exists(path, ec)) return stored;
    // Named in full by a portable install since moved or renamed: the same file in the install's folder now, found
    // by the path's last parts (the longest that is there).
    const std::filesystem::path inside = path.relative_path();
    const std::vector<std::filesystem::path> parts(inside.begin(), inside.end());
    for (size_t first = 1; first < parts.size(); ++first) {
        std::filesystem::path tail;
        for (size_t at = first; at < parts.size(); ++at) tail /= parts[at];
        const std::filesystem::path moved = (folder / tail).lexically_normal();
        if (std::filesystem::exists(moved, ec)) return moved.string();
    }
    return stored;
}

void AppSettings::note_used(jsm::systems sys, const char *path)
{
    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *mode = catalog.find_core_mode(sys);
    const core_family_description *family = mode ? catalog.find_core_family_for_mode(mode->id) : nullptr;
    std::string game = usage_path(path);
    if (game.find_first_of("\r\n") != std::string::npos) game.clear();
    if (!family && game.empty()) return;
    if (family) move_to_front(used_systems, std::string(family->id.value), used_systems_limit);
    if (!game.empty()) move_to_front(used_games, std::move(game), used_games_limit);
    ++m_usage_stamp;
    save();
}

void AppSettings::set_favorite_system(const std::string &family_id, bool favorite)
{
    if (family_id.empty()) return;
    if (favorite) move_to_front(favorite_systems, family_id, favorite_systems_limit);
    else favorite_systems.erase(std::remove(favorite_systems.begin(), favorite_systems.end(), family_id),
                                favorite_systems.end());
    ++m_usage_stamp;
    save();
}

void AppSettings::set_favorite_game(const char *path, bool favorite)
{
    std::string game = usage_path(path);
    if (game.empty() || game.find_first_of("\r\n") != std::string::npos) return;
    if (favorite) move_to_front(favorite_games, std::move(game), favorite_games_limit);
    else favorite_games.erase(std::remove(favorite_games.begin(), favorite_games.end(), game), favorite_games.end());
    ++m_usage_stamp;
    save();
}

int AppSettings::get_recent_limit() const
{
    return std::clamp(get_setting_int("recent_limit", 20), 1, 30);
}

void AppSettings::set_recent_limit(int limit)
{
    limit = std::clamp(limit, 1, 30);
    m_ini["settings"]["recent_limit"] = std::to_string(limit);
    if (recent_entries.size() > static_cast<size_t>(limit)) recent_entries.resize(limit);
    if (recent_machine_entries.size() > static_cast<size_t>(limit)) recent_machine_entries.resize(limit);
    save();
}

void AppSettings::clear_recent()
{
    recent_entries.clear();
    recent_machine_entries.clear();
    save();
}

// ---------------------------------------------------------------------------
// fast-forward speed
// ---------------------------------------------------------------------------

AppSettings::OnBootAction AppSettings::get_on_boot_action() const
{
    if (!m_ini.has("settings")) return OnBoot_Play;
    auto sec = m_ini.get("settings");
    if (!sec.has("on_boot")) return OnBoot_Play;
    try {
        int v = std::stoi(sec.get("on_boot"));
        if (v == 1) return OnBoot_LoadRecent;
        if (v == 2) return OnBoot_Pause;
        return OnBoot_Play;
    } catch (...) { return OnBoot_Play; }
}

void AppSettings::set_on_boot_action(OnBootAction a)
{
    m_ini["settings"]["on_boot"] = std::to_string((int)a);
    save();
}

int AppSettings::get_ff_speed_global() const
{
    if (!m_ini.has("settings")) return 800;
    auto sec = m_ini.get("settings");
    if (!sec.has("ff_speed")) return 800;
    try { return std::stoi(sec.get("ff_speed")); } catch (...) { return 800; }
}

void AppSettings::set_ff_speed_global(int pct)
{
    m_ini["settings"]["ff_speed"] = std::to_string(pct);
    save();
}

int AppSettings::get_persistent_store_sync_interval_ms() const {
    if (!m_ini.has("settings")) return 10000;
    auto sec = m_ini.get("settings");
    if (!sec.has("persistent_store_sync_interval_ms")) return 10000;
    try {
        int v = std::stoi(sec.get("persistent_store_sync_interval_ms"));
        return v < 0 ? 0 : v;
    } catch (...) {
        return 10000;
    }
}

void AppSettings::set_persistent_store_sync_interval_ms(int ms) {
    if (ms < 0) ms = 0;
    m_ini["settings"]["persistent_store_sync_interval_ms"] = std::to_string(ms);
    save();
}

bool AppSettings::get_persistent_store_sync_on_pause() const {
    if (!m_ini.has("settings")) return true;
    auto sec = m_ini.get("settings");
    if (!sec.has("persistent_store_sync_on_pause")) return true;
    try {
        return std::stoi(sec.get("persistent_store_sync_on_pause")) != 0;
    } catch (...) {
        return true;
    }
}

void AppSettings::set_persistent_store_sync_on_pause(bool v) {
    m_ini["settings"]["persistent_store_sync_on_pause"] = v ? "1" : "0";
    save();
}

std::string AppSettings::get_x87_note_publication() const {
    if (!m_ini.has("compatibility")) return "packed";
    const auto sec = m_ini.get("compatibility");
    if (!sec.has("x87_note_publication")) return "packed";
    return sec.get("x87_note_publication");
}

void AppSettings::set_x87_note_publication(const char* value) {
    const std::string canonical = value ? value : "";
    if (canonical != "packed" && canonical != "none") {
        std::fprintf(stderr,
                     "invalid x87_note_publication setting '%s' (expected packed or none)\n",
                     canonical.c_str());
        std::abort();
    }
    m_ini["compatibility"]["x87_note_publication"] = canonical;
    for (const std::string &pc_opts : x87_note_option_sections())
        m_ini[pc_opts]["x87_note_publication"] = canonical == "none" ? "1" : "0";
    save();
}

bool AppSettings::get_rtc_default_user() const
{
    if (!m_ini.has("settings")) return false;
    auto sec = m_ini.get("settings");
    if (!sec.has("rtc_default_user")) return false;
    try { return std::stoi(sec.get("rtc_default_user")) != 0; } catch (...) { return false; }
}

void AppSettings::set_rtc_default_user(bool v)
{
    m_ini["settings"]["rtc_default_user"] = v ? "1" : "0";
    save();
}

int AppSettings::get_ff_speed_core(const char* core_key) const
{
    if (!core_key || !core_key[0]) return 0;
    std::string sec = std::string("core.") + core_key;
    if (!m_ini.has(sec)) return 0;
    auto s = m_ini.get(sec);
    if (!s.has("ff_speed")) return 0;
    try { return std::stoi(s.get("ff_speed")); } catch (...) { return 0; }
}

void AppSettings::set_ff_speed_core(const char* core_key, int pct)
{
    if (!core_key || !core_key[0]) return;
    m_ini[std::string("core.") + core_key]["ff_speed"] = std::to_string(pct);
    save();
}

void AppSettings::clear_ff_speed_core(const char* core_key)
{
    if (!core_key || !core_key[0]) return;
    std::string sec = std::string("core.") + core_key;
    if (m_ini.has(sec))
        m_ini[sec].remove("ff_speed");
    save();
}

int AppSettings::effective_ff_speed(const char* core_key) const
{
    int core_val = get_ff_speed_core(core_key);
    return (core_val > 0) ? core_val : get_ff_speed_global();
}

bool AppSettings::get_fullscreen() const
{
    if (!m_ini.has("settings")) return false;
    auto sec = m_ini.get("settings");
    if (!sec.has("fullscreen")) return false;
    try { return std::stoi(sec.get("fullscreen")) != 0; } catch (...) { return false; }
}

void AppSettings::set_fullscreen(bool enabled)
{
    m_ini["settings"]["fullscreen"] = enabled ? "1" : "0";
    save();
}

u32 AppSettings::get_audio_output_rate() const
{
    if (!m_ini.has("settings")) return 0;
    auto sec = m_ini.get("settings");
    if (!sec.has("audio_output_rate")) return 0;
    try { return static_cast<u32>(std::stoul(sec.get("audio_output_rate"))); } catch (...) { return 0; }
}

void AppSettings::set_audio_output_rate(u32 rate)
{
    m_ini["settings"]["audio_output_rate"] = std::to_string(rate);
    save();
}

int AppSettings::get_audio_prime_padding() const
{
    if (!m_ini.has("settings")) return 1; // default: quarter-frame ramp
    auto sec = m_ini.get("settings");
    if (!sec.has("audio_prime_padding")) return 1;
    try {
        int v = std::stoi(sec.get("audio_prime_padding"));
        if (v < 0 || v > 3) return 1;
        return v;
    } catch (...) { return 1; }
}

void AppSettings::set_audio_prime_padding(int v)
{
    if (v < 0) v = 0;
    if (v > 3) v = 3;
    m_ini["settings"]["audio_prime_padding"] = std::to_string(v);
    save();
}

// ---------------------------------------------------------------------------
// Audio input (voice devices' microphones)
// ---------------------------------------------------------------------------

// A host device's name or a voice device's label as an ini key: what mINI would read as the key's end, a
// section or a comment becomes '_'.
static std::string audio_input_key(std::string_view name)
{
    std::string key(name);
    for (char &c : key)
        if (c == '=' || c == '[' || c == ']' || c == '\r' || c == '\n') c = '_';
    if (!key.empty() && (key[0] == ';' || key[0] == '#')) key[0] = '_';
    return key;
}

static std::string audio_input_value(const mINI::INIStructure &ini, const char *section, const std::string &key)
{
    if (!ini.has(section)) return {};
    auto sec = ini.get(section);
    return sec.has(key) ? sec.get(key) : std::string();
}

bool AppSettings::get_mic_enabled() const
{
    return audio_input_value(m_ini, "audio_input", "enabled") != "0";
}

void AppSettings::set_mic_enabled(bool on)
{
    m_ini["audio_input"]["enabled"] = on ? "1" : "0";
    save();
}

bool AppSettings::get_mic_push_to_talk() const
{
    return audio_input_value(m_ini, "audio_input", "mode") == "ptt";
}

void AppSettings::set_mic_push_to_talk(bool push_to_talk)
{
    m_ini["audio_input"]["mode"] = push_to_talk ? "ptt" : "hot";
    save();
}

bool AppSettings::get_mic_indicator() const
{
    return audio_input_value(m_ini, "audio_input", "indicator") != "0";
}

void AppSettings::set_mic_indicator(bool shown)
{
    m_ini["audio_input"]["indicator"] = shown ? "1" : "0";
    save();
}

f32 AppSettings::get_mic_gain_db(std::string_view input) const
{
    if (input.empty()) return 0.0f;
    const std::string v = audio_input_value(m_ini, "audio_input.gain", audio_input_key(input));
    if (v.empty()) return 0.0f;
    try { return std::stof(v); } catch (...) { return 0.0f; }
}

void AppSettings::set_mic_gain_db(std::string_view input, f32 db, bool save_now)
{
    if (input.empty()) return;
    char text[16];
    snprintf(text, sizeof(text), "%.1f", static_cast<f64>(db));
    m_ini["audio_input.gain"][audio_input_key(input)] = text;
    if (save_now) save();
}

std::string AppSettings::get_voice_device(std::string_view label, bool output) const
{
    return audio_input_value(m_ini, "audio_input.voice", audio_input_key(label) + (output ? "|output" : "|input"));
}

void AppSettings::set_voice_device(std::string_view label, bool output, const std::string &name)
{
    const std::string key = audio_input_key(label) + (output ? "|output" : "|input");
    if (name.empty()) {
        if (m_ini.has("audio_input.voice")) {
            m_ini["audio_input.voice"].remove(key);
            if (!m_ini["audio_input.voice"].size()) m_ini.remove("audio_input.voice");
        }
    } else {
        m_ini["audio_input.voice"][key] = name;
    }
    save();
}

bool AppSettings::get_show_save_manager() const
{
    if (!m_ini.has("settings")) return false;
    auto sec = m_ini.get("settings");
    if (!sec.has("show_save_manager")) return false;
    try { return std::stoi(sec.get("show_save_manager")) != 0; } catch (...) { return false; }
}

void AppSettings::set_show_save_manager(bool v)
{
    m_ini["settings"]["show_save_manager"] = v ? "1" : "0";
    save();
}

bool AppSettings::get_show_media() const
{
    if (!m_ini.has("settings")) return true;
    auto sec = m_ini.get("settings");
    if (!sec.has("show_media")) return true;
    try { return std::stoi(sec.get("show_media")) != 0; } catch (...) { return true; }
}

void AppSettings::set_show_media(bool v)
{
    m_ini["settings"]["show_media"] = v ? "1" : "0";
    save();
}

bool AppSettings::get_debug_window_open(const char* core_key, const char* window_key, bool default_val) const
{
    if (!core_key || !core_key[0] || !window_key || !window_key[0]) return default_val;
    std::string sec = std::string("debug_windows.") + core_key;
    if (!m_ini.has(sec)) return default_val;
    auto s = m_ini.get(sec);
    if (!s.has(window_key)) return default_val;
    return s.get(window_key) == "1";
}

void AppSettings::set_debug_window_open(const char* core_key, const char* window_key, bool open)
{
    if (!core_key || !core_key[0] || !window_key || !window_key[0]) return;
    m_ini[std::string("debug_windows.") + core_key][window_key] = open ? "1" : "0";
    save();
}

float AppSettings::get_virtual_scale() const
{
    if (!m_ini.has("settings")) return 0.70f;
    auto sec = m_ini.get("settings");
    if (!sec.has("virtual_scale")) return 0.70f;
    float v = 0.70f;
    try { v = std::stof(sec.get("virtual_scale")); } catch (...) { v = 0.70f; }
    if (v < 0.3f) v = 0.3f;
    if (v > 2.0f) v = 2.0f;
    return v;
}

void AppSettings::set_virtual_scale(float s)
{
    if (s < 0.3f) s = 0.3f;
    if (s > 2.0f) s = 2.0f;
    char buf[32];
    snprintf(buf, sizeof(buf), "%.4f", s);
    m_ini["settings"]["virtual_scale"] = buf;
    save();
}

std::optional<bool> AppSettings::get_steel_battalion_panel_open() const
{
    if (!m_ini.has("steel_battalion_panel")) return std::nullopt;
    auto sec = m_ini.get("steel_battalion_panel");
    if (!sec.has("open")) return std::nullopt;
    try { return std::stoi(sec.get("open")) != 0; } catch (...) { return std::nullopt; }
}

void AppSettings::set_steel_battalion_panel_open(bool open)
{
    m_ini["steel_battalion_panel"]["open"] = open ? "1" : "0";
    save();
}

int AppSettings::get_steel_battalion_panel_lamps() const
{
    if (!m_ini.has("steel_battalion_panel")) return 0;
    auto sec = m_ini.get("steel_battalion_panel");
    if (!sec.has("lamps")) return 0;
    try { return std::clamp(std::stoi(sec.get("lamps")), 0, 1); } catch (...) { return 0; }
}

void AppSettings::set_steel_battalion_panel_lamps(int color)
{
    m_ini["steel_battalion_panel"]["lamps"] = std::to_string(std::clamp(color, 0, 1));
    save();
}

bool AppSettings::get_steel_battalion_panel_rect(int port, f32 rect[4]) const
{
    const std::string key = "port" + std::to_string(port);
    if (!m_ini.has("steel_battalion_panel")) return false;
    auto sec = m_ini.get("steel_battalion_panel");
    if (!sec.has(key)) return false;
    f32 read[4]{};
    if (std::sscanf(sec.get(key).c_str(), "%f %f %f %f", &read[0], &read[1], &read[2], &read[3]) != 4) return false;
    if (read[2] <= 0.0f || read[3] <= 0.0f) return false;
    std::copy_n(read, 4, rect);
    return true;
}

void AppSettings::set_steel_battalion_panel_rect(int port, const f32 rect[4])
{
    char text[96];
    snprintf(text, sizeof(text), "%.0f %.0f %.0f %.0f", static_cast<f64>(rect[0]), static_cast<f64>(rect[1]),
             static_cast<f64>(rect[2]), static_cast<f64>(rect[3]));
    m_ini["steel_battalion_panel"]["port" + std::to_string(port)] = text;
    save();
}

float AppSettings::get_play_window_zoom(jsm::systems sys) const
{
    std::string sec = section_for(sys);
    if (sec.empty() || !m_ini.has(sec)) return 1.0f;
    auto s = m_ini.get(sec);
    if (!s.has("play_window_zoom")) return 1.0f;

    float zoom = 1.0f;
    try { zoom = std::stof(s.get("play_window_zoom")); } catch (...) { zoom = 1.0f; }
    if (zoom < 0.25f) zoom = 0.25f;
    if (zoom > 8.0f) zoom = 8.0f;
    return zoom;
}

void AppSettings::set_play_window_zoom(jsm::systems sys, float zoom)
{
    std::string sec = section_for(sys);
    if (sec.empty()) return;

    if (zoom < 0.25f) zoom = 0.25f;
    if (zoom > 8.0f) zoom = 8.0f;

    char buf[32];
    snprintf(buf, sizeof(buf), "%.3f", zoom);
    m_ini[sec]["play_window_zoom"] = buf;
    save();
}

// ---------------------------------------------------------------------------
// dual-screen layout settings
// ---------------------------------------------------------------------------

u32 AppSettings::get_display_layout(jsm::systems sys) const
{
    std::string sec = section_for(sys);
    if (sec.empty() || !m_ini.has(sec)) return 0;
    auto s = m_ini.get(sec);
    if (!s.has("display_layout")) return 0;
    try { return static_cast<u32>(std::stoul(s.get("display_layout"))); } catch (...) { return 0; }
}

void AppSettings::set_display_layout(jsm::systems sys, u32 layout)
{
    std::string sec = section_for(sys);
    if (sec.empty()) return;
    m_ini[sec]["display_layout"] = std::to_string(layout);
    save();
}

u32 AppSettings::get_display_layout_fav(jsm::systems sys, u32 fav_idx) const
{
    std::string sec = section_for(sys);
    std::string key = std::string("display_layout_fav") + std::to_string(fav_idx);
    u32 def = (fav_idx == 0) ? 2u : 1u; // defaults: SideBySide=2, Swapped=1
    if (sec.empty() || !m_ini.has(sec)) return def;
    auto s = m_ini.get(sec);
    if (!s.has(key)) return def;
    try { return static_cast<u32>(std::stoul(s.get(key))); } catch (...) { return def; }
}

void AppSettings::set_display_layout_fav(jsm::systems sys, u32 fav_idx, u32 layout)
{
    std::string sec = section_for(sys);
    if (sec.empty()) return;
    std::string key = std::string("display_layout_fav") + std::to_string(fav_idx);
    m_ini[sec][key] = std::to_string(layout);
    save();
}

// ---------------------------------------------------------------------------
// hotkey bindings
// ---------------------------------------------------------------------------

Binding AppSettings::get_hotkey(const char* action) const
{
    if (!action || !action[0]) return Binding{};
    if (!m_ini.has("hotkeys")) return Binding{};
    auto sec = m_ini.get("hotkeys");
    if (!sec.has(action)) return Binding{};
    return Binding::from_ini(sec.get(action));
}

void AppSettings::set_hotkey(const char* action, const Binding& b)
{
    if (!action || !action[0]) return;
    m_ini["hotkeys"][action] = b.to_ini();
    save();
}

void AppSettings::clear_hotkey(const char* action)
{
    if (!action || !action[0]) return;
    m_ini["hotkeys"][action] = default_hotkey(action).to_ini();
    save();
}

Binding AppSettings::default_hotkey(const char* action)
{
    const std::string_view a = action ? action : "";
    if (a == "fast_forward") return Binding::default_fast_forward();
    if (a == "fullscreen") return Binding::make_keyboard(ImGuiKey_F11);
    if (a == "save_state") return Binding::make_keyboard(ImGuiKey_F5);
    if (a == "load_state") return Binding::make_keyboard(ImGuiKey_F7);
    if (a == "prev_slot") return Binding::make_keyboard(ImGuiKey_F6);
    if (a == "next_slot") return Binding::make_keyboard(ImGuiKey_F8);
    if (a == "screenshot") return Binding::make_keyboard(ImGuiKey_F12);
    if (a == "release_mouse_capture") return Binding::make_keyboard(ImGuiKey_ScrollLock);
    if (a == "begin_keyboard_capture") return Binding::make_keyboard(ImGuiKey_Enter);
    if (a == "toggle_input_capture") return Binding::make_mouse_button(3);
    if (a == "pause") return Binding::make_keyboard(ImGuiKey_Space);
    if (a == "console_menu") return Binding::make_keyboard(ImGuiKey_Escape);
    if (a == "perf_overlay") return Binding::make_keyboard(ImGuiKey_F10);
    // Every other action has none, among them mic_toggle and push_to_talk.
    return Binding{};
}

Binding AppSettings::get_lightgun_binding(const char *action) const
{
    Binding b = get_hotkey(action);
    if (!b.is_none()) return b;
    for (const lightgun_button &button : lightgun_buttons)
        if (action && std::string_view(action) == button.key && button.default_mouse >= 0)
            return Binding::make_mouse_button(button.default_mouse);
    return b;
}

int AppSettings::get_lightgun_border() const
{
    return std::clamp(get_setting_int("lightgun_border", 0), 0, static_cast<int>(std::size(lightgun_border_names)) - 1);
}

void AppSettings::set_lightgun_border(int border)
{
    set_setting_int("lightgun_border", border);
}

const char* AppSettings::sys_to_core_key(jsm::systems sys)
{
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(sys);
    return mode ? mode->id.value.data() : nullptr;
}

// ---------------------------------------------------------------------------
// Global saves folder
// ---------------------------------------------------------------------------

std::string AppSettings::get_saves_dir() const
{
    if (!m_ini.has("settings")) return {};
    auto s = m_ini.get("settings");
    if (!s.has("saves_dir")) return {};
    return resolved_path(s.get("saves_dir"));
}

std::string AppSettings::saves_dir_in_use() const
{
    std::string dir = get_saves_dir();
    // A portable install moved or renamed since its ini named its saves folder in full: the folder beside it now.
    std::error_code ec;
    if (!dir.empty() && m_mode == ProfileMode::Portable && std::filesystem::path(dir).filename() == "saves" &&
        !std::filesystem::exists(dir, ec) && std::filesystem::path(dir) != std::filesystem::path(portable_saves_dir()))
        return portable_saves_dir();
    if (!dir.empty()) return dir;
    return m_mode == ProfileMode::Portable ? portable_saves_dir() : default_saves_dir();
}

void AppSettings::set_saves_dir(const char* dir)
{
    m_transient_shadow.erase({"settings", "saves_dir"});
    m_ini["settings"]["saves_dir"] = stored_path(dir ? dir : "");
    save();
}

void AppSettings::set_saves_dir_transient(const char* dir)
{
    shadow_transient("settings", "saves_dir");
    m_ini["settings"]["saves_dir"] = stored_path(dir ? dir : "");
}

void AppSettings::shadow_transient(const std::string &section, const std::string &key)
{
    const auto id = std::make_pair(section, key);
    if (m_transient_shadow.count(id)) return; // the first transient keeps the persisted value
    std::optional<std::string> persisted;
    if (m_ini.has(section) && m_ini.get(section).has(key)) persisted = m_ini.get(section).get(key);
    m_transient_shadow.emplace(id, std::move(persisted));
}

// ---------------------------------------------------------------------------
// Global defaults for save-location / SRAM behaviour  ([settings])
// ---------------------------------------------------------------------------

bool AppSettings::get_states_in_saves_dir_global() const
{
    if (!m_ini.has("settings")) return false;
    auto s = m_ini.get("settings");
    if (!s.has("states_in_saves_dir")) return false;
    return s.get("states_in_saves_dir") == "1";
}
void AppSettings::set_states_in_saves_dir_global(bool v)
{
    m_ini["settings"]["states_in_saves_dir"] = v ? "1" : "0";
    save();
}

bool AppSettings::get_sram_in_saves_dir_global() const
{
    if (!m_ini.has("settings")) return false;
    auto s = m_ini.get("settings");
    if (!s.has("sram_in_saves_dir")) return false;
    return s.get("sram_in_saves_dir") == "1";
}
void AppSettings::set_sram_in_saves_dir_global(bool v)
{
    m_ini["settings"]["sram_in_saves_dir"] = v ? "1" : "0";
    save();
}

bool AppSettings::get_restore_persistent_stores_from_state_global() const {
    if (!m_ini.has("settings")) return false;
    auto s = m_ini.get("settings");
    if (!s.has("restore_persistent_stores_from_state")) return false;
    return s.get("restore_persistent_stores_from_state") == "1";
}
void AppSettings::set_restore_persistent_stores_from_state_global(bool v) {
    m_ini["settings"]["restore_persistent_stores_from_state"] = v ? "1" : "0";
    save();
}

// ---------------------------------------------------------------------------
// Per-core overrides  ([core.{key}], key only present when overriding global)
// ---------------------------------------------------------------------------

// Helper: does a per-core key exist?
static bool core_has(const mINI::INIStructure& ini,
                     const std::string& sec, const char* key)
{
    if (!ini.has(sec)) return false;
    return ini.get(sec).has(key);
}
static bool core_get_bool(const mINI::INIStructure& ini,
                          const std::string& sec, const char* key)
{
    return ini.get(sec).get(key) == "1";
}

// ---------------------------------------------------------------------------
// Virtual input overlay — global defaults + per-core overrides
// ---------------------------------------------------------------------------

bool AppSettings::get_show_virtual_controller_global() const
{
    if (!m_ini.has("settings")) return true;
    auto sec = m_ini.get("settings");
    if (!sec.has("show_virtual_controller")) return true;
    try { return std::stoi(sec.get("show_virtual_controller")) != 0; } catch (...) { return true; }
}
void AppSettings::set_show_virtual_controller_global(bool v)
{
    m_ini["settings"]["show_virtual_controller"] = v ? "1" : "0";
    save();
}

bool AppSettings::get_show_virtual_keyboard_global() const
{
    if (!m_ini.has("settings")) return true;
    auto sec = m_ini.get("settings");
    if (!sec.has("show_virtual_keyboard")) return true;
    try { return std::stoi(sec.get("show_virtual_keyboard")) != 0; } catch (...) { return true; }
}
void AppSettings::set_show_virtual_keyboard_global(bool v)
{
    m_ini["settings"]["show_virtual_keyboard"] = v ? "1" : "0";
    save();
}

bool AppSettings::get_stick_as_dpad() const
{
    if (!m_ini.has("settings")) return true;
    auto sec = m_ini.get("settings");
    if (!sec.has("stick_as_dpad")) return true; // default: on
    try { return std::stoi(sec.get("stick_as_dpad")) != 0; } catch (...) { return true; }
}
void AppSettings::set_stick_as_dpad(bool v)
{
    m_ini["settings"]["stick_as_dpad"] = v ? "1" : "0";
    save();
}

std::string AppSettings::get_console_value(const char *key) const
{
    if (!key || !m_ini.has("console")) return {};
    auto sec = m_ini.get("console");
    return sec.has(key) ? sec.get(key) : std::string();
}
void AppSettings::set_console_value(const char *key, const char *value)
{
    if (!key) return;
    m_ini["console"][key] = value ? value : "";
    save();
}
std::string AppSettings::get_xbox_hard_disk() const
{
    if (!m_ini.has("xbox_hard_disk")) return {};
    auto section = m_ini.get("xbox_hard_disk");
    return section.has("path") ? resolved_path(section.get("path")) : std::string();
}
void AppSettings::set_xbox_hard_disk(const std::string &path)
{
    const std::string kept = usage_path(path.c_str());
    if (kept.find_first_of("\r\n") != std::string::npos || kept == get_xbox_hard_disk()) return;
    if (!kept.empty()) m_ini["xbox_hard_disk"]["path"] = stored_path(kept);
    else if (m_ini.has("xbox_hard_disk")) m_ini["xbox_hard_disk"].remove("path");
    save();
}
bool AppSettings::disk_listed(const char *section, const std::string &path) const
{
    if (path.empty() || !m_ini.has(section)) return false;
    const std::string wanted = usage_path(path.c_str());
    for (const auto &entry : m_ini.get(section))
        if (entry.second == wanted || resolved_path(entry.second) == wanted) return true;
    return false;
}
void AppSettings::note_disk(const char *section_name, const std::string &path)
{
    const std::string kept = usage_path(path.c_str());
    if (kept.empty() || kept.find_first_of("\r\n") != std::string::npos || disk_listed(section_name, kept)) return;
    auto &section = m_ini[section_name];
    size_t index = 0;
    while (section.has(std::to_string(index))) ++index;
    section[std::to_string(index)] = stored_path(kept);
    save();
}
bool AppSettings::xbox_disk_made_here(const std::string &path) const { return disk_listed("xbox_made_disks", path); }
void AppSettings::note_xbox_disk_made(const std::string &path) { note_disk("xbox_made_disks", path); }
bool AppSettings::xbox_disk_from_xemu(const std::string &path) const { return disk_listed("xbox_xemu_disks", path); }
void AppSettings::note_xbox_disk_from_xemu(const std::string &path) { note_disk("xbox_xemu_disks", path); }
bool AppSettings::xemu_dashboard_answered(const std::string &path) const { return disk_listed("xbox_xemu_dashboard_answered", path); }
void AppSettings::note_xemu_dashboard_answered(const std::string &path) { note_disk("xbox_xemu_dashboard_answered", path); }
bool AppSettings::get_setting_bool(const char* key, bool def) const
{
    if (!key || !m_ini.has("settings")) return def;
    auto sec = m_ini.get("settings");
    if (!sec.has(key)) return def;
    try { return std::stoi(sec.get(key)) != 0; } catch (...) { return def; }
}
void AppSettings::set_setting_bool(const char* key, bool v)
{
    if (!key) return;
    m_ini["settings"][key] = v ? "1" : "0";
    save();
}
int AppSettings::get_setting_int(const char* key, int def) const
{
    if (!key || !m_ini.has("settings")) return def;
    auto sec = m_ini.get("settings");
    if (!sec.has(key)) return def;
    try { return std::stoi(sec.get(key)); } catch (...) { return def; }
}
void AppSettings::set_setting_int(const char* key, int v)
{
    ++m_input_revision;
    if (!key) return;
    m_ini["settings"][key] = std::to_string(v);
    save();
}
std::string AppSettings::get_setting_string(const char *key, const std::string &def) const
{
    if (!key || !m_ini.has("settings")) return def;
    auto sec = m_ini.get("settings");
    return sec.has(key) ? sec.get(key) : def;
}
void AppSettings::set_setting_string(const char *key, const std::string &value)
{
    ++m_input_revision;
    if (!key) return;
    m_ini["settings"][key] = value;
    save();
}
f32 AppSettings::get_setting_float(const char *key, f32 def) const
{
    if (!key || !m_ini.has("settings")) return def;
    auto sec = m_ini.get("settings");
    if (!sec.has(key)) return def;
    try { return std::stof(sec.get(key)); } catch (...) { return def; }
}
void AppSettings::set_setting_float(const char *key, f32 value)
{
    if (!key) return;
    char text[32];
    snprintf(text, sizeof(text), "%g", static_cast<f64>(value));
    m_ini["settings"][key] = text;
    save();
}

bool AppSettings::has_show_virtual_controller_override(const char* core_key) const
{
    if (!core_key || !core_key[0]) return false;
    return core_has(m_ini, std::string("core.") + core_key, "show_virtual_controller");
}
bool AppSettings::get_show_virtual_controller(const char* core_key) const
{
    if (!core_key || !core_key[0]) return true;
    std::string sec = std::string("core.") + core_key;
    if (!core_has(m_ini, sec, "show_virtual_controller")) return true;
    return core_get_bool(m_ini, sec, "show_virtual_controller");
}
void AppSettings::set_show_virtual_controller(const char* core_key, bool v)
{
    if (!core_key || !core_key[0]) return;
    m_ini[std::string("core.") + core_key]["show_virtual_controller"] = v ? "1" : "0";
    save();
}
void AppSettings::clear_show_virtual_controller(const char* core_key)
{
    if (!core_key || !core_key[0]) return;
    std::string sec = std::string("core.") + core_key;
    if (m_ini.has(sec)) m_ini[sec].remove("show_virtual_controller");
    save();
}
bool AppSettings::effective_show_virtual_controller(const char* core_key) const
{
    if (has_show_virtual_controller_override(core_key))
        return get_show_virtual_controller(core_key);
    return get_show_virtual_controller_global();
}

bool AppSettings::has_show_virtual_keyboard_override(const char* core_key) const
{
    if (!core_key || !core_key[0]) return false;
    return core_has(m_ini, std::string("core.") + core_key, "show_virtual_keyboard");
}
bool AppSettings::get_show_virtual_keyboard(const char* core_key) const
{
    if (!core_key || !core_key[0]) return true;
    std::string sec = std::string("core.") + core_key;
    if (!core_has(m_ini, sec, "show_virtual_keyboard")) return true;
    return core_get_bool(m_ini, sec, "show_virtual_keyboard");
}
void AppSettings::set_show_virtual_keyboard(const char* core_key, bool v)
{
    if (!core_key || !core_key[0]) return;
    m_ini[std::string("core.") + core_key]["show_virtual_keyboard"] = v ? "1" : "0";
    save();
}
void AppSettings::clear_show_virtual_keyboard(const char* core_key)
{
    if (!core_key || !core_key[0]) return;
    std::string sec = std::string("core.") + core_key;
    if (m_ini.has(sec)) m_ini[sec].remove("show_virtual_keyboard");
    save();
}
bool AppSettings::effective_show_virtual_keyboard(const char* core_key) const
{
    if (has_show_virtual_keyboard_override(core_key))
        return get_show_virtual_keyboard(core_key);
    return get_show_virtual_keyboard_global();
}

bool AppSettings::has_states_in_saves_dir_override(const char* core_key) const
{
    if (!core_key || !core_key[0]) return false;
    return core_has(m_ini, std::string("core.") + core_key, "states_in_saves_dir");
}
bool AppSettings::get_states_in_saves_dir(const char* core_key) const
{
    if (!core_key || !core_key[0]) return false;
    std::string sec = std::string("core.") + core_key;
    return core_has(m_ini, sec, "states_in_saves_dir") &&
           core_get_bool(m_ini, sec, "states_in_saves_dir");
}
void AppSettings::set_states_in_saves_dir(const char* core_key, bool v)
{
    if (!core_key || !core_key[0]) return;
    m_ini[std::string("core.") + core_key]["states_in_saves_dir"] = v ? "1" : "0";
    save();
}
void AppSettings::clear_states_in_saves_dir(const char* core_key)
{
    if (!core_key || !core_key[0]) return;
    std::string sec = std::string("core.") + core_key;
    if (m_ini.has(sec)) m_ini[sec].remove("states_in_saves_dir");
    save();
}
bool AppSettings::effective_states_in_saves_dir(const char* core_key) const
{
    if (has_states_in_saves_dir_override(core_key))
        return get_states_in_saves_dir(core_key);
    return get_states_in_saves_dir_global();
}

bool AppSettings::has_sram_in_saves_dir_override(const char* core_key) const
{
    if (!core_key || !core_key[0]) return false;
    return core_has(m_ini, std::string("core.") + core_key, "sram_in_saves_dir");
}
bool AppSettings::get_sram_in_saves_dir(const char* core_key) const
{
    if (!core_key || !core_key[0]) return false;
    std::string sec = std::string("core.") + core_key;
    return core_has(m_ini, sec, "sram_in_saves_dir") &&
           core_get_bool(m_ini, sec, "sram_in_saves_dir");
}
void AppSettings::set_sram_in_saves_dir(const char* core_key, bool v)
{
    if (!core_key || !core_key[0]) return;
    m_ini[std::string("core.") + core_key]["sram_in_saves_dir"] = v ? "1" : "0";
    save();
}
void AppSettings::clear_sram_in_saves_dir(const char* core_key)
{
    if (!core_key || !core_key[0]) return;
    std::string sec = std::string("core.") + core_key;
    if (m_ini.has(sec)) m_ini[sec].remove("sram_in_saves_dir");
    save();
}
bool AppSettings::effective_sram_in_saves_dir(const char* core_key) const
{
    if (has_sram_in_saves_dir_override(core_key))
        return get_sram_in_saves_dir(core_key);
    return get_sram_in_saves_dir_global();
}

// ---------------------------------------------------------------------------
// State slot & SRAM-with-state (per core)
// ---------------------------------------------------------------------------

int AppSettings::get_state_slot(const char* core_key) const
{
    if (!core_key || !core_key[0]) return 0;
    std::string sec = std::string("core.") + core_key;
    if (!m_ini.has(sec)) return 0;
    auto s = m_ini.get(sec);
    if (!s.has("state_slot")) return 0;
    try { int v = std::stoi(s.get("state_slot")); return (v >= 0 && v <= 9) ? v : 0; }
    catch (...) { return 0; }
}

void AppSettings::set_state_slot(const char* core_key, int slot)
{
    if (!core_key || !core_key[0]) return;
    if (slot < 0 || slot > 9) return;
    m_ini[std::string("core.") + core_key]["state_slot"] = std::to_string(slot);
    save();
}

bool AppSettings::has_restore_persistent_stores_from_state_override(const char *core_key) const {
    if (!core_key || !core_key[0]) return false;
    return core_has(m_ini, std::string("core.") + core_key, "restore_persistent_stores_from_state");
}
bool AppSettings::get_restore_persistent_stores_from_state(const char *core_key) const {
    if (!core_key || !core_key[0]) return false;
    std::string sec = std::string("core.") + core_key;
    return core_has(m_ini, sec, "restore_persistent_stores_from_state") &&
        core_get_bool(m_ini, sec, "restore_persistent_stores_from_state");
}
void AppSettings::set_restore_persistent_stores_from_state(const char *core_key, bool v) {
    if (!core_key || !core_key[0]) return;
    m_ini[std::string("core.") + core_key]["restore_persistent_stores_from_state"] = v ? "1" : "0";
    save();
}
void AppSettings::clear_restore_persistent_stores_from_state(const char *core_key) {
    if (!core_key || !core_key[0]) return;
    std::string sec = std::string("core.") + core_key;
    if (m_ini.has(sec)) m_ini[sec].remove("restore_persistent_stores_from_state");
    save();
}
bool AppSettings::effective_restore_persistent_stores_from_state(const char *core_key) const {
    if (has_restore_persistent_stores_from_state_override(core_key))
        return get_restore_persistent_stores_from_state(core_key);
    return get_restore_persistent_stores_from_state_global();
}

// ---------------------------------------------------------------------------
// DBCID helpers
// ---------------------------------------------------------------------------

const char* AppSettings::dbcid_ini_key(int dbcid)
{
    switch (dbcid) {
        case DBCID_co_up:              return "up";
        case DBCID_co_down:            return "down";
        case DBCID_co_left:            return "left";
        case DBCID_co_right:           return "right";
        case DBCID_co_fire1:           return "fire1";
        case DBCID_co_fire2:           return "fire2";
        case DBCID_co_fire3:           return "fire3";
        case DBCID_co_fire4:           return "fire4";
        case DBCID_co_fire5:           return "fire5";
        case DBCID_co_fire6:           return "fire6";
        case DBCID_co_face_north:      return "face_north";
        case DBCID_co_face_east:       return "face_east";
        case DBCID_co_face_south:      return "face_south";
        case DBCID_co_face_west:       return "face_west";
        case DBCID_co_shoulder_left:   return "lshoulder";
        case DBCID_co_shoulder_right:  return "rshoulder";
        case DBCID_co_shoulder_left2:  return "lshoulder2";
        case DBCID_co_shoulder_right2: return "rshoulder2";
        case DBCID_co_start:           return "start";
        case DBCID_co_select:          return "select";
        case DBCID_co_stick_left:      return "lstick_press";
        case DBCID_co_stick_right:     return "rstick_press";
        default:                       return "";
    }
}

const char* AppSettings::dbcid_label(int dbcid)
{
    switch (dbcid) {
        case DBCID_co_up:              return "Up";
        case DBCID_co_down:            return "Down";
        case DBCID_co_left:            return "Left";
        case DBCID_co_right:           return "Right";
        case DBCID_co_fire1:           return "Fire 1";
        case DBCID_co_fire2:           return "Fire 2";
        case DBCID_co_fire3:           return "Fire 3";
        case DBCID_co_fire4:           return "Fire 4";
        case DBCID_co_fire5:           return "Fire 5";
        case DBCID_co_fire6:           return "Fire 6";
        case DBCID_co_face_north:      return "Face North";
        case DBCID_co_face_east:       return "Face East";
        case DBCID_co_face_south:      return "Face South";
        case DBCID_co_face_west:       return "Face West";
        case DBCID_co_shoulder_left:   return "L Shoulder";
        case DBCID_co_shoulder_right:  return "R Shoulder";
        case DBCID_co_shoulder_left2:  return "L Shoulder 2";
        case DBCID_co_shoulder_right2: return "R Shoulder 2";
        case DBCID_co_start:           return "Start";
        case DBCID_co_select:          return "Select";
        case DBCID_co_stick_left:      return "L3 (left stick press)";
        case DBCID_co_stick_right:     return "R3 (right stick press)";
        default:                       return "(unknown)";
    }
}

// ---------------------------------------------------------------------------
// Controller input bindings
// ---------------------------------------------------------------------------

// Internal helpers: read/write a single binding slot (suffix = "_kbd" or "_pad")
static Binding input_get(const mINI::INIStructure& ini, const char* core_key, int player, int dbcid, const char* suffix)
{
    if (!core_key || !core_key[0]) return Binding{};
    if (player < 1 || player > 4)  return Binding{};
    const char* base = AppSettings::dbcid_ini_key(dbcid);
    if (!base || !base[0])         return Binding{};
    std::string sec = std::string("input.") + core_key + ".p" + std::to_string(player);
    std::string key = std::string(base) + suffix;
    if (!ini.has(sec)) return Binding{};
    auto s = ini.get(sec);
    if (!s.has(key)) return Binding{};
    return Binding::from_ini(s.get(key));
}

static void input_set(mINI::INIStructure& ini, const char* core_key, int player, int dbcid, const char* suffix, const Binding& b)
{
    if (!core_key || !core_key[0]) return;
    if (player < 1 || player > 4)  return;
    const char* base = AppSettings::dbcid_ini_key(dbcid);
    if (!base || !base[0]) return;
    std::string sec = std::string("input.") + core_key + ".p" + std::to_string(player);
    std::string key = std::string(base) + suffix;
    ini[sec][key] = b.to_ini();
}

static void input_clear(mINI::INIStructure& ini, const char* core_key, int player, int dbcid, const char* suffix)
{
    if (!core_key || !core_key[0]) return;
    if (player < 1 || player > 4)  return;
    const char* base = AppSettings::dbcid_ini_key(dbcid);
    if (!base || !base[0]) return;
    std::string sec = std::string("input.") + core_key + ".p" + std::to_string(player);
    std::string key = std::string(base) + suffix;
    if (ini.has(sec))
        ini[sec].remove(key);
}

// Analog axis bindings (key "ax{id}_{pos|neg}_{kbd|pad}")

static std::string axis_ini_key(int axis_id, bool positive, bool pad)
{
    return "ax" + std::to_string(axis_id) + (positive ? "_pos" : "_neg") + (pad ? "_pad" : "_kbd");
}

Binding AppSettings::get_input_axis(const char* core_key, int player, int axis_id, bool positive, bool pad) const
{
    if (!core_key || !core_key[0] || player < 1 || player > 4) return Binding{};
    std::string sec = std::string("input.") + core_key + ".p" + std::to_string(player);
    std::string key = axis_ini_key(axis_id, positive, pad);
    if (!m_ini.has(sec)) return Binding{};
    auto s = m_ini.get(sec);
    if (!s.has(key)) return Binding{};
    return Binding::from_ini(s.get(key));
}

void AppSettings::set_input_axis(const char* core_key, int player, int axis_id, bool positive, bool pad, const Binding& b)
{
    ++m_input_revision;
    if (!core_key || !core_key[0] || player < 1 || player > 4) return;
    std::string sec = std::string("input.") + core_key + ".p" + std::to_string(player);
    m_ini[sec][axis_ini_key(axis_id, positive, pad)] = b.to_ini();
    save();
}

void AppSettings::clear_input_axis(const char* core_key, int player, int axis_id, bool positive, bool pad)
{
    ++m_input_revision;
    if (!core_key || !core_key[0] || player < 1 || player > 4) return;
    std::string sec = std::string("input.") + core_key + ".p" + std::to_string(player);
    if (m_ini.has(sec)) m_ini[sec].remove(axis_ini_key(axis_id, positive, pad));
    save();
}

// A named control's binding slot: its section and key ("{device_type}.{control}_{kbd|pad}"), empty for none.
static std::pair<std::string, std::string> control_ini_slot(const char* core_key, int player,
    std::string_view device_type, std::string_view control, bool pad)
{
    if (!core_key || !core_key[0] || player < 1 || player > 4 || device_type.empty() || control.empty()) return {};
    std::string key(device_type);
    key += '.';
    key += control;
    key += pad ? "_pad" : "_kbd";
    return {std::string("input.") + core_key + ".p" + std::to_string(player), std::move(key)};
}

Binding AppSettings::get_input_control(const char* core_key, int player, std::string_view device_type,
    std::string_view control, bool pad) const
{
    const auto [sec, key] = control_ini_slot(core_key, player, device_type, control, pad);
    if (sec.empty() || !m_ini.has(sec)) return Binding{};
    auto s = m_ini.get(sec);
    if (!s.has(key)) return Binding{};
    return Binding::from_ini(s.get(key));
}

void AppSettings::set_input_control(const char* core_key, int player, std::string_view device_type,
    std::string_view control, bool pad, const Binding& b)
{
    ++m_input_revision;
    const auto [sec, key] = control_ini_slot(core_key, player, device_type, control, pad);
    if (sec.empty()) return;
    m_ini[sec][key] = b.to_ini();
    save();
}

void AppSettings::clear_input_control(const char* core_key, int player, std::string_view device_type,
    std::string_view control, bool pad)
{
    ++m_input_revision;
    const auto [sec, key] = control_ini_slot(core_key, player, device_type, control, pad);
    if (sec.empty() || !m_ini.has(sec)) return;
    m_ini[sec].remove(key);
    save();
}

// --- All systems' layer and the controller types' ---

static const char *const generic_section = "input.generic";

static std::string generic_ini_key(bool pad, int place)
{
    if (pad ? place < 0 || place >= input_layers::pad_place_count : place < 0 || place >= input_layers::key_place_count)
        return {};
    return std::string(pad ? "pad_" : "key_") + (pad ? input_layers::pad_places[place].ini_key
                                                      : input_layers::key_places[place].ini_key);
}

static Binding ini_binding(const mINI::INIStructure& ini, const std::string& sec, const std::string& key)
{
    if (sec.empty() || key.empty() || !ini.has(sec)) return Binding{};
    auto s = ini.get(sec);
    if (!s.has(key)) return Binding{};
    return Binding::from_ini(s.get(key));
}

Binding AppSettings::get_generic_pad(int place) const { return ini_binding(m_ini, generic_section, generic_ini_key(true, place)); }
Binding AppSettings::get_generic_key(int place) const { return ini_binding(m_ini, generic_section, generic_ini_key(false, place)); }

void AppSettings::set_generic_pad(int place, const Binding& b)
{
    const std::string key = generic_ini_key(true, place);
    if (key.empty()) return;
    ++m_input_revision;
    m_ini[generic_section][key] = b.to_ini();
    save();
}

void AppSettings::set_generic_key(int place, const Binding& b)
{
    const std::string key = generic_ini_key(false, place);
    if (key.empty()) return;
    ++m_input_revision;
    m_ini[generic_section][key] = b.to_ini();
    save();
}

void AppSettings::clear_generic_pad(int place)
{
    const std::string key = generic_ini_key(true, place);
    if (key.empty() || !m_ini.has(generic_section)) return;
    ++m_input_revision;
    m_ini[generic_section].remove(key);
    save();
}

void AppSettings::clear_generic_key(int place)
{
    const std::string key = generic_ini_key(false, place);
    if (key.empty() || !m_ini.has(generic_section)) return;
    ++m_input_revision;
    m_ini[generic_section].remove(key);
    save();
}

void AppSettings::clear_generic_all()
{
    if (!m_ini.has(generic_section)) return;
    ++m_input_revision;
    m_ini.remove(generic_section);
    save();
}

bool AppSettings::has_generic_bindings() const
{
    return m_ini.has(generic_section) && m_ini.get(generic_section).size() > 0;
}

static std::string type_section(std::string_view device_type)
{
    if (device_type.empty()) return {};
    return "input.type." + std::string(device_type);
}

static std::string type_ini_key(std::string_view control, bool pad)
{
    if (control.empty()) return {};
    return std::string(control) + (pad ? "_pad" : "_kbd");
}

Binding AppSettings::get_type_binding(std::string_view device_type, std::string_view control, bool pad) const
{
    return ini_binding(m_ini, type_section(device_type), type_ini_key(control, pad));
}

void AppSettings::set_type_binding(std::string_view device_type, std::string_view control, bool pad, const Binding& b)
{
    const std::string sec = type_section(device_type), key = type_ini_key(control, pad);
    if (sec.empty() || key.empty()) return;
    ++m_input_revision;
    m_ini[sec][key] = b.to_ini();
    save();
}

void AppSettings::clear_type_binding(std::string_view device_type, std::string_view control, bool pad)
{
    const std::string sec = type_section(device_type), key = type_ini_key(control, pad);
    if (sec.empty() || key.empty() || !m_ini.has(sec)) return;
    ++m_input_revision;
    m_ini[sec].remove(key);
    save();
}

void AppSettings::clear_type_all(std::string_view device_type)
{
    const std::string sec = type_section(device_type);
    if (sec.empty() || !m_ini.has(sec)) return;
    ++m_input_revision;
    m_ini.remove(sec);
    save();
}

std::string AppSettings::get_port_type(const char* core_key, int player) const
{
    if (!core_key || !core_key[0] || player < 1 || player > 4 || !m_ini.has("input.ports")) return {};
    auto s = m_ini.get("input.ports");
    const std::string key = std::string(core_key) + ".p" + std::to_string(player);
    return s.has(key) ? s.get(key) : std::string();
}

void AppSettings::set_port_type(const char* core_key, int player, std::string_view device_type)
{
    if (!core_key || !core_key[0] || player < 1 || player > 4 || device_type.empty()) return;
    const std::string key = std::string(core_key) + ".p" + std::to_string(player);
    if (get_port_type(core_key, player) == device_type) return;
    m_ini["input.ports"][key] = std::string(device_type);
    save();
}

static std::string game_video_section(const char* core_key, const char* game_id)
{
    if (!core_key || !core_key[0] || !game_id || !game_id[0]) return {};
    return std::string("video_game.") + core_key + "." + game_id;
}

int AppSettings::get_game_video_option(const char* core_key, const char* game_id, const char* key) const
{
    std::string sec = game_video_section(core_key, game_id);
    if (sec.empty() || !key || !m_ini.has(sec)) return -1;
    auto s = m_ini.get(sec);
    if (!s.has(key)) return -1;
    try { return std::stoi(s.get(key)); } catch (...) { return -1; }
}

void AppSettings::set_game_video_option(const char* core_key, const char* game_id, const char* key, int value)
{
    std::string sec = game_video_section(core_key, game_id);
    if (sec.empty() || !key) return;
    m_ini[sec][key] = std::to_string(value);
    save();
}

void AppSettings::clear_game_video_option(const char* core_key, const char* game_id, const char* key)
{
    std::string sec = game_video_section(core_key, game_id);
    if (sec.empty() || !key || !m_ini.has(sec) || !m_ini.get(sec).has(key)) return;
    m_ini[sec].remove(key);
    save();
}

static std::string game_input_section(const char* core_key, const char* game_id, int player)
{
    if (!core_key || !core_key[0] || !game_id || !game_id[0] || player < 1 || player > 4) return {};
    return std::string("input_game.") + core_key + "." + game_id + ".p" + std::to_string(player);
}

void AppSettings::move_game_settings(const char *core_key, const char *from, const char *to)
{
    if (!core_key || !from || !to || !from[0] || !to[0] || !std::strcmp(from, to)) return;
    std::vector<std::pair<std::string, std::string>> moves{{game_video_section(core_key, from),
                                                            game_video_section(core_key, to)}};
    for (int player = 1; player <= 4; ++player)
        moves.emplace_back(game_input_section(core_key, from, player), game_input_section(core_key, to, player));
    bool moved = false;
    for (const auto &[old_section, new_section] : moves) {
        if (!m_ini.has(old_section) || m_ini.has(new_section)) continue;
        m_ini[new_section] = m_ini.get(old_section);
        m_ini.remove(old_section);
        moved = true;
    }
    if (moved) save();
}

bool AppSettings::get_game_input_flag(const char* core_key, const char* game_id, int player, const std::string &key) const
{
    const std::string sec = game_input_section(core_key, game_id, player);
    if (sec.empty() || !m_ini.has(sec) || !m_ini.get(sec).has(key)) return false;
    try { return std::stoi(m_ini.get(sec).get(key)) != 0; } catch (...) { return false; }
}

void AppSettings::set_game_input_flag(const char* core_key, const char* game_id, int player, const std::string &key, bool on)
{
    const std::string sec = game_input_section(core_key, game_id, player);
    if (sec.empty() || key.empty()) return;
    m_ini[sec][key] = on ? "1" : "0";
    save();
}

int AppSettings::get_game_input_percent(const char* core_key, const char* game_id, int player, const std::string &key) const
{
    const std::string sec = game_input_section(core_key, game_id, player);
    if (sec.empty() || !m_ini.has(sec) || !m_ini.get(sec).has(key)) return 0;
    try { return std::clamp(std::stoi(m_ini.get(sec).get(key)), 0, 95); } catch (...) { return 0; }
}

void AppSettings::set_game_input_percent(const char* core_key, const char* game_id, int player, const std::string &key, int percent)
{
    const std::string sec = game_input_section(core_key, game_id, player);
    if (sec.empty() || key.empty()) return;
    m_ini[sec][key] = std::to_string(std::clamp(percent, 0, 95));
    save();
}

bool AppSettings::get_game_input_invert_y(const char* core_key, const char* game_id, int player) const
{
    std::string sec = game_input_section(core_key, game_id, player);
    if (sec.empty() || !m_ini.has(sec)) return false;
    auto s = m_ini.get(sec);
    if (!s.has("invert_y")) return false;
    try { return std::stoi(s.get("invert_y")) != 0; } catch (...) { return false; }
}

void AppSettings::set_game_input_invert_y(const char* core_key, const char* game_id, int player, bool invert)
{
    std::string sec = game_input_section(core_key, game_id, player);
    if (sec.empty()) return;
    m_ini[sec]["invert_y"] = invert ? "1" : "0";
    save();
}

bool AppSettings::get_game_input_invert_right_y(const char* core_key, const char* game_id, int player) const
{
    std::string sec = game_input_section(core_key, game_id, player);
    if (sec.empty() || !m_ini.has(sec)) return false;
    auto s = m_ini.get(sec);
    if (!s.has("invert_right_y")) return false;
    try { return std::stoi(s.get("invert_right_y")) != 0; } catch (...) { return false; }
}

void AppSettings::set_game_input_invert_right_y(const char* core_key, const char* game_id, int player, bool invert)
{
    std::string sec = game_input_section(core_key, game_id, player);
    if (sec.empty()) return;
    m_ini[sec]["invert_right_y"] = invert ? "1" : "0";
    save();
}

int AppSettings::get_game_input_dead_zone(const char* core_key, const char* game_id, int player, bool right) const
{
    std::string sec = game_input_section(core_key, game_id, player);
    if (sec.empty() || !m_ini.has(sec)) return 0;
    auto s = m_ini.get(sec);
    // dead_zone: the first, both-sticks setting, until a stick has its own.
    const char *key = right ? "dead_zone_right" : "dead_zone_left";
    if (!s.has(key)) key = "dead_zone";
    if (!s.has(key)) return 0;
    try { return std::clamp(std::stoi(s.get(key)), 0, 95); } catch (...) { return 0; }
}

void AppSettings::set_game_input_dead_zone(const char* core_key, const char* game_id, int player, bool right, int percent)
{
    std::string sec = game_input_section(core_key, game_id, player);
    if (sec.empty()) return;
    m_ini[sec][right ? "dead_zone_right" : "dead_zone_left"] = std::to_string(std::clamp(percent, 0, 95));
    save();
}

int AppSettings::get_game_input_trigger_dead_zone(const char* core_key, const char* game_id, int player, bool right) const
{
    std::string sec = game_input_section(core_key, game_id, player);
    if (sec.empty() || !m_ini.has(sec)) return 0;
    auto s = m_ini.get(sec);
    const char *key = right ? "trigger_dead_zone_right" : "trigger_dead_zone_left";
    if (!s.has(key)) return 0;
    try { return std::clamp(std::stoi(s.get(key)), 0, 95); } catch (...) { return 0; }
}

void AppSettings::set_game_input_trigger_dead_zone(const char* core_key, const char* game_id, int player, bool right, int percent)
{
    std::string sec = game_input_section(core_key, game_id, player);
    if (sec.empty()) return;
    m_ini[sec][right ? "trigger_dead_zone_right" : "trigger_dead_zone_left"] = std::to_string(std::clamp(percent, 0, 95));
    save();
}

// --- Keyboard bindings ---

Binding AppSettings::get_input_kbd(const char* core_key, int player, int dbcid) const
{
    return input_get(m_ini, core_key, player, dbcid, "_kbd");
}

void AppSettings::set_input_kbd(const char* core_key, int player, int dbcid, const Binding& b)
{
    ++m_input_revision;
    input_set(m_ini, core_key, player, dbcid, "_kbd", b);
    save();
}

void AppSettings::clear_input_kbd(const char* core_key, int player, int dbcid)
{
    ++m_input_revision;
    input_clear(m_ini, core_key, player, dbcid, "_kbd");
    save();
}

// --- Gamepad bindings ---

Binding AppSettings::get_input_pad(const char* core_key, int player, int dbcid) const
{
    return input_get(m_ini, core_key, player, dbcid, "_pad");
}

void AppSettings::set_input_pad(const char* core_key, int player, int dbcid, const Binding& b)
{
    ++m_input_revision;
    input_set(m_ini, core_key, player, dbcid, "_pad", b);
    save();
}

void AppSettings::clear_input_pad(const char* core_key, int player, int dbcid)
{
    ++m_input_revision;
    input_clear(m_ini, core_key, player, dbcid, "_pad");
    save();
}

// --- Per-system default keyboard bindings for P1 ---

Binding AppSettings::get_default_kbd(const char* core_key, int dbcid) const
{
    if (!core_key || !core_key[0]) return Binding{};

    auto kb = [](ImGuiKey k) { return Binding::make_keyboard(k); };

    // Universal d-pad / meta buttons
    switch (dbcid) {
        case DBCID_co_up:     return kb(ImGuiKey_UpArrow);
        case DBCID_co_down:   return kb(ImGuiKey_DownArrow);
        case DBCID_co_left:   return kb(ImGuiKey_LeftArrow);
        case DBCID_co_right:  return kb(ImGuiKey_RightArrow);
        case DBCID_co_start:  return kb(ImGuiKey_Enter);
        case DBCID_co_select: return kb(ImGuiKey_Tab);
        default: break;
    }

    const bool counter_clockwise = get_setting_int("generic_button_winding", 0) != 0;
    switch (dbcid) {
        case DBCID_co_face_north: return kb(counter_clockwise ? ImGuiKey_S : ImGuiKey_A);
        case DBCID_co_face_east: return kb(counter_clockwise ? ImGuiKey_X : ImGuiKey_S);
        case DBCID_co_face_south: return kb(counter_clockwise ? ImGuiKey_Z : ImGuiKey_X);
        case DBCID_co_face_west: return kb(counter_clockwise ? ImGuiKey_A : ImGuiKey_Z);
        default: break;
    }

    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *mode = catalog.find_core_mode({core_key});
    const core_family_description *family = mode ? catalog.find_core_family_for_mode(mode->id) : nullptr;
    const std::string_view family_id = family ? family->id.value : std::string_view{};

    if (family_id == "game_boy" || family_id == "nes") {
        // fire1=A button (X key), fire2=B button (Z key)
        switch (dbcid) {
            case DBCID_co_fire1: return kb(ImGuiKey_X); // A
            case DBCID_co_fire2: return kb(ImGuiKey_Z); // B
            default: break;
        }
    } else if (family_id == "game_boy_advance") {
        switch (dbcid) {
            case DBCID_co_fire1: return kb(ImGuiKey_Z); // B
            case DBCID_co_fire2: return kb(ImGuiKey_X); // A
            case DBCID_co_shoulder_left: return kb(ImGuiKey_Q);
            case DBCID_co_shoulder_right: return kb(ImGuiKey_W);
            default: break;
        }
    } else if (family_id == "snes") {
        switch (dbcid) {
            case DBCID_co_fire1: return kb(ImGuiKey_X); // A
            case DBCID_co_fire2: return kb(ImGuiKey_Z); // B
            case DBCID_co_fire3: return kb(ImGuiKey_S); // X
            case DBCID_co_fire4: return kb(ImGuiKey_A); // Y
            case DBCID_co_shoulder_left: return kb(ImGuiKey_Q);
            case DBCID_co_shoulder_right: return kb(ImGuiKey_W);
            default: break;
        }
    } else if (family_id == "genesis") {
        switch (dbcid) {
            case DBCID_co_fire1: return kb(ImGuiKey_Z); // A
            case DBCID_co_fire2: return kb(ImGuiKey_X); // B
            case DBCID_co_fire3: return kb(ImGuiKey_C); // C
            case DBCID_co_fire4: return kb(ImGuiKey_A); // X
            case DBCID_co_fire5: return kb(ImGuiKey_S); // Y
            case DBCID_co_fire6: return kb(ImGuiKey_D); // Z
            default: break;
        }
    } else if (family_id == "sega_8bit") {
        switch (dbcid) {
            case DBCID_co_fire1: return kb(ImGuiKey_Z);
            case DBCID_co_fire2: return kb(ImGuiKey_X);
            default: break;
        }
    } else if (family_id == "pv1000") {
        switch (dbcid) {
            case DBCID_co_fire1: return kb(ImGuiKey_X);
            case DBCID_co_fire2: return kb(ImGuiKey_Z);
            default: break;
        }
    } else if (family_id == "tg16") {
        switch (dbcid) {
            case DBCID_co_fire1: return kb(ImGuiKey_X);
            case DBCID_co_fire2: return kb(ImGuiKey_Z);
            default: break;
        }
    } else if (family_id == "atari_2600") {
        switch (dbcid) {
            case DBCID_co_fire1: return kb(ImGuiKey_Z); // fire
            default: break;
        }
    } else if (family_id == "ngp") {
        switch (dbcid) {
            case DBCID_co_fire1: return kb(ImGuiKey_Z); // A
            case DBCID_co_fire2: return kb(ImGuiKey_X); // B
            default: break;
        }
    } else if (family_id == "neogeo") {
        switch (dbcid) {
            case DBCID_co_fire1: return kb(ImGuiKey_Z); // A
            case DBCID_co_fire2: return kb(ImGuiKey_X); // B
            case DBCID_co_fire3: return kb(ImGuiKey_A); // C
            case DBCID_co_fire4: return kb(ImGuiKey_S); // D
            default: break;
        }
    } else if (family_id == "dreamcast") {
        // fire1=A(Z), fire2=B(X), fire4=X(A), fire5=Y(S), L(Q), R(W)
        switch (dbcid) {
            case DBCID_co_fire1: return kb(ImGuiKey_Z); // A
            case DBCID_co_fire2: return kb(ImGuiKey_X); // B
            case DBCID_co_fire4: return kb(ImGuiKey_A); // X
            case DBCID_co_fire5: return kb(ImGuiKey_S); // Y
            case DBCID_co_shoulder_left: return kb(ImGuiKey_Q);
            case DBCID_co_shoulder_right: return kb(ImGuiKey_W);
            default: break;
        }
    } else if (family_id == "playstation") {
        // fire1=square(Z), fire2=cross(X), fire4=triangle(A), fire5=circle(S)
        // L1(Q), R1(W), L2(1), R2(2)
        switch (dbcid) {
            case DBCID_co_fire1:           return kb(ImGuiKey_Z); // square
            case DBCID_co_fire2:           return kb(ImGuiKey_X); // cross
            case DBCID_co_fire4:           return kb(ImGuiKey_A); // triangle
            case DBCID_co_fire5:           return kb(ImGuiKey_S); // circle
            case DBCID_co_shoulder_left:   return kb(ImGuiKey_Q); // L1
            case DBCID_co_shoulder_right:  return kb(ImGuiKey_W); // R1
            case DBCID_co_shoulder_left2:  return kb(ImGuiKey_1); // L2
            case DBCID_co_shoulder_right2: return kb(ImGuiKey_2); // R2
            default: break;
        }
    } else if (family_id == "nintendo_ds") {
        switch (dbcid) {
            case DBCID_co_fire1: return kb(ImGuiKey_Z); // B
            case DBCID_co_fire2: return kb(ImGuiKey_X); // A
            case DBCID_co_fire3: return kb(ImGuiKey_A); // Y
            case DBCID_co_fire4: return kb(ImGuiKey_S); // X
            case DBCID_co_shoulder_left: return kb(ImGuiKey_Q);
            case DBCID_co_shoulder_right: return kb(ImGuiKey_W);
            default: break;
        }
    } else {
        // Sensible defaults for newly cataloged controller families that do
        // not need a positional override.
        switch (dbcid) {
            case DBCID_co_fire1: return kb(ImGuiKey_Z);
            case DBCID_co_fire2: return kb(ImGuiKey_X);
            case DBCID_co_fire3: return kb(ImGuiKey_C);
            case DBCID_co_fire4: return kb(ImGuiKey_A);
            case DBCID_co_fire5: return kb(ImGuiKey_S);
            case DBCID_co_fire6: return kb(ImGuiKey_D);
            case DBCID_co_shoulder_left: return kb(ImGuiKey_Q);
            case DBCID_co_shoulder_right: return kb(ImGuiKey_W);
            case DBCID_co_shoulder_left2: return kb(ImGuiKey_1);
            case DBCID_co_shoulder_right2: return kb(ImGuiKey_2);
            default: break;
        }
    }

    return Binding{};
}

Binding AppSettings::effective_input_kbd(const char* core_key, int player, int dbcid) const
{
    Binding custom = get_input_kbd(core_key, player, dbcid);
    if (!custom.is_none()) return custom;
    if (player == 1) return get_default_kbd(core_key, dbcid);
    return Binding{};
}

// ---------------------------------------------------------------------------
// Chassis button hotkeys  (INI section: [chassis.{core_key}])
// ---------------------------------------------------------------------------

const char* AppSettings::chassis_dbcid_ini_key(JKEYS dbcid)
{
    switch (dbcid) {
        case DBCID_ch_pause:       return "pause";
        case DBCID_ch_diff_left:   return "diff_left";
        case DBCID_ch_diff_right:  return "diff_right";
        case DBCID_ch_color: return "color";
        case DBCID_ch_game_select: return "game_select";
        default:                   return nullptr;
    }
}

Binding AppSettings::get_default_chassis_hotkey(const char* core_key, JKEYS dbcid)
{
    if (!core_key || !core_key[0]) return Binding{};
    std::string ck(core_key);
    auto kb = [](ImGuiKey k) { return Binding::make_keyboard(k); };

    if (ck == "atari_2600.ntsc" || ck == "atari_2600.pal") {
        if (dbcid == DBCID_ch_diff_left)   return kb(ImGuiKey_B);
        if (dbcid == DBCID_ch_diff_right)  return kb(ImGuiKey_N);
        if (dbcid == DBCID_ch_color) return kb(ImGuiKey_C);
        if (dbcid == DBCID_ch_game_select) return kb(ImGuiKey_M);
    }
    return Binding{};
}

Binding AppSettings::get_chassis_hotkey(const char* core_key, JKEYS dbcid) const
{
    if (!core_key || !core_key[0]) return Binding{};
    const char* ikey = chassis_dbcid_ini_key(dbcid);
    if (!ikey) return Binding{};
    std::string sec = std::string("chassis.") + core_key;
    if (!m_ini.has(sec)) return Binding{};
    auto s = m_ini.get(sec);
    if (!s.has(ikey)) return Binding{};
    return Binding::from_ini(s.get(ikey));
}

void AppSettings::set_chassis_hotkey(const char* core_key, JKEYS dbcid, const Binding& b)
{
    if (!core_key || !core_key[0]) return;
    const char* ikey = chassis_dbcid_ini_key(dbcid);
    if (!ikey) return;
    m_ini[std::string("chassis.") + core_key][ikey] = b.to_ini();
    save();
}

void AppSettings::clear_chassis_hotkey(const char* core_key, JKEYS dbcid)
{
    if (!core_key || !core_key[0]) return;
    const char* ikey = chassis_dbcid_ini_key(dbcid);
    if (!ikey) return;
    std::string sec = std::string("chassis.") + core_key;
    if (m_ini.has(sec)) m_ini[sec].remove(ikey);
    save();
}

Binding AppSettings::effective_chassis_hotkey(const char* core_key, JKEYS dbcid) const
{
    Binding custom = get_chassis_hotkey(core_key, dbcid);
    if (!custom.is_none()) return custom;
    return get_default_chassis_hotkey(core_key, dbcid);
}

// ---------------------------------------------------------------------------
// Per-core options  (INI section: [core_opts.{core_key}])
// ---------------------------------------------------------------------------

i32 AppSettings::get_core_option(const char* core_key, const char* opt_key, i32 default_val) const
{
    if (!core_key || !core_key[0] || !opt_key || !opt_key[0]) return default_val;
    std::string sec = std::string("core_opts.") + core_key;
    if (!m_ini.has(sec)) return default_val;
    auto s = m_ini.get(sec);
    if (!s.has(opt_key)) return default_val;
    try { return static_cast<i32>(std::stoi(s.get(opt_key))); } catch (...) { return default_val; }
}

void AppSettings::set_core_option(const char* core_key, const char* opt_key, i32 value)
{
    if (!core_key || !core_key[0] || !opt_key || !opt_key[0]) return;
    m_transient_shadow.erase({std::string("core_opts.") + core_key, opt_key});
    m_ini[std::string("core_opts.") + core_key][opt_key] = std::to_string((int)value);
    save();
}

void AppSettings::clear_core_option(const char* core_key, const char* opt_key)
{
    if (!core_key || !core_key[0] || !opt_key || !opt_key[0]) return;
    const std::string sec = std::string("core_opts.") + core_key;
    m_transient_shadow.erase({sec, opt_key});
    if (!m_ini.has(sec) || !m_ini[sec].has(opt_key)) return;
    m_ini[sec].remove(opt_key);
    save();
}

void AppSettings::set_core_option_transient(
        const char* core_key, const char* opt_key, i32 value)
{
    if (!core_key || !core_key[0] || !opt_key || !opt_key[0]) return;
    shadow_transient(std::string("core_opts.") + core_key, opt_key);
    m_ini[std::string("core_opts.") + core_key][opt_key]
            = std::to_string(static_cast<int>(value));
}

std::string AppSettings::get_core_option_str(const char* core_key, const char* opt_key, const char* default_val) const
{
    if (!core_key || !core_key[0] || !opt_key || !opt_key[0]) return default_val ? default_val : "";
    std::string sec = std::string("core_opts.") + core_key;
    if (!m_ini.has(sec)) return default_val ? default_val : "";
    auto s = m_ini.get(sec);
    if (!s.has(opt_key)) return default_val ? default_val : "";
    return s.get(opt_key);
}

bool AppSettings::core_option_set(const char* core_key, const char* opt_key) const
{
    if (!core_key || !core_key[0] || !opt_key || !opt_key[0]) return false;
    const std::string sec = std::string("core_opts.") + core_key;
    return m_ini.has(sec) && m_ini.get(sec).has(opt_key);
}

void AppSettings::set_core_option_str(const char* core_key, const char* opt_key, const char* value)
{
    if (!core_key || !core_key[0] || !opt_key || !opt_key[0]) return;
    if (m_transient_session) {
        shadow_transient(std::string("core_opts.") + core_key, opt_key);
        m_ini[std::string("core_opts.") + core_key][opt_key] = value ? value : "";
        return;
    }
    m_transient_shadow.erase({std::string("core_opts.") + core_key, opt_key});
    m_ini[std::string("core_opts.") + core_key][opt_key] = value ? value : "";
    save();
}

bool AppSettings::get_machine_construction_request(
        jsm::systems system, machine_construction_request &request,
        configuration_error &error) const
{
    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *mode = catalog.find_core_mode(system);
    if (!mode)
        return settings_configuration_fail(
                error, CFE_unknown_mode, {},
                "system has no registered core mode");
    const core_family_description *family =
            catalog.find_core_family_for_mode(mode->id);
    if (!family)
        return settings_configuration_fail(
                error, CFE_unknown_family, mode->id.value,
                "core mode has no registered family");
    return read_machine_request(
            m_ini, *family, *mode, machine_section(mode->id.value),
            request, error);
}

bool AppSettings::set_machine_configuration_value(
        jsm::systems system, const char *field_id, const char *value,
        configuration_error &error)
{
    machine_construction_request current;
    if (!get_machine_construction_request(system, current, error)) return false;
    configuration_assignment replacement;
    if (!make_configuration_assignment(
                *current.mode, {field_id ? field_id : ""},
                value ? value : "", replacement, error))
        return false;
    std::vector<configuration_assignment> assignments =
            configuration_assignments_from_resolved(current.configuration);
    bool replaced = false;
    for (configuration_assignment &assignment : assignments) {
        if (assignment.field_id != replacement.field_id) continue;
        assignment = replacement;
        replaced = true;
        break;
    }
    if (!replaced) assignments.push_back(std::move(replacement));

    machine_construction_request updated;
    if (!make_machine_construction_request(
                get_hardware_catalog(), current.family->id, current.mode->id,
                assignments, updated, error))
        return false;
    write_machine_request(
            m_ini, machine_section(updated.mode->id.value), updated);
    save();
    return true;
}

std::string AppSettings::get_resource_binding_path(jsm::systems system, const char *slot_id) const {
    if (!slot_id || !slot_id[0]) return {};
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode || !get_hardware_catalog().find_launch_resource(*mode, {slot_id})) return {};
    const std::string section = resource_section(mode->id.value);
    if (!m_ini.has(section) || !m_ini.get(section).has(slot_id)) return {};
    return resolved_path(m_ini.get(section).get(slot_id));
}

bool AppSettings::set_resource_binding_path(jsm::systems system, const char *slot_id, const char *path) {
    if (!slot_id || !slot_id[0]) return false;
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode || !get_hardware_catalog().find_launch_resource(*mode, {slot_id})) return false;
    const std::string section = resource_section(mode->id.value);
    if (!path || !path[0]) {
        if (m_ini.has(section)) m_ini[section].remove(slot_id);
    } else {
        m_ini[section][slot_id] = stored_path(path);
    }
    save();
    return true;
}

bool AppSettings::reset_machine_configuration(jsm::systems system, configuration_error &error)
{
    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *mode = catalog.find_core_mode(system);
    const core_family_description *family = mode ? catalog.find_core_family_for_mode(mode->id) : nullptr;
    if (!mode || !family)
        return settings_configuration_fail(error, CFE_unknown_mode, {}, "system has no registered core mode");
    machine_construction_request request;
    if (!make_machine_construction_request(catalog, family->id, mode->id, {}, request, error)) return false;
    write_machine_request(m_ini, machine_section(mode->id.value), request);
    save();
    return true;
}

void AppSettings::save_machine_profile(
        jsm::systems system, const char *name)
{
    if (!name || !name[0]) return;
    configuration_error error;
    machine_construction_request request;
    if (!get_machine_construction_request(
                system, request, error))
        return;
    write_machine_request(
            m_ini,
            machine_profile_section(request.mode->id.value, name),
            request);
    save();
}

void AppSettings::load_machine_profile(
        jsm::systems system, const char *name)
{
    if (!name || !name[0]) return;
    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *mode =
            catalog.find_core_mode(system);
    if (!mode) return;
    const core_family_description *family =
            catalog.find_core_family_for_mode(mode->id);
    if (!family) return;
    machine_construction_request request;
    configuration_error error;
    if (!read_machine_request(
                m_ini, *family, *mode,
                machine_profile_section(mode->id.value, name),
                request, error))
        return;
    write_machine_request(
            m_ini, machine_section(mode->id.value), request);
    save();
}

void AppSettings::delete_machine_profile(
        jsm::systems system, const char *name)
{
    if (!name || !name[0] || is_default_profile_name(name)) return;
    const core_mode_description *mode =
            get_hardware_catalog().find_core_mode(system);
    if (!mode) return;
    m_ini.remove(machine_profile_section(mode->id.value, name));
    save();
}

std::vector<std::string> AppSettings::list_machine_profiles(
        jsm::systems system) const
{
    const core_mode_description *mode =
            get_hardware_catalog().find_core_mode(system);
    if (!mode) return {};
    const std::string prefix =
            machine_profile_section(mode->id.value, "");
    std::vector<std::string> profiles;
    for (const auto &section : m_ini)
        if (section.first.rfind(prefix, 0) == 0)
            profiles.push_back(section.first.substr(prefix.size()));
    for (std::string &name : profiles)
        if (is_default_profile_name(name)) name = "Default";
    return profiles;
}

std::string AppSettings::get_selected_peripheral_profile(jsm::systems system) const {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode) return "Default";
    const std::string section = peripheral_section(mode->id.value);
    if (!m_ini.has(section) || !m_ini.get(section).has("selected")) return "Default";
    const std::string selected = m_ini.get(section).get("selected");
    return selected.empty() ? "Default" : selected;
}

std::string AppSettings::get_selected_peripheral_profile(jsm::systems system, std::string_view game_id) const {
    if (game_id.empty()) return get_selected_peripheral_profile(system);
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode) return get_selected_peripheral_profile(system);
    const std::string section = peripheral_section(mode->id.value) + ".games";
    const std::string key = peripheral_game_selection_key(game_id);
    if (!m_ini.has(section) || !m_ini.get(section).has(key)) return get_selected_peripheral_profile(system);
    const std::string selected = m_ini.get(section).get(key);
    return selected.empty() ? get_selected_peripheral_profile(system) : selected;
}

bool AppSettings::has_game_peripheral_profile_selection(jsm::systems system, std::string_view game_id) const {
    if (game_id.empty()) return false;
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode) return false;
    const std::string section = peripheral_section(mode->id.value) + ".games";
    return m_ini.has(section) && m_ini.get(section).has(peripheral_game_selection_key(game_id));
}

bool AppSettings::get_peripheral_profile(jsm::systems system, peripheral_profile &profile) const {
    return get_peripheral_profile(system, get_selected_peripheral_profile(system).c_str(), profile);
}

bool AppSettings::get_peripheral_profile(jsm::systems system, std::string_view game_id,
    peripheral_profile &profile) const {
    const std::string selected = get_selected_peripheral_profile(system, game_id);
    return get_peripheral_profile(system, selected.c_str(), profile);
}

bool AppSettings::get_peripheral_profile(jsm::systems system, const char *name, peripheral_profile &profile) const {
    profile.entries.clear();
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode || !name || !name[0]) return false;
    const std::string section = peripheral_profile_section(mode->id.value, name);
    if (!m_ini.has(section)) return false;
    for (const auto &value : m_ini.get(section))
        profile.entries.push_back({
            .port_path = value.first,
            .device_type_id = value.second == "none" ? std::string{} : value.second,
        });
    return !profile.entries.empty();
}

void AppSettings::set_selected_peripheral_profile(jsm::systems system, const char *name) {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode || !name || !name[0]) return;
    m_ini[peripheral_section(mode->id.value)]["selected"] = name;
    save();
}

void AppSettings::set_selected_peripheral_profile(jsm::systems system, const char *name, std::string_view game_id) {
    if (game_id.empty()) {
        set_selected_peripheral_profile(system, name);
        return;
    }
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode || !name || !name[0]) return;
    const std::string section = peripheral_section(mode->id.value) + ".games";
    m_ini[section][peripheral_game_selection_key(game_id)] = name;
    save();
}

void AppSettings::clear_game_peripheral_profile_selection(jsm::systems system, std::string_view game_id) {
    if (game_id.empty()) return;
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode) return;
    const std::string section = peripheral_section(mode->id.value) + ".games";
    if (m_ini.has(section)) m_ini[section].remove(peripheral_game_selection_key(game_id));
    save();
}

void AppSettings::save_peripheral_profile(jsm::systems system, const char *name, const peripheral_profile &profile) {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode || !name || !name[0]) return;
    write_peripheral_profile(m_ini, peripheral_profile_section(mode->id.value, name), profile);
    save();
}

void AppSettings::set_peripheral_profile(jsm::systems system, const peripheral_profile &profile) {
    save_peripheral_profile(system, get_selected_peripheral_profile(system).c_str(), profile);
}

static std::string game_port_layout_section(std::string_view mode_id, std::string_view game_key) {
    return peripheral_section(mode_id) + ".game." + peripheral_game_selection_key(game_key);
}

bool AppSettings::get_game_port_layout(jsm::systems system, std::string_view game_key,
    peripheral_profile &profile) const {
    profile.entries.clear();
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode || game_key.empty()) return false;
    const std::string section = game_port_layout_section(mode->id.value, game_key);
    if (!m_ini.has(section)) return false;
    for (const auto &value : m_ini.get(section))
        profile.entries.push_back({
            .port_path = value.first,
            .device_type_id = value.second == "none" ? std::string{} : value.second,
        });
    return !profile.entries.empty();
}

bool AppSettings::has_game_port_layout(jsm::systems system, std::string_view game_key) const {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    return mode && !game_key.empty() && m_ini.has(game_port_layout_section(mode->id.value, game_key));
}

void AppSettings::save_game_port_layout(jsm::systems system, std::string_view game_key,
    const peripheral_profile &profile) {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode || game_key.empty()) return;
    write_peripheral_profile(m_ini, game_port_layout_section(mode->id.value, game_key), profile);
    save();
}

void AppSettings::delete_game_port_layout(jsm::systems system, std::string_view game_key) {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode || game_key.empty()) return;
    ++m_input_revision;
    m_ini.remove(game_port_layout_section(mode->id.value, game_key));
    const std::string mouse = peripheral_section(mode->id.value) + ".game_mouse";
    if (m_ini.has(mouse)) m_ini[mouse].remove(peripheral_game_selection_key(game_key));
    const std::string microphone = peripheral_section(mode->id.value) + ".game_microphone";
    if (m_ini.has(microphone)) m_ini[microphone].remove(peripheral_game_selection_key(game_key));
    save();
}

bool AppSettings::get_game_microphone_removed(jsm::systems system, std::string_view game_key) const {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode || game_key.empty()) return false;
    const std::string section = peripheral_section(mode->id.value) + ".game_microphone";
    const std::string key = peripheral_game_selection_key(game_key);
    return m_ini.has(section) && m_ini.get(section).has(key) && m_ini.get(section).get(key) == "none";
}

void AppSettings::set_game_microphone_removed(jsm::systems system, std::string_view game_key, bool removed) {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode || game_key.empty() || get_game_microphone_removed(system, game_key) == removed) return;
    const std::string section = peripheral_section(mode->id.value) + ".game_microphone";
    if (removed) m_ini[section][peripheral_game_selection_key(game_key)] = "none";
    else if (m_ini.has(section)) m_ini[section].remove(peripheral_game_selection_key(game_key));
    save();
}

int AppSettings::get_game_mouse_port(jsm::systems system, std::string_view game_key) const {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode || game_key.empty()) return -1;
    const std::string section = peripheral_section(mode->id.value) + ".game_mouse";
    const std::string key = peripheral_game_selection_key(game_key);
    if (!m_ini.has(section) || !m_ini.get(section).has(key)) return -1;
    const int port = atoi(m_ini.get(section).get(key).c_str());
    return port >= 0 && port <= 4 ? port : -1;
}

void AppSettings::set_game_mouse_port(jsm::systems system, std::string_view game_key, int port) {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode || game_key.empty() || port < 0 || port > 4) return;
    ++m_input_revision;
    m_ini[peripheral_section(mode->id.value) + ".game_mouse"][peripheral_game_selection_key(game_key)] =
        std::to_string(port);
    save();
}

void AppSettings::delete_peripheral_profile(jsm::systems system, const char *name) {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode || !name || !name[0] || std::strcmp(name, "Default") == 0) return;
    m_ini.remove(peripheral_profile_section(mode->id.value, name));
    if (get_selected_peripheral_profile(system) == name)
        m_ini[peripheral_section(mode->id.value)]["selected"] = "Default";
    const std::string game_section = peripheral_section(mode->id.value) + ".games";
    if (m_ini.has(game_section)) {
        std::vector<std::string> remove;
        for (const auto &selection : m_ini.get(game_section))
            if (selection.second == name) remove.push_back(selection.first);
        for (const std::string &key : remove) m_ini[game_section].remove(key);
    }
    save();
}

std::vector<std::string> AppSettings::list_peripheral_profiles(jsm::systems system) const {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(system);
    if (!mode) return {};
    const std::string prefix = peripheral_profile_section(mode->id.value, "");
    std::vector<std::string> profiles;
    for (const auto &section : m_ini)
        if (section.first.rfind(prefix, 0) == 0) profiles.push_back(section.first.substr(prefix.size()));
    bool have_default = false;
    for (std::string &name : profiles)
        if (is_default_profile_name(name)) { name = "Default"; have_default = true; }
    if (!have_default) profiles.insert(profiles.begin(), "Default");
    return profiles;
}

bool AppSettings::get_development_mode_enabled(const char *mode_id) const
{
    if (!mode_id || !mode_id[0] || !m_ini.has("development_modes"))
        return false;
    auto values = m_ini.get("development_modes");
    if (!values.has(mode_id)) return false;
    return values.get(mode_id) == "1";
}

void AppSettings::set_development_mode_enabled(
        const char *mode_id, bool enabled)
{
    if (!mode_id || !mode_id[0]) return;
    m_ini["development_modes"][mode_id] = enabled ? "1" : "0";
    save();
}

std::optional<bool> AppSettings::get_system_choice(std::string_view family_id) const
{
    if (family_id.empty() || !m_ini.has("systems")) return std::nullopt;
    const std::string key(family_id);
    auto values = m_ini.get("systems");
    if (!values.has(key)) return std::nullopt;
    return values.get(key) != "0";
}

void AppSettings::set_system_enabled(std::string_view family_id, bool enabled)
{
    set_systems_enabled({{std::string(family_id), enabled}});
}

void AppSettings::set_systems_enabled(const std::vector<std::pair<std::string, bool>> &choices)
{
    for (const auto &[family_id, enabled] : choices)
        if (!family_id.empty()) m_ini["systems"][family_id] = enabled ? "1" : "0";
    ++m_systems_revision;
    save();
}

bool AppSettings::get_development_hardware_enabled(const char *hardware_id) const
{
    if (!hardware_id || !hardware_id[0] || !m_ini.has("development_hardware"))
        return false;
    auto values = m_ini.get("development_hardware");
    if (!values.has(hardware_id)) return false;
    return values.get(hardware_id) == "1";
}

void AppSettings::set_development_hardware_enabled(
        const char *hardware_id, bool enabled)
{
    if (!hardware_id || !hardware_id[0]) return;
    m_ini["development_hardware"][hardware_id] = enabled ? "1" : "0";
    save();
}

// Device -> player assignment

int AppSettings::get_kbd_player(const char* core_key) const
{
    if (!core_key || !core_key[0]) return 1;
    std::string sec = std::string("input.") + core_key + ".devices";
    if (!m_ini.has(sec)) return 1;
    auto s = m_ini.get(sec);
    if (!s.has("kbd_player")) return 1;
    int v = atoi(s.get("kbd_player").c_str());
    return (v >= 0 && v <= 4) ? v : 1;
}

void AppSettings::set_kbd_player(const char* core_key, int player)
{
    ++m_input_revision;
    if (!core_key || !core_key[0] || player < 0 || player > 4) return;
    std::string sec = std::string("input.") + core_key + ".devices";
    m_ini[sec]["kbd_player"] = std::to_string(player);
    save();
}

int AppSettings::get_pad_player(const char* core_key, int pad_index) const
{
    int def = (pad_index >= 0 && pad_index < 4) ? pad_index + 1 : 0; // pad i -> player i+1
    if (!core_key || !core_key[0] || pad_index < 0) return def;
    std::string sec = std::string("input.") + core_key + ".devices";
    std::string key = std::string("pad") + std::to_string(pad_index) + "_player";
    if (!m_ini.has(sec)) return def;
    auto s = m_ini.get(sec);
    if (!s.has(key)) return def;
    int v = atoi(s.get(key).c_str());
    return (v >= 0 && v <= 4) ? v : def;
}

int AppSettings::get_mouse_port(const char* core_key) const
{
    if (!core_key || !core_key[0]) return -1;
    const std::string sec = std::string("input.") + core_key + ".devices";
    if (!m_ini.has(sec)) return -1;
    auto s = m_ini.get(sec);
    if (!s.has("mouse_port")) return -1;
    const int v = atoi(s.get("mouse_port").c_str());
    return v >= 0 && v <= 4 ? v : -1;
}

void AppSettings::set_mouse_port(const char* core_key, int port)
{
    ++m_input_revision;
    if (!core_key || !core_key[0] || port < 0 || port > 4) return;
    m_ini[std::string("input.") + core_key + ".devices"]["mouse_port"] = std::to_string(port);
    save();
}

bool AppSettings::has_pad_player(const char* core_key, int pad_index) const
{
    if (!core_key || !core_key[0] || pad_index < 0) return false;
    const std::string sec = std::string("input.") + core_key + ".devices";
    return m_ini.has(sec) && m_ini.get(sec).has(std::string("pad") + std::to_string(pad_index) + "_player");
}

void AppSettings::set_pad_player(const char* core_key, int pad_index, int player)
{
    ++m_input_revision;
    if (!core_key || !core_key[0] || pad_index < 0 || player < 0 || player > 4) return;
    std::string sec = std::string("input.") + core_key + ".devices";
    std::string key = std::string("pad") + std::to_string(pad_index) + "_player";
    m_ini[sec][key] = std::to_string(player);
    save();
}
