#pragma once
#include <functional>
#include <optional>

#include <array>
#include <deque>
#include <map>
#include <atomic>
#include <memory>
#include <set>
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <chrono>
#include <condition_variable>
#include "helpers/input_record.h"
#include <unordered_map>

#include "full_sys.h"
#include "whp_setup.h"
#include "helpers/int.h"
#include "component/cpu/x86/diagnostics/runtime_profile_config.h"
#include "component/cpu/x86/diagnostics/state_trace.h"
#include "component/cpu/x86/diagnostics/native_selection.h"
#include "system/pc/pc_diagnostics.h"
#include "xbox_auto_scale.h"
#include "app_settings.h"
#include "hotkey_input.h"
#include "benchmark.h"
#include "bios_service.h"
#include "emu_thread.h" // GUI multithread: run advance_time on a worker; GUI thread keeps all Vulkan
#include "console_ui.h"
#include "xbox_content_page.h"
#include "xbox_saves_page.h"
#include "xbox360_drive_page.h"
#include "xbox360_saves_page.h"
#include "xbox360_title_updates_page.h"
#include "xbox_patches.h"
#include "bug_report.h"
#include "voice_audio.h"

bool system_accepts_filename(jsm::systems sys, const char *filename);
// Whether this frontend has what an option needs (its required_capability_id).
bool frontend_capability_available(catalog_id capability, AppSettings &settings, bool fragment_stores_atomics);

enum managed_window_kind {
    mwk_main,
    mwk_playback,
    mwk_opts,
    mwk_other,
    mwk_debug_console,
    mwk_debug_log,
    mwk_debug_sound,
    mwk_debug_image,
    mwk_debug_disassembly,
    mwk_debug_events,
    mwk_debug_memory,
    mwk_debug_dbglog,
    mwk_debug_source_list
};

struct managed_window {
    u32 enabled{};
    u32 id{};
    enum managed_window_kind kind{};
    u8 debug_cost{}; // debug_view_cost of the underlying view: only DVCOST_HEAVY forces global do_debug
    char ini_key[32]{};
    char name[200]{};
};

#define MAX_MANAGED_WINDOWS 100
struct managed_windows {
    struct managed_window items[MAX_MANAGED_WINDOWS]{};
    u32 num=0;
};

struct RenderResources;
namespace PC { struct glide_lfb_request; }
class AppSettings;
// The Xbox's render scale setting for every game (game_id empty) or one game's own (its settings id; -1: none, it
// follows every game's), with xbox_catalog.cpp's values (0 Auto (Performance), 99 Auto (Quality), 1-8 a whole
// multiple, 109 3/2, 110 5/3); choosing one (-1 for a game: back to Default); a value as the menus name it, with
// the scale now where it is the running game's (game_id).
int xbox_render_scale_setting(AppSettings &settings, const std::string &game_id);
void set_xbox_render_scale_setting(AppSettings &settings, const std::string &game_id, int value);
std::string xbox_render_scale_name(AppSettings &settings, const std::string &game_id, int value);
// The Xbox's scaling to the window: 0 Sharp bilinear, 1 Bilinear, 2 Nearest neighbour (xbox_catalog.cpp).
int xbox_scaling_setting(AppSettings &settings);
void set_xbox_scaling_setting(AppSettings &settings, int value);
// A game's frame limit, kept per game: 0 the display's (xbox_display_frame_limit), else its own where it has one
// (title_pictures_a_vblank, the original Xbox's and the 360's); 1 60 a second, 2 30, 3 none.
int xbox_frame_limit_setting(AppSettings &settings, jsm::systems which, const std::string &game_id);
void set_xbox_frame_limit_setting(AppSettings &settings, jsm::systems which, const std::string &game_id, int value);
// That setting's value as the menus name it, by the machine's frame rate: "60 fps" is "50 fps" in a 50 Hz mode.
std::string xbox_frame_limit_name(int value, double machine_fps, int title_pictures);
// A 360 game's own GPU timing: 0 every game's (xbox360_gpu_timing), 1 simulated, 2 this computer's GPU.
int x360_gpu_timing_setting(AppSettings &settings, const std::string &game_id);
void set_x360_gpu_timing_setting(AppSettings &settings, const std::string &game_id, int value);
// The limit the running game has of its own, in pictures a vblank (0 none).
int xbox_title_pictures_a_vblank(const full_system *fsys);
// The running 360 game draws into the picture on screen and never flips: the kind a frame limit holds.
bool x360_game_never_flips(const full_system *fsys);
// The shape a game's picture is shown in, kept per game: 0 Automatic, 1 always 4:3, 2 always 16:9
// (XBOX::core::picture_shapes).
int xbox_picture_shape_setting(AppSettings &settings, const std::string &game_id);
void set_xbox_picture_shape_setting(AppSettings &settings, const std::string &game_id, int value);
const char *xbox_picture_shape_name(int value);
// "Tiny blur targets" kept per game: -1 Global (every game's), else xbox_catalog.cpp's choice.
constexpr int xbox_tiny_targets_off = 1, xbox_tiny_targets_both = 2, xbox_tiny_targets_shrink = 3;
int xbox_tiny_targets_setting(AppSettings &settings, const std::string &game_id);
void set_xbox_tiny_targets_setting(AppSettings &settings, const std::string &game_id, int value);
// A setting as the menus name it, -1 with what it follows ("Global: Draw both").
std::string xbox_tiny_targets_name(AppSettings &settings, int value);
// The vblanks a frame the display's own limit holds a machine of that frame rate to: 0 unless the display takes
// a frame every two to four vblanks (Gamescope's frame limit at 30 over a 60 Hz machine; only Gamescope says).
int xbox_display_frame_limit(double machine_fps);
// A game's setting as the cores' frame_limit takes it: the vblanks a frame, 0 nothing chosen, -1 none.
int xbox_frame_limit_vblanks(AppSettings &settings, jsm::systems which, const std::string &game_id, double machine_fps);
// The frame-time graph's game frames (application.cpp): a system's GUI glue notes each of its game's frames, by its
// own time between them, where the window can't see them (an Xbox's come from its frame stats).
void note_game_frame_time(float ms);

struct imgui_emusyne_app;
// Plugs and unplugs what follows the inputs: the keyboard's and each connected pad's port gets the system's standard
// controller, the mouse's port its light gun, where empty; a device plugged in only for an input goes when nothing
// is assigned to its port any more. Never touches what the user put there. Not saved in a layout. `app` given: a
// running machine (the emulation thread parked, the change recorded); null: one being set up
// (full_system::apply_core_options).
void reconcile_follow_plugs(full_system &fsys, const AppSettings &settings, const char *core_key,
                            imgui_emusyne_app *app);

