#include <cassert>
#include <cstdio>
#include "qcow2_host.h"
#include "helpers/console_diagnostics.h"
#include <iostream>
#include <filesystem>
#include <cctype>
#include <algorithm>
//#include <SDL.h>
#include <stdlib.h>
#if !defined(_WIN32)
#include <pwd.h>
#include <unistd.h>
#endif
#include <cstring>
#include <cmath>
#include <charconv>
#include <array>
#include <fstream>
#include <stdlib.h>
#include <cstdio>
#include <string>
#include <system_error>
#include <mutex>
#include <optional>
#include <thread>

#include "build.h"
#include "my_texture.h"
#include "application.h"
#include "el1_execution_mode.h"
#include "tinyfiledialogs.h"
#include "helpers/sys_interface.h"
#include "helpers/local_time.h"
#include "helpers/cvec.h"
#include "helpers/memcard_naming.h"
#include "helpers/present/sys_present.h"
#include "helpers/debug.h"
#include "helpers/buf.h"
#include "full_sys.h"
#include "virtual_input.h"
#include "spatial_audio_mac.h"
#include "spatial_sound_win.h"
#include "voice_audio.h"
#include "bios_service.h"
#include "chd_loader.h"
#include "ccd_loader.h"
#include "disc_image.h"
#include "xiso_loader.h"
#include "raw_disc_source.h"
#include "helpers/physical_io.h"
#include "helpers/display_geometry.h"
#include "helpers/hardware_configuration.h"
#include "helpers/machine_container.h"
#include "helpers/debugger/debugger.h"
#include "helpers/user.h"
#include "miniz.h"
#include "nanosha256.h"
#include "emusyne_build_config.h"
#if EMUSYNE_HAS_CORE(xbox)
#include "system/xbox/xbox_bus.h"
#endif

static std::string xbox_disc_path(const jsm_system *sys, const machine_instance *machine,
                                  const machine_construction_request &request)
{
    if (!sys || sys->kind != jsm::systems::XBOX || !machine || !machine->devices || !request.mode) return {};
    for (const resource_reference_description &reference : request.mode->launch_resources)
        if (reference.id.value == "disc")
            if (const resource_binding_instance *binding = machine->devices->find_resource_binding(reference.id))
                return binding->backing_path;
    return {};
}

static std::string hash16(std::string_view identity)
{
    u64 hash = 1469598103934665603ull;
    for (u8 c : identity) { hash ^= c; hash *= 1099511628211ull; }
    char out[17];
    snprintf(out, sizeof(out), "%016llx", static_cast<unsigned long long>(hash));
    return out;
}

std::string full_system::game_settings_id() const
{
    const std::string key = port_layout_key.empty() ? compute_port_layout_key() : port_layout_key;
    return key.empty() ? std::string() : hash16(key);
}

std::string full_system::legacy_game_settings_id() const
{
    const std::string disc = xbox_disc_path(sys, machine.get(), construction_request);
    std::error_code ec;
    std::filesystem::path p;
    if (!disc.empty())
        p = std::filesystem::absolute(std::filesystem::path(disc), ec);
    else if (!ROMs.files.empty())
        p = std::filesystem::absolute(std::filesystem::path(ROMs.files[0].path) / ROMs.files[0].name, ec);
    else if (!launch_path.empty())
        p = std::filesystem::absolute(std::filesystem::path(launch_path), ec);
    else
        return {};
    std::string identity = (ec ? p : p.lexically_normal()).generic_string();
#if defined(_WIN32)
    // Windows paths are case-insensitive.
    std::transform(identity.begin(), identity.end(), identity.begin(),
                   [](u8 c) { return static_cast<char>(std::tolower(c)); });
#endif
    return hash16(identity);
}

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../vendor/stb_image_write.h"
#define STB_IMAGE_IMPLEMENTATION
#include "../vendor/stb_image.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
//#include "system/gb/gb_enums.h"

// mac overlay - 14742566
// i get to    - 88219648


#define TS(f,a,b,c) f.setup(device, a, b, c);



#ifndef MAX
#define MAX(a,b) ((a) > (b) ? (a) : (b))
#endif

static u32 get_closest_pow2(u32 b)
{
    //u32 b = MAX(w, h);
    u32 out = 128;
    while (out < b) {
        out <<= 1;
        assert(out < 0x40000000);
    }
    return out;
}

static const char *path_basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    const char *base = path;
    if (slash && slash + 1 > base) base = slash + 1;
    if (bslash && bslash + 1 > base) base = bslash + 1;
    return base;
}

static bool str_ends_with_zip(const char *path)
{
    size_t len = strlen(path);
    if (len < 4) return false;
    const char *ext = path + len - 4;
    return std::tolower(static_cast<u8>(ext[0])) == '.' &&
           std::tolower(static_cast<u8>(ext[1])) == 'z' &&
           std::tolower(static_cast<u8>(ext[2])) == 'i' &&
           std::tolower(static_cast<u8>(ext[3])) == 'p';
}

static bool str_ends_with_ci(const char *path, const char *suffix)
{
    size_t path_len = strlen(path);
    size_t suffix_len = strlen(suffix);
    if (path_len < suffix_len) return false;

    const char *p = path + path_len - suffix_len;
    for (size_t i = 0; i < suffix_len; i++) {
        if (std::tolower(static_cast<u8>(p[i])) != std::tolower(static_cast<u8>(suffix[i])))
            return false;
    }
    return true;
}

static u32 mfs_add_zip(multi_file_set *mfs, const char *zip_path)
{
    mz_zip_archive zip;
    memset(&zip, 0, sizeof(zip));

    if (!mz_zip_reader_init_file(&zip, zip_path, 0)) {
        printf("\nCould not open zip file %s", zip_path);
        return 0;
    }

    u32 added = 0;
    mz_uint num_files = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < num_files; i++) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat))
            continue;
        if (stat.m_is_directory || stat.m_is_encrypted || !stat.m_is_supported)
            continue;

        size_t uncomp_size = 0;
        void *buf = mz_zip_reader_extract_to_heap(&zip, i, &uncomp_size, 0);
        if (!buf) {
            printf("\nCould not extract %s from %s", stat.m_filename, zip_path);
            continue;
        }

        const char *name = path_basename(stat.m_filename);
        if (name[0]) {
            mfs->add_from_buf(name, zip_path, buf, uncomp_size);
            added++;
        }
        mz_free(buf);
    }

    mz_zip_reader_end(&zip);
    printf("\nLoaded %u file(s) from zip %s", added, zip_path);
    return added;
}

static bool zip_name_is_junk(const char *name)
{
    static const char *junk[] = {".txt", ".nfo", ".diz", ".sfv", ".md5", ".sha1",
                                  ".dat", ".xml", ".jpg", ".jpeg", ".png", ".pdf",
                                  ".doc", ".html", ".htm", ".url", ".ds_store", nullptr};
    for (i32 i = 0; junk[i]; i++) if (str_ends_with_ci(name, junk[i])) return true;
    return false;
}

static bool zip_name_is_disc_index(const char *name)
{
    static const char *disc[] = {".cue", ".gdi", ".ccd", ".toc", nullptr};
    for (i32 i = 0; disc[i]; i++) if (str_ends_with_ci(name, disc[i])) return true;
    return false;
}

static u32 mfs_add_zip_pick(multi_file_set *mfs, const char *zip_path, jsm::systems which)
{
    mz_zip_archive zip;
    memset(&zip, 0, sizeof(zip));
    if (!mz_zip_reader_init_file(&zip, zip_path, 0)) {
        printf("\nCould not open zip file %s", zip_path);
        return 0;
    }

    i32 best = -1, best_rank = -1;
    u64 best_size = 0;
    char best_name[256] = {0};
    bool is_disc = false;

    mz_uint num_files = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < num_files && !is_disc; i++) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat)) continue;
        if (stat.m_is_directory || stat.m_is_encrypted || !stat.m_is_supported) continue;
        const char *name = path_basename(stat.m_filename);
        if (!name[0]) continue;

        if (zip_name_is_disc_index(name)) { is_disc = true; break; }

        i32 rank = system_accepts_filename(which, name) ? 2 : (zip_name_is_junk(name) ? 0 : 1);
        if (rank > best_rank || (rank == best_rank && stat.m_uncomp_size > best_size)) {
            best = static_cast<i32>(i);
            best_rank = rank;
            best_size = stat.m_uncomp_size;
            snprintf(best_name, sizeof(best_name), "%s", name);
        }
    }
    mz_zip_reader_end(&zip);

    if (is_disc || best < 0)
        return mfs_add_zip(mfs, zip_path);

    memset(&zip, 0, sizeof(zip));
    if (!mz_zip_reader_init_file(&zip, zip_path, 0)) return 0;
    size_t usz = 0;
    void *buf = mz_zip_reader_extract_to_heap(&zip, static_cast<mz_uint>(best), &usz, 0);
    u32 added = 0;
    if (buf) {
        mfs->add_from_buf(best_name, zip_path, buf, usz);
        mz_free(buf);
        added = 1;
        printf("\nZip %s: chose '%s' (%llu bytes) of %u entr%s for system",
               zip_path, best_name, static_cast<unsigned long long>(usz), num_files,
               num_files == 1 ? "y" : "ies");
    }
    mz_zip_reader_end(&zip);
    return added;
}

static u32 mfs_add_gdi_path(multi_file_set *ROMs, const char *path)
{
    std::filesystem::path fpath = path;
    std::filesystem::path dir = fpath.parent_path();
    if (dir.empty()) dir = ".";

    ROMs->clear();
    ROMs->add(fpath.filename().string().c_str(), dir.string().c_str());
    if (ROMs->files.size() < 1 || ROMs->files[0].buf.size == 0) return 0;

    const char *gdi = static_cast<const char *>(ROMs->files[0].buf.ptr);
    size_t gdi_sz = ROMs->files[0].buf.size;
    const char *p = gdi;
    const char *end = gdi + gdi_sz;

    auto next_line = [&](char *out, size_t out_sz) -> bool {
        if (p >= end) return false;
        while (p < end && (*p == '\n' || *p == '\r')) p++;
        if (p >= end) return false;

        size_t i = 0;
        while (p < end && *p != '\n' && *p != '\r') {
            if (i + 1 < out_sz)
                out[i++] = *p;
            p++;
        }
        out[i] = 0;
        return true;
    };

    char line[512]{};
    if (!next_line(line, sizeof(line))) return 0;

    while (next_line(line, sizeof(line))) {
        if (!line[0]) continue;

        i32 track_no{};
        u32 start_lba{};
        i32 type{};
        i32 sector_size{};
        char fname[256]{};
        u32 file_offset{};

        // The filename may be quoted or bare.
        if (sscanf(line, "%d %u %d %d \"%255[^\"]\" %u",
                   &track_no, &start_lba, &type, &sector_size, fname, &file_offset) != 6 &&
            sscanf(line, "%d %u %d %d %255s %u",
                   &track_no, &start_lba, &type, &sector_size, fname, &file_offset) != 6)
            continue;
        ROMs->add(fname, dir.string().c_str());
    }
    return 1;
}

