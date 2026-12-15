// ---------------------------------------------------------------------------
// Hot-reload cleanup callbacks + main-thread dispatcher / frame driver.
//
// Frame driver concept
// --------------------
// IL2CPP AOT cannot create new MonoBehaviour types at runtime, so
// Lua.on_update() / Lua.after() / Lua.run_on_main() are driven by BORROWING
// an existing game script class: a MonoBehaviour-derived class from the
// game's own assemblies (picked automatically, see PickDriverClass) is
// attached to a hidden DontDestroyOnLoad GameObject. Its lifecycle methods
// are hooked with an instance filter, so
//   * our instance  -> the dispatcher tick runs (closure dispatchMode)
//   * other instances of the same class -> forwarded untouched
// The driver hook never runs Lua itself; the tick below runs the Lua
// handlers under the engine's Lua mutex.
//
// If no borrowable class exists (or AddComponent is not ready yet - common
// right after il2cpp_init), the watcher loop degrades to a coarse tick
// (main queue + timers only, ~400 ms) and retries the driver periodically.
// ---------------------------------------------------------------------------
#include "engine.hpp"

#include <cstring>

#include "support/bnm_all.hpp"
#include "support/log.hpp"
#include "../bindings/bindings.hpp"
#include "../bindings/common.hpp"
#include "../bindings/unity_core.hpp"