struct imgui_emusyne_app {
    void render_source_list_view(bool update_dasm_scroll);
    managed_windows windows{};
    // Master debug toggle: one switch that closes every open debug window + turns tracing off, and on the
    // next press reopens exactly the same views with the same settings (do_debug). Stash = the window ids
    // that were open + whether heavy tracing was on, captured at suspend time.
    bool debug_suspended{};
    u32 debug_stash_ids[MAX_MANAGED_WINDOWS]{};
    u32 debug_stash_count{};
    bool debug_stash_trace{};
    void toggle_all_debug();
    bool debug_manual{};
    bool debug_auto{};
    bool debug_suppressed{};
    std::array<u64, (MAX_MANAGED_WINDOWS + 63) / 64> debug_suppressed_heavy{};
    void set_debug_by_user(bool on);
    void update_heavy_debug();
    managed_window *register_managed_window(u32 id, enum managed_window_kind kind, const char *name, u32 default_enabled);
    void set_managed_window_enabled(managed_window *mw, bool enabled);
    bool begin_managed_window(managed_window *mw, const char *name, ImGuiWindowFlags flags = 0);
    void do_setup_onstart();
    void parse_command_line(int argc, char **argv);
    int do_setup_before_mainloop();
    void mainloop(ImGuiIO& io);
    // What every frame ends with, a full-screen or console one too: the guest's switch-off and the dialogs.
    void end_frame_ui();
    // The on-boot action a load takes: without the full GUI, a game always plays (no Play button to press).
    [[nodiscard]] AppSettings::OnBootAction on_boot_action() const;
    void render_first_run_screen(); // first-launch Installed/Portable profile picker (full-window mode)
    // A machine mode this build offers, once opted in where it needs that (Settings > Experimental Cores).
    [[nodiscard]] bool mode_available(const core_mode_description &mode) const;
    // ...whose system is also among the chosen ones (Settings > Systems): what the menus and the console offer.
    [[nodiscard]] bool mode_offered(const core_mode_description &mode) const;
    // The systems with a mode available, and those with a mode offered. One offered system makes this that
    // system's emulator, as a build of one system is: File > New and Load act on it, the console opens on its games.
    [[nodiscard]] std::vector<const core_family_description *> available_families() const;
    [[nodiscard]] std::vector<const core_family_description *> offered_families() const;
    // The window's title with no machine open.
    [[nodiscard]] std::string idle_window_title() const;
    // The window's title for one system's emulator: "Emusyne - Xbox".
    [[nodiscard]] std::string family_window_title(const core_family_description &family) const;
    void render_perf_advice_modal(); // "running below full speed" advisor (CPU/GPU-bound recommendations)
    void render_spatial_sound_hint(); // Windows: an Xbox game on headphones without spatial sound, once ever
    void render_cpu_profile_controls();
    std::string cpu_profile_error;
    void at_end();
    void load_path_for_system(jsm::systems system, const char *path, bool is_folder);
    // A load whose system is turned off (Settings > Systems): says so, and opens that page in the desktop interface.
    void refuse_system_off(jsm::systems system);
    // `media`: launch media to run in the machine instead of what it last had in that slot (an Xbox
    // game disc opened in the last Xbox machine).
    void load_machine_bundle(const char *path, const char *media = nullptr);
    // The most recently used saved machine of `system` (File → Recent's machines), or empty.
    [[nodiscard]] std::string recent_machine_for(jsm::systems system);
    // Whether `path` is media an Xbox runs (a game disc), not the machine itself (its hard disk).
    [[nodiscard]] bool xbox_game_media(const char *path) const;
    // Post-load housekeeping (apply core options, layout, Recent, on-boot action). Split out of
    // load_path_for_system so it can run either inline (instant load) or once an incremental CHD
    // decode finishes. Deferred via pending_post_load while a disc is still decoding.
    void finish_load_post_steps(jsm::systems system, const char *path, bool is_folder);
    struct PendingPostLoad { jsm::systems system{}; std::string path; bool is_folder = false; bool active = false; } pending_post_load;
    bool draw_load_progress_bar(float frac, const char *label, const char *verb = "Loading");
    // The Xbox renderer's generic pipelines, built before the machine runs: true (drawing the
    // progress) while they are, so the main loop holds the machine.
    bool preparing_shaders();
    // Record a just-loaded medium in the shared frontend state (Recent list, last-used dir,
    // initial-media path). Called by every load path so they all populate Recent identically.
    void remember_media(jsm::systems system, const char *path, bool is_folder);
    // Live-swap a medium into a specific IO slot of the RUNNING system (no reset), then remember
    // it. Used by the "Swap media" menu and the Media window's Insert buttons.
    void load_media_into_slot(physical_io_device &pio, const char *path);
    // The Xbox's tray: a folder of songs goes in as an audio CD, which the dashboard plays and copies into a
    // soundtrack. The tray opens, a disc in it comes out, and it closes. message: what happened, for the window.
    bool insert_music_folder(const std::string &folder, std::string &message);
    void boot_bios_for_system(jsm::systems system);
    // `configuration`: the machine actually starting (a machine bundle's own); otherwise the
    // machine configured in Settings.
    bool check_required_bios_or_warn(jsm::systems system,
                                     const resolved_machine_configuration *configuration = nullptr);
    // The firmware files the machine starts with that are not a supported version: said once, as it starts, never
    // stopping it (show_bios_notice).
    std::string bios_unsupported_notice;
    void show_bios_notice();
    void render_bios_warning();
    // Surfaces a failed machine load.
    void render_load_error();
    void render_machine_stopped();
    void resume_after_bios_download();
    void invalidate_save_manager_cache();
    // The state slots' screenshots and times (save_manager_slot_cache), read once for the running game.
    void load_state_slot_previews();
    void do_play();
    void start_machine_import(std::string source, std::string destination, std::string slot_id, u64 disk_size);
    bool tick_machine_import();
    // The 360 is asked which size too: new_or_keep is the recommended 120 GB.
    enum class xbox_disk_answer { new_or_keep, new_60gb, new_20gb, use_xemu, cancel };
    static std::vector<xbox_disk_answer> xbox_disk_answers(bool change, bool x360); // in the order they are listed
    void render_xbox_disk_choice();
    void answer_xbox_disk_choice(xbox_disk_answer answer);
    // x360: the Xbox 360's question (a hard drive for its profiles and saves), not the Xbox's.
    static const char *xbox_disk_choice_text(bool change, bool x360 = false);
    static const char *xbox_disk_answer_label(xbox_disk_answer answer, bool change, bool x360 = false);
    void answer_x360_disk_choice(xbox_disk_answer answer);
    static std::string own_x360_drive_path(const AppSettings &settings);
    // 5.1 surround sound, asked once at the first Xbox start (not after a skip): preselected to the platform's
    // default. answer: 1 yes, 0 no, -1 skipped (the default stays, unset).
    bool surround_question_open{};
    bool surround_question_yes{};
    bool surround_question_due() const;
    void render_surround_question();
    // play false: the answer is kept, the game stays off, and Settings > Audio opens with Advanced shown.
    void answer_surround_question(int answer, bool play = true);
    bool audio_advanced_reveal{};
    // A question before the machine starts (its hard disk, 5.1 surround sound) is open.
    bool start_question_open() const { return xbox_disk_choice.open || surround_question_open; }
    // A game played with a microphone (XBOX::title_quirks::microphone) started with Settings' microphone off or none
    // plugged into a controller: what is missing and the ways to fix it, once a game start (microphone_notice.cpp).
    struct microphone_notice_state {
        bool open{};
        const void *for_machine{}; // the machine and title last looked up: a new pair is a new game start
        u32 for_title{};
        bool checked{};            // the running game was checked (a notice or not): not again until a new start
        const char *device_type{}; // the device the title wants (a catalog id), null for none
        const char *device_label{};
        std::string game;
        bool mic_off{}, unplugged{}, can_plug{};
    } microphone_notice;
    // "Notify me of updates to Emusyne" (update_notice.cpp): asked once of a profile made before it (the first
    // launch's screen asks a new one), a question to GitHub at most once a day, its answer told at quit.
    std::shared_ptr<struct update_answer> update_question; // in flight, else null
    u64 update_looked_ms = 0;          // when the day's question was last considered (SDL_GetTicks)
    bool update_checks_allowed = true; // not in a scripted run or a benchmark
    bool update_ask_notify = true;     // the ask's checkbox
    bool update_ask_queued = false;    // the console interface's ask, an app notice, is up
    bool update_launch_looked = false; // the console interface looked once this launch for news a quit didn't tell
    void poll_update_check();          // each frame: start the day's question, take its answer
    void render_update_ask();
    void tell_update_at_quit(struct SDL_Window *window);
    // "Turn on the Xbox 360?" (xbox360_ask.cpp), once, of an install with only the Xbox on.
    bool xbox360_ask_looked = false; // this launch looked whether to ask
    bool xbox360_ask = false;        // to be asked, once nothing else is up
    void look_for_xbox360_ask();     // before the first frame that lists the systems
    void ask_xbox360();
    // The drive under the running machine's hard disk is almost full (disk_space_notice.cpp).
    std::shared_ptr<struct disk_space_answer> disk_space_question; // in flight, else null
    std::string disk_space_path; // the disk being watched
    u64 disk_space_looked_ms = 0;
    int disk_space_told = 0;     // the warnings given for it: 1 low, 2 nearly none
    void watch_disk_space();     // each frame
    [[nodiscard]] std::string running_disk_path() const; // the running machine's hard disk file, or none
    // What a quit tells now: a newer release (as important when its notes say "Urgent:"), or seven days without an
    // answer; its words and its answers, the first opening the release's page, and for a newer one the second
    // skipping it. Answered (answer_update_news) it is told for that release.
    struct update_news {
        enum kind_t { none, newer, urgent, unreachable } kind = none;
        std::string title, text, url, latest;
        std::vector<std::string> answers;
    };
    update_news update_news_now() const;
    void answer_update_news(const update_news &news, int chosen);
    // The console interface, a quit asked (the window closed, Cmd-Q, Steam's Exit game): the update as an app notice a
    // controller answers, each answer quitting; true when it is up and the quit waits for it. Once a launch.
    bool update_before_quit();
    bool update_quit_told = false;     // told this launch at a quit (that notice, or the "Quit?" panel)
    enum class microphone_answer { turn_on, plug_in, guide, not_now };
    // Each frame: a lookup when the machine or its disc's title changes, else a compare.
    void update_microphone_notice();
    // The full GUI's window, or the console interface's panel.
    void render_microphone_notice();
    void answer_microphone_notice(microphone_answer answer);
    // The console interface's panel is up (the game paused under it, its buttons the panel's).
    [[nodiscard]] bool microphone_panel_open() const;
    // The first Steel Battalion game (Steel Battalion, Line of Contact) shown: a real controller can play it, and the
    // wiki's guide. Once ever, kept as it shows ([settings] steel_battalion_guide_shown) (steel_battalion_notice.cpp).
    struct steel_battalion_notice_state {
        bool open{};
        const void *for_machine{}; // the machine and title last looked up, as microphone_notice's
        u32 for_title{};
        bool checked{};
    } steel_battalion_notice;
    enum class steel_battalion_answer { guide, not_now };
    void update_steel_battalion_notice();
    void render_steel_battalion_notice();
    void answer_steel_battalion_notice(steel_battalion_answer answer);
    [[nodiscard]] bool steel_battalion_notice_panel_open() const;
    // Insignia (Xbox Live) chosen for an Xbox whose console has the identity every Emusyne Xbox once shared, which
    // Insignia refuses: the way to give it its own, shown once each start of the machine (xbox_identity_notice.cpp).
    struct insignia_notice_state {
        bool open{};
        const void *for_machine{}; // the machine last looked at: each start is a new one, checked again
        bool checked{}; // this start was checked (a notice or not)
        std::string disk;
    } insignia_notice;
    void update_insignia_notice();
    void render_insignia_notice();
    static constexpr const char *xbox_identity_action = "Give this Xbox its own serial number and HDD key...";
    static constexpr const char *xbox_identity_shared_text =
        "This Xbox has the serial number and HDD key that every new Emusyne Xbox had until now. "
        "Insignia, the Xbox Live revival, refuses a console like that, and two of them on one network share a "
        "network address.";
    static constexpr const char *xbox_identity_change_text =
        "Emusyne gives this Xbox a serial number, network address, HDD key and online key of its own, as each "
        "console has from the factory. Insignia, the Xbox Live revival, needs this: it refuses the serial number "
        "and HDD key every new Emusyne Xbox had until now.\n\nThe HDD key signs the saves that stay on the "
        "console, so Emusyne signs this hard disk's saves again with the new key, and their games keep accepting "
        "them. Register the console with Insignia's Setup Assistant afterwards.";
    // The Save Manager opened on the disk, asking to give its console its own identity.
    void offer_xbox_identity(const std::string &disk);
    // Settings > Options > Xbox: the hard disk's console and, when it has the shared identity, the way to change it.
    void render_xbox_identity_settings(const std::string &disk);
    struct {
        std::string disk;
        f64 read_at{-1};
        bool known{}, shared{};
        std::string serial;
    } xbox_identity_view;
    // A notice's console panel is up (the microphone's, the Steel Battalion controller's, an app notice's).
    [[nodiscard]] bool notice_panel_open() const {
        return microphone_panel_open() || steel_battalion_notice_panel_open() || app_notice_open();
    }
    // A notice or question the GUI draws itself: the console UI's panel, or the full GUI's modal window. Not a system
    // dialog (tinyfd_messageBox): one of those can come up behind a full-screen window (on macOS, on another Space)
    // and never be seen, while what asked waits on it. One at a time, in the order asked.
    struct app_notice {
        std::string title, text;
        std::vector<std::string> answers;   // its buttons, in order; B, Esc or closing picks the last
        std::function<void(int)> answered;  // given the button picked, once; may be empty (a notice)
        float progress{-1.0f};              // of what it waits for, 0 to 1, as a bar under the text; below 0: no bar
        std::string progress_text;          // how far that is, in words
        int back{-1};                       // the answer B, Esc or closing gives; -1: the last
        [[nodiscard]] int back_answer() const { return back >= 0 ? back : static_cast<int>(answers.size()) - 1; }
    };
    std::deque<app_notice> app_notices;
    // `back`: the answer B, Esc or closing gives, where that is not the last.
    void show_app_notice(std::string title, std::string text, std::vector<std::string> answers = {"OK"},
                         std::function<void(int)> answered = {}, int back = -1);
    [[nodiscard]] bool app_notice_open() const { return !app_notices.empty(); }
    void render_app_notice();
    void answer_app_notice(int chosen);
    // A machine bundle's questions about its missing media, answered one at a time (app notices): each answer loads
    // it again from the top with the answers so far. By slot: the file found instead, or empty to start without it.
    struct {
        std::string bundle;
        std::map<std::string, std::string> media;
        bool shared_answered{};
        std::string shared_folder; // empty: without it
    } bundle_answers;
    // The Xbox's own hard disk: Xbox.qcow2 in the saves folder's Xbox folder ("" in a build without the Xbox).
    static std::string own_xbox_machine_path(const AppSettings &settings);
    void open_xbox_disk_change();
    [[nodiscard]] bool can_change_xbox_disk() const;
    // The hard disk the Xbox's games play on from their next start, and its changes (Settings > Options > Xbox, and
    // the console interface's Settings).
    [[nodiscard]] std::string xbox_default_disk() const;
    bool choose_xbox_disk(std::string &error);
    bool make_new_xbox_disk(std::string &error);
    void use_own_xbox_disk();
    void render_xbox_disk_settings();
    std::string xbox_disk_settings_error;
    // The Xbox's machine configuration, which its games start with (Settings > Options > Xbox).
    void render_xbox_hardware_settings();
    void do_pause();
    // Online: the machine's network cable is in, and in the last 10 seconds its router handed the guest data
    // from outside (NET::router::last_outside_ns: not its own DHCP, ARP or DNS answers). A pause would drop the
    // game from its match (Insignia), so while online nothing pauses it: menus and notices open over the running
    // game, which sees the host's input released meanwhile.
    [[nodiscard]] bool online() const;
    // Menus open over the running game instead of pausing it: online, or by the "Keep running with menus open"
    // setting. An explicit pause still pauses (pause_unless_online).
    [[nodiscard]] bool menus_keep_running() const;
    // A pause asked for (the Pause hotkey, menu item or button): paused, or online a notice instead. False when online.
    bool pause_unless_online();
    // What online refuses, said where the user asked for it: the status line, and the console UI's toast.
    void online_notice(const char *text);
    // A menu, popup or notice is open over a game that keeps running online: the machine sees the host's
    // input released (update_input), so the presses that work the menu do not reach the game.
    bool menu_over_running_game{};
    hotkey_input hotkey_state; // this frame's hotkeys
    // The Exit hotkey: powers the game off, its saves written, and ends the app. False where it was not pressed.
    bool exit_by_hotkey(const ImGuiIO &io);
    // The Xbox on a dynamic clock: the window presents at the machine's refresh rate by the wall clock (frame n at
    // the epoch plus n frames), the newest image or the last again, never waiting for the machine's frame.
    u64 vblank_present_epoch_ns{}, vblank_present_n{};
    double vblank_present_fps{};
    [[nodiscard]] bool xbox_presents_on_vblanks() const;
    void wait_for_present_vblank();
    // The notices of what online refuses (online_notice): a pause, fast-forward (on any clock), the Play window's steps.
    static constexpr const char *online_no_pause = "No pause while online";
    static constexpr const char *online_no_fast_forward = "No fast-forward while online";
    static constexpr const char *online_no_step = "No stepping while online";
    // The core told whether the GUI runs its machine: play() when it starts running it, pause() when
    // it stops (paused, a menu open). Cores keep their clocks by these, not by gaps between frames.
    void tell_core_running(bool running);
    jsm_system *core_told{};
    bool core_told_running{};
    u32 core_told_sleeps{};
    // The host's sleep (host_profile.h: watch_host_sleep). The machine stops while the host sleeps; the notice's
    // thread waits (host_will_sleep, up to a second) for the GUI to say no frame runs: sleep_ready = the sleep's
    // number (ack_host_sleep, at the end of each GUI iteration while the host sleeps).
    static void host_will_sleep(void *app);
    void ack_host_sleep();
    std::atomic<u32> sleep_ready{};
    // The host's keys go to the guest's keyboard (captured): the host's own keys on them stay off.
    [[nodiscard]] bool guest_has_keyboard() const;
    // The guest has the mouse (captured): the window's own mouse use stands down.
    [[nodiscard]] bool guest_has_mouse() const;
    // The running machine has a light gun connected; the mouse aims it at the game's picture (this frame).
    [[nodiscard]] bool lightgun_connected() const;
    [[nodiscard]] bool gun_over_picture() const;
    void do_power_off(bool keep_machine = true); // false: the caller closes or replaces the machine next
    // Closes the machine: its core is destroyed a frame later (reap_fsys), once the GPU is done with it.
    void close_machine();
    bool reconfigure_powered_off_machine(std::string_view field_id, std::string_view value);
    // The powered-off machine made again from `request` (its media, peripherals, bundle and shared
    // folder kept): reconfiguration, and the next power-on of a machine that ran in a resident VM.
    void rebuild_powered_off_machine(const machine_construction_request &request);
    void render_debug_views(ImGuiIO& io, bool update_dasm_scroll);
    void render_memory_view();
    void render_event_view();
    void render_image_views(ImGuiIO& io);
    void render_command_list_views();
    void render_dbglog_views(bool update_dasm_scroll);
    void render_console_view(bool update_dasm_scroll);

