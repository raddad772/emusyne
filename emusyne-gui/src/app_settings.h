#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <optional>
#include <map>
#include <utility>
#include <vector>
#include "helpers/enums.h"
#include "helpers/int.h"
#include "helpers/physical_io.h"
#include "helpers/hardware_configuration.h"
#include "helpers/hardware_session.h"
#include "mini/ini.h"
#include "keybinding.h"

struct RecentEntry {
    std::string cli_name;
    std::string path;
    jsm::systems system;
};

struct RecentMachineEntry {
    std::string path;
};

// A light gun's body buttons ([hotkeys] keys) and the mouse button each takes while unbound (ImGui's numbering:
// 0 left, 1 right, 2 middle; -1 none). Right is Reload: IR guns (AimTrak, Wiimote) send a right click for a shot
// off the screen.
struct lightgun_button { const char *key, *label; int default_mouse; const char *default_name; };
inline constexpr lightgun_button lightgun_buttons[] = {
    {"lg_trigger", "Trigger (A)", 0, "the left mouse button"},
    {"lg_start", "Start", 2, "the middle mouse button"},
    {"lg_b", "B", -1, "none"},
    {"lg_reload", "Reload (off-screen shot)", 1, "the right mouse button"},
};
// The white frame around the game's picture while a light gun is connected ([settings] lightgun_border): its
// thickness as a share of the picture's height, Off first.
inline constexpr const char *lightgun_border_names[] = {"Off", "Thin", "Medium", "Thick"};
inline constexpr float lightgun_border_shares[] = {0.0f, 0.02f, 0.04f, 0.06f};

class AppSettings {
public:
    void load();
    void save();
    void ensure_defaults();

    // Profile mode: where settings + data live. Installed = the per-OS user dir; Portable = the program's own
    // folder (on a Mac, the one Emusyne.app is in). Resolved on first launch (see application.cpp
    // do_setup_onstart). ini_path() (and thus load/save) follows the chosen mode.
    enum class ProfileMode { Installed, Portable };
    void set_profile_mode(ProfileMode m);
    [[nodiscard]] ProfileMode profile_mode() const { return m_mode; }
    [[nodiscard]] std::string installed_ini_path() const; // per-OS user dir (APPDATA / App Support / XDG)
    // <the program's folder>/emusyne-emu.ini; while there is none there, one an earlier version kept in the
    // working directory.
    [[nodiscard]] std::string portable_ini_path() const;
    // A new portable profile's saves folder: beside its ini.
    [[nodiscard]] std::string portable_saves_dir() const;
    // Settings > General: the settings move to the other place (the ini written there). A profile leaving the
    // portable place renames its ini aside (.was-portable), as a portable ini is the one found first at start.
    // The saves stay where they are (saves_dir names their folder), unless copy_saves: then they are copied to
    // the new place's folder (portable: portable_saves_dir; installed: the default), files already there kept.
    bool move_profile(ProfileMode to, bool copy_saves, std::string &error);

    std::string get_last_dir(jsm::systems sys) const;
    void set_last_dir(jsm::systems sys, const char* dir);

    std::string get_bios_dir(const char* slug) const;
    void set_bios_dir(const char* slug, const char* dir);
    // One firmware file's own location, by its set's folder id and its catalog name: a loose file's path,
    // or a zip's path and the member in it (member empty for a loose file). An empty path clears it.
    // INI: [bios_files.<slug>] "<file name> = <path>", "<file name>|member = <member>".
    std::string get_bios_file(const char *slug, std::string_view filename, std::string *member = nullptr) const;
    void set_bios_file(const char *slug, std::string_view filename, const char *path, const char *member = nullptr);

    std::string get_slot_rom_path(jsm::systems sys, int slot) const;
    void        set_slot_rom_path(jsm::systems sys, int slot, const char* path);

