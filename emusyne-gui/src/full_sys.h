#pragma once

#include <filesystem>
#include <initializer_list>
#include <vector>
#include <string>
#include <map>
#include <set>
#include <memory>
#include <optional>
#include <atomic>
#include <chrono>
#include <string_view>
#include "build.h"
#include "helpers/int.h"
#include "chd_loader.h"
#include "chd_source.h"
#include "host_fs_dir.h"
#include "bios_service.h"
#include "host_profile.h"

class AppSettings; // forward declaration — full definition in app_settings.h
class voice_audio;

enum class DisplayLayout : u32 {
    TopBottom = 0,       // top screen above bottom screen
    Swapped,             // bottom screen above top screen
    SideBySide,          // top on left, bottom on right
    BigTopLittleBottom,  // top gets ~75% of height
    BigBottomLittleTop,  // bottom gets ~75% of height
    SeparateWindows,     // windowed only: two separate OS windows
    COUNT
};
static inline const char* display_layout_name(DisplayLayout l) {
    switch (l) {
        case DisplayLayout::TopBottom:          return "Top/Bottom";
        case DisplayLayout::Swapped:            return "Swapped";
        case DisplayLayout::SideBySide:         return "Side by Side";
        case DisplayLayout::BigTopLittleBottom: return "Big Top";
        case DisplayLayout::BigBottomLittleTop: return "Big Bottom";
        case DisplayLayout::SeparateWindows:    return "Separate Windows";
        default:                                return "?";
    }
}

#include "helpers/sys_interface.h"
#include "helpers/hardware_configuration.h"
#include "helpers/input_record.h"
#include "helpers/machine_instance.h"
#include "net/router.h"
#include "helpers/physical_io.h"
#include "helpers/debugger/debugger.h"
#include "helpers/cvec.h"

#include "my_texture.h"

#include "audiowrap.h"


#define MAX_IMAGE_VIEWS 5

struct system_io {
    system_io() {
        for (auto & i : p) {
            i.up = i.down = i.left = i.right = nullptr;
            i.fire1 = i.fire2 = i.fire3 = nullptr;
            i.fire4 = i.fire5 = i.fire6 = nullptr;
            i.shoulder_right = i.shoulder_left = nullptr;
            i.start = i.select = nullptr;
        }
        ch_power = ch_reset = ch_pause = nullptr;
    }
    struct CDKRKR {
        HID_digital_button* up;
        HID_digital_button* down;
        HID_digital_button* left;
        HID_digital_button* right;
        HID_digital_button* fire1;
        HID_digital_button* fire2;
        HID_digital_button* fire3;
        HID_digital_button* fire4;
        HID_digital_button* fire5;
        HID_digital_button* fire6;
        HID_digital_button* shoulder_left;
        HID_digital_button* shoulder_right;
        HID_digital_button* start;
        HID_digital_button* select;
    } p[4]{};
    struct kb {
        //SDL_KeyCode
        //HID_digital_button* 1
    };
    HID_digital_button* ch_power;
    HID_digital_button* ch_reset;
    HID_digital_button* ch_pause;
};

enum full_system_states {
    FSS_pause,
    FSS_play
};

struct fssothing {
    ImVec2 uv0, uv1;
    float x_size, y_size;
};

struct W2FORM {
    my_texture tex{};
    bool enabled{};
    debug::waveform2::wf *wf{};
    u32 szpo2{256};
    bool output_enabled{true};
    u32 height{80}, len{200};
    std::vector<u8> drawbuf{};
};

class WFORM {
public:
    my_texture tex{};
    bool enabled{};
    debug_waveform *wf{};
    bool output_enabled{true};
    u32 height{};
    std::vector<u8> drawbuf{};
};

struct W2VIEW {
public:
    debug::waveform2::view *view{};
    std::vector<W2FORM> waveform2s{};
    bool did_textures{};
};

class WVIEW {
public:
    waveform_view *view{};
    std::vector<WFORM> waveforms{};
};

class CVIEW {
public:
    bool enabled{};
    debugger_view *view;
};

class IVIEW {
public:
    bool enabled{};
    debugger_view *view{};
    my_texture texture;
};

