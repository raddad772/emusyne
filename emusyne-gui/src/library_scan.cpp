#include "library_scan.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <sys/qos.h>
#else
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "app_settings.h"
#include "full_sys.h"
#include "helpers/hardware_catalog.h"
#include "qcow2_host.h"

namespace fs = std::filesystem;

int natural_compare(std::string_view a, std::string_view b) {
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (digit(a[i]) && digit(b[j])) {
            size_t ie = i, je = j;
            while (ie < a.size() && digit(a[ie])) ++ie;
            while (je < b.size() && digit(b[je])) ++je;
            std::string_view na = a.substr(i, ie - i), nb = b.substr(j, je - j);
            while (na.size() > 1 && na.front() == '0') na.remove_prefix(1);
            while (nb.size() > 1 && nb.front() == '0') nb.remove_prefix(1);
            if (na.size() != nb.size()) return na.size() < nb.size() ? -1 : 1;
            if (const int c = na.compare(nb)) return c;
            i = ie;
            j = je;
            continue;
        }
        const int x = std::tolower(static_cast<unsigned char>(a[i])), y = std::tolower(static_cast<unsigned char>(b[j]));
        if (x != y) return x < y ? -1 : 1;
        ++i;
        ++j;
    }
    if (i < a.size() || j < b.size()) return i < a.size() ? 1 : -1;
    return a.compare(b);
}

int strip_letter(std::string_view label) {
    const int c = label.empty() ? 0 : static_cast<unsigned char>(label.front());
    if (c >= '0' && c <= '9') return 1;
    if (c >= 'a' && c <= 'z') return 2 + (c - 'a');
    if (c >= 'A' && c <= 'Z') return 2 + (c - 'A');
    return 0;
}

namespace {

bool ext_is(std::string_view ext, std::string_view want) {
    return ext.size() == want.size() && std::equal(ext.begin(), ext.end(), want.begin(), [](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
    });
}
// What a scan lists from a folder: a cue sheet's tracks are its own, not games.
bool is_sheet(std::string_view ext) {
    return ext_is(ext, ".cue") || ext_is(ext, ".gdi") || ext_is(ext, ".ccd") || ext_is(ext, ".m3u");
}
bool is_track(std::string_view ext) {
    return ext_is(ext, ".bin") || ext_is(ext, ".img") || ext_is(ext, ".raw") || ext_is(ext, ".sub");
}
bool is_machine(std::string_view ext) { return ext_is(ext, ".emachine"); }
bool is_xbox_disk(std::string_view ext) { return ext_is(ext, ".qcow2"); }

i64 write_time(const std::string &path) {
    std::error_code ec;
    const fs::file_time_type t = fs::last_write_time(path, ec);
    return ec ? -1 : static_cast<i64>(t.time_since_epoch().count());
}

// What a list is made from, as one line.
std::string request_key(const library_request &r) {
    std::string key = r.family_id;
    const auto add = [&](std::string_view part) { key += '\x1f'; key += part; };
    add(r.chosen ? r.chosen->id.value : std::string_view{});
    for (const core_mode_description *mode : r.modes) add(mode->id.value);
    add("folders");
    for (const std::string &folder : r.folders) add(folder);
    return key;
}

// The cache file's fields: a tab between them, a line each; a tab, a new line or a backslash in one escaped.
std::string escape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\t') out += "\\t";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out += c;
    }
    return out;
}
std::vector<std::string> split_fields(const std::string &line) {
    std::vector<std::string> fields(1);
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '\t') fields.emplace_back();
        else if (c == '\\' && i + 1 < line.size()) {
            const char n = line[++i];
            fields.back() += n == 't' ? '\t' : n == 'n' ? '\n' : n == 'r' ? '\r' : n;
        } else fields.back() += c;
    }
    return fields;
}

constexpr const char *cache_magic = "emusyne-library 1";

void lower_priority() {
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#else
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);
#endif
}

} // namespace

library_scanner::library_scanner(std::string path) : cache_path(std::move(path)) {
    thread = std::thread([this] { run(); });
}

library_scanner::~library_scanner() {
    {
        std::lock_guard lock(mutex);
        stopping = true;
    }
    wake.notify_all();
    if (thread.joinable()) thread.join();
}