    void render_waveform_view(struct WVIEW &wview, u32 num);
    void render_waveform2_view(struct W2VIEW &wview, u32 num);
    void render_audio_dump_view();
    void render_disassembly_views(bool update_dasm_scroll);
    void render_disassembly_view(struct DVIEW &dview, bool update_dasm_scroll, u32 num);
    void render_dbglog_view(struct DLVIEW &dview, bool update_dasm_scoll, managed_window *mw);
    void render_main_menu_bar();
    void render_managed_window_toggles(bool as_menu);
    void render_window_manager();
    void render_w2_tex(debug::waveform2::view_node &node);
    void render_w2_node(debug::waveform2::view_node &node, u32 &idpush);
    void render_w2_node_line(debug::waveform2::view_node &node, u32 &idpush);

    struct vk_context *device{}; // the Vulkan context (named 'device' to share UI call sites)
    void *nearest_sampler{}; // passed to render_emu_window (no-op push under Vulkan)
    void platform_setup(struct vk_context *in_vk);
    // The Dreamcast's host renderer (dc_host_renderer_vk.h): Holly hands it each render as the machine runs,
    // and the window shows its display (show_host_display).
    struct dc_host_renderer *dc_host{};
    void *dc_host_core{};  // the machine it draws for
    bool dc_show_sw{false};
    // With the machine's thread stopped, or on the thread that runs it: the renderer takes the machine's
    // renders (attach), or the machine's own scanout shows again, with everything drawn in VRAM (detach).
    void attach_dc_host();
    void detach_dc_host();
    // The renderer's settings from the Dreamcast's options and the window, each frame.
    void follow_dc_settings();
    void render_dc_gpu_view();
    struct NVxx_renderer *xbox_renderer{};
    void *xbox_hw_ds{};
    void *xbox_hw_view{};
    void render_xbox_gpu_view();
    // The performance line under the display (the Xbox's, for now): host and guest frame rates, speed,
    // and each emulated frame's CPU and GPU time.
    void update_perf_line();
    void update_perf_line_others();
    void update_perf_line_x360();
    void tick_perf_log(const ImGuiIO &io);
    [[nodiscard]] std::string perf_log_file() const;
    void open_perf_log_folder() const;
    // The Vulkan device as the performance log and a bug report name it; empty before there is one.
    [[nodiscard]] std::string gpu_description() const;
    // File > Make a Bug Report... (and the console's Make a bug report): one at a time.
    bug_report bug_reports;
    bool show_bug_report{};
    bool bug_report_with_capture{true};
    void render_bug_report_window();
    struct pc_glide_renderer *pc_renderer{};
    // Second renderer instance backing the Render Inspector's debug view (triangle filter /
    // history scrubbing) so the live play-window render stays untouched — the PC analogue of
    // the DC/PS1 software debug paths.
    struct pc_glide_renderer *pc_debug_renderer{};
    void *pc_glide_debug_ds{};
    void *pc_glide_debug_view{};
    void *pc_glide_debug_depth_ds{};
    void *pc_glide_debug_depth_view{};
    void *pc_glide_ds{};
    void *pc_glide_view{};
    void *pc_glide_depth_ds{};
    void *pc_glide_depth_view{};
    void *pc_glide_texture_ds{};
    void *pc_glide_texture_view{};
    void *pc_glide_core{};
    // The GeForce3's Kelvin renderer: recorded commands drawn into the card's VRAM whenever the
    // card needs them there (under EL1 through the nvxx_flush host service, installed beside Glide's).
    struct NVxx_host_renderer *gf3_renderer{};
    void attach_gf3_renderer(void *pc_core);
    // The Xbox's NV2A under the emulation thread: drawn by the shared host renderer into guest RAM,
    // shown by the scanout (with the video overlay), as in headless.
    struct NVxx_host_renderer *xbox_host_renderer{};
    void *xbox_host_renderer_core{};  // the machine it draws for
    void retire_xbox_host_renderer(); // deletes it with its display imports and inspector frames
    // The Xbox 360's Xenos: drawn by its host renderer (headless's) into guest RAM, shown by the
    // machine's scan-out. Retired before its machine goes.
    struct xenos_host_renderer *x360_host_renderer{};
    void *x360_host_renderer_core{};
    void retire_x360_host_renderer();
    // A screenshot of a picture rendered above 1x, written on its own thread, which is joined before the renderer goes.
    // Each joins the one before it.
    std::thread screenshot_writer;
    std::atomic<u32> screenshots_writing{};
    bool start_scaled_screenshot(u32 width, u32 height);
    void finish_screenshot();
    // The Xbox's Render Inspector (xbox_render_inspector.cpp): the frames the host renderer keeps while
    // it is open, drawn again with chosen commands on a renderer of its own, its buffers and textures,
    // and the selected draw's programs.
    struct xbox_inspector_state *xbox_inspector{};
    // The Render Inspector hotkeys (1 frame, 3 frames): the host renderer keeps the next frames it draws and saves that
    // many, each as the Render Inspector's Save frame does, with no window (console_ui::update_capture shows how it went).
    // An Xbox 360 game's go to its command processor (render_x360_inspector), all frames in one file.
    struct xbox_capture_state {
        u32 wanted{};
        double asked_at{};
        std::optional<u64> flips_before; // the game's, as a bug report's began
        std::string message;
        u64 finished_count{};
        // The last .nvxf the hotkeys or the inspector saved in this run, and the one a bug report took.
        std::filesystem::path by_hand, for_report;
    } xbox_capture;
    void take_xbox_capture(bool window_open);
    void render_xbox_inspector();
    void destroy_xbox_inspector();
    // The Xbox 360's Render Inspector (xbox360_render_inspector.cpp): captures of the next frames (the
    // command processor's dumps, with EDRAM's seeds) drawn again on a renderer of its own.
    struct x360_inspector_state *x360_inspector{};
    void render_x360_inspector();
    void destroy_x360_inspector();
    void forget_xbox_inspector_frames();  // its machine's renderer going
    // Under dynamic timing the host renderer composes the display itself, and this window shows its
    // newest frame from an image of its own, copied on the GPU: each of the renderer's display slots
    // imported into this device (by the slot image's generation) only to copy from, in the command
    // buffer of the frame that first shows it, and the slots the last frames copied from released
    // once those frames are done on the GPU (three frames on: two in flight, then this one). The
    // window does not sample the slots themselves: Metal keeps another device's texture resident
    // for work that names it, as a copy does, but not for a draw that reaches it through an argument
    // buffer once its renderer leaves it alone (a pause); the GPU faulted, this device was lost and
    // the window froze while the machine ran on.
    struct host_display_import {
        u64 generation{};
        void *image{};  // VkImage
        void *memory{}; // VkDeviceMemory, imported (a file descriptor's)
    };
    std::array<host_display_import, 6> host_display_imports{};
    struct host_display_image {
        void *image{}, *allocation{}, *view{}, *descriptor{};  // VkImage, VmaAllocation, VkImageView, ImGui's VkDescriptorSet
        u32 width{}, height{}, levels{1};
        u32 prescale{1};  // the frame's pixels each this many across and down (Sharp bilinear: show_host_display)
        bool nearest{}, written{};
        u64 sequence{};  // the display frame it holds (0: none yet)
    } host_display_copy;
    void *host_display_source{};  // VkImage: the slot to copy from this frame, when a new frame came
    u64 host_display_source_sequence{}, host_display_source_due{};
    std::array<int, 3> host_display_held{-1, -1, -1};
    u64 host_display_frames{};
    void *host_display_ds{};  // the image to show this frame
    std::optional<jsm::systems> host_display_owner;  // the system whose renderer's slots are held and imported
    void show_host_display();
    // The running system's host renderer (the Xbox's, the Dreamcast's): whether it shares its display with
    // this window; its newest frame, held; a held slot back; and its frames copied into the machine's
    // display buffers instead (a display this window cannot import).
    bool host_display_sharing() const;
    bool acquire_host_display(struct host_shown_display &shown);
    void release_host_display_slot(u32 slot);
    void stop_sharing_host_display();
    bool follows_xbox_frames() const; // the window draws when the Xbox's display has a new frame
    bool host_display_new_frame() const { return host_display_source != nullptr; }
    bool shows_at_once() const;
    bool paces_xbox_display() const;  // the window's frames present late in a refresh (vulkan_main)
    // Waits for the Xbox's newest frame to be one composed since `since`, until `until` at the
    // latest (the window's frame shows it).
    void wait_xbox_display(std::chrono::steady_clock::time_point since, std::chrono::steady_clock::time_point until);
    bool xbox_frames_due() const;
    u64 xbox_stamp() const;
    u64 xbox_field_due() const;
    template<class R, class F> R with_paced_renderer(R none, F &&use) const;
    u64 xbox_newest_due() const; // the newest picture's due time (steady-clock ns; 0: none)
    u64 xbox_never_shown() const; // pictures a newer one's time came before
    u64 xbox_frame_period_ns() const;
    u64 xbox_held_theta(u64 latch_lead, u64 refresh_ns);
    bool xbox_pictures_keep_up();
    void retake_host_display();
    u64 xbox_display_due_lag() const;
    u64 xbox_display_due_lag_p50() const;
    u64 xbox_display_due_lag_p90() const;
    void wait_xbox_display_due(u64 due_by, std::chrono::steady_clock::time_point until);
    u64 host_display_due_by{}; // steady-clock ns; 0: the newest frame
    std::atomic<u64> xbox_due_boundary{0}; // steady-clock ns
    [[nodiscard]] u64 xbox_display_sync_period() const; // ns; 0: the Xbox keeps its own rate
    void set_xbox_display_sync(u64 period_ns, u64 phase_ns);
    std::atomic<u64> xbox_sync_period_ns{0};
    void follow_xbox_timing();
    void follow_xbox_render_scale();
    u32 xbox_scale_pending{}, xbox_scale_held{};  // the scale the window asks for, and for how many frames
    XBOX::auto_scale xbox_auto_scale;  // Render scale Auto's state
    u64 xbox_window_presents{}, xbox_pictures_unshown{}, xbox_picture_presented{};
    // What became of an Xbox's pictures (note_picture_shown): each is counted once, as it is first presented or passed over.
    struct picture_counts {
        u64 shown{}, unshown{}, late{}, later{}, began_ns{}, ended_ns{}; // late: a refresh after its own; later: two or more
    } pictures_lately, pictures_in_all;
    void note_picture_shown(u64 unshown, u64 refreshes_late);
    void say_pictures(const char *when, picture_counts &counts);
    void follow_pc_timing();
    u32 pc_timing_generation{~0u}; // the PC's timing_generation the mouse feed follows
    u32 xbox_timing_generation{~0u}; // the machine's timing_generation the display follows
    bool make_host_display_image(u32 width, u32 height, u32 levels, bool nearest);
    // Records the copy show_host_display asked for into the frame's command buffer (a
    // VkCommandBuffer), ahead of its drawing.
    void record_host_display_copy(void *command);
    void release_host_display();
    void destroy_host_display_imports();
    u64 pc_glide_sequence{};
    bool pc_glide_presenting{};
    void render_pc_glide_view(bool render_debug = true);
    void update_pc_glide_output_views();
    void render_pc_vga_view();
    bool execute_pc_lfb_access(PC::glide_lfb_request &request);
    bool dispatch_pc_lfb_access(PC::glide_lfb_request &request);
    void service_pc_lfb_access();