class DLVIEW {
public:
    bool enabled{};
    debugger_view *view{};
};

class CLVIEW {
public:
    bool enabled{};
    debugger_view *view{};
};

class DVIEW {
public:
    debugger_view *view{};
    std::vector<disassembly_entry_strings> dasm_rows{};
};

// Decoded thumbnail data read from a .jsst save slot
struct slot_thumbnail {
    u32 width  = 0;
    u32 height = 0;
    std::vector<u8> rgba; // width * height * 4 RGBA bytes
    std::string timestamp; // ISO-8601 string from meta.ini, may be empty
    bool valid = false;   // true if RGBA pixels were decoded successfully
};

static constexpr i32 JSST_VERSION_MAJOR = 3;
static constexpr i32 JSST_VERSION_MINOR = 0;

struct machine_bundle_switch {
    device_instance_id device_id{};
    std::string interface_id;
    std::string control_id;
    u32 state{};
};

struct machine_bundle_store {
    device_instance_id device_id{};
    std::string interface_id;
    std::vector<u8> data;
};

struct machine_bundle_manifest {
    u32 version{};
    std::string id;
    std::string name;
    std::string anchor_slot_id;
    std::string anchor_path;
    std::string shared_folder_path;
    bool shared_folder_read_only{true};
    jsm::systems system{};
    machine_construction_request construction;
    input_record_header topology;
    std::vector<machine_bundle_switch> chassis_switches;
    std::vector<machine_bundle_store> persistent_stores;
};

bool read_machine_bundle(const char *path, machine_bundle_manifest &manifest);
bool find_machine_bundle_for_anchor(jsm::systems system, std::string_view anchor_path, std::string &bundle_path);
bool machine_container_disk_region(std::string_view path, u64 &offset, u64 &size);
struct core_mode_description;
struct core_family_description;
bool core_mode_off_here(const core_mode_description &mode);
bool gui_mode_needs_opt_in(const core_mode_description &mode);
bool gui_mode_offered(const core_mode_description &mode, bool opted_in);
// A system whose every mode is experimental (in development, or held back from the release): the system
// lists show it with "(experimental!)" after its name, it is off until chosen, and choosing it offers its modes.
bool gui_family_experimental(const core_family_description &family);
// Whether a system is among the chosen ones (Settings > Systems). One a build has alone is always chosen.
bool gui_family_chosen(const AppSettings &settings, const core_family_description &family);
// A system's name in the system lists.
std::string gui_family_list_label(const core_family_description &family);
// A mode the build offers: built, and opted in when in development (Settings > Experimental Cores), or of an
// experimental system that is chosen. gui_mode_chosen: its system is chosen too, so the interfaces offer it.
bool gui_mode_available(const AppSettings &settings, const core_mode_description &mode);
bool gui_mode_chosen(const AppSettings &settings, const core_mode_description &mode);
i32 implied_option_default(const AppSettings &settings, const char *core_key, jsm::systems kind,
                           const char *key, i32 fallback);
// The Xbox's sound from the game to the host output, as the Audio settings and the output make it. Decided by,
// first to last: an Advanced override (headphones_spatial, speakers_layout, xbox_sensaura_xtc), then 5.1 surround
// sound with Listening on and its Headphones or Speakers downmix, then the platform's defaults for those.
struct xbox_audio_route {
    enum class endpoint_kind : u8 { headphones = 1, speakers = 2 };
    // What the host does with the game's sound. The numbers are no option's.
    enum class render_kind : u8 {
        console_stereo = 0, // the console's own stereo, a 2-channel ring
        discrete_51,        // the 5.1 to the output's own channels
        fold,               // Symphony fold: the 5.1 folded to stereo (ITU-R BS.775)
        binaural,           // Symphony binaural
        os_mac,             // Apple's spatial mixer
        os_windows,         // the Windows spatial bed (Sonic, Atmos)
    };
    // The Headphones and Speakers downmix choices (headphones_downmix, speakers_downmix).
    static constexpr i32 downmix_binaural = 0, downmix_fold = 1, downmix_os = 2;

