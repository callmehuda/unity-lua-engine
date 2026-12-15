// ---------------------------------------------------------------------------
// Engine: Lua state lifecycle, hot reload, hook management.
// ---------------------------------------------------------------------------
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <sol/sol.hpp>

#include "support/types.hpp"
#include "support/ffi_bridge.hpp"
#include "support/il2cpp_api.hpp"
#include "support/signature.hpp"
#include "support/bnm_all.hpp"

namespace ule {

// BNM reflection wrappers exposed to Lua (see bindings/reflection.cpp).
struct LuaClass  { BNM::Class c{}; };
struct LuaMethod { BNM::MethodBase m{}; SigInfo sig{}; bool sigOk{false}; };
struct LuaField  { BNM::FieldBase f{}; ParamSig sig{}; bool sigOk{false}; };

// GC-handle wrapper around an Il2CppObject reference.
//
// SIGSEGV FIX (v1.1): this type used to have a destructor that freed the
// GC handle but implicit copy semantics - every copy shared the same handle,
// so the first destructor freed it and the second one (Lua GC) double-freed
// it inside libil2cpp (crash chain: UleBridge -> RunHookCallback ->
// MakeObject -> ~LuaObject -> libil2cpp.so). The rule set now:
//   * each copy owns its OWN freshly created handle on the same target
//   * moves transfer ownership (source is reset)
//   * destruction frees exactly one handle
struct LuaObject {
    il2cpp::Il2CppObject* obj{};
    // Strong GC handle; 0 when not owning. Pointer-sized so the 64-bit
    // Il2CppGCHandle values returned by Unity 6 (6000.x) runtimes on
    // arm64-v8a are not truncated; identical to the old 32-bit handles on
    // older Unity versions and armeabi-v7a.
    uintptr_t handle{};

    LuaObject() = default;
    explicit LuaObject(il2cpp::Il2CppObject* o);
    LuaObject(const LuaObject& other);
    LuaObject& operator=(const LuaObject& other);
    LuaObject(LuaObject&& other) noexcept;
    LuaObject& operator=(LuaObject&& other) noexcept;
    ~LuaObject();
};

// by-ref (out/ref) argument wrapper.
struct LuaRef {
    void* addr{};
    ParamSig elem{};
};

// hook handle handed to scripts.
struct LuaHookHandle { uint64_t id{}; };

class Engine {
public:
    static Engine& Get();

    // --- lifecycle (called from the bootstrap thread) ----------------------
    void Start();                       // after BNM/IL2CPP is ready
    void WatchLoop();                   // hot-reload + deferred work

    // --- Lua world ----------------------------------------------------------
    void InitLua();
    void CloseLua();
    void RunInitScript();
    void ReloadLuaWorld();              // close + re-init + re-run init.lua

    bool IsReady() const { return ready.load(); }
    bool IsReloading() const { return reloading.load(); }
    std::recursive_mutex& LuaMutex() { return luaMutex; }
    sol::state& Lua() { return *lua; }

    // --- environment --------------------------------------------------------
    std::string packageName;
    std::string scriptsDir;             // primary scripts directory
    std::vector<std::string> scriptCandidates;
    std::string detectedUnityVersion;

    // --- hooks ---------------------------------------------------------------
    // Installs (or re-arms) a hook. Returns the hook id, or throws a
    // std::runtime_error with a script-friendly message.
    // The instanceFilter overload only fires for the given receiver object
    // (used by the MonoBehaviour bridge); other instances of the same class
    // forward to the original untouched.
    uint64_t InstallLuaHook(const BNM::MethodBase& method, sol::function callback);
    uint64_t InstallLuaHook(const BNM::MethodBase& method, sol::function callback,
                            void* instanceFilter);
    // Trace-mode hook: no Lua callback; the closure logs the call flow, the
    // original's real arguments/return values and timing (see ffi_bridge.cpp).
    uint64_t InstallTraceHook(const BNM::MethodBase& method, const TraceOptions& opts);
    bool UnhookById(uint64_t id);
    void DeactivateAllHooks();
    size_t HookCount();

    // hook introspection (for Lua-side hooks() / handles)
    HookData* HookById(uint64_t id);
    const std::unordered_map<uint64_t, HookData*>& HooksById() { return hooksById; }