    const std::vector<RecentEntry>& get_recent() const { return recent_entries; }
    void push_recent(jsm::systems sys, const char* path);
    const std::vector<RecentMachineEntry>& get_recent_machines() const { return recent_machine_entries; }
    void push_recent_machine(const char *path);
    void clear_recent();
    int get_recent_limit() const;
    void set_recent_limit(int limit);

    // What ran last, for the console interface's "Last used" order: the systems (family ids) and the games
    // (their files, a saved machine's own), the most recent first. A launch from either interface notes
    // its system and its game (none for a system started without one). INI: [used_systems], [used_games].
    const std::vector<std::string> &get_used_systems() const { return used_systems; }
    const std::vector<std::string> &get_used_games() const { return used_games; }
    void note_used(jsm::systems sys, const char *path);
    // The console interface's favorites: systems (family ids) and games (files), the newest first. INI:
    // [favorite_systems], [favorite_games].
    const std::vector<std::string> &get_favorite_systems() const { return favorite_systems; }
    const std::vector<std::string> &get_favorite_games() const { return favorite_games; }
    void set_favorite_system(const std::string &family_id, bool favorite);
    void set_favorite_game(const char *path, bool favorite);
    // Changes whenever the used or favorite lists do.
    [[nodiscard]] u32 usage_stamp() const { return m_usage_stamp; }
    // A game's file as those lists hold it (the same file the same way, however it was reached).
    static std::string usage_path(const char *path);
    // A path as a portable profile's ini keeps it: relative to the ini's folder when it is inside it, so a moved or
    // renamed install still finds it; any other path (and every path of an installed profile) as it is.
    [[nodiscard]] std::string stored_path(const std::string &path) const;
    // A path the ini keeps, as a file path: a relative one is in the ini's folder.
    [[nodiscard]] std::string resolved_path(const std::string &stored) const;

    // Save state slot (0-9, per core)
    int  get_state_slot(const char* core_key) const;
    void set_state_slot(const char* core_key, int slot);

    // Global saves folder as set (empty = not chosen)
    std::string get_saves_dir() const;
    // The saves folder in use: the one chosen, else beside a portable profile's settings, else Documents/saves.
    std::string saves_dir_in_use() const;
    void        set_saves_dir(const char* dir);
    void        set_saves_dir_transient(const char* dir);

    // Global defaults for save-location / SRAM behaviour
    bool get_states_in_saves_dir_global() const;
    void set_states_in_saves_dir_global(bool v);
    bool get_sram_in_saves_dir_global() const;
    void set_sram_in_saves_dir_global(bool v);
    bool get_restore_persistent_stores_from_state_global() const;
    void set_restore_persistent_stores_from_state_global(bool v);

    // Per-core overrides (only stored when user explicitly deviates from global)
    bool has_states_in_saves_dir_override(const char* core_key) const;
    bool get_states_in_saves_dir(const char* core_key) const;   // override value only
    void set_states_in_saves_dir(const char* core_key, bool v); // sets override
    void clear_states_in_saves_dir(const char* core_key);       // removes override

    bool has_sram_in_saves_dir_override(const char* core_key) const;
    bool get_sram_in_saves_dir(const char* core_key) const;
    void set_sram_in_saves_dir(const char* core_key, bool v);
    void clear_sram_in_saves_dir(const char* core_key);

    bool has_restore_persistent_stores_from_state_override(const char *core_key) const;
    bool get_restore_persistent_stores_from_state(const char *core_key) const;
    void set_restore_persistent_stores_from_state(const char *core_key, bool v);
    void clear_restore_persistent_stores_from_state(const char *core_key);

    // Effective values — per-core override if set, else global default
    bool effective_states_in_saves_dir(const char* core_key) const;
    bool effective_sram_in_saves_dir(const char* core_key) const;
    bool effective_restore_persistent_stores_from_state(const char *core_key) const;