static u32 mfs_add_cue_path(multi_file_set *ROMs, const char *path)
{
    std::filesystem::path fpath = path;
    std::filesystem::path dir = fpath.parent_path();
    if (dir.empty()) dir = ".";

    ROMs->clear();
    ROMs->add(fpath.filename().string().c_str(), dir.string().c_str());
    if (ROMs->files.size() < 1 || ROMs->files[0].buf.size == 0) return 0;

    const char *cue = static_cast<const char *>(ROMs->files[0].buf.ptr);
    size_t cue_sz = ROMs->files[0].buf.size;
    const char *p = cue;
    const char *end = cue + cue_sz;

    auto next_line = [&](char *out, size_t out_sz) -> bool {
        if (p >= end)
            return false;

        while (p < end && (*p == '\n' || *p == '\r'))
            p++;

        if (p >= end)
            return false;

        while (p < end && (*p == ' ' || *p == '\t'))
            p++;

        size_t i = 0;
        while (p < end && *p != '\n' && *p != '\r') {
            if (i + 1 < out_sz)
                out[i++] = *p;
            p++;
        }
        out[i] = 0;

        return true;
    };

    char line[512];

    while (next_line(line, sizeof(line))) {
        if (!line[0]) continue;
        if (!strncmp(line, "FILE", 4)) {
            char ffname[256]{};
            if (sscanf(line, R"(FILE "%255[^"]")", ffname) == 1) {
                ROMs->add(ffname, dir.string().c_str());
            }
        }
    }
    return 1;
}

static u32 mfs_add_folder(multi_file_set *ROMs, const char *path)
{
    ROMs->clear();

    namespace fs = std::filesystem;
    std::vector<fs::path> files;
    try {
        for (const auto &entry : fs::directory_iterator(path)) {
            if (entry.is_regular_file())
                files.push_back(entry.path());
        }
    } catch (const fs::filesystem_error &e) {
        std::cerr << "Filesystem error: " << e.what() << '\n';
        return 0;
    }

    std::sort(files.begin(), files.end());
    for (auto &file : files)
        ROMs->add(file.filename().string().c_str(), file.parent_path().string().c_str());

    return ROMs->files.size() > 0;
}

static u32 mfs_add_path(multi_file_set *ROMs, const char *path, bool is_folder, jsm::systems which)
{
    namespace fs = std::filesystem;

    ROMs->clear();

    if (is_folder || fs::is_directory(path))
        return mfs_add_folder(ROMs, path);

    if (!fs::is_regular_file(path)) {
        printf("\nCould not find ROM path %s", path);
        return 0;
    }

    if (str_ends_with_zip(path))
        return mfs_add_zip_pick(ROMs, path, which) != 0;
    if (str_ends_with_ci(path, ".gdi"))
        return mfs_add_gdi_path(ROMs, path);
    if (str_ends_with_ci(path, ".cue"))
        return mfs_add_cue_path(ROMs, path);
    if (str_ends_with_ci(path, ".chd"))
        return mfs_add_chd_path(ROMs, path);
    if (str_ends_with_ci(path, ".ccd"))
        return mfs_add_ccd_path(ROMs, path);
    // An Xbox game disc shares .iso with every other disc: its XDVDFS descriptor tells them apart.
    u64 partition{}, partition_bytes{};
    if (str_ends_with_ci(path, ".xiso") || compressed_disc_name(path) ||
        (str_ends_with_ci(path, ".iso") && xiso_game_partition(path, partition, partition_bytes)))
        return mfs_add_xiso_path(ROMs, path);

    fs::path fpath = path;
    fs::path dir = fpath.parent_path();
    if (dir.empty()) dir = ".";

    ROMs->clear();
    ROMs->add(fpath.filename().string().c_str(), dir.string().c_str());
    return ROMs->files.size() > 0 && ROMs->files[0].buf.size > 0;
}

static bool bind_media_interface(jsm_system &system, physical_io_device &pio, multi_file_set &mfs);

static void setup_controller(system_io *io, physical_io_device &pio, u32 pnum)
{
    auto &dbs = pio.controller.digital_buttons;
    for (HID_digital_button &dbr : dbs) {
        //HID_digital_button* db = (HID_digital_button*)cvec_get(dbs, i);
        auto *db = &dbr;
        switch (db->common_id) {
            case DBCID_co_up:
                io->p[pnum].up = db;
                continue;
            case DBCID_co_down:
                io->p[pnum].down = db;
                continue;
            case DBCID_co_left:
                io->p[pnum].left = db;
                continue;
            case DBCID_co_right:
                io->p[pnum].right = db;
                continue;
            case DBCID_co_fire1:
                io->p[pnum].fire1 = db;
                continue;
            case DBCID_co_fire2:
                io->p[pnum].fire2 = db;
                continue;
            case DBCID_co_fire3:
                io->p[pnum].fire3 = db;
                continue;
            case DBCID_co_fire4:
                io->p[pnum].fire4 = db;
                continue;
            case DBCID_co_fire5:
                io->p[pnum].fire5 = db;
                continue;
            case DBCID_co_fire6:
                io->p[pnum].fire6 = db;
                continue;
            case DBCID_co_shoulder_left:
                io->p[pnum].shoulder_left = db;
                continue;
            case DBCID_co_shoulder_right:
                io->p[pnum].shoulder_right = db;
                continue;
            case DBCID_co_select:
                io->p[pnum].select = db;
                continue;
            case DBCID_co_start:
                io->p[pnum].start = db;
                continue;
        }
    }
}

std::vector<physical_io_device *> full_system::live_pios() const {
    if (!machine || !machine->devices) return {};
    return machine->devices->physical_io_devices();
}

void full_system::setup_ios()
{
    // A controller is its port's player: controller port N's is io.controllerN, so a player's keyboard and pad
    // drive the device on that port whatever else is plugged in. One with no port 1-4 takes a free player.
    struct placed_controller { physical_io_device *pio; int port; };
    std::vector<placed_controller> controllers, guns;
    for (const device_interface_instance *interface : machine->devices->interfaces()) {
        auto *bound_pio = static_cast<physical_io_device *>(interface->resolved_object());
        if (!bound_pio) continue;
        physical_io_device &pio = *bound_pio;
        switch (pio.kind) {
            case HID_TOUCHSCREEN:
                if (!io.touchscreen.vec) {
                    io.touchscreen.bind(&pio);
                }
                continue;
            case HID_LIGHTGUN:
                guns.push_back({&pio, catalog_interface_port(*machine->devices, *interface)});
                continue;
            case HID_CONTROLLER:
                controllers.push_back({&pio, catalog_interface_port(*machine->devices, *interface)});
                continue;
            case HID_HEX_KEYPAD:
                io.hex_keypad.bind(&pio);
                break;
            case HID_KEYBOARD: {
                io.keyboard.bind(&pio);
                continue; }
            case HID_DISPLAY: {
                if (pio.display.auxiliary) continue;
                if (!io.display.vec) io.display.bind(&pio);
                else if (!io.display2.vec) io.display2.bind(&pio);
                continue; }
            case HID_CHASSIS: {
                io.chassis.bind(&pio);
                std::vector<HID_digital_button> &dbs = pio.chassis.digital_buttons;
                for (auto &dbptr : dbs) {
                    HID_digital_button *db = &dbptr;
                    switch (db->common_id) {
                        case DBCID_ch_pause:
                            inputs.ch_pause = db;
                            continue;
                        case DBCID_ch_power:
                            inputs.ch_power = db;
                            continue;
                        case DBCID_ch_reset:
                            inputs.ch_reset = db;
                            continue;
                        default:
                            continue;
                    }
                }
                break; }
            case HID_MOUSE:
                io.mouse.bind(&pio);
                break;
            case HID_DISC_DRIVE:
                io.disk_drive.bind(&pio);
                break;
            case HID_CART_PORT:
                io.cartridge_port.bind(&pio);
                break;
            case HID_REMOVABLE_STORAGE:
                if (!io.removable_storage.vec) io.removable_storage.bind(&pio);
                break;
            case HID_AUDIO_CASSETTE:
                io.audio_cassette.bind(&pio);
                break;
            case HID_NVRAM:
                io.nvram.bind(&pio);
                break;
            case HID_VOICE:
                io.voices.push_back(&pio);
                break;
            default:
                break;
        }
    }
    pio_ref *players[4] = {&io.controller1, &io.controller2, &io.controller3, &io.controller4};
    const auto place = [&](physical_io_device &pio, int player) {
        players[player]->bind(&pio);
        setup_controller(&inputs, pio, player);
    };
    for (placed_controller &controller : controllers)
        if (controller.port >= 1 && controller.port <= 4 && !players[controller.port - 1]->vec) {
            place(*controller.pio, controller.port - 1);
            controller.pio = nullptr;
        }
    for (const placed_controller &controller : controllers) {
        if (!controller.pio) continue;
        for (int player = 0; player < 4; ++player)
            if (!players[player]->vec) {
                place(*controller.pio, player);
                break;
            }
    }
    // Light guns by port the same way; the mouse's port picks the one it aims (io.lightgun).
    for (placed_controller &gun : guns)
        if (gun.port >= 1 && gun.port <= 4 && !io.lightguns[gun.port - 1].vec) {
            io.lightguns[gun.port - 1].bind(gun.pio);
            gun.pio = nullptr;
        }
    for (const placed_controller &gun : guns) {
        if (!gun.pio) continue;
        for (pio_ref &slot : io.lightguns)
            if (!slot.vec) {
                slot.bind(gun.pio);
                break;
            }
    }
    set_mouse_gun_port(mouse_gun_port);
    assert(io.display.vec);
    assert(io.chassis.vec);


    output.display = &io.display.get().display;
    if (io.display2.vec)
        output2.display = &io.display2.get().display;
}


namespace {
u32 host_audio_probes_landed(); // the host output probe cache (below)
} // namespace

void full_system::setup_audio(AppSettings *settings)
{
    // ── Validate / auto-select output rate ───────────────────────────────────
    // Probe the device once per session (rates are cached in available_audio_rates).
    if (available_audio_rates.empty())
        available_audio_rates = audiowrap::probe_available_rates();

    u32 stored = settings ? settings->get_audio_output_rate() : 0;

    // Check whether the stored rate is in the available list
    bool valid = stored != 0 &&
                 std::find(available_audio_rates.begin(), available_audio_rates.end(), stored)
                 != available_audio_rates.end();

    if (!valid) {
        // Auto-select: prefer 48000, otherwise first in list (already sorted that way)
        stored = available_audio_rates.empty() ? 48000 : available_audio_rates[0];
        if (settings) settings->set_audio_output_rate(stored);
        if (console_diagnostics) printf("\nAudio: auto-selected output rate %u Hz", stored);
    }

    audio.output_rate = stored;

    f64 core_fps = (output.display && output.display->fps > 0.0)
                      ? output.display->fps : 60.0;

    audio.fps = static_cast<f32>(core_fps);
    audio.clear_streams();
    audio.sink_preference = audio_sink_preference::auto_detect;
    audio.force_stereo_output = false;
    active_audio_ring_channels = 2;
    last_applied_audio_route_sig = 0;
    last_applied_mac_spatial = false;
    xbox_audio_route_initialized = false;

    bool has_xbox_route = false;
    xbox_audio_route route{};
    if (settings && sys && sys->kind == jsm::systems::XBOX) {
        const char *core_key = AppSettings::sys_to_core_key(sys->kind);
        // The output is probed now, and again only when the OS reports it changed (or a refresh is forced).
        watch_audio_output(true);
        last_audio_output_generation = audio_output_generation();
        route = resolve_xbox_audio_route(*settings, core_key, true);
        last_audio_probes_landed = host_audio_probes_landed();
        has_xbox_route = true;
        audio.sink_preference = route.sink_preference;
        audio.force_stereo_output = route.force_stereo_output;
        active_audio_ring_channels = route.ring_channels;
        last_applied_audio_route_sig = route.signature();
        last_applied_mac_spatial = route.mac_spatial;
        xbox_audio_route_initialized = true;
    }

    for (physical_io_device *pio_ptr : live_pios()) {
        physical_io_device &pio = *pio_ptr;
        if (pio.kind != HID_AUDIO_CHANNEL) continue;
        JSM_AUDIO_CHANNEL &chan = pio.audio_channel;
        if (!chan.sample_rate) continue;

        if (!chan.left && !chan.right) chan.left = chan.right = 1;
        if (!chan.num) chan.num = 2;

        // Allocate the ring and store the pointer in the PIO so the core
        // can grab it from audio_rings_ready().
        // mix_volume lives in a union zeroed at construction; cores that omit
        // it end up with 0.0f — treat that as "not set" and default to 1.0f.
        f32 vol = (chan.mix_volume > 0.0f) ? chan.mix_volume : 1.0f;
        const bool supports_51 = chan.max_channels >= 6 && chan.layout == JSM_AUDIO_5_1 && settings && sys;
        if (supports_51 && sys->kind == jsm::systems::XBOX && has_xbox_route) {
            chan.num = route.ring_channels;
            chan.ring = audio.add_stream(chan.sample_rate, chan.num,
                                        vol, chan.low_pass_filter, route.mac_spatial, route.downmix);
        } else {
            chan.num = 2;
            chan.ring = audio.add_stream(chan.sample_rate, chan.num,
                                        vol, chan.low_pass_filter, false, audio_downmix_mode::itu_bs775);
        }
        audiochans.push_back(&chan);
    }

    if (audiochans.empty()) {
        printf("\nNo audio channel found in full_sys!");
        return;
    }

    // Backward compat: single-stream cores that override set_audio_ring.
    if (sys->has.set_audio_ring)
        sys->set_audio_ring(audiochans[0]->ring);

    // New: let multi-stream cores (and any other core) grab ring pointers
    // directly from their PIO structs.
    sys->audio_rings_ready();

    audio.init_backend();
}

void full_system::restart_audio(AppSettings &settings)
{
    audio.shutdown();
    audiochans.clear();
    setup_audio(&settings);
}

void full_system::setup_bios()
{
    jsm::systems which = sys->kind;

    BIOSes.clear();

    const core_mode_description *mode = get_hardware_catalog().find_core_mode(which);
    if (!mode || !mode->firmware) return;

    bios_sources sources = bios_source;
    if (sources.dir.empty()) sources.dir = bios_default_dir(std::string(mode->firmware->directory_id).c_str());

    std::vector<std::string> working_paths;
    bios_load(which, sources, BIOSes, working_paths, &construction_request.configuration);
    sys->load_BIOS(BIOSes);
}

// Core helper: finish setting up a persistent_store once the file path is known.
// Called by both public overloads after they populate ps.filename.
static void finish_setup_ps(persistent_store &ps)
{
    if (ps.persistent) {
        ps.kind = PSK_SIMPLE_FILE;
        ps.fno = fopen(ps.filename, "rb+");
        if (!ps.fno) {
            // fopen("wb") does not create parent directories.
            std::error_code mkec;
            std::filesystem::create_directories(std::filesystem::path(ps.filename).parent_path(), mkec);
            ps.fno = fopen(ps.filename, "wb");
            if (ps.fno) {
                u8 *a = static_cast<u8 *>(malloc(ps.requested_size));
                memset(a, ps.fill_value, ps.requested_size);
                if (ps.init_data && ps.init_data_size) // seed a fresh file from the cart image
                    memcpy(a, ps.init_data, ps.init_data_size < ps.requested_size ? ps.init_data_size : ps.requested_size);
                fwrite(a, 1, ps.requested_size, ps.fno);
                free(a);
                fflush(ps.fno);
                fclose(ps.fno);
                ps.fno = fopen(ps.filename, "rb+");
            }
        }

        if (ps.fno) {
            fseek(ps.fno, 0, SEEK_SET);
            ps.data = malloc(ps.requested_size);
            memset(ps.data, ps.fill_value, ps.requested_size);
            fread(ps.data, 1, ps.requested_size, ps.fno);
            if (ps.init_data_authoritative && ps.init_data && ps.init_data_size == ps.requested_size) {
                memcpy(ps.data, ps.init_data, ps.requested_size);
                fseek(ps.fno, 0, SEEK_SET);
                fwrite(ps.data, 1, ps.requested_size, ps.fno);
                fflush(ps.fno);
            }
        } else {
            fprintf(stderr, "[persistent-store] ERROR: could not open '%s' for writing -- saves for this "
                            "store will NOT persist (running from volatile RAM, lost on quit)\n", ps.filename);
            ps.data = malloc(ps.requested_size);
            memset(ps.data, ps.fill_value, ps.requested_size);
            if (ps.init_data && ps.init_data_size)
                memcpy(ps.data, ps.init_data, ps.init_data_size < ps.requested_size ? ps.init_data_size : ps.requested_size);
        }
        ps.old_requested_size = ps.requested_size;
    }
    else {
        ps.data = malloc(ps.requested_size);
    }

    if (ps.old_requested_size != ps.requested_size) {
        printf("\n[persistent-store] %s: %llu kB asked for, %llu kB before; the size before is kept", ps.filename,
               static_cast<unsigned long long>(ps.requested_size / 1024),
               static_cast<unsigned long long>(ps.old_requested_size / 1024));
        ps.requested_size = ps.old_requested_size;
    }

    ps.actual_size = ps.requested_size;
    ps.ready_to_use = 1;
    ps.init_data_authoritative = false;
}

static persistent_store *persistent_store_for_pio(physical_io_device &pio);

static bool persistent_store_identity(machine_instance *machine, persistent_store *store, device_instance_id &device_id,
    std::string &interface_id) {
    device_id = 0;
    interface_id.clear();
    if (!store || !machine || !machine->devices) return false;

    for (const device_interface_instance *interface : machine->devices->interfaces()) {
        auto *pio = static_cast<physical_io_device *>(interface->resolved_object());
        if (!pio || persistent_store_for_pio(*pio) != store) continue;
        device_id = interface->owner_id;
        interface_id = interface->id;
        return true;
    }
    return false;
}

void full_system::setup_persistent_store(persistent_store &ps, multi_file_set &mfs)
{
    namespace fs = std::filesystem;
    read_file_buf *rfb = &mfs.files[0];
    char path[700];
    std::error_code ec;
    if (rfb->path[0] && !fs::is_directory(rfb->path, ec)) {
        fs::path dir = fs::path(rfb->path).parent_path();
        std::string stem = fs::path(rfb->name).stem().string();
        snprintf(path, sizeof(path), "%s/%s.sram", dir.string().c_str(), stem.c_str());
    } else {
        snprintf(path, sizeof(path), "%s/%s.sram", rfb->path, rfb->name);
    }
    setup_persistent_store(ps, path);
}

void full_system::choose_saves_dirs(const std::string &global_saves, const std::string &core_key) {
    core_saves_dir = global_saves + "/" + core_key;
    if (!machine_bundle_id.empty())
        core_saves_dir = (std::filesystem::path(core_saves_dir) / "machines" / machine_bundle_id).string();
    moved_saves_dir.clear();
    if (const core_mode_description *mode = get_hardware_catalog().find_core_mode({core_key}))
        if (const core_mode_description *origin = moved_configuration_origin(get_hardware_catalog(), *mode)) {
            moved_saves_dir = global_saves + "/" + std::string(origin->id.value);
            if (!machine_bundle_id.empty())
                moved_saves_dir = (std::filesystem::path(moved_saves_dir) / "machines" / machine_bundle_id).string();
        }
}

void full_system::adopt_moved_store(const char *path) {
    namespace fs = std::filesystem;
    if (moved_saves_dir.empty() || core_saves_dir.empty()) return;
    const std::string target(path);
    if (target.rfind(core_saves_dir + "/", 0) != 0) return;
    std::error_code ec;
    if (fs::exists(target, ec) || ec) return;
    const std::string earlier = moved_saves_dir + target.substr(core_saves_dir.size());
    if (!fs::is_regular_file(earlier, ec) || ec) return;
    fs::create_directories(fs::path(target).parent_path(), ec);
    if (fs::copy_file(earlier, target, fs::copy_options::skip_existing, ec) && !ec)
        printf("\nSave file: %s starts as a copy of %s", target.c_str(), earlier.c_str());
}

void full_system::setup_persistent_store(persistent_store &ps, const char *path) {
    if (ps.persistent) adopt_moved_store(path);
    if (said_save_files.emplace(path).second) printf("\nSave file: %s", path);
    snprintf(ps.filename, sizeof(ps.filename), "%s", path);
    finish_setup_ps(ps); // opens/creates the file, allocates + loads ps.data, marks ready

    device_instance_id device_id{};
    std::string interface_id;
    persistent_store_identity(machine.get(), &ps, device_id, interface_id);

    for (auto &managed : active_stores)
        if (managed.ps == &ps) {
            managed.device_id = device_id;
            managed.interface_id = std::move(interface_id);
            return;
        }
    active_stores.push_back({
        .ps = &ps,
        .device_id = device_id,
        .interface_id = std::move(interface_id),
    });
}

void full_system::setup_aux_persistent_stores()
{
    if (!sys || sram_save_dir.empty()) return;

    std::string stem = "bios";
    if (!ROMs.files.empty()) {
        std::filesystem::path rp =
            std::filesystem::path(ROMs.files[0].path) / ROMs.files[0].name;
        stem = rp.stem().string();
    }

    for (physical_io_device *pio_ptr : live_pios()) {
        physical_io_device &pio = *pio_ptr;
        if (pio.kind != HID_NVRAM) continue;
        persistent_store &ps = pio.nvram.store;
        if (ps.requested_size == 0 || ps.ready_to_use) continue;
        const char *ext = ps.ext[0] ? ps.ext : "sram";
        char path[700];
        snprintf(path, sizeof(path), "%s/%s.%s", sram_save_dir.c_str(), stem.c_str(), ext);
        setup_persistent_store(ps, path);
    }
}

void full_system::sync_persistent_storage(bool force)
{
    if (active_stores.empty()) return;

    // Throttle disk writes: a frequently-dirtied store (e.g. CPU work RAM) would otherwise hit
    // the disk every frame and wear an SSD. force=true bypasses the throttle (exit / close /
    // pause / save-state). Periodic syncs only happen while the core is running (this is called
    // from the per-frame path), so a paused emulator never writes on the timer.
    if (!force) {
        f64 now = ImGui::GetTime();
        f64 interval = static_cast<f64>(persistent_store_sync_interval_ms) / 1000.0;
        if (now - sram_last_sync < interval) return;
    }

    for (auto &m : active_stores) {
        persistent_store *ps = m.ps;
        if (!ps || !ps->persistent || !ps->dirty || !ps->fno || !ps->data) continue;
        fseek(ps->fno, 0, SEEK_SET);
        fwrite(ps->data, 1, ps->actual_size, ps->fno);
        fflush(ps->fno);
        ps->dirty = false;
    }
    sram_last_sync = ImGui::GetTime();
}

void full_system::close_persistent_storage()
{
    sync_persistent_storage(true);
    for (auto &m : active_stores) {
        persistent_store *ps = m.ps;
        if (!ps) continue;
        if (ps->fno) { fclose(ps->fno); ps->fno = nullptr; }
        if (ps->data) { free(ps->data);  ps->data = nullptr; }
        ps->actual_size = 0;
        ps->old_requested_size = 0;
        ps->ready_to_use = false;
        ps->dirty = false;
    }
    active_stores.clear();
}

void full_system::close_one_store(persistent_store *ps)
{
    if (!ps) return;
    if (ps->persistent && ps->dirty && ps->fno && ps->data) {
        fseek(ps->fno, 0, SEEK_SET);
        fwrite(ps->data, 1, ps->actual_size, ps->fno);
        fflush(ps->fno);
        ps->dirty = false;
    }
    if (ps->fno) { fclose(ps->fno); ps->fno = nullptr; }
    if (ps->data) { free(ps->data); ps->data = nullptr; }
    ps->actual_size = 0;
    ps->old_requested_size = 0;
    ps->ready_to_use = false;
    active_stores.erase(std::remove_if(active_stores.begin(), active_stores.end(),
                            [&](const managed_store &m) { return m.ps == ps; }),
        active_stores.end());
}

bool full_system::removable_storage_mounted(const physical_io_device &pio) const {
    return pio.kind == HID_REMOVABLE_STORAGE && pio.connected && pio.removable_storage.store.ready_to_use &&
        pio.removable_storage.store.data;
}

std::string full_system::removable_storage_dir() const {
    if (!sys) return "";
    const std::string base = app_settings ? app_settings->saves_dir_in_use() : AppSettings::default_saves_dir();
    const char *ck = !cur_core_key.empty() ? cur_core_key.c_str()
                                           : AppSettings::sys_to_core_key(sys->kind);
    return base + "/" + (ck ? ck : "");
}

std::string full_system::removable_storage_scope_label(const physical_io_device &pio) const {
    auto it = media_paths.find(&pio);
    if (it == media_paths.end() || it->second.empty()) return "";
    std::string base = std::filesystem::path(it->second).filename().string();
    auto dot = base.rfind('.');
    if (dot != std::string::npos) base = base.substr(0, dot);
    const char *slot = pio.removable_storage.slot_id;
    for (const char *type : {"VMU", "Memcard", "Memory Unit"}) {
        std::string sfx = std::string(" - ") + slot + " - " + type;
        if (base.size() >= sfx.size() && base.compare(base.size() - sfx.size(), sfx.size(), sfx) == 0) {
            base = base.substr(0, base.size() - sfx.size());
            break;
        }
    }
    return base;
}

std::string full_system::xbox_disc() const { return xbox_disc_path(sys, machine.get(), construction_request); }

std::string full_system::removable_storage_game() const {
    if (sys && sys->kind == jsm::systems::XBOX) {
        const std::string disc = xbox_disc_path(sys, machine.get(), construction_request);
        return disc.empty() ? std::string() : std::filesystem::path(disc).stem().string();
    }
    if (ROMs.files.empty()) return {};
    return (std::filesystem::path(ROMs.files[0].path) / ROMs.files[0].name).stem().string();
}

std::string full_system::scratch_card_path(const physical_io_device &pio) {
    const char *slot_id = pio.removable_storage.slot_id[0] ? pio.removable_storage.slot_id : "storage";
    std::filesystem::path path;
    do {
        path = std::filesystem::path(record_scratch_dir) /
               ("scratch_" + std::to_string(++record_scratch_sequence) + "_" + slot_id + ".bin");
    } while (std::filesystem::exists(path));
    return path.string();
}

std::string full_system::removable_storage_default_path(const physical_io_device &pio, bool per_game) const {
    std::string scope = per_game ? removable_storage_game() : std::string();
    if (scope.empty()) scope = "System";
    return removable_storage_dir() + "/" +
        jsm_memcard::basename(sys->kind, pio.removable_storage.slot_id, scope.c_str());
}

bool full_system::mount_removable_storage(physical_io_device &pio, const char *path, bool remember) {
    if (!sys || !path || !path[0]) return false;
    if (pio.kind != HID_REMOVABLE_STORAGE) return false;

    persistent_store &ps = pio.removable_storage.store;
    close_one_store(&ps);

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    setup_persistent_store(ps, path);

    pio.connected = true;
    pio.enabled = true;
    media_paths[&pio] = path;

    if (remember && app_settings && !cur_core_key.empty() && pio.removable_storage.slot_id[0]) {
        std::string key = std::string("removable_storage_last_") + pio.removable_storage.slot_id;
        const std::string kept = app_settings->stored_path(path);
        if (app_settings->get_core_option_str(cur_core_key.c_str(), key.c_str(), "") != kept)
            app_settings->set_core_option_str(cur_core_key.c_str(), key.c_str(), kept.c_str());
    }
    return true;
}

void full_system::eject_removable_storage(physical_io_device &pio) {
    if (!sys) return;
    if (pio.kind != HID_REMOVABLE_STORAGE) return;

    close_one_store(&pio.removable_storage.store);
    pio.connected = false;
    media_paths.erase(&pio);

    if (app_settings && !cur_core_key.empty() && pio.removable_storage.slot_id[0]) {
        std::string key = std::string("removable_storage_last_") + pio.removable_storage.slot_id;
        app_settings->set_core_option_str(cur_core_key.c_str(), key.c_str(), "");
    }
}

std::string full_system::xbox_last_card(const char *slot) {
    if (!app_settings || cur_core_key.empty() || !slot || !slot[0] || bench_isolate_saves) return {};
    const std::string key = std::string("removable_storage_last_") + slot;
    std::error_code ec;
    if (!app_settings->core_option_set(cur_core_key.c_str(), key.c_str())) {
        // Before cards were chosen by hand a slot's card was made for it in the saves folder: that one, once, so a
        // card in use stays in.
        const std::string made = removable_storage_dir() + "/" + jsm_memcard::basename(sys->kind, slot, "System");
        app_settings->set_core_option_str(cur_core_key.c_str(), key.c_str(),
            std::filesystem::exists(made, ec) ? app_settings->stored_path(made).c_str() : "");
    }
    std::string path = app_settings->resolved_path(app_settings->get_core_option_str(cur_core_key.c_str(), key.c_str(), ""));
    if (path.empty() || std::filesystem::exists(path, ec)) return path;
    // Named in full inside a portable install since moved: the same file in the saves folder now.
    const std::string moved = removable_storage_dir() + "/" + std::filesystem::path(path).filename().string();
    return std::filesystem::exists(moved, ec) ? moved : std::string();
}

void full_system::mount_unready_removable_storage() {
    if (!sys || !app_settings || cur_core_key.empty()) return;
    const bool bios_only = removable_storage_game().empty();
    for (physical_io_device *pio_ptr : live_pios()) {
        physical_io_device &pio = *pio_ptr;
        if (pio.kind != HID_REMOVABLE_STORAGE) continue;
        persistent_store &store = pio.removable_storage.store;
        if (store.ready_to_use) continue;
        if (!record_scratch_dir.empty()) {
            const std::string scratch = scratch_card_path(pio);
            mount_removable_storage(pio, scratch.c_str(), false);
            continue;
        }

        std::string path;
        const char *slot = pio.removable_storage.slot_id;
        if (sys->kind == jsm::systems::XBOX) {
            // An Xbox memory unit holds only the card the user put in its slot last, else stays empty.
            if (slot[0] && !bench_isolate_saves) {
                path = xbox_last_card(slot);
                if (!path.empty()) mount_removable_storage(pio, path.c_str());
            }
            continue;
        }
        if (bios_only && slot[0] && !bench_isolate_saves) {
            path = app_settings->resolved_path(app_settings->get_core_option_str(cur_core_key.c_str(),
                (std::string("removable_storage_last_") + slot).c_str(), ""));
            if (!path.empty() && !std::filesystem::exists(path)) path.clear();
        }
        if (path.empty()) {
            bool per_game = false;
            if (pio.removable_storage.per_game_capable) {
                if (sys->kind == jsm::systems::DREAMCAST)
                    per_game = app_settings->get_core_option(cur_core_key.c_str(), "vmu_a1_per_game", core_option_default(sys->kind, "vmu_a1_per_game")) != 0;
                else if (sys->kind == jsm::systems::PS1 || sys->kind == jsm::systems::PS1_PAL)
                    per_game = app_settings->get_core_option(cur_core_key.c_str(), "ps1_memcard_per_game", core_option_default(sys->kind, "ps1_memcard_per_game")) != 0;
            }
            path = removable_storage_default_path(pio, per_game);
            if (sys->kind == jsm::systems::DREAMCAST && std::string_view(slot) == "A1") {
                std::string scope = per_game ? removable_storage_game() : std::string();
                if (scope.empty()) scope = "System";
                const std::string unnamed = removable_storage_dir() + "/" + jsm_memcard::basename(sys->kind, "1", scope.c_str());
                std::error_code ec;
                if (!std::filesystem::exists(path, ec) && std::filesystem::exists(unnamed, ec))
                    std::filesystem::rename(unnamed, path, ec);
            }
        }
        mount_removable_storage(pio, path.c_str());
    }
}

static persistent_store *persistent_store_for_pio(physical_io_device &pio) {
    switch (pio.kind) {
        case HID_CART_PORT: return &pio.cartridge_port.SRAM;
        case HID_REMOVABLE_STORAGE: return &pio.removable_storage.store;
        case HID_NVRAM: return &pio.nvram.store;
        default: return nullptr;
    }
}

void full_system::reconcile_attached_persistent_stores(bool mount_unready) {
    if (!sys) return;
    std::vector<persistent_store *> detached;
    for (managed_store &managed : active_stores) {
        device_instance_id device_id{};
        std::string interface_id;
        const bool remains_live = persistent_store_identity(machine.get(), managed.ps, device_id, interface_id);
        if (!remains_live || managed.device_id != device_id || managed.interface_id != interface_id)
            detached.push_back(managed.ps);
    }
    for (persistent_store *store : detached) close_one_store(store);

    const std::vector<physical_io_device *> live = live_pios();
    for (auto it = media_paths.begin(); it != media_paths.end();) {
        const physical_io_device *pio = it->first;
        const bool remains_live = pio && std::find(live.begin(), live.end(), pio) != live.end();
        if (!remains_live || pio->kind != HID_REMOVABLE_STORAGE)
            it = media_paths.erase(it);
        else
            ++it;
    }

    if (mount_unready) mount_unready_removable_storage();
    setup_aux_persistent_stores();
}

// --- RTC bridge ------------------------------------------------------------------------------

JSM_RTC *full_system::find_rtc()
{
    if (!sys) return nullptr;
    for (physical_io_device *pio : live_pios()) {
        if (pio->kind == HID_RTC && pio->rtc.present) return &pio->rtc;
    }
    return nullptr;
}

void full_system::update_rtc(bool ff_active)
{
    JSM_RTC *r = find_rtc();
    if (!r) return;

    // Refresh the wall-clock the core reads/displays.
    time_t now = time(nullptr);
    struct tm lt = *localtime(&now);
    r->wall.year = static_cast<u16>(lt.tm_year + 1900);
    r->wall.month = static_cast<u8>(lt.tm_mon + 1);
    r->wall.day = static_cast<u8>(lt.tm_mday);
    r->wall.hour = static_cast<u8>(lt.tm_hour);
    r->wall.minute = static_cast<u8>(lt.tm_min);
    r->wall.second = static_cast<u8>(lt.tm_sec);
    r->wall.weekday = static_cast<u8>(lt.tm_wday);
    r->wall_valid = true;
    if (int64_t offset{}; local_utc_offset(now, offset)) r->utc_offset = offset;

    // Initial seed: pick the source from settings and adopt the base time once.
    if (!rtc_booted) {
        rtc_booted = true;
        r->source = rtc_default_user ? RTC_SOURCE_USER : RTC_SOURCE_WALLCLOCK;
        if (r->source == RTC_SOURCE_USER && r->user.year < 1900) r->user = r->wall;
        r->reseed = true;
    }

    // Fast-forward: on the rising edge, relabel to user-time (the clock free-runs on emulated
    // time, so it has diverged from the wall clock -- it's no longer "wall" once fast-forwarded).
    // No reseed: the running clock continues uninterrupted ("proceed from there").
    if (rtc_ff_uses_user && ff_active && !rtc_ff_prev && r->source == RTC_SOURCE_WALLCLOCK) {
        r->user = r->game.year >= 1900 ? r->game : r->wall;
        r->source = RTC_SOURCE_USER;
    }
    rtc_ff_prev = ff_active;
}

void full_system::render_rtc_window()
{
    JSM_RTC *r = find_rtc();
    if (!r || !rtc_window_open) return;

    if (!ImGui::Begin("RTC", &rtc_window_open, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }

    // Source selection.
    i32 src = static_cast<i32>(r->source);
    ImGui::TextUnformatted("Clock source:");
    if (ImGui::RadioButton("Wall clock", &src, RTC_SOURCE_WALLCLOCK)) {
        r->source = RTC_SOURCE_WALLCLOCK;
        r->reseed = true; // re-sync to real time
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("User", &src, RTC_SOURCE_USER)) {
        if (r->user.year < 1900) r->user = r->game; // start from the current game time
        r->source = RTC_SOURCE_USER;
        r->reseed = true;
    }

    // Game-visible time (what the running game reads).
    ImGui::Separator();
    if (r->has_date)
        ImGui::Text("Game time: %04u-%02u-%02u  %02u:%02u:%02u",
                    r->game.year, r->game.month, r->game.day,
                    r->game.hour, r->game.minute, r->game.second);
    else
        ImGui::Text("Game time: %02u:%02u:%02u", r->game.hour, r->game.minute, r->game.second);
    ImGui::Text("Wall clock: %04u-%02u-%02u  %02u:%02u:%02u",
                r->wall.year, r->wall.month, r->wall.day,
                r->wall.hour, r->wall.minute, r->wall.second);

    // User-time editor (only meaningful in user mode, and only while paused so edits aren't
    // fighting the running clock).
    ImGui::Separator();
    const bool can_edit = (r->source == RTC_SOURCE_USER) && (run_state != FSS_play);
    if (r->source == RTC_SOURCE_USER && run_state == FSS_play)
        ImGui::TextDisabled("(pause to edit the time)");
    ImGui::BeginDisabled(!can_edit);
    i32 y = r->user.year, mo = r->user.month, d = r->user.day;
    i32 h = r->user.hour, mi = r->user.minute, s = r->user.second;
    bool changed = false;
    if (r->has_date) {
        changed |= ImGui::InputInt("Year", &y);
        changed |= ImGui::InputInt("Month", &mo);
        changed |= ImGui::InputInt("Day", &d);
    }
    changed |= ImGui::InputInt("Hour", &h);
    changed |= ImGui::InputInt("Minute", &mi);
    changed |= ImGui::InputInt("Second", &s);
    if (ImGui::Button("Apply / set now")) { r->user = r->wall; changed = true; }
    if (changed) {
        auto clamp = [](i32 v, i32 lo, i32 hi) { return v < lo ? lo : v > hi ? hi : v; };
        r->user.year = static_cast<u16>(clamp(y, 1900, 2099));
        r->user.month = static_cast<u8>(clamp(mo, 1, 12));
        r->user.day = static_cast<u8>(clamp(d, 1, 31));
        r->user.hour = static_cast<u8>(clamp(h, 0, 23));
        r->user.minute = static_cast<u8>(clamp(mi, 0, 59));
        r->user.second = static_cast<u8>(clamp(s, 0, 59));
        r->source = RTC_SOURCE_USER;
        r->reseed = true;
    }
    ImGui::EndDisabled();

    ImGui::End();
}

bool full_system::mount_shared_folder(const char *path, bool read_only)
{
    if (!sys || !sys->has.shared_folder || !path || !path[0]) return false;
    auto dir = std::make_unique<host_fs_dir>();
    dir->root = path;
    dir->read_only = read_only;
    host_fs iface = dir->iface();
    shared_folder = std::move(dir);
    shared_folder_path = path;
    sys->set_shared_fs(&iface);
    persist_machine_bundle();
    return true;
}

void full_system::unmount_shared_folder()
{
    if (sys) sys->set_shared_fs(nullptr);
    shared_folder.reset();
    shared_folder_path.clear();
    persist_machine_bundle();
}

void full_system::on_media_inserted(physical_io_device &pio, const char *path, bool is_folder)
{
    pending_sram = {};

    ROMs.clear();
    if (is_folder) worked = mfs_add_path(&ROMs, path, is_folder, sys ? sys->kind : jsm::systems::DMG);
    else {
        const std::filesystem::path file = path;
        const std::string dir = file.has_parent_path() ? file.parent_path().string() : std::string(".");
        ROMs.add_reference(file.filename().string().c_str(), dir.c_str());
        worked = 1;
    }

    if (!sys) return;

    if (pio.kind == HID_CART_PORT &&
        pio.cartridge_port.SRAM.requested_size > 0) {
        pending_sram.ps = &pio.cartridge_port.SRAM;
        pending_sram.valid = true;
    }
}

full_system::~full_system() {
    persist_machine_bundle();
    clear_runtime_state();
    if (output.backbuffer_backer) {
        free(output.backbuffer_backer);
        output.backbuffer_backer = nullptr;
    }
    output.blank_until_next_frame = false;
    output.blank_frame = 0;
    if (output2.backbuffer_backer) {
        free(output2.backbuffer_backer);
        output2.backbuffer_backer = nullptr;
    }
}

void full_system::clear_runtime_state()
{
    // Force a final flush and close/free every open store (cart SRAM + aux NVRAM).
    close_persistent_storage();
    rtc_booted = false; // next system re-seeds its RTC from scratch
    rtc_ff_prev = false;
    construction_request = {};
    has_construction_request = false;
    machine_bundle_id.clear();
    machine_bundle_name.clear();
    machine_bundle_path.clear();
    machine_anchor_slot_id.clear();
    machine_anchor_path.clear();
    machine_store_seeds.clear();

    audio.shutdown();
    watch_audio_output(false);
    destroy_system();

    ROMs.clear();
    disc_async.reset();
    BIOSes.clear();
    waveform_views.clear();
    waveform2_views.clear();
    dasm_views.clear();
    console_views.clear();
    images.clear();
    dlviews.clear();
    command_lists.clear();
    audiochans.clear();

    io = fsio{};
    inputs = system_io{};
    int_time = {};
    dbgr = debugger_interface{};
    memory.view = nullptr;
    source_listing.view = nullptr;
    events.view = nullptr;
    output.display = nullptr;
    output.blank_until_next_frame = false;
    output.blank_frame = 0;
    output2.display = nullptr;
    debugger_setup = 0;
    worked = 0;
    has_played_once = false;
    run_state = FSS_pause;

    // Reset deferred SRAM and cached path state
    pending_sram = {};
    launch_path.clear();
    state_save_dir.clear();
    sram_save_dir.clear();
    reset_fps_meter();
}

void full_system::load_current_ROMs()
{
    if (!worked || !sys || !machine || !machine->devices || !construction_request.mode) {
        std::fprintf(stderr, "Could not bind launch media: no constructed machine or readable media\n");
        worked = 0;
        return;
    }

    const hardware_catalog &catalog = get_hardware_catalog();
    const std::string extension = std::filesystem::path(launch_path).extension().string();
    const resource_reference_description *selected =
        catalog.find_launch_resource_for_file_extension(*construction_request.mode, extension);
    if (!selected && construction_request.mode->launch_resources.size() == 1) {
        selected = &construction_request.mode->launch_resources.front();
    }
    const resource_description *selected_resource = selected
        ? catalog.find_resource(selected->device_type_id, selected->resource_id)
        : nullptr;
    if (!selected || !selected_resource) {
        std::fprintf(stderr, "No catalog launch resource accepts %s\n", launch_path.c_str());
        worked = 0;
        return;
    }

    resource_binding_target target;
    session_error error;
    const config_apply_phase phase = CAP_power_on;
    if (!machine->devices->resolve_launch_resource(*construction_request.mode, selected->id, phase, target, error)) {
        std::fprintf(stderr, "Could not resolve launch resource %.*s: %s\n",
            static_cast<i32>(selected->id.value.size()), selected->id.value.data(), error.message.c_str());
        worked = 0;
        return;
    }

    auto *pio = static_cast<physical_io_device *>(target.interface->resolved_object());
    if (!pio || !bind_media_interface(*sys, *pio, ROMs)) {
        std::fprintf(stderr, "Could not bind launch resource %.*s\n", static_cast<i32>(selected->id.value.size()),
            selected->id.value.data());
        worked = 0;
        return;
    }
    if (pio->kind == HID_DISC_DRIVE) pio->disc_drive.media_present = true;
    if (ROMs.disc_source) {
        ROMs.disc_source.reset();
        ROMs.disc_rd = {};
    }

    if (!machine->devices->record_resource_binding(*construction_request.mode, selected->id, launch_path, phase,
            error)) {
        std::fprintf(stderr, "Could not record launch resource %.*s: %s\n", static_cast<i32>(selected->id.value.size()),
            selected->id.value.data(), error.message.c_str());
        worked = 0;
        return;
    }

    media_paths[pio] = launch_path;

    if (pio->kind == HID_CART_PORT && pio->cartridge_port.SRAM.requested_size) {
        pending_sram.ps = &pio->cartridge_port.SRAM;
        pending_sram.valid = true;
    }
}

void full_system::w2_create_node_texture(W2VIEW &myv, debug::waveform2::view_node *node, bool force_create) {
    if (node->children.size() == 0 || force_create) {
        // Create/update texture
        W2FORM &wf = myv.waveform2s.emplace_back();
;
        wf.enabled = true;
        u32 height;
        u32 szpo2;
        u32 len;
        switch (node->data.kind) {
            case debug::waveform2::wk_medium:
                height = 80;
                szpo2 = 256; // 200x80
                len = 200;
                break;
            case debug::waveform2::wk_big:
                height = 80;
                szpo2 = 512; // 400x80 max
                len = 400;
                break;
            case debug::waveform2::wk_small:
                height = 40;
                szpo2 = 128; // 100x40
                len = 100;
                break;
            default:
                NOGOHERE;
        }

        wf.height = height;
        wf.wf = &node->data;
        wf.szpo2 = szpo2;
        wf.len = len;
        node->data.samples_requested = len;
        node->user_ptr = &myv.waveform2s.back();
    }
    else {
        for (auto &ch : node->children)
            w2_create_node_texture(myv, &ch, false);
    }
}

void full_system::add_waveform2_view(u32 idx) {
    auto &dview = dbgr.views.at(idx);
    W2VIEW &myv = waveform2_views.emplace_back();
    myv.view = &dview.waveform2;
    myv.waveform2s.reserve(256); // Reserve space for 256 waveforms! We won't need it all!!!
    myv.did_textures = false;

    w2_create_node_texture(myv, &myv.view->root, true);
    w2_create_node_texture(myv, &myv.view->root, false);
}

void full_system::add_waveform_view(u32 idx)
{
    auto &dview = dbgr.views.at(idx);
    WVIEW myv;
    myv.view = &dview.waveform;
    for (u32 i = 0; i < dview.waveform.waveforms.size(); i++) {
        WFORM wf;
        wf.enabled = true;
        wf.height = 80;
        wf.wf = &dview.waveform.waveforms.at(i);
        myv.waveforms.push_back(wf);
    }

    waveform_views.push_back(myv);
}

void full_system::add_console_view(u32 idx)
{
    auto *dview = &dbgr.views.at(idx);
    CVIEW myv;
    myv.view = dview;
    console_views.push_back(myv);
}


void full_system::add_dbglog_view(u32 idx)
{
    auto *dview = &dbgr.views.at(idx);
    DLVIEW myv;
    myv.view = dview;
    dlviews.push_back(myv);
}


void full_system::add_disassembly_view(u32 idx)
{
    auto *dview = &dbgr.views.at(idx);
    //printf("\nAdding disassembly view %s:", dview.disassembly.processor_name.ptr);
    DVIEW myv;
    myv.view = dview;
    myv.dasm_rows.reserve(150);
    for (u32 i = 0; i < 200; i++) {
        myv.dasm_rows.emplace_back();
        //memset(das, 0, sizeof(*das));
    }

    dasm_views.push_back(myv);
}

void full_system::add_image_view(u32 idx)
{
    auto *dview = &dbgr.views.at(idx);
    IVIEW myv;
    myv.enabled = true;
    myv.view = dview;
    images.push_back(myv);
    //printf("\nAdding image view %s: width %d", myv.view->image.label, myv.view->image.width);
}

void full_system::add_command_list_view(u32 idx)
{
    CLVIEW myv;
    myv.enabled = true;
    myv.view = &dbgr.views.at(idx);
    command_lists.push_back(myv);
}

void full_system::setup_debugger_interface()
{
    sys->setup_debugger_interface(dbgr);
    waveform2_views.reserve(4); // 4 different audio chips...
    debugger_setup = 1;
    for (u32 i = 0; i < dbgr.views.size(); i++) {
        auto &view = dbgr.views.at(i);
        switch (view.kind) {
            case dview_disassembly:
                add_disassembly_view(i);
                break;
            case dview_memory:
                memory.view = &view.memory;
                break;
            case dview_source_listing:
                source_listing.view = &view.source_listing;
                break;
            case dview_events:
                events.view = &view.events;
                break;
            case dview_dbglog:
                add_dbglog_view(i);
                break;
            case dview_console:
                add_console_view(i);
                break;
            case dview_image:
                add_image_view(i);
                break;
            case dview_command_list:
                add_command_list_view(i);
                break;
            case dview_waveforms:
                add_waveform_view(i);
                break;
            case dview_waveform2:
                add_waveform2_view(i);
                break;
            default:
                assert(1 == 2);
        }
    }
}

bool full_system::set_port_device_type(device_instance_id parent_id, std::string_view port_id,
    std::string_view device_type_id) {
    if (!machine || !machine->devices) return false;
    close_persistent_storage();
    release_voices();
    session_error error;
    if (!machine->devices->set_port_device_type(parent_id, {port_id}, {device_type_id}, error)) {
        refresh_live_hardware();
        return false;
    }
    refresh_live_hardware();
    return true;
}

void full_system::release_voices() {
    if (voice && !io.voices.empty()) voice->release(io.voices);
}

void full_system::refresh_live_hardware(bool mount_unready) {
    io = fsio{};
    inputs = system_io{};
    setup_ios();
    reconcile_attached_persistent_stores(mount_unready);
}

bool full_system::capture_layout(peripheral_profile &profile) const {
    if (!machine || !machine->devices) return false;
    session_error error;
    return machine->devices->capture_peripheral_profile(machine->root_device_id, profile, error);
}

static const peripheral_profile_entry *layout_entry(const peripheral_profile &profile, std::string_view path) {
    for (const peripheral_profile_entry &entry : profile.entries)
        if (entry.port_path == path) return &entry;
    return nullptr;
}

void full_system::note_auto_plug(const peripheral_profile &before, const peripheral_profile &after, int port) {
    for (const peripheral_profile_entry &entry : after.entries) {
        if (entry.device_type_id.empty()) continue;
        const peripheral_profile_entry *was = layout_entry(before, entry.port_path);
        if (was && was->device_type_id.empty()) auto_plugged[entry.port_path] = {entry.device_type_id, port};
    }
}

// Titles known to need a light gun, by port_layout_key: they start with one where the system's profile has it. None
// yet.
static bool title_wants_light_gun(std::string_view layout_key) {
    static constexpr std::string_view titles[] = {""};
    if (layout_key.empty()) return false;
    for (const std::string_view title : titles)
        if (!title.empty() && title == layout_key) return true;
    return false;
}

void full_system::strip_light_guns(peripheral_profile &profile) const {
    if (!machine || !machine->devices) return;
    const device_instance *root = machine->devices->find_device(machine->root_device_id);
    if (!root || !root->type) return;
    const hardware_catalog &catalog = get_hardware_catalog();
    std::vector<std::string> removed; // guns' paths: what sits under them goes too
    peripheral_profile result;
    for (const peripheral_profile_entry &entry : profile.entries) {
        if (std::any_of(removed.begin(), removed.end(),
                        [&](const std::string &gun) { return entry.port_path.starts_with(gun + "/"); }))
            continue;
        const device_type_description *type =
            entry.device_type_id.empty() ? nullptr : catalog.find_device_type({entry.device_type_id});
        if (!type || !light_gun_type(*type)) {
            result.entries.push_back(entry);
            continue;
        }
        // The port's description: on the root, or on the device the profile puts at the parent path.
        const size_t slash = entry.port_path.rfind('/');
        const device_type_description *parent = root->type;
        if (slash != std::string::npos) {
            const peripheral_profile_entry *above = layout_entry(profile, entry.port_path.substr(0, slash));
            parent = above && !above->device_type_id.empty() ? catalog.find_device_type({above->device_type_id})
                                                              : nullptr;
        }
        const std::string_view port_id =
            slash == std::string::npos ? std::string_view(entry.port_path)
                                       : std::string_view(entry.port_path).substr(slash + 1);
        std::string replacement;
        if (parent)
            for (const device_port_description &port : parent->ports) {
                if (port.id.value != port_id || !port.min_occupants) continue;
                for (const attachment_compatibility &candidate : catalog.find_compatible_endpoints(port))
                    if (candidate.device && candidate.device->factory && !light_gun_type(*candidate.device)) {
                        replacement = std::string(candidate.device->id.value);
                        break;
                    }
            }
        removed.push_back(entry.port_path);
        result.entries.push_back({.port_path = entry.port_path, .device_type_id = replacement});
    }
    profile = std::move(result);
}

void full_system::note_user_change(const peripheral_profile &before, const peripheral_profile &after) {
    for (const peripheral_profile_entry &entry : after.entries) {
        const peripheral_profile_entry *was = layout_entry(before, entry.port_path);
        if (was && was->device_type_id == entry.device_type_id) continue;
        std::erase_if(auto_plugged, [&](const auto &plug) {
            return plug.first == entry.port_path || entry.port_path.starts_with(plug.first + "/");
        });
    }
}

peripheral_profile full_system::layout_to_save(const peripheral_profile &captured) const {
    peripheral_profile result;
    // The pads' plugs still in place.
    std::vector<std::string> plugged;
    for (const auto &[path, plug] : auto_plugged)
        if (const peripheral_profile_entry *now = layout_entry(captured, path); now && now->device_type_id == plug.type)
            plugged.push_back(path);
    for (const peripheral_profile_entry &entry : captured.entries) {
        bool inside = false, plug = false;
        for (const std::string &path : plugged) {
            plug = plug || entry.port_path == path;
            inside = inside || entry.port_path.starts_with(path + "/");
        }
        if (inside) continue;
        result.entries.push_back(plug ? peripheral_profile_entry{.port_path = entry.port_path} : entry);
    }
    return result;
}

bool full_system::apply_peripheral_profile(const peripheral_profile &profile) {
    if (!machine || !machine->devices) return false;
    auto_plugged.clear();
    close_persistent_storage();
    release_voices();
    session_error error;
    if (!machine->devices->apply_peripheral_profile(machine->root_device_id, profile, error)) {
        refresh_live_hardware();
        return false;
    }
    refresh_live_hardware();
    return true;
}

static std::unique_ptr<machine_instance> construct_frontend_machine(jsm::systems which, AppSettings *settings,
    const machine_construction_request *requested, const machine_runtime_config &runtime) {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(which);
    if (!mode) return {};

    machine_construction_request request;
    configuration_error error;
    if (requested) request = *requested;
    else if (!settings
             || !settings->get_machine_construction_request(
                     which, request, error)) {
        std::fprintf(stderr, "Catalog construction failed for %.*s: %s\n",
                     static_cast<i32>(mode->id.value.size()), mode->id.value.data(),
                     error.message.c_str());
        return nullptr;
    }
    if (!request.mode || request.mode != mode) {
        std::fprintf(stderr, "Construction request does not match %.*s\n",
                     static_cast<i32>(mode->id.value.size()), mode->id.value.data());
        return nullptr;
    }
    std::unique_ptr<machine_instance> machine = construct_machine(request, error, runtime);
    if (!machine) {
        std::fprintf(stderr, "Could not construct %.*s: %s\n",
                     static_cast<i32>(mode->id.value.size()), mode->id.value.data(),
                     error.message.c_str());
        return nullptr;
    }
    return machine;
}

static void connect_network(full_system &frontend) {
    jsm_system *sys = frontend.machine ? frontend.machine->system.get() : nullptr;
    NET::link *cable = sys ? sys->network_link() : nullptr;
    if (!cable) return;
    frontend.network = std::make_unique<NET::router>(*cable);
    if (!frontend.network->start()) frontend.network.reset();
}

static jsm_system *construct_frontend_system(full_system &frontend, jsm::systems which, AppSettings *settings,
    const machine_construction_request *requested) {
    const core_mode_description *mode = get_hardware_catalog().find_core_mode(which);
    if (!mode) return nullptr;
    if (el1::x86_machines_cannot_run() && (jsm::pc_system(which) || which == jsm::systems::XBOX)) {
        std::fprintf(stderr, "[emusyne] exiting: %s\n", el1::unavailable_reason);
        tinyfd_messageBox("Emusyne cannot run this machine", el1::unavailable_reason, "ok", "error", 1);
        std::fflush(nullptr);
        std::_Exit(1);
    }

    frontend.network.reset();
    frontend.machine = construct_frontend_machine(which, settings, requested,
        frontend.bench_isolate_saves
            ? machine_runtime_config{.pc_dynamic = frontend.runtime_config.pc_dynamic,
                                     .pc_dynamic_paced = frontend.runtime_config.pc_dynamic_paced}
            : frontend.runtime_config);
    if (!frontend.machine) return nullptr;
    connect_network(frontend);
    frontend.construction_request = frontend.machine->construction;
    frontend.has_construction_request = true;
    return frontend.machine->system.get();
}

void full_system::setup_system_bios_only(
        jsm::systems which, AppSettings *settings,
        const machine_construction_request *request)
{
    clear_runtime_state();

    sys = construct_frontend_system(*this, which, settings, request);
    assert(sys);

    setup_ios();
    setup_display();
    setup_display2();
    setup_bios();
    setup_debugger_interface();
    apply_configured_resource_bindings(settings);

    setup_audio(settings);
    blank_output_until_next_frame();
}

static bool add_resource_backing(multi_file_set &mfs, const char *path, bool is_folder, jsm::systems system,
    const resource_description &resource, std::string &refusal, std::string &note);

static CHD_LOAD_MODE configured_chd_mode(AppSettings *settings, jsm::systems which)
{
    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *mode = catalog.find_core_mode(which);
    const core_option_description *option = mode ? catalog.find_core_option(*mode, {"chd_mode"}) : nullptr;
    if (!option) return CHD_TO_DISC;
    i32 value = static_cast<i32>(option->default_integer);
    if (settings) value = settings->get_core_option(AppSettings::sys_to_core_key(which), "chd_mode", value);
    return static_cast<CHD_LOAD_MODE>(value);
}

u32 full_system::setup_system_from_path(
        jsm::systems which, const char *path, bool is_folder,
        AppSettings *settings, const machine_construction_request *request)
{
    clear_runtime_state();

    sys = construct_frontend_system(*this, which, settings, request);
    assert(sys);

    setup_ios();
    setup_display();
    setup_display2();
    setup_bios();
    setup_debugger_interface();
    const resource_reference_description *launch_slot = path && path[0] ? launch_resource_for_path(path) : nullptr;
    apply_configured_resource_bindings(settings, launch_slot ? launch_slot->id.value : std::string_view{});

    ROMs.clear();
    launch_path = path ? path : "";
    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *mode = catalog.find_core_mode(which);
    ROMs.chd_mode = configured_chd_mode(settings, which);
    ROMs.prefer_mmap = mode && catalog.find_core_option(*mode, {"chd_mode"}) &&
                       ROMs.chd_mode != CHD_TO_RAM;

    if (!is_folder && str_ends_with_ci(path, ".chd")) {
        chd_load = std::make_unique<chd_load_job>();
        if (chd_load_begin(&ROMs, path, *chd_load, &disc_async)) {
            chd_load_settings = settings;
            chd_load_label = std::filesystem::path(path).stem().string();
            worked = 1;
            return worked;
        }
        chd_load.reset();
    }

    const resource_reference_description *launch = mode && path
        ? catalog.find_launch_resource_for_file_extension(*mode, std::filesystem::path(path).extension().string())
        : nullptr;
    const resource_description *mapped = launch ? catalog.find_resource(launch->device_type_id, launch->resource_id)
                                                : nullptr;
    if (mapped && mapped->map_host_file) {
        std::string note;
        media_refusal.clear();
        worked = add_resource_backing(ROMs, path, is_folder, which, *mapped, media_refusal, note);
        if (!note.empty()) media_notes.push_back(std::string(path) + ": " + note);
    } else
        worked = mfs_add_path(&ROMs, path, is_folder, which);
    finalize_system_load(settings);
    return worked;
}

void full_system::finalize_system_load(AppSettings *settings)
{
    if (sys && settings)
        sys->dump_path = [this, root = (std::filesystem::path(settings->ini_folder_path()) / "inspector").string()](
                             const char *extension) { return numbered_dump_base(root, {extension}) + extension; };
    load_current_ROMs();
#if EMUSYNE_HAS_CORE(xbox)
    // The Xbox renderer's shader pack, in the game's folder as the inspector's captures are: the renderer
    // builds the pipelines the game drew with before, and keeps the new ones.
    if (sys && settings && sys->kind == jsm::systems::XBOX) {
        const std::u8string folder = game_folder(std::filesystem::path(settings->ini_folder_path()) / "shaders").u8string();
        static_cast<XBOX::core *>(sys)->gpu.host.shader_pack_folder.assign(folder.begin(), folder.end());
    }
#endif
    setup_audio(settings);
    if (pinned_rtc_epoch >= 0 && sys) {
        if (sys->set_current_rtc_epoch(pinned_rtc_epoch)) rtc_booted = true;
    }
    blank_output_until_next_frame();
}

bool full_system::tick_disc_load(uint64_t budget_ns)
{
    if (!chd_load) return false;
    if (!chd_load_step(*chd_load, budget_ns))
        return true;
    AppSettings *settings = chd_load_settings;
    worked = chd_load_finish(*chd_load) ? 1 : 0;
    chd_load.reset();
    chd_load_settings = nullptr;
    finalize_system_load(settings);
    return false;
}

void full_system::abort_disc_load()
{
    if (!chd_load) return;
    chd_load_abort(*chd_load);
    chd_load.reset();
    disc_async.reset();
    chd_load_settings = nullptr;
    worked = 0;
}

struct platform_off_mode {
    host_platform platform;
    std::string_view id;
};
static constexpr platform_off_mode platform_off_modes[] = {
    {host_platform::steam_deck, "nintendo_ds"},
    {host_platform::steam_deck, "genesis.32x_ntsc"},
    {host_platform::steam_deck, "genesis.32x_pal"},
};

bool core_mode_off_here(const core_mode_description &mode)
{
    const core_family_description *family = get_hardware_catalog().find_core_family_for_mode(mode.id);
    for (const platform_off_mode &row : platform_off_modes)
        if ((row.id == mode.id.value || (family && row.id == family->id.value)) && host_is(row.platform))
            return true;
    return false;
}

bool gui_mode_needs_opt_in(const core_mode_description &mode)
{
    return core_mode_needs_opt_in(mode) || (!mode.unavailable && core_mode_off_here(mode));
}

bool gui_mode_offered(const core_mode_description &mode, bool opted_in)
{
    return core_mode_offered(mode, opted_in) && (opted_in || !core_mode_off_here(mode));
}

bool gui_family_experimental(const core_family_description &family)
{
    if (family.modes.empty()) return false;
    for (const core_mode_description &mode : family.modes)
        if (!mode.in_development && !mode.unavailable) return false;
    return true;
}

bool gui_family_chosen(const AppSettings &settings, const core_family_description &family)
{
    if (get_hardware_catalog().core_families().size() == 1) return true;
    const std::optional<bool> choice = settings.get_system_choice(family.id.value);
    return choice ? *choice : !gui_family_experimental(family);
}

std::string gui_family_list_label(const core_family_description &family)
{
    return std::string(family.label) + (gui_family_experimental(family) ? " (experimental!)" : "");
}

bool gui_mode_available(const AppSettings &settings, const core_mode_description &mode)
{
    const std::string mode_id(mode.id.value);
    if (gui_mode_offered(mode, settings.get_development_mode_enabled(mode_id.c_str()))) return true;
    const core_family_description *family = get_hardware_catalog().find_core_family_for_mode(mode.id);
    return family && gui_family_experimental(*family) && gui_family_chosen(settings, *family);
}

bool gui_mode_chosen(const AppSettings &settings, const core_mode_description &mode)
{
    if (!gui_mode_available(settings, mode)) return false;
    const core_family_description *family = get_hardware_catalog().find_core_family_for_mode(mode.id);
    return !family || gui_family_chosen(settings, *family);
}

namespace {
struct host_audio_probe {
    bool headphones{};
    bool os_spatial_available{};
    u32 host_channels{2};
};

host_audio_probe probe_host_audio()
{
    host_audio_probe p{};
#if defined(_WIN32)
    // The mix format is the shared-mode device's own (miniaudio's): headphones under Windows Sonic or Dolby
    // Atmos take 7.1.
    const windows_sound_output win = probe_windows_sound_output();
    p.headphones = win.headphones || win.spatial_objects;
    p.os_spatial_available = win.spatial_objects;
    p.host_channels = win.mix_channels;
#elif defined(__APPLE__)
    if (__builtin_available(macOS 12.0, *)) p.os_spatial_available = true;
    p.headphones = spatial_renderer::default_output() == spatial_renderer::output::headphones;
    p.host_channels = audiowrap::probe_output_channels();
#elif defined(__ANDROID__)
    p.headphones = host().xr;
#else
    p.host_channels = audiowrap::probe_output_channels();
#endif
    return p;
}

// The output as last probed. A probe opens an audio context or endpoints (milliseconds to tens of them): the
// first is made where it is asked, as is a forced one (a game's audio starting, a lost sink, an Audio option
// changed). Where the OS notifies output changes, one since the last probe refreshes it on a thread of its own
// while the old value stays in use; nothing else probes again.
struct host_audio_probe_cache {
    std::mutex lock;
    host_audio_probe value{};
    u32 generation{}; // audio_output_generation() when the value's probe began
    u64 next_ticket{}, value_ticket{}; // a probe that began before the value's own does not replace it
    bool valid{};
    bool refreshing{};
    std::atomic<u32> landed{}; // one for each probe stored
};

host_audio_probe_cache &probe_cache()
{
    static auto *cache = new host_audio_probe_cache; // never destroyed: a refresh may outlive exit
    return *cache;
}

void store_probe(host_audio_probe_cache &cache, const host_audio_probe &fresh, u32 generation, u64 ticket)
{
    if (ticket < cache.value_ticket) return;
    cache.value = fresh;
    cache.generation = generation;
    cache.value_ticket = ticket;
    cache.valid = true;
    cache.landed.fetch_add(1, std::memory_order_release);
}

host_audio_probe cached_host_audio_probe(bool force_refresh)
{
    host_audio_probe_cache *cache = &probe_cache();
    u64 ticket;
    {
        std::lock_guard<std::mutex> hold(cache->lock);
        const u32 generation = audio_output_generation();
        if (!force_refresh && cache->valid) {
            if (generation != cache->generation && !cache->refreshing) {
                cache->refreshing = true;
                const u64 refresh_ticket = ++cache->next_ticket;
                std::thread([cache, generation, refresh_ticket] {
                    const host_audio_probe fresh = probe_host_audio();
                    std::lock_guard<std::mutex> hold_fresh(cache->lock);
                    store_probe(*cache, fresh, generation, refresh_ticket);
                    cache->refreshing = false;
                }).detach();
            }
            return cache->value;
        }
        ticket = ++cache->next_ticket;
    }
    const u32 generation = audio_output_generation();
    const host_audio_probe fresh = probe_host_audio();
    std::lock_guard<std::mutex> hold(cache->lock);
    store_probe(*cache, fresh, generation, ticket);
    return fresh;
}

u32 host_audio_probes_landed()
{
    return probe_cache().landed.load(std::memory_order_acquire);
}
} // namespace

i32 xbox_dsp_mode(const AppSettings &settings, const char *core_key)
{
    const i32 fallback = core_option_default(jsm::systems::XBOX, "xbox_dsp_emulation", 1);
    i32 mode = settings.get_core_option(core_key, "xbox_dsp_emulation",
        implied_option_default(settings, core_key, jsm::systems::XBOX, "xbox_dsp_emulation", fallback));
    // Automatic: On, or Symphony with two cores or fewer (the default's rule).
    if (mode == -1) mode = host().low_power ? 2 : 1;
    return mode >= 0 && mode <= 2 ? mode : 1;
}

// An option's value as set, else its default here (implied_option_default's).
static i32 xbox_audio_setting(const AppSettings &settings, const char *core_key, const char *key)
{
    const i32 fallback = core_option_default(jsm::systems::XBOX, key, 0);
    return settings.get_core_option(core_key, key,
                                    implied_option_default(settings, core_key, jsm::systems::XBOX, key, fallback));
}

xbox_audio_route resolve_xbox_audio_route(const AppSettings &settings, const char *core_key, bool force_probe)
{
    using route = xbox_audio_route;
    using render = route::render_kind;
    route r{};
    if (!core_key || !core_key[0]) return r;
    const host_audio_probe probe = cached_host_audio_probe(force_probe);
    r.os_spatial_available = probe.os_spatial_available;
    r.host_channels = probe.host_channels;
    r.discrete_51_available = probe.host_channels > 2;
#if defined(_WIN32)
    // Windows Sonic and Dolby Atmos take a 7.1 mix for the headphones they render to: two channels.
    r.wide_output = r.discrete_51_available && !probe.os_spatial_available;
#else
    r.wide_output = r.discrete_51_available;
#endif
#if defined(__APPLE__)
    // macOS plays 5.1 to speakers through its spatial mixer, as virtual speakers where there are two.
    r.speakers_51_available = probe.os_spatial_available;
#else
    r.speakers_51_available = r.discrete_51_available;
#endif
    r.dsp_mode = xbox_dsp_mode(settings, core_key);
    r.dsp_accurate = r.dsp_mode == 1;
    r.surround = xbox_audio_setting(settings, core_key, "surround_51") != 0;

    const i32 endpoint_opt = settings.get_core_option(core_key, "audio_endpoint", 0);
    if (endpoint_opt == 1) r.endpoint = route::endpoint_kind::headphones;
    else if (endpoint_opt == 2) r.endpoint = route::endpoint_kind::speakers;
    else r.endpoint = probe.headphones ? route::endpoint_kind::headphones : route::endpoint_kind::speakers;
    const bool headphones = r.endpoint == route::endpoint_kind::headphones;

    // The host's part, for each render.
    const auto play = [&r](render kind) {
        r.render = kind;
        r.ring_channels = kind == render::console_stereo ? 2 : 6;
        r.sink_preference = audio_sink_preference::miniaudio_out;
        r.force_stereo_output = kind == render::fold || kind == render::binaural || kind == render::os_windows;
        r.downmix = kind == render::binaural ? audio_downmix_mode::binaural
                  : kind == render::os_mac ? audio_downmix_mode::macos_spatial
                  : audio_downmix_mode::itu_bs775;
        r.mac_spatial = kind == render::os_mac;
        // A spatial bed that fails to open plays through the stereo output, folded.
        if (kind == render::os_windows) r.sink_preference = audio_sink_preference::win_spatial_bed;
    };
    // The operating system's spatial audio, where it is on.
    std::optional<render> os_render;
#if defined(__APPLE__)
    if (r.os_spatial_available) os_render = render::os_mac;
#elif defined(_WIN32)
    if (r.os_spatial_available) os_render = render::os_windows;
#endif

    // Advanced overrides first.
    if (headphones) {
        const i32 hp_opt = settings.get_core_option(core_key, "headphones_spatial", 0);
        if (hp_opt >= 1 && hp_opt <= 4) {
            r.advanced_override = true;
            if (hp_opt == 4) play(render::console_stereo);
            else if (hp_opt == 3 && r.discrete_51_available) {
                play(render::discrete_51);
                r.downmix = audio_downmix_mode::binaural; // should the output turn out to have two channels
            } else if (hp_opt == 2 && os_render) {
                play(*os_render);
                if (r.render == render::os_windows) r.downmix = audio_downmix_mode::binaural; // should the bed fail
            } else {
                play(render::binaural);
            }
            return r;
        }
    } else {
        const i32 spk_opt = settings.get_core_option(core_key, "speakers_layout", 0);
        const bool xtc = settings.get_core_option(core_key, "xbox_sensaura_xtc", 0) != 0;
        const bool spk_51 = spk_opt == 2 && r.speakers_51_available;
        // Sensaura XTC: the console says Stereo (implied_option_default) and its stereo plays as it is.
        if (xtc && !spk_51) {
            r.advanced_override = true;
            r.sensaura_xtc = true;
            play(render::console_stereo);
            return r;
        }
        if (spk_opt >= 1 && spk_opt <= 3) {
            r.advanced_override = true;
            if (spk_opt == 3) play(render::console_stereo);
#if defined(__APPLE__)
            else if (spk_51) play(render::os_mac);
#else
            else if (spk_51) play(render::discrete_51);
#endif
            else play(render::fold);
            return r;
        }
    }

    // 5.1 surround sound Off: the console's own stereo, nothing folded on the host.
    if (!r.surround) {
        play(render::console_stereo);
        return r;
    }
    if (headphones) {
        const i32 choice = xbox_audio_setting(settings, core_key, "headphones_downmix");
        if (choice == route::downmix_os) {
            r.os_fallback = !os_render;
            play(os_render.value_or(render::binaural));
            if (r.render == render::os_windows) r.downmix = audio_downmix_mode::binaural; // should the bed fail
        } else {
            play(choice == route::downmix_fold ? render::fold : render::binaural);
        }
        return r;
    }
    // Speakers: more than two plays the 5.1 as it is, two the downmix chosen.
    if (r.wide_output) {
        play(render::discrete_51);
        return r;
    }
    if (xbox_audio_setting(settings, core_key, "speakers_downmix") == route::downmix_os) {
        r.os_fallback = !os_render;
        play(os_render.value_or(render::fold));
    } else {
        play(render::fold);
    }
    return r;
}

bool xbox_audio_option_visible(std::string_view key, const AppSettings &settings, const char *core_key)
{
    if (!core_key || !core_key[0]) return true;
    if (key != "headphones_downmix" && key != "speakers_downmix" && key != "headphones_spatial" &&
        key != "head_tracking" && key != "speakers_layout" && key != "xbox_sensaura_xtc")
        return true;
    const xbox_audio_route route = resolve_xbox_audio_route(settings, core_key);
    const bool headphones = route.endpoint == xbox_audio_route::endpoint_kind::headphones;
    // The downmixes are 5.1 surround sound's; both show, so either can be set before it is in use.
    if (key == "headphones_downmix") return route.surround;
#if defined(_WIN32) || defined(__APPLE__)
    if (key == "speakers_downmix") return route.surround;
#else
    if (key == "speakers_downmix") return false; // the fold alone
#endif
    if (key == "head_tracking") {
#if defined(__APPLE__)
        return headphones && route.mac_spatial;
#else
        return false;
#endif
    }
    if (key == "headphones_spatial") return headphones;
    if (key == "speakers_layout") return !headphones;
    // Sensaura XTC gives way to the 5.1 Surround speaker route alone.
    if (key == "xbox_sensaura_xtc")
        return !headphones && !(settings.get_core_option(core_key, "speakers_layout", 0) == 2 &&
                                route.speakers_51_available);
    return true;
}

bool xbox_audio_route_key(std::string_view key)
{
    return key == "audio_endpoint" || key == "headphones_downmix" || key == "speakers_downmix" ||
           key == "headphones_spatial" || key == "speakers_layout";
}

bool xbox_audio_option_live(std::string_view key, const AppSettings &settings, const char *core_key,
                            u32 active_ring_channels)
{
    // The console's audio settings: its EEPROM, read as the game starts.
    if (key == "surround_51" || key == "xbox_sensaura_xtc" || key == "xbox_av_pack" || key == "xbox_audio_mode" ||
        key == "xbox_digital_audio")
        return false;
    if (xbox_audio_route_key(key)) {
        if (active_ring_channels == 0) return true;
        return resolve_xbox_audio_route(settings, core_key).ring_channels == active_ring_channels;
    }
    return true;
}

// Automatic Audio DSPs reach the core resolved. The console's own audio settings (audio mode, digital audio, AV
// pack) follow the route as implied defaults (implied_option_default), never written here.
void sync_xbox_audio_option_change(AppSettings &settings, const char *core_key, std::string_view key,
                                   i32 new_value, jsm_system *sys)
{
    (void)new_value;
    if (!core_key || !core_key[0] || !sys) return;
    if (key == "xbox_dsp_emulation") sys->option_changed("xbox_dsp_emulation", xbox_dsp_mode(settings, core_key));
}

void full_system::apply_live_xbox_audio(AppSettings &settings, bool force_reopen, bool reprobe)
{
    if (!sys || sys->kind != jsm::systems::XBOX || !audio.ok) return;
    const char *core_key = AppSettings::sys_to_core_key(sys->kind);
    const xbox_audio_route route = resolve_xbox_audio_route(settings, core_key, reprobe);
    const bool invalidated = audio.backend_invalidated();
    // The ring's channels are the game's from its start: a route with others waits for the next one. A lost
    // sink still reopens as it was.
    if (active_audio_ring_channels && route.ring_channels != active_audio_ring_channels) {
        if (force_reopen || invalidated) audio.reopen_backend();
        return;
    }
    const u32 sig = route.signature();
    if (!force_reopen && !invalidated && xbox_audio_route_initialized && sig == last_applied_audio_route_sig)
        return;
    // macOS: the spatial mixer follows the default output itself; a route that keeps it only changes the label.
    const bool mac_spatial_changed = xbox_audio_route_initialized && (last_applied_mac_spatial != route.mac_spatial);
    const bool need_reopen = force_reopen || invalidated || mac_spatial_changed
        || audio.sink_preference != route.sink_preference
        || audio.force_stereo_output != route.force_stereo_output;
    audio.sink_preference = route.sink_preference;
    audio.force_stereo_output = route.force_stereo_output;
    last_applied_audio_route_sig = sig;
    last_applied_mac_spatial = route.mac_spatial;
    xbox_audio_route_initialized = true;
    if (need_reopen)
        audio.update_live_routing(route.mac_spatial, route.downmix);
    else
        audio.set_downmix_mode(route.downmix);
}

void full_system::poll_audio_backend(AppSettings *settings)
{
    if (!sys || sys->kind != jsm::systems::XBOX || !audio.ok) return;
    AppSettings *cfg = settings ? settings : app_settings;
    if (!cfg) return;
    const char *core_key = AppSettings::sys_to_core_key(sys->kind);
    const i32 dsp_opt = cfg->get_core_option(core_key, "xbox_dsp_emulation", -2);
    if (dsp_opt != last_xbox_dsp_opt) {
        last_xbox_dsp_opt = dsp_opt;
        sys->option_changed("xbox_dsp_emulation", xbox_dsp_mode(*cfg, core_key));
    }
    const bool invalidated = audio.backend_invalidated();
    // Nothing to do until the OS reports the output changed or a probe of it lands (or the sink is lost).
    const u32 generation = audio_output_generation();
    const u32 landed = host_audio_probes_landed();
    if (!invalidated && generation == last_audio_output_generation && landed == last_audio_probes_landed)
        return;
    last_audio_output_generation = generation;
    last_audio_probes_landed = landed;
    // A reported change probes off this thread and the route follows when it lands; a lost sink probes again
    // here, before it reopens.
    const xbox_audio_route route = resolve_xbox_audio_route(*cfg, core_key, invalidated);
    if (!invalidated && xbox_audio_route_initialized && route.signature() == last_applied_audio_route_sig)
        return;
    apply_live_xbox_audio(*cfg, invalidated, false);
}

namespace {
// The hosts a default is for. The first row that matches the host, system and option gives its default.
enum class host_match : u8 { any, steam_deck, android, macos, low_power, windows_low_power };

bool host_matches(host_match match)
{
    const host_profile &h = host();
    switch (match) {
        case host_match::any: return true;
        case host_match::steam_deck: return h.steam_deck;
        case host_match::android: return h.platform == host_platform::android;
        case host_match::macos: return h.platform == host_platform::macos;
        case host_match::low_power: return h.low_power;
        case host_match::windows_low_power: return h.low_power && h.platform == host_platform::windows;
    }
    return false;
}

struct host_option_default {
    host_match match;
    jsm::systems system;
    std::string_view key;
    i32 value;
};

constexpr host_option_default host_option_defaults[] = {
    // Audio DSPs: Symphony (the DSPs off, the built-in reverb) with two cores or fewer.
    {host_match::low_power, jsm::systems::XBOX, "xbox_dsp_emulation", 2},
    {host_match::android, jsm::systems::XBOX, "xbox_fast_sse", 1},
    {host_match::android, jsm::systems::XBOX, "render_scale", 1},
    {host_match::steam_deck, jsm::systems::XBOX, "render_scale", 0},
    {host_match::windows_low_power, jsm::systems::XBOX, "render_scale", 0},
    {host_match::any, jsm::systems::XBOX, "render_scale", 99},
    {host_match::steam_deck, jsm::systems::XBOX, "xbox_hd_modes", 3}, // 720p: 480p and 720p
    {host_match::steam_deck, jsm::systems::XBOX, "xbox_av_pack", 2}, // hdtv: component, optical out
    // 5.1 surround sound: Off (the console's stereo) on the Deck and Android.
    {host_match::steam_deck, jsm::systems::XBOX, "surround_51", 0},
    {host_match::android, jsm::systems::XBOX, "surround_51", 0},
    // The downmixes: Apple's spatial audio on macOS; elsewhere Symphony's (Windows Sonic is not as good).
    {host_match::macos, jsm::systems::XBOX, "headphones_downmix", xbox_audio_route::downmix_os},
    {host_match::macos, jsm::systems::XBOX, "speakers_downmix", xbox_audio_route::downmix_os},
};
} // namespace

i32 implied_option_default(const AppSettings &settings, const char *core_key, jsm::systems kind,
                           const char *key, i32 fallback)
{
    for (const host_option_default &row : host_option_defaults)
        if (row.system == kind && row.key == key && host_matches(row.match)) return row.value;
    if (kind != jsm::systems::XBOX) return fallback;
    // "Precise shader math" on, before "Rendering" took its place, was Accurate.
    if (!strcmp(key, "rendering") && settings.get_core_option(core_key, "precise_shader_math", 0)) return 1;
    // The console's audio settings follow the route.
    if (strcmp(key, "xbox_audio_mode") && strcmp(key, "xbox_digital_audio") && strcmp(key, "xbox_av_pack"))
        return fallback;
    const xbox_audio_route route = resolve_xbox_audio_route(settings, core_key);
    // The console's own stereo plays: the console says Stereo, so that stereo is a plain mix (with Dolby
    // Digital or Dolby Surround it is the Lt/Rt matrix), and games use Sensaura XTC.
    if (route.ring_channels != 6) {
        if (!strcmp(key, "xbox_audio_mode")) return 1; // stereo
        if (!strcmp(key, "xbox_digital_audio")) return 1; // off
        return fallback;
    }
    // The Xbox's 5.1 needs the console set up for it: games mix discrete 5.1 only when the console
    // says Dolby Digital, which takes an AV pack with a digital output.
    if (!strcmp(key, "xbox_digital_audio")) return 2; // dolby_digital
    if (!strcmp(key, "xbox_av_pack")) return 1; // svideo: the Advanced pack, optical out
    return fallback;
}

void full_system::apply_core_options(AppSettings &settings, const char *core_key)
{
    if (!sys || !core_key || !core_key[0]) return;

    app_settings = &settings;
    cur_core_key = core_key;

    for (auto &opt : sys->options) {
        if (opt.kind == jsm_core_option::OPTION_BUTTON || opt.runtime_only) continue;
        if (opt.kind == jsm_core_option::OPTION_STRING) {
            std::string sv = settings.get_core_option_str(core_key, opt.key, opt.str_value);
            snprintf(opt.str_value, sizeof(opt.str_value), "%s", sv.c_str());
        } else {
            i32 saved = settings.get_core_option(core_key, opt.key,
                                                 implied_option_default(settings, core_key, sys->kind, opt.key, opt.value));
            opt.value = saved;
            if (opt.consumer == COC_core && !opt.construct_only) {
                i32 core_value = opt.value;
                if (sys->kind == jsm::systems::XBOX && !std::strcmp(opt.key, "xbox_dsp_emulation")) {
                    last_xbox_dsp_opt = settings.get_core_option(core_key, opt.key, -2);
                    core_value = xbox_dsp_mode(settings, core_key);
                }
                sys->option_changed(opt.key, core_value);
            }
        }
    }

    // The ports' layout: a game's named profile where it chose one (Remember profile for this game), else the
    // game's own layout, else the system's selected profile, else the machine's own (never a saved machine's last
    // peripherals: a light gun from one game must not ride into the next).
    peripheral_profile profile;
    port_layout_key = compute_port_layout_key();
    if (!port_layout_key.empty())
        settings.move_game_settings(core_key, legacy_game_settings_id().c_str(), game_settings_id().c_str());
    // A saved machine started with no game keeps its own last ports (its dashboard's); with a game in, the bundle's
    // ports never count. Only a layout the user chose for this game may hold a light gun.
    const std::string game_id = peripheral_profile_game_id();
    bool have_layout = false, users_layout = false;
    if (settings.has_game_peripheral_profile_selection(sys->kind, game_id))
        users_layout = have_layout = settings.get_peripheral_profile(sys->kind, game_id, profile);
    if (!have_layout) users_layout = have_layout = settings.get_game_port_layout(sys->kind, port_layout_key, profile);
    const bool bundle_ports = from_machine_bundle && port_layout_key.empty();
    if (!have_layout && !bundle_ports) have_layout = settings.get_peripheral_profile(sys->kind, profile);
    if (!have_layout && !bundle_ports && has_construction_layout) {
        profile = construction_layout;
        have_layout = !profile.entries.empty();
    }
    if (have_layout && !users_layout && !title_wants_light_gun(port_layout_key)) strip_light_guns(profile);
    auto_plugged.clear();
    if (have_layout) {
        session_error profile_error;
        release_voices();
        if (machine->devices->apply_peripheral_profile(machine->root_device_id, profile, profile_error)) {
            io = fsio{};
            inputs = system_io{};
            setup_ios();
        } else {
            std::fprintf(stderr, "\nPeripheral profile rejected: %s\n", profile_error.message.c_str());
        }
    }
    // The keyboard's and connected pads' ports get a controller, the mouse's its gun, where empty, before the game
    // first looks at its ports.
    reconcile_follow_plugs(*this, settings, core_key, nullptr);

    // Sync save/SRAM directory preferences
    restore_persistent_stores_from_state = settings.effective_restore_persistent_stores_from_state(core_key);
    states_in_saves_dir = settings.effective_states_in_saves_dir(core_key);
    sram_in_saves_dir = settings.effective_sram_in_saves_dir(core_key);
    output.hide_overscan = can_hide_overscan() &&
                           (settings.get_core_option(core_key, "hide_overscan", 0) != 0);

    universal_memcard = (sys->kind == jsm::systems::DREAMCAST);

    const std::string global_saves = settings.saves_dir_in_use();
    choose_saves_dirs(global_saves, core_key);

    // Ensure core saves dir exists (best-effort)
    std::error_code ec;
    std::filesystem::create_directories(core_saves_dir, ec);

    state_save_dir = core_saves_dir;
    sram_save_dir = core_saves_dir;

    if (pending_sram.valid && pending_sram.ps && !pending_sram.ps->ready_to_use) {
        std::string stem = "bios";
        if (!ROMs.files.empty()) {
            std::filesystem::path rp =
                std::filesystem::path(ROMs.files[0].path) / ROMs.files[0].name;
            stem = rp.stem().string();
        }
        char sram_path[700];
        snprintf(sram_path, sizeof(sram_path), "%s/%s.sram", sram_save_dir.c_str(), stem.c_str());
        setup_persistent_store(*pending_sram.ps, sram_path);
        pending_sram = {};
    }

    mount_unready_removable_storage();

    // Open any additional per-system persistent stores (e.g. NGP work RAM) beside the primary.
    setup_aux_persistent_stores();

    if (sys) sys->persistent_stores_bound();

    // Cache disk-flush pacing settings (read live in sync_persistent_storage / on pause).
    persistent_store_sync_interval_ms = settings.get_persistent_store_sync_interval_ms();
    persistent_store_sync_on_pause = settings.get_persistent_store_sync_on_pause();

    // RTC: global default source + per-game fast-forward behavior.
    rtc_default_user = settings.get_rtc_default_user();
    rtc_ff_uses_user = settings.get_core_option(core_key, "rtc_ff_uses_user", 1) != 0;
    if (io.nvram.vec) {
        persistent_store &ps = io.nvram.get().nvram.store;
        if (!ps.ready_to_use && ps.requested_size > 0) {
            char sram_path[600];
            snprintf(sram_path, sizeof(sram_path), "%s/%s.sram",
                     core_saves_dir.c_str(), io.nvram.get().nvram.label);
            setup_persistent_store(ps, sram_path);
        }
    }

    // nearest_neighbor: load saved preference; leave the computed default if not yet saved
    {
        i32 nn_saved = settings.get_core_option(core_key, "nearest_neighbor", -1);
        if (nn_saved >= 0) output.nearest_neighbor = (nn_saved != 0);
    }

    setup_present_widgets(settings, core_key);
}

device_control_instance full_system::find_control(IO_CLASSES interface_kind, std::string_view semantic_id) const {
    if (!machine || !machine->devices) return {};
    return machine->devices->find_control(interface_kind, {semantic_id});
}

bool full_system::set_chassis_control_state(std::string_view semantic_id, bool active) {
    const device_control_instance found = find_control(HID_CHASSIS, semantic_id);
    if (!found) return false;
    const JKEYS key = jkey_for_hid_semantic(found.control->semantic_id.value);
    auto *pio = static_cast<physical_io_device *>(found.interface->resolved_object());
    HID_digital_button *button = pio && pio->kind == HID_CHASSIS ? pio->chassis.find_button(key) : nullptr;
    if (!button) return false;
    button->virtual_state = active ? 1u : 0u;
    button->resolve_input();
    return true;
}

void full_system::update_touch(i32 x, i32 y, i32 button_down)
{
    if (io.touchscreen.vec) {
        physical_io_device &pio = io.touchscreen.get();
        JSM_TOUCHSCREEN &ts = pio.touchscreen;
        x += ts.params.x_offset;
        y += ts.params.y_offset;
        u32 in_screen = (x >= 0) && (x < ts.params.width) && (y >= 0) && (y < ts.params.height);
        ts.touch.down = in_screen && button_down;
        if (in_screen) {
            ts.touch.x = x;
            ts.touch.y = y;
        }
    }
}

void full_system::set_mouse_gun_port(int port)
{
    mouse_gun_port = port;
    io.lightgun = {};
    if (port >= 1 && port <= 4) {
        io.lightgun = io.lightguns[port - 1];
    } else if (port < 0) {
        for (const pio_ref &gun : io.lightguns)
            if (gun.vec) {
                io.lightgun = gun;
                break;
            }
    }
}

int full_system::lightgun_port(const physical_io_device *pio) const
{
    for (int port = 1; port <= 4; ++port)
        if (pio && io.lightguns[port - 1].vec == pio) return port;
    return 0;
}

void full_system::update_lightgun(i32 x, i32 y, i32 trigger, i32 start, i32 b)
{
    if (!io.lightgun.vec) return;
    JSM_LIGHTGUN &lg = io.lightgun.get().lightgun;
    x += lg.params.x_offset;
    y += lg.params.y_offset;
    bool onscreen = (x >= 0) && (x < lg.params.width) && (y >= 0) && (y < lg.params.height);
    lg.aim.onscreen = onscreen;
    lg.aim.trigger = trigger; // fires on- OR off-screen; an off-screen shot is how HOTD2 reloads
    lg.aim.start = start;
    lg.aim.b = b;
    if (onscreen) { lg.aim.x = x; lg.aim.y = y; }
}

void full_system::blank_display()
{
    if (!machine || !machine->devices) return;
    for (physical_io_device *pio : machine->devices->physical_io_devices(HID_DISPLAY)) {
        JSM_DISPLAY &display = pio->display;
        for (u32 buffer = 0; buffer < 2; buffer++)
            if (display.output[buffer] && display.output_size[buffer])
                memset(display.output[buffer], 0, display.output_size[buffer]);
        for (u32 buffer = 0; buffer < 2; buffer++)
            if (u32 *meta = static_cast<u32 *>(display.output_debug_metadata[buffer])) meta[0] = 0;
    }
}

void full_system::update_mouse(i32 x, i32 y, i32 button_down, bool valid)
{
    if (io.mouse.vec) {
        physical_io_device &pio = io.mouse.get();
        pio.mouse.abs.x = x;
        pio.mouse.abs.y = y;
        pio.mouse.abs.down = button_down;
        pio.mouse.abs.valid = valid;
    }
}

void full_system::get_savestate_filename(char *pth, size_t sz)
{
    read_file_buf *rfb = &ROMs.files[0];
    const char *dir = !state_save_dir.empty() ? state_save_dir.c_str() : rfb->path;
    snprintf(pth, sz, "%s/%s.save", dir, rfb->name);
}

// Forward declarations for screenshot helpers defined later in this file
static u32 ss_float_to_u32(f32 v);
static u32 ss_clamp_src_pos(f32 uv, u32 size);
static void ss_scale_rgba(u32 *dst, u32 dst_w, u32 dst_h, u32 *src, u32 src_stride,
                           u32 src_x, u32 src_y, u32 src_w, u32 src_h);

static std::string jsst_meta_get_val(const std::string &meta, const char *key)
{
    std::string k = std::string(key) + "=";
    size_t pos = 0;
    while ((pos = meta.find(k, pos)) != std::string::npos) {
        bool line_start = (pos == 0) || (meta[pos - 1] == '\n') || (meta[pos - 1] == '\r');
        if (line_start) {
            size_t value_start = pos + k.size();
            size_t end = meta.find('\n', value_start);
            std::string out = meta.substr(value_start,
                end == std::string::npos ? std::string::npos : end - value_start);
            if (!out.empty() && out.back() == '\r') out.pop_back();
            return out;
        }
        pos += k.size();
    }
    return {};
}

static std::string jsst_meta_get_val(const std::string &meta, const std::string &key) {
    return jsst_meta_get_val(meta, key.c_str());
}

static bool jsst_parse_u32(std::string_view text, u32 &value)
{
    if (text.empty()) return false;
    u32 parsed{};
    const char *begin = text.data();
    const char *end = begin + text.size();
    auto result = std::from_chars(begin, end, parsed, 10);
    if (result.ec != std::errc{} || result.ptr != end) return false;
    value = parsed;
    return true;
}

static bool jsst_parse_u64(std::string_view text, u64 &value) {
    if (text.empty()) return false;
    u64 parsed{};
    const char *begin = text.data();
    const char *end = begin + text.size();
    auto result = std::from_chars(begin, end, parsed, 10);
    if (result.ec != std::errc{} || result.ptr != end) return false;
    value = parsed;
    return true;
}

static bool jsst_parse_u64_hex(std::string_view text, u64 &value)
{
    if (text.empty()) return false;
    u64 parsed{};
    const char *begin = text.data();
    const char *end = begin + text.size();
    auto result = std::from_chars(begin, end, parsed, 16);
    if (result.ec != std::errc{} || result.ptr != end) return false;
    value = parsed;
    return true;
}

static std::string jsst_hex_encode(std::string_view value)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string encoded;
    encoded.resize(value.size() * 2);
    for (size_t i = 0; i < value.size(); i++) {
        u8 byte = static_cast<u8>(value[i]);
        encoded[i * 2] = digits[byte >> 4];
        encoded[i * 2 + 1] = digits[byte & 15];
    }
    return encoded;
}

static i32 jsst_hex_digit(char value)
{
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

static bool jsst_hex_decode(std::string_view encoded, std::string &value)
{
    if (encoded.size() & 1) return false;
    value.resize(encoded.size() / 2);
    for (size_t i = 0; i < value.size(); i++) {
        i32 high = jsst_hex_digit(encoded[i * 2]);
        i32 low = jsst_hex_digit(encoded[i * 2 + 1]);
        if (high < 0 || low < 0) return false;
        value[i] = static_cast<char>((high << 4) | low);
    }
    return true;
}

static void jsst_append_machine_construction_meta(
        std::string &meta, const machine_construction_request &request)
{
    if (!request.family || !request.mode) return;

    meta += "machine_core_family="
            + std::string(request.family->id.value) + "\n";
    meta += "machine_core_mode="
            + std::string(request.mode->id.value) + "\n";
    meta += "machine_config_schema="
            + std::to_string(request.configuration.schema_version) + "\n";
    char hash[32];
    snprintf(hash, sizeof(hash), "%016llx",
             static_cast<unsigned long long>(
                     request.configuration.hash));
    meta += "machine_config_hash=" + std::string(hash) + "\n";
    snprintf(hash, sizeof(hash), "%016llx",
             static_cast<unsigned long long>(request.hash));
    meta += "machine_construction_hash=" + std::string(hash) + "\n";
    meta += "machine_config_count="
            + std::to_string(request.configuration.entries.size())
            + "\n";

    for (size_t i = 0; i < request.configuration.entries.size(); i++) {
        const resolved_configuration_entry &entry = request.configuration.entries[i];
        std::string prefix =
                "machine_config_" + std::to_string(i);
        meta += prefix + "_field=" + entry.field_id + "\n";
        meta += prefix + "_kind="
                + std::to_string(
                        static_cast<u32>(entry.value.kind))
                + "\n";
        std::string value_hex = jsst_hex_encode(configuration_value_text(entry.value));
        meta += prefix + "_value_hex=" + value_hex + "\n";
    }
}

static bool jsst_machine_construction_from_meta(
        const std::string &meta, machine_construction_request &request)
{
    request = {};
    std::string family_id = jsst_meta_get_val(meta, "machine_core_family");
    std::string mode_id = jsst_meta_get_val(meta, "machine_core_mode");
    if (family_id.empty() || mode_id.empty()) return false;

    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *saved_mode = catalog.find_core_mode({mode_id});
    if (!saved_mode) return false;

    u32 config_count{};
    if (!jsst_parse_u32(jsst_meta_get_val(meta, "machine_config_count"), config_count) || config_count > 1024)
        return false;

    struct saved_entry {
        std::string field_id;
        u32 kind{};
        std::string text;
    };
    std::vector<saved_entry> saved(config_count);
    for (u32 i = 0; i < config_count; i++) {
        char key[96];
        snprintf(key, sizeof(key), "machine_config_%u_field", i);
        saved[i].field_id = jsst_meta_get_val(meta, key);
        if (saved[i].field_id.empty()) return false;

        snprintf(key, sizeof(key), "machine_config_%u_kind", i);
        if (!jsst_parse_u32(jsst_meta_get_val(meta, key), saved[i].kind)) return false;

        snprintf(key, sizeof(key), "machine_config_%u_value_hex", i);
        if (!jsst_hex_decode(jsst_meta_get_val(meta, key), saved[i].text)) return false;
    }
    std::vector<saved_configuration_value> values;
    for (const saved_entry &entry : saved) values.push_back({entry.field_id, entry.text});
    const core_mode_description *mode = &saved_configuration_mode(catalog, *saved_mode, values);

    u32 schema{};
    if (!jsst_parse_u32(jsst_meta_get_val(meta, "machine_config_schema"), schema)
        || schema != mode->config_schema_version)
        return false;

    std::vector<configuration_assignment> assignments;
    assignments.reserve(config_count);
    configuration_error error;
    for (const saved_entry &entry : saved) {
        configuration_assignment assignment;
        if (!make_configuration_assignment(*mode, {entry.field_id}, entry.text, assignment, error) ||
            static_cast<u32>(assignment.value.kind) != entry.kind)
            return false;
        assignments.push_back(std::move(assignment));
    }

    if (!make_machine_construction_request(catalog, {family_id}, mode->id, assignments, request, error)) return false;

    u64 config_hash{};
    u64 construction_hash{};
    if (!jsst_parse_u64_hex(jsst_meta_get_val(meta, "machine_config_hash"), config_hash) ||
        !jsst_parse_u64_hex(jsst_meta_get_val(meta, "machine_construction_hash"), construction_hash))
        return false;
    if (config_hash == request.configuration.hash &&
        saved_construction_hash_matches(request, mode_id, construction_hash))
        return true;

    if (config_count < mode->configuration.size()) return true;
    std::fprintf(stderr, "machine bundle: configuration hash mismatch (stored %016llx, resolved %016llx)\n",
                 static_cast<unsigned long long>(config_hash),
                 static_cast<unsigned long long>(request.configuration.hash));
    return false;
}

static void jsst_append_hardware_topology_meta(std::string &meta, const emulation_session &session) {
    input_record_header topology;
    input_record_set_hardware_topology(topology, session);
    meta += "machine_device_count=" + std::to_string(topology.devices.size()) + "\n";
    for (size_t index = 0; index < topology.devices.size(); ++index) {
        const auto &device = topology.devices[index];
        const std::string prefix = "machine_device_" + std::to_string(index);
        meta += prefix + "_id=" + std::to_string(device.id) + "\n";
        meta += prefix + "_type_hex=" + jsst_hex_encode(device.type_id) + "\n";
        meta += prefix + "_ownership=" + std::to_string(static_cast<u32>(device.ownership)) + "\n";
        meta += prefix + "_owner_id=" + std::to_string(device.owner_id) + "\n";
        meta += prefix + "_root=" + std::to_string(device.root ? 1 : 0) + "\n";
    }

    meta += "machine_relationship_count=" + std::to_string(topology.relationships.size()) + "\n";
    for (size_t index = 0; index < topology.relationships.size(); ++index) {
        const auto &relationship = topology.relationships[index];
        const std::string prefix = "machine_relationship_" + std::to_string(index);
        meta += prefix + "_relation=" + std::to_string(static_cast<u32>(relationship.relation)) + "\n";
        meta += prefix + "_parent_id=" + std::to_string(relationship.parent_id) + "\n";
        meta += prefix + "_child_id=" + std::to_string(relationship.child_id) + "\n";
        meta += prefix + "_port_hex=" + jsst_hex_encode(relationship.port_id) + "\n";
        meta += prefix + "_endpoint_hex=" + jsst_hex_encode(relationship.endpoint_id) + "\n";
    }
    input_record_set_resource_bindings(topology, session);
    meta += "machine_resource_count=" + std::to_string(topology.resource_bindings.size()) + "\n";
    for (size_t index = 0; index < topology.resource_bindings.size(); ++index) {
        const auto &binding = topology.resource_bindings[index];
        const std::string prefix = "machine_resource_" + std::to_string(index);
        meta += prefix + "_slot_hex=" + jsst_hex_encode(binding.slot_id) + "\n";
        meta += prefix + "_backing_hex=" + jsst_hex_encode(binding.backing_path) + "\n";
        meta += prefix + "_bound_at=" + std::to_string(static_cast<u32>(binding.bound_at)) + "\n";
    }
}

static bool jsst_hardware_topology_from_meta(const std::string &meta, input_record_header &topology) {
    topology.devices.clear();
    topology.relationships.clear();
    topology.resource_bindings.clear();

    u32 device_count{};
    if (!jsst_parse_u32(jsst_meta_get_val(meta, "machine_device_count"), device_count) || device_count > 4096)
        return false;
    topology.devices.reserve(device_count);
    for (u32 index = 0; index < device_count; ++index) {
        const std::string prefix = "machine_device_" + std::to_string(index);
        u64 id{};
        u64 owner_id{};
        u32 ownership{};
        u32 root{};
        std::string type_id;
        if (!jsst_parse_u64(jsst_meta_get_val(meta, prefix + "_id"), id) ||
            !jsst_parse_u64(jsst_meta_get_val(meta, prefix + "_owner_id"), owner_id) ||
            !jsst_parse_u32(jsst_meta_get_val(meta, prefix + "_ownership"), ownership) || ownership > DO_independent ||
            !jsst_parse_u32(jsst_meta_get_val(meta, prefix + "_root"), root) || root > 1 ||
            !jsst_hex_decode(jsst_meta_get_val(meta, prefix + "_type_hex"), type_id) || type_id.empty())
            return false;
        topology.devices.push_back({
            .id = id,
            .type_id = std::move(type_id),
            .ownership = static_cast<device_ownership>(ownership),
            .owner_id = owner_id,
            .root = root != 0,
        });
    }

    u32 relationship_count{};
    if (!jsst_parse_u32(jsst_meta_get_val(meta, "machine_relationship_count"), relationship_count) ||
        relationship_count > 16384)
        return false;
    topology.relationships.reserve(relationship_count);
    for (u32 index = 0; index < relationship_count; ++index) {
        const std::string prefix = "machine_relationship_" + std::to_string(index);
        u32 relation{};
        u64 parent_id{};
        u64 child_id{};
        std::string port_id;
        std::string endpoint_id;
        if (!jsst_parse_u32(jsst_meta_get_val(meta, prefix + "_relation"), relation) || relation > DR_inserted ||
            !jsst_parse_u64(jsst_meta_get_val(meta, prefix + "_parent_id"), parent_id) ||
            !jsst_parse_u64(jsst_meta_get_val(meta, prefix + "_child_id"), child_id) ||
            !jsst_hex_decode(jsst_meta_get_val(meta, prefix + "_port_hex"), port_id) ||
            !jsst_hex_decode(jsst_meta_get_val(meta, prefix + "_endpoint_hex"), endpoint_id))
            return false;
        topology.relationships.push_back({
            .relation = static_cast<device_relation>(relation),
            .parent_id = parent_id,
            .child_id = child_id,
            .port_id = std::move(port_id),
            .endpoint_id = std::move(endpoint_id),
        });
    }

    u32 resource_count{};
    if (!jsst_parse_u32(jsst_meta_get_val(meta, "machine_resource_count"), resource_count) || resource_count > 4096)
        return false;
    topology.resource_bindings.reserve(resource_count);
    for (u32 index = 0; index < resource_count; ++index) {
        const std::string prefix = "machine_resource_" + std::to_string(index);
        std::string slot_id;
        std::string backing_path;
        u32 bound_at{};
        if (!jsst_hex_decode(jsst_meta_get_val(meta, prefix + "_slot_hex"), slot_id) || slot_id.empty() ||
            !jsst_hex_decode(jsst_meta_get_val(meta, prefix + "_backing_hex"), backing_path) || backing_path.empty() ||
            !jsst_parse_u32(jsst_meta_get_val(meta, prefix + "_bound_at"), bound_at) || bound_at > CAP_runtime)
            return false;
        topology.resource_bindings.push_back({
            .slot_id = std::move(slot_id),
            .backing_path = std::move(backing_path),
            .bound_at = static_cast<config_apply_phase>(bound_at),
        });
    }
    return true;
}

static bool jsst_resource_bindings_match(const input_record_header &saved, const emulation_session &current) {
    const auto live = current.resource_bindings();
    if (saved.resource_bindings.size() != live.size()) return false;
    for (const auto &saved_binding : saved.resource_bindings) {
        auto current_binding = std::find_if(live.begin(), live.end(),
            [&](const auto &candidate) { return candidate.slot_id == saved_binding.slot_id; });
        if (current_binding == live.end() || current_binding->backing_path != saved_binding.backing_path) return false;
    }
    return true;
}

struct jsst_persistent_store_entry {
    device_instance_id device_id{};
    std::string interface_id{};
    std::string backing_path{};
    u64 size{};
    persistent_store *store{};
};

static std::vector<jsst_persistent_store_entry> jsst_live_persistent_stores(emulation_session &session) {
    std::vector<jsst_persistent_store_entry> stores;
    auto append = [&](device_instance_id device_id, std::string interface_id, physical_io_device *pio) {
        if (!pio) return;
        persistent_store *store = persistent_store_for_pio(*pio);
        if (!store || !store->persistent || !store->filename[0] || !store->data || !store->ready_to_use ||
            store->actual_size == 0)
            return;
        for (const auto &existing : stores)
            if (existing.store == store) return;
        stores.push_back({
            .device_id = device_id,
            .interface_id = std::move(interface_id),
            .backing_path = store->filename,
            .size = store->actual_size,
            .store = store,
        });
    };

    for (const device_interface_instance *interface : session.interfaces())
        append(interface->owner_id, interface->id, static_cast<physical_io_device *>(interface->resolved_object()));
    return stores;
}

static void jsst_append_persistent_store_meta(std::string &meta,
    const std::vector<jsst_persistent_store_entry> &stores) {
    meta += "machine_store_count=" + std::to_string(stores.size()) + "\n";
    for (size_t index = 0; index < stores.size(); ++index) {
        const auto &store = stores[index];
        const std::string prefix = "machine_store_" + std::to_string(index);
        meta += prefix + "_device_id=" + std::to_string(store.device_id) + "\n";
        meta += prefix + "_interface_hex=" + jsst_hex_encode(store.interface_id) + "\n";
        meta += prefix + "_backing_hex=" + jsst_hex_encode(store.backing_path) + "\n";
        meta += prefix + "_size=" + std::to_string(store.size) + "\n";
    }
}

static bool jsst_persistent_stores_from_meta(const std::string &meta,
    std::vector<jsst_persistent_store_entry> &stores) {
    stores.clear();
    u32 count{};
    if (!jsst_parse_u32(jsst_meta_get_val(meta, "machine_store_count"), count) || count > 4096) return false;
    stores.reserve(count);
    for (u32 index = 0; index < count; ++index) {
        const std::string prefix = "machine_store_" + std::to_string(index);
        u64 device_id{};
        u64 size{};
        std::string interface_id;
        std::string backing_path;
        if (!jsst_parse_u64(jsst_meta_get_val(meta, prefix + "_device_id"), device_id) ||
            !jsst_parse_u64(jsst_meta_get_val(meta, prefix + "_size"), size) || size == 0 ||
            !jsst_hex_decode(jsst_meta_get_val(meta, prefix + "_interface_hex"), interface_id) || interface_id.empty())
            return false;
        if (!jsst_hex_decode(jsst_meta_get_val(meta, prefix + "_backing_hex"), backing_path) || backing_path.empty())
            return false;
        stores.push_back({
            .device_id = device_id,
            .interface_id = std::move(interface_id),
            .backing_path = std::move(backing_path),
            .size = size,
        });
    }
    return true;
}

struct jsst_chassis_switch_entry {
    device_instance_id device_id{};
    std::string interface_id{};
    std::string control_id{};
    u32 state{};
    HID_digital_button *button{};
};

static std::vector<jsst_chassis_switch_entry> jsst_live_chassis_switches(emulation_session *session) {
    std::vector<jsst_chassis_switch_entry> switches;
    if (!session) return switches;
    for (const device_interface_instance *interface : session->interfaces(HID_CHASSIS)) {
        if (!interface->description) continue;
        auto *pio = static_cast<physical_io_device *>(interface->resolved_object());
        if (!pio || pio->kind != HID_CHASSIS) continue;
        for (const hid_control_description &control : interface->description->controls) {
            if (control.kind != HCK_latching_switch) continue;
            const JKEYS common_id = jkey_for_hid_semantic(control.semantic_id.value);
            HID_digital_button *button = pio->chassis.find_button(common_id);
            if (!button || button->kind != DBK_SWITCH) continue;
            switches.push_back({
                .device_id = interface->owner_id,
                .interface_id = interface->id,
                .control_id = std::string(control.id.value),
                .state = button->state,
                .button = button,
            });
        }
    }
    return switches;
}

static void jsst_append_chassis_switch_meta(std::string &meta, const std::vector<jsst_chassis_switch_entry> &switches) {
    meta += "machine_chassis_switch_count=" + std::to_string(switches.size()) + "\n";
    for (size_t index = 0; index < switches.size(); ++index) {
        const auto &item = switches[index];
        const std::string prefix = "machine_chassis_switch_" + std::to_string(index);
        meta += prefix + "_device_id=" + std::to_string(item.device_id) + "\n";
        meta += prefix + "_interface_hex=" + jsst_hex_encode(item.interface_id) + "\n";
        meta += prefix + "_control_hex=" + jsst_hex_encode(item.control_id) + "\n";
        meta += prefix + "_state=" + std::to_string(item.state) + "\n";
    }
}

static bool jsst_chassis_switches_from_meta(const std::string &meta, std::vector<jsst_chassis_switch_entry> &switches) {
    switches.clear();
    u32 count{};
    if (!jsst_parse_u32(jsst_meta_get_val(meta, "machine_chassis_switch_count"), count) || count > 4096) return false;
    switches.reserve(count);
    for (u32 index = 0; index < count; ++index) {
        const std::string prefix = "machine_chassis_switch_" + std::to_string(index);
        u64 device_id{};
        u32 state{};
        std::string interface_id;
        std::string control_id;
        if (!jsst_parse_u64(jsst_meta_get_val(meta, prefix + "_device_id"), device_id) ||
            !jsst_parse_u32(jsst_meta_get_val(meta, prefix + "_state"), state) ||
            !jsst_hex_decode(jsst_meta_get_val(meta, prefix + "_interface_hex"), interface_id) ||
            interface_id.empty() || !jsst_hex_decode(jsst_meta_get_val(meta, prefix + "_control_hex"), control_id) ||
            control_id.empty())
            return false;
        switches.push_back({
            .device_id = device_id,
            .interface_id = std::move(interface_id),
            .control_id = std::move(control_id),
            .state = state,
        });
    }
    return true;
}

static std::string machine_bundle_id_for(std::string_view mode_id, std::string_view anchor_path)
{
    u64 hash = 1469598103934665603ULL;
    auto add = [&](std::string_view value) {
        for (const u8 byte : std::string(value)) {
            hash ^= byte;
            hash *= 1099511628211ULL;
        }
    };
    add(mode_id);
    add("\n");
    add(anchor_path);
    char text[17]{};
    snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
    return text;
}

static constexpr u64 machine_header_size = 65536;
static constexpr std::array<char, 8> machine_header_magic{'E', 'M', 'A', 'C', 'H', 'N', '1', '\0'};
static constexpr std::array<char, 8> machine_metadata_magic{'E', 'M', 'M', 'E', 'T', 'A', '1', '\0'};

static void write_u64_le(char *destination, u64 value)
{
    for (u32 index = 0; index < 8; ++index) destination[index] = static_cast<char>(value >> (index * 8));
}

static u64 read_u64_le(const char *source)
{
    u64 value{};
    for (u32 index = 0; index < 8; ++index)
        value |= static_cast<u64>(static_cast<u8>(source[index])) << (index * 8);
    return value;
}

static u64 machine_metadata_hash(const void *data, size_t size)
{
    u64 hash = 1469598103934665603ULL;
    const auto *bytes = static_cast<const u8 *>(data);
    for (size_t index = 0; index < size; ++index) {
        hash ^= bytes[index];
        hash *= 1099511628211ULL;
    }
    return hash;
}

bool machine_container_disk_region(std::string_view path, u64 &offset, u64 &size)
{
    return machine_container::disk_region(path, offset, size);
}

bool create_blank_machine_container(std::string_view path, const blank_media_profile_description &profile,
    std::string &error)
{
    error.clear();
    if (!profile.size_bytes || !profile.sector_size || profile.size_bytes % profile.sector_size) {
        error = "The selected disk size is invalid.";
        return false;
    }
    std::filesystem::path output(path);
    std::error_code filesystem_error;
    if (!output.parent_path().empty()) std::filesystem::create_directories(output.parent_path(), filesystem_error);
    if (filesystem_error) {
        error = "The destination folder could not be created.";
        return false;
    }
    if (std::filesystem::exists(output, filesystem_error)) {
        error = "That file already exists.";
        return false;
    }

    std::fstream file(output, std::ios::binary | std::ios::in | std::ios::out | std::ios::trunc);
    if (!file) {
        error = "The machine file could not be created.";
        return false;
    }
    std::array<char, machine_header_size> header{};
    std::copy(machine_header_magic.begin(), machine_header_magic.end(), header.begin());
    write_u64_le(header.data() + 8, 1);
    write_u64_le(header.data() + 16, machine_header_size);
    write_u64_le(header.data() + 24, profile.size_bytes);
    file.write(header.data(), header.size());
    file.seekp(static_cast<std::streamoff>(machine_header_size + profile.size_bytes - 1));
    file.put('\0');
    file.flush();
    if (file) return true;
    file.close();
    std::filesystem::remove(output, filesystem_error);
    error = "The machine file could not be sized.";
    return false;
}

bool import_machine_container(std::string_view source_path, std::string_view destination_path,
    std::atomic<u64> *bytes_copied, const std::atomic<bool> *cancelled, std::string &error)
{
    return machine_container::import_disk(source_path, destination_path, bytes_copied, cancelled, error);
}

static bool read_machine_metadata(std::string_view path, std::vector<u8> &payload)
{
    u64 disk_offset{};
    u64 disk_size{};
    if (!machine_container_disk_region(path, disk_offset, disk_size)) return false;
    std::ifstream file(std::string(path), std::ios::binary | std::ios::ate);
    if (!file) return false;
    const u64 file_size = static_cast<u64>(file.tellg());
    const u64 metadata_start = disk_offset + disk_size;
    if (file_size <= metadata_start || file_size - metadata_start > SIZE_MAX) return false;
    std::vector<char> tail(static_cast<size_t>(file_size - metadata_start));
    file.seekg(static_cast<std::streamoff>(metadata_start));
    if (!file.read(tail.data(), tail.size())) return false;

    constexpr size_t footer_size = 32;
    for (size_t footer = tail.size(); footer >= footer_size; --footer) {
        const size_t position = footer - footer_size;
        if (!std::equal(machine_metadata_magic.begin(), machine_metadata_magic.end(), tail.begin() + position))
            continue;
        const u64 payload_size = read_u64_le(tail.data() + position + 8);
        const u64 expected_hash = read_u64_le(tail.data() + position + 16);
        if (payload_size > position) continue;
        const size_t payload_position = position - static_cast<size_t>(payload_size);
        if (machine_metadata_hash(tail.data() + payload_position, static_cast<size_t>(payload_size)) != expected_hash)
            continue;
        payload.assign(tail.begin() + payload_position, tail.begin() + position);
        return true;
    }
    return false;
}

bool find_machine_bundle_for_anchor(jsm::systems system, std::string_view anchor_path, std::string &bundle_path)
{
    bundle_path.clear();
    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *mode = catalog.find_core_mode(system);
    if (!mode || anchor_path.empty()) return false;
    const std::string extension = std::filesystem::path(anchor_path).extension().string();
    bool eligible{};
    for (const resource_reference_description &reference : mode->launch_resources) {
        const resource_description *resource = catalog.find_resource(reference.device_type_id, reference.resource_id);
        if (resource && resource->kind == RK_block_storage && resource->bind_phase == CAP_power_on &&
            resource->writable && resource->map_host_file &&
            catalog.resource_accepts_file_extension(*resource, extension)) {
            eligible = true;
            break;
        }
    }
    if (!eligible) return false;

    u64 offset{};
    u64 size{};
    if (!machine_container_disk_region(anchor_path, offset, size)) return false;
    machine_bundle_manifest manifest;
    if (!read_machine_bundle(std::string(anchor_path).c_str(), manifest) || manifest.system != system) return false;
    bundle_path = anchor_path;
    return true;
}

static bool write_machine_bundle_metadata(const std::string &path, const std::string &manifest,
    const std::vector<jsst_persistent_store_entry> &stores)
{
    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    if (!mz_zip_writer_init_heap(&zip, 0, 4096)) return false;
    const bool added = mz_zip_writer_add_mem(&zip, "manifest.ini", manifest.data(), manifest.size(),
        MZ_BEST_COMPRESSION);
    bool stores_added = added;
    for (size_t index = 0; stores_added && index < stores.size(); ++index) {
        char archive_name[64];
        snprintf(archive_name, sizeof(archive_name), "stores/%zu.bin", index);
        stores_added = stores[index].store && mz_zip_writer_add_mem(&zip, archive_name, stores[index].store->data,
            stores[index].store->actual_size, MZ_BEST_COMPRESSION);
    }
    void *archive{};
    size_t archive_size{};
    const bool finalized = stores_added && mz_zip_writer_finalize_heap_archive(&zip, &archive, &archive_size);
    mz_zip_writer_end(&zip);
    if (!finalized || !archive) return false;

    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out | std::ios::ate);
    if (!file) {
        mz_free(archive);
        return false;
    }
    std::array<char, 32> footer{};
    std::copy(machine_metadata_magic.begin(), machine_metadata_magic.end(), footer.begin());
    write_u64_le(footer.data() + 8, archive_size);
    write_u64_le(footer.data() + 16, machine_metadata_hash(archive, archive_size));
    file.write(static_cast<const char *>(archive), static_cast<std::streamsize>(archive_size));
    file.write(footer.data(), footer.size());
    file.flush();
    mz_free(archive);
    return !!file;
}

bool read_machine_bundle(const char *path, machine_bundle_manifest &manifest)
{
    manifest = {};
    if (!path || !path[0]) return false;

    std::vector<u8> archive;
    if (!read_machine_metadata(path, archive)) return false;
    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    if (!mz_zip_reader_init_mem(&zip, archive.data(), archive.size(), 0)) return false;
    size_t size{};
    void *data = mz_zip_reader_extract_file_to_heap(&zip, "manifest.ini", &size, 0);
    mz_zip_reader_end(&zip);
    if (!data) return false;
    const std::string meta(static_cast<const char *>(data), size);
    mz_free(data);

    u32 shared_folder_read_only{};
    if (!jsst_parse_u32(jsst_meta_get_val(meta, "machine_bundle_version"), manifest.version) ||
        manifest.version != 1 || !jsst_hex_decode(jsst_meta_get_val(meta, "machine_bundle_id_hex"), manifest.id) ||
        manifest.id.empty() ||
        !jsst_hex_decode(jsst_meta_get_val(meta, "machine_bundle_name_hex"), manifest.name) ||
        !jsst_hex_decode(jsst_meta_get_val(meta, "machine_bundle_anchor_slot_hex"), manifest.anchor_slot_id) ||
        manifest.anchor_slot_id.empty() ||
        !jsst_hex_decode(jsst_meta_get_val(meta, "machine_bundle_anchor_path_hex"), manifest.anchor_path) ||
        !jsst_hex_decode(jsst_meta_get_val(meta, "machine_bundle_shared_folder_hex"),
            manifest.shared_folder_path) ||
        !jsst_parse_u32(jsst_meta_get_val(meta, "machine_bundle_shared_folder_read_only"),
            shared_folder_read_only) || shared_folder_read_only > 1 ||
        !jsst_machine_construction_from_meta(meta, manifest.construction) ||
        !jsst_hardware_topology_from_meta(meta, manifest.topology))
        return false;
    manifest.anchor_path = std::filesystem::path(path).lexically_normal().string();
    manifest.name = std::filesystem::path(manifest.anchor_path).stem().string();
    for (auto &binding : manifest.topology.resource_bindings)
        if (binding.slot_id == manifest.anchor_slot_id) binding.backing_path = manifest.anchor_path;
    manifest.shared_folder_read_only = shared_folder_read_only != 0;

    std::vector<jsst_chassis_switch_entry> switches;
    if (!jsst_chassis_switches_from_meta(meta, switches)) return false;
    manifest.chassis_switches.reserve(switches.size());
    for (auto &item : switches) {
        manifest.chassis_switches.push_back({
            .device_id = item.device_id,
            .interface_id = std::move(item.interface_id),
            .control_id = std::move(item.control_id),
            .state = item.state,
        });
    }
    manifest.system = manifest.construction.mode->system;
    if (manifest.system == jsm::systems::XBOX) return false;
    std::vector<jsst_persistent_store_entry> stores;
    if (!jsst_persistent_stores_from_meta(meta, stores)) return false;
    if (!stores.empty()) {
        mz_zip_zero_struct(&zip);
        if (!mz_zip_reader_init_mem(&zip, archive.data(), archive.size(), 0)) return false;
        for (size_t index = 0; index < stores.size(); ++index) {
            char archive_name[64];
            snprintf(archive_name, sizeof(archive_name), "stores/%zu.bin", index);
            size_t store_size{};
            void *store_data = mz_zip_reader_extract_file_to_heap(&zip, archive_name, &store_size, 0);
            if (!store_data || store_size != stores[index].size) {
                if (store_data) mz_free(store_data);
                mz_zip_reader_end(&zip);
                return false;
            }
            machine_bundle_store store{
                .device_id = stores[index].device_id,
                .interface_id = stores[index].interface_id,
                .data = std::vector<u8>(static_cast<u8 *>(store_data), static_cast<u8 *>(store_data) + store_size),
            };
            mz_free(store_data);
            manifest.persistent_stores.push_back(std::move(store));
        }
        mz_zip_reader_end(&zip);
    }
    return true;
}

bool full_system::setup_system_from_machine_bundle(const char *path, const machine_bundle_manifest &manifest,
    AppSettings &settings)
{
    last_setup_error.clear();
    const std::string bundle_path(path ? path : "");
    std::vector<std::pair<std::string, std::string>> bindings;
    bindings.reserve(manifest.topology.resource_bindings.size());
    for (const auto &binding : manifest.topology.resource_bindings)
        bindings.emplace_back(binding.slot_id, binding.backing_path);
    set_resource_binding_overrides(bindings);
    setup_system_bios_only(manifest.system, &settings, &manifest.construction);
    if (!sys || !machine || !machine->devices) {
        last_setup_error = "The machine could not be constructed from the saved configuration.";
        return false;
    }
    machine_bundle_id = manifest.id;
    machine_bundle_name = manifest.name;
    machine_bundle_path = bundle_path;
    machine_anchor_slot_id = manifest.anchor_slot_id;
    machine_anchor_path = manifest.anchor_path;

    session_error error;
    session_error layout_error;
    has_construction_layout = machine->devices->capture_peripheral_profile(machine->root_device_id,
                                                                           construction_layout, layout_error);
    from_machine_bundle = true;
    release_voices();
    if (!input_record_apply_hardware_topology(*machine->devices, manifest.topology, error)) {
        last_setup_error = "Could not restore the saved peripherals: " + error.message;
        std::fprintf(stderr, "Could not restore machine peripherals: %s\n", error.message.c_str());
        return false;
    }
    refresh_live_hardware(false);
    machine_store_seeds = manifest.persistent_stores;
    for (machine_bundle_store &seed : machine_store_seeds) {
        device_interface_instance *interface = machine->devices->find_interface(seed.device_id, seed.interface_id);
        if (!interface) continue;
        auto *pio = static_cast<physical_io_device *>(interface->resolved_object());
        persistent_store *store = pio ? persistent_store_for_pio(*pio) : nullptr;
        if (!store || seed.data.size() != store->requested_size) continue;
        store->init_data = seed.data.data();
        store->init_data_size = seed.data.size();
        store->init_data_authoritative = true;
        if (store->ready_to_use && store->data) {
            memcpy(store->data, seed.data.data(), seed.data.size());
            if (store->persistent && store->fno) {
                fseek(store->fno, 0, SEEK_SET);
                fwrite(store->data, 1, store->actual_size, store->fno);
                fflush(store->fno);
            }
            store->dirty = false;
            store->init_data_authoritative = false;
        }
    }
    if (pinned_rtc_epoch >= 0 && sys) {
        if (sys->set_current_rtc_epoch(pinned_rtc_epoch)) rtc_booted = true;
    }

    const std::vector<jsst_chassis_switch_entry> live = jsst_live_chassis_switches(machine->devices.get());
    for (const auto &saved : manifest.chassis_switches) {
        auto item = std::find_if(live.begin(), live.end(), [&](const auto &candidate) {
            return candidate.device_id == saved.device_id && candidate.interface_id == saved.interface_id &&
                candidate.control_id == saved.control_id;
        });
        if (item == live.end() || !item->button) return false;
        item->button->state = saved.state;
    }
    return true;
}

bool full_system::establish_machine_bundle(AppSettings &settings)
{
    if (bench_isolate_saves || !machine_bundle_id.empty() || !machine || !machine->devices ||
        !construction_request.mode)
        return !machine_bundle_id.empty();

    const hardware_catalog &catalog = get_hardware_catalog();
    for (const resource_reference_description &reference : construction_request.mode->launch_resources) {
        const resource_description *resource = catalog.find_resource(reference.device_type_id, reference.resource_id);
        if (!resource || resource->kind != RK_block_storage || resource->bind_phase != CAP_power_on ||
            !resource->writable || !resource->map_host_file)
            continue;
        const resource_binding_instance *binding = machine->devices->find_resource_binding(reference.id);
        if (!binding || binding->backing_path.empty()) continue;

        std::error_code error;
        std::filesystem::path anchor = std::filesystem::weakly_canonical(binding->backing_path, error);
        if (error) anchor = std::filesystem::absolute(binding->backing_path, error);
        const std::string anchor_path = error ? binding->backing_path : anchor.lexically_normal().string();
        u64 disk_offset{};
        u64 disk_size{};
        if (!machine_container_disk_region(anchor_path, disk_offset, disk_size)) return false;
        machine_anchor_path = anchor_path;
        machine_anchor_slot_id = reference.id.value;
        machine_bundle_id = machine_bundle_id_for(construction_request.mode->id.value, machine_anchor_path);
        machine_bundle_name = std::filesystem::path(machine_anchor_path).stem().string();
        if (machine_bundle_name.empty()) machine_bundle_name = construction_request.mode->label;
        machine_bundle_path = machine_anchor_path;
        return true;
    }
    return false;
}

bool full_system::persist_machine_bundle()
{
    if (machine_bundle_path.empty() || machine_bundle_id.empty() || !machine || !machine->devices ||
        !has_construction_request)
        return false;

    std::string meta = "machine_bundle_version=1\n";
    meta += "machine_bundle_id_hex=" + jsst_hex_encode(machine_bundle_id) + "\n";
    meta += "machine_bundle_name_hex=" + jsst_hex_encode(machine_bundle_name) + "\n";
    meta += "machine_bundle_anchor_slot_hex=" + jsst_hex_encode(machine_anchor_slot_id) + "\n";
    meta += "machine_bundle_anchor_path_hex=\n";
    meta += "machine_bundle_shared_folder_hex=" + jsst_hex_encode(shared_folder_path) + "\n";
    meta += "machine_bundle_shared_folder_read_only=" +
        std::to_string(!shared_folder || shared_folder->read_only ? 1 : 0) + "\n";
    jsst_append_machine_construction_meta(meta, construction_request);
    jsst_append_hardware_topology_meta(meta, *machine->devices);
    const std::vector<jsst_persistent_store_entry> stores = jsst_live_persistent_stores(*machine->devices);
    jsst_append_persistent_store_meta(meta, stores);
    jsst_append_chassis_switch_meta(meta, jsst_live_chassis_switches(machine->devices.get()));
    return write_machine_bundle_metadata(machine_bundle_path, meta, stores);
}

bool full_system::is_machine_anchor(std::string_view path) const
{
    if (machine_anchor_path.empty() || path.empty()) return false;
    std::error_code error;
    std::filesystem::path candidate = std::filesystem::weakly_canonical(path, error);
    if (error) return path == machine_anchor_path;
    return candidate.lexically_normal().string() == machine_anchor_path;
}

bool full_system::is_machine_anchor_candidate(std::string_view path) const
{
    if (!construction_request.mode || path.empty()) return false;
    const hardware_catalog &catalog = get_hardware_catalog();
    const std::string extension = std::filesystem::path(path).extension().string();
    for (const resource_reference_description &reference : construction_request.mode->launch_resources) {
        const resource_description *resource = catalog.find_resource(reference.device_type_id, reference.resource_id);
        if (resource && resource->kind == RK_block_storage && resource->bind_phase == CAP_power_on &&
            resource->writable && resource->map_host_file &&
            catalog.resource_accepts_file_extension(*resource, extension))
            return true;
    }
    return false;
}

static bool jsst_meta_matches_machine(const std::string &meta, jsm::systems current_system,
    const machine_construction_request *current_request, const emulation_session *current_session) {
    char required_version[32];
    snprintf(required_version, sizeof(required_version), "%d.%d",
             JSST_VERSION_MAJOR, JSST_VERSION_MINOR);
    if (jsst_meta_get_val(meta, "version") != required_version) return false;

    u32 saved_system{};
    if (!jsst_parse_u32(jsst_meta_get_val(meta, "system"), saved_system)
        || saved_system != static_cast<u32>(current_system))
        return false;

    std::vector<jsst_persistent_store_entry> saved_stores;
    if (!jsst_persistent_stores_from_meta(meta, saved_stores)) return false;
    std::vector<jsst_chassis_switch_entry> saved_switches;
    if (!jsst_chassis_switches_from_meta(meta, saved_switches)) return false;

    if (!current_request) {
        return jsst_meta_get_val(meta, "machine_core_mode").empty();
    }

    machine_construction_request saved_request;
    input_record_header saved_topology;
    return jsst_machine_construction_from_meta(meta, saved_request) &&
        jsst_hardware_topology_from_meta(meta, saved_topology) && saved_request.family && current_request->family &&
        saved_request.family->id == current_request->family->id && saved_request.mode && current_request->mode &&
        saved_request.mode->id == current_request->mode->id &&
        saved_request.configuration.schema_version == current_request->configuration.schema_version &&
        saved_request.configuration.hash == current_request->configuration.hash &&
        saved_request.hash == current_request->hash && current_session &&
        jsst_resource_bindings_match(saved_topology, *current_session);
}

struct jsst_bios_manifest_entry {
    std::string name;
    size_t size{};
    std::string sha256;
};

static std::string jsst_sha256_bytes_hex(const void *ptr, size_t size)
{
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    if (ptr && size > 0)
        SHA256_Update(&ctx, ptr, size);

    uint8_t hash[32];
    SHA256_Final(hash, &ctx);

    char hex[65];
    for (i32 i = 0; i < 32; i++)
        snprintf(hex + i * 2, 3, "%02x", hash[i]);
    hex[64] = 0;
    return hex;
}

static bool jsst_is_mutable_firmware_file(const std::string &name)
{
    std::string lower = name;
    for (char &c : lower)
        c = static_cast<char>(std::tolower(static_cast<u8>(c)));

    return lower == "firmware.bin" || // NDS firmware: writable by games
           lower == "dc_flash.bin"; // Dreamcast flash: mutable settings/NVRAM
}

static std::vector<jsst_bios_manifest_entry> jsst_bios_manifest_from_mfs(const multi_file_set &mfs)
{
    std::vector<jsst_bios_manifest_entry> out;
    for (const auto &file : mfs.files) {
        if (!file.buf.ptr || file.buf.size == 0) continue;
        if (jsst_is_mutable_firmware_file(file.name)) continue;

        jsst_bios_manifest_entry entry;
        entry.name = file.name;
        entry.size = file.buf.size;
        entry.sha256 = jsst_sha256_bytes_hex(file.buf.ptr, file.buf.size);
        out.push_back(entry);
    }

    std::sort(out.begin(), out.end(), [](const auto &a, const auto &b) {
        if (a.name != b.name) return a.name < b.name;
        if (a.size != b.size) return a.size < b.size;
        return a.sha256 < b.sha256;
    });
    return out;
}

static std::vector<jsst_bios_manifest_entry> jsst_bios_manifest_from_meta(const std::string &meta)
{
    std::vector<jsst_bios_manifest_entry> out;
    std::string count_str = jsst_meta_get_val(meta, "bios_count");
    if (count_str.empty()) return out;

    i32 count = 0;
    try { count = std::stoi(count_str); } catch (...) { count = 0; }
    if (count < 0) count = 0;

    for (i32 i = 0; i < count; i++) {
        char key[64];
        jsst_bios_manifest_entry entry;

        snprintf(key, sizeof(key), "bios_%d_name", i);
        entry.name = jsst_meta_get_val(meta, key);

        snprintf(key, sizeof(key), "bios_%d_size", i);
        std::string size_str = jsst_meta_get_val(meta, key);
        try { entry.size = static_cast<size_t>(std::stoull(size_str)); } catch (...) { entry.size = 0; }

        snprintf(key, sizeof(key), "bios_%d_sha256", i);
        entry.sha256 = jsst_meta_get_val(meta, key);

        out.push_back(entry);
    }

    std::sort(out.begin(), out.end(), [](const auto &a, const auto &b) {
        if (a.name != b.name) return a.name < b.name;
        if (a.size != b.size) return a.size < b.size;
        return a.sha256 < b.sha256;
    });
    return out;
}

static bool jsst_same_bios_manifest(const std::vector<jsst_bios_manifest_entry> &a,
                                    const std::vector<jsst_bios_manifest_entry> &b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (a[i].name != b[i].name) return false;
        if (a[i].size != b[i].size) return false;
        if (a[i].sha256 != b[i].sha256) return false;
    }
    return true;
}

