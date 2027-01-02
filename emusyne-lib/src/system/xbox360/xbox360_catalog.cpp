#include "helpers/catalog_hid_common.h"
#include "xbox360_bus.h"
#include "xbox360_catalog.h"
namespace {
// A controller plugs into one of the console's USB connectors. Drives and storage do not attach yet.
CT_ATTACHMENT_CONTRACT(usb_contract, "xbox360.usb_port", "Xbox 360 USB port");
CT_ENDPOINTS(controller_endpoints, CT_ENDPOINT("usb", "xbox360.usb_port", XBOX360::USB::DEVICE::bind_controller_endpoint));
CT_CONTROLS(controller_controls,
    CT_CONT_DPAD, CT_FACE_DIAMOND(Y, B, A, X),
    CT_START_ONLY, CT_CONT_SELECT("back", "Back"),
    CT_CONTROL("guide", "Guide", "controller.fire1"),
    CT_CONTROL("left_bumper", "Left bumper", "controller.shoulder_left"),
    CT_CONTROL("right_bumper", "Right bumper", "controller.shoulder_right"),
    CT_CONTROL("left_stick", "Left stick", "controller.stick_left_click"),
    CT_CONTROL("right_stick", "Right stick", "controller.stick_right_click"),
    {.id = {"left_stick_x"}, .label = "Left stick X", .kind = HCK_analog_axis, .semantic_id = {"controller.stick_x"}},
    {.id = {"left_stick_y"}, .label = "Left stick Y", .kind = HCK_analog_axis, .semantic_id = {"controller.stick_y"}},
    {.id = {"right_stick_x"}, .label = "Right stick X", .kind = HCK_analog_axis, .semantic_id = {"controller.right_stick_x"}},
    {.id = {"right_stick_y"}, .label = "Right stick Y", .kind = HCK_analog_axis, .semantic_id = {"controller.right_stick_y"}},
    {.id = {"left_trigger"}, .label = "Left trigger", .kind = HCK_analog_axis, .semantic_id = {"controller.shoulder_left2"}},
    {.id = {"right_trigger"}, .label = "Right trigger", .kind = HCK_analog_axis, .semantic_id = {"controller.shoulder_right2"}});
// The controller's face: triggers and bumpers on top, the left stick above the d-pad, BACK, the
// Guide button and START across the middle, the face buttons top right, the right stick below them.
CT_LAYOUT_DESCRIPTION(controller_layout, "Xbox 360 Controller", 13, 7.4f,
    CT_LAYOUT_SIZED("left_trigger", "LT", 0, 0, 2.6f, .7f),
    CT_LAYOUT_SIZED("right_trigger", "RT", 10.4f, 0, 2.6f, .7f),
    CT_LAYOUT_SIZED("left_bumper", "LB", 0, .8f, 2.6f, .6f),
    CT_LAYOUT_SIZED("right_bumper", "RB", 10.4f, .8f, 2.6f, .6f),
    CT_LAYOUT_SIZED("left_stick_x", "", .2f, 1.6f, 2.6f, 2.6f),
    CT_LAYOUT_SIZED("left_stick", "L3", .85f, 4.3f, 1.3f, .7f),
    CT_LAYOUT_SIZED("back", "BACK", 4.2f, 2.0f, 1.4f, .7f),
    CT_LAYOUT_SIZED("guide", "GUIDE", 5.8f, 1.4f, 1.4f, .9f),
    CT_LAYOUT_SIZED("start", "START", 7.4f, 2.0f, 1.4f, .7f),
    CT_LAYOUT("y", "Y", 11, 1.6f), CT_LAYOUT("x", "X", 10, 2.6f),
    CT_LAYOUT("b", "B", 12, 2.6f), CT_LAYOUT("a", "A", 11, 3.6f),
    CT_LAYOUT("up", "Up", 3.5f, 4.2f), CT_LAYOUT("left", "Left", 2.5f, 5.2f),
    CT_LAYOUT("right", "Right", 4.5f, 5.2f), CT_LAYOUT("down", "Down", 3.5f, 6.2f),
    CT_LAYOUT_SIZED("right_stick_x", "", 7.6f, 4.0f, 2.6f, 2.6f),
    CT_LAYOUT_SIZED("right_stick", "R3", 8.25f, 6.65f, 1.3f, .7f));
CT_INTERFACES(controller_interfaces,
    CT_HID_INTERFACE("controls", "Xbox 360 controller", HID_CONTROLLER,
        XBOX360::USB::DEVICE::bind_controller_hid, controller_controls, controller_layout));
CT_DEVICE_TYPE(xbox360_controller, "xbox360.controller", "Xbox 360 Controller (wired)",
    CT_FACTORY(XBOX360::USB::DEVICE::create_controller, XBOX360::USB::DEVICE::release_controller),
    CT_POWER(XBOX360::USB::DEVICE::power_on_controller, XBOX360::USB::DEVICE::power_off_controller),
    CT_ENDPOINT_LIST(controller_endpoints), CT_INTERFACE_LIST(controller_interfaces));
CT_PORTS(ports,
    CT_PORT("usb.front.1", "Front USB port 1", "xbox360.usb_port", XBOX360::USB::bind_controller_port),
    CT_PORT("usb.front.2", "Front USB port 2", "xbox360.usb_port", XBOX360::USB::bind_controller_port),
    CT_PORT("usb.rear", "Rear USB port", "xbox360.usb_port", XBOX360::USB::bind_controller_port));
// The hard disk: a raw image of the drive, from sector 0 (a new one: 120 GB, or the smaller retail drives' 60 and 20).
// The hard drive: a QCOW2 image (as the Xbox's), opened by the frontend and written in place; a new
// one is prepared at its first start (its security sector and FATX volumes: xbox360_hdd.cpp).
CT_EXTENSIONS(hard_disk_extensions, ".qcow2");
CT_BLANK_MEDIA_PROFILES(hard_disk_blank_media,
    CT_SPARSE_BLANK_MEDIA("120g", "120 GB hard drive", ".qcow2", 234441648ull * 512, 512),
    CT_SPARSE_BLANK_MEDIA("60g", "60 GB hard drive", ".qcow2", 117210240ull * 512, 512),
    CT_SPARSE_BLANK_MEDIA("20g", "20 GB hard drive", ".qcow2", 39070080ull * 512, 512));
// A game disc: a full image (a Redump dump) or its game partition alone (an XISO). In its place, a title in a package
// (xbox360_content::TITLE_EXTENSION, xbox360_start_title.cpp): an arcade title, a demo.
CT_EXTENSIONS(dvd_extensions, ".iso", ".xiso", ".xbla", ".xex"); // (.xex: default.xex, of a game's files in a folder)
CT_RESOURCES(resources, CT_FIRMWARE_RESOURCE("firmware", "Xbox 360 firmware"),
    CT_MEDIA_RESOURCE("optical_disc", "DVD image", dvd_extensions),
    CT_FRONTEND_DISK_RESOURCE("hard_disk", "Xbox 360 hard drive", CAP_power_on,
        hard_disk_extensions, hard_disk_blank_media));
CT_INTERFACES(interfaces,
    CT_RESOURCE_INTERFACE("optical_drive", "DVD drive", HID_DISC_DRIVE,
        CT_BIND(XBOX360::core, pios.optical_drive), "optical_disc"),
    CT_RESOURCE_INTERFACE("hard_disk_drive", "Hard drive", HID_DISC_DRIVE,
        CT_BIND(XBOX360::core, pios.hard_disk), "hard_disk"),
    CT_CONTROL_INTERFACE("chassis", "Console controls", HID_CHASSIS,
        CT_BIND(XBOX360::core, pios.chassis), catalog_hid::power_reset_controls),
    CT_INTERFACE("display", "Video output", HID_DISPLAY, CT_BIND(XBOX360::core, pios.display)),
    CT_INTERFACE("audio", "Audio output", HID_AUDIO_CHANNEL, CT_BIND(XBOX360::core, pios.audio)));
DEVICE_WITH_PORTS("xbox360.console", "Xbox 360");
CT_FIRMWARE_FILES(firmware_files,
    // The console's flash, with or without its spare bytes; each console's own, and written to.
    CT_WRITABLE_FIRMWARE_FILE("nand.bin", "Console NAND flash image"),
    // Twelve 64-bit lines, big-endian: one console's fuses, so no hash.
    CT_UNVERIFIED_FIRMWARE_FILE("fuses.bin", "CPU fuses"),
    // The boot ROM's key: the same in every retail console.
    CT_FIRMWARE_FILE("key_1bl.bin", "d59238767d1bde5b98c35c6bb48a4f5a48fc7e0d2d187a0715b897aa86af8bc1",
        "Boot ROM (1BL) key"),
    // The boot ROM's RSA public key (XECRYPT_RSAPUB_2048), which CD reads from the ROM to check
    // CF. tools/x360_inputs.py finds it from the signatures of J-Runner's CFs.
    CT_OPTIONAL_FIRMWARE_FILE("pubkey_1bl.bin", "10d62017128adfa2dafc8b796dc5fded520480da53a55c11347af0e8dab9799a",
        "Boot ROM (1BL) public key"),
    // The boot ROM itself, if one is at hand: read in place of the stand-in's few known bytes.
    CT_OPTIONAL_FIRMWARE_FILE("1bl.bin", "", "Boot ROM (1BL) image"));
CT_FIRMWARE(firmware, "xbox360", firmware_files);
// The console's own settings, written into its flash at each power-on (xbox360_settings.cpp), so the
// dashboard's first-run setup does not come up.
CT_OPTION_CHOICES(settings_choices,
    CT_CHOICE("console", "The console's own (its setup screens)", 0),
    CT_CHOICE("here", "From these settings", 1));
CT_OPTION_CHOICES(language_choices,
    CT_CHOICE("console", "The console's", 0), CT_CHOICE("host", "This computer's", 1),
    CT_CHOICE("en", "English", 2), CT_CHOICE("ja", "Japanese", 3), CT_CHOICE("de", "German", 4),
    CT_CHOICE("fr", "French", 5), CT_CHOICE("es", "Spanish", 6), CT_CHOICE("it", "Italian", 7),
    CT_CHOICE("ko", "Korean", 8), CT_CHOICE("zh", "Chinese (traditional)", 9), CT_CHOICE("pt", "Portuguese", 10));
CT_OPTION_CHOICES(time_zone_choices, CT_CHOICE("console", "The console's", 0), CT_CHOICE("host", "This computer's", 1));
CT_OPTION_CHOICES(sign_in_choices, CT_CHOICE("console", "The console's", 0), CT_CHOICE("profile", "The profile on the hard drive", 1));
CT_OPTION_CHOICES(start_up_choices,
    CT_CHOICE("console", "The console's", 0), CT_CHOICE("disc", "The game disc", 1), CT_CHOICE("dashboard", "The dashboard", 2));
CT_OPTION_CHOICES(timing_choices, CT_CHOICE("fixed", "Fixed", 0), CT_CHOICE("real_time", "Real time", 1));
CT_OPTION_CHOICES(drive_timing_choices,
    CT_CHOICE("instant", "Instant", 0), CT_CHOICE("fast", "Fast", 1), CT_CHOICE("realistic", "Realistic", 2));
CT_OPTION_CHOICES(unready_choices, CT_CHOICE("drawn", "Drawn another way", 0), CT_CHOICE("left_out", "Left out until it is", 1));
CT_OPTION_CHOICES(gpu_timing_choices, CT_CHOICE("automatic", "Automatic", 0), CT_CHOICE("instant", "Simulated (instant)", 1),
    CT_CHOICE("host", "Your GPU", 2));
CT_OPTION_CHOICES(poll_park_choices, CT_CHOICE("off", "Off", 0), CT_CHOICE("on", "On", 1));
CT_OPTION_CHOICES(refresh_choices,
    CT_CHOICE("mode", "The video mode's (59.94 Hz; 50 Hz PAL)", 0), CT_CHOICE("59.94", "59.94 Hz", 1),
    CT_CHOICE("60", "60 Hz", 2), CT_CHOICE("50", "50 Hz", 3));
// The video cable the console has (the SMC's AV pack) and, from these settings, its picture's shape.
CT_OPTION_CHOICES(video_choices,
    CT_CHOICE("720p", "720p, widescreen (HD cable)", 0), CT_CHOICE("sd_wide", "SD, widescreen (composite)", 1),
    CT_CHOICE("sd_4x3", "SD, 4:3 (composite)", 2));
CT_OPTIONS(options,
    CT_CORE_OPTION_CHOICE("xbox360_settings", "Console settings", 1, settings_choices,
        CT_OPTION_POWER_ON, CT_OPTION_CATEGORY("Dashboard Overrides"),
        CT_OPTION_HELP("From these settings: the language and time zone below are written into the console "
                       "at each start and its first-run setup is skipped. The console's own: its flash is "
                       "left alone, and a new console shows its setup screens. Applies at the next restart.")),
    CT_CORE_OPTION_CHOICE("xbox360_language", "Language", 1, language_choices,
        CT_OPTION_POWER_ON, CT_OPTION_CATEGORY("Dashboard Overrides"),
        CT_OPTION_HELP("The dashboard's language: this computer's (English where the 1888 dashboard has "
                       "none of its), a choice, or the console's own. Applies at the next restart.")),
    CT_CORE_OPTION_CHOICE("xbox360_video", "Video output", 0, video_choices,
        CT_OPTION_POWER_ON, CT_OPTION_CATEGORY("Dashboard Overrides"),
        CT_OPTION_HELP("The console's video cable and display. 720p: a component (HD) cable and a 1280x720 "
                       "widescreen display, so a game's 720p frames are shown as drawn. SD: the composite cable a "
                       "console came with, at 640x480; widescreen shows the whole 16:9 frame squeezed, 4:3 its "
                       "middle. The display is set with these settings. Applies at the next restart.")),
    CT_CORE_OPTION_CHOICE("xbox360_time_zone", "Time zone", 1, time_zone_choices,
        CT_OPTION_POWER_ON, CT_OPTION_CATEGORY("Dashboard Overrides"),
        CT_OPTION_HELP("This computer's time zone and daylight-saving rules, or the console's own. "
                       "Applies at the next restart.")),
    CT_CORE_OPTION_CHOICE("xbox360_sign_in", "Sign in at start", 1, sign_in_choices,
        CT_OPTION_POWER_ON, CT_OPTION_CATEGORY("Dashboard Overrides"),
        CT_OPTION_HELP("The profile on the hard drive: it is signed in as the console starts (the one used last, where "
                       "there are several), so the sign-in screen does not come up. The console's: its own setting. "
                       "Applies at the next restart."),
        CT_OPTION_LEGACY_VALUE(0)),
    CT_CORE_OPTION_CHOICE("xbox360_start_up", "Start with", 1, start_up_choices,
        CT_OPTION_POWER_ON, CT_OPTION_CATEGORY("Dashboard Overrides"),
        CT_OPTION_HELP("The game disc: the console goes straight into the disc in its drive, or to the dashboard "
                       "without one. The dashboard: always there first. The console's: its own setting. Applies at the next "
                       "restart."),
        CT_OPTION_LEGACY_VALUE(0)),
    CT_CORE_OPTION_CHOICE("xbox360_unready_draws", "Objects whose shader isn't ready", 0, unready_choices,
        CT_OPTION_CATEGORY("Graphics"),
        CT_OPTION_HELP("The first time a game shows something new, its shader has to be built. Drawn another way: a slower "
                       "general shader draws it meanwhile, or the game waits for its own; complete pictures, some stutter. "
                       "Left out until it is: less stutter, but things can be missing the first time, or the light on parts "
                       "of the picture (black blocks), for a second or two. Switches at once.")),
    CT_CORE_OPTION_CHOICE("xbox360_timing", "Timing", 1, timing_choices,
        CT_OPTION_CATEGORY("Timing"),
        CT_OPTION_HELP("Real time: the console's time is this computer's clock, so a game runs at its real "
                       "speed and its CPU is as fast as this computer manages. Fixed: one instruction a cycle "
                       "at 3.2 GHz, the same every run (for reproducing a problem), in slow motion. Switches "
                       "at once.")),
    CT_CORE_OPTION_CHOICE("xbox360_gpu_timing", "GPU timing", 0, gpu_timing_choices,
        CT_OPTION_CATEGORY("Timing"),
        CT_OPTION_HELP("When a game is told that its picture is drawn. Your GPU: once this computer's GPU has drawn "
                       "it, as on the console, so the game can pace itself. Simulated (instant): as soon as the drawing "
                       "is handed over: some games run faster, with late pictures and more delay. Automatic: Your GPU. "
                       "A game can have its own, in the menu while it runs. Switches at once.")),
    CT_CORE_OPTION_CHOICE("xbox360_refresh", "Display rate", 0, refresh_choices,
        CT_OPTION_CATEGORY("Timing"),
        CT_OPTION_HELP("How often the console's display starts a frame (its vertical blank), from Play on. "
                       "The video mode's: what the console's video chip runs the programmed mode at, 59.94 Hz "
                       "(60000/1001) for the NTSC modes, as the kernel reports it, and 50 Hz for PAL's. The "
                       "others hold the display at that rate whatever the mode. Switches at once.")),
    CT_CORE_OPTION_CHOICE("xbox360_drive_timing", "Drive timing", 1, drive_timing_choices,
        CT_OPTION_CATEGORY("Timing"),
        CT_OPTION_HELP("When DVD reads finish. Fast: right after the request. Realistic: as slow as the "
                       "console's drive, about 12 MB a second (some games' loading depends on it; those are "
                       "set to it whatever this says). Instant: inside the request. Switches at once.")),
    CT_CORE_OPTION_CHOICE("xbox360_poll_park", "Park polling loops", 1, poll_park_choices,
        CT_OPTION_CATEGORY("Timing"),
        CT_OPTION_HELP("A game thread that waits by yielding in a loop until a value changes (Mirror's Edge's "
                       "main thread waiting on its workers) sleeps until the value changes, an interrupt "
                       "comes or 2 ms pass, instead of spinning a host core: less CPU and heat. Off to test "
                       "a game without it. Switches at once; turned on mid-game, its wakes are fully wired "
                       "from the game's next start.")));
CT_LAUNCH_RESOURCES(launch_resources,
    CT_LAUNCH_RESOURCE("disc", "DVD image", "xbox360.console", "optical_disc"),
    CT_LAUNCH_RESOURCE("hard_disk", "Hard drive", "xbox360.console", "hard_disk"));
MODES(CT_CORE_MODE("xbox360.lle", "Xbox 360", jsm::systems::XBOX360, "xbox360.console",
    CT_MODE_OPTIONS(options), CT_MODE_FIRMWARE(firmware),
    CT_MODE_LAUNCH_RESOURCES(launch_resources)));
FAMILY("xbox360", "Microsoft Xbox 360", "Microsoft");
}
REGISTER_HARDWARE(xbox360, family, device, usb_contract, xbox360_controller);