    // On-boot action (what happens automatically after a game is loaded)
    // 0 = Play Game (default), 1 = Load Most Recent Save, 2 = Pause
    enum OnBootAction { OnBoot_Play = 0, OnBoot_LoadRecent = 1, OnBoot_Pause = 2 };
    OnBootAction get_on_boot_action() const;
    void         set_on_boot_action(OnBootAction a);

    // Fast-forward speed (expressed as %, 200 = 2x, 800 = 8x, etc.)
    int  get_ff_speed_global() const;
    void set_ff_speed_global(int pct);
    int  get_ff_speed_core(const char* core_key) const; // 0 = use global
    void set_ff_speed_core(const char* core_key, int pct);
    void clear_ff_speed_core(const char* core_key);
    int  effective_ff_speed(const char* core_key) const;

    // Persistent-store (SRAM/NVRAM) disk-flush pacing. Interval is the minimum gap between
    // periodic flushes while running; auto-sync-on-pause flushes on the play->pause transition.
    int get_persistent_store_sync_interval_ms() const;
    void set_persistent_store_sync_interval_ms(int ms);
    bool get_persistent_store_sync_on_pause() const;
    void set_persistent_store_sync_on_pause(bool v);

    // PC compatibility policy (INI: [compatibility]). This is deliberately
    // construction-time state: the x87 bank representation cannot change under
    // already-compiled native blocks.
    std::string get_x87_note_publication() const;
    void set_x87_note_publication(const char* value);

    // RTC: default clock source for systems with an RTC (false = wall-clock, true = user time).
    bool get_rtc_default_user() const;          // default false (wall-clock)
    void set_rtc_default_user(bool v);

    // Audio output sample rate (0 = not yet chosen / auto-detect)
    u32  get_audio_output_rate() const;
    void set_audio_output_rate(u32 rate);

    // Audio startup ramp cushion (0=none, 1=¼ frame, 2=½ frame, 3=1 frame)
    int  get_audio_prime_padding() const;
    void set_audio_prime_padding(int v);

    // Audio input: the host microphones of voice devices (the Xbox Communicator), one gate for all of them.
    // INI [audio_input]: enabled (default on), mode (hot: every sound passes; ptt: only while Push to talk is
    // held), indicator (the recording dot, default shown). [audio_input.gain]: "<input's name> = <dB>", each
    // host input's own. [audio_input.voice]: "<voice device's label>|input" and "|output", a host device's
    // name; none for the system default.
    bool get_mic_enabled() const;
    void set_mic_enabled(bool on);
    bool get_mic_push_to_talk() const;
    void set_mic_push_to_talk(bool push_to_talk);
    bool get_mic_indicator() const;
    void set_mic_indicator(bool shown);
    f32 get_mic_gain_db(std::string_view input) const; // 0 dB for an input never set
    // save_now false: the ini is written by the next save() (a slider while it is dragged).
    void set_mic_gain_db(std::string_view input, f32 db, bool save_now = true);
    std::string get_voice_device(std::string_view label, bool output) const;
    void set_voice_device(std::string_view label, bool output, const std::string &name);

    // Virtual input overlay visibility — global defaults + per-core overrides
    // Global defaults (true = show by default)
    bool get_show_virtual_controller_global() const;
    void set_show_virtual_controller_global(bool v);
    bool get_show_virtual_keyboard_global() const;
    void set_show_virtual_keyboard_global(bool v);
    // Left analog stick acts as the D-pad on controllers that have no analog
    // axes of their own (most retro systems). Global, default on.
    bool get_stick_as_dpad() const;
    void set_stick_as_dpad(bool v);
    // Generic global boolean in the [settings] section (used by the input-capture
    // release toggles, etc.). Returns def when the key is absent or unparsable.
    bool get_setting_bool(const char* key, bool def) const;
    void set_setting_bool(const char* key, bool v);
    int get_setting_int(const char* key, int def) const;
    void set_setting_int(const char* key, int v);
    f32 get_setting_float(const char *key, f32 def) const;
    void set_setting_float(const char *key, f32 value);
    std::string get_setting_string(const char *key, const std::string &def) const;
    void set_setting_string(const char *key, const std::string &value);
    // Per-core overrides
    bool has_show_virtual_controller_override(const char* core_key) const;
    bool get_show_virtual_controller(const char* core_key) const;  // override value only
    void set_show_virtual_controller(const char* core_key, bool v);
    void clear_show_virtual_controller(const char* core_key);
    bool has_show_virtual_keyboard_override(const char* core_key) const;
    bool get_show_virtual_keyboard(const char* core_key) const;    // override value only
    void set_show_virtual_keyboard(const char* core_key, bool v);
    void clear_show_virtual_keyboard(const char* core_key);
    // Effective values (per-core override if set, else global)
    bool effective_show_virtual_controller(const char* core_key) const;
    bool effective_show_virtual_keyboard(const char* core_key) const;