    // --- deferred work -------------------------------------------------------
    std::atomic<bool> pendingReload{false};

    // --- hot-reload cleanup ----------------------------------------------------
    // Lua.on_unload(fn): called (pcall-protected, watcher thread, Lua mutex
    // held) right before the Lua state is destroyed by a hot reload. Lets
    // scripts close sockets / timers / handles they own.
    void AddUnloadCallback(sol::function fn);
    void RunUnloadCallbacks();

    // --- main-thread dispatcher (frame driver) ----------------------------------
    // The driver hook (dispatchMode closure in ffi_bridge.cpp) calls
    // RunDispatchTick() once per frame on the Unity main thread:
    //   * flushes the Lua.run_on_main() queue
    //   * fires Lua.on_update() handlers
    //   * runs due Lua.after() timers
    // The watcher loop uses the degraded tick (main queue + timers only,
    // coarser cadence) while no frame driver is running.
    bool RequestDriverStart();
    void RunDispatchTick();
    void RunDegradedDispatchTick();
    // watcher-loop retry (the game may not be ready for AddComponent at
    // engine start; classes/scenes appear later)
    void RetryDriverStart();
    // registration entry points used by the Lua namespace bindings
    // (bindings/dispatch_binding.cpp); all under the Lua mutex.
    size_t AddUpdateHandler(sol::function fn);          // returns id (0 = failed)
    bool RemoveUpdateHandler(size_t id);
    void QueueMain(sol::function fn);
    uint64_t AddTimer(double seconds, sol::function fn); // returns timer id
    bool CancelTimer(uint64_t id);
    bool HasFrameDriver() const { return frameDriverRunning; }
    size_t UpdateHandlerCount();

public:
    Engine() = default;
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

private:
    std::unique_ptr<sol::state> lua;
    std::recursive_mutex luaMutex;      // serializes ALL Lua execution
    std::atomic<bool> ready{false};
    std::atomic<bool> reloading{false};

    std::unordered_map<void*, HookData*> hooksByTarget;
    std::unordered_map<uint64_t, HookData*> hooksById;
    uint64_t nextHookId{1};

    // hot-reload cleanup callbacks (registry refs into the live state)
    std::vector<int> unloadRefs;

    // dispatcher state (all guarded by luaMutex)
    struct UpdateHandler { size_t id; int ref; };
    std::vector<UpdateHandler> updateHandlers;
    size_t nextUpdateId{1};
    struct MainQueueItem { int ref; };
    std::vector<MainQueueItem> mainQueue;
    struct Timer {
        uint64_t id;
        std::chrono::steady_clock::time_point deadline;
        int ref;
    };
    std::vector<Timer> timers;
    std::vector<Timer> dueTimers;         // scratch buffer (avoids realloc)
    uint64_t nextTimerId{1};
    bool frameDriverRunning{false};
    bool driverStartFailed{false};        // logged once; retried by the watcher
    bool degradedTickWarned{false};

    // --- frame driver internals (dispatcher.cpp) --------------------------------
    // Install the dispatchMode hook for a borrowed class's lifecycle method.
    // Returns 0 on failure (message already logged).
    uint64_t InstallDispatchHook(const BNM::MethodBase& method, void* instance);
    void ReactivateDriverAfterReload();
    HookData* driverHook{};               // null until the first driver install
};

// implemented in bindings/hooking.cpp; declared in support/ffi_bridge.hpp

// --- package / environment --------------------------------------------------
std::string ResolvePackageName();
std::string DetectUnityVersion();

// --- script loading ----------------------------------------------------------
bool EnsureDirectories();
std::string FindInitLua();
std::string ReadFileToString(const std::string& path);

// --- borrowed MonoBehaviour classes (dispatcher.cpp) ---------------------------
// Used by the unity.component bridge (bindings/dispatch_binding.cpp):
// find a game script class to borrow as a MonoBehaviour host. `requested`
// may be "" (auto-pick); `avoid` names a class already borrowed (the frame
// driver's class) or is nullptr. Returns an invalid BNM::Class when nothing
// usable exists.
BNM::Class FindBorrowClass(std::string_view requested, const char* avoid);
// Class name of the active frame driver's borrow ("" when none).
std::string DriverClassName();

} // namespace ule
