//
#ifndef _WIN32
#include <execinfo.h> // backtrace(): POSIX only; absent on mingw
#endif
#ifdef __ANDROID__
#include <malloc.h>
#endif

#include "headless.h"
#include "el1_host.h"
#include "helpers/build_info.h"
#include "qcow2_host.h"
#include "sparse_container.h"
#if EMUSYNE_HAS_CORE(xbox)
#include "system/xbox/xbox_new_machine.h"
#include "xbox_save_files.h"
#endif

namespace headless {
#if defined(JSM_VULKAN) && (EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox))
std::unique_ptr<NVxx_host_renderer> g_gf3_live_owner = std::make_unique<NVxx_host_renderer>();
NVxx_host_renderer &g_gf3_live = *g_gf3_live_owner;
#endif
} // namespace headless

using namespace headless;

#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(dreamcast)
i32 dc_gpu_main(i32 argc, char **argv, bool el1);
#endif
#if EMUSYNE_HAS_CORE(xbox)
i32 run_save_tool(i32 argc, char **argv);
#endif

int main(int argc, char **argv)
{
    install_sparse_containers();
#if defined(JSM_VULKAN) && (EMUSYNE_HAS_CORE(pc) || EMUSYNE_HAS_CORE(xbox))
    const struct live_renderer_teardown {
        ~live_renderer_teardown() { g_gf3_live_owner.reset(); }
    } live_renderer_teardown;
#endif
#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(xbox)
    if (argc > 1 && std::strcmp(argv[1], "inspect-replay") == 0) return inspect_replay(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "inspect-replay-many") == 0) return inspect_replay_many(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "inspect-pick") == 0) return inspect_pick(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "inspect-geometry") == 0) return inspect_geometry(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "inspect-vertices") == 0) return inspect_vertices(argc, argv);
#endif
    setvbuf(stdout, nullptr, _IONBF, 0); // unbuffered so progress shows live
#if defined(__ANDROID__)
    // bionic gives a freed page straight back to the kernel unless a decay time is set.
    // Freed pages wait a second instead.
    mallopt(M_DECAY_TIME, 1);
#endif
    log_host_info();
    if (argc == 4 && !strcmp(argv[1], "--import-machine")) {
        if (std::filesystem::path(argv[3]).extension() != machine_container::extension) {
            std::fprintf(stderr, "import failed: a machine container is an .emachine file (an Xbox's hard disk is a .qcow2)\n");
            return 1;
        }
        std::atomic<u64> progress{0};
        std::atomic<bool> cancel{false}, done{false};
        const u64 total = machine_container::import_bytes(argv[2]);
        std::string error;
        bool imported = false;
        std::thread worker([&] {
            imported = machine_container::import_disk(argv[2], argv[3], &progress, &cancel, error);
            done.store(true);
        });
        while (!done.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            if (total) std::printf("\rimporting %s: %3.0f%%", argv[2], 100.0 * static_cast<f64>(progress.load()) / static_cast<f64>(total));
        }
        worker.join();
        std::printf("\n");
        if (!imported) {
            std::fprintf(stderr, "import failed: %s\n", error.c_str());
            return 1;
        }
        std::printf("imported %s -> %s\n", argv[2], argv[3]);
        return 0;
    }