    // The console interface (--console, INI: [console]): each system's games folder and model.
    std::string get_console_value(const char *key) const;
    void set_console_value(const char *key, const char *value);
    // The hard disk (a .qcow2) an Xbox last played on, which its games play on until another is
    // chosen; empty for none.
    std::string get_xbox_hard_disk() const;
    void set_xbox_hard_disk(const std::string &path);
    // Whether the Xbox hard disk at path is one Emusyne made (Make a new hard disk), and noting one.
    bool xbox_disk_made_here(const std::string &path) const;
    void note_xbox_disk_made(const std::string &path);
    // Whether it was chosen as xemu's (Use an xemu hard disk), and noting one.
    bool xbox_disk_from_xemu(const std::string &path) const;
    void note_xbox_disk_from_xemu(const std::string &path);
    // Whether the question about xemu's placeholder dashboard on the disk at path was answered, and noting it.
    bool xemu_dashboard_answered(const std::string &path) const;
    void note_xemu_dashboard_answered(const std::string &path);

    // Global UI state
    bool get_fullscreen() const;
    void set_fullscreen(bool enabled);
    bool get_show_save_manager() const;
    void set_show_save_manager(bool v);
    bool get_show_media() const;
    void set_show_media(bool v);
    bool get_debug_window_open(const char* core_key, const char* window_key, bool default_val) const;
    void set_debug_window_open(const char* core_key, const char* window_key, bool open);
    float get_play_window_zoom(jsm::systems sys) const;
    void set_play_window_zoom(jsm::systems sys, float zoom);
    u32 get_display_layout(jsm::systems sys) const;
    void set_display_layout(jsm::systems sys, u32 layout);
    u32 get_display_layout_fav(jsm::systems sys, u32 fav_idx) const;
    void set_display_layout_fav(jsm::systems sys, u32 fav_idx, u32 layout);
    float get_virtual_scale() const;
    void  set_virtual_scale(float s);
    // The Steel Battalion controller's panel (INI: [steel_battalion_panel]): open (nullopt until a controller is
    // first attached), lamps (0 green, the 2002 controller's; 1 blue, the 2004 one's), and its window's position
    // and size by controller port, "port{N} = x y w h".
    std::optional<bool> get_steel_battalion_panel_open() const;
    void set_steel_battalion_panel_open(bool open);
    int get_steel_battalion_panel_lamps() const;
    void set_steel_battalion_panel_lamps(int color);
    bool get_steel_battalion_panel_rect(int port, f32 rect[4]) const;
    void set_steel_battalion_panel_rect(int port, const f32 rect[4]);

    // Hotkey bindings
    Binding get_hotkey(const char* action) const;
    void    set_hotkey(const char* action, const Binding& b);
    void    clear_hotkey(const char* action); // back to default_hotkey
    // An action's hotkey until one is chosen: none for an action without one.
    static Binding default_hotkey(const char* action);
    // A light gun button's binding: the user's, or its default mouse button while none is saved (lightgun_buttons).
    Binding get_lightgun_binding(const char *action) const;
    // The light gun's white border, an index into lightgun_border_names.
    int get_lightgun_border() const;
    void set_lightgun_border(int border);

