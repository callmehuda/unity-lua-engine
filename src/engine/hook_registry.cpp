// ---------------------------------------------------------------------------
// Hook registry: install / uninstall / introspection of runtime hooks
// (GlossHook + libffi closure lifecycle lives in support/ffi_bridge.cpp).
// ---------------------------------------------------------------------------
#include "engine.hpp"

#include "support/bnm_all.hpp"
#include "support/ffi_bridge.hpp"
#include "support/log.hpp"

namespace ule {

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
        hd->retSig = ReturnSigOf(sig);   // preclassified return (hot path)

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

} // namespace ule
