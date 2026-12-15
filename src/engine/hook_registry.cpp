// ---------------------------------------------------------------------------
// Hook registry: install / uninstall / introspection of runtime hooks
// (GlossHook + libffi closure lifecycle lives in support/ffi_bridge.cpp).
// ---------------------------------------------------------------------------
#include "engine.hpp"

#include <cstring>

#include "support/bnm_all.hpp"
#include "support/ffi_bridge.hpp"
#include "support/log.hpp"

namespace ule {

// Reset every Lua-state-dependent ref (the state they point into is gone).
static void ResetLuaRefs(HookData* hd) {
    hd->callbackRef = LUA_NOREF;
    hd->ctxRef = LUA_NOREF;
    hd->argsRef = LUA_NOREF;
    hd->valuesRef = LUA_NOREF;
    hd->dirtyRef = LUA_NOREF;
}

// ctx/args bookkeeping only (used after a fresh callbackRef was stored).
static void ResetLuaRefsExceptCallback(HookData* hd) {
    hd->ctxRef = LUA_NOREF;
    hd->argsRef = LUA_NOREF;
    hd->valuesRef = LUA_NOREF;
    hd->dirtyRef = LUA_NOREF;
}

uint64_t Engine::InstallLuaHook(const BNM::MethodBase& method, sol::function callback) {
    return InstallLuaHook(method, std::move(callback), nullptr);
}

uint64_t Engine::InstallLuaHook(const BNM::MethodBase& method, sol::function callback,
                                void* instanceFilter) {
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
        hd->instanceFilter = instanceFilter;   // refresh (new component instance)
    } else {
        // classify signature (throws with a friendly message)
        SigInfo sig = ClassifyMethod(info);

        hd = new HookData();
        hd->id = nextHookId++;
        hd->target = target;
        hd->sig = sig;
        hd->retSig = ReturnSigOf(sig);   // preclassified return (hot path)
        hd->instanceFilter = instanceFilter;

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
    ResetLuaRefsExceptCallback(hd);
    hd->active.store(true);

    LOGI("[hook] #%llu %s%s", (unsigned long long) hd->id,
         PrettySignature(info).c_str(),
         hd->instanceFilter ? " (instance-filtered)" : "");
    return hd->id;
}

// install a trace-mode hook: no Lua callback; the closure renders the call
// flow, args, the original's real return value and timing itself (see
// ffi_bridge.cpp). Throws std::runtime_error with a script-friendly message.
uint64_t Engine::InstallTraceHook(const BNM::MethodBase& method,
                                  const TraceOptions& opts) {
    if (!method.IsValid())
        throw std::runtime_error("cannot trace: dead method reference");
    il2cpp::MethodInfo* info = method.GetInfo();
    if (!info || !info->methodPointer)
        throw std::runtime_error("cannot trace: method has no compiled code");

    void* target = (void*) info->methodPointer;
    auto it = hooksByTarget.find(target);
    if (it != hooksByTarget.end() && it->second->active.load())
        throw std::runtime_error(
            "cannot trace (method is already hooked or traced): " +
            std::string(PrettySignature(info)));

    HookData* hd;
    if (it != hooksByTarget.end()) {
        hd = it->second;                 // re-arm an inactive entry as a trace
        HookEnableGloss(hd);
        hd->traceMode = true;
        hd->dispatchMode = false;
    } else {
        SigInfo sig = ClassifyMethod(info);
        hd = new HookData();
        hd->id = nextHookId++;
        hd->target = target;
        hd->sig = sig;
        hd->retSig = ReturnSigOf(sig);
        hd->traceMode = true;
        std::string what = PrettySignature(info);
        if (!InstallHook(hd, what)) {
            delete hd;
            throw std::runtime_error("trace installation failed: " + what);
        }
        hooksByTarget[target] = hd;
        hooksById[hd->id] = hd;
    }
    hd->traceArgs = opts.logArgs;
    hd->traceRet = opts.logRet;
    hd->traceTiming = opts.logTiming;
    hd->traceLimit = opts.limit;
    ResetLuaRefs(hd);
    hd->active.store(true);

    LOGI("[trace] tracing %s%s",
         PrettySignature(info).c_str(),
         hd->traceLimit ? " (limited)" : "");
    return hd->id;
}

bool Engine::UnhookById(uint64_t id) {
    auto it = hooksById.find(id);
    if (it == hooksById.end()) return false;
    HookData* hd = it->second;
    std::lock_guard<std::recursive_mutex> g(luaMutex);
    if (lua) {
        lua_State* L = lua->lua_state();
        for (int ref : {hd->callbackRef, hd->ctxRef, hd->argsRef,
                        hd->valuesRef, hd->dirtyRef})
            if (ref != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, ref);
    }
    ResetLuaRefs(hd);
    hd->traceMode = false;      // a disabled trace can later re-arm as a hook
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
        ResetLuaRefs(hd);      // refs die with the closing state
    }
}

size_t Engine::HookCount() {
    size_t n = 0;
    for (auto& [_, hd] : hooksByTarget) if (hd->active.load()) ++n;
    return n;
}

} // namespace ule
