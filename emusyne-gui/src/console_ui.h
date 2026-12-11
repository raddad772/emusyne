#pragma once
// The controller frontend (--console): a fullscreen home screen of systems, each system's games and
// settings, and a menu over a running game, drawn in the window the desktop interface uses. A launch
// for one system (--system xbox) makes the session that system's emulator: the title, games and
// settings name only its family (the 32X is the Genesis's), and what belongs to the emulator rather
// than to the system is under Other settings.

#include <cstdio>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "helpers/enums.h"
#include "helpers/int.h"
#include "bios_service.h"
#include "library_scan.h"

struct imgui_emusyne_app;
struct core_family_description;
struct core_mode_description;
struct jsm_core_option;
struct ImDrawList;
struct Binding;
union SDL_Event;

struct console_ui {
    bool active{};        // this interface alone; false: the full GUI over it
    bool available{true}; // under the full GUI too: false on Android, and for a benchmark, a replay or a recording
    bool windowed{};      // --windowed: the console interface in a window (to develop it)
    bool quit_with_game{}; // launched with a game: leaving the game ends the app
    bool interface_given{}; // --console, --desktop or --system chose the interface for this launch

    // The full GUI: the desktop version's menu bar and windows over this interface, which stays under them (its
    // home with no game, its menu over a running game). Full GUI on the quick menu and in Other settings, and
    // the desktop's View menu, turn it on and off, and it is kept ([console] interface=desktop while on): off
    // unless chosen. Without it the window is fullscreen unless Other settings' Window (or --windowed) puts
    // it in a window; with it, the desktop's own choice.
    static bool opens_full_gui(imgui_emusyne_app &app);
    static bool opens_windowed(imgui_emusyne_app &app);
    void set_full_gui(imgui_emusyne_app &app, bool on);

    // --system: a family's id, or a mode's (its family, that mode chosen as the model). False, with a
    // message on stderr, for a name that is neither.
    bool set_scope(std::string_view name);
    [[nodiscard]] bool scoped() const { return scope != nullptr; }
    // The window's title: the system's, a scoped session's; `fallback` otherwise.
    [[nodiscard]] std::string window_title(imgui_emusyne_app &app, std::string fallback) const;
    // The screens over an empty window (under the full GUI's windows while it is on): home, a system's games
    // and settings, Other settings.
    void render(imgui_emusyne_app &app);
    // Over a running game, alone or under the full GUI: the menu while it is open (the machine paused), else a
    // watch for its button.
    void render_in_game(imgui_emusyne_app &app);
    // A paused game, full screen or in this interface: PAUSED, and how to play or leave.
    void render_paused_notice(imgui_emusyne_app &app);
    // A launch's missing BIOS (application.cpp's check), over the console: the desktop's modal takes a mouse.
    void render_bios_warning(imgui_emusyne_app &app);
    const std::vector<BIOSCheckResult> &bios_files(imgui_emusyne_app &app, jsm::systems system) const;
    void bios_files_changed() { bios_results_system = -1; }
    void choose_bios_folder(imgui_emusyne_app &app, jsm::systems system);
    void choose_bios_file(imgui_emusyne_app &app, jsm::systems system, int index);
    void find_bios();
    void poll_bios_scan(imgui_emusyne_app &app);
    [[nodiscard]] bool take_bios_change() {
        const bool changed = bios_recheck;
        bios_recheck = false;
        return changed;
    }
    [[nodiscard]] bool bios_searching() const { return bios_scan.active(); }
    [[nodiscard]] float bios_search_progress() const { return bios_scan.progress(); }
    [[nodiscard]] std::string recent_toast() const;
    void render_xbox_disk_choice(imgui_emusyne_app &app);
    void render_surround_question(imgui_emusyne_app &app);
    void open_audio_advanced(imgui_emusyne_app &app); // Audio settings, Advanced open (from the 5.1 question)
    // A microphone game's notice (imgui_emusyne_app::microphone_notice) in this interface alone: the game paused under
    // it, played again once it closes. Called every frame, also to give the pause back when the full GUI takes it.
    void render_microphone_notice(imgui_emusyne_app &app);
    // The first Steel Battalion game's notice (imgui_emusyne_app::steel_battalion_notice), the same way.
    void render_steel_battalion_notice(imgui_emusyne_app &app);
    // The app's notice or question (imgui_emusyne_app::show_app_notice) as this interface's panel.
    void render_app_notice(imgui_emusyne_app &app);
    // A load error (application.cpp's load_error_*), over the console: the desktop's modal takes a mouse.
    // One that refuse_off_on_host raised can turn its system on here.
    void render_load_error(imgui_emusyne_app &app);
    void leave_menu() { menu_open = false; resume_pending = false; }
    // The menu hotkey (Esc) over a running game: its menu opens at the next render_in_game.
    void open_menu() { menu_asked = true; }
    void toggle_fullscreen(imgui_emusyne_app &app);
    // The menu over a running game is open.
    [[nodiscard]] bool in_menu() const { return menu_open; }
    // The pads are this interface's: its menu is open, or it waits for the buttons that closed it to come up.
    [[nodiscard]] bool holds_input() const { return menu_open || resume_pending; }
    // The strip across the top of a running game that a click opens the menu from (the mouse went to the top
    // edge): its height while it shows, else 0.
    [[nodiscard]] float menu_strip_height() const;
    // The performance overlay across the top of a running game, as the menu's Performance overlay has it
    // ([settings] perf_overlay): 0 totally disabled (its hotkey and L5 do nothing), 1 hidden until they show it,
    // 2 the guest's frame rate, 3 with the CPU's speed and lateness, 4 everything.
    [[nodiscard]] int perf_overlay(imgui_emusyne_app &app) const;
    // What the overlay shows: 0 nothing, 1 the frame rate, 2 with the CPU's speed and lateness, 3 everything.
    [[nodiscard]] int stats_level(imgui_emusyne_app &app) const { return std::max(0, perf_overlay(app) - 1); }
    // The overlay's hotkey (F10) or L5: its next view, from hidden to everything and round; nothing while it is
    // totally disabled.
    void step_perf_overlay(imgui_emusyne_app &app);
    // A UI script's controller button (ui_script.h: a b x y l1 r1 lt rt view menu r3 up down left right), read
    // as a controller's at the next frame. False for a name that is none of them.
    bool script_pad(std::string_view button);
    void note_mouse(const SDL_Event &event);