static void jsst_append_bios_manifest_meta(std::string &meta,
                                           const std::vector<jsst_bios_manifest_entry> &bios)
{
    char line[512];
    snprintf(line, sizeof(line), "bios_count=%zu\n", bios.size());
    meta += line;
    for (size_t i = 0; i < bios.size(); i++) {
        snprintf(line, sizeof(line), "bios_%zu_name=%s\n", i, bios[i].name.c_str());
        meta += line;
        snprintf(line, sizeof(line), "bios_%zu_size=%llu\n", i, static_cast<unsigned long long>(bios[i].size));
        meta += line;
        snprintf(line, sizeof(line), "bios_%zu_sha256=%s\n", i, bios[i].sha256.c_str());
        meta += line;
    }
}

static bool jsst_make_bios_warning(const std::string &meta, const multi_file_set &current_bioses,
                                   char *out, size_t out_sz)
{
    std::string count_str = jsst_meta_get_val(meta, "bios_count");
    if (count_str.empty()) return false;

    auto saved = jsst_bios_manifest_from_meta(meta);
    auto current = jsst_bios_manifest_from_mfs(current_bioses);
    if (jsst_same_bios_manifest(saved, current)) return false;

    const jsst_bios_manifest_entry *saved_first = nullptr;
    const jsst_bios_manifest_entry *current_first = nullptr;
    size_t max_count = std::max(saved.size(), current.size());
    for (size_t i = 0; i < max_count; i++) {
        const jsst_bios_manifest_entry *s = (i < saved.size()) ? &saved[i] : nullptr;
        const jsst_bios_manifest_entry *c = (i < current.size()) ? &current[i] : nullptr;
        if (!s || !c || s->name != c->name || s->size != c->size || s->sha256 != c->sha256) {
            saved_first = s;
            current_first = c;
            break;
        }
    }

    const char *saved_name = saved_first ? saved_first->name.c_str() : "(none)";
    const char *current_name = current_first ? current_first->name.c_str() : "(none)";
    const char *saved_hash = (saved_first && saved_first->sha256.size() >= 8) ? saved_first->sha256.c_str() : "";
    const char *current_hash = (current_first && current_first->sha256.size() >= 8) ? current_first->sha256.c_str() : "";

    snprintf(out, out_sz,
             "This save state was made with a different BIOS configuration.\n\n"
             "Saved BIOS files: %zu\nCurrent BIOS files: %zu\n\n"
             "First difference:\nSaved: %s %.8s\nCurrent: %s %.8s\n\n"
             "The state was loaded, but behavior may differ if the core reads BIOS ROM after restore.",
             saved.size(), current.size(), saved_name, saved_hash, current_name, current_hash);
    return true;
}