void library_scanner::request(library_request request) {
    {
        std::lock_guard lock(mutex);
        auto same = std::find_if(queue.begin(), queue.end(),
                                 [&](const library_request &r) { return r.family_id == request.family_id; });
        if (same != queue.end()) {
            request.rescan |= same->rescan;
            *same = std::move(request);
        } else {
            queue.push_back(std::move(request));
        }
    }
    wake.notify_all();
}

void library_scanner::take(std::vector<library_result> &out) {
    std::unique_lock lock(mutex, std::try_to_lock); // never waits on the thread
    if (!lock.owns_lock() || done.empty()) return;
    for (library_result &r : done) out.push_back(std::move(r));
    done.clear();
}

void library_scanner::set_paused(bool now) {
    {
        std::lock_guard lock(mutex);
        if (paused == now) return;
        paused = now;
    }
    wake.notify_all();
}

void library_scanner::wait_while_paused() {
    std::unique_lock lock(mutex);
    wake.wait(lock, [&] { return !paused || stopping; });
}

void library_scanner::run() {
    lower_priority();
    load_cache();
    while (!stopping) {
        std::vector<library_request> work;
        {
            std::unique_lock lock(mutex);
            // Nothing asked: the changed lists saved, then sleep until something is.
            if (queue.empty() && cache_dirty) {
                lock.unlock();
                save_cache();
                lock.lock();
            }
            wake.wait(lock, [&] { return stopping || !queue.empty(); });
            if (stopping) break;
            work.swap(queue);
        }
        // Each list's saved machines (a few files, read each time), and the folders' games the file holds, all of
        // them at once; then each one's folders checked, or walked.
        std::vector<std::vector<library_entry>> machines(work.size());
        std::vector<char> from_file(work.size(), 0);
        {
            std::vector<library_result> ready;
            for (size_t i = 0; i < work.size() && !stopping; ++i) {
                const library_request &r = work[i];
                machines[i] = list_machines(r);
                const auto found = cache.find(r.family_id);
                if (r.rescan || found == cache.end() || found->second.key != request_key(r)) continue;
                ready.push_back({r.family_id, merged(machines[i], found->second.games), false});
                from_file[i] = 1;
            }
            if (!ready.empty()) {
                std::lock_guard lock(mutex);
                for (library_result &r : ready) done.push_back(std::move(r));
            }
        }
        for (size_t i = 0; i < work.size() && !stopping; ++i) {
            const library_request &r = work[i];
            if (from_file[i] && still_valid(cache[r.family_id])) continue;
            cached fresh;
            if (!scan(r, fresh)) break;
            library_result result{r.family_id, merged(machines[i], fresh.games), r.rescan};
            cache[r.family_id] = std::move(fresh);
            cache_dirty = true;
            std::lock_guard lock(mutex);
            done.push_back(std::move(result));
        }
    }
    if (cache_dirty) save_cache(); // the lists finished before the quit
}

bool library_scanner::still_valid(const cached &entry) {
    for (const stamp &s : entry.stamps) {
        wait_while_paused();
        if (stopping || write_time(s.path) != s.time) return false;
    }
    return true;
}

namespace {

bool in_family(const library_request &r, jsm::systems system) {
    return std::any_of(r.modes.begin(), r.modes.end(), [&](const core_mode_description *m) { return m->system == system; });
}
// A saved machine of the family's: its entry, else false.
bool machine_entry(const library_request &r, const std::string &path, library_entry &out) {
    machine_bundle_manifest manifest;
    if (!read_machine_bundle(path.c_str(), manifest) || !in_family(r, manifest.system)) return false;
    out = {manifest.name, path, "Saved machine", manifest.system, true, AppSettings::usage_path(path.c_str())};
    return true;
}
// An Xbox hard disk: the console with what is installed on it, which boots to its dashboard.
bool xbox_disk_entry(const library_request &r, const std::string &path, library_entry &out) {
    std::error_code ec;
    if (path.empty() || !in_family(r, jsm::systems::XBOX) || !fs::is_regular_file(path, ec)) return false;
    out = {fs::path(path).stem().string(), path, "Xbox hard disk", jsm::systems::XBOX, true,
           AppSettings::usage_path(path.c_str())};
    return true;
}

} // namespace

