#include "engine.hpp"

#include <android/log.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <cstring>
#include <fstream>
#include <sstream>

#include "support/bnm_all.hpp"
#include "bindings/bindings.hpp"

#define TAG "UnityLua"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

namespace ule {

#define _ULE_STR2(x) #x
#define _ULE_STR(x) _ULE_STR2(x)

static const char* UnityTargetDesc() {
#if UNITY_VER == 231
    return "Unity 2022.2 - 6000.x";
#elif UNITY_VER == 213
    return "Unity 2021.3.x";
#elif UNITY_VER == 203
    return "Unity 2019.4 - 2020.3";
#elif UNITY_VER == 184
    return "Unity 2018.1 - 2018.4";
#else
    return "UNITY_VER=" _ULE_STR(UNITY_VER);
#endif
}

Engine& Engine::Get() {
    static Engine e;
    return e;
}

// ---------------------------------------------------------------------------
// LuaObject: GC-handle RAII (see engine.hpp for the v1.1 crash-fix notes)
// ---------------------------------------------------------------------------

// Pointer-sized GC handles (Unity 6 / 6000.x Il2CppGCHandle is uintptr_t;
// see support/il2cpp_api.hpp).
static uintptr_t NewHandleOn(il2cpp::Il2CppObject* o) {
    if (!o || !il2cpp::api.gchandle_new) return 0;
    return il2cpp::api.gchandle_new(o, 0);
}

static il2cpp::Il2CppObject* TargetOf(const LuaObject& lo) {
    if (lo.obj) return lo.obj;
    if (lo.handle && il2cpp::api.gchandle_get_target)
        return il2cpp::api.gchandle_get_target(lo.handle);
    return nullptr;
}

LuaObject::LuaObject(il2cpp::Il2CppObject* o) : obj(o), handle(NewHandleOn(o)) {}

LuaObject::LuaObject(const LuaObject& other)
    : obj(TargetOf(other)), handle(NewHandleOn(obj)) {}

LuaObject& LuaObject::operator=(const LuaObject& other) {
    if (this != &other) {
        il2cpp::Il2CppObject* t = TargetOf(other);
        uintptr_t h = NewHandleOn(t);
        if (handle && il2cpp::api.gchandle_free) il2cpp::api.gchandle_free(handle);
        obj = t;
        handle = h;
    }
    return *this;
}

LuaObject::LuaObject(LuaObject&& other) noexcept
    : obj(other.obj), handle(other.handle) {
    other.obj = nullptr;
    other.handle = 0;
}

LuaObject& LuaObject::operator=(LuaObject&& other) noexcept {
    if (this != &other) {
        if (handle && il2cpp::api.gchandle_free) il2cpp::api.gchandle_free(handle);
        obj = other.obj;
        handle = other.handle;
        other.obj = nullptr;
        other.handle = 0;
    }
    return *this;
}

LuaObject::~LuaObject() {
    if (handle && il2cpp::api.gchandle_free) il2cpp::api.gchandle_free(handle);
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

void Engine::Start() {
    Engine& e = Engine::Get();

    e.packageName = ResolvePackageName();
    LOGI("[engine] host package: %s", e.packageName.c_str());
    e.detectedUnityVersion = DetectUnityVersion();
    if (!e.detectedUnityVersion.empty())
        LOGI("[engine] Unity version: %s (build target: %s)",
             e.detectedUnityVersion.c_str(), UnityTargetDesc());

    EnsureDirectories();

    {
        std::lock_guard<std::recursive_mutex> g(e.luaMutex);
        e.InitLua();
        e.RunInitScript();
    }
    e.ready.store(true);
    LOGI("[engine] UnityLua %s ready", ULE_VERSION);
}

void Engine::InitLua() {
    lua = std::make_unique<sol::state>();
    sol::state& s = *lua;

    s.open_libraries(sol::lib::base, sol::lib::package, sol::lib::string,
                     sol::lib::table, sol::lib::math, sol::lib::os,
                     sol::lib::coroutine, sol::lib::utf8);

    // scripts can require() sibling modules
    if (!scriptsDir.empty()) {
        std::string p = scriptsDir + "/?.lua;" + scriptsDir + "/?/init.lua";
        s["package"]["path"] = p;
        s["package"]["cpath"] = "";
    }

    s.add_package_loader([](lua_State* L) -> int {
        // custom searcher that throws readable errors for missing files
        const char* name = luaL_checkstring(L, 1);
        std::string file = Engine::Get().scriptsDir + "/" + name + ".lua";
        FILE* f = fopen(file.c_str(), "rb");
        if (!f) {
            lua_pushfstring(L, "\n\tno module '%s' in scripts directory", name);
            return 1;
        }
        fclose(f);
        std::string src = ReadFileToString(file);
        luaL_loadbuffer(L, src.c_str(), src.size(), ("@" + file).c_str());
        return 1;
    });

    // print -> logcat (INFO); the full multi-arg version is installed by bindings
    s.set_function("print", [](sol::this_state ts) {
        __android_log_print(ANDROID_LOG_INFO, TAG, "%s", "");
    });

    ule::bindings::OpenAll(s);
}

void Engine::CloseLua() {
    // Lua finalizers (__gc) may free il2cpp GC handles; that is safe on this
    // thread because it is attached to the il2cpp runtime.
    lua.reset();
}

void Engine::RunInitScript() {
    std::string initPath = FindInitLua();
    if (initPath.empty()) {
        LOGW("[engine] no init.lua found yet (searched %zu directories); "
             "the engine keeps watching. Create /sdcard/Android/data/%s/files/scripts/init.lua",
             scriptCandidates.size(), packageName.c_str());
        return;
    }
    LOGI("[engine] running %s", initPath.c_str());
    std::string src = ReadFileToString(initPath);
    if (src.empty()) {
        LOGW("[engine] init.lua is empty or unreadable");
        return;
    }
    sol::state& s = *lua;
    try {
        s.safe_script(src, initPath, sol::load_mode::text);
        LOGI("[engine] init.lua finished");
    } catch (const sol::error& err) {
        LOGE("[engine] init.lua error:\n%s", err.what());
    }
}

void Engine::ReloadLuaWorld() {
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    if (!lua) return;

    LOGI("[engine] reloading Lua world...");
    reloading.store(true);
    DeactivateAllHooks();
    CloseLua();
    InitLua();
    RunInitScript();
    reloading.store(false);
    LOGI("[engine] reload complete (%zu active hooks)", HookCount());
}

// ---------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------

uint64_t Engine::InstallLuaHook(const BNM::MethodBase& method, sol::function callback) {
    if (!method.IsValid())
        throw std::runtime_error("cannot hook: dead method reference");
    il2cpp::MethodInfo* info = method.GetInfo();
    if (!info || !info->methodPointer)
        throw std::runtime_error("cannot hook: method has no compiled code");

    void* target = (void*) info->methodPointer;

    HookData* hd = nullptr;
    auto it = hooksByTarget.find(target);
    if (it != hooksByTarget.end()) {
        hd = it->second;
        if (hd->active.load())
            throw std::runtime_error(
                "method already hooked (call unhook() on the previous handle first): " +
                std::string(PrettySignature(info)));
        // re-arm an existing (soft-unhooked) hook: re-enable the GlossHook
        // entry; the closure/cif stay valid
        HookEnableGloss(hd);
    } else {
        // classify signature (throws with a friendly message)
        SigInfo sig = ClassifyMethod(info);

        hd = new HookData();
        hd->id = nextHookId++;
        hd->target = target;
        hd->sig = sig;

        std::string what = PrettySignature(info);
        if (!InstallHook(hd, what)) {
            delete hd;
            throw std::runtime_error("hook installation failed: " + what);
        }
        hooksByTarget[target] = hd;
        hooksById[hd->id] = hd;
    }

    // store the callback in the live Lua registry
    lua_State* L = lua->lua_state();
    callback.push(L);
    hd->callbackRef = luaL_ref(L, LUA_REGISTRYINDEX);
    hd->ctxRef = LUA_NOREF;   // any old ref died with the previous state
    hd->active.store(true);

    LOGI("[hook] #%llu %s", (unsigned long long) hd->id,
         PrettySignature(info).c_str());
    return hd->id;
}

bool Engine::UnhookById(uint64_t id) {
    auto it = hooksById.find(id);
    if (it == hooksById.end()) return false;
    HookData* hd = it->second;
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    if (hd->callbackRef != LUA_NOREF && lua) {
        luaL_unref(lua->lua_state(), LUA_REGISTRYINDEX, hd->callbackRef);
    }
    hd->callbackRef = LUA_NOREF;
    hd->active.store(false);      // bridge fast-path: forward via trampoline
    HookDisableGloss(hd);         // restore the original flow at hook level
    return true;
}

HookData* Engine::HookById(uint64_t id) {
    auto it = hooksById.find(id);
    return it == hooksById.end() ? nullptr : it->second;
}

void Engine::DeactivateAllHooks() {
    // Soft-off only (no GlossHookDisable): the Lua world is being torn down
    // on the watcher thread while game threads may be mid-flight inside the
    // closures; they observe active == false and forward through the
    // trampoline untouched.
    for (auto& [_, hd] : hooksByTarget) {
        hd->active.store(false);
        hd->callbackRef = LUA_NOREF;  // refs die with the closing state
    }
}

size_t Engine::HookCount() {
    size_t n = 0;
    for (auto& [_, hd] : hooksByTarget) if (hd->active.load()) ++n;
    return n;
}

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
// Watch loop (runs on the bootstrap/watcher thread)
// ---------------------------------------------------------------------------

struct FileStamp {
    bool exists{false};
    int64_t mtime{0};
    int64_t size{0};
    bool operator!=(const FileStamp& o) const {
        return exists != o.exists || mtime != o.mtime || size != o.size;
    }
};

static FileStamp StampFile(const std::string& path) {
    struct stat st{};
    FileStamp fs;
    if (stat(path.c_str(), &st) == 0) {
        fs.exists = true;
        fs.mtime = (int64_t) st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
        fs.size = (int64_t) st.st_size;
    }
    return fs;
}

void Engine::WatchLoop() {
    Engine& e = Engine::Get();

    // stamps of every candidate init.lua
    std::vector<FileStamp> stamps(e.scriptCandidates.size());
    for (size_t i = 0; i < e.scriptCandidates.size(); ++i)
        stamps[i] = StampFile(e.scriptCandidates[i] + "/init.lua");

    // last state we executed (empty string => nothing executed yet)
    bool ranAny = false;
    std::vector<FileStamp> executed = stamps;

    FileStamp pending;                  // debounce candidate
    std::string pendingPath;
    int pendingChecks = 0;

    while (true) {
        usleep(400 * 1000);

        // deferred reload (requested from inside Lua)
        if (e.pendingReload.exchange(false)) {
            e.ReloadLuaWorld();
            for (size_t i = 0; i < e.scriptCandidates.size(); ++i)
                executed[i] = StampFile(e.scriptCandidates[i] + "/init.lua");
            ranAny = true;
            pendingChecks = 0;
            continue;
        }

        // re-run directory creation attempts until scripts show up
        if (!ranAny) EnsureDirectories();

        // check every candidate for a changed init.lua
        bool changed = false;
        std::string changedPath;
        for (size_t i = 0; i < e.scriptCandidates.size(); ++i) {
            FileStamp now = StampFile(e.scriptCandidates[i] + "/init.lua");
            if (now != stamps[i]) {
                stamps[i] = now;
                if (now.exists && (!ranAny || now != executed[i])) {
                    changed = true;
                    changedPath = e.scriptCandidates[i] + "/init.lua";
                }
            }
            // first-time discovery after start
            if (!ranAny && now.exists && executed[i].exists == false) {
                changed = true;
                changedPath = e.scriptCandidates[i] + "/init.lua";
            }
        }

        if (changed) {
            if (pendingPath != changedPath) {
                pendingPath = changedPath;
                pendingChecks = 0;
            }
            pending = StampFile(pendingPath);
            pendingChecks++;
            if (pendingChecks >= 2) {   // ~0.8s stable -> fire
                LOGI("[engine] change detected: %s", pendingPath.c_str());
                if (!ranAny) {
                    std::lock_guard<std::recursive_mutex> g(e.luaMutex);
                    e.RunInitScript();
                } else {
                    e.ReloadLuaWorld();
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

    std::string externalBase =
        "/sdcard/Android/data/" + e.packageName + "/files/unitylua-locked";
    (void) externalBase;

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

} // namespace ule