    using game_entry = library_entry;

    // One row of a settings list: a heading or a note (no option), an option, or an action.
    struct settings_row {
        enum kind_t { heading, note, model, option, advanced_toggle, fast_forward, on_boot, stick_dpad, audio, audio_preset, audio_reset, audio_rate, audio_ramp, other_settings, controllers,
                      pad_player, keyboard_player, mouse_port, mouse_gun_replace, port_device, port_layout_reset, deck_rumble, invert_y, stick_dead_zone, trigger_dead_zone,
                      game_input_flag, game_input_percent, memory_card, memory_card_new, memory_card_eject,
                      bios_folder, bios_file, bios_find, games_folder, games_folder_add, window_mode, full_gui, perf_log, inspector_memory, save_report, hotkeys, hotkey,
                      xbox_saves, xbox_disk, xbox_disk_new, xbox_disk_own, xbox_hardware, systems, system, systems_all, systems_none,
                      lightgun_border,
                      mic_enabled, mic_mode, mic_indicator, mic_input, mic_gain, mic_level, voice_input, voice_output,
                      mapping_all, mapping_type, map_type_choice, map_generic_pad, map_generic_key, map_type_pad,
                      map_type_key, map_reset,
                      quit } kind{heading};
        std::string label;
        std::string key;         // the option's key; hotkey: its action ([hotkeys]); system: its family's ID;
                                 // xbox_hardware: its machine configuration field; voice_input and voice_output: the
                                 // voice device's label
        int index{};             // pad_player: the pad; mouse_gun_replace: the port; invert_y and the dead zones: 0 the left, 1 the right;
                                 // bios_file: the file's place in the model's BIOS check; games_folder: its place;
                                 // map_generic_pad and map_generic_key: the standard place (input_layers.h)
        u64 device{};            // port_device: the device whose port it is (key: the port's id)
        int port{1};             // invert_y, the dead zones, game_input_flag and _percent (key: the setting's): the
                                 // controller's port
    };
    // The settings lists: a system's, Other settings, Controllers, Hotkeys, Systems, and Controllers' button
    // mappings: all systems', and a controller type's.
    enum class settings_page { system, audio, other, controllers, hotkeys, systems, mapping_all, mapping_type };
    // The orders the home's systems and a games list are in: the most recently used first, then those never
    // used in alphabetical order; alphabetical; the favorites first, then the rest, each part as Last used.
    enum class sort_mode { last_used, alphabetical, favorites };
    // A short line at the top right for a few seconds, over the game too.
    void notify(std::string text) { show_toast(std::move(text)); toast_until += 3.0; }

private:
    enum class screen { home, games, search_all, settings, audio_settings, other_settings, controllers, hotkeys, xbox_saves, systems, mapping_all,
                        mapping_type };
    struct nav_input {
        bool up{}, down{}, left{}, right{}, accept{}, back{}, tab_prev{}, tab_next{}, alt{}, alt2{};
        bool letter_prev{}, letter_next{}; // the triggers: the games list's previous or next letter
        bool search{};                     // View: the games list's search, or from the home every system's
        bool favorite{};                   // Menu: the focused system or game a favorite, or not
        bool sort{};                       // R3: the next order of the systems or the games
        bool step_back{};                  // a right click: a setting's previous value
    };
    // A home tile: a system, or with more than five systems offered, a maker and its systems.
    struct home_item {
        std::string id;          // the system's family id, or the maker
        std::string label;
        std::vector<const core_family_description *> systems; // in the systems' order
        bool by_maker{};
        bool favorite{};         // the system is a favorite, or one of the maker's is
    };
    // A games list's order: its games' places in the list, and where each files on the letter strip.
    struct games_order {
        std::string family_id;
        sort_mode mode{};
        u32 usage_stamp{};
        u32 scan{};
        bool valid{};
        std::vector<int> order;       // the list's games in the order shown
        std::vector<int> strip_key;   // by the game's place in the list: strip_letter, or a section's
        std::vector<char> favorite;   // by the game's place in the list
    };