enum jsst_slot_compat {
    JSST_SLOT_MISSING,
    JSST_SLOT_USABLE,
    JSST_SLOT_INCOMPATIBLE
};

static bool jsst_file_exists(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

static jsst_slot_compat jsst_check_slot_compat(const char *path, jsm::systems current_system,
    const machine_construction_request *current_request, const emulation_session *current_session) {
    if (!jsst_file_exists(path)) return JSST_SLOT_MISSING;

    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    if (!mz_zip_reader_init_file(&zip, path, 0))
        return JSST_SLOT_INCOMPATIBLE;

    size_t meta_sz = 0;
    void *meta_data = mz_zip_reader_extract_file_to_heap(&zip, "meta.ini", &meta_sz, 0);
    mz_zip_reader_end(&zip);

    if (!meta_data) return JSST_SLOT_INCOMPATIBLE;

    std::string meta(static_cast<const char *>(meta_data), meta_sz);
    mz_free(meta_data);

    return jsst_meta_matches_machine(meta, current_system, current_request, current_session) ? JSST_SLOT_USABLE
                                                                                             : JSST_SLOT_INCOMPATIBLE;
}

void full_system::get_slot_path(char *pth, size_t sz, i32 slot) const
{
    // Use cached state_save_dir if available; fall back to ROM folder.
    const std::string &dir = !state_save_dir.empty() ? state_save_dir
                             : (!ROMs.files.empty() ? std::string(ROMs.files[0].path) : std::string("."));
    std::string machine_id;
    if (has_construction_request && construction_request.mode)
        machine_id = construction_request.mode->id.value;
    else if (sys) {
        const char *sys_cli = AppSettings::sys_to_cli(sys->kind);
        if (sys_cli) machine_id = sys_cli;
    }
    std::string prefix = machine_id.empty() ? "" : machine_id + ".";

    if (!machine_bundle_id.empty()) {
        snprintf(pth, sz, "%s/slot%d.jsst", dir.c_str(), slot);
        return;
    }
    if (ROMs.files.empty()) {
        // BIOS-only boot: include the exact machine so variants do not share slots.
        snprintf(pth, sz, "%s/%sbios.slot%d.jsst", dir.c_str(), prefix.c_str(), slot);
    } else {
        const read_file_buf *rfb = &ROMs.files[0];
        std::filesystem::path p = std::filesystem::path(rfb->path) / rfb->name;
        std::string stem = p.stem().string();
        snprintf(pth, sz, "%s/%s%s.slot%d.jsst", dir.c_str(), prefix.c_str(), stem.c_str(), slot);
    }
}

bool full_system::resolve_slot_path_for_load(
        char *pth, size_t sz, i32 slot, bool *incompatible) const
{
    if (incompatible) *incompatible = false;
    if (!sys) return false;

    char candidate[600];
    get_slot_path(candidate, sizeof(candidate), slot);
    const machine_construction_request *current_request =
            has_construction_request ? &construction_request : nullptr;
    jsst_slot_compat compat = jsst_check_slot_compat(candidate, sys->kind, current_request,
        machine ? machine->devices.get() : nullptr);
    if (compat == JSST_SLOT_USABLE) {
        snprintf(pth, sz, "%s", candidate);
        return true;
    }
    if (incompatible) *incompatible = compat == JSST_SLOT_INCOMPATIBLE;
    return false;
}

bool full_system::slot_has_save(i32 slot) const
{
    if (!sys) return false;
    char path[600];
    return resolve_slot_path_for_load(path, sizeof(path), slot, nullptr);
}

bool full_system::read_slot_thumbnail(i32 slot, slot_thumbnail &out) const
{
    if (!sys) return false;
    char path[600];
    if (!resolve_slot_path_for_load(path, sizeof(path), slot, nullptr)) return false;

    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    if (!mz_zip_reader_init_file(&zip, path, 0)) return false;

    // Extract timestamp from meta.ini
    size_t meta_sz = 0;
    void *meta_data = mz_zip_reader_extract_file_to_heap(&zip, "meta.ini", &meta_sz, 0);
    if (meta_data) {
        std::string meta(static_cast<const char *>(meta_data), meta_sz);
        mz_free(meta_data);
        auto pos = meta.find("timestamp=");
        if (pos != std::string::npos) {
            auto end = meta.find('\n', pos);
            out.timestamp = meta.substr(pos + 10,
                end == std::string::npos ? std::string::npos : end - pos - 10);
        }
    }

    // Extract and decode screenshot.png
    size_t png_sz = 0;
    void *png_data = mz_zip_reader_extract_file_to_heap(&zip, "screenshot.png", &png_sz, 0);
    mz_zip_reader_end(&zip);

    if (png_data) {
        i32 w, h, channels;
        stbi_uc *pixels = stbi_load_from_memory(
            static_cast<const stbi_uc *>(png_data), static_cast<i32>(png_sz),
            &w, &h, &channels, 4);
        mz_free(png_data);
        if (pixels) {
            out.width = static_cast<u32>(w);
            out.height = static_cast<u32>(h);
            out.rgba.assign(pixels, pixels + static_cast<size_t>(w) * h * 4);
            stbi_image_free(pixels);
            out.valid = true;
        }
    }

    return true; // slot file exists (thumbnail may or may not be valid)
}

// PNG-to-memory callback for stbi_write_png_to_func
static void png_mem_write(void *ctx, void *data, i32 size)
{
    auto *buf = static_cast<std::vector<u8> *>(ctx);
    u8 *p = static_cast<u8 *>(data);
    buf->insert(buf->end(), p, p + size);
}

void full_system::capture_screenshot_png(std::vector<u8> &out)
{
    if (!output.backbuffer_backer || !output.display) return;
    if (sys && ((host_display && sys->kind == jsm::systems::XBOX) || sys->kind == jsm::systems::DREAMCAST)) {
        u32 cols = output.display->pixelometry.cols.visible, rows = output.display->pixelometry.rows.visible;
        bool updated_uv = false;
        jsm_present(sys, sys->kind, io.display.get(), output.backbuffer_backer, 0, 0, output.backbuffer_texture.width,
                    output.backbuffer_texture.height, nullptr, cols, rows, updated_uv, nullptr);
    }
    auto &view = should_hide_overscan() ? output.without_overscan : output.with_overscan;

    u32 bw = output.backbuffer_texture.width;
    u32 bh = output.backbuffer_texture.height;
    u32 src_x0 = ss_clamp_src_pos(view.uv0.x, bw);
    u32 src_y0 = ss_clamp_src_pos(view.uv0.y, bh);
    u32 src_x1 = ss_clamp_src_pos(view.uv1.x, bw);
    u32 src_y1 = ss_clamp_src_pos(view.uv1.y, bh);
    if (src_x1 <= src_x0 || src_y1 <= src_y0) return;

    u32 src_w = src_x1 - src_x0;
    u32 src_h = src_y1 - src_y0;
    u32 dst_w = ss_float_to_u32(view.x_size);
    u32 dst_h = ss_float_to_u32(view.y_size);

    u32 *scaled = static_cast<u32 *>(malloc(dst_w * dst_h * 4));
    if (!scaled) return;
    ss_scale_rgba(scaled, dst_w, dst_h,
                  static_cast<u32 *>(output.backbuffer_backer), bw,
                  src_x0, src_y0, src_w, src_h);
    stbi_write_png_to_func(png_mem_write, &out,
                           static_cast<i32>(dst_w), static_cast<i32>(dst_h), 4, scaled, static_cast<i32>(dst_w * 4));
    free(scaled);
}

// Serialise a serialized_state to a byte vector (mirrors write_to_file format)
static std::vector<u8> state_to_bytes(const serialized_state &state)
{
    std::vector<u8> out;
    auto wr = [&](const void *src, size_t n) {
        const u8 *p = static_cast<const u8 *>(src);
        out.insert(out.end(), p, p + n);
    };
    u32 magic = 0xD34DB33F;
    wr(&magic, 4);
    wr(&state.version, 4);
    wr(&state.kind, 4);
    for (const auto &sec : state.sections) {
        wr(&sec.kind, 4);
        wr(&sec.version, 4);
        wr(&sec.sz, 8);
        wr(sec.friendly_name, 50);
        wr(state.buf.data() + sec.offset, sec.sz);
    }
    return out;
}

// ─────────────────────────────────────────────────────────────────────────────
// Media helpers
// ─────────────────────────────────────────────────────────────────────────────

static bool bind_media_interface(jsm_system &system, physical_io_device &pio, multi_file_set &mfs) {
    switch (pio.kind) {
        case HID_CART_PORT:
            if (!pio.cartridge_port.load_cart) return false;
            pio.cartridge_port.load_cart(&system, mfs, pio);
            return true;
        case HID_DISC_DRIVE:
            if (!pio.disc_drive.insert_disc) return false;
            if (pio.disc_drive.mechanism == DDM_tray && pio.disc_drive.open_drive) {
                pio.disc_drive.open_drive(&system);
                pio.disc_drive.door_open = true;
            }
            pio.disc_drive.insert_disc(&system, pio, mfs);
            if (pio.disc_drive.mechanism == DDM_tray && pio.disc_drive.close_drive) {
                pio.disc_drive.close_drive(&system);
                pio.disc_drive.door_open = false;
            }
            return true;
        case HID_AUDIO_CASSETTE:
            if (!pio.audio_cassette.insert_tape) return false;
            pio.audio_cassette.insert_tape(&system, pio, mfs, nullptr);
            return true;
        default: return false;
    }
}

static bool add_resource_backing(multi_file_set &mfs, const char *path, bool is_folder, jsm::systems system,
    const resource_description &resource, std::string &refusal, std::string &note) {
    if (!resource.map_host_file) return mfs_add_path(&mfs, path, is_folder, system);
    if (is_folder) return false;
    std::filesystem::path file_path(path);
    std::error_code error;
    // A hard disk xemu keeps raw (.bin, .img) is taken whatever its extension.
    if (!std::filesystem::is_regular_file(file_path, error) || error ||
        !(get_hardware_catalog().resource_accepts_file_extension(resource, file_path.extension().string()) ||
          (resource.frontend_disk && qcow2_host::is_raw_xbox_disk(path))))
        return false;
    std::filesystem::path parent = file_path.parent_path();
    if (parent.empty()) parent = ".";
    if (resource.frontend_disk) {
        if (!qcow2_host::is_xbox_hard_disk(path)) {
            refusal = "it is not an Xbox hard disk (QCOW2, or a raw image)";
            return false;
        }
        mfs.add_reference(file_path.filename().string().c_str(), parent.string().c_str());
        if (mfs.files.size() != 1 || !mfs.files.front().reference_only ||
            !qcow2_disk_attach(&mfs, path, std::string(resource.label).c_str(), false, note, refusal)) {
            mfs.clear();
            return false;
        }
        return true;
    }
    u64 offset{};
    u64 size{};
    if (machine_container::is_container_path(path)) {
        if (!machine_container_disk_region(path, offset, size)) return false;
        mfs.add_reference(file_path.filename().string().c_str(), parent.string().c_str(), offset, size);
    } else
        mfs.add_reference(file_path.filename().string().c_str(), parent.string().c_str());
    return mfs.files.size() == 1 && mfs.files.front().reference_only;
}

bool full_system::bind_launch_resource(std::string_view slot_id, const char *path, config_apply_phase phase,
    bool is_folder, bool remember) {
    if (!sys || !machine || !machine->devices || !construction_request.mode || slot_id.empty() || !path || !path[0])
        return false;

    resource_binding_target target;
    session_error error;
    if (!machine->devices->resolve_launch_resource(*construction_request.mode, {slot_id}, phase, target, error)) {
        std::fprintf(stderr, "Could not resolve resource %.*s: %s\n", static_cast<i32>(slot_id.size()), slot_id.data(),
            error.message.c_str());
        return false;
    }
    auto *pio = static_cast<physical_io_device *>(target.interface->resolved_object());
    if (!pio) return false;

    if (phase == CAP_runtime) {
        return insert_media(*pio, path, is_folder, remember);
    }

    multi_file_set mfs;
    mfs.chd_mode = configured_chd_mode(app_settings, sys->kind);
    std::string note;
    media_refusal.clear();
    const bool backed = add_resource_backing(mfs, path, is_folder, sys->kind, *target.resource, media_refusal, note);
    if (backed && !note.empty()) media_notes.push_back(std::string(path) + ": " + note);
    // A frontend disk bound over one the drive still holds: the drive gives the old back first, so the machine lets go
    // of what it kept of it (an Xbox disk's EEPROM and CMOS) while its files are still open.
    if (backed && target.resource->frontend_disk && pio->kind == HID_DISC_DRIVE && pio->disc_drive.media_present &&
        pio->disc_drive.remove_disc)
        pio->disc_drive.remove_disc(sys);
    if (backed && target.resource->frontend_disk) {
        machine_disk_reader = mfs.disc_rd;
        machine_disk_owner = mfs.disc_source;
        machine_disk_path = path;
    }
    if (!backed ||
        !bind_media_interface(*sys, *pio, mfs) || (target.resource->map_host_file && !pio->disc_drive.media_present))
        return false;
    if (pio->kind == HID_DISC_DRIVE) pio->disc_drive.media_present = true;

    if (!machine->devices->record_resource_binding(*construction_request.mode, {slot_id}, path, phase, error)) {
        std::fprintf(stderr, "Could not record resource %.*s: %s\n", static_cast<i32>(slot_id.size()), slot_id.data(),
            error.message.c_str());
        return false;
    }

    media_paths[pio] = path;
    if (app_settings && remember) {
        const std::string stable_slot_id(slot_id);
        if (machine_bundle_id.empty())
            app_settings->set_resource_binding_path(sys->kind, stable_slot_id.c_str(), path);
        // An Xbox hard disk put in the slot by hand is the one its games play on from now on (Settings > Xbox).
        const resource_description &r = *target.resource;
        if (sys->kind == jsm::systems::XBOX && !bench_isolate_saves && !restoring_resource_bindings &&
            r.kind == RK_block_storage && r.bind_phase == CAP_power_on && r.writable && r.map_host_file &&
            qcow2_host::is_xbox_hard_disk(path))
            app_settings->set_xbox_hard_disk(path);
    }
    if (remember && !machine_bundle_id.empty()) persist_machine_bundle();
    return true;
}

bool full_system::eject_launch_resource(std::string_view slot_id, config_apply_phase phase, bool remember) {
    if (!sys || !machine || !machine->devices || !construction_request.mode || slot_id.empty()) return false;
    resource_binding_target target;
    session_error error;
    if (!machine->devices->resolve_launch_resource(*construction_request.mode, {slot_id}, phase, target, error))
        return false;
    auto *pio = static_cast<physical_io_device *>(target.interface->resolved_object());
    if (!pio) return false;
    eject_media(*pio, remember);
    return !machine->devices->find_resource_binding({slot_id});
}

bool full_system::apply_configured_resource_bindings(AppSettings *settings, std::string_view launch_slot) {
    if (!construction_request.mode) return true;
    bool success = true;
    missing_resources.clear();
    const bool applying_overrides = use_resource_binding_overrides;
    restoring_resource_bindings = true;
    for (const resource_reference_description &reference : construction_request.mode->launch_resources) {
        const std::string slot_id(reference.id.value);
        if (slot_id == launch_slot) continue;
        std::string path;
        if (use_resource_binding_overrides) {
            auto binding = std::find_if(resource_binding_overrides.begin(), resource_binding_overrides.end(),
                [&](const auto &candidate) { return candidate.first == slot_id; });
            if (binding != resource_binding_overrides.end()) path = binding->second;
        } else if (settings) {
            path = settings->get_resource_binding_path(sys->kind, slot_id.c_str());
        }
        if (path.empty()) continue;
        if (!applying_overrides && settings && sys->kind == jsm::systems::XBOX &&
            std::filesystem::path(path).extension() == ".xmachine") {
            std::fprintf(stderr, "[xbox] Xbox .xmachine files are retired: %s is not used\n", path.c_str());
            settings->set_resource_binding_path(sys->kind, slot_id.c_str(), nullptr);
            continue;
        }
        std::string bundle_path;
        if (!applying_overrides && settings &&
            find_machine_bundle_for_anchor(sys->kind, path, bundle_path)) {
            settings->push_recent_machine(bundle_path.c_str());
            continue;
        }
        std::error_code exists_error;
        const bool present = std::filesystem::exists(path, exists_error) && !exists_error;
        if (!present) {
            missing_resources.push_back(slot_id + " -> " + path);
            success = false;
            continue;
        }
        const bool bound = bind_launch_resource(reference.id.value, path.c_str(), CAP_power_on);
        if (!bound) {
            missing_resources.push_back(slot_id + " -> " + path +
                                        (media_refusal.empty() ? " (bind failed)" : " (" + media_refusal + ")"));
            success = false;
        }
    }
    use_resource_binding_overrides = false;
    resource_binding_overrides.clear();
    restoring_resource_bindings = false;
    return success;
}

void full_system::set_resource_binding_overrides(const std::vector<std::pair<std::string, std::string>> &bindings) {
    resource_binding_overrides = bindings;
    use_resource_binding_overrides = true;
}

std::string full_system::media_display_path(const physical_io_device &pio) const {
    if (auto it = media_paths.find(&pio); it != media_paths.end() && !it->second.empty())
        return it->second;
    if (!machine || !machine->devices) return {};
    if (const resource_reference_description *reference = launch_resource_for_media(pio))
        if (const resource_binding_instance *binding = machine->devices->find_resource_binding(reference->id))
            if (!binding->backing_path.empty()) return binding->backing_path;
    return {};
}

const std::string &full_system::display_name() {
    std::string disc;
    if (sys && sys->kind == jsm::systems::XBOX)
        for (physical_io_device *pio : live_pios())
            if (pio->kind == HID_DISC_DRIVE && pio->disc_drive.media_present) { disc = media_display_path(*pio); break; }
    if (disc != display_title_source) {
        display_title_source = disc;
        display_title = disc.empty() ? std::string() : xiso_title(disc.c_str());
    }
    if (!display_title.empty()) return display_title;
    if (!machine_bundle_name.empty()) return machine_bundle_name;
    if (rom_title.empty() && !ROMs.files.empty()) {
        const read_file_buf &file = ROMs.files[0];
        rom_title = std::filesystem::path(file.name[0] ? file.name : file.path).stem().string();
    }
    return rom_title;
}

bool full_system::media_change_allowed(const physical_io_device &pio) const {
    if (!machine || !machine->devices) return false;
    const resource_description *resource = machine->devices->find_interface_resource(pio.kind, &pio);
    const config_apply_phase phase =
        machine->devices->power_state() == SPS_off ? CAP_power_on : CAP_runtime;
    return resource && resource_binding_allowed_at(*resource, phase);
}

const resource_reference_description *full_system::launch_resource_for_media(const physical_io_device &pio) const {
    if (!machine || !machine->devices || !construction_request.mode) return nullptr;
    const device_interface_instance *interface = machine->devices->find_interface(pio.kind, &pio);
    if (!interface || !interface->description || !interface->description->resource_id) return nullptr;
    const device_instance *owner = machine->devices->find_device(interface->owner_id);
    if (!owner) return nullptr;

    const resource_reference_description *match = nullptr;
    for (const resource_reference_description &reference : construction_request.mode->launch_resources) {
        if (reference.device_type_id != owner->type->id || reference.resource_id != interface->description->resource_id)
            continue;
        if (reference.owner_role_id && reference.owner_role_id.value != owner->role_id) continue;
        if (match) return nullptr;
        match = &reference;
    }
    return match;
}

const resource_reference_description *full_system::launch_resource_for_path(std::string_view path) const {
    if (!construction_request.mode) return nullptr;
    const hardware_catalog &catalog = get_hardware_catalog();
    const std::string extension = std::filesystem::path(path).extension().string();
    const resource_reference_description *match =
        catalog.find_launch_resource_for_file_extension(*construction_request.mode, extension);
    if (!match && construction_request.mode->launch_resources.size() == 1)
        match = &construction_request.mode->launch_resources.front();
    return match;
}

std::string full_system::compute_port_layout_key() const {
    if (!sys) return {};
#if EMUSYNE_HAS_CORE(xbox)
    // The disc's title id, from its certificate: read from the image, else as the machine read it when the disc
    // went in.
    if (sys->kind == jsm::systems::XBOX) {
        u32 title = 0;
        if (const std::string disc = xbox_disc_path(sys, machine.get(), construction_request); !disc.empty())
            title = xiso_title_id(disc.c_str());
        if (!title) {
            const auto *xbox = static_cast<const XBOX::core *>(sys);
            const u32 serial = xbox->disc_title_serial.load(std::memory_order_acquire);
            const u32 seen = xbox->disc_title;
            if (!(serial & 1) && xbox->disc_title_serial.load(std::memory_order_acquire) == serial) title = seen;
        }
        if (title) {
            char key[32];
            std::snprintf(key, sizeof key, "xbox.title:%08x", title);
            return key;
        }
    }
#endif
    // The game file's own name, so moving the library keeps its layout: a multi-file image (a sheet and its
    // tracks) by the folder that holds it; a game launched from a folder by that folder's name.
    std::filesystem::path media;
    if (const std::string disc = xbox_disc_path(sys, machine.get(), construction_request); !disc.empty()) media = disc;
    else if (!ROMs.files.empty()) media = std::filesystem::path(ROMs.files[0].path) / ROMs.files[0].name;
    else if (!launch_path.empty()) media = launch_path;
    else return {};
    media = media.lexically_normal();
    if (!media.has_filename()) media = media.parent_path();
    std::string ext = media.extension().generic_string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](u8 c) { return static_cast<char>(std::tolower(c)); });
    static constexpr std::string_view multi_file[]{".cue", ".gdi", ".ccd", ".mds", ".toc", ".m3u",
                                                   ".bin", ".img", ".sub", ".raw", ".mdf"};
    const bool in_set = std::find(std::begin(multi_file), std::end(multi_file), ext) != std::end(multi_file);
    std::string name = (in_set && media.has_parent_path() ? media.parent_path().filename() : media.filename()).generic_string();
    if (name.empty()) return {};
    std::transform(name.begin(), name.end(), name.begin(), [](u8 c) { return static_cast<char>(std::tolower(c)); });
    return "file:" + name;
}

