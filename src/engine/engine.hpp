// ---------------------------------------------------------------------------
// Engine: Lua state lifecycle, hot reload, hook management.
// ---------------------------------------------------------------------------
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <sol/sol.hpp>

#include "support/types.hpp"
#include "support/bridges.hpp"
#include "support/il2cpp_api.hpp"
#include "support/signature.hpp"
#include "support/bnm_all.hpp"

namespace ule {

// BNM reflection wrappers exposed to Lua (see bindings/reflection.cpp).
struct LuaClass  { BNM::Class c{}; };
struct LuaMethod { BNM::MethodBase m{}; SigInfo sig{}; bool sigOk{false}; };
struct LuaField  { BNM::FieldBase f{}; ParamSig sig{}; bool sigOk{false}; };

// GC-handle wrapper around an Il2CppObject reference.
struct LuaObject {
    il2cpp::Il2CppObject* obj{};
    uint32_t handle{};       // strong GC handle; 0 when not owning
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
    uint64_t InstallLuaHook(const BNM::MethodBase& method, sol::function callback);
    bool UnhookById(uint64_t id);
    void DeactivateAllHooks();
    size_t HookCount();

    // hook introspection (for Lua-side hooks() / handles)
    HookData* HookById(uint64_t id);
    const std::unordered_map<uint64_t, HookData*>& HooksById() { return hooksById; }

    // implemented in bindings/hooking.cpp (uses the accessors above)

    // --- deferred work -------------------------------------------------------
    std::atomic<bool> pendingReload{false};

public:
    Engine() = default;
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

private:
    friend struct EngineAccess;   // lets RunHookCallback reach internals

    std::unique_ptr<sol::state> lua;
    std::recursive_mutex luaMutex;      // serializes ALL Lua execution
    std::atomic<bool> ready{false};
    std::atomic<bool> reloading{false};

    std::unordered_map<void*, HookData*> hooksByTarget;
    std::unordered_map<uint64_t, HookData*> hooksById;
    uint64_t nextHookId{1};
};

// implemented in bindings/hooking.cpp; never throws
HookOutcome RunHookCallback(HookData* hd, Variant* args, size_t argc);

// --- package / environment --------------------------------------------------
std::string ResolvePackageName();
std::string DetectUnityVersion();

// --- script loading ----------------------------------------------------------
bool EnsureDirectories();
std::string FindInitLua();
std::string ReadFileToString(const std::string& path);

} // namespace ule