    const core_family_description *scope{};   // the launched family; null: the home offers every one
    const core_family_description *family{};  // the one shown
    std::string scope_mode;                   // --system named a mode
    screen current{screen::home};
    int home_focus{};
    std::string home_focus_id;                // the focused tile's item (home_item::id), followed when the order changes
    bool home_mouse_focus{};                  // the mouse focused the tile: the row stays put under it
    bool maker_open{};                        // the focused maker's systems are listed under its tile
    int maker_focus{};                        // the focused one of them
    std::string maker_focus_id;               // its family id, followed when the order changes
    int systems_sort{-1}, games_sort{-1};     // [console] sort.systems and sort.games, once read (sort_mode)
    int games_focus{};
    int settings_focus{};
    float home_scroll{}, list_scroll{};
    bool settings_live{};                     // the settings of the running game, over it
    bool home_focused{};                      // under the full GUI: the screens had the keyboard's focus
    bool mouse_here{true};                    // the mouse is the screens' (not a full GUI window's over them)
    // A left click acts on the page it was pressed over, once that page is on the screen: not a press made while
    // the page loaded, nor the second of the double click that opened it.
    struct page_id {
        screen at{};
        const core_family_description *family{};
        bool maker{}, in_menu{};
        int menu{};
        bool operator==(const page_id &) const = default;
    };
    page_id page_shown;
    u32 page_frames{};
    u64 left_press_at{}, page_opened_by{}, page_on_at{}; // SDL's times
    bool page_takes_clicks{};
    void follow_page();
    bool left_click() const;
    bool menu_open{};
    bool menu_asked{};                        // open_menu
    double strip_until{};                     // menu_strip shows until then
    int menu_page{};                        // 0 the menu, 1 settings, 2 Other settings, 3 Controllers, 4 Hotkeys,
                                            // 5 Button mapping (all systems), 6 Button mapping (this controller), 7 Audio,
                                            // 8 Save slots
    int slots_focus{};                        // the Save slots page's focused slot
    int controllers_back{};                   // the page Controllers goes back to
    int audio_back{};                         // the page Audio goes back to
    // One offered system scopes the session to it (render), as a build of one system is; the chosen systems'
    // revision (Settings > Systems) that was last looked at.
    bool scope_auto{};
    u32 systems_seen{~0u};
    int menu_focus{};
    bool resume_on_close{};
    bool resume_pending{};                    // play again once no button is held
    double hold_since{-1.0};
    // EMUSYNE_MARKS=<path>: R5 or F9 begins and ends a marked stretch of play, written there with the
    // frame and the time, for whoever reads this run's frame log and profile.
    FILE *marks{};
    bool marks_tried{}, mark_held{}, mark_open{};
    bool stats_button_was{};
    u32 mark_number{};
    double mark_note_until{};
    void update_marks(imgui_emusyne_app &app, ImDrawList *dl, float s, double now);
    // A Render Inspector hotkey's capture (imgui_emusyne_app::xbox_capture): a note while it runs and after.
    u64 capture_seen{};
    double capture_note_until{};
    void update_capture(imgui_emusyne_app &app, ImDrawList *dl, float s, double now);
    // In this interface alone, over a running game: the mouse moved to the window's top edge (the guest not
    // holding it captured) shows a strip across the top for a few seconds, longer while the mouse moves over
    // it; true when a click on it asks for the menu. The way to the menu for a mouse alone.
    bool menu_strip(imgui_emusyne_app &app, ImDrawList *dl, float s, double now);
    double hint_until{};
    const void *hinted_machine{}; // the machine the menu hint last showed for
    std::string toast;
    double toast_until{};
    double repeat_at[4]{};                    // up, down, left, right: when a held direction repeats
    bool held[4]{};
    std::vector<std::string> scanned_family_ids;
    std::vector<std::vector<game_entry>> scanned_games;
    u32 scan_count{};                         // each list that came from the scan's thread
    // The scan's thread (library_scan.h), made when a list is first asked for; the systems asked for whose lists
    // have not come yet; and the chosen systems' revision whose every list was asked for.
    std::unique_ptr<library_scanner> scanner;
    std::vector<std::string> scans_pending;
    u32 scans_asked_systems{~0u};
    bool scan_hold{};                         // a heavy system's game runs: the scan waits (family_scan_pauses)
    std::vector<library_result> scans_taken;  // take_scans' buffer
    void ask_scan(imgui_emusyne_app &app, const core_family_description &f, bool rescan);
    // The lists finished: each its system's, a toast for a rescan of the one shown.
    void take_scans(imgui_emusyne_app &app);
    [[nodiscard]] bool scanning(const core_family_description &f) const;
    games_order shown_order;
    // A system's BIOS files as found in its folder, checked again only when the system or the folder changes
    // (a check hashes them).
    mutable std::vector<BIOSCheckResult> bios_results;
    mutable int bios_results_system{-1};
    mutable bios_sources bios_results_sources;
    BiosScan bios_scan;                       // Find BIOS files...
    bool bios_panel_shown{};                  // the missing-BIOS panel was up last frame
    bool load_error_shown{};                  // the load-error panel was up last frame
    bool bios_recheck{};                      // a folder was chosen or a search applied: may the launch go on?
    bool advanced_options_open{};             // collapsible "Advanced" options section (collapsed by default)
    bool audio_advanced_open{};               // collapsible "Advanced" options on the Audio page (collapsed by default)
    u32 audio_route_sig_seen{};
    float audio_route_alpha{1.0f};
    int disk_focus{};
    bool disk_panel_shown{};
    int surround_focus{};
    bool surround_panel_shown{};
    // A notice's panel over a running game (the microphone's, the Steel Battalion controller's).
    struct notice_panel {
        int focus{};
        bool shown{};          // up last frame
        const void *paused{};  // the machine it paused, played again when it closes
    };
    notice_panel microphone_panel, steel_battalion_panel, app_notice_panel;
    // A frame of a notice's panel: drawn while open (the game paused under it), its pause given back once closed. The
    // answer chosen (an index into answers, B the last), else -1.
    int notice_panel_frame(imgui_emusyne_app &app, notice_panel &panel, bool open, const char *title,
                           const std::string &body, const std::vector<std::string> &answers,
                           const char *back = "Not now");
    bool quit_asked{};                        // B on the first screen: "Quit?" is up
    // A computer's game chosen in this interface alone: the panel that says it needs the full GUI is up.
    const core_family_description *computer_asked{};
    bool full_gui_asked{};                    // the full GUI's notice is up
    std::string full_gui_toast;               // what its OK says after
    bool report_shown{};                      // Save bug report's panel is up
    bool report_waiting{};                    // the report it asked for, not yet written (follow_bug_report)
    // The keyboard and mouse were used last, not a controller: the hints name keys.
    bool keys_last{};
    bool keys_ours{};                         // the keyboard is the screens' (no full GUI window has it)
    // The Hotkeys page's wait for an input, which becomes the hotkey of the action named (none: no wait). The
    // buttons and keys are the wait's: nothing else reads them.
    std::string binding_key, binding_label;
    double binding_until{};                   // the wait ends with nothing chosen
    // A button mapping row's wait (binding_key names it too): the row, whose kind says whether a controller's input
    // or a key answers it.
    settings_row binding_row;
    // The controller type the "this controller" mapping page shows (a device type id).
    std::string mapping_type_id;
    // The controller type that page opens on: player 1's in the running game, else the one this system's player 1
    // last had, else the system's first.
    std::string default_mapping_type(imgui_emusyne_app &app, const char *core_key) const;
    // The system whose built-in layout the mapping pages show.
    jsm::systems mapping_system(imgui_emusyne_app &app) const;
    // A mapping row's binding, where it comes from, and whether this page's layer set it.
    struct mapping_state {
        std::string value, from;
        bool set_here{};
    };
    mapping_state mapping_row_state(imgui_emusyne_app &app, const settings_row &row, const char *core_key) const;
    // Y on a mapping row: its binding on this page's layer goes, and the row shows the layer below.
    void clear_mapping(imgui_emusyne_app &app, const settings_row &row, const char *core_key);
    // The wait's answer, a controller's input or a key, becomes the row's binding.
    void set_mapping(imgui_emusyne_app &app, const settings_row &row, const char *core_key, const Binding &b);
    nav_input clicked{};                      // a hint the mouse chose, answered as its button next frame
    nav_input scripted{};                     // a UI script's controller button, for the next frame
    bool scripted_any{};
    float mouse_was_x{}, mouse_was_y{};
    bool mouse_known{};                       // the mouse was in the window last frame (where it was is known)
    bool mouse_moved{};                       // this frame: the mouse focuses what it is over
    // The wheel (a trackpad's scroll) and a list's scroll bar move the list's view, which stays where they put
    // it, the mouse focusing what is under it, until the keys or a controller move the focus: the view follows
    // the focus again.
    float wheel{}, wheel_h{};                 // this frame's turn over the screens, in notches: up, and left
    bool wheel_view{};                        // the wheel or the bar has the list's view
    int wheel_list{-1};                       // the list they have (scroll_view's id)
    float wheel_target{};                     // where they put it
    bool bar_drag{};                          // the mouse holds the scroll bar's thumb
    float bar_grab{};                         // where on the thumb
    unsigned char trigger_was[8]{};           // each controller's triggers pulled last frame (bit 0 left, 1 right)
    // The games list's search (its words, each in a game's name) and its letter strip, which the focus can
    // be in (left of the list), at a letter's place among the strip's.
    std::string search;
    bool search_typing{};                     // the keys type into the search
    bool search_skip_text{};                  // the text that started it (a '/') is not the search's
    bool in_strip{};
    int strip_focus{};
    int focus_game{-1};                       // the focused row's game (its place in the games), kept by a search
    int list_top_row{-1};                     // the row the list is scrolling to the top of, -1 none