    full_system* create_fsys();
    void wait_gpu_idle(); // block until the GPU is idle before destroying a core's textures (Vulkan)
    void reap_fsys(); // delete cores deferred from a prior frame's switch, once the GPU is idle
    std::vector<full_system*> fsys_to_delete; // deferred so an in-flight frame's draw data never references freed textures

    int done_break = 0;
    bool last_frame_was_whole = false;
    bool playing = true;
    bool done = false;
    bool needs_first_run = false; // no profile found at startup -> show the Installed/Portable picker
    bool first_run_full_gui = false; // the picker's Full GUI: the desktop's menus and windows over the console
    bool first_run_notify_updates = true; // the picker's "Notify me of updates to Emusyne"
    std::vector<std::pair<std::string, bool>> first_run_systems; // the picker's systems (family ID, on), kept at the pick
    int first_run_system_focus = -1; // the system a controller's D-pad is on; -1: the choice above the list
    int first_run_system_choice = 1; // 0 every system but the experimental ones, 1 the Xbox alone, 2 those chosen
    bool first_run_portable = true; // the picker's place for the settings: beside the program, else the user's
    int default_win_w = 0, default_win_h = 0; // normal window size, to restore after the first-run screen
    bool startup_has_load = false;
    bool startup_boot_bios = false;