namespace ule {

using il2cpp::Il2CppObject;
using il2cpp::Il2CppClass;

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------

namespace {

// call a registry-protected function ref with no args (pcall)
void CallRefProtected(lua_State* L, int ref, const char* what) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
    if (lua_isfunction(L, -1)) {
        if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
            const char* err = lua_tostring(L, -1) ? lua_tostring(L, -1) : "?";
            LOGE("[dispatch] %s error: %s", what, err);
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
        LOGE("[dispatch] %s: stored ref is not a function", what);
    }
}

int StoreFunctionRef(lua_State* L, sol::function& fn) {
    fn.push(L);
    return luaL_ref(L, LUA_REGISTRYINDEX);
}

// ---------------------------------------------------------------------------
// Driver class picking
// ---------------------------------------------------------------------------

bool IsSystemImage(std::string_view name) {
    for (std::string_view p : {"mscorlib", "System", "System.", "Microsoft",
                               "netstandard", "Mono.", "I18N", "Accessibility",
                               "UnityEngine", "Unity", "mscorlib"}) {
        if (name.size() >= p.size() && name.substr(0, p.size()) == p) return true;
    }
    return false;
}

// Does `k` derive from `base` (parent chain walk)?
bool DerivesFrom(const il2cpp::Il2CppClass* k, const il2cpp::Il2CppClass* base) {
    while (k) {
        if (k == base) return true;
        k = k->parent;
    }
    return false;
}

constexpr unsigned kTypeAbstract = 0x00000080;   // TYPE_ATTRIBUTE_ABSTRACT

struct DriverCandidate {
    BNM::Class cls;
    BNM::MethodBase update;      // the method to hook
    int lifecycleCount;          // Start/FixedUpdate/OnGUI/OnDestroy present
    bool hasAwakeOrOnEnable;     // construction side-effect risk
};

// Score one class as a driver/component host. Returns false when unusable.
bool EvaluateCandidate(const BNM::Class& cls, DriverCandidate& out) {
    il2cpp::Il2CppClass* k = cls.GetClass();
    if (!k) return false;
    if (k->flags & kTypeAbstract) return false;             // cannot instantiate
    BNM::MethodBase update = cls.GetMethod("Update", 0);
    if (!update.IsValid() || !update.GetInfo() || !update.GetInfo()->methodPointer)
        return false;                                        // no compiled Update

    out.cls = cls;
    out.update = update;
    out.lifecycleCount = 0;
    for (const char* n : {"Start", "FixedUpdate", "OnGUI", "OnDestroy"})
        if (cls.GetMethod(n, 0).IsValid()) ++out.lifecycleCount;
    out.hasAwakeOrOnEnable =
        cls.GetMethod("Awake", 0).IsValid() || cls.GetMethod("OnEnable", 0).IsValid();
    return true;
}

// Pick a class to borrow. `requestedName` ("Namespace.Name", optional)
// forces a specific class; `avoid` names a class already in use by the driver
// (components must not share its hook target) - pass nullptr for none.
bool PickBorrowClass(std::string_view requestedName, const char* avoid, DriverCandidate& out) {
    BNM::Class mb("UnityEngine", "MonoBehaviour");
    if (!mb) return false;
    il2cpp::Il2CppClass* mbK = mb.GetClass();

    DriverCandidate best{};
    bool have = false;

    for (auto& img : BNM::Image::GetImages()) {
        il2cpp::Il2CppImage* info = img.GetInfo();
        if (!info || !info->name || IsSystemImage(info->name)) continue;
        for (auto& cls : img.GetClasses(/*includeInner*/ true)) {
            il2cpp::Il2CppClass* k = cls.GetClass();
            if (!k || !DerivesFrom(k, mbK)) continue;
            // explicit class= request: exact match only
            if (!requestedName.empty()) {
                if (bindings::ClassFullNameOf(cls) != requestedName) continue;
            }
            // avoid double-borrowing (one HookData per target address)
            if (avoid && cls.GetClass() &&
                bindings::ClassFullNameOf(cls) == avoid)
                continue;

            DriverCandidate c{};
            if (!EvaluateCandidate(cls, c)) continue;
            // heuristic ranking: no Awake/OnEnable first (least construction
            // side effects), then most lifecycle methods available
            bool better;
            if (!have) better = true;
            else if (c.hasAwakeOrOnEnable != best.hasAwakeOrOnEnable)
                better = !c.hasAwakeOrOnEnable;
            else better = c.lifecycleCount > best.lifecycleCount;
            if (better) { best = c; have = true; }
        }
    }
    if (!have) return false;
    out = best;
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// Exports for the unity.component bridge (bindings/dispatch_binding.cpp)
// ---------------------------------------------------------------------------

std::string s_driverClassName;   // the frame driver's borrow ("" when none)

BNM::Class FindBorrowClass(std::string_view requested, const char* avoid) {
    DriverCandidate c{};
    if (!PickBorrowClass(requested, avoid, c)) return {};
    return c.cls;
}

std::string DriverClassName() { return s_driverClassName; }

// ---------------------------------------------------------------------------
// Unload callbacks
// ---------------------------------------------------------------------------

void Engine::AddUnloadCallback(sol::function fn) {
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    if (!lua) throw std::runtime_error("no live Lua state");
    if (unloadRefs.size() >= 64)
        throw std::runtime_error("too many on_unload callbacks (max 64)");
    lua_State* L = lua->lua_state();
    fn.push(L);
    unloadRefs.push_back(luaL_ref(L, LUA_REGISTRYINDEX));
}

void Engine::RunUnloadCallbacks() {
    std::vector<int> refs;
    {
        std::lock_guard<std::recursive_mutex> g(luaMutex);
        refs.swap(unloadRefs);
        if (!lua || refs.empty()) return;
    }
    lua_State* L = lua->lua_state();
    LOGI("[engine] running %zu on_unload callback(s)", refs.size());
    for (int ref : refs) {
        CallRefProtected(L, ref, "on_unload");
        luaL_unref(L, LUA_REGISTRYINDEX, ref);
    }
}

// ---------------------------------------------------------------------------
// Frame driver install / reactivate
// ---------------------------------------------------------------------------

uint64_t Engine::InstallDispatchHook(const BNM::MethodBase& method, void* instance) {
    il2cpp::MethodInfo* info = method.GetInfo();
    if (!info || !info->methodPointer) return 0;
    void* target = (void*) info->methodPointer;

    auto it = hooksByTarget.find(target);
    if (it != hooksByTarget.end()) {
        HookData* existing = it->second;
        if (existing->active.load()) return 0;   // target busy (another borrow)
        // re-arm an inactive entry as the dispatcher
        existing->dispatchMode = true;
        existing->traceMode = false;
        existing->instanceFilter = instance;
        HookEnableGloss(existing);
        existing->active.store(true);
        return existing->id;
    }

    SigInfo sig = ClassifyMethod(info);   // may throw
    HookData* hd = new HookData();
    hd->id = nextHookId++;
    hd->target = target;
    hd->sig = sig;
    hd->retSig = ReturnSigOf(sig);
    hd->dispatchMode = true;
    hd->instanceFilter = instance;
    if (!InstallHook(hd, PrettySignature(info))) {
        delete hd;
        return 0;
    }
    hooksByTarget[target] = hd;
    hooksById[hd->id] = hd;
    hd->active.store(true);
    return hd->id;
}

// ---------------------------------------------------------------------------
// Frame driver start (borrow class -> hidden GO -> AddComponent -> hook)
// ---------------------------------------------------------------------------

namespace {

Il2CppObject* TypeObjectOf(il2cpp::Il2CppClass* k) {
    if (!k || !il2cpp::api.type_get_object) return nullptr;
    return il2cpp::api.type_get_object(&k->byval_arg);
}

} // namespace

bool Engine::RequestDriverStart() {
    if (frameDriverRunning || driverStartFailed) return frameDriverRunning;
    if (!lua) return false;
    std::lock_guard<std::recursive_mutex> g(luaMutex);

    DriverCandidate pick{};
    if (!PickBorrowClass("", /*avoid*/ nullptr, pick)) {
        LOGW("[driver] no borrowable MonoBehaviour class found; "
             "on_update will not fire and timers run_on_main degrade to the "
             "watcher cadence (~400ms). Pass class= to unity.component or "
             "report the game layout.");
        driverStartFailed = true;
        return false;
    }

    try {
        using il2cpp::Il2CppObject;
        BNM::Class goCls("UnityEngine", "GameObject");
        if (!goCls) { driverStartFailed = true; return false; }

        // hidden GameObject (named; DontDestroyOnLoad)
        Il2CppObject* go = il2cpp::api.object_new(goCls.GetClass());
        if (!go) { driverStartFailed = true; return false; }
        BNM::MethodBase goCtor = goCls.GetMethod(".ctor", 0);
        if (goCtor.IsValid()) {
            il2cpp::Il2CppException* exc = nullptr;
            il2cpp::api.runtime_invoke(goCtor.GetInfo(), go, nullptr, &exc);
            if (exc) { driverStartFailed = true; return false; }
        }
        // DontDestroyOnLoad
        BNM::Class objCls("UnityEngine", "Object");
        BNM::MethodBase ddl = objCls.GetMethod("DontDestroyOnLoad", 1);
        if (ddl.IsValid()) {
            sol::object arg = bindings::MakeObject(bindings::EngineLua(), go);
            bindings::UnityCall(bindings::EngineLua(), ddl, nullptr, 1, &arg);
        }

        // AddComponent(borrowed)
        BNM::MethodBase addC =
            bindings::FindMethodSmart(goCls, "AddComponent", 1, /*preferNonString*/ true);
        Il2CppObject* typeObj = TypeObjectOf(pick.cls.GetClass());
        if (!addC.IsValid() || !typeObj) { driverStartFailed = true; return false; }
        sol::object targ = bindings::MakeObject(bindings::EngineLua(), typeObj);
        sol::object comp = bindings::UnityCall(bindings::EngineLua(), addC, go, 1, &targ);
        Il2CppObject* instance =
            comp.is<LuaObject>() ? bindings::ObjectTarget(&comp.as<LuaObject>()) : nullptr;
        if (!instance) { driverStartFailed = true; return false; }

        uint64_t id = InstallDispatchHook(pick.update, instance);
        if (!id) { driverStartFailed = true; return false; }
        driverHook = HookById(id);
        frameDriverRunning = true;
        driverStartFailed = false;
        s_driverClassName = bindings::ClassFullNameOf(pick.cls);
        LOGI("[driver] frame driver installed: %s (instance %p) - "
             "Lua.on_update/after/run_on_main now tick per frame",
             bindings::ClassFullNameOf(pick.cls).c_str(), (void*) instance);
        return true;
    } catch (const std::exception& ex) {
        LOGW("[driver] start failed (%s); will retry from the watcher loop",
             ex.what());
        driverStartFailed = true;
        return false;
    }
}

void Engine::RetryDriverStart() {
    if (frameDriverRunning || !driverStartFailed) return;
    if (!lua) return;
    // only retry while something actually needs the main thread
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    if (updateHandlers.empty() && mainQueue.empty() && timers.empty()) return;
    driverStartFailed = false;      // let RequestDriverStart try again
    RequestDriverStart();
}

void Engine::ReactivateDriverAfterReload() {
    // called from ReloadLuaWorld once the new state is live
    if (!frameDriverRunning || !driverHook) return;
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    if (driverHook->active.load()) return;
    driverHook->dispatchMode = true;
    HookEnableGloss(driverHook);
    driverHook->active.store(true);
}

// ---------------------------------------------------------------------------
// Ticks
// ---------------------------------------------------------------------------

namespace {

constexpr size_t kMaxUpdateHandlers = 64;
constexpr size_t kMaxTimers = 256;

} // namespace

void Engine::RunDispatchTick() {
    if (!ready.load() || reloading.load()) return;
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    if (!lua) return;
    lua_State* L = lua->lua_state();

    // 1) main queue (Lua.run_on_main)
    if (!mainQueue.empty()) {
        std::vector<MainQueueItem> queue;
        queue.swap(mainQueue);
        for (auto& item : queue) {
            CallRefProtected(L, item.ref, "run_on_main");
            luaL_unref(L, LUA_REGISTRYINDEX, item.ref);
        }
    }

    // 2) due timers (Lua.after)
    if (!timers.empty()) {
        auto now = std::chrono::steady_clock::now();
        dueTimers.clear();
        for (auto it = timers.begin(); it != timers.end();) {
            if (it->deadline <= now) {
                dueTimers.push_back(*it);
                it = timers.erase(it);
            } else {
                ++it;
            }
        }
        for (auto& t : dueTimers) {
            CallRefProtected(L, t.ref, "after(timer)");
            luaL_unref(L, LUA_REGISTRYINDEX, t.ref);
        }
    }

    // 3) per-frame handlers (Lua.on_update)
    if (!updateHandlers.empty()) {
        // snapshot refs: a handler may unregister itself or others mid-tick
        std::vector<int> refs;
        refs.reserve(updateHandlers.size());
        for (auto& h : updateHandlers) refs.push_back(h.ref);
        for (int ref : refs) {
            // drop handlers removed since the snapshot was taken
            bool stillThere = false;
            for (auto& h : updateHandlers)
                if (h.ref == ref) { stillThere = true; break; }
            if (!stillThere) continue;
            CallRefProtected(L, ref, "on_update");
        }
    }
}

void Engine::RunDegradedDispatchTick() {
    // no frame driver: main queue + timers only (never on_update - its
    // semantics are per-frame)
    if (!ready.load() || reloading.load()) return;
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    if (!lua) return;
    lua_State* L = lua->lua_state();

    if (!mainQueue.empty()) {
        std::vector<MainQueueItem> queue;
        queue.swap(mainQueue);
        for (auto& item : queue) {
            CallRefProtected(L, item.ref, "run_on_main (degraded)");
            luaL_unref(L, LUA_REGISTRYINDEX, item.ref);
        }
    }
    if (!timers.empty()) {
        auto now = std::chrono::steady_clock::now();
        dueTimers.clear();
        for (auto it = timers.begin(); it != timers.end();) {
            if (it->deadline <= now) {
                dueTimers.push_back(*it);
                it = timers.erase(it);
            } else {
                ++it;
            }
        }
        for (auto& t : dueTimers) {
            CallRefProtected(L, t.ref, "after(timer, degraded)");
            luaL_unref(L, LUA_REGISTRYINDEX, t.ref);
        }
    }
}

// ---------------------------------------------------------------------------
// Registration entry points (Lua-facing, bindings/dispatch_binding.cpp)
// ---------------------------------------------------------------------------

size_t Engine::AddUpdateHandler(sol::function fn) {
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    if (!lua) return 0;
    if (updateHandlers.size() >= kMaxUpdateHandlers) {
        LOGW("[dispatch] too many on_update handlers (max %zu)",
             kMaxUpdateHandlers);
        return 0;
    }
    lua_State* L = lua->lua_state();
    UpdateHandler h;
    h.id = nextUpdateId++;
    h.ref = StoreFunctionRef(L, fn);
    updateHandlers.push_back(h);
    return h.id;
}

bool Engine::RemoveUpdateHandler(size_t id) {
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    if (!lua) return false;
    for (auto it = updateHandlers.begin(); it != updateHandlers.end(); ++it) {
        if (it->id == id) {
            luaL_unref(lua->lua_state(), LUA_REGISTRYINDEX, it->ref);
            updateHandlers.erase(it);
            return true;
        }
    }
    return false;
}

size_t Engine::UpdateHandlerCount() {
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    return updateHandlers.size();
}

void Engine::QueueMain(sol::function fn) {
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    if (!lua) return;
    if (mainQueue.size() >= 256) {
        LOGW("[dispatch] run_on_main queue overflow; dropping");
        return;
    }
    MainQueueItem item;
    item.ref = StoreFunctionRef(lua->lua_state(), fn);
    mainQueue.push_back(item);
}

uint64_t Engine::AddTimer(double seconds, sol::function fn) {
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    if (!lua) return 0;
    if (timers.size() >= kMaxTimers) {
        LOGW("[dispatch] too many pending timers (max %zu)", kMaxTimers);
        return 0;
    }
    Timer t;
    t.id = nextTimerId++;
    t.deadline = std::chrono::steady_clock::now() +
                 std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                     std::chrono::duration<double>(seconds));
    t.ref = StoreFunctionRef(lua->lua_state(), fn);
    timers.push_back(t);
    return t.id;
}

bool Engine::CancelTimer(uint64_t id) {
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    for (auto it = timers.begin(); it != timers.end(); ++it) {
        if (it->id == id) {
            if (lua) luaL_unref(lua->lua_state(), LUA_REGISTRYINDEX, it->ref);
            timers.erase(it);
            return true;
        }
    }
    return false;
}

} // namespace ule
