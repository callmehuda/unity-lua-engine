// ---------------------------------------------------------------------------
// Engine core: LuaObject RAII, Lua state lifecycle and script execution.
// Hook bookkeeping lives in hook_registry.cpp; the hot-reload watch loop and
// environment resolution live in watcher.cpp.
// ---------------------------------------------------------------------------
#include "engine.hpp"

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <fstream>
#include <sstream>

#include "support/bnm_all.hpp"
#include "support/log.hpp"
#include "bindings/bindings.hpp"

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
                     sol::lib::io, sol::lib::coroutine, sol::lib::utf8);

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

    // placeholder print; the full multi-arg version is installed by bindings
    s.set_function("print", [](sol::this_state ts) {
        (void) ts;
        ule::log::WriteLine(ANDROID_LOG_INFO, "");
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
        // routed through the unified sink: logcat + open log file (if any)
        LOGE("[engine] init.lua error:\n%s", err.what());
    }
}

void Engine::ReloadLuaWorld() {
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    if (!lua) return;

    LOGI("[engine] reloading Lua world...");
    reloading.store(true);

    // 1) let scripts close sockets / timers / handles they own
    RunUnloadCallbacks();
    // their log listeners hold refs into the dying state: drop them all
    ule::log::ClearListeners();

    // 2) soft-off every hook (game threads forward via the trampoline)
    DeactivateAllHooks();

    // 3) dispatcher state: the refs die with the state
    {
        std::lock_guard<std::recursive_mutex> g2(luaMutex);
        updateHandlers.clear();
        mainQueue.clear();
        timers.clear();
        dueTimers.clear();
    }

    // 4) rebuild the world
    CloseLua();
    InitLua();
    ReactivateDriverAfterReload();   // the hidden driver object survived
    RunInitScript();
    reloading.store(false);
    LOGI("[engine] reload complete (%zu active hooks)", HookCount());
}

// Entry used by the ffi_bridge closure (dispatchMode) - declared as
// ule::RunDispatchTick() in ffi_bridge.cpp.
void RunDispatchTick() {
    Engine::Get().RunDispatchTick();
}

} // namespace ule