#if EMUSYNE_HAS_CORE(xbox)
    if (argc > 2 && (!strncmp(argv[1], "--fatx-", 7) || !strncmp(argv[1], "--saves-", 8) ||
                     !strcmp(argv[1], "--nvram-hdd-key"))) {
        const i32 status = run_save_tool(argc, argv);
        if (status >= 0) return status;
        std::fprintf(stderr, "usage: %s --fatx-ls X.qcow2 [E:/PATH] | --fatx-check X.qcow2 [LETTER] | "
                             "--fatx-copy SRC.qcow2 C:/PATH DST.qcow2 C:/PATH | --fatx-put X.qcow2 HOST_FOLDER E:/PATH | "
                             "--saves-list X.qcow2 [ARCHIVE] | --saves-icons X.qcow2 DIR | --saves-backup X.qcow2 [ARCHIVE] | "
                             "--saves-restore X.qcow2 MANIFEST [--replace|--keep-both] | "
                             "--saves-export X.qcow2 E:/UDATA/TITLE[/SAVE] OUT.zip [--title-data] | "
                             "--saves-import X.qcow2 IN.zip|FOLDER|OTHER.qcow2 [--replace|--keep-both] | "
                             "--saves-signatures X.qcow2 [TITLE] | --nvram-hdd-key IN.nvram OUT.nvram KEY; "
                             "the --saves-* tools take --discs PATH (a disc or a folder of them) for titles' keys\n",
                     argv[0]);
        return 2;
    }
    // --own-identity: its NVRAM file with a console identity of its own, as the GUI makes a machine; without it the
    // machine starts from the fixed default EEPROM, the same every run.
    const bool own_identity = argc >= 3 && !strcmp(argv[argc - 1], "--own-identity");
    const i32 machine_args = own_identity ? argc - 1 : argc;
    if ((machine_args == 3 || machine_args == 4) && !strcmp(argv[1], "--new-machine")) {
        const std::string destination = argv[2];
        if (std::filesystem::path(destination).extension() != ".qcow2") {
            std::fprintf(stderr, "new machine failed: an Xbox hard disk is a .qcow2 file\n");
            return 1;
        }
        const std::time_t made_at = machine_args == 4 ? static_cast<std::time_t>(std::strtoll(argv[3], nullptr, 10))
                                                      : std::time(nullptr);
        std::vector<disk_piece> pieces;
        std::string error;
        if (!XBOX::new_disk(XBOX::stamps_at(made_at), pieces, error) ||
            !qcow2_host::create_disk(destination, XBOX::new_disk_bytes, pieces, error)) {
            std::fprintf(stderr, "new machine failed: %s\n", error.c_str());
            return 1;
        }
        if (own_identity && !xbox_save_files::new_machine_nvram(destination, error)) {
            std::fprintf(stderr, "new machine failed: its NVRAM file: %s\n", error.c_str());
            return 1;
        }
        std::printf("new machine %s\n", destination.c_str());
        return 0;
    }
#endif
    bool request_legacy = false, explicit_el1 = false;
    for (i32 i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(argv[0]);
            std::puts("Execution: EL1 by default on macOS; --legacy explicitly selects process execution.");
            return 0;
        }
        request_legacy |= !strcmp(argv[i], "--legacy");
        explicit_el1 |= !strcmp(argv[i], "--el1");
    }
    if (request_legacy && explicit_el1) {
        std::fprintf(stderr, "--el1 and --legacy are mutually exclusive\n");
        return 1;
    }
    const bool use_el1 = explicit_el1 || (el1::default_resident() && !request_legacy);
    if (!el1::allow_execution_mode(!use_el1)) return 1;
#if defined(JSM_VULKAN) && EMUSYNE_HAS_CORE(dreamcast)
    for (i32 i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--hw-render") && strcmp(argv[i], "--hw-every")) continue;
        const i32 status = dc_gpu_main(argc, argv, use_el1 && el1::dreamcast_resident());
        if (el1::abandoned_reason()) el1::leave(status); // exit()'s handlers may wait on its locks
        return status;
    }
#endif
#if !defined(_WIN32) && !(defined(__ANDROID__) && __ANDROID_API__ < 33) // bionic has backtrace() from API 33
    std::set_terminate([] {
        void *bt[64]; i32 n = backtrace(bt, 64); backtrace_symbols_fd(bt, n, 2); abort(); });
#endif
    for (i32 i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--version")) {
            std::printf("%s\n%s", emusyne::build::version_line().c_str(), emusyne::build::core_versions().c_str());
            return 0;
        }
    }
    if (argc < 2) { usage(argv[0]); return 1; }

    run_config cfg;
    if (const std::optional<i32> exit_code = parse_command_line(argc, argv, use_el1, cfg)) return *exit_code;

    const i32 status = run_game(cfg);
    if (el1::abandoned_reason()) el1::leave(status); // exit()'s handlers may wait on its locks
    return status;
}
