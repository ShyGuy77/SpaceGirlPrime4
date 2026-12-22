// Custom ZA Recomp: non-invasive rolling snapshots of the existing save files.
// This NEVER asks the game to save; it copies only complete, stable on-disk state.
// Built as a separate C++ source to keep file-copy logic independent of the UI.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace {
constexpr uint64_t HASH_BASIS = 14695981039346656037ULL;
constexpr uint64_t HASH_PRIME = 1099511628211ULL;
constexpr int KEEP_SNAPSHOTS = 3;
constexpr int SPACING_SECONDS = 300;  // five minutes between retained history points

struct Snapshot { std::string name; time_t time; };
static std::atomic<bool> active{false};
static pthread_t thread_id;

static bool dir_exists(const std::string &path) {
    struct stat s;
    return stat(path.c_str(), &s) == 0 && S_ISDIR(s.st_mode);
}
static bool file_exists(const std::string &path) {
    struct stat s;
    return stat(path.c_str(), &s) == 0 && S_ISREG(s.st_mode) && s.st_size > 0;
}
static std::vector<std::string> contents(const std::string &path, bool &ok) {
    std::vector<std::string> names;
    DIR *d = opendir(path.c_str());
    if (!d) { ok = false; return names; }
    while (struct dirent *e = readdir(d)) {
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) names.emplace_back(e->d_name);
    }
    closedir(d);
    std::sort(names.begin(), names.end());
    return names;
}
static void feed(uint64_t &hash, const void *data, size_t bytes) {
    const auto *p = static_cast<const unsigned char *>(data);
    for (size_t i = 0; i < bytes; i++) hash = (hash ^ p[i]) * HASH_PRIME;
}
static bool hash_files(const std::string &path, uint64_t &hash) {
    bool ok = true;
    auto names = contents(path, ok);
    if (!ok) return false;
    for (const auto &name : names) {
        std::string full = path + "/" + name;
        struct stat s;
        if (stat(full.c_str(), &s) != 0) return false;
        feed(hash, name.c_str(), name.size() + 1);
        const char tag = S_ISDIR(s.st_mode) ? 'd' : 'f';
        feed(hash, &tag, 1);
        if (S_ISDIR(s.st_mode)) {
            if (!hash_files(full, hash)) return false;
        } else if (S_ISREG(s.st_mode)) {
            FILE *f = fopen(full.c_str(), "rb");
            if (!f) return false;
            unsigned char buf[65536];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), f)) != 0) feed(hash, buf, n);
            bool read_ok = !ferror(f);
            fclose(f);
            if (!read_ok) return false;
        } else return false;  // no devices, links or special files in backups
    }
    return true;
}
static bool fingerprint(const std::string &path, uint64_t &hash) {
    if (!file_exists(path + "/main")) return false;
    hash = HASH_BASIS;
    return hash_files(path, hash);
}
static bool copy_tree(const std::string &from, const std::string &to) {
    #if defined(_WIN32)
    if (mkdir(to.c_str()) != 0) return false; // Windows CRT uses one argument
#else
    if (mkdir(to.c_str(), 0755) != 0) return false; // POSIX uses mode argument
#endif
    bool ok = true;
    auto names = contents(from, ok);
    if (!ok) return false;
    for (const auto &name : names) {
        std::string a = from + "/" + name, b = to + "/" + name;
        struct stat s;
        if (stat(a.c_str(), &s) != 0) return false;
        if (S_ISDIR(s.st_mode)) { if (!copy_tree(a, b)) return false; }
        else if (S_ISREG(s.st_mode)) {
            FILE *in = fopen(a.c_str(), "rb");
            FILE *out = in ? fopen(b.c_str(), "wb") : nullptr;
            if (!in || !out) {
                if (in) fclose(in);
                if (out) fclose(out);
                return false;
            }
            unsigned char buf[65536];
            size_t n;
            bool good = true;
            while ((n = fread(buf, 1, sizeof buf, in)) != 0)
                if (fwrite(buf, 1, n, out) != n) { good = false; break; }
            if (ferror(in)) good = false;
            fclose(in);
            if (fclose(out) != 0) good = false;
            if (!good) return false;
        } else return false;
    }
    return true;
}
static bool delete_tree(const std::string &path) {
    bool ok = true;
    auto names = contents(path, ok);
    if (!ok) return false;
    for (const auto &name : names) {
        std::string child = path + "/" + name;
        if (dir_exists(child)) ok = delete_tree(child) && ok;
        else ok = remove(child.c_str()) == 0 && ok;
    }
    return rmdir(path.c_str()) == 0 && ok;
}
static std::vector<Snapshot> snapshots() {
    std::vector<Snapshot> out;
    bool ok = true;
    auto names = contents("save", ok);
    if (!ok) return out;
    for (const auto &name : names) {
        int y, mon, day, h, min, sec;
        if (name.size() < 20 || name.compare(0, 5, "auto-") != 0 ||
            sscanf(name.c_str(), "auto-%4d%2d%2d-%2d%2d%2d", &y, &mon, &day, &h, &min, &sec) != 6 ||
            !dir_exists("save/" + name)) continue;
        struct tm tm = {};
        tm.tm_year = y - 1900; tm.tm_mon = mon - 1; tm.tm_mday = day;
        tm.tm_hour = h; tm.tm_min = min; tm.tm_sec = sec; tm.tm_isdst = -1;
        out.push_back({name, mktime(&tm)});
    }
    std::sort(out.begin(), out.end(), [](const Snapshot &a, const Snapshot &b) { return a.name > b.name; });
    return out;
}
static bool commit_snapshot(uint64_t expected) {
    // Independent, fixed staging area; never touch the live save or the game's own backups.
    const std::string stage = "save/.auto-pending";
    if (dir_exists(stage) && !delete_tree(stage)) return false;
    if (!copy_tree("save/save_0", stage)) {
        if (dir_exists(stage)) delete_tree(stage);
        return false;
    }
    uint64_t source_again, copied;
    bool valid = fingerprint("save/save_0", source_again) && fingerprint(stage, copied) &&
                 expected == source_again && expected == copied;
    if (!valid) {
        delete_tree(stage);
        fprintf(stderr, "[savewatch] save changed during snapshot; will retry\n");
        return false;
    }
    time_t now = time(nullptr);
    char stamp[48];
    strftime(stamp, sizeof(stamp), "auto-%Y%m%d-%H%M%S", localtime(&now));
    std::string name = stamp;
    for (int i = 2; dir_exists("save/" + name); i++) name = std::string(stamp) + "-" + std::to_string(i);
    if (rename(stage.c_str(), ("save/" + name).c_str()) != 0) {
        delete_tree(stage);
        fprintf(stderr, "[savewatch] could not commit snapshot\n");
        return false;
    }
    auto old = snapshots();
    // Rapid saves refresh the latest snapshot, rather than consuming all history slots.
    // Keep the previous snapshot as a separate recovery point only if >= 5 minutes old.
    if (old.size() > 1 && old[1].time > 0 && now - old[1].time < SPACING_SECONDS)
        if (!delete_tree("save/" + old[1].name)) fprintf(stderr, "[savewatch] could not prune recent snapshot\n");
    old = snapshots();
    for (size_t i = KEEP_SNAPSHOTS; i < old.size(); i++)
        if (!delete_tree("save/" + old[i].name)) fprintf(stderr, "[savewatch] could not prune old snapshot\n");
    fprintf(stderr, "[savewatch] snapshot %s saved (rolling history: up to 3)\n", name.c_str());
    return true;
}
static void *worker(void *) {
    uint64_t captured = 0, seen = 0;
    bool have_captured = false, have_seen = false;
    int stable = 0;
    auto existing = snapshots();
    if (!existing.empty()) have_captured = fingerprint("save/" + existing.front().name, captured);
    while (active.load()) {
        uint64_t now_hash;
        if (fingerprint("save/save_0", now_hash)) {
            if (have_seen && seen == now_hash) stable++;
            else { seen = now_hash; stable = 0; have_seen = true; }
            if (stable >= 2 && (!have_captured || now_hash != captured)) {
                if (commit_snapshot(now_hash)) { captured = now_hash; have_captured = true; }
            }
        } else { have_seen = false; stable = 0; }
        for (int i = 0; i < 10 && active.load(); i++) usleep(200000); // poll every ~2 seconds
    }
    return nullptr;
}
}

extern "C" void savewatch_start(int enabled) {
    if (!enabled) { fprintf(stderr, "[savewatch] off (MP4: LARECOMP_SAVEWATCH=1 turns it on)\n"); return; }
    if (const char *sd = getenv("LARECOMP_SAVE_DIR")) {
        if (*sd) { fprintf(stderr, "[savewatch] external save path: monitoring disabled for safety\n"); return; }
    }
    if (active.exchange(true)) return;
    if (pthread_create(&thread_id, nullptr, worker, nullptr) != 0) {
        active.store(false);
        fprintf(stderr, "[savewatch] could not start worker\n");
        return;
    }
    fprintf(stderr, "[savewatch] enabled; watch save/save_0, spacing 5m, keep 3\n");
}
extern "C" void savewatch_stop(void) {
    if (active.exchange(false)) pthread_join(thread_id, nullptr);
}
