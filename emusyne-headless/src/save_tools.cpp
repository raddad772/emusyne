#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "helpers/fatx/fatx.h"
#include "helpers/fatx/xbox_saves.h"
#include "headless.h"
#include "helpers/fatx/xpr_icon.h"
#include "qcow2_host.h"
#include "xbox_save_files.h"

namespace {

void print_report(char letter, const fatx::check_report &r) {
    std::printf("%c: %s: %llu files, %llu directories, %llu clusters used, %llu free; %llu errors, %llu lost, "
                "%llu notes\n",
                letter, r.clean() ? "clean" : "PROBLEMS", static_cast<unsigned long long>(r.files),
                static_cast<unsigned long long>(r.directories), static_cast<unsigned long long>(r.used_clusters),
                static_cast<unsigned long long>(r.free_clusters), static_cast<unsigned long long>(r.errors),
                static_cast<unsigned long long>(r.lost_clusters), static_cast<unsigned long long>(r.notes));
    for (const std::string &line : r.messages) std::printf("    %s\n", line.c_str());
}

char split_drive(const std::string &text, std::string &path) {
    if (text.size() >= 2 && text[1] == ':') {
        path = text.substr(2);
        return static_cast<char>(text[0] >= 'a' && text[0] <= 'z' ? text[0] - 32 : text[0]);
    }
    path = text;
    return 'E';
}

std::string default_archive() {
#if defined(_WIN32)
    const char *home = std::getenv("USERPROFILE");
#else
    const char *home = std::getenv("HOME");
#endif
    return xbox_save_files::archive_folder(std::string(home && home[0] ? home : ".") + "/Documents/saves");
}

xbox_saves::existing_saves mode_of(i32 argc, char **argv, i32 from) {
    for (i32 n = from; n < argc; ++n) {
        if (!std::strcmp(argv[n], "--replace")) return xbox_saves::ES_replace;
        if (!std::strcmp(argv[n], "--keep-both")) return xbox_saves::ES_keep_both;
    }
    return xbox_saves::ES_refuse;
}

i32 report_apply(const char *what, bool ok, const xbox_saves::apply_result &result, const std::string &error) {
    if (!ok) {
        std::fprintf(stderr, "%s failed: %s\n", what, error.c_str());
        for (const std::string &save : result.existing)
            std::fprintf(stderr, "    already there: %s (--replace or --keep-both)\n", save.c_str());
        return 1;
    }
    for (const std::string &save : result.saves_written) std::printf("%s: wrote save %s\n", what, save.c_str());
    print_report('E', result.check);
    return result.check.clean() ? 0 : 1;
}

bool copy_tree(fatx::volume &src, const std::string &from, fatx::volume &dst, const std::string &to, u32 depth,
               u32 &files, std::string &error) {
    if (depth > 32) {
        error = from + " is nested too deeply";
        return false;
    }
    std::vector<fatx::entry> entries;
    if (!src.list(from, entries)) {
        error = from + ": " + src.error();
        return false;
    }
    for (const fatx::entry &e : entries) {
        if (!fatx::valid_name(e.name)) continue;
        const std::string a = from.empty() ? e.name : from + "/" + e.name;
        const std::string b = to.empty() ? e.name : to + "/" + e.name;
        if (e.directory()) {
            fatx::entry there;
            if (!dst.stat(b, there) && !dst.make_directory(b, e.stamps)) {
                error = b + ": " + dst.error();
                return false;
            }
            if (!copy_tree(src, a, dst, b, depth + 1, files, error)) return false;
            if (!dst.set_times(b, e.stamps) || !dst.set_attributes(b, e.attributes)) {
                error = b + ": " + dst.error();
                return false;
            }
            continue;
        }
        std::vector<u8> bytes;
        if (!src.read(a, bytes) || !dst.write_file(b, bytes, e.stamps, e.attributes)) {
            error = a + ": " + (src.error().empty() ? dst.error() : src.error());
            return false;
        }
        ++files;
    }
    return true;
}

// Copies a host folder's files and folders into a FATX path, replacing files already there (--fatx-put).
bool put_tree(const std::filesystem::path &from, fatx::volume &dst, const std::string &to, const fatx::times &stamps,
              u32 depth, u32 &files, std::string &error) {
    if (depth > 32) {
        error = from.string() + " is nested too deeply";
        return false;
    }
    std::error_code ec;
    for (const std::filesystem::directory_entry &e : std::filesystem::directory_iterator(from, ec)) {
        const std::string name = e.path().filename().string();
        if (!fatx::valid_name(name)) {
            error = e.path().string() + ": not a valid FATX name";
            return false;
        }
        const std::string b = to.empty() ? name : to + "/" + name;
        if (e.is_directory()) {
            fatx::entry there;
            if (!dst.stat(b, there) && !dst.make_directory(b, stamps)) {
                error = b + ": " + dst.error();
                return false;
            }
            if (!put_tree(e.path(), dst, b, stamps, depth + 1, files, error)) return false;
            continue;
        }
        std::FILE *f = std::fopen(e.path().string().c_str(), "rb");
        std::vector<u8> bytes(static_cast<size_t>(e.file_size(ec)));
        const bool read = f && std::fread(bytes.data(), 1, bytes.size(), f) == bytes.size();
        if (f) std::fclose(f);
        if (!read || !dst.write_file(b, bytes, stamps, 0)) {
            error = e.path().string() + ": " + (read ? dst.error() : std::string("can't read it"));
            return false;
        }
        ++files;
    }
    if (ec) error = from.string() + ": " + ec.message();
    return !ec;
}

std::vector<std::string> take_discs(i32 &argc, char **argv) {
    std::vector<std::string> places;
    i32 kept = 0;
    for (i32 n = 0; n < argc; ++n) {
        if (!std::strcmp(argv[n], "--discs") && n + 1 < argc) {
            places.emplace_back(argv[++n]);
            continue;
        }
        argv[kept++] = argv[n];
    }
    argc = kept;
    return places;
}

void print_signing(const xbox_save_files::resign_outcome &outcome) {
    const std::string text = xbox_save_files::resign_text(outcome);
    if (!text.empty()) std::printf("    %s\n", text.c_str());
    if (outcome.state == xbox_save_files::RS_resigned) std::printf("    key from %s\n", outcome.disc.c_str());
}

bool parse_key(const char *text, std::array<u8, 16> &key) {
    if (std::strlen(text) != 32) return false;
    for (u32 n = 0; n < 16; ++n) {
        u32 value = 0;
        if (std::sscanf(text + 2 * n, "%2x", &value) != 1) return false;
        key[n] = static_cast<u8>(value);
    }
    return true;
}

i32 close_or_fail(xbox_save_files::opened_disk &disk) {
    std::string error;
    if (xbox_save_files::close_disk(disk, nullptr, error)) return 0;
    std::fprintf(stderr, "the disk could not be flushed: %s\n", error.c_str());
    return 1;
}

} // namespace