    // Search from the home: the offered systems and their games in one list, found by name. Its index copies the
    // games lists' own (games()), again whenever one comes from the scan's thread or the chosen systems change.
    struct library_item {
        game_entry game;
        const core_family_description *family{};
        std::string system;       // the family's short label
        std::string folded;       // the name as matched (fold_name), and without its spaces
        std::string compact;
    };
    std::vector<library_item> library_index;  // by name, then system
    // A system the search finds (ahead of the games): its names folded (label, maker's, models', synonyms; and
    // each without its spaces), and what its row says.
    struct library_system {
        const core_family_description *family{};
        std::vector<std::string> names, compacts;
        std::string models, detail;
    };
    std::vector<library_system> library_systems; // as library_families
    std::vector<int> library_system_results;  // the places in it the query finds
    std::vector<const core_family_description *> library_families; // the systems it gathers
    size_t library_gathered{};                // how many of them it has
    u32 library_scan_seen{}, library_systems_seen{};
    bool library_valid{};
    std::string library_query;
    std::vector<int> library_results;         // the index's places the query finds
    bool library_results_stale{true};
    bool library_typing{};                    // the search shows: the keys type into it
    bool library_keys_typed{};                // the keyboard typed into it: the on-screen keyboard hides
    bool library_in_keys{};                   // the focus is on the on-screen keyboard, not the games
    int osk_focus{};                          // the on-screen keyboard's focused key
    int library_focus{};
    float library_scroll{};
    void open_library_search(bool from_keys);
    void leave_library_search();
    void gather_library(imgui_emusyne_app &app);
    void render_library_search(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav);