    // Controller input bindings  (INI: [input.{core_key}.p{N}], player is 1-based)
    // Keyboard column (INI key suffix "_kbd")
    Binding get_input_kbd(const char* core_key, int player, int dbcid) const;
    void    set_input_kbd(const char* core_key, int player, int dbcid, const Binding& b);
    void    clear_input_kbd(const char* core_key, int player, int dbcid);
    // Gamepad column (INI key suffix "_pad")
    Binding get_input_pad(const char* core_key, int player, int dbcid) const;
    void    set_input_pad(const char* core_key, int player, int dbcid, const Binding& b);
    void    clear_input_pad(const char* core_key, int player, int dbcid);
    // Analog axis bindings (INI key "ax{id}_{pos|neg}_{kbd|pad}"). positive=high end, neg=low end.
    Binding get_input_axis(const char* core_key, int player, int axis_id, bool positive, bool pad) const;
    void set_input_axis(const char* core_key, int player, int axis_id, bool positive, bool pad, const Binding& b);
    void clear_input_axis(const char* core_key, int player, int axis_id, bool positive, bool pad);
    // A button no common semantic names (a Steel Battalion controller's), by its device type and control id
    // (INI key "{device_type}.{control}_{kbd|pad}").
    Binding get_input_control(const char* core_key, int player, std::string_view device_type, std::string_view control,
                              bool pad) const;
    void set_input_control(const char* core_key, int player, std::string_view device_type, std::string_view control,
                           bool pad, const Binding& b);
    void clear_input_control(const char* core_key, int player, std::string_view device_type, std::string_view control,
                             bool pad);
    // All systems' layer (INI [input.generic]): the host input for a standard place a built-in layout uses, by its
    // place in input_layers::pad_places ("pad_{place}") or key_places ("key_{place}"). None: the place itself.
    Binding get_generic_pad(int place) const;
    void set_generic_pad(int place, const Binding& b);
    void clear_generic_pad(int place);
    Binding get_generic_key(int place) const;
    void set_generic_key(int place, const Binding& b);
    void clear_generic_key(int place);
    void clear_generic_all();
    bool has_generic_bindings() const;
    // A controller type's layer (INI [input.type.{device_type}], "{control}_{kbd|pad}"): every system and player
    // with that controller.
    Binding get_type_binding(std::string_view device_type, std::string_view control, bool pad) const;
    void set_type_binding(std::string_view device_type, std::string_view control, bool pad, const Binding& b);
    void clear_type_binding(std::string_view device_type, std::string_view control, bool pad);
    void clear_type_all(std::string_view device_type);
    // The controller type a system's player last had (INI [input.ports] "{core}.p{N}"), empty if none yet: the
    // mapping pages open on it without a game running.
    std::string get_port_type(const char* core_key, int player) const;
    void set_port_type(const char* core_key, int player, std::string_view device_type);
    // Counts the changes to anything the controllers' bindings come from: a cache of them holds while it stands.
    u32 input_revision() const { return m_input_revision; }
    // A game's own choice of a core option the frontend applies (the Xbox's "render_scale"), over the
    // core's: -1 where the game has none. INI: [video_game.{core}.{game_id}]
    int get_game_video_option(const char* core_key, const char* game_id, const char* key) const;
    void set_game_video_option(const char* core_key, const char* game_id, const char* key, int value);
    // Back to the core's own (the game follows it again).
    void clear_game_video_option(const char* core_key, const char* game_id, const char* key);
    // Moves a game's settings ([video_game.{core}.{from}], [input_game.{core}.{from}.p{N}]) to a new id, where
    // the new id has none yet.
    void move_game_settings(const char *core_key, const char *from, const char *to);
    // Per-game, per-controller stick options. game_id is the stable identifier supplied by full_system.
    // INI: [input_game.{core}.{game_id}.p{N}]
    bool get_game_input_invert_y(const char* core_key, const char* game_id, int player) const;
    void set_game_input_invert_y(const char* core_key, const char* game_id, int player, bool invert);
    // The right stick's Y alone (a two-stick pad's look axis), for games that fix its direction.
    bool get_game_input_invert_right_y(const char* core_key, const char* game_id, int player) const;
    void set_game_input_invert_right_y(const char* core_key, const char* game_id, int player, bool invert);
    // Dead-zone elimination: the game's own dead zone for the left or right stick, in percent of full
    // deflection, that a pad's stick skips (0 = off). Games differ per stick (Thief: a small one to
    // move, a huge one to aim).
    int get_game_input_dead_zone(const char* core_key, const char* game_id, int player, bool right) const;
    void set_game_input_dead_zone(const char* core_key, const char* game_id, int player, bool right, int percent);
    // The same for a trigger: where its smallest press lands, past the game's own dead zone.
    int get_game_input_trigger_dead_zone(const char* core_key, const char* game_id, int player, bool right) const;
    void set_game_input_trigger_dead_zone(const char* core_key, const char* game_id, int player, bool right, int percent);
    // Another per-game, per-controller value in the same section by its key: a switch (invert_x, invert_right_x,
    // sb.<axis>.invert) or a percent (sb.<axis>.dead_zone). Absent: off, 0.
    bool get_game_input_flag(const char* core_key, const char* game_id, int player, const std::string &key) const;
    void set_game_input_flag(const char* core_key, const char* game_id, int player, const std::string &key, bool on);
    int get_game_input_percent(const char* core_key, const char* game_id, int player, const std::string &key) const;
    void set_game_input_percent(const char* core_key, const char* game_id, int player, const std::string &key, int percent);
    // How far out dead-zone elimination puts a stick pushed `length` of the way (its distance from the
    // centre, 1 at full deflection) for a game dead zone of `skip`: at the centre within the rest band, where
    // a resting stick's drift stays still; past it, from the dead zone's edge out to full deflection. A
    // trigger's press is its `length`.
    static float dead_zone_reach(float length, float skip) {
        constexpr float rest = 0.06f;
        if (length <= rest) return 0.0f;
        return skip + (1.0f - skip) * (std::min(length, 1.0f) - rest) / (1.0f - rest);
    }
    // Per-system default keyboard binding for P1 (returns empty for P2+)
    Binding get_default_kbd(const char* core_key, int dbcid) const;
    // Returns custom kbd if set, else get_default_kbd for P1
    Binding effective_input_kbd(const char* core_key, int player, int dbcid) const;
    // DBCID helpers (dbcid is the JKEYS enum value cast to int)
    static const char* dbcid_ini_key(int dbcid);
    static const char* dbcid_label(int dbcid);

