// ---------------------------------------------------------------------------
// Lua-facing hook API:
//   hook(method, callback) -> HookHandle   (h.id / h:unhook() / h:is_active())
//   unhook_all() / hooks()
//   ref(...) / new_ref(...)                (user-constructible out-param slots)
// ---------------------------------------------------------------------------
#include "bindings.hpp"
#include "support/ffi_bridge.hpp"

#include <cstdlib>
#include <cstring>
#include <mutex>

namespace ule::bindings {

namespace {

// ---------------------------------------------------------------------------
// User-constructible ref slots for out-parameters in method calls.
// Slots are 24 bytes and allocated from a monotonic arena (dropping a ref
// slot intentionally keeps its memory - scripts use them transiently and
// the arena tops out at a few pages even in pathological scripts).
// ---------------------------------------------------------------------------
constexpr size_t kRefSlotSize = 24;

struct RefSlotArena {
    std::mutex mu;
    char* base{};
    size_t used{}, cap{};
    ~RefSlotArena() { std::free(base); }
    void* alloc() {
        std::lock_guard<std::mutex> g(mu);
        if (used + kRefSlotSize > cap) {
            cap = cap ? cap * 2 : 8192;
            base = (char*) std::realloc(base, cap);
        }
        void* p = base + used;
        used += kRefSlotSize;
        return p;
    }
};

RefSlotArena& RefSlots() {
    static RefSlotArena arena;
    return arena;
}

LuaRef NewUserRef(sol::object init) {
    LuaRef r;
    r.addr = RefSlots().alloc();
    memset(r.addr, 0, kRefSlotSize);
    r.elem.k = Kind::I;
    r.elem.pres = Pres::Number;
    r.elem.typeName = "long";
    if (init.get_type() == sol::type::number) {
        *(int64_t*) r.addr = init.as<int64_t>();
    } else if (init.get_type() == sol::type::string) {
        *(void**) r.addr = il2cpp::NewString(init.as<std::string>());
        r.elem.pres = Pres::String;
        r.elem.typeName = "string";
    } else if (init.is<LuaObject>()) {
        *(void**) r.addr = ObjectTarget(&init.as<LuaObject>());
        r.elem.pres = Pres::Object;
        r.elem.typeName = "object";
    }
    return r;
}

// ---------------------------------------------------------------------------
// API registration
// ---------------------------------------------------------------------------

void RegisterHookApi(sol::state& lua) {
    lua.set_function("hook", [](LuaMethod& lm, sol::function cb) {
        uint64_t id = Engine::Get().InstallLuaHook(lm.m, cb);
        LuaHookHandle h{id};
        return h;
    });

    auto t = lua.new_usertype<LuaHookHandle>("HookHandle");
    t["id"] = [](LuaHookHandle& h) { return h.id; };
    t.set_function("unhook", [](LuaHookHandle& h) {
        return Engine::Get().UnhookById(h.id);
    });
    t.set_function("is_active", [](LuaHookHandle& h) {
        HookData* hd = Engine::Get().HookById(h.id);
        return hd && hd->active.load();
    });

    lua.set_function("unhook_all", []() {
        Engine& e = Engine::Get();
        for (auto& [id, hd] : e.HooksById())
            if (hd->active.load())
                // bulk API: user hooks only - trace/driver hooks stay alive
                // (untrace() / t:stop() for traces)
                if (!hd->traceMode && !hd->dispatchMode) e.UnhookById(hd->id);
    });

    lua.set_function("hooks", [](sol::this_state ts) {
        sol::state_view lua2(ts);
        sol::table t = lua2.create_table();
        for (auto& [id, hd] : Engine::Get().HooksById()) {
            sol::table row = lua2.create_table();
            row["id"] = id;
            row["signature"] = hd->sig.pretty;
            row["active"] = hd->active.load();
            row["calls"] = hd->callCount;
            row["errors"] = hd->errCount;
            row["trace"] = hd->traceMode;
            row["driver"] = hd->dispatchMode;
            t[t.size() + 1] = row;
        }
        return t;
    });
}

} // namespace

void OpenHooking(sol::state& lua) {
    RegisterRefType(lua);
    RegisterHookApi(lua);
    lua.set_function("ref", &NewUserRef);
    lua.set_function("new_ref", &NewUserRef);
}

} // namespace ule::bindings