    // `keyboard` false: the controllers' buttons only (the keys are a full GUI window's). `letters_type`: the
    // letters type a search, not Q E R F's shortcuts.
    nav_input read_nav(bool keyboard = true, bool letters_type = false);
    // This frame's wheel, the screens' while the mouse is theirs.
    void read_wheel();
    // The view of the list `id` names, `scroll` from its start: the wheel's `notches` move it `step` each while
    // the wheel has it, else it eases to `follow` (where the focus shows); `most` is as far as it goes.
    void scroll_view(int id, float notches, float &scroll, float follow, float most, float step, float ease = 14.0f);
    // The list's scroll bar at `x`, from y0 down to y1, when its `content` is longer than that: the mouse drags
    // its thumb, or clicks the track to bring the thumb there.
    void scroll_bar(ImDrawList *dl, float s, int id, float x, float y0, float y1, float content, float &scroll,
                    unsigned int accent);
    // A hint's key on the keyboard when the keyboard or mouse was used last (A: Enter), else `button`;
    // `games_keys`: the games list's keys for X and Y.
    const char *hint_key(const char *button, bool games_keys = false) const;
    // A hint the mouse clicked: its button, next frame.
    void press_hint(const char *button);
    void start_search(bool typed);
    void stop_search();
    // SDL's text (a Steam Deck shows its keyboard) for `into`; `typed`: the letter or digit pressed this frame
    // goes in too. Ended by stop_text.
    void start_text(std::string &into, bool typed);
    void stop_text();
    std::vector<const core_family_description *> offered_families(imgui_emusyne_app &app) const;
    std::vector<const core_mode_description *> offered_modes(imgui_emusyne_app &app,
                                                             const core_family_description &f) const;
    const core_mode_description *model(imgui_emusyne_app &app, const core_family_description &f) const;
    std::vector<game_entry> &games(imgui_emusyne_app &app, const core_family_description &f, bool rescan = false);
    sort_mode sort_of(imgui_emusyne_app &app, bool systems);
    void step_sort(imgui_emusyne_app &app, bool systems);
    // The tiles of the home, in the systems' order.
    std::vector<home_item> home_items(imgui_emusyne_app &app,
                                      const std::vector<const core_family_description *> &families);
    void toggle_favorite_system(imgui_emusyne_app &app, const core_family_description &f);
    // `list`'s order for the family as the games' sort mode has it; `changed` set when it differs from the
    // last frame's.
    const games_order &order_games(imgui_emusyne_app &app, const core_family_description &f,
                                   const std::vector<game_entry> &list, bool &changed);
    // Adds a folder of the family's games (a folder dialog); removes the index'th.
    void choose_folder(imgui_emusyne_app &app, const core_family_description &f);
    void remove_folder(imgui_emusyne_app &app, const core_family_description &f, int index);
    // A game file from anywhere (a file dialog), run on the family's model that takes it.
    void open_file(imgui_emusyne_app &app, const core_family_description &f);
    // A BIOS row's value, and its color where its state has one.
    std::string bios_row_value(imgui_emusyne_app &app, const settings_row &row, const core_mode_description *mode,
                               unsigned int &color) const;
    void launch(imgui_emusyne_app &app, const game_entry &game);
    void quit_game(imgui_emusyne_app &app);
    void show_toast(std::string text);

