// ---------------------------------------------------------------------------
// Watcher thread: init.lua discovery + hot reload, host environment
// resolution (package name / Unity version) and script directory management.
// ---------------------------------------------------------------------------
#include "engine.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstring>
#include <fstream>
#include <sstream>
#include <unordered_map>

#include "support/bnm_all.hpp"
#include "support/log.hpp"

namespace ule {

// ---------------------------------------------------------------------------
// Package name & Unity version
// ---------------------------------------------------------------------------

std::string ResolvePackageName() {
    // 1. explicit override file (root / debugging convenience)
    {
        std::string ov = ReadFileToString("/data/local/tmp/unitylua.package");
        if (!ov.empty()) {
            ov.erase(ov.find_last_not_of(" \t\r\n") + 1);
            return ov;
        }
    }
    // 2. process command line (argv[0] is the package name on Android)
    {
        FILE* f = fopen("/proc/self/cmdline", "rb");
        if (f) {
            char buf[256] = {0};
            size_t n = fread(buf, 1, sizeof(buf) - 1, f);
            fclose(f);
            if (n > 0) {
                std::string pkg(buf);
                auto colon = pkg.find(':');
                if (colon != std::string::npos) pkg = pkg.substr(0, colon);
                if (!pkg.empty()) return pkg;
            }
        }
    }
    // 3. ask the game itself
    {
        BNM::Class app = BNM::Class("UnityEngine", "Application");
        if (app) {
            BNM::MethodBase m = app.GetMethod("get_identifier", 0);
            if (m.IsValid()) {
                auto s = m.cast<il2cpp::Il2CppString*>()();
                std::string v = il2cpp::ToUtf8(s);
                if (!v.empty()) return v;
            }
        }
    }
    return "unknown";
}

std::string DetectUnityVersion() {
    static std::string cached;
    if (!cached.empty()) return cached;
    BNM::Class app = BNM::Class("UnityEngine", "Application");
    if (app) {
        BNM::MethodBase m = app.GetMethod("get_version", 0);
        if (m.IsValid()) {
            auto s = m.cast<il2cpp::Il2CppString*>()();
            cached = il2cpp::ToUtf8(s);
        }
    }
    return cached;
}

// ---------------------------------------------------------------------------
// Files & directories
// ---------------------------------------------------------------------------

std::string ReadFileToString(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static void MkdirP(const std::string& path) {
    std::string cur;
    size_t pos = 0;
    while ((pos = path.find('/', pos + 1)) != std::string::npos) {
        cur = path.substr(0, pos);
        if (cur.empty()) continue;
        mkdir(cur.c_str(), 0770);
    }
    mkdir(path.c_str(), 0770);
}

bool EnsureDirectories() {
    Engine& e = Engine::Get();
    if (e.packageName.empty() || e.packageName == "unknown") return false;

    // primary (spec): /sdcard/Android/data/<pkg>/files/scripts
    std::string external = "/sdcard/Android/data/" + e.packageName + "/files/scripts";
    std::string external2 =
        "/storage/emulated/0/Android/data/" + e.packageName + "/files/scripts";
    std::string internal =
        "/data/data/" + e.packageName + "/files/scripts";

    MkdirP("/sdcard/Android/data/" + e.packageName + "/files");
    MkdirP(external);
    MkdirP(external2);
    MkdirP(internal);

    // pick the primary working directory (first that exists / is writable)
    struct stat st{};
    if (stat(external.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        e.scriptsDir = external;
    } else if (stat(external2.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        e.scriptsDir = external2;
    } else if (stat(internal.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        e.scriptsDir = internal;
    }

    e.scriptCandidates = {external, external2, internal};
    return !e.scriptsDir.empty();
}

std::string FindInitLua() {
    Engine& e = Engine::Get();
    for (auto& dir : e.scriptCandidates) {
        std::string p = dir + "/init.lua";
        struct stat st{};
        if (stat(p.c_str(), &st) == 0) return p;
    }
    return {};
}

// ---------------------------------------------------------------------------
// Watch loop (runs on the bootstrap/watcher thread)
//
// v1.3: once a world is running, the watcher covers EVERY .lua file under the
// active scriptsDir - including require()'d modules - not just init.lua. Any
// creation, modification or deletion reloads the whole Lua world (scripts
// share state, so partial reloads are not safe).
//
// The loop also drives the degraded dispatcher tick (when no frame driver is
// running) and retries the frame driver start.
// ---------------------------------------------------------------------------

namespace {

struct FileStamp {
    bool exists{false};
    int64_t mtime{0};
    int64_t size{0};
    bool operator!=(const FileStamp& o) const {
        return exists != o.exists || mtime != o.mtime || size != o.size;
    }
};

FileStamp StampFile(const std::string& path) {
    struct stat st{};
    FileStamp fs;
    if (stat(path.c_str(), &st) == 0) {
        fs.exists = true;
        fs.mtime = (int64_t) st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
        fs.size = (int64_t) st.st_size;
    }
    return fs;
}

// Recursively collect every .lua file under `dir` (require()'d modules can
// live in subdirectories via package.path). Bounded: depth 8, 1024 files.
void CollectLuaFiles(const std::string& dir, int depth,
                     std::unordered_map<std::string, FileStamp>& out) {
    if (depth > 8 || out.size() > 1024) return;
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] == '.') continue;            // hidden / . / ..
        std::string full = dir + "/" + e->d_name;
        struct stat st{};
        if (stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            CollectLuaFiles(full, depth + 1, out);
        } else if (S_ISREG(st.st_mode)) {
            size_t n = strlen(e->d_name);
            if (n > 4 && strcmp(e->d_name + n - 4, ".lua") == 0)
                out[full] = StampFile(full);
        }
    }
    closedir(d);
}

} // namespace

void Engine::WatchLoop() {
    Engine& e = Engine::Get();

    // stamps of every candidate init.lua (first-run discovery)
    std::vector<FileStamp> stamps(e.scriptCandidates.size());
    for (size_t i = 0; i < e.scriptCandidates.size(); ++i)
        stamps[i] = StampFile(e.scriptCandidates[i] + "/init.lua");

    // last state we executed (empty string => nothing executed yet)
    bool ranAny = false;
    std::vector<FileStamp> executed = stamps;

    std::string pendingPath;         // debounce candidate
    int pendingChecks = 0;

    // full-directory watch state (from the second run on)
    std::unordered_map<std::string, FileStamp> watched;
    bool watchedSeeded = false;

    int tick = 0;
    const int kTickUs = 400 * 1000;

    while (true) {
        usleep(kTickUs);
        ++tick;

        // deferred reload (requested from inside Lua)
        if (e.pendingReload.exchange(false)) {
            e.ReloadLuaWorld();
            for (size_t i = 0; i < e.scriptCandidates.size(); ++i)
                executed[i] = StampFile(e.scriptCandidates[i] + "/init.lua");
            watched.clear();
            watchedSeeded = false;
            ranAny = true;
            pendingChecks = 0;
            continue;
        }

        // re-run directory creation attempts until scripts show up
        if (!ranAny) EnsureDirectories();

        // degraded dispatcher + driver retry (cheap no-ops when idle)
        if (e.IsReady() && !e.IsReloading()) {
            if (!e.HasFrameDriver()) e.RunDegradedDispatchTick();
            if (tick % 5 == 0) e.RetryDriverStart();
        }

        bool changed = false;
        std::string changedPath;

        if (!ranAny) {
            // first-run discovery: wait for a stable init.lua in any candidate
            for (size_t i = 0; i < e.scriptCandidates.size(); ++i) {
                FileStamp now = StampFile(e.scriptCandidates[i] + "/init.lua");
                if (now != stamps[i]) {
                    stamps[i] = now;
                    if (now.exists && (!ranAny || now != executed[i])) {
                        changed = true;
                        changedPath = e.scriptCandidates[i] + "/init.lua";
                    }
                }
                if (!ranAny && now.exists && executed[i].exists == false) {
                    changed = true;
                    changedPath = e.scriptCandidates[i] + "/init.lua";
                }
            }
        } else {
            // steady state: ANY .lua file under the scripts dir (modules,
            // subdirectories) + the candidate init.lua files
            if (!watchedSeeded) {
                if (!e.scriptsDir.empty()) {
                    CollectLuaFiles(e.scriptsDir, 0, watched);
                    watchedSeeded = !watched.empty();
                }
                for (size_t i = 0; i < e.scriptCandidates.size(); ++i) {
                    std::string p = e.scriptCandidates[i] + "/init.lua";
                    if (watched.find(p) == watched.end())
                        watched[p] = StampFile(p);
                }
                // never treat the seed itself as a change
                pendingChecks = 0;
            } else {
                std::unordered_map<std::string, FileStamp> now;
                if (!e.scriptsDir.empty()) CollectLuaFiles(e.scriptsDir, 0, now);
                for (size_t i = 0; i < e.scriptCandidates.size(); ++i) {
                    std::string p = e.scriptCandidates[i] + "/init.lua";
                    if (now.find(p) == now.end()) now[p] = StampFile(p);
                }
                for (auto& [path, stamp] : now) {
                    auto prev = watched.find(path);
                    if (prev == watched.end()) {
                        changed = true;                 // new file (module added)
                        changedPath = path;
                    } else if (prev->second != stamp) {
                        changed = true;                 // modified
                        changedPath = path;
                    }
                }
                for (auto& [path, stamp] : watched) {
                    if (now.find(path) == now.end()) {
                        changed = true;                 // deleted
                        changedPath = path;
                    }
                }
                watched.swap(now);
                // any candidate init.lua that reappeared also counts
                for (size_t i = 0; i < e.scriptCandidates.size(); ++i) {
                    std::string p = e.scriptCandidates[i] + "/init.lua";
                    FileStamp fs = StampFile(p);
                    if (fs.exists && fs != executed[i]) {
                        changed = true;
                        changedPath = p;
                    }
                }
            }
        }

        if (changed) {
            if (pendingPath != changedPath) {
                pendingPath = changedPath;
                pendingChecks = 0;
            }
            ++pendingChecks;
            if (pendingChecks >= 2) {   // ~0.8s stable -> fire
                LOGI("[engine] change detected: %s", pendingPath.c_str());
                if (!ranAny) {
                    std::lock_guard<std::recursive_mutex> g(e.luaMutex);
                    e.RunInitScript();
                    // rebuild the full-directory watch from scratch
                    watched.clear();
                    watchedSeeded = false;
                } else {
                    e.ReloadLuaWorld();
                    watched.clear();
                    watchedSeeded = false;
                }
                for (size_t i = 0; i < e.scriptCandidates.size(); ++i)
                    executed[i] = StampFile(e.scriptCandidates[i] + "/init.lua");
                ranAny = true;
                pendingChecks = 0;
            }
        } else {
            pendingChecks = 0;
        }
    }
}

} // namespace ule