    endpoint_kind endpoint{endpoint_kind::speakers};
    render_kind render{render_kind::console_stereo};
    bool surround{true};           // 5.1 surround sound, as set
    bool advanced_override{false}; // an Advanced option decided the route, not the settings above
    bool os_fallback{false};       // the downmix asked for the operating system's, which is off here
    bool sensaura_xtc{false};
    bool dsp_accurate{true};
    i32 dsp_mode{1}; // xbox_dsp_emulation as the core takes it: 1 On, 2 Symphony, 0 Off
    u32 ring_channels{6};
    u32 host_channels{2};
    bool os_spatial_available{false};
    bool discrete_51_available{false}; // the output has more than two channels
    bool wide_output{false};           // more than two speakers: not a 7.1 mix Windows renders for headphones
    bool speakers_51_available{false}; // 5.1 Surround for speakers: discrete, or macOS's spatial mixer
    bool mac_spatial{false};
    audio_sink_preference sink_preference{audio_sink_preference::miniaudio_out};
    bool force_stereo_output{false};
    audio_downmix_mode downmix{audio_downmix_mode::itu_bs775};

    [[nodiscard]] u32 signature() const noexcept {
        return static_cast<u32>(endpoint)
             | (static_cast<u32>(render) << 4)
             | (static_cast<u32>(sensaura_xtc) << 12)
             | (static_cast<u32>(mac_spatial) << 14)
             | (static_cast<u32>(sink_preference) << 16)
             | (static_cast<u32>(force_stereo_output) << 18)
             | (static_cast<u32>(downmix) << 20);
    }
};
xbox_audio_route resolve_xbox_audio_route(const AppSettings &settings, const char *core_key, bool force_probe = false);
bool xbox_audio_option_visible(std::string_view key, const AppSettings &settings, const char *core_key);
// The options that choose the host's route (Listening on, the downmixes, the Advanced routes): an apply_live_xbox_audio
// after a change.
bool xbox_audio_route_key(std::string_view key);
bool xbox_audio_option_live(std::string_view key, const AppSettings &settings, const char *core_key,
                            u32 active_ring_channels);
void sync_xbox_audio_option_change(AppSettings &settings, const char *core_key, std::string_view key,
                                   i32 new_value, jsm_system *sys = nullptr);
// Audio DSPs as the core takes them (option_changed): 1 On, 2 Symphony, 0 Off; Automatic resolved.
i32 xbox_dsp_mode(const AppSettings &settings, const char *core_key);
bool create_blank_machine_container(std::string_view path, const blank_media_profile_description &profile,
    std::string &error);
bool import_machine_container(std::string_view source_path, std::string_view destination_path,
    std::atomic<u64> *bytes_copied, const std::atomic<bool> *cancelled, std::string &error);

struct full_system {
public:
    struct vk_context *device{};
    void platform_setup(struct vk_context *device_in) { device = device_in; }
    std::unique_ptr<machine_instance> machine{};
    std::unique_ptr<NET::router> network{};
    jsm_system *sys{};
    machine_construction_request construction_request{};
    machine_runtime_config runtime_config{};
    bool has_construction_request{};
    std::string machine_bundle_id;
    std::string machine_bundle_name;
    std::string machine_bundle_path;
    std::string machine_anchor_slot_id;
    std::string machine_anchor_path;
    std::vector<machine_bundle_store> machine_store_seeds;
    debugger_interface dbgr{};

    multi_file_set ROMs;
    multi_file_set BIOSes;
    std::string launch_path{};
    // The running game's settings id: a hash of its port_layout_key (the Xbox disc's title id, else the game
    // file's name), so moving the library keeps a game's settings. Empty with no game.
    [[nodiscard]] std::string game_settings_id() const;
    // The id before 12-09 (a hash of the game file's full path), to carry its settings over.
    [[nodiscard]] std::string legacy_game_settings_id() const;
    [[nodiscard]] std::string xbox_disc() const;
    std::vector<WVIEW> waveform_views;
    std::vector<W2VIEW> waveform2_views;
    std::vector<DVIEW> dasm_views;
    std::vector<CVIEW> console_views;