    // Chassis button hotkeys  (INI: [chassis.{core_key}], key = dbcid ini suffix)
    // These are per-core so a "Pause" key on SMS doesn't conflict with
    // the same key on a computer keyboard core.
    Binding get_chassis_hotkey(const char* core_key, JKEYS dbcid) const;
    void    set_chassis_hotkey(const char* core_key, JKEYS dbcid, const Binding& b);
    void    clear_chassis_hotkey(const char* core_key, JKEYS dbcid);
    // Returns custom if set, else built-in default for that core/button.
    Binding effective_chassis_hotkey(const char* core_key, JKEYS dbcid) const;
    // Built-in defaults (matches the original hardcoded keymap per system).
    static Binding get_default_chassis_hotkey(const char* core_key, JKEYS dbcid);
    // INI key suffix for a chassis DBCID ("pause", "diff_left", etc.)
    static const char* chassis_dbcid_ini_key(JKEYS dbcid);

    // Per-core configurable options  (INI: [core_opts.{core_key}])
    i32  get_core_option(const char* core_key, const char* opt_key, i32 default_val) const;
    void set_core_option(const char* core_key, const char* opt_key, i32 value);
    // Drops the option's setting: its default (implied_option_default's, where there is one) applies again.
    void clear_core_option(const char* core_key, const char* opt_key);
    void set_core_option_transient(
            const char* core_key, const char* opt_key, i32 value);
    // String-valued options (used for OPTION_STRING kind, e.g. BIOS boot card name)
    std::string get_core_option_str(const char* core_key, const char* opt_key, const char* default_val) const;
    [[nodiscard]] bool core_option_set(const char* core_key, const char* opt_key) const;
    void        set_core_option_str(const char* core_key, const char* opt_key, const char* value);
    // A benchmark's run: string core options set meanwhile (the media a run inserts) last for the run only.
    void        set_transient_session(bool on) { m_transient_session = on; }