std::string full_system::peripheral_profile_game_id() const {
    if (!sys || !machine || !machine->devices || !construction_request.mode) return {};
    if (!machine_bundle_id.empty()) return "machine:" + machine_bundle_id;
    for (const resource_reference_description &reference : construction_request.mode->launch_resources) {
        const resource_description *resource = get_hardware_catalog().find_resource(reference.device_type_id,
            reference.resource_id);
        if (!resource || resource->kind != RK_media) continue;
        const resource_binding_instance *binding = machine->devices->find_resource_binding(reference.id);
        if (binding && !binding->backing_path.empty())
            return std::filesystem::path(binding->backing_path).filename().string();
    }
    for (const auto &media : media_paths) {
        if (media.second.empty() || !media.first) continue;
        const resource_reference_description *reference = launch_resource_for_media(*media.first);
        if (!reference) continue;
        const resource_description *resource = get_hardware_catalog().find_resource(reference->device_type_id,
            reference->resource_id);
        if (resource && resource->kind == RK_media) return std::filesystem::path(media.second).filename().string();
    }
    return {};
}

bool full_system::insert_media(physical_io_device &pio, const char *path, bool is_folder, bool remember) {
    if (!sys || !path || !path[0]) return false;
    if (!media_change_allowed(pio)) return false;

    if (machine->devices->power_state() == SPS_off) {
        const resource_reference_description *reference = launch_resource_for_media(pio);
        return reference &&
            bind_launch_resource(reference->id.value, path, CAP_power_on, is_folder, remember);
    }

    multi_file_set mfs;
    if (!mfs_add_path(&mfs, path, is_folder, sys->kind)) return false;

    switch (pio.kind) {
        case HID_CART_PORT:
            if (!pio.cartridge_port.load_cart) return false;
            close_persistent_storage();
            // Remove the current cart before inserting the new one
            if (pio.cartridge_port.unload_cart) pio.cartridge_port.unload_cart(sys);
            pio.cartridge_port.load_cart(sys, mfs, pio);
            break;

        case HID_DISC_DRIVE:
            if (!pio.disc_drive.insert_disc) return false;
            if (pio.disc_drive.media_present) return false;
            if (pio.disc_drive.mechanism == DDM_tray && !pio.disc_drive.door_open) return false;
            // A global memory card, e.g. the Dreamcast VMU, is game-independent.
            if (!universal_memcard) close_persistent_storage();
            pio.disc_drive.insert_disc(sys, pio, mfs);
            pio.disc_drive.media_present = true;
            break;

        case HID_AUDIO_CASSETTE:
            if (!pio.audio_cassette.insert_tape) return false;
            close_persistent_storage();
            pio.audio_cassette.insert_tape(sys, pio, mfs, nullptr);
            cassette_state = CassetteState::Stopped;
            break;

        default:
            return false;
    }

    media_paths[&pio] = path;
    if (const resource_reference_description *reference = launch_resource_for_media(pio)) {
        session_error error;
        machine->devices->record_resource_binding(*construction_request.mode, reference->id, path, CAP_runtime, error);
        if (app_settings && remember) {
            const std::string slot_id(reference->id.value);
            if (machine_bundle_id.empty())
                app_settings->set_resource_binding_path(sys->kind, slot_id.c_str(), path);
        }
    }
    if (remember && !machine_bundle_id.empty()) persist_machine_bundle();
    return true;
}