    bool screenshot{};
    bool host_display{};
    bios_sources bios_source;
    char status_msg[256]{};
    double status_msg_time = -9999.0;
    system_io inputs;
    std::vector<JSM_AUDIO_CHANNEL *> audiochans;
    bool has_played_once{};
    bool enable_debugger{};
    u32 worked;

    std::unique_ptr<chd_load_job> chd_load;
    AppSettings *chd_load_settings = nullptr;
    std::string chd_load_label;
    chd_async_owner disc_async;
    bool is_loading() const { return static_cast<bool>(chd_load); }
    f32 load_progress() const { return chd_load ? chd_load_fraction(*chd_load) : 1.0f; }
    bool tick_disc_load(uint64_t budget_ns);
    void abort_disc_load();
    void finalize_system_load(AppSettings *settings);

    audiowrap audio{};
    std::vector<u32> available_audio_rates; // cached from probe_available_rates()

    u32 debugger_setup{};

    full_system() {
        sys = nullptr;
        //cvec_ptr_init(&dasm);
        worked = 0;
        run_state = FSS_pause;
    }

    ~full_system();
    full_system_states run_state;

    struct pio_ref {
        physical_io_device *vec{};

        physical_io_device &get() { return *vec; }
        const physical_io_device &get() const { return *vec; }
        void bind(physical_io_device *pio) { vec = pio; }
    };

    struct fsio {
        pio_ref touchscreen{};
        pio_ref lightgun{};       // the light gun the host mouse aims: one of lightguns, or none
        pio_ref lightguns[4]{};   // by port, as the controllers (port N's gun is player N's)
        pio_ref controller1{};
        pio_ref controller2{};
        pio_ref controller3{};
        pio_ref controller4{};
        pio_ref display{};
        pio_ref display2{};
        pio_ref chassis{};
        pio_ref keyboard{};
        pio_ref hex_keypad{};
        pio_ref mouse{};
        pio_ref cartridge_port{};
        pio_ref disk_drive{};
        pio_ref audio_cassette{};
        pio_ref removable_storage{};
        pio_ref nvram{};
        std::vector<physical_io_device *> voices{}; // HID_VOICE: headsets (voice_audio opens their host devices)

        fsio() = default;
    } io{};
    // The app's host audio for voice devices; their host devices close (release_voices) before the device tree
    // changes or the machine goes, since the devices' rings go with them.
    voice_audio *voice{};
    void release_voices();

    struct {
        float u_overscan, v_overscan;
        fssothing with_overscan;
        fssothing without_overscan;
        JSM_DISPLAY *display;
        my_texture backbuffer_texture;
        void *backbuffer_backer{};
        bool blank_until_next_frame{};
        u64 blank_frame{};

        double x_scale_mult, y_scale_mult;

        u32 declared_width{}, declared_height{};
        u32 declared_max_width{}, declared_max_height{};
        u32 declared_aspect_width{}, declared_aspect_height{};
        u32 declared_aspect_anchor{};
        u32 declared_reference_width{}, declared_reference_height{};
        u32 declared_minimum_width{}, declared_minimum_height{};
        u32 declared_overscan_left{}, declared_overscan_right{};
        u32 declared_overscan_top{}, declared_overscan_bottom{};
        u32 layout_width{}, layout_height{};
        u64 geometry_revision{};
        f64 frame_rate{};

        bool hide_overscan, nearest_neighbor;
    } output{};

    struct {
        fssothing with_overscan;
        fssothing without_overscan;
        JSM_DISPLAY *display{};
        my_texture backbuffer_texture;
        void *backbuffer_backer{};
        double x_scale_mult{1}, y_scale_mult{1};
        u32 declared_width{}, declared_height{};
        u32 declared_max_width{}, declared_max_height{};
        u32 declared_aspect_width{}, declared_aspect_height{};
        u32 declared_aspect_anchor{};
        u32 declared_reference_width{}, declared_reference_height{};
        u32 declared_minimum_width{}, declared_minimum_height{};
        u32 layout_width{}, layout_height{};
        u64 geometry_revision{};
        bool nearest_neighbor{};
    } output2{};

    struct {
        memory_view *view{};
    } memory;

    struct {
        source_listing::view *view{};
    } source_listing;