    // Performance advisor: rolling per-frame emulation (CPU) + DC-render (GPU) times, and a once-per-session
    // modal when running sustainedly below the GUEST refresh (60 NTSC / 50 PAL), recommending CPU/GPU fixes.
    double perf_emu_ms = 0.0, perf_gpu_ms = 0.0;
    double perf_slow_secs = 0.0;
    double perf_advice_fps = 0.0; // the rate measured when the advisor armed (its modal pauses the machine)
    bool perf_advice_show = false;
    bool spatial_hint_checked = false; // asked once a session, when an Xbox game first plays
    bool spatial_hint_show = false;
    bool perf_advice_dont_show = false; // modal checkbox: persist a per-system suppression on close
    int perf_bottleneck = 0; // 0 = CPU (emulation), 1 = GPU (render)
    std::set<jsm::systems> perf_advice_shown_run; // systems already advised this run (once per system per run)
    bool startup_load_folder = false;
    enum jsm::systems startup_load_system{};
    enum jsm::systems startup_bios_system{};
    char startup_load_path[1024]{};
    char startup_machine_path[1024]{};

    // Deterministic input recording (see helpers/input_record.h). --rtc pins the emulated RTC at
    // boot; --record logs each frame's input (run-length encoded, RTC-stamped) to a .einp file so a
    // real hand-played session replays deterministically in headless (--replay) from cold boot.
    i64 startup_rtc_epoch = -1;
    char startup_record_path[1024]{};
    std::vector<std::pair<std::string, std::string>> startup_resource_bindings;
    // The command line's machine files and options for the game or machine it starts (--bios, --firmware,
    // --eeprom, --hdd, --option): that launch's only (AppSettings::set_launch_value), until it closes. Mistakes
    // in them are shown once the window is up.
    std::string startup_bios, startup_eeprom, startup_hdd;
    std::vector<std::pair<std::string, std::string>> startup_firmware, startup_options;
    std::string startup_argument_errors;
    std::string startup_load_problem; // a --load that names no system this build has, or is no SYSTEM:PATH
    bool launch_with_arg_errors = false; // --launch-with-arg-errors: the mistakes said, the rest of the line runs
    void argument_error(const char *format, ...) __attribute__((format(printf, 2, 3)));
    void skip_option_value(int argc, char **argv, int &i);
    int other_argument(int argc, char **argv, int i);
    const full_system *launch_values_owner = nullptr;
    bool launch_values_watched = false; // the first frame's machine is the launch's
    bool apply_launch_values(std::string &errors);
    // The command line's launch checked before any window (main): false, its mistakes printed, and the app exits.
    bool check_command_line();
    void watch_launch_values();
    void *rec_file = nullptr;          // FILE* (kept void* to avoid <cstdio> in the header)
    std::string rec_cur_spec;          // input spec of the currently-open run
    unsigned long long rec_run_frames = 0;
    i64 rec_cur_rtc = -1;
    input_record_header record_topology;
    std::vector<input_record_line> record_chassis_states;
    void record_frame_input(unsigned nframes); // append nframes of the current input (RLE), after advance
    std::string record_controller_field();
    // The controller field as the machine sampled it for the frame being recorded (XBOX::core::input_latched);
    // empty for a core that reads its controllers live.
    std::optional<std::string> latched_controller_field;
    void record_flush_input_run();
    bool record_begin(const char *media_path);
    void start_gui_input_recording();
    bool apply_port_device_type(device_instance_id parent_id, std::string_view port_id,
        std::string_view device_type_id);
    bool apply_peripheral_profile(const peripheral_profile &profile);
    // Plugs `device_type_id` (empty: nothing) into a port of the running machine, and the peripheral profile in use
    // keeps it, as the Peripherals page does.
    bool change_port_device(device_instance_id parent_id, std::string_view port_id, std::string_view device_type_id);
    // An Xbox controller's expansion slot and the memory unit card in it, for the Media window and the console's
    // controller rows. A card goes in and out by hand only: a slot keeps the card the user put there last.
    struct memory_unit_slot {
        device_instance_id controller{};
        std::string port_id;                         // the controller's slot.1 or slot.2
        std::string label;                           // "Controller 1, slot A"
        std::string slot_id;                         // "1A", as the slot's card is remembered
        std::string path;                            // its port path in a peripheral profile
        physical_io_device *unit{};                  // the memory unit plugged in, holding a card or not
        const device_type_description *other{};     // something else plugged in instead (a Communicator)
    };
    std::vector<memory_unit_slot> memory_unit_slots() const;
    // The card's file, for display; empty: the slot is empty to the game.
    std::string memory_card_path(const memory_unit_slot &slot) const;
    // A card file into the slot (a memory unit plugged in first where the slot has none). `create`: a new blank
    // card there, never an existing file.
    bool insert_memory_card(const memory_unit_slot &slot, const std::string &path, bool create, std::string &error);
    void eject_memory_card(const memory_unit_slot &slot);
    // A card file chosen in the host's dialog (a UI script's answer in its place); empty: none.
    std::string choose_memory_card(const memory_unit_slot &slot, bool create);
    std::string memory_card_error; // the Media window's last card that would not go in
    // The running machine's ports saved as the user left them (a connected pad's plug left out): into the game's
    // named profile where it chose one, else the game's own layout, else (no game) the system's selected profile.
    void save_port_layout();
    // The game's own layout goes; the ports go back to the system's (and the pads' controllers).
    void reset_port_layout();
    // The running game has a layout of its own (not a named profile); `game_name` its name.
    bool port_layout_saved_for_game(std::string *game_name = nullptr);
    // Assigns the keyboard (pad_index < 0) or host pad `pad_index` to port `port` (0: none) of the system `core_key`
    // names. On the running machine an empty port gets the system's standard controller; leaving a port unplugs
    // nothing.
    void assign_input_port(const char *core_key, int pad_index, int port);
    // Each connected host pad's port on the system `core_key` names (0: none), by pad: its saved one, else the
    // lowest of the system's ports no other pad has, in pad order.
    [[nodiscard]] std::vector<int> pad_ports(const char *core_key) const;
    [[nodiscard]] int pad_port(const char *core_key, int pad_index) const;
    // The controllers whose buttons are hotkeys, a bit each: those of the player that "Controller hotkeys" names. All of them where
    // that is Any, without a game, and where that player has none (its battery empty): a game is never left without its menu.
    [[nodiscard]] u32 hotkey_pads() const;
    static constexpr const char *controller_hotkey_names[] = {"Any", "P1 only", "P2 only", "P3 only", "P4 only"};
    static constexpr const char *controller_hotkeys_help =
        "Whose controller opens the menu over a game (the Guide button, or View + Menu held) and has the hotkeys set to a controller's "
        "buttons. If that player has no controller connected, every controller does.";
    // Once a frame, before update_input: when the inputs' assignments, the pads or the game change,
    // reconcile_follow_plugs.
    void follow_inputs();
    // Assigns the host mouse to the light gun on port `port` (0: none). On the running machine an empty port gets the
    // system's light gun; one holding another device gets it only with `replace` (the user chose to replace it).
    void assign_mouse_port(const char *core_key, int port, bool replace);
    // The port whose light gun the mouse aims: the setting, else the first light gun plugged in (0: none).
    [[nodiscard]] int mouse_port(const char *core_key) const;
    bool insert_media_with_recording(physical_io_device &pio, const char *path, bool is_folder);
    void eject_media_with_recording(physical_io_device &pio);
    void record_finish();              // flush the final run + close the file (on exit)