std::vector<library_entry> library_scanner::list_machines(const library_request &request) {
    // The family's saved machines first: a console's own (its dashboard, the games installed on it).
    std::vector<library_entry> list;
    std::set<std::string> seen;
    library_entry entry;
    for (const std::string &path : request.machines)
        if (seen.insert(path).second && machine_entry(request, path, entry)) list.push_back(std::move(entry));
    for (const std::string &path : request.xbox_disks)
        if (seen.insert(path).second && xbox_disk_entry(request, path, entry)) list.push_back(std::move(entry));
    return list;
}

std::vector<library_entry> library_scanner::merged(const std::vector<library_entry> &machines,
                                                   const std::vector<library_entry> &media) {
    std::vector<library_entry> list = machines;
    std::set<std::string_view> listed;
    for (const library_entry &m : machines) listed.insert(m.path);
    for (const library_entry &g : media)
        if (!g.machine || !listed.count(g.path)) list.push_back(g);
    return list;
}

bool library_scanner::scan(const library_request &request, cached &out) {
    out = {};
    out.key = request_key(request);
    std::vector<library_entry> &list = out.games;
    const hardware_catalog &catalog = get_hardware_catalog();
    const auto &modes = request.modes;
    const auto accepts = [&](const core_mode_description &mode, std::string_view ext) {
        return !mode.launch_resources.empty() && catalog.mode_accepts_file_extension(mode, ext);
    };
    // The saved machines and Xbox hard disks in the folders: each once, a machine's file stamped (its name is in it).
    std::set<std::string> machines;
    library_entry entry;
    const auto add_machine = [&](const std::string &path) {
        out.stamps.push_back({path, write_time(path)});
        if (machines.insert(path).second && machine_entry(request, path, entry)) list.push_back(std::move(entry));
    };
    const auto add_xbox_disk = [&](const std::string &path) {
        if (machines.insert(path).second && xbox_disk_entry(request, path, entry)) list.push_back(std::move(entry));
    };

    const std::vector<std::string> &folders = request.folders;
    if (folders.empty()) return !stopping;
    std::error_code ec;
    // Each file once, with the folder it was found under (a folder inside another one listed is one folder). Each
    // folder walked is stamped: a file added, removed or renamed in it changes its time.
    std::vector<std::pair<fs::path, size_t>> files;
    std::set<fs::path> seen, sheet_dirs;
    for (size_t fi = 0; fi < folders.size() && files.size() < library_folder_files; ++fi) {
        out.stamps.push_back({folders[fi], write_time(folders[fi])});
        ec.clear();
        for (fs::recursive_directory_iterator it(folders[fi], fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end && files.size() < library_folder_files; it.increment(ec)) {
            wait_while_paused();
            if (stopping) return false;
            const std::string name = it->path().filename().string();
            if (!name.empty() && name[0] == '.') { // hidden: a Mac's ._ files, .git and the like
                if (it->is_directory(ec)) it.disable_recursion_pending();
                continue;
            }
            if (it.depth() >= library_folder_depth - 1) it.disable_recursion_pending();
            else if (it->is_directory(ec) && !it->is_symlink(ec)) out.stamps.push_back({it->path().string(), write_time(it->path().string())});
            if (!it->is_regular_file(ec)) continue;
            if (!seen.insert(it->path().lexically_normal()).second) continue;
            const std::string ext = it->path().extension().string();
            if (is_sheet(ext)) sheet_dirs.insert(it->path().parent_path());
            files.push_back({it->path(), fi});
        }
    }
    const core_mode_description *chosen = request.chosen;
    for (const auto &[path, fi] : files) {
        const std::string &folder = folders[fi];
        const std::string ext = path.extension().string();
        if (ext.empty() || ext_is(ext, ".zip")) continue;
        // A split CCI is listed by its first part (NAME.1.cci); the others are read with it.
        if (ext_is(ext, ".cci")) {
            const std::string part = path.stem().extension().string();
            if (part.size() == 2 && part[1] >= '2' && part[1] <= '9') continue;
        }
        if (is_machine(ext)) { add_machine(path.string()); continue; }
        if (is_xbox_disk(ext)) { add_xbox_disk(path.string()); continue; }
        // A hard disk xemu keeps raw (.bin, .img, .raw), by its contents: those extensions are other systems' tracks
        // and dumps too.
        if (is_track(ext) && !ext_is(ext, ".sub") && in_family(request, jsm::systems::XBOX) &&
            qcow2_host::is_raw_xbox_disk(path.string())) {
            add_xbox_disk(path.string());
            continue;
        }
        if (is_track(ext) && sheet_dirs.count(path.parent_path())) continue;
        // The chosen model when it takes the file, else the first of the family's that does: a .32x file is the
        // 32X's whatever the model.
        const core_mode_description *runs = chosen && accepts(*chosen, ext) ? chosen : nullptr;
        for (size_t m = 0; !runs && m < modes.size(); ++m)
            if (accepts(*modes[m], ext)) runs = modes[m];
        if (!runs) continue;
        std::string where = fs::relative(path.parent_path(), folder, ec).string();
        if (ec || where == ".") where.clear();
        // With more than one folder listed: which one it is in.
        if (folders.size() > 1) {
            const std::string root = fs::path(folder).filename().string();
            where = where.empty() ? root : (fs::path(root) / where).string();
        }
        list.push_back({path.stem().string(), path.string(),
                        std::string(runs->label) + (where.empty() ? "" : "  ·  " + where), runs->system, false,
                        AppSettings::usage_path(path.string().c_str())});
    }
    // By the letter strip's letters, then in natural order.
    std::stable_sort(list.begin(), list.end(),
                     [](const library_entry &a, const library_entry &b) {
                         const int la = strip_letter(a.label), lb = strip_letter(b.label);
                         return la != lb ? la < lb : natural_compare(a.label, b.label) < 0;
                     });
    return !stopping;
}

// The file: its magic line, then each system's "family", its "stamp" lines and its "game" lines (a game's
// model by its id, which outlives a build's system numbers).
void library_scanner::load_cache() {
    std::ifstream in(cache_path, std::ios::binary);
    std::string line;
    if (!in || !std::getline(in, line) || line != cache_magic) return;
    const hardware_catalog &catalog = get_hardware_catalog();
    cached *entry = nullptr;
    while (std::getline(in, line)) {
        const std::vector<std::string> f = split_fields(line);
        if (f[0] == "family" && f.size() == 3) {
            entry = &cache[f[1]];
            *entry = {};
            entry->key = f[2];
        } else if (entry && f[0] == "stamp" && f.size() == 3) {
            entry->stamps.push_back({f[2], std::strtoll(f[1].c_str(), nullptr, 10)});
        } else if (entry && f[0] == "game" && f.size() == 7) {
            const core_mode_description *mode = catalog.find_core_mode(catalog_id{f[1]});
            if (!mode) { // a model this build lacks: the system walked again
                entry->key.clear();
                continue;
            }
            entry->games.push_back({f[3], f[4], f[5], mode->system, f[2] == "1", f[6]});
        }
    }
}

void library_scanner::save_cache() {
    cache_dirty = false;
    if (cache_path.empty()) return;
    const hardware_catalog &catalog = get_hardware_catalog();
    std::ostringstream out;
    out << cache_magic << '\n';
    for (const auto &[id, entry] : cache) {
        out << "family\t" << escape(id) << '\t' << escape(entry.key) << '\n';
        for (const stamp &s : entry.stamps) out << "stamp\t" << s.time << '\t' << escape(s.path) << '\n';
        for (const library_entry &g : entry.games) {
            const core_mode_description *mode = catalog.find_core_mode(g.system);
            out << "game\t" << escape(mode ? mode->id.value : std::string_view{}) << '\t' << (g.machine ? 1 : 0) << '\t'
                << escape(g.label) << '\t' << escape(g.path) << '\t' << escape(g.detail) << '\t' << escape(g.key) << '\n';
        }
    }
    // Written beside it, then over it: a quit halfway leaves the last whole file.
    std::error_code ec;
    fs::create_directories(fs::path(cache_path).parent_path(), ec);
    const std::string temp = cache_path + ".new";
    {
        std::ofstream file(temp, std::ios::binary | std::ios::trunc);
        if (!file) return;
        const std::string text = out.str();
        file.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!file) return;
    }
    fs::rename(temp, cache_path, ec);
}