    struct {
        my_texture texture;
        events_view *view{};
    } events;

    std::vector<IVIEW> images;
    std::vector<DLVIEW> dlviews;
    std::vector<CLVIEW> command_lists;

    [[nodiscard]] ImVec2 output_size() const;
    [[nodiscard]] ImVec2 output_uv0() const;
    [[nodiscard]] ImVec2 output_uv1() const;
    [[nodiscard]] bool has_second_display() const;
    void setup_display2();
    void sync_display_configuration();
    void update_display_layout(u32 width, u32 height);
    void update_display2_layout(u32 width, u32 height);
    void present2();

    // Multi-screen layout
    DisplayLayout current_layout{DisplayLayout::TopBottom};
    DisplayLayout fav_layout[2]{DisplayLayout::SideBySide, DisplayLayout::Swapped};
    void cycle_layout();
    void set_layout(DisplayLayout l);
    [[nodiscard]] bool uses_composite_layout() const;
    void load_layout_settings(AppSettings& settings);
    void save_layout_settings(AppSettings& settings);
    void setup_persistent_store(persistent_store &ps, multi_file_set &mfs);
    void setup_persistent_store(persistent_store &ps, const char *path);
    // After the primary cart/memcard store is set up, discover and set up any additional
    // persistent stores the system exposes (HID_NVRAM PIOs), each in its own <stem>.<ext> file.
    void setup_aux_persistent_stores();
    void reconcile_attached_persistent_stores(bool mount_unready = true);
    // force=true flushes regardless of the throttle interval (exit, close, pause, save-state).
    void sync_persistent_storage(bool force = false);
    void close_persistent_storage();
    // Called after insert_media succeeds. Updates ROMs and primes pending_sram
    // so that a subsequent apply_core_options points saves at the inserted media.
    void on_media_inserted(physical_io_device &pio, const char *path, bool is_folder);
    void update_touch(i32 x, i32 y, i32 button_down);
    void update_lightgun(i32 x, i32 y, i32 trigger, i32 start, i32 b);
    // The port whose light gun the host mouse aims (io.lightgun): 1..4, 0 none, -1 the first gun plugged in.
    // Kept across refresh_live_hardware.
    int mouse_gun_port{-1};
    void set_mouse_gun_port(int port);
    // The port of a light gun's pio (io.lightguns), 0 if none.
    int lightgun_port(const physical_io_device *pio) const;
    // Each port's on-screen gun buttons (its virtual gun window), by port - 1.
    struct gun_virtual_state {
        u32 trigger{}, reload{}, start{}, b{};
        u32 up{}, down{}, left{}, right{};
    } gun_virtual[4]{};
    void update_mouse(i32 x, i32 y, i32 button_down, bool valid);
    void blank_display();

    struct managed_store {
        persistent_store *ps{};
        device_instance_id device_id{};
        std::string interface_id{};
    };
    std::vector<managed_store> active_stores;
    std::set<std::string> said_save_files;
    void close_one_store(persistent_store *ps);

    AppSettings *app_settings{};
    std::string cur_core_key;
    double sram_last_sync{-1e9};        // ImGui time of the last disk flush (throttle reference)
    i32 persistent_store_sync_interval_ms{10000};
    bool persistent_store_sync_on_pause{true};

    // --- RTC bridge (HID_RTC PIO) ------------------------------------------------------------
    struct JSM_RTC *find_rtc();         // the present HID_RTC PIO's data, or null
    void update_rtc(bool ff_active);    // per-frame: refresh wall-clock, handle boot/FF (re)seed
    void render_rtc_window();           // ImGui window; no-op unless an RTC PIO is present
    bool rtc_default_user{false};       // settings: start in user-time instead of wall-clock
    bool rtc_ff_uses_user{true};        // settings: fast-forward switches to user-time
    bool rtc_booted{false};             // initial seed done this session
    i64 pinned_rtc_epoch{-1};
    bool bench_isolate_saves{false};
    // apply_configured_resource_bindings is putting the remembered media back: what it binds is not a new choice.
    bool restoring_resource_bindings{false};
    std::string record_scratch_dir;
    u64 record_scratch_sequence{};
    std::string scratch_card_path(const physical_io_device &pio);
    bool rtc_ff_prev{false};            // FF edge detection
    bool rtc_window_open{false};