void full_system::eject_media(physical_io_device &pio, bool remember) {
    if (!sys) return;
    if (!media_change_allowed(pio)) return;

    switch (pio.kind) {
        case HID_CART_PORT:
            if (pio.cartridge_port.unload_cart) pio.cartridge_port.unload_cart(sys);
            break;
        case HID_DISC_DRIVE:
            if (pio.disc_drive.mechanism == DDM_tray && !pio.disc_drive.door_open) return;
            if (pio.disc_drive.remove_disc) pio.disc_drive.remove_disc(sys);
            pio.disc_drive.media_present = false;
            break;
        case HID_AUDIO_CASSETTE:
            if (pio.audio_cassette.remove_tape) pio.audio_cassette.remove_tape(sys);
            cassette_state = CassetteState::Stopped;
            break;
        default:
            return;
    }

    media_paths.erase(&pio);
    if (const resource_reference_description *reference = launch_resource_for_media(pio)) {
        session_error error;
        machine->devices->clear_resource_binding(reference->id, error);
        if (app_settings && remember) {
            const std::string slot_id(reference->id.value);
            if (machine_bundle_id.empty())
                app_settings->set_resource_binding_path(sys->kind, slot_id.c_str(), nullptr);
        }
    }
    if (remember && !machine_bundle_id.empty()) persist_machine_bundle();
}

// ─────────────────────────────────────────────────────────────────────────────

void full_system::save_state_to_slot(i32 slot)
{
    if (!sys) return;
    if (!sys->has.save_state) {
        snprintf(status_msg, sizeof(status_msg), "Save states not supported");
        status_msg_time = ImGui::GetTime();
        return;
    }

    // 1. Serialise CPU/PPU/etc. state
    serialized_state state;
    state.kind = sys->kind;
    machine->save_state(state);
    std::vector<u8> state_bytes = state_to_bytes(state);

    // 2. Capture screenshot as PNG
    std::vector<u8> png_bytes;
    capture_screenshot_png(png_bytes);

    std::vector<jsst_bios_manifest_entry> bios_manifest = jsst_bios_manifest_from_mfs(BIOSes);
    std::vector<jsst_persistent_store_entry> state_stores = jsst_live_persistent_stores(*machine->devices);
    std::vector<jsst_chassis_switch_entry> chassis_switches = jsst_live_chassis_switches(machine->devices.get());

    // 3. Build meta.ini
    std::string meta_str;
    {
        time_t now = time(nullptr);
        char ts[32];
        strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%S", localtime(&now));
        char buf[256];
        snprintf(buf, sizeof(buf),
                 "slot=%d\ntimestamp=%s\nsystem=%d\nversion=%d.%d\n",
                 slot, ts, static_cast<i32>(sys->kind),
                 JSST_VERSION_MAJOR, JSST_VERSION_MINOR);
        meta_str = buf;

        if (has_construction_request)
            jsst_append_machine_construction_meta(
                    meta_str, construction_request);
        jsst_append_hardware_topology_meta(meta_str, *machine->devices);
        jsst_append_persistent_store_meta(meta_str, state_stores);
        jsst_append_chassis_switch_meta(meta_str, chassis_switches);

        jsst_append_bios_manifest_meta(meta_str, bios_manifest);
    }

    // 4. Write zip
    char path[600];
    get_slot_path(path, sizeof(path), slot);

    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    if (!mz_zip_writer_init_file(&zip, path, 0)) {
        snprintf(status_msg, sizeof(status_msg), "Save state failed (zip init)");
        status_msg_time = ImGui::GetTime();
        return;
    }

    mz_zip_writer_add_mem(&zip, "state.bin",
                          state_bytes.data(), state_bytes.size(),
                          MZ_BEST_COMPRESSION);
    if (!png_bytes.empty())
        mz_zip_writer_add_mem(&zip, "screenshot.png",
                              png_bytes.data(), png_bytes.size(),
                              MZ_NO_COMPRESSION); // PNG is already compressed
    mz_zip_writer_add_mem(&zip, "meta.ini",
                          meta_str.c_str(), meta_str.size(),
                          MZ_BEST_COMPRESSION);

    for (size_t index = 0; index < state_stores.size(); ++index) {
        const auto &entry = state_stores[index];
        char archive_name[64];
        snprintf(archive_name, sizeof(archive_name), "stores/%zu.bin", index);
        mz_zip_writer_add_mem(&zip, archive_name, entry.store->data, entry.store->actual_size, MZ_BEST_COMPRESSION);
    }

    // RTC config is owned by the PIO and (de)serialized here by the host, independent of the
    // core's own state. On load the source mode decides behavior: WALLCLOCK keeps tracking real
    // time (the saved time is ignored), USER restores the configured internal time.
    if (JSM_RTC *r = find_rtc()) {
        u8 b[20]; i32 n = 0;
        b[n++] = 1; // version
        b[n++] = static_cast<u8>(r->source);
        b[n++] = r->has_date ? 1 : 0;
        b[n++] = r->present ? 1 : 0;
        auto put = [&](const rtc_datetime &d) {
            b[n++] = d.year & 0xff; b[n++] = (d.year >> 8) & 0xff;
            b[n++] = d.month; b[n++] = d.day;
            b[n++] = d.hour; b[n++] = d.minute; b[n++] = d.second; b[n++] = d.weekday;
        };
        put(r->user); put(r->game);
        mz_zip_writer_add_mem(&zip, "rtc.bin", b, n, MZ_BEST_COMPRESSION);
    }
    mz_zip_writer_finalize_archive(&zip);
    mz_zip_writer_end(&zip);

    if (restore_persistent_stores_from_state) sync_persistent_storage(true);

    snprintf(status_msg, sizeof(status_msg), "Saved to slot %d", slot);
    status_msg_time = ImGui::GetTime();
    printf("\nSaved state slot %d: %s", slot, path);
}