    // The options the settings show (the running machine's, or the model's as saved) and their core's key.
    std::vector<jsm_core_option> *settings_options(imgui_emusyne_app &app, std::vector<jsm_core_option> &buffer,
                                                   const char *&core_key);
    std::vector<settings_row> settings_rows(imgui_emusyne_app &app, settings_page page,
                                            const std::vector<jsm_core_option> *options, const char *core_key) const;
    // `step` -1/1: the previous or next value; 0: the row chosen.
    void change_setting(imgui_emusyne_app &app, const settings_row &row, int step,
                        std::vector<jsm_core_option> *options, const char *core_key);
    // The quick menu's options (Y on an option in the settings): the shown family's, a list kept in the
    // console's settings that starts as the family's own (the Xbox's Audio DSPs).
    std::vector<std::string> quick_options(imgui_emusyne_app &app) const;
    void toggle_quick_option(imgui_emusyne_app &app, const std::string &key);

    void draw_header(ImDrawList *dl, float s, const char *title, const char *subtitle, int tab);
    void draw_footer(ImDrawList *dl, float s, const std::vector<std::pair<const char *, const char *>> &hints);
    void render_home(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav);
    void render_games(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav);
    void render_quit_question(const nav_input &nav);
    void render_computer_question(imgui_emusyne_app &app, const nav_input &nav);
    // `no` null: A's answer alone, which B gives too.
    int question_panel(const nav_input &nav, const std::string &title, const std::string &message, const char *yes,
                       const char *no);
    // Save bug report (the menu over a game, Other settings): the report, without a capture, and its panel,
    // which says where it went.
    void save_bug_report(imgui_emusyne_app &app);
    void render_bug_report_panel(imgui_emusyne_app &app, const nav_input &nav);
    // Its report written after its panel was closed: a toast says where it went.
    void follow_bug_report(imgui_emusyne_app &app);
    // The full GUI from this interface ([console] full_gui_noticed): the first time, a notice of whom it is for,
    // which turns it on (and shows `toast_after`) or goes back.
    void full_gui_on(imgui_emusyne_app &app, std::string toast_after = {});
    void render_full_gui_notice(imgui_emusyne_app &app, const nav_input &nav);
    // The settings list in the rect from y0 down to y1 (the whole screen, or the in-game panel).
    void render_settings(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav, settings_page page,
                         float x0, float y0, float x1, float y1);
    // Game saves (the Xbox's, app.xbox_saves): the disk's saves by game, each exported with A to the exports
    // folder; Import lists the .zip files in the Xbox games folder and the exports folder, A importing one (or
    // all of them). X selects saves, which rows above the list export to one .zip or delete (asked first).
    // A save already on the disk asks Replace, Keep both or Cancel.
    void render_xbox_saves(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav, float x0, float y0,
                           float x1, float y1);
    void render_xbox_saves_answer(imgui_emusyne_app &app, const nav_input &nav);
    void render_xbox_saves_delete(imgui_emusyne_app &app, const nav_input &nav);
    int saves_focus{};
    float saves_scroll{};
    bool saves_importing{};                   // the list is the .zip files to import from
    std::vector<std::string> saves_files;     // those files
    int saves_answer_focus{};
    bool saves_answer_shown{};
    bool saves_delete_asked{};                // the selected saves' delete question is up
    bool saves_delete_shown{};
    int saves_delete_focus{};
    void render_menu(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav);
    // The Save slots page: the ten slots' screenshots and times; A uses one, X loads it.
    void render_state_slots(imgui_emusyne_app &app, ImDrawList *dl, float s, const nav_input &nav, float left, float top,
                            float right, float bottom);
};