    // Save/SRAM directory preferences (synced from AppSettings via apply_core_options)
    bool restore_persistent_stores_from_state{};
    bool states_in_saves_dir{false};    // put .jsst files in central saves dir
    bool sram_in_saves_dir{false};      // put .sram files in central saves dir
    bool universal_memcard{false};      // use a single shared memory card file

    std::string state_save_dir{};       // computed path for save-state files
    std::string sram_save_dir{};        // computed path for SRAM files
    std::string core_saves_dir{};
    std::string moved_saves_dir{};
    void choose_saves_dirs(const std::string &global_saves, const std::string &core_key);
    void adopt_moved_store(const char *path);

    // Deferred SRAM setup: load_current_ROMs records the store; apply_core_options
    // calls setup_persistent_store once the correct path is known.
    struct PendingSRAM {
        persistent_store *ps{};
        bool              valid{false};
    } pending_sram;
    u32  setup_system_from_path(jsm::systems which, const char *path, bool is_folder,
                                AppSettings *settings = nullptr,
                                const machine_construction_request *request = nullptr);
    // Boot the system into its BIOS/shell without inserting any media.
    void setup_system_bios_only(jsm::systems which, AppSettings *settings = nullptr,
                                const machine_construction_request *request = nullptr);
    std::string last_setup_error{};
    bool setup_system_from_machine_bundle(const char *path, const machine_bundle_manifest &manifest,
        AppSettings &settings);
    bool establish_machine_bundle(AppSettings &settings);
    bool persist_machine_bundle();
    bool is_machine_anchor(std::string_view path) const;
    bool is_machine_anchor_candidate(std::string_view path) const;
    void destroy_system();
    void save_state_to_slot(int slot);

    // Set by load_state_from_slot when the saved version != current version.
    // The GUI renders a one-shot warning modal then clears these.
    bool load_bios_warned = false;
    char load_bios_warning_str[512]{};

    // GUI-triggered chassis button pulses, indexed by JKEYS (DBCID) value.
    // Set by the Play-window chassis UI; consumed (and cleared) by update_input
    // before the core runs.  Momentary buttons pulse for one frame; switches
    // use this to signal a toggle request.
    bool chassis_gui_pulse[DBCID_end + 1]{};

    std::map<const physical_io_device *, std::string> media_paths;
    std::vector<std::string> missing_resources;
    std::string media_refusal;
    std::vector<std::string> media_notes;
    disc_reader machine_disk_reader{};
    std::weak_ptr<void> machine_disk_owner;
    std::string machine_disk_path;
    bool use_resource_binding_overrides{};
    std::vector<std::pair<std::string, std::string>> resource_binding_overrides;

    std::unique_ptr<host_fs_dir> shared_folder;
    std::string shared_folder_path;
    bool mount_shared_folder(const char *path, bool read_only);
    void unmount_shared_folder();

    // Cassette deck transport state
    enum class CassetteState { Stopped, Playing } cassette_state = CassetteState::Stopped;