    // --replay: drive fsys->io from a .einp recording instead of live host input (deterministic
    // measurement / regression). Reuses the record format; walks the RLE body one frame at a time.
    char startup_replay_path[1024]{};
    std::string replay_source_path;
    std::vector<input_record_line> replay_body;
    size_t replay_idx = 0;
    unsigned long long replay_held = 0;
    std::atomic<bool> replaying{false};
    bool prepare_replay_frame();
    void reset_on_emu_thread();
    void advance_replay_frame();

    // Standardized .zip benchmark (--benchmark / File->Benchmark). Runs the recording flat-out (no realtime
    // pacing), render on/off per the zip metadata, collects per-frame host times, auto-terminates, and writes
    // benchmark-result-*.txt. See benchmark.h.
    char startup_benchmark_zip[1024]{};
    std::optional<bool> pc_native_override, pc_async_override, pc_cfg_override, pc_kernel_hot_override;
    std::optional<bool> pc_mir_upgrades_override;
    std::optional<u32> pc_baseline_threshold_override;
    std::optional<bool> pc_tiered_override;
    std::optional<i32> pc_rotating_disk_override; // 1 5400rpm, 2 7200rpm
    std::optional<u8> pc_x87_mode_override; // wins over a benchmark bundle's pinned x87_mode
    std::optional<u32> pc_threshold_override, pc_instruction_override, pc_duration_override;
    std::optional<X86::native_catalog_config> pc_catalog_override;
    machine_runtime_config pc_runtime_override{};
    std::string pc_machine_cpu_override;
    std::string pc_board_override;
    std::string pc_bios_override;
    void apply_pc_execution_overrides(bool benchmark = false);
#if defined(PC_BOARD_DIAGNOSTICS)
    std::optional<PC::diagnostic_config> pc_diagnostic_override;
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    std::optional<X86::state_trace_config> pc_state_trace_override;
    std::optional<X86::boundary_diagnostic_config> pc_boundary_override;
    std::optional<X86::native_diagnostic_config> pc_native_diagnostic_override;
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    std::optional<X86::runtime_profile_config> pc_profile_override;
#endif
#if defined(PC_MEMORY_TIMING)
    std::string pc_memory_timing_path, pc_memory_timing_intervals;
#endif
    bool benchmark_mode = false;      // a flat-out zip/replay benchmark is running
    bool bench_exit_on_end = false;   // quit the app when the run finishes (CLI --benchmark; false for the menu)
    bool bench_saved_debug_trace = false;
    bool bench_saved_debug_break = false;
    benchmark_spec bench_spec;
    // Opt-in macOS benchmark power policy. Boot/loading/compilation run at full power; the
    // manifest's transition segment warms Low Power Mode before the measured steady segment.
    bool bench_power_policy_active = false;
    bool bench_power_lpm_active = false;
    unsigned long long bench_power_transition_frame = 0;
    unsigned long long bench_power_frames_seen = 0;
    bool benchmark_power_policy_begin(benchmark_spec &spec);
    void benchmark_power_policy_note_frame();
    void benchmark_power_policy_restore();
    std::vector<double> bench_frame_ms;   // per-frame host wall times (ms)
    std::vector<double> bench_decode_ms;  // per-frame texture decode+upload time (present-skip)
    // Per-frame parallel arrays (same length/order as bench_frame_ms) for post-hoc SEGMENTING: a segment is a
    // slice [start,end) of these. emu/render are the present-skip decomposition (0 elsewhere); mcyc is the
    // cumulative guest CPU-cycle count at each frame. board is the corresponding emulated-time domain,
    // which differs only in the explicit dynamic-PC replay laboratory.
    std::vector<double> bench_emu_ms, bench_render_ms;
    std::vector<double> bench_gpu_ms, bench_submits;
    std::vector<unsigned long long> bench_mcyc;
    std::vector<unsigned long long> bench_board;
    // The Xbox's frame records (XBOX::core::frame_stats), one each produced emu frame like bench_mcyc
    // (worker-owned the same way): its timing (0 fixed clock, 1 paced, 2 uncapped; 255 none: a frame
    // a stop cut short or a timing switch began), the CPU's cycles and its idle among them, board
    // time and the frame's host run time, its guest flips, and how far the CPU fell behind board
    // time in it (ms): in code, in the devices' turns after it, and the most on going idle.
    struct bench_xbox_frame {
        u64 cycles{}, idle{}, board_ns{}, run_ns{}, flips{};
        double behind_code_ms{}, behind_gaps_ms{}, behind_at_idle_ms{};
        u8 mode{255};
        bool counted{true}; // XBOX::frame_record::counted
    };
    std::vector<bench_xbox_frame> bench_xbox_frames;
    u64 bench_xbox_recorded = 0;
    std::vector<unsigned long long> bench_glide_seq, bench_glide_triangles;
    // Optional exact visual timeline for semantic bisection. The GUI thread hashes the PC VGA
    // backing buffer and the rendered Glide target while it owns the corresponding emulated-frame
    // token. Ordinary benchmarks leave this disabled and pay no readback/hash cost.
    std::vector<u64> bench_vga_hash, bench_glide_hash;
    std::vector<u64> bench_vga_dhash, bench_glide_dhash;
    // Hash of the Glide frame's bottom eighth: a cinematic's subtitle strip, static while one
    // line is up, so its changes time each dialogue line (PC_BENCH_FRAME_HASH).
    std::vector<u64> bench_glide_subhash;
    u64 bench_glide_subhash_last = 0;
    std::vector<u32> bench_glide_hash_pixels;
    bool bench_frame_hash_enabled = false;
    u64 bench_frame_hash_start = 0, bench_frame_hash_end = UINT64_MAX;
    u64 bench_frame_capture_start = UINT64_MAX, bench_frame_capture_end = 0;
    u64 bench_frame_capture_every = 1;
    u64 bench_glide_hash_sequence = UINT64_MAX, bench_glide_hash_last = 0;
    u64 bench_glide_dhash_last = 0;
    std::string bench_frame_capture_dir;
    std::vector<unsigned long long> bench_cpu_instructions, bench_cpu_blocks;
    std::vector<unsigned long long> bench_cpu_mode_instructions[4];
    std::vector<unsigned> bench_cpu_mode_flags;
    unsigned long long bench_cpu_instruction0 = 0, bench_cpu_block0 = 0;
    u64 bench_cpu_mode0[4]{};
    bool bench_cpu_profile_valid = false;
    // Optional profiler alignment timeline. PC_BENCH_FRAME_TIMELINE=<csv> records one Unix wall-clock
    // timestamp after each emulated frame, entirely in memory during the run, then writes it at finalize.
    // This is deliberately emu-frame-domain data (including under gui_mt), unlike bench_frame_ms below.
    std::vector<u64> bench_frame_wall_ns;
    std::string bench_frame_timeline_path;
    u64 bench_wall_run_start_ns = 0;
    // gui_mt benchmark: bench_frame_ms holds GUI-thread inter-present intervals (displayed cadence), which
    // live in GUI-iteration domain, NOT emu-frame domain (the emu worker fills bench_emu_ms/bench_mcyc per
    // emu frame). bench_gui_emuframe[j] = emu frames produced when interval j was recorded -- maps each
    // interval into emu-frame space so [segments] windows still select correctly.
    std::vector<unsigned long long> bench_gui_emuframe;
    u64 bench_gui_prev_ns = 0;  // previous GUI-iteration timestamp (gui_mt interval recording)
    u64 mt_pace_next_ns = 0;    // gui_mt + fps_cap: emu worker's next frame deadline (worker-owned)
    u64 bench_mc0 = 0, bench_board0 = 0;
    unsigned long long bench_total_frames = 0;
    unsigned long long bench_glide_seq0 = 0, bench_glide_triangles0 = 0;
    u64 bench_t0_ns = 0, bench_prev_ns = 0;
    double bench_emu_sum_ms = 0.0, bench_render_sum_ms = 0.0; // present-skip mode: CPU-emu vs GPU-render split
    void benchmark_note_frame_wall();
    void benchmark_note_guest_render();
    void benchmark_note_pc_frame_hash(u64 frame);
    void benchmark_fill_guest_render(benchmark_stats &stats, size_t start, size_t end) const;
    void benchmark_fill_cpu_ledger(benchmark_stats &stats, size_t start, size_t end) const;
    void benchmark_fill_xbox(benchmark_stats &stats, std::vector<std::pair<size_t, size_t>> ranges) const;
    void benchmark_switch_options();
    void start_benchmark(const char *zip_path, bool exit_on_end); // load zip -> resolve game -> boot -> replay (menu/CLI)
    void finalize_benchmark();        // compute stats, write benchmark-result-*.txt, clear bench state
    benchmark_stats bench_segment_stats(const std::string &name, size_t s, size_t e) const; // stats over frames [s,e)

    // Independent session benchmark: log the CURRENT live (realtime-paced) game to a benchmark-result-*.txt,
    // no zip/replay -- so a user can benchmark their own play. Toggled from the menu; collects per-frame host
    // times + eq-MHz over the window, writes the txt when stopped. Separate from the zip flow above.
    bool bench_session_active = false;
    std::vector<double> bench_session_ms;
    unsigned long long bench_session_mc0 = 0, bench_session_frames = 0;
    u64 bench_session_t0_ns = 0;
    void toggle_session_benchmark();  // start (arm collection) or stop (write result)