void full_system::load_state_from_slot(i32 slot)
{
    if (!sys) return;
    if (!sys->has.save_state) {
        snprintf(status_msg, sizeof(status_msg), "Save states not supported");
        status_msg_time = ImGui::GetTime();
        return;
    }
    load_bios_warned = false;
    load_bios_warning_str[0] = 0;

    char path[600];
    bool incompatible = false;
    if (!resolve_slot_path_for_load(path, sizeof(path), slot, &incompatible)) {
        snprintf(status_msg, sizeof(status_msg),
                 incompatible ? "Slot %d is incompatible" : "Slot %d is empty",
                 slot);
        status_msg_time = ImGui::GetTime();
        return;
    }

    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    if (!mz_zip_reader_init_file(&zip, path, 0)) {
        snprintf(status_msg, sizeof(status_msg), "Slot %d is empty", slot);
        status_msg_time = ImGui::GetTime();
        return;
    }

    size_t meta_sz = 0;
    void *meta_data = mz_zip_reader_extract_file_to_heap(
            &zip, "meta.ini", &meta_sz, 0);
    if (!meta_data) {
        mz_zip_reader_end(&zip);
        snprintf(status_msg, sizeof(status_msg),
                 "Slot %d: corrupt (no metadata)", slot);
        status_msg_time = ImGui::GetTime();
        return;
    }
    std::string meta(static_cast<const char *>(meta_data), meta_sz);
    mz_free(meta_data);

    const machine_construction_request *current_request =
            has_construction_request ? &construction_request : nullptr;
    if (!jsst_meta_matches_machine(meta, sys->kind, current_request, machine ? machine->devices.get() : nullptr)) {
        mz_zip_reader_end(&zip);
        snprintf(status_msg, sizeof(status_msg),
                 "Slot %d is incompatible", slot);
        status_msg_time = ImGui::GetTime();
        return;
    }

    // Extract state.bin
    size_t state_sz = 0;
    void *state_data = mz_zip_reader_extract_file_to_heap(&zip, "state.bin", &state_sz, 0);
    if (!state_data) {
        mz_zip_reader_end(&zip);
        snprintf(status_msg, sizeof(status_msg), "Slot %d: corrupt (no state)", slot);
        status_msg_time = ImGui::GetTime();
        return;
    }

    if (jsst_make_bios_warning(
                meta, BIOSes, load_bios_warning_str,
                sizeof(load_bios_warning_str)))
        load_bios_warned = true;

    std::vector<jsst_persistent_store_entry> saved_stores;
    if (!jsst_persistent_stores_from_meta(meta, saved_stores)) {
        mz_free(state_data);
        mz_zip_reader_end(&zip);
        snprintf(status_msg, sizeof(status_msg), "Slot %d: invalid persistent stores", slot);
        status_msg_time = ImGui::GetTime();
        return;
    }
    for (const auto &saved : saved_stores) {
        if (!std::filesystem::exists(saved.backing_path)) {
            mz_free(state_data);
            mz_zip_reader_end(&zip);
            snprintf(status_msg, sizeof(status_msg), "Slot %d: missing persistent backing", slot);
            status_msg_time = ImGui::GetTime();
            return;
        }
    }

    input_record_header saved_topology;
    session_error topology_error;
    release_voices();
    if (!jsst_hardware_topology_from_meta(meta, saved_topology) ||
        !input_record_apply_hardware_topology(*machine->devices, saved_topology, topology_error)) {
        mz_free(state_data);
        mz_zip_reader_end(&zip);
        snprintf(status_msg, sizeof(status_msg), "Slot %d: invalid device topology", slot);
        status_msg_time = ImGui::GetTime();
        return;
    }
    refresh_live_hardware(false);

    for (const auto &saved : saved_stores) {
        device_interface_instance *interface = machine->devices->find_interface(saved.device_id, saved.interface_id);
        if (!interface) continue;
        auto *pio = static_cast<physical_io_device *>(interface->resolved_object());
        if (!pio || pio->kind != HID_REMOVABLE_STORAGE) continue;
        persistent_store &store = pio->removable_storage.store;
        if (store.ready_to_use && saved.backing_path == store.filename) continue;

        const bool mounted = mount_removable_storage(*pio, saved.backing_path.c_str(), false);
        if (!mounted) {
            mz_free(state_data);
            mz_zip_reader_end(&zip);
            snprintf(status_msg, sizeof(status_msg), "Slot %d: persistent backing unavailable", slot);
            status_msg_time = ImGui::GetTime();
            return;
        }
    }

    std::vector<jsst_chassis_switch_entry> saved_switches;
    std::vector<jsst_chassis_switch_entry> live_switches = jsst_live_chassis_switches(machine ? machine->devices.get()
                                                                                              : nullptr);
    if (!jsst_chassis_switches_from_meta(meta, saved_switches) || saved_switches.size() != live_switches.size()) {
        mz_free(state_data);
        mz_zip_reader_end(&zip);
        snprintf(status_msg, sizeof(status_msg), "Slot %d: invalid chassis state", slot);
        status_msg_time = ImGui::GetTime();
        return;
    }
    for (const auto &saved : saved_switches) {
        auto live = std::find_if(live_switches.begin(), live_switches.end(), [&](const auto &candidate) {
            return candidate.device_id == saved.device_id && candidate.interface_id == saved.interface_id &&
                candidate.control_id == saved.control_id;
        });
        if (live == live_switches.end() || !live->button) {
            mz_free(state_data);
            mz_zip_reader_end(&zip);
            snprintf(status_msg, sizeof(status_msg), "Slot %d: invalid chassis control", slot);
            status_msg_time = ImGui::GetTime();
            return;
        }
        live->button->state = saved.state;
    }

    std::vector<jsst_persistent_store_entry> live_stores = jsst_live_persistent_stores(*machine->devices);
    if (saved_stores.size() != live_stores.size()) {
        mz_free(state_data);
        mz_zip_reader_end(&zip);
        snprintf(status_msg, sizeof(status_msg), "Slot %d: invalid persistent stores", slot);
        status_msg_time = ImGui::GetTime();
        return;
    }

    std::vector<persistent_store *> destinations(saved_stores.size());
    for (size_t index = 0; index < saved_stores.size(); ++index) {
        const auto &saved = saved_stores[index];
        auto live = std::find_if(live_stores.begin(), live_stores.end(), [&](const auto &candidate) {
            return candidate.device_id == saved.device_id && candidate.interface_id == saved.interface_id;
        });
        if (live == live_stores.end() || live->size != saved.size || live->backing_path != saved.backing_path ||
            !live->store) {
            mz_free(state_data);
            mz_zip_reader_end(&zip);
            snprintf(status_msg, sizeof(status_msg), "Slot %d: persistent backing changed", slot);
            status_msg_time = ImGui::GetTime();
            return;
        }
        destinations[index] = live->store;
    }

    if (restore_persistent_stores_from_state) {
        std::vector<std::vector<u8>> store_data(saved_stores.size());
        bool valid_stores = true;
        for (size_t index = 0; index < saved_stores.size(); ++index) {
            const auto &saved = saved_stores[index];
            char archive_name[64];
            snprintf(archive_name, sizeof(archive_name), "stores/%zu.bin", index);
            size_t size = 0;
            void *data = mz_zip_reader_extract_file_to_heap(&zip, archive_name, &size, 0);
            if (!data || size != saved.size) {
                if (data) mz_free(data);
                valid_stores = false;
                break;
            }
            u8 *bytes = static_cast<u8 *>(data);
            store_data[index].assign(bytes, bytes + size);
            mz_free(data);
        }
        if (!valid_stores) {
            mz_free(state_data);
            mz_zip_reader_end(&zip);
            snprintf(status_msg, sizeof(status_msg), "Slot %d: corrupt persistent stores", slot);
            status_msg_time = ImGui::GetTime();
            return;
        }
        for (size_t index = 0; index < store_data.size(); ++index) {
            persistent_store *destination = destinations[index];
            memcpy(destination->data, store_data[index].data(), store_data[index].size());
            destination->dirty = true;
        }
    }

    // Restore the RTC PIO config the host saved. The source mode (a sticky user choice) governs:
    //   WALLCLOCK -> reseed from the *current* wall clock (real time is respected even now), so a
    //                state saved long ago doesn't pin the clock to its old time.
    //   USER      -> reseed from the restored user/internal time the player configured.
    if (JSM_RTC *r = find_rtc()) {
        size_t sz = 0;
        void *d = mz_zip_reader_extract_file_to_heap(&zip, "rtc.bin", &sz, 0);
        if (d && sz >= 20 && (static_cast<u8 *>(d))[0] == 1) {
            u8 *b = static_cast<u8 *>(d); i32 n = 1;
            r->source = static_cast<rtc_time_source>(b[n++]);
            r->has_date = b[n++] != 0;
            r->present = b[n++] != 0;
            auto get = [&](rtc_datetime &dt) {
                dt.year = static_cast<u16>(b[n] | (b[n + 1] << 8)); n += 2;
                dt.month = b[n++]; dt.day = b[n++];
                dt.hour = b[n++]; dt.minute = b[n++]; dt.second = b[n++]; dt.weekday = b[n++];
            };
            get(r->user); get(r->game);
            r->reseed = true; // core adopts (source==USER ? user : current wall) next frame
        }
        if (d) mz_free(d);
    }

    mz_zip_reader_end(&zip);

    // Deserialise
    serialized_state state;
    deserialize_ret ret;
    memset(&ret, 0, sizeof(ret));

    FILE *f = tmpfile();
    if (f) {
        bool wrote = fwrite(state_data, 1, state_sz, f) == state_sz;
        rewind(f);
        if (wrote) {
            const i32 read_result = state.read_from_file(f, state_sz);
            if (read_result == 0) {
                machine->load_state(state, ret);
                if (ret.success) {
                    if (restore_persistent_stores_from_state) sync_persistent_storage(true);
                    snprintf(status_msg, sizeof(status_msg), "Loaded slot %d", slot);
                    status_msg_time = ImGui::GetTime();
                    printf("\nLoaded state slot %d: %s", slot, path);
                } else {
                    snprintf(status_msg, sizeof(status_msg), "Slot %d: %s", slot,
                        ret.reason[0] ? ret.reason : "load failed");
                    status_msg_time = ImGui::GetTime();
                }
            } else {
                snprintf(status_msg, sizeof(status_msg), "Slot %d: corrupt state", slot);
                status_msg_time = ImGui::GetTime();
            }
        } else {
            snprintf(status_msg, sizeof(status_msg), "Slot %d: load failed", slot);
            status_msg_time = ImGui::GetTime();
        }
        fclose(f);
    } else {
        snprintf(status_msg, sizeof(status_msg), "Slot %d: load failed", slot);
        status_msg_time = ImGui::GetTime();
    }

    mz_free(state_data);
}

void full_system::destroy_system()
{
    release_voices();
    if (sys == nullptr) return;
    sys = nullptr;
    network.reset();
    machine.reset();
    // Reset all IO cvec_ptrs so their vec pointers don't dangle into deleted memory
    io = fsio{};
}

framevars full_system::get_framevars() const
{
    framevars fv = {};
    if (sys) sys->get_framevars(fv);
    return fv;
}

void full_system::setup_display()
{
    JSM_DISPLAY_PIXELOMETRY *p = &output.display->pixelometry;

    // Vulkan/Metal sample NPOT textures fine.
    u32 tw = MAX(p->cols.max_visible, 1u), th = MAX(p->rows.max_visible, 1u);
    TS(output.backbuffer_texture, "emulator backbuffer", tw, th);
    output.nearest_neighbor = true;
    update_display_layout(p->cols.visible, p->rows.visible);

    if (output.backbuffer_backer) free(output.backbuffer_backer);
    output.backbuffer_backer = malloc(output.backbuffer_texture.width * output.backbuffer_texture.height * 4);
    memset(output.backbuffer_backer, 0, output.backbuffer_texture.width * output.backbuffer_texture.height * 4);
    // Upload the zeroed pixels immediately so the GPU texture shows black,
    // not stale pixels from a previous game.
    output.backbuffer_texture.upload_data(output.backbuffer_backer,
        output.backbuffer_texture.width * output.backbuffer_texture.height * 4,
        output.backbuffer_texture.width, output.backbuffer_texture.height);
    //printf("\nX0:%f  X1:%f", output.without_overscan.uv0.x, output.without_overscan.uv1.x);
}

void full_system::update_display_layout(u32 width, u32 height)
{
    if (!output.display || !width || !height || !output.backbuffer_texture.width || !output.backbuffer_texture.height)
        return;
    auto &p = output.display->pixelometry;
    const u32 crop_x = std::min(width, p.overscan.left + p.overscan.right);
    const u32 crop_y = std::min(height, p.overscan.top + p.overscan.bottom);
    const u32 cropped_width = width - crop_x;
    const u32 cropped_height = height - crop_y;
    const auto scale = display_scale_to_geometry(width, height, output.display->geometry);

    output.x_scale_mult = scale.x;
    output.y_scale_mult = scale.y;
    output.with_overscan.x_size = static_cast<f32>(width * scale.x);
    output.with_overscan.y_size = static_cast<f32>(height * scale.y);
    output.without_overscan.x_size = static_cast<f32>(cropped_width * scale.x);
    output.without_overscan.y_size = static_cast<f32>(cropped_height * scale.y);
    const f32 tex_w = static_cast<f32>(output.backbuffer_texture.width);
    const f32 tex_h = static_cast<f32>(output.backbuffer_texture.height);
    output.with_overscan.uv0 = ImVec2(0, 0);
    output.with_overscan.uv1 = ImVec2(width / tex_w, height / tex_h);
    output.without_overscan.uv0 = ImVec2(p.overscan.left / tex_w, p.overscan.top / tex_h);
    output.without_overscan.uv1 = ImVec2((width - std::min(width, p.overscan.right)) / tex_w,
                                         (height - std::min(height, p.overscan.bottom)) / tex_h);
    output.layout_width = width;
    output.layout_height = height;
}

bool full_system::has_second_display() const
{
    return io.display2.vec && output2.display;
}

void full_system::cycle_layout()
{
    u32 next = (static_cast<u32>(current_layout) + 1) % static_cast<u32>(DisplayLayout::COUNT);
    current_layout = static_cast<DisplayLayout>(next);
}

void full_system::set_layout(DisplayLayout l)
{
    current_layout = l;
}

bool full_system::uses_composite_layout() const
{
    return has_second_display() && current_layout != DisplayLayout::SeparateWindows;
}

void full_system::load_layout_settings(AppSettings &settings)
{
    if (!has_second_display() || !sys) return;
    current_layout = static_cast<DisplayLayout>(settings.get_display_layout(sys->kind));
    fav_layout[0] = static_cast<DisplayLayout>(settings.get_display_layout_fav(sys->kind, 0));
    fav_layout[1] = static_cast<DisplayLayout>(settings.get_display_layout_fav(sys->kind, 1));
}

void full_system::save_layout_settings(AppSettings &settings)
{
    if (!has_second_display() || !sys) return;
    settings.set_display_layout(sys->kind, static_cast<u32>(current_layout));
    settings.set_display_layout_fav(sys->kind, 0, static_cast<u32>(fav_layout[0]));
    settings.set_display_layout_fav(sys->kind, 1, static_cast<u32>(fav_layout[1]));
}

void full_system::setup_display2()
{
    if (!has_second_display()) return;
    JSM_DISPLAY_PIXELOMETRY *p = &output2.display->pixelometry;

    u32 tw = MAX(p->cols.max_visible, 1u), th = MAX(p->rows.max_visible, 1u);
    TS(output2.backbuffer_texture, "emulator backbuffer 2", tw, th);
    output2.nearest_neighbor = true;
    update_display2_layout(p->cols.visible, p->rows.visible);

    if (output2.backbuffer_backer) free(output2.backbuffer_backer);
    output2.backbuffer_backer = malloc(output2.backbuffer_texture.width * output2.backbuffer_texture.height * 4);
    memset(output2.backbuffer_backer, 0, output2.backbuffer_texture.width * output2.backbuffer_texture.height * 4);
    output2.backbuffer_texture.upload_data(output2.backbuffer_backer,
        output2.backbuffer_texture.width * output2.backbuffer_texture.height * 4,
        output2.backbuffer_texture.width, output2.backbuffer_texture.height);
}

void full_system::update_display2_layout(u32 width, u32 height)
{
    if (!output2.display || !width || !height || !output2.backbuffer_texture.width || !output2.backbuffer_texture.height)
        return;
    const auto scale = display_scale_to_geometry(width, height, output2.display->geometry);
    output2.x_scale_mult = scale.x;
    output2.y_scale_mult = scale.y;
    output2.with_overscan.x_size = static_cast<f32>(width * scale.x);
    output2.with_overscan.y_size = static_cast<f32>(height * scale.y);
    output2.with_overscan.uv0 = ImVec2(0, 0);
    output2.with_overscan.uv1 = ImVec2(
        static_cast<f32>(width) / output2.backbuffer_texture.width,
        static_cast<f32>(height) / output2.backbuffer_texture.height);
    output2.without_overscan = output2.with_overscan;
    output2.layout_width = width;
    output2.layout_height = height;
}

void full_system::sync_display_configuration()
{
    if (!output.display) return;

    auto &d = *output.display;
    auto &p = d.pixelometry;
    const u32 needed_w = std::max({1u, p.cols.visible, p.cols.max_visible, d.cur_output_width});
    const u32 needed_h = std::max({1u, p.rows.visible, p.rows.max_visible, d.cur_output_height});
    if (needed_w > output.backbuffer_texture.width || needed_h > output.backbuffer_texture.height) {
        const u32 new_w = std::max(needed_w, output.backbuffer_texture.width);
        const u32 new_h = std::max(needed_h, output.backbuffer_texture.height);
        TS(output.backbuffer_texture, "emulator backbuffer", new_w, new_h);
        free(output.backbuffer_backer);
        output.backbuffer_backer = calloc(static_cast<size_t>(new_w) * new_h, 4);
        output.backbuffer_texture.upload_data(output.backbuffer_backer,
            static_cast<size_t>(new_w) * new_h * 4, new_w, new_h);
        output.layout_width = output.layout_height = 0;
    }

    const u32 aspect_w = d.geometry.physical_aspect_ratio.width;
    const u32 aspect_h = d.geometry.physical_aspect_ratio.height;
    const bool geometry_changed = output.geometry_revision != d.geometry_revision ||
        output.declared_width != p.cols.visible || output.declared_height != p.rows.visible ||
        output.declared_max_width != p.cols.max_visible || output.declared_max_height != p.rows.max_visible ||
        output.declared_aspect_width != aspect_w || output.declared_aspect_height != aspect_h ||
        output.declared_aspect_anchor != d.geometry.aspect_anchor ||
        output.declared_reference_width != d.geometry.native_reference.width ||
        output.declared_reference_height != d.geometry.native_reference.height ||
        output.declared_minimum_width != d.geometry.native_minimum.width ||
        output.declared_minimum_height != d.geometry.native_minimum.height ||
        output.declared_overscan_left != p.overscan.left || output.declared_overscan_right != p.overscan.right ||
        output.declared_overscan_top != p.overscan.top || output.declared_overscan_bottom != p.overscan.bottom;
    if (geometry_changed) {
        output.geometry_revision = d.geometry_revision;
        output.declared_width = p.cols.visible;
        output.declared_height = p.rows.visible;
        output.declared_max_width = p.cols.max_visible;
        output.declared_max_height = p.rows.max_visible;
        output.declared_aspect_width = aspect_w;
        output.declared_aspect_height = aspect_h;
        output.declared_aspect_anchor = d.geometry.aspect_anchor;
        output.declared_reference_width = d.geometry.native_reference.width;
        output.declared_reference_height = d.geometry.native_reference.height;
        output.declared_minimum_width = d.geometry.native_minimum.width;
        output.declared_minimum_height = d.geometry.native_minimum.height;
        output.declared_overscan_left = p.overscan.left;
        output.declared_overscan_right = p.overscan.right;
        output.declared_overscan_top = p.overscan.top;
        output.declared_overscan_bottom = p.overscan.bottom;
        update_display_layout(p.cols.visible, p.rows.visible);
    }

    if (d.fps > 0.0 && std::fabs(output.frame_rate - d.fps) > 0.000001) {
        output.frame_rate = d.fps;
        audio.set_frame_rate(static_cast<f32>(d.fps));
    }

    if (!has_second_display()) return;
    auto &d2 = *output2.display;
    auto &p2 = d2.pixelometry;
    const u32 needed_w2 = std::max({1u, p2.cols.visible, p2.cols.max_visible, d2.cur_output_width});
    const u32 needed_h2 = std::max({1u, p2.rows.visible, p2.rows.max_visible, d2.cur_output_height});
    if (needed_w2 > output2.backbuffer_texture.width || needed_h2 > output2.backbuffer_texture.height) {
        const u32 new_w = std::max(needed_w2, output2.backbuffer_texture.width);
        const u32 new_h = std::max(needed_h2, output2.backbuffer_texture.height);
        TS(output2.backbuffer_texture, "emulator backbuffer 2", new_w, new_h);
        free(output2.backbuffer_backer);
        output2.backbuffer_backer = calloc(static_cast<size_t>(new_w) * new_h, 4);
        output2.backbuffer_texture.upload_data(output2.backbuffer_backer,
            static_cast<size_t>(new_w) * new_h * 4, new_w, new_h);
        output2.layout_width = output2.layout_height = 0;
    }
    const u32 aspect_w2 = d2.geometry.physical_aspect_ratio.width;
    const u32 aspect_h2 = d2.geometry.physical_aspect_ratio.height;
    const bool geometry_changed2 = output2.geometry_revision != d2.geometry_revision ||
        output2.declared_width != p2.cols.visible || output2.declared_height != p2.rows.visible ||
        output2.declared_max_width != p2.cols.max_visible || output2.declared_max_height != p2.rows.max_visible ||
        output2.declared_aspect_width != aspect_w2 || output2.declared_aspect_height != aspect_h2 ||
        output2.declared_aspect_anchor != d2.geometry.aspect_anchor ||
        output2.declared_reference_width != d2.geometry.native_reference.width ||
        output2.declared_reference_height != d2.geometry.native_reference.height ||
        output2.declared_minimum_width != d2.geometry.native_minimum.width ||
        output2.declared_minimum_height != d2.geometry.native_minimum.height;
    if (geometry_changed2) {
        output2.geometry_revision = d2.geometry_revision;
        output2.declared_width = p2.cols.visible;
        output2.declared_height = p2.rows.visible;
        output2.declared_max_width = p2.cols.max_visible;
        output2.declared_max_height = p2.rows.max_visible;
        output2.declared_aspect_width = aspect_w2;
        output2.declared_aspect_height = aspect_h2;
        output2.declared_aspect_anchor = d2.geometry.aspect_anchor;
        output2.declared_reference_width = d2.geometry.native_reference.width;
        output2.declared_reference_height = d2.geometry.native_reference.height;
        output2.declared_minimum_width = d2.geometry.native_minimum.width;
        output2.declared_minimum_height = d2.geometry.native_minimum.height;
        update_display2_layout(p2.cols.visible, p2.rows.visible);
    }
}

void full_system::present2()
{
    if (!has_second_display()) return;
    u32 outcols = output2.display->pixelometry.cols.visible;
    u32 outrows = output2.display->pixelometry.rows.visible;
    bool updated_uv = false;

    jsm_present(sys, sys->kind, io.display2.get(), output2.backbuffer_backer, 0, 0,
                output2.backbuffer_texture.width, output2.backbuffer_texture.height,
                nullptr, outcols, outrows, updated_uv, nullptr);
    if (updated_uv && outcols && outrows &&
        (outcols != output2.layout_width || outrows != output2.layout_height))
        update_display2_layout(outcols, outrows);
    u32 up_w = outcols ? outcols : output2.backbuffer_texture.width;
    u32 up_h = outrows ? outrows : output2.backbuffer_texture.height;
    output2.backbuffer_texture.upload_region(output2.backbuffer_backer, output2.backbuffer_texture.width, up_w, up_h);
}

void full_system::clear_output_screen()
{
    if (!output.backbuffer_backer || output.backbuffer_texture.width == 0 || output.backbuffer_texture.height == 0)
        return;

    const u32 bytes = output.backbuffer_texture.width * output.backbuffer_texture.height * 4;
    memset(output.backbuffer_backer, 0, bytes);
    output.backbuffer_texture.upload_data(output.backbuffer_backer,
                                          bytes,
                                          output.backbuffer_texture.width,
                                          output.backbuffer_texture.height);
}

void full_system::blank_output_until_next_frame()
{
    output.blank_until_next_frame = false;
    output.blank_frame = 0;

    if (sys && output.backbuffer_backer) {
        framevars fv = {};
        sys->get_framevars(fv);
        output.blank_frame = fv.master_frame;
        output.blank_until_next_frame = true;
    }

    if (output.display)
        output.display->clear_outputs();
    clear_output_screen();
}

static void sanitize_filename_piece(char *out, size_t out_sz, const char *in)
{
    if (out_sz == 0) return;

    size_t oi = 0;
    for (size_t ii = 0; in[ii] && oi < (out_sz - 1); ii++) {
        u8 c = static_cast<u8>(in[ii]);
        if (std::isalnum(c)) {
            out[oi++] = static_cast<char>(std::tolower(c));
        }
        else if (c == '-' || c == '_') {
            out[oi++] = static_cast<char>(c);
        }
        else if (oi > 0 && out[oi - 1] != '_') {
            out[oi++] = '_';
        }
    }

    if (oi == 0) out[oi++] = 's';
    if (oi > 1 && out[oi - 1] == '_') oi--;
    out[oi] = 0;
}

static void get_screenshot_base(char *out, size_t out_sz, multi_file_set &ROMs, const char *label)
{
    char raw_name[255];
    raw_name[0] = 0;

    if (ROMs.files.size() > 0) {
        read_file_buf *rfb = &ROMs.files[0];
        std::filesystem::path rpath = rfb->path;
        std::error_code ec;
        if (rfb->path[0] && std::filesystem::is_regular_file(rpath, ec)) {
            snprintf(raw_name, sizeof(raw_name), "%s", rpath.stem().string().c_str());
        }
        else if (rfb->name[0]) {
            std::filesystem::path npath = rfb->name;
            snprintf(raw_name, sizeof(raw_name), "%s", npath.stem().string().c_str());
        }
        else if (rfb->path[0]) {
            snprintf(raw_name, sizeof(raw_name), "%s", rpath.stem().string().c_str());
        }
    }

    if (!raw_name[0])
        snprintf(raw_name, sizeof(raw_name), "%s", label ? label : "emusyne");

    sanitize_filename_piece(out, out_sz, raw_name);
}

// The characters a file system refuses: path separators, Windows' reserved ones, control characters.
// Windows drops a trailing dot or space.
static std::string screenshot_folder_piece(std::string_view in)
{
    std::string out;
    for (const char c : in) {
        const u8 u = static_cast<u8>(c);
        if (u < 0x20 || u == 0x7f || std::strchr("<>:\"/\\|?*", c)) out += '_';
        else out += c;
    }
    size_t first = 0;
    while (first < out.size() && out[first] == ' ') ++first;
    out.erase(0, first);
    if (out.size() > 100) {
        size_t cut = 100;
        while (cut && (static_cast<u8>(out[cut]) & 0xc0) == 0x80) --cut;
        out.resize(cut);
    }
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
    return out;
}

static std::filesystem::path game_folder_under(std::filesystem::path dir, std::string_view system, std::string_view game)
{
    for (const std::string_view piece : {system, game}) {
        const std::string name = screenshot_folder_piece(piece);
        if (!name.empty()) dir /= std::filesystem::path(std::u8string(name.begin(), name.end()));
    }
    return dir;
}

// Screenshots sit beside the default saves: a portable profile's beside its settings, an installed one's in
// Documents.
static std::filesystem::path screenshots_root(const AppSettings *settings)
{
    if (settings && settings->profile_mode() == AppSettings::ProfileMode::Portable)
        return std::filesystem::path(settings->portable_ini_path()).parent_path() / "screenshots";
    return std::filesystem::path(AppSettings::default_saves_dir()).parent_path() / "screenshots";
}

static void construct_ss_path(char *out, size_t out_sz, multi_file_set &ROMs, const char *label,
                              std::string_view system, std::string_view game, const AppSettings *settings)
{
    const std::filesystem::path base = screenshots_root(settings);
    std::filesystem::path dir = game_folder_under(base, system, game);

    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        dir = base;
        ec.clear();
        std::filesystem::create_directories(dir, ec);
    }

    char base_name[128];
    get_screenshot_base(base_name, sizeof(base_name), ROMs, label);

    // Windows: a folder name the narrow path conversion cannot represent throws.
    for (i32 attempt = 0; attempt < 2; ++attempt) {
        try {
            for (u32 i = 0; i < 100000; i++) {
                char filename[256];
                snprintf(filename, sizeof(filename), "%s_%04u.png", base_name, i);
                std::filesystem::path p = dir / filename;
                if (!std::filesystem::exists(p, ec)) {
                    snprintf(out, out_sz, "%s", p.string().c_str());
                    return;
                }
            }
            std::filesystem::path p = dir / (std::string(base_name) + "_99999.png");
            snprintf(out, out_sz, "%s", p.string().c_str());
            return;
        } catch (const std::exception &) {
            dir = base;
        }
    }
    snprintf(out, out_sz, "%s", (base / (std::string(base_name) + "_0000.png")).string().c_str());
}

static u32 ss_float_to_u32(f32 v)
{
    if (v < 1.0f) return 1;
    return static_cast<u32>(std::lround(v));
}

static u32 ss_clamp_src_pos(f32 uv, u32 size)
{
    if (uv <= 0.0f) return 0;
    u32 pos = static_cast<u32>(std::lround(uv * static_cast<f32>(size)));
    if (pos > size) pos = size;
    return pos;
}

static void ss_scale_rgba(u32 *dst, u32 dst_w, u32 dst_h, u32 *src, u32 src_stride, u32 src_x, u32 src_y, u32 src_w, u32 src_h)
{
    for (u32 y = 0; y < dst_h; y++) {
        u32 sy = src_y + static_cast<u32>(((static_cast<u64>(y) * src_h) + (dst_h >> 1)) / dst_h);
        if (sy >= (src_y + src_h)) sy = src_y + src_h - 1;
        u32 *dst_line = dst + (y * dst_w);
        u32 *src_line = src + (sy * src_stride);

        for (u32 x = 0; x < dst_w; x++) {
            u32 sx = src_x + static_cast<u32>(((static_cast<u64>(x) * src_w) + (dst_w >> 1)) / dst_w);
            if (sx >= (src_x + src_w)) sx = src_x + src_w - 1;
            dst_line[x] = src_line[sx];
        }
    }
}