    // Insert medium from a file (or folder) into the given IO device.
    // Constructs the multi_file_set, calls the core's insert callback, stores path.
    // Returns true on success.
    bool insert_media(physical_io_device &pio, const char *path, bool is_folder, bool remember = true);
    std::string media_display_path(const physical_io_device &pio) const;
    // An Xbox game disc's own title: default.xbe's certificate.
    const std::string &display_name();
    std::string display_title_source, display_title;
    std::string rom_title;
    bool media_change_allowed(const physical_io_device &pio) const;
    bool bind_launch_resource(std::string_view slot_id, const char *path, config_apply_phase phase,
        bool is_folder = false, bool remember = true);
    bool eject_launch_resource(std::string_view slot_id, config_apply_phase phase = CAP_runtime, bool remember = true);
    void set_resource_binding_overrides(const std::vector<std::pair<std::string, std::string>> &bindings);
    bool apply_configured_resource_bindings(AppSettings *settings, std::string_view launch_slot = {});
    const resource_reference_description *launch_resource_for_media(const physical_io_device &pio) const;
    const resource_reference_description *launch_resource_for_path(std::string_view path) const;
    std::string peripheral_profile_game_id() const;
    // The game whose port layout this is (AppSettings::get_game_port_layout), set when the layout is applied
    // (apply_core_options): an Xbox disc's title id ("xbox.title:4d530004"), else the game's media identity
    // (its file's name, a multi-file image's folder); empty with no game (a BIOS). Never the machine bundle's id.
    std::string port_layout_key;
    [[nodiscard]] std::string compute_port_layout_key() const;
    // The machine's own layout before a saved machine's peripherals were restored: a game with no layout and no
    // system profile starts from it, not from what the bundle last held.
    peripheral_profile construction_layout;
    bool has_construction_layout{};
    bool from_machine_bundle{}; // started from a saved machine: its ports are the bundle's while no game is in
    // A device plugged in only because an input (the keyboard, a pad, the mouse) is assigned to its port: it follows
    // the input (reconcile_follow_plugs unplugs it when nothing is assigned there any more) and a saved layout holds
    // the port as it was before (empty). By port path.
    struct follow_plug {
        std::string type;
        int port{};
        bool for_title{}; // the microphone the running title is played with (microphone_notice.h), not an input's
        bool card{};      // a memory unit for the card its slot had last
    };
    std::map<std::string, follow_plug> auto_plugged;
    bool capture_layout(peripheral_profile &profile) const;
    // Notes the ports an input's plug on port `port` filled between two captures.
    void note_auto_plug(const peripheral_profile &before, const peripheral_profile &after, int port);
    // A layout that is not one the user chose for this game: its light guns become the port's standard controller,
    // or nothing where the port may be empty (a gun is only ever the user's choice for a game).
    void strip_light_guns(peripheral_profile &profile) const;
    // A user's change between two captures: those ports are the user's now.
    void note_user_change(const peripheral_profile &before, const peripheral_profile &after);
    // The layout to save: `captured` with the pads' plugs taken back out.
    [[nodiscard]] peripheral_profile layout_to_save(const peripheral_profile &captured) const;

    // Eject / remove the medium in the given IO device
    // (calls unload_cart / remove_disc / remove_tape as appropriate).
    void eject_media(physical_io_device &pio, bool remember = true);

    bool mount_removable_storage(physical_io_device &pio, const char *path, bool remember = true);
    void eject_removable_storage(physical_io_device &pio);
    bool removable_storage_mounted(const physical_io_device &pio) const;
    std::string removable_storage_dir() const;
    std::string removable_storage_scope_label(const physical_io_device &pio) const;
    std::string removable_storage_default_path(const physical_io_device &pio, bool per_game) const;
    // The card an Xbox controller slot ("1B") had last (removable_storage_last_<slot>), if its file is there; empty: none.
    std::string xbox_last_card(const char *slot_id);
    std::string removable_storage_game() const;

    bool can_hide_overscan() const;
    bool should_hide_overscan() const;

    struct present_widget {
        char ini_key[64]{};
        debugger_widget widget;
    };
    std::vector<present_widget> present_widgets;
    void setup_present_widgets(AppSettings& settings, const char* core_key);
    void load_state_from_slot(int slot);
    bool slot_has_save(int slot) const;
    // Read screenshot + timestamp from a saved slot (does not load state)
    bool read_slot_thumbnail(int slot, slot_thumbnail& out) const;
    void do_frame();

    void apply_core_options(AppSettings& settings, const char* core_key);
    device_control_instance find_control(IO_CLASSES interface_kind, std::string_view semantic_id) const;
    bool set_chassis_control_state(std::string_view semantic_id, bool active);

    // True once at least one audio stream has been registered for this core.
    bool has_audio()         const { return audio.ok; }
    // Stereo pairs currently queued in the first (reference) stream.
    u32  audio_ring_queued() const { return audio.first_stream_queued(); }
    // Target stereo-pair count for the timing loop (~3.5 frames of the first stream).
    u32  audio_ring_target() const {
        u32 sr = audio.first_stream_sample_rate();
        return (audio.fps > 0.0f && sr > 0)
            ? (u32)((float)sr / audio.fps * 3.5f)
            : 2048u;
    }