    // GUI multithread (Windows-optimal): the emu thread runs advance_time ONLY (pure CPU, no Vulkan) and
    // publishes a sealed snapshot; the GUI/main thread does the DC render + ImGui build + present (the only
    // thread that touches Vulkan -> no cross-thread submit). The GUI-thread render reads live VRAM; versions
    // track cache freshness, not immutable historical inputs. Gated (default off); headless never spins the
    // worker. See emu_thread.h.
    EmuThread emu_thread;
    bool gui_mt = false;              // "Multi-thread UI/emulator cores": emu on its own thread, GUI thread renders+presents.
    bool el1_requested{}, el1_installed{}, el1_preflight{};
    // The resident VM (the Windows Hypervisor Platform, KVM, or EL1 on a Mac) set up at the start, or the process
    // backend asked for instead (--legacy): what the machines that run resident need (machine_can_run).
    bool resident_ready{}, legacy_requested{};
    bool machine_can_run(jsm::systems system);
    std::atomic<bool> el1_stopped{false}, el1_failed{false};
    // A debugger step (clocks, scanlines, frames) of an EL1 machine runs where its code does: inside EL1, on
    // the emulation thread that owns the VM (a vCPU belongs to its thread). The GUI posts it here and waits
    // (step_machine); the thread runs it at its next idle pass (run_el1_step). 1 = posted, 2 = done.
    struct { u32 cycles{}, scanlines{}, frames{}; } el1_step;
    std::atomic<int> el1_step_state{0};
    void step_machine(u32 cycles, u32 scanlines, u32 frames);
    void run_el1_step();
                                      // Global setting mt_ui_split (default ON); env DC_GUI_MT forces it for the benchmark.
    unsigned long long mt_pace_ns = 0; // emu-thread realtime pacing clock (live play): deadline of the next frame
    std::atomic<unsigned long long> mt_prod{0}, mt_cons{0};    // produced / consumed frame counters (stats)
    // Emu frames run (a benchmark's): mt_prod less the frames an uncapped Xbox ran without handing over
    // (the GUI still held the last), which the benchmark's emu-frame arrays count too.
    std::atomic<unsigned long long> mt_emu_frames{0};
    std::atomic<unsigned long long> mt_emu_ns{0};              // last worker advance_time wall (feeds perf_emu_ms)
    std::atomic<unsigned long long> mt_run_total_ns{0};        // every worker advance_time's wall, summed (per-frame costs)
    std::atomic<bool> mt_replay_done{false};                   // emu thread exhausted the replay (benchmark finalize signal)
    std::atomic<int> mt_ff{0};                                 // GUI-published fast-forward (emu pacer skips its sleep while held)
    std::atomic<bool> mt_reset_requested{false};               // GUI-published chassis reset: the worker resets between frames
    std::atomic<bool> mt_in_advance{false};                    // callback dispatch: true only while the worker owns advance_time()
    // GUI writes live physical HID state; the PC worker latches it only at finish_frame. Replay input is
    // worker-owned and never touched by the GUI while MT is active.
    std::mutex pc_frame_input_mutex;
    // PC LFB calls are synchronous from the guest's point of view, but their render/readback must remain on
    // the GUI thread. The worker posts its stack-owned request here and sleeps until the GUI services it.
    std::mutex pc_lfb_mutex;
    std::condition_variable pc_lfb_cv;
    PC::glide_lfb_request *pc_lfb_request{};
    bool pc_lfb_pending{};
    bool pc_lfb_done{};
    bool pc_lfb_result{};
    bool pc_lfb_shutdown{};
    void emu_thread_produce();                                 // EmuThread body: one paced advance, handed over
    void run_pc_mt_benchmark_batch();                          // present-skip throughput consumer (GUI/Vulkan thread)
    // PC dynamic timing: the machine's board time is the host's, so it paces its own frames and
    // produces audio at exactly the real rate; the frontend neither paces nor re-times it.
    [[nodiscard]] bool pc_real_time() const;
    // Any dynamic-timing machine: board time is the host's, so nothing may pace or hold it.
    [[nodiscard]] bool real_time() const;
    void run_dc_mt_benchmark_batch();                          // present-skip throughput consumer: the frame tokens
    void run_xbox_mt_benchmark_batch();                        // render-off fixed-clock throughput consumer
    void gui_mt_start();                                       // set the machine up + spawn the emu thread (idempotent)
    void el1_start_failed(std::string reason);                 // a resident start that failed: why, for the log and the window
    bool el1_stop_ends_app();                                  // a stopped resident run: true where Emusyne ends here
    // An Xbox's emu thread waits for its renderer's generic pipelines, a 360's for the game's saved shaders: gui_mt_start
    // set up everything else, and preparing_shaders starts it (start_emu_thread) once they are built.
    bool emu_start_pending{};
    u64 shaders_from_ns{}; // when a 360's began
    void start_emu_thread();
    void gui_mt_stop();                                        // park+join the emu thread

    full_system* fsys = nullptr;
    enum jsm::systems which;
    AppSettings settings;
    // A benchmark applies its pinned options as TRANSIENT overrides on `settings`, then restores this
    // snapshot at finalize. It must NOT be restored mid-start_benchmark: frontend render options
    // (oit_peel/force_32bit/ssaa/...) are read from `settings` per-frame during the run,
    // and gui_mt is read once just after construction -- an early restore reverts all of
    // them to the user's values, silently defeating the bundle's frontend pins.
    AppSettings bench_saved_settings;
    bool show_settings_window = false;
    bool show_save_manager = false;
    bool show_window_manager = false;
    bool fullscreen_mode = false;
    // The display follows the machine's frames (G-SYNC, FreeSync, ProMotion): each Xbox frame presents as it is
    // composed, with no refresh to pace to (Settings, "Variable refresh rate display").
    bool vrr_display = false;
    static constexpr const char *vrr_display_help =
        "On for a G-SYNC, FreeSync or ProMotion display with its variable refresh rate on: each Xbox frame is shown "
        "as soon as it is drawn, and the display follows the game. Off for a display with a fixed refresh rate, "
        "which the Xbox's frames are timed to.";
    static constexpr const char *snap_refresh_help =
        "If real display within 1%, runs console at real display rate. No online play.";
    // "Sync to the display's refresh rate": 0 off, 1 for the Xbox 360 alone (at first), 2 for every system. One that was
    // turned on or off where the setting had those two alone is 2 or 0.
    static constexpr const char *display_sync_names[] = {"Off", "Xbox 360", "Every system"};
    static int display_sync(const AppSettings &settings);
    console_ui console; // the controller interface: alone, or under the full GUI
    voice_audio voice; // voice devices' host microphones and earpieces (the Audio settings' Microphone)
    bool push_to_talk_held{}; // this frame's Push to talk hotkey, for every microphone
    bool show_media = true; // the consolidated Media window (all drives)
    bool share_folder_read_only = true; // shared folder: safe default, the guest cannot alter the host
    bool show_core_options = false;
    bool show_machine_configuration = false;
    bool show_xbox_peripherals = false; // the Xbox's controllers and what is in their ports (light guns, headsets)
    std::string applied_window_title;
    // The interface theme (setting ui_theme): its colours, and the window's background behind the game.
    static constexpr int ui_theme_day = 0, ui_theme_night = 1;
    int applied_ui_theme = -1;
    ImVec4 window_clear{0.03f, 0.03f, 0.035f, 1.0f};
    void apply_ui_theme();
    int settings_nav = 0; // 0=General, 1=BIOS, 2=Hotkeys, 3=Input, 4=Options, 5=Compatibility, 6=Experimental Cores, 7=Systems, 8=Audio
    u32 audio_route_sig_seen = 0;
    float audio_route_alpha = 1.0f;
    int audio_status_kind = 0; // 0=none, 1=preset applied, 2=restart needed (EEPROM), 3=defaults restored
    double audio_status_until = -9999.0;
    std::string pending_development_mode_id;   // a mode ID, or a hardware ID when the flag below is set
    std::string pending_development_mode_label;
    bool pending_development_hardware = false;
    bool audio_needs_prime = false;           // prime_and_unlock() after first advance_time