i32 run_save_tool(i32 argc, char **argv) {
    if (argc < 3) return -1;
    const std::vector<std::string> discs = take_discs(argc, argv);
    if (argc < 3) return -1;
    const std::string tool = argv[1];
    const std::string disk_path = argv[2];
    std::string error;
    if (tool == "--nvram-hdd-key") {
        if (argc < 5) return -1;
        std::array<u8, 16> key{};
        if (!parse_key(argv[4], key)) {
            std::fprintf(stderr, "the key is 32 hex digits\n");
            return 1;
        }
        if (!xbox_save_files::nvram_with_hdd_key(disk_path, argv[3], key, error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        std::printf("%s: the EEPROM of %s with a new HDD key\n", argv[3], disk_path.c_str());
        return 0;
    }
    if (tool == "--fatx-ls" || tool == "--fatx-check") {
        bool in_use = false;
        std::string note;
        const std::unique_ptr<qcow2::image> image = qcow2_host::open_disk(disk_path, false, note, error, in_use);
        if (!image) {
            std::fprintf(stderr, "%s: %s\n", disk_path.c_str(), error.c_str());
            return 1;
        }
        fatx::qcow2_io io(*image);
        if (tool == "--fatx-check") {
            i32 status = 0;
            for (const fatx::partition &p : fatx::retail_partitions) {
                if (argc > 3 && std::toupper(static_cast<u8>(argv[3][0])) != p.letter) continue;
                fatx::volume v;
                if (!v.open_partition(io, p.letter)) {
                    std::printf("%c: %s\n", p.letter, v.error().c_str());
                    status = 1;
                    continue;
                }
                const fatx::check_report report = v.check();
                print_report(p.letter, report);
                if (!report.clean()) status = 1;
            }
            return status;
        }
        std::string path;
        const char letter = split_drive(argc > 3 ? argv[3] : "E:", path);
        fatx::volume v;
        std::vector<fatx::entry> entries;
        if (!v.open_partition(io, letter) || !v.list(path, entries)) {
            std::fprintf(stderr, "%c:/%s: %s\n", letter, path.c_str(), v.error().c_str());
            return 1;
        }
        for (const fatx::entry &e : entries)
            std::printf("%s %02x %10u  created %s  written %s  accessed %s  %s%s\n", e.directory() ? "d" : "-",
                        e.attributes, e.size, fatx::time_text(e.stamps.created).c_str(),
                        fatx::time_text(e.stamps.written).c_str(), fatx::time_text(e.stamps.accessed).c_str(),
                        e.name.c_str(), e.directory() ? "/" : "");
        return 0;
    }
    if (tool == "--fatx-copy") {
        if (argc < 6) return -1;
        std::string from, to;
        const char from_letter = split_drive(argv[3], from), to_letter = split_drive(argv[5], to);
        bool in_use = false;
        std::string note;
        const std::unique_ptr<qcow2::image> source = qcow2_host::open_disk(disk_path, false, note, error, in_use);
        const std::unique_ptr<qcow2::image> target =
            source ? qcow2_host::open_disk(argv[4], true, note, error, in_use) : nullptr;
        if (!source || !target || !target->writable()) {
            std::fprintf(stderr, "copy failed: %s\n", error.empty() ? note.c_str() : error.c_str());
            return 1;
        }
        fatx::qcow2_io source_io(*source), target_io(*target);
        fatx::volume src, dst;
        if (!src.open_partition(source_io, from_letter) || !dst.open_partition(target_io, to_letter)) {
            std::fprintf(stderr, "copy failed: %s%s\n", src.error().c_str(), dst.error().c_str());
            return 1;
        }
        u32 files = 0;
        if (!copy_tree(src, from, dst, to, 0, files, error) || !dst.flush() || !target->flush()) {
            std::fprintf(stderr, "copy failed: %s\n", error.empty() ? dst.error().c_str() : error.c_str());
            return 1;
        }
        std::printf("copied %u files\n", files);
        const fatx::check_report report = dst.check();
        print_report(to_letter, report);
        return report.clean() ? 0 : 1;
    }
    if (tool == "--fatx-put") {
        if (argc < 5) return -1;
        std::string to;
        const char letter = split_drive(argv[4], to);
        bool in_use = false;
        std::string note;
        const std::unique_ptr<qcow2::image> target = qcow2_host::open_disk(disk_path, true, note, error, in_use);
        if (!target || !target->writable()) {
            std::fprintf(stderr, "put failed: %s\n", error.empty() ? note.c_str() : error.c_str());
            return 1;
        }
        fatx::qcow2_io target_io(*target);
        fatx::volume dst;
        if (!dst.open_partition(target_io, letter)) {
            std::fprintf(stderr, "put failed: %s\n", dst.error().c_str());
            return 1;
        }
        const std::time_t now = std::time(nullptr);
        const std::tm local = *std::localtime(&now);
        const u32 stamp = fatx::encode_time({static_cast<u32>(local.tm_year + 1900), static_cast<u32>(local.tm_mon + 1),
                                             static_cast<u32>(local.tm_mday), static_cast<u32>(local.tm_hour),
                                             static_cast<u32>(local.tm_min), static_cast<u32>(local.tm_sec)});
        const fatx::times stamps{stamp, stamp, stamp};
        fatx::entry there;
        u32 files = 0;
        if ((!to.empty() && !dst.stat(to, there) && !dst.make_directories(to, stamps)) ||
            !put_tree(argv[3], dst, to, stamps, 0, files, error) || !dst.flush() || !target->flush()) {
            std::fprintf(stderr, "put failed: %s\n", error.empty() ? dst.error().c_str() : error.c_str());
            return 1;
        }
        std::printf("put %u files\n", files);
        const fatx::check_report report = dst.check();
        print_report(letter, report);
        return report.clean() ? 0 : 1;
    }
    const bool writes = tool == "--saves-restore" || tool == "--saves-import";
    if (tool != "--saves-list" && tool != "--saves-backup" && tool != "--saves-export" && tool != "--saves-icons" &&
        tool != "--saves-signatures" && !writes)
        return -1;
    const std::time_t now = std::time(nullptr);
    xbox_save_files::import_package package;
    if (tool == "--saves-import") {
        if (argc < 4) return -1;
        const std::string from = argv[3];
        const bool from_disk = from.size() > 6 && from.compare(from.size() - 6, 6, ".qcow2") == 0;
        const xbox_save_files::signing source_keys = xbox_save_files::signing_for_disk(from, discs);
        const std::string source_console = from_disk ? xbox_save_files::console_of_disk(from) : std::string();
        if (!(from_disk ? xbox_save_files::open_disk_import(from, source_console, now, &source_keys, package, error)
                        : xbox_save_files::open_import(from, now, package, error))) {
            std::fprintf(stderr, "import failed: %s\n", error.c_str());
            return 1;
        }
    }
    std::unique_ptr<xbox_save_files::opened_disk> disk = xbox_save_files::open_disk(disk_path, writes, error);
    if (!disk) {
        std::fprintf(stderr, "%s: %s\n", disk_path.c_str(), error.c_str());
        return 1;
    }
    const std::string console = xbox_save_files::console_of_disk(disk_path);
    const xbox_save_files::signing keys = xbox_save_files::signing_for_disk(disk_path, discs);
    if (tool == "--saves-signatures") {
        std::vector<xbox_saves::title_info> titles;
        if (!xbox_saves::list_titles(disk->e, titles, error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        std::printf("console: %s%s\n", console.empty() ? "unknown" : console.c_str(),
                    keys.console ? "" : " (its HDD key is not known: roamable signatures only)");
        for (const xbox_saves::title_info &title : titles) {
            if (title.saves.empty() || (argc > 3 && !fatx::same_name(title.id, argv[3]))) continue;
            xbox_saves::key16 title_key{};
            std::string disc;
            if (!keys.title_key(title.id, title_key, disc)) {
                std::printf("%s %s: no disc found\n", title.id.c_str(), title.name.c_str());
                continue;
            }
            std::printf("%s %s (key from %s)\n", title.id.c_str(), title.name.c_str(), disc.c_str());
            const xbox_saves::signing_keys with{true, title_key, keys.console, keys.hdd_key};
            xbox_saves::gather_request request;
            request.title_id = title.id;
            request.title_data = true;
            xbox_saves::save_set set, found;
            if (!xbox_saves::gather(disk->e, request, set,
                                    [&](const xbox_saves::set_entry &entry, std::span<const u8> bytes) {
                                        xbox_saves::record_signatures(found, entry, bytes, with);
                                        return true;
                                    },
                                    error)) {
                std::printf("    %s\n", error.c_str());
                continue;
            }
            for (const xbox_saves::set_entry &e : set.entries) {
                if (e.directory || xbox_saves::dashboard_file(e.path)) continue;
                std::string line;
                for (const xbox_saves::set_signature &sig : found.signatures) {
                    if (sig.path != e.path) continue;
                    char text[96];
                    std::snprintf(text, sizeof text, "%s%s at %u over %u-%u", line.empty() ? "" : "; ",
                                  sig.where.kind == xbox_saves::SK_console ? "console" : "roamable", sig.where.at,
                                  sig.where.from, sig.where.from + sig.where.bytes);
                    line += text;
                }
                std::printf("    %-48s %8u  %s\n", e.path.c_str(), e.size, line.empty() ? "no signature" : line.c_str());
            }
        }
        return 0;
    }
    if (tool == "--saves-list") {
        std::vector<xbox_saves::title_info> titles;
        if (!xbox_saves::list_titles(disk->e, titles, error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        std::printf("console: %s\n", console.empty() ? "unknown" : console.c_str());
        for (const xbox_saves::title_info &title : titles) {
            std::printf("%s %s%s\n", title.id.c_str(), title.name.empty() ? "(no name)" : title.name.c_str(),
                        title.title_data ? (" [title data " + std::to_string(title.title_data_bytes) + " bytes]").c_str()
                                         : "");
            for (const xbox_saves::save_info &save : title.saves)
                std::printf("    %s %-32s %8llu bytes %3u files  written %s\n", save.id.c_str(), save.name.c_str(),
                            static_cast<unsigned long long>(save.bytes), save.files,
                            fatx::time_text(save.newest).c_str());
        }
        const std::string archive = argc > 3 ? argv[3] : default_archive();
        std::vector<xbox_save_files::archived_version> versions;
        if (xbox_save_files::archive_list(archive, versions, error) && !versions.empty()) {
            std::printf("archive %s:\n", archive.c_str());
            for (const xbox_save_files::archived_version &v : versions) {
                const std::string save = v.set.saves.empty() ? std::string("title data")
                                                             : v.set.saves.front().id + " " + v.set.saves.front().name;
                std::printf("    %s %s | %s | written %s | captured %lld (%s) | %s\n", v.set.title_id.c_str(),
                            v.set.title_name.c_str(), save.c_str(), fatx::time_text(v.set.newest()).c_str(),
                            static_cast<long long>(v.set.captured), v.set.reason.c_str(), v.manifest.c_str());
            }
        }
        return 0;
    }
    if (tool == "--saves-icons") {
        if (argc < 4) return -1;
        const std::filesystem::path dir = argv[3];
        std::error_code made;
        std::filesystem::create_directories(dir, made);
        std::vector<xbox_saves::title_info> titles;
        if (!xbox_saves::list_titles(disk->e, titles, error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        i32 status = 0;
        const auto one = [&](const std::string &path, const std::string &name) {
            fatx::entry e;
            if (!disk->e.stat(path, e)) return;
            std::vector<u8> bytes;
            xbox_saves::icon image;
            if (e.directory() || e.size > (static_cast<u32>(1) << 20) || !disk->e.read(path, bytes)) {
                std::printf("%s: cannot be read\n", path.c_str());
                status = 1;
                return;
            }
            const u32 format = bytes.size() >= 28 ? static_cast<u32>(bytes[24]) | static_cast<u32>(bytes[25]) << 8 | static_cast<u32>(bytes[26]) << 16 |
                                                        static_cast<u32>(bytes[27]) << 24
                                                  : 0;
            if (!xbox_saves::decode_xpr_icon(bytes, image)) {
                std::printf("%s: %u bytes, format %08x: not decoded\n", path.c_str(), e.size, format);
                status = 1;
                return;
            }
            const std::string png = (dir / (name + ".png")).string();
            if (!headless::write_png(png.c_str(), image.width, image.height, image.rgba.data())) {
                std::printf("%s: %s could not be written\n", path.c_str(), png.c_str());
                status = 1;
                return;
            }
            std::printf("%s: %ux%u, color format %02xh -> %s\n", path.c_str(), image.width, image.height,
                        (format >> 8) & 0xFF, png.c_str());
        };
        for (const xbox_saves::title_info &title : titles) {
            const std::string dir_path = "UDATA/" + title.id;
            one(dir_path + "/TitleImage.xbx", title.id + "-title");
            one(dir_path + "/SaveImage.xbx", title.id + "-save-default");
            for (const xbox_saves::save_info &save : title.saves)
                one(dir_path + "/" + save.id + "/SaveImage.xbx", title.id + "-" + save.id);
        }
        return status;
    }
    if (tool == "--saves-backup") {
        const std::string archive = argc > 3 ? argv[3] : default_archive();
        xbox_save_files::backup_result result;
        if (!xbox_save_files::archive_backup(disk->e, archive, disk_path, console, now, "manual", &keys, result, error)) {
            std::fprintf(stderr, "backup failed: %s\n", error.c_str());
            return 1;
        }
        std::printf("backup: %u saves and title data looked at, %u new versions in %s\n", result.versions,
                    result.written, archive.c_str());
        for (const std::string &manifest : result.manifests) std::printf("    %s\n", manifest.c_str());
        return 0;
    }
    if (tool == "--saves-restore") {
        if (argc < 4) return -1;
        const std::string manifest = argv[3];
        const std::string archive = std::filesystem::path(manifest).parent_path().parent_path().parent_path().string();
        xbox_saves::apply_result result;
        xbox_save_files::resign_outcome outcome;
        const bool ok = xbox_save_files::archive_restore(disk->e, archive, manifest, mode_of(argc, argv, 4), now,
                                                         console, &keys, result, outcome, error);
        const i32 status = report_apply("restore", ok, result, error);
        if (ok) print_signing(outcome);
        return close_or_fail(*disk) | status;
    }
    if (tool == "--saves-export") {
        if (argc < 5) return -1;
        std::string path;
        split_drive(argv[3], path);
        std::vector<std::string> names;
        if (!fatx::split_path(path, names) || names.size() < 2 || names.size() > 3 || !fatx::same_name(names[0], "UDATA")) {
            std::fprintf(stderr, "export: name E:/UDATA/<title id> or E:/UDATA/<title id>/<save id>\n");
            return 1;
        }
        xbox_saves::gather_request request;
        request.title_id = names[1];
        if (names.size() == 3) request.save_ids = {names[2]};
        for (i32 n = 5; n < argc; ++n) request.title_data |= !std::strcmp(argv[n], "--title-data");
        xbox_saves::save_set set;
        if (!xbox_save_files::export_zip(disk->e, request, argv[4], disk_path, console, now, &keys, set, error)) {
            std::fprintf(stderr, "export failed: %s\n", error.c_str());
            return 1;
        }
        std::printf("export: %s (%zu saves, %zu entries) -> %s\n", set.title_name.c_str(), set.saves.size(),
                    set.entries.size(), argv[4]);
        if (!set.signatures_title)
            std::printf("    no disc of the game was found (--discs): how its saves are signed is not recorded\n");
        else {
            u32 console_signed = 0;
            for (const xbox_saves::set_signature &sig : set.signatures)
                console_signed += sig.where.kind == xbox_saves::SK_console;
            std::printf("    signatures: %zu found, %u signed for this console%s\n", set.signatures.size(),
                        console_signed, set.signatures_console ? "" : " (its HDD key is not known)");
        }
        return 0;
    }
    i32 status = 0;
    for (const xbox_saves::save_set &set : package.sets) {
        std::printf("import: %s %s, %zu saves%s\n", set.title_id.c_str(), set.title_name.c_str(), set.saves.size(),
                    package.manifest ? ", with Emusyne's manifest" : "");
        xbox_saves::apply_result result;
        xbox_save_files::resign_outcome outcome;
        const bool ok = xbox_save_files::import_set(disk->e, package, set, mode_of(argc, argv, 4), now, console, &keys,
                                                    result, outcome, error);
        status |= report_apply("import", ok, result, error);
        if (ok) print_signing(outcome);
    }
    return close_or_fail(*disk) | status;
}