    // Catalog-owned installed-machine configuration (INI: [machine.{stable_mode_id}]).
    bool get_machine_construction_request(
            jsm::systems system, machine_construction_request &request,
            configuration_error &error) const;
    bool set_machine_configuration_value(
            jsm::systems system, const char *field_id, const char *value,
            configuration_error &error);
    bool reset_machine_configuration(jsm::systems system, configuration_error &error);

    // Selected host backings for stable mode-level resource slots
    // (INI: [resources.{stable_mode_id}]). These are launch bindings,
    // independent of both installed-hardware and peripheral profiles.
    std::string get_resource_binding_path(jsm::systems system, const char *slot_id) const;
    bool set_resource_binding_path(jsm::systems system, const char *slot_id, const char *path);

    // Named core profiles for any catalog mode with installed configuration.
    void save_machine_profile(jsm::systems system, const char *name);
    void load_machine_profile(jsm::systems system, const char *name);
    void delete_machine_profile(jsm::systems system, const char *name);
    std::vector<std::string> list_machine_profiles(
            jsm::systems system) const;

    // Reusable launch-time peripheral topology. Stable attachment paths
    // map to device type IDs; runtime instance IDs remain session-local.
    bool get_peripheral_profile(jsm::systems system, peripheral_profile &profile) const;
    bool get_peripheral_profile(jsm::systems system, std::string_view game_id, peripheral_profile &profile) const;
    bool get_peripheral_profile(jsm::systems system, const char *name, peripheral_profile &profile) const;
    void set_peripheral_profile(jsm::systems system, const peripheral_profile &profile);
    std::string get_selected_peripheral_profile(jsm::systems system) const;
    std::string get_selected_peripheral_profile(jsm::systems system, std::string_view game_id) const;
    bool has_game_peripheral_profile_selection(jsm::systems system, std::string_view game_id) const;
    void set_selected_peripheral_profile(jsm::systems system, const char *name);
    void set_selected_peripheral_profile(jsm::systems system, const char *name, std::string_view game_id);
    void clear_game_peripheral_profile_selection(jsm::systems system, std::string_view game_id);
    void save_peripheral_profile(jsm::systems system, const char *name, const peripheral_profile &profile);
    void delete_peripheral_profile(jsm::systems system, const char *name);
    // A game's own port layout ([peripheral.<mode>.game.<key hash>]), saved when its ports change while it runs;
    // `game_key` is full_system::port_layout_key. Not a named profile: the profile lists don't show it.
    bool get_game_port_layout(jsm::systems system, std::string_view game_key, peripheral_profile &profile) const;
    bool has_game_port_layout(jsm::systems system, std::string_view game_key) const;
    void save_game_port_layout(jsm::systems system, std::string_view game_key, const peripheral_profile &profile);
    // Deletes the game's layout, its mouse port and its microphone's removal.
    void delete_game_port_layout(jsm::systems system, std::string_view game_key);
    // The port whose light gun the mouse aims in that game ([peripheral.<mode>.game_mouse]): 0..4, -1 not set.
    int get_game_mouse_port(jsm::systems system, std::string_view game_key) const;
    void set_game_mouse_port(jsm::systems system, std::string_view game_key, int port);
    // The user took the microphone the game is played with out of its controller ([peripheral.<mode>.game_microphone]
    // = none): it is not plugged in for the game again until they plug one in or reset the game's layout.
    bool get_game_microphone_removed(jsm::systems system, std::string_view game_key) const;
    void set_game_microphone_removed(jsm::systems system, std::string_view game_key, bool removed);
    std::vector<std::string> list_peripheral_profiles(jsm::systems system) const;