    double drive_lamp_until[3]{}; // floppy / hard disk / optical activity lamp hold-off
    bool show_load_error = false;
    // A saved machine to open (with this media) at the next frame, not inside a window's drawing.
    struct { std::string machine, media; } pending_machine_open;
    std::string load_error_title{};
    std::string audio_cd_message{}; // what the last music folder put in the Xbox's drive came to
    // A tray left open for the machine to see before it closes (insert_music_folder): the drive, its machine, and
    // the machine's frame from which it closes.
    physical_io_device *tray_close_drive{};
    const void *tray_close_machine{};
    u64 tray_close_frame{};
    void close_tray_when_seen();
    std::string load_error_message{};
    // A system off on this host's platform (core_mode_off_here) that a startup load names: says how to
    // turn it on in the load-error window, where the GUI would otherwise exit. False for any other system.
    bool refuse_off_on_host(jsm::systems system);
    // The mode id refuse_off_on_host refused, while its load error shows: the error can turn it on.
    std::string load_error_enable_mode{};
    // The load error is the Windows Hypervisor Platform's (machine_can_run): why it is not there, and its feature
    // turned on (whp_job) or Windows restarted from the error and from the first run's screen.
    bool load_error_whp = false;
    bool whp_known_read = false;
    whp_setup::facts whp_known{};
    whp_setup::reason whp_reason{whp_setup::reason::unknown};
    whp_setup::job whp_job{};
    whp_setup::job_state whp_seen{whp_setup::job_state::idle};
    std::string whp_restart_error{};
    void whp_refresh();
    void whp_poll();
    std::string whp_text() const;
    void whp_restart();
    // The EL1 worker stopped on a failure while running: shown once, the machine paused.
    bool show_machine_stopped = false, machine_stopped_reported = false;
    std::string machine_stopped_message{};
    std::string el1_failure_reason{}; // why the resident run could not start or stopped (el1_start_failed)
    bool show_bios_warning = false;
    jsm::systems bios_warning_system{}; // which system the warning modal is for (download target)
    BiosDownload bios_download; // background on-demand BIOS fetch, driven from render_bios_warning()
    enum class bios_resume_kind { none, boot, load_path, load_machine };
    struct {
        bios_resume_kind kind{bios_resume_kind::none};
        jsm::systems system{};
        std::string path;
        bool is_folder{};
        std::string media; // load_machine: the media it opens with (load_machine_bundle)
    } bios_resume;

    struct machine_import_job {
        std::thread worker;
        std::atomic<u64> bytes_copied{};
        std::atomic<bool> cancel{};
        std::atomic<bool> done{};
        std::atomic<bool> succeeded{};
        std::string source;
        std::string destination;
        std::string slot_id;
        std::string error;
        u64 disk_size{};
        bool active{};
    } machine_import;

    struct {
        bool open{};
        bool change{};
        bool x360{}; // the Xbox 360's drive (answer_x360_disk_choice)
        std::string error;
        std::string media;
    } xbox_disk_choice;
    std::string xbox_disk_override;
    // The Xbox 360's hard drive the question just chose, for the start it asked for.
    std::string x360_disk_override;
    std::string pending_xbox_launch;
    // A machine is built only once the one before it is torn down (reap_fsys, at the top of the next
    // frame): its VM, memory, disc copies, renderer and files go first, then this starts the new one.
    std::function<void()> start_after_reap;
    bool wait_for_teardown(std::function<void()> start); // false: nothing waits to be torn down
    void build_machine_bundle(const char *path, const struct machine_bundle_manifest &manifest,
                              const std::string &media_path);

    struct save_mgr_slot_cache {
        bool populated = false;
        bool attempted = false;
        std::string timestamp;
        std::unique_ptr<my_texture> thumb;
    };
    std::array<save_mgr_slot_cache, 10> save_manager_slot_cache{};
    full_system *save_manager_cache_owner = nullptr;
    bool save_manager_was_showing = false;

    void render_settings_window();
    void render_settings_page_general();
    void render_settings_page_audio();
    void render_settings_page_bios();
    void render_settings_page_hotkeys();
    void render_settings_page_input();
    void render_settings_page_options();
    void render_settings_page_compatibility();
    void render_settings_page_dev();
    void render_settings_page_systems();
    void render_save_manager();
    // The Xbox's game saves (xbox_saves_page): System > Xbox Saves.
    void render_xbox_saves_window();
    void render_xbox_save_manager();
    // The Xbox 360's title updates and downloads (xbox360_title_updates_page): System > Game Content.
    void render_xbox360_title_updates_window();
    // Before a 360 starts: the disc's game brought in line on its drive from the game content library.
    void sync_xbox360_game_content();
    xbox360_title_updates_page xbox360_updates;
    // Its hard drive: which one, another chosen or made, arcade games put on it or taken off (the 360's settings in the console
    // interface; System > Hard Drive).
    void render_xbox360_drive_window();
    xbox360_drive_page xbox360_drives;
    bool show_xbox360_drives{};
    bool xbox360_drives_was_showing{};
    int xbox360_drives_take_off{-1};
    // "Protect my saves" (xbox360_saves_page.cpp): a 360's saves backed up before each run, and a game's earlier saves.
    xbox360_saves_page xbox360_saves;
    [[nodiscard]] std::string x360_backups_root() const;
    [[nodiscard]] bool x360_saves_protected(u32 title);
    bool x360_saves_hold_launch();     // the last run ended badly: back to the saves of before it?
    bool x360_large_saves_hold_launch(u32 title); // large ones: keep copying them?
    void protect_x360_saves(const std::string &drive, const std::string &disc);
    void poll_x360_saves();            // each frame
    void end_x360_saves_run();
    void watch_x360_saves();           // each save a game makes copied as it is done, on a thread of its own
    std::thread x360_saves_watcher;
    std::atomic<bool> x360_saves_watch_ends{};
    bool x360_saves_asking{};          // the question is up
    bool x360_saves_on{};              // the running machine's saves are protected
    std::string x360_saves_mark;       // the running game's mark, a file that goes as it ends well
    const full_system *x360_saves_for{};
    // An arcade game or a demo started from its file goes on the drive first, and the start waits (xbox360_title_install.cpp).
    bool x360_title_install_holds_launch();
    void poll_x360_title_install();
    void close_x360_title_notice();
    const full_system *x360_title_for{};
    std::string x360_title_name, x360_title_notice_title;
    u64 x360_title_since_ms{};
    bool x360_title_waits{}, x360_title_notice{}, x360_title_placed{}, x360_title_off{};
    bool show_xbox360_updates{};
    bool xbox360_updates_was_showing{};
    int xbox360_updates_power{-1};
    // A 360 game's first launch asks whether to look for a title update for it (xbox360_update_ask.cpp), and waits for the answers.
    enum class x360_update_steps { none, asking, looking, offering, downloading };
    x360_update_steps x360_update_step{x360_update_steps::none};
    bool x360_update_answered{};       // the launch that follows asks no more
    bool x360_update_waiting_notice{}; // "Checking…" or "Downloading…" is up
    u32 x360_update_title{};
    u64 x360_update_until_ms{};
    const full_system *x360_update_for{}; // the machine waiting
    bool x360_updates_hold_launch();
    void look_for_x360_update();
    void poll_x360_update();           // each frame
    void close_x360_update_wait();
    void tell_x360_no_update(std::string why);
    void tell_x360_no_answer();
    void start_after_x360_updates();
    // A 360 game's first launch asks whether its disc is scanned for shaders (xbox360_disc_scan_ask.cpp), once the other
    // shader bars are through; the answer is kept for the game, and the Updates and DLC page changes it.
    enum class x360_disc_scan_answers { unasked, yes, no };
    [[nodiscard]] x360_disc_scan_answers x360_disc_scan_answer(u32 title);
    void set_x360_disc_scan_answer(u32 title, bool yes);
    void note_x360_disc_scan_title();
    bool x360_disc_scan_holds_start();
    u32 x360_disc_scan_title{};     // the starting game's; 0: its disc's title is not known
    bool x360_disc_scan_asking{};   // the question is up
    bool x360_disc_scanning{};      // this start reads the disc (the bar says so)
    void render_xbox_saves_page(xbox_saves_page &page);
    xbox_saves_page xbox_saves;
    // Its Game Content tab (xbox_content_page): the library's content and updates and what the disk holds.
    void render_xbox_content_tab();
    xbox_content_page xbox_content;
    bool xbox_content_listed{}; // read since the window opened or the Xbox powered on or off
    bool show_xbox_saves{};
    bool xbox_saves_was_showing{};
    int xbox_saves_power{-1}; // the machine's power state when the list was read
    xbox_saves_page xbox_save_manager{true};
    bool show_xbox_save_manager{};
    bool xbox_save_manager_was_showing{};
    i32 xbox_save_manager_power{-1};
    bool xbox_saves_title_data{}; // exports include the title's TDATA
    // The patches of the game in the drive (xbox_patches_page.cpp): the full GUI's window and the console's page.
    struct xbox_patch_view {
        bool ok{};
        std::string why; // when not: why there is nothing to show
        u32 title{};
        std::string sha1, title_name;
        std::vector<xbox_patches::entry> entries;
        struct state {
            std::string name, result;
            bool ok{};
        };
        std::vector<state> statuses;
    };
    enum class xbox_patch_change_kind { add, on, widescreen, remove };
    xbox_patch_view xbox_patch_view_now();
    bool xbox_patch_change(xbox_patch_change_kind kind, const std::string &file, bool value, std::string &message);
    static std::string xbox_patch_status_text(const xbox_patch_view &view, const xbox_patches::entry &entry);
    void render_xbox_patches_window();
    bool show_xbox_patches{};
    std::string xbox_patch_message;
    struct {
        std::string title, save, name;
        std::vector<std::pair<std::string, std::string>> saves; // or the selected saves, as (title, save) IDs
        std::vector<std::string> names;
    } xbox_saves_delete; // the save (or saves) the delete question is about
    void render_media_window();
    void render_peripheral_tree();
    void render_machine_configuration_window();
    void render_xbox_peripherals_window();

    char *debugger_cols[3];
    constexpr static size_t debugger_col_sizes[3] = { 10 * 1024, 100 * 1024, 500 * 1024 };

};

// The running Xbox's controller expansion slots and the memory units in them (imgui_emusyne_app::memory_unit_slots).
std::vector<imgui_emusyne_app::memory_unit_slot> xbox_memory_unit_slots(const full_system &fsys);