void full_system::take_screenshot(void *where, u32 buf_width, u32 buf_height, bool whole_picture)
{
    if (!where || !output.display) return;

    auto &view = should_hide_overscan() ? output.without_overscan : output.with_overscan;

    u32 src_x0 = whole_picture ? 0 : ss_clamp_src_pos(view.uv0.x, buf_width);
    u32 src_y0 = whole_picture ? 0 : ss_clamp_src_pos(view.uv0.y, buf_height);
    u32 src_x1 = whole_picture ? buf_width : ss_clamp_src_pos(view.uv1.x, buf_width);
    u32 src_y1 = whole_picture ? buf_height : ss_clamp_src_pos(view.uv1.y, buf_height);
    if (src_x1 <= src_x0 || src_y1 <= src_y0) return;

    u32 src_w = src_x1 - src_x0;
    u32 src_h = src_y1 - src_y0;
    u32 dst_w1 = ss_float_to_u32(view.x_size);
    u32 dst_h1 = ss_float_to_u32(view.y_size);

    char mpath[500];
    construct_ss_path(mpath, sizeof(mpath), ROMs, sys ? sys->label : "emusyne",
                      sys ? AppSettings::sys_to_label(sys->kind) : "", screenshot_game(), app_settings);

    // Dual-screen: stack both screens vertically (top screen above bottom screen)
    if (has_second_display() && output2.backbuffer_backer) {
        auto &view2 = output2.with_overscan;
        u32 bw2 = output2.backbuffer_texture.width;
        u32 bh2 = output2.backbuffer_texture.height;
        u32 s2_x0 = ss_clamp_src_pos(view2.uv0.x, bw2);
        u32 s2_y0 = ss_clamp_src_pos(view2.uv0.y, bh2);
        u32 s2_x1 = ss_clamp_src_pos(view2.uv1.x, bw2);
        u32 s2_y1 = ss_clamp_src_pos(view2.uv1.y, bh2);
        if (s2_x1 <= s2_x0 || s2_y1 <= s2_y0) goto single_screen;
        u32 s2_w = s2_x1 - s2_x0;
        u32 s2_h = s2_y1 - s2_y0;
        u32 dst_w2 = ss_float_to_u32(view2.x_size);
        u32 dst_h2 = ss_float_to_u32(view2.y_size);

        u32 combined_w = std::max(dst_w1, dst_w2);
        u32 combined_h = dst_h1 + dst_h2;
        u32 *png_buf = static_cast<u32 *>(calloc(combined_w * combined_h, 4));
        if (!png_buf) {
            printf("\nCould not allocate screenshot buffer");
            return;
        }
        // Top screen (centred if narrower than combined_w)
        u32 off1 = (combined_w - dst_w1) / 2;
        u32 *top_dst = png_buf + off1;
        u32 *tmp1 = static_cast<u32 *>(malloc(dst_w1 * dst_h1 * 4));
        if (tmp1) {
            ss_scale_rgba(tmp1, dst_w1, dst_h1, static_cast<u32 *>(where), buf_width, src_x0, src_y0, src_w, src_h);
            for (u32 y = 0; y < dst_h1; y++)
                memcpy(top_dst + y * combined_w, tmp1 + y * dst_w1, dst_w1 * 4);
            free(tmp1);
        }
        // Bottom screen (centred)
        u32 off2 = (combined_w - dst_w2) / 2;
        u32 *bot_dst = png_buf + dst_h1 * combined_w + off2;
        u32 *tmp2 = static_cast<u32 *>(malloc(dst_w2 * dst_h2 * 4));
        if (tmp2) {
            ss_scale_rgba(tmp2, dst_w2, dst_h2, static_cast<u32 *>(output2.backbuffer_backer), bw2, s2_x0, s2_y0, s2_w, s2_h);
            for (u32 y = 0; y < dst_h2; y++)
                memcpy(bot_dst + y * combined_w, tmp2 + y * dst_w2, dst_w2 * 4);
            free(tmp2);
        }

        i32 ok = stbi_write_png(mpath, static_cast<i32>(combined_w), static_cast<i32>(combined_h), 4, png_buf, static_cast<i32>(combined_w * 4));
        free(png_buf);
        if (ok) {
            printf("\nWrote screenshot: %s", mpath);
            const char *fname = strrchr(mpath, '/');
            fname = fname ? fname + 1 : mpath;
            snprintf(status_msg, sizeof(status_msg), "Saved %s", fname);
            status_msg_time = ImGui::GetTime();
        } else {
            printf("\nCould not write screenshot: %s", mpath);
            snprintf(status_msg, sizeof(status_msg), "Screenshot failed");
            status_msg_time = ImGui::GetTime();
        }
        return;
    }

single_screen:
    u32 *png_buf = static_cast<u32 *>(malloc(dst_w1 * dst_h1 * 4));
    if (!png_buf) {
        printf("\nCould not allocate screenshot buffer");
        return;
    }

    ss_scale_rgba(png_buf, dst_w1, dst_h1, static_cast<u32 *>(where), buf_width, src_x0, src_y0, src_w, src_h);

    i32 ok = stbi_write_png(mpath, static_cast<i32>(dst_w1), static_cast<i32>(dst_h1), 4, png_buf, static_cast<i32>(dst_w1 * 4));
    free(png_buf);

    if (ok) {
        printf("\nWrote screenshot: %s", mpath);
        const char *fname = strrchr(mpath, '/');
        fname = fname ? fname + 1 : mpath;
        snprintf(status_msg, sizeof(status_msg), "Saved %s", fname);
        status_msg_time = ImGui::GetTime();
    } else {
        printf("\nCould not write screenshot: %s", mpath);
        snprintf(status_msg, sizeof(status_msg), "Screenshot failed");
        status_msg_time = ImGui::GetTime();
    }
}

void full_system::present()
{
    if (!sys) return;
    sync_display_configuration();
    framevars fv = {};
    sys->get_framevars(fv);
    u32 outcols = output.display->pixelometry.cols.visible;
    u32 outrows = output.display->pixelometry.rows.visible;
    bool updated_uv = false;

    auto partial_present_supported = [](jsm::systems kind) -> bool {
        switch (kind) {
            case jsm::systems::PS1:
            case jsm::systems::PS1_PAL:
            case jsm::systems::DREAMCAST:
                return false;
            default:
                return true;
        }
    };

    jsm_present_context pctx = {};
    const jsm_present_context *pctx_ptr = nullptr;

    if (sys->kind == jsm::systems::APPLEIIe) {
        pctx.apple2_color_mode = 0;
        pctx.apple2_respect_burst = true;
        for (auto &pw : present_widgets) {
            if (strcmp(pw.ini_key, "color_mode") == 0)
                pctx.apple2_color_mode = pw.widget.radiogroup.value;
            else if (strcmp(pw.ini_key, "respect_burst") == 0)
                pctx.apple2_respect_burst = (pw.widget.checkbox.value != 0);
        }
        pctx_ptr = &pctx;
    }

    if (run_state == FSS_pause && partial_present_supported(sys->kind)) {
        JSM_DISPLAY *d = output.display;
        auto &p = d->pixelometry;
        i64 split_y = static_cast<i64>(fv.scanline) - static_cast<i64>(p.offset.y);
        const i64 scanline_limit = static_cast<i64>(p.rows.visible) +
                                   static_cast<i64>(p.offset.y) +
                                   static_cast<i64>(p.rows.top_vblank) +
                                   static_cast<i64>(p.rows.bottom_vblank) +
                                   1024;
        if (static_cast<i64>(fv.scanline) > scanline_limit)
            split_y = 0;
        if (split_y < 0) split_y = 0;
        if (split_y > static_cast<i64>(p.rows.visible)) split_y = p.rows.visible;

        i64 split_x = static_cast<i64>(fv.x) - static_cast<i64>(p.offset.x);
        pctx.partial = true;
        pctx.complete_buffer = (d->active_draw_buffer ^ 1) & 1;
        pctx.draw_buffer = d->active_draw_buffer & 1;
        pctx.split_y = static_cast<u32>(split_y);
        if (fv.x >= 0) {
            if (split_x < 0) split_x = 0;
            if (split_x > static_cast<i64>(p.cols.visible)) split_x = p.cols.visible;
            pctx.split_x = static_cast<i32>(split_x);
        }
        pctx_ptr = &pctx;
    }

    if (output.blank_until_next_frame) {
        if (fv.master_frame == output.blank_frame) {
            clear_output_screen();
            if (screenshot) {
                take_screenshot(output.backbuffer_backer,
                                output.backbuffer_texture.width,
                                output.backbuffer_texture.height);
                screenshot = false;
            }
            return;
        }
        output.blank_until_next_frame = false;
    }

    if (host_display && (sys->kind == jsm::systems::XBOX || sys->kind == jsm::systems::DREAMCAST) && !screenshot) {
        const u32 cols = output.display->cur_output_width, rows = output.display->cur_output_height;
        if (cols && rows && (cols != output.layout_width || rows != output.layout_height)) update_display_layout(cols, rows);
        present2();
        return;
    }
    jsm_present(sys, sys->kind, io.display.get(), output.backbuffer_backer, 0, 0, output.backbuffer_texture.width, output.backbuffer_texture.height, nullptr, outcols, outrows, updated_uv, pctx_ptr);
    if (updated_uv && outcols > 0 && outrows > 0 &&
        (outcols != output.layout_width || outrows != output.layout_height))
        update_display_layout(outcols, outrows);

    if (screenshot) {
        take_screenshot(output.backbuffer_backer, output.backbuffer_texture.width, output.backbuffer_texture.height);
        screenshot = false;
    }
    u32 up_w = outcols ? outcols : output.backbuffer_texture.width;
    u32 up_h = outrows ? outrows : output.backbuffer_texture.height;
    output.backbuffer_texture.upload_region(output.backbuffer_backer, output.backbuffer_texture.width, up_w, up_h);
    present2();
}

void full_system::pre_events_view_present()
{
    if (events.view) {
        if (!events.texture.is_good) {
            u32 szpo2 = get_closest_pow2(MAX(events.view->display[0].width, events.view->display[0].height));
            TS(events.texture, "Events View texture", szpo2, szpo2);
            events.texture.uv0 = ImVec2(0, 0);
            events.texture.uv1 = ImVec2(
                    static_cast<f32>(static_cast<f64>(events.view->display[0].width) / static_cast<f64>(events.texture.width)),
                    static_cast<f32>(static_cast<f64>(events.view->display[0].height) / static_cast<f64>(events.texture.height)));
            events.texture.sz_for_display = ImVec2(static_cast<f32>(events.view->display[0].width),
                                                   static_cast<f32>(events.view->display[0].height));
            events.view->display[0].buf = static_cast<u32 *>(malloc(szpo2 * szpo2 * 4));
            events.view->display[1].buf = static_cast<u32 *>(malloc(szpo2 * szpo2 * 4));
            // Setup UVs based off it
        }
    }
}



void full_system::events_view_present()
{
    if (events.view) {
        pre_events_view_present();
        assert(events.view->index_in_use < 2);
        events_view::DVDP *evd = &events.view->display[events.view->index_in_use];

        framevars fv = {};
        sys->get_framevars(fv);
        JSM_DISPLAY *d = &(io.display.get()).display;
        memset(evd->buf, 0, events.texture.width * events.texture.height * 4);
        u32 out_rows, out_cols;
        bool updated_rowcols = false;
        jsm_present(sys, sys->kind, io.display.get(), evd->buf, d->pixelometry.offset.x, d->pixelometry.offset.y, events.texture.width, events.texture.height, events.view, out_cols, out_rows, updated_rowcols);
        events.view->render(evd->buf, events.texture.width, events.texture.height);

        events.texture.upload_data(evd->buf, events.texture.width * events.texture.height * 4, events.texture.width, events.texture.height);
    }

}

static void draw_box(u32 *ptr, u32 x0, u32 y0, u32 x1, u32 y1, u32 out_width, u32 out_height, u32 color)
{
    u32 stride = out_width;
    u32 *left_ptr = ptr + (y0 * out_width) + x0;
    u32 *right_ptr = ptr + (y0 * out_width) + x1;
    for (u32 y = y0; y < y1; y++) {
        *left_ptr = color;
        *right_ptr = color;
        left_ptr += stride;
        right_ptr += stride;
    }

    u32 *top_ptr = ptr + (y0 * out_width) + x0;
    u32 *bottom_ptr = ptr + (y1 * out_width) + x0;
    for (u32 x = x0; x < x1; x++) {
        *top_ptr = color;
        *bottom_ptr = color;
        top_ptr++;
        bottom_ptr++;
    }
}

bool full_system::draw_waveform2(W2FORM &wf) {
    bool over_max = false;

    u32 numrenders;
    struct RENDERS {
        u32 yoffset{};
        u32 xsize{};
        f32 ysize{};
        bool is_unsigned{};
        u32 bufstride{};
        u32 bufstart{};
    } renders[2]{};
    renders[0].bufstart = 0;

    if (wf.wf->stereo) {
        numrenders = 2;
        renders[0].is_unsigned = renders[1].is_unsigned = wf.wf->is_unsigned;
        renders[0].xsize = renders[1].xsize = wf.len;
        renders[1].bufstart = 1;
        renders[0].bufstride = renders[1].bufstride = 2;
        renders[0].yoffset = 0;
        renders[1].yoffset = wf.height >> 1;
        renders[0].ysize = renders[1].ysize = static_cast<f32>(wf.height >> 1);
    }
    else {
        numrenders = 1;
        renders[0].bufstride = 1;
        renders[0].is_unsigned = wf.wf->is_unsigned;
        renders[0].xsize = wf.len;
        renders[0].yoffset = 0;
        renders[0].ysize = static_cast<f32>(wf.height);
    }
    u32 xoffset = 0;
    u32 *outbuf = reinterpret_cast<u32 *>(&wf.drawbuf[0]);
    for (u32 rn = 0; rn < numrenders; rn++) {
        auto &r = renders[rn];
        auto *smp_ptr = static_cast<f32 *>(wf.wf->buf[wf.wf->rendering_buf].ptr);
        u32 offset = r.bufstart; ;
        f32 last_y_val = r.is_unsigned ? 0 : r.ysize / 2.0f;
        for (u32 x = 0; x < r.xsize; x++) {
            u32 xpos = x + xoffset;
            f32 smp = smp_ptr[offset];
            offset += r.bufstride;
            f32 y_val;
            if (r.is_unsigned) {
                if (smp < 0.0f) {
                    over_max = true;
                    smp = 0.0f;
                }
                if (smp > 1.0f) {
                    over_max = true;
                    smp = 1.0f;
                }
                y_val = smp;
            }
            else {
                if (smp < -1.0f) {
                    over_max = true;
                    smp = -1.0f;
                }
                if (smp > 1.0f) {
                    over_max = true;
                    smp = 1.0f;
                }
                y_val = (smp + 1.0f) / 2.0f;
            }
            y_val = 1.0f - y_val;
            y_val *= r.ysize;
            u32 y1, y2;
            if (last_y_val < y_val) {
                y1 = floor(last_y_val);
                y2 = ceil(y_val);
            }
            else {
                y1 = floor(y_val);
                y2 = ceil(last_y_val);
            }
            last_y_val = y_val;
            u32 yaddr = (wf.szpo2 * (y1 + r.yoffset)) + xpos;
            if (y1 == y2) {
                outbuf[yaddr] = 0xFFFFFFFF;
            }
            else {
                for (u32 y = y1; y < y2; y++) {
                    outbuf[yaddr] = 0xFFFFFFFF;
                    yaddr += wf.szpo2;
                }
            }
        }

    }

    return over_max;
}

void full_system::waveform2_wf_present(W2FORM &wf) {
    if (!wf.tex.is_good) {
        u32 szpo2 = wf.szpo2; ;
        TS(wf.tex, wf.wf->name, szpo2, szpo2);
        assert(wf.tex.is_good);
        wf.tex.uv0 = ImVec2(0, 0);
        f32 x_ratio = static_cast<f32>(wf.len) / static_cast<f32>(szpo2);
        f32 y_ratio = static_cast<f32>(wf.height) / static_cast<f32>(szpo2);
        wf.tex.uv1 = ImVec2(x_ratio, y_ratio);
        wf.drawbuf.resize(szpo2 * szpo2 * 4);
    }
    memset(wf.drawbuf.data(), 0, wf.szpo2 * wf.szpo2 * 4);

    u32 *ptr = reinterpret_cast<u32 *>(wf.drawbuf.data());

    // Draw box around
    bool overmax;
    overmax = draw_waveform2(wf);

    draw_box(ptr, 0, 0, wf.len - 1, wf.height - 1, wf.szpo2, wf.szpo2, overmax ? 0xFF0000FF : 0xFFFFFFFF);

    // Upload texture
    wf.tex.upload_data(wf.drawbuf.data(), wf.szpo2 * wf.szpo2 * 4, wf.szpo2, wf.szpo2);

    //wf.tex.uv1 = ImVec2(wf.height, 0.5f);
    wf.tex.sz_for_display = ImVec2(wf.len, wf.height);
}

void full_system::waveform_view_present(WVIEW &wv)
{
    for (auto &wf : wv.waveforms) {
            u32 szpo2 = 1024;
        if (!wf.tex.is_good) {
            TS(wf.tex, wf.wf->name, szpo2, szpo2);
            assert(wf.tex.is_good);
            wf.tex.uv0 = ImVec2(0, 0);
            wf.drawbuf.resize(szpo2 * szpo2 * 4);
        }

        memset(wf.drawbuf.data(), 0, szpo2 * szpo2 * 4);

        // Draw box around
        f32 hrange = wf.height / 2.0f;
        u32 *ptr = reinterpret_cast<u32 *>(wf.drawbuf.data());
        draw_box(ptr, 0, 0, wf.wf->samples_requested - 1, wf.height - 1, szpo2, szpo2, 0xFF808080);
        i32 last_y = 0;
        if (wf.wf->samples_rendered > 0) {
            f32 *b = static_cast<f32 *>(wf.wf->buf.ptr);
            for (u32 x = 0; x < wf.wf->samples_rendered; x++) {
                f32 smp = *b;
                if (smp < -1.0f) smp = -1.0f;
                if (smp > 1.0f) smp = 1.0f;
                f32 fy = (hrange * smp) * -1.0f;
                i32 iy = static_cast<i32>(floor(fy)) + static_cast<i32>(hrange);
                if (x != 0) {
                    u32 starty = iy < last_y ? iy : last_y;
                    u32 endy = iy > last_y ? iy : last_y;
                    for (u32 sy = starty; sy <= endy; sy++) {
                        ptr[(sy * szpo2) + x] = 0xFFFFFFFF;
                    }
                }
                ptr[(iy * szpo2) + x] = 0xFFFFFFFF;
                last_y = iy;
                b++;
            }
        }
        wf.tex.upload_data(wf.drawbuf.data(), szpo2 * szpo2 * 4, szpo2, szpo2);
        wf.tex.uv1 = ImVec2(static_cast<f32>(wf.wf->samples_rendered) / static_cast<f32>(szpo2), static_cast<f32>(wf.height) / static_cast<f32>(szpo2));
        wf.tex.sz_for_display = ImVec2(wf.wf->samples_rendered, wf.height);
    }
}

void full_system::image_view_present(debugger_view &dview, my_texture &tex)
{
    image_view *iview = &dview.image;
    if (!tex.is_good) {
        u32 szpo2 = get_closest_pow2(MAX(iview->height, iview->width));
        TS(tex, iview->label, szpo2, szpo2);
        assert(tex.is_good);
        tex.uv0 = ImVec2(0, 0);
        tex.uv1 = ImVec2(static_cast<f32>(static_cast<f64>(iview->width) / static_cast<f64>(szpo2)),
                                    static_cast<f32>(static_cast<f64>(iview->height) / static_cast<f64>(szpo2)));

        tex.sz_for_display = ImVec2(static_cast<f32>(iview->width), static_cast<f32>(iview->height));
        iview->img_buf[0].allocate(szpo2 * szpo2 * 4);
        iview->img_buf[1].allocate(szpo2 * szpo2 * 4);
        memset(iview->img_buf[0].ptr, 0, szpo2 * szpo2 * 4);
        memset(iview->img_buf[1].ptr, 0, szpo2 * szpo2 * 4);
    }

    iview->update_func.func(&dbgr, &dview, iview->update_func.ptr, tex.width);
    void *buf = iview->img_buf[iview->draw_which_buf].ptr;
    assert(buf);

    tex.upload_data(buf, tex.width * tex.height * 4, tex.width, tex.height);
}

ImVec2 full_system::output_size() const
{
    auto &v = should_hide_overscan() ? output.without_overscan : output.with_overscan;
    return {v.x_size, v.y_size};
}

ImVec2 full_system::output_uv0() const
{
    auto &v = should_hide_overscan() ? output.without_overscan.uv0 : output.with_overscan.uv0;
    return v;
}

ImVec2 full_system::output_uv1() const
{
    auto &v = should_hide_overscan() ? output.without_overscan.uv1 : output.with_overscan.uv1;
    return v;
}

std::string full_system::screenshot_game()
{
    if (sys && sys->kind == jsm::systems::XBOX) {
        display_name();
        if (!display_title.empty()) return display_title;
        if (const std::string disc = xbox_disc(); !disc.empty()) return std::filesystem::path(disc).stem().string();
    }
    if (!ROMs.files.empty() && ROMs.files[0].name[0]) return std::filesystem::path(ROMs.files[0].name).stem().string();
    if (!launch_path.empty()) return std::filesystem::path(launch_path).stem().string();
    return machine_bundle_name;
}

std::filesystem::path full_system::game_folder(const std::filesystem::path &root)
{
    return game_folder_under(root, sys ? AppSettings::sys_to_label(sys->kind) : "", screenshot_game());
}

std::filesystem::path full_system::screenshot_folder()
{
    return game_folder(screenshots_root(app_settings));
}

std::string full_system::numbered_dump_base(const std::string &root, std::initializer_list<const char *> extensions)
{
    std::filesystem::path dir = game_folder(root);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        dir = root;
        ec.clear();
        std::filesystem::create_directories(dir, ec);
    }
    char base_name[128];
    get_screenshot_base(base_name, sizeof(base_name), ROMs, sys ? sys->label : "emusyne");
    for (i32 attempt = 0; attempt < 2; ++attempt) {
        try {
            for (u32 i = 0; i < 100000; i++) {
                char filename[160];
                snprintf(filename, sizeof(filename), "%s_%04u", base_name, i);
                const std::filesystem::path candidate = dir / filename;
                bool taken = false;
                for (const char *extension : extensions)
                    taken = taken || std::filesystem::exists(std::filesystem::path(candidate).concat(extension), ec);
                if (!taken) return candidate.string();
            }
            return (dir / (std::string(base_name) + "_99999")).string();
        } catch (const std::exception &) {
            dir = root;
        }
    }
    return (std::filesystem::path(root) / (std::string(base_name) + "_0000")).string();
}

bool full_system::can_hide_overscan() const
{
    const core_mode_description *mode = sys ? get_hardware_catalog().find_core_mode(sys->kind) : nullptr;
    return output.display && mode && mode->overscan;
}

bool full_system::should_hide_overscan() const
{
    return output.hide_overscan && can_hide_overscan();
}

void full_system::setup_present_widgets(AppSettings &settings, const char *core_key)
{
    present_widgets.clear();
    if (!sys || !core_key || !core_key[0]) return;

    if (sys->kind == jsm::systems::APPLEIIe) {
        {
            i32 color_mode = settings.get_core_option(core_key, "color_mode", 0);
            std::vector<debugger_widget> tmp;
            debugger_widget &rg = debugger_widgets_add_radiogroup(tmp, "Color Mode", true, static_cast<u32>(color_mode), false);
            debugger_widgets_add_checkbox(rg.radiogroup.buttons, "Monochrome", true, false, false);
            debugger_widgets_add_checkbox(rg.radiogroup.buttons, "Green Phosphor", true, false, true);
            debugger_widgets_add_checkbox(rg.radiogroup.buttons, "Color NTSC", true, false, true);
            rg.radiogroup.buttons[0].checkbox.value = 0;
            rg.radiogroup.buttons[1].checkbox.value = 1;
            rg.radiogroup.buttons[2].checkbox.value = 2;
            present_widget pw;
            snprintf(pw.ini_key, sizeof(pw.ini_key), "color_mode");
            pw.widget = std::move(tmp[0]);
            present_widgets.push_back(std::move(pw));
        }
        {
            bool respect_burst = (settings.get_core_option(core_key, "respect_burst", 1) != 0);
            std::vector<debugger_widget> tmp;
            debugger_widgets_add_checkbox(tmp, "Respect color burst suppression", true, respect_burst, false);
            present_widget pw;
            snprintf(pw.ini_key, sizeof(pw.ini_key), "respect_burst");
            pw.widget = std::move(tmp[0]);
            present_widgets.push_back(std::move(pw));
        }
    }

    if (sys->kind == jsm::systems::DREAMCAST) {
        const bool perceptual_color =
            settings.get_core_option(core_key, "perceptual_color", 0) != 0;
        std::vector<debugger_widget> tmp;
        debugger_widgets_add_checkbox(tmp, "Dreamcast perceptual color adjustment (^0.74)",
                                      true, perceptual_color, false);
        present_widget pw;
        snprintf(pw.ini_key, sizeof(pw.ini_key), "perceptual_color");
        pw.widget = std::move(tmp[0]);
        present_widgets.push_back(std::move(pw));
    }
}

void full_system::debugger_pre_frame_waveforms(waveform_view &wv)
{

}

void full_system::debugger_pre_frame() {
    for (auto &wview : waveform_views) {
        for (auto &dwe : wview.waveforms) {
            debug_waveform *dw = dwe.wf;
            switch (dw->kind) {
                case dwk_none:
                    assert(1 == 2);
                    break;
                case dwk_main:
                    dw->samples_requested = 400;
                    break;
                case dwk_channel:
                    dw->samples_requested = 200;
                    break;
                default:
                    NOGOHERE;
            }
        }
    }
}

void full_system::discard_audio_buffers()
{
    audio.discard_emulated_buffers();
}

void full_system::begin_fastforward()
{
    // Nothing needed — the ring overflows naturally and frames are dropped
    // silently (see audiowrap::commit_emu_buffer). end_fastforward() clears
    // any stale FF audio when returning to normal speed.
}

void full_system::end_fastforward()
{
    audio.discard_all_but_latest_buffers();
}

void full_system::reset_fps_meter()
{
    actual_fps = 0.0;
    actual_guest_mhz = 0.0;
    guest_mhz_available = false;
    fps_meter = {};
}

void full_system::update_fps_meter(f64 now)
{
    if (!sys) {
        reset_fps_meter();
        return;
    }

    framevars fv = {};
    sys->get_framevars(fv);
    guest_cycles = fv.cpu_cycle;
    guest_idle_cycles = fv.cpu_idle_cycle;
    guest_fence_cycles = fv.cpu_fence_cycle;
    guest_board_cycles = fv.master_cycle;

    if (!fps_meter.initialized) {
        fps_meter.frame = fv.master_frame;
        fps_meter.time = now;
        fps_meter.history_head = 0;
        fps_meter.history_count = 1;
        fps_meter.history_frames[0] = fv.master_frame;
        fps_meter.history_cpu_cycles[0] = fv.cpu_cycle;
        fps_meter.history_idle_cycles[0] = fv.cpu_idle_cycle;
        fps_meter.history_times[0] = now;
        fps_meter.initialized = true;
        guest_mhz_available = fv.cpu_cycle_valid;
        actual_fps = 0.0;
        actual_guest_mhz = 0.0;
        return;
    }

    const u64 previous_cpu_cycle =
        fps_meter.history_cpu_cycles[fps_meter.history_head];
    if (fv.master_frame < fps_meter.frame || now < fps_meter.time ||
        (fv.cpu_cycle_valid && guest_mhz_available &&
         fv.cpu_cycle < previous_cpu_cycle)) {
        fps_meter = {};
        fps_meter.frame = fv.master_frame;
        fps_meter.time = now;
        fps_meter.history_count = 1;
        fps_meter.history_frames[0] = fv.master_frame;
        fps_meter.history_cpu_cycles[0] = fv.cpu_cycle;
        fps_meter.history_idle_cycles[0] = fv.cpu_idle_cycle;
        fps_meter.history_times[0] = now;
        fps_meter.initialized = true;
        guest_mhz_available = fv.cpu_cycle_valid;
        actual_fps = 0.0;
        actual_guest_mhz = 0.0;
        return;
    }

    fps_meter.frame = fv.master_frame;
    fps_meter.time = now;

    constexpr u32 history_len = sizeof(fps_meter.history_frames) / sizeof(fps_meter.history_frames[0]);
    fps_meter.history_head = (fps_meter.history_head + 1) % history_len;
    fps_meter.history_frames[fps_meter.history_head] = fv.master_frame;
    fps_meter.history_cpu_cycles[fps_meter.history_head] = fv.cpu_cycle;
    fps_meter.history_idle_cycles[fps_meter.history_head] = fv.cpu_idle_cycle;
    fps_meter.history_times[fps_meter.history_head] = now;
    if (fps_meter.history_count < history_len)
        fps_meter.history_count++;

    guest_mhz_available = fv.cpu_cycle_valid;
    if (guest_mhz_available) {
        constexpr f64 speed_window = 0.25;
        u32 speed_oldest = fps_meter.history_head;
        for (u32 i = 1; i < fps_meter.history_count; i++) {
            const u32 idx = (fps_meter.history_head + history_len - i) % history_len;
            speed_oldest = idx;
            if ((now - fps_meter.history_times[idx]) >= speed_window)
                break;
        }
        const f64 speed_elapsed = now - fps_meter.history_times[speed_oldest];
        if (speed_elapsed >= speed_window &&
            fv.cpu_cycle >= fps_meter.history_cpu_cycles[speed_oldest]) {
            const u64 cycles = fv.cpu_cycle - fps_meter.history_cpu_cycles[speed_oldest];
            actual_guest_mhz = static_cast<f64>(cycles) / speed_elapsed / 1e6;
            const u64 idle = fv.cpu_idle_cycle - fps_meter.history_idle_cycles[speed_oldest];
            actual_guest_busy = fv.cpu_idle_cycle && cycles
                ? 100.0 * static_cast<f64>(cycles - std::min(idle, cycles)) / cycles : -1.0;
        }
    } else {
        actual_guest_mhz = 0.0;
    }

    constexpr f64 window = 2.5;
    u32 oldest = fps_meter.history_head;
    for (u32 i = 1; i < fps_meter.history_count; i++) {
        u32 idx = (fps_meter.history_head + history_len - i) % history_len;
        oldest = idx;
        if ((now - fps_meter.history_times[idx]) > window)
            break;
    }

    f64 elapsed = now - fps_meter.history_times[oldest];
    if (elapsed < 0.5)
        return;

    u64 frames = fv.master_frame - fps_meter.history_frames[oldest];
    actual_fps = static_cast<f64>(frames) / elapsed;
}

void full_system::check_new_frame() {
    framevars fv;
    sys->get_framevars(fv);
    if (fv.master_frame != int_time.frames) {
        debugger_pre_frame();
        sync_display_configuration();
    }

    sync_persistent_storage();
    int_time.scanlines = fv.scanline;
    int_time.cycles = fv.master_cycle;
    int_time.frames = fv.master_frame;
}

void full_system::advance_time(u32 cycles, u32 scanlines, u32 frames)
{
    check_new_frame();
    if (sys) {
        if (dbg.do_break) return;
        if (cycles > 0) {
            sys->step_master(cycles);
            check_new_frame();
            if (dbg.do_break) return;
        }
        if (scanlines) {
            for (u32 i = 0; i < scanlines; i++) {
                sys->finish_scanline();
                check_new_frame();
                if (dbg.do_break) return;
            }
        }
        if (frames > 0) {
            for (u32 i = 0; i < frames; i++) {
                sys->finish_frame();
                check_new_frame();
                if (dbg.do_break) return;
            }
        }
    }
    else {
        printf("\nCannot advance with no system.");
    }
}


void full_system::do_frame() {
    if (sys) {
        framevars fv = {};
        if (!dbg.do_break) {
            debugger_pre_frame();
            sys->finish_frame();
        }
        sys->get_framevars(fv);
        sync_display_configuration();
        //dbg_flush();
        sync_persistent_storage();
        //TODO: here
    }
    else {
        printf("\nCannot do frame with no system.");
    }
}

void full_system::setup_tracing()
{
    //::dbg.traces.r3000.instruction = 1;
    //::dbg.traces.better_irq_multiplexer = 1;
    //dbg.traces.ps1.sio0.irq = 1;
    //dbg.traces.ps1.sio0.rw = 1;
    //dbg.traces.ps1.sio0.ack = 1;
    //dbg.traces.ps1.pad = 1;
    //dbg_enable_trace();
}