    // Per-mode release gate (INI: [development_modes], stable mode ID = 0/1).
    bool get_development_mode_enabled(const char *mode_id) const;
    void set_development_mode_enabled(const char *mode_id, bool enabled);
    // Per-choice gate for in-development hardware inside a mode
    // (INI: [development_hardware], "<mode>.<field>.<choice>" = 0/1).
    bool get_development_hardware_enabled(const char *hardware_id) const;
    void set_development_hardware_enabled(const char *hardware_id, bool enabled);
    // The systems the interfaces offer, chosen at the first launch and in Settings > Systems (INI: [systems],
    // family ID = 0/1); nullopt for a system the section does not name (gui_family_chosen decides it).
    std::optional<bool> get_system_choice(std::string_view family_id) const;
    void set_system_enabled(std::string_view family_id, bool enabled);
    void set_systems_enabled(const std::vector<std::pair<std::string, bool>> &choices);
    // Counts the changes to the chosen systems, for whoever keeps something that follows them.
    u32 systems_revision() const { return m_systems_revision; }

    // Device -> player assignment (INI: [input.{core}.devices]).
    //  kbd_player: which player the keyboard drives (1..4, or 0 = none). Default 1.
    //  pad{i}_player: which player gamepad index i drives (1..4, or 0 = none). Default i+1.
    int get_kbd_player(const char* core_key) const;
    void set_kbd_player(const char* core_key, int player);
    int get_pad_player(const char* core_key, int pad_index) const;
    // A pad's port was chosen (padN_player saved); without one it takes the lowest free port (resolve_pad_ports).
    bool has_pad_player(const char* core_key, int pad_index) const;
    void set_pad_player(const char* core_key, int pad_index, int player);
    // The port whose light gun the host mouse aims ("mouse_port"): 1..4, 0 none, -1 not set (the first light gun
    // plugged in).
    int get_mouse_port(const char* core_key) const;
    void set_mouse_port(const char* core_key, int port);

    static const char* sys_to_cli(jsm::systems sys);
    static const char* sys_to_label(jsm::systems sys);
    static std::string default_saves_dir();
    static const char* sys_to_core_key(jsm::systems sys);

    std::string ini_folder_path() const;

private:
    mINI::INIStructure m_ini;
    // What a transient setter replaced, by section and key (nullopt: nothing was set): save() writes
    // these values, so a run's overrides (a benchmark's saves folder and options) never reach the ini
    // through some other setting's save. A persistent set of the same key ends its shadow.
    std::map<std::pair<std::string, std::string>, std::optional<std::string>> m_transient_shadow;
    bool m_transient_session{};
    void shadow_transient(const std::string &section, const std::string &key);
    std::vector<RecentEntry> recent_entries;
    std::vector<RecentMachineEntry> recent_machine_entries;
    std::vector<std::string> used_systems, used_games, favorite_systems, favorite_games;
    u32 m_usage_stamp{};
    u32 m_systems_revision{};
    u32 m_input_revision{};
    ProfileMode m_mode{ProfileMode::Installed};
public:
    std::string ini_path() const; // installed_ini_path() or portable_ini_path() per m_mode
    static std::optional<jsm::systems> cli_to_sys(const std::string &cli);

private:
    static std::string section_for(jsm::systems sys);
    bool disk_listed(const char *section, const std::string &path) const;
    void note_disk(const char *section_name, const std::string &path);
};