    void check_new_frame();
    void update_fps_meter(double now);
    void reset_fps_meter();
    double actual_fps{};
    f64 actual_guest_mhz{};
    bool guest_mhz_available{};
    f64 actual_guest_busy{-1.0};
    u64 guest_cycles{}, guest_idle_cycles{}, guest_fence_cycles{}, guest_board_cycles{};
    void discard_audio_buffers();
    void begin_fastforward();
    void end_fastforward();
    void advance_time(u32 cycles, u32 scanlines, u32 frames);
    struct {
        u64 cycles = {};
        u32 scanlines = {};
        u64 frames = 0xFFFFFFFFFFFFFFFF;
    } int_time = {};
    struct {
        u64 frame{};
        double time{};
        u64 history_frames[240]{};
        u64 history_cpu_cycles[240]{};
        u64 history_idle_cycles[240]{};
        double history_times[240]{};
        u32 history_head{};
        u32 history_count{};
        bool initialized{};
    } fps_meter = {};
    framevars get_framevars() const;
    void present();
    void clear_output_screen();

    void blank_output_until_next_frame();
    void take_screenshot(void *where, u32 buf_width, u32 buf_height, bool whole_picture = false);
    std::string screenshot_game();
    std::string numbered_dump_base(const std::string &root, std::initializer_list<const char *> extensions);
    std::filesystem::path game_folder(const std::filesystem::path &root);
    std::filesystem::path screenshot_folder();
    void events_view_present();
    void pre_events_view_present();
    void waveform_view_present(WVIEW &wv);
    void waveform2_wf_present(W2FORM& wf);
    bool draw_waveform2(W2FORM& wf);
    void image_view_present(debugger_view &dview, my_texture &tex);
    void setup_audio(AppSettings *settings = nullptr);
    // The audio set up again, before the machine powers on: a route with other channels (5.1 surround sound
    // answered at the first Xbox start).
    void restart_audio(AppSettings &settings);
    // reprobe: the output is probed again first (an Audio option changed); the per-frame poll reads it as cached.
    void apply_live_xbox_audio(AppSettings &settings, bool force_reopen = false, bool reprobe = true);
    void poll_audio_backend(AppSettings *settings = nullptr);
    u32 active_audio_ring_channels{};
    u32 last_applied_audio_route_sig{};
    bool last_applied_mac_spatial{};
    bool xbox_audio_route_initialized{};
    i32 last_xbox_dsp_opt{-2};
    u32 last_audio_output_generation{};
    u32 last_audio_probes_landed{};
    void setup_tracing();
    void capture_screenshot_png(std::vector<u8> &out);
    bool set_port_device_type(device_instance_id parent_id, std::string_view port_id, std::string_view device_type_id);
    bool apply_peripheral_profile(const peripheral_profile &profile);
    [[nodiscard]] std::vector<physical_io_device *> live_pios() const;
    void refresh_live_hardware(bool mount_unready = true);

private:
    void clear_runtime_state();
    void load_current_ROMs();
    void debugger_pre_frame();
    void debugger_pre_frame_waveforms(waveform_view &wv);
    void setup_ios();
    void mount_unready_removable_storage();
    void setup_bios();
    void get_savestate_filename(char *pth, size_t sz);
    void get_slot_path(char *pth, size_t sz, int slot) const;
    bool resolve_slot_path_for_load(char *pth, size_t sz, i32 slot, bool *incompatible) const;
    void setup_display();
    void setup_debugger_interface();
    void add_dbglog_view(u32);
    void add_console_view(u32);
    void add_disassembly_view(u32);
    void add_image_view(u32);
    void add_command_list_view(u32);
    void add_waveform_view(u32 idx);
    void add_waveform2_view(u32 idx);
    void waveform_view_present(debugger_view &dview, WFORM &wf);
    void waveform2_view_present(debugger_view &dview, WFORM &wf);
    void w2_create_node_texture(W2VIEW &myv, debug::waveform2::view_node *node, bool force_create);
};

void newsys(full_system *fsys);
