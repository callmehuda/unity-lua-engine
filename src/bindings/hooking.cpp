// ---------------------------------------------------------------------------
// Dynamic runtime hooking from Lua.
//
//   local h = hook(method, function(ctx) ... end)
//     ctx.args[i]               - typed arguments (1-based)
//       - numbers/strings/objects as usual
//       - Vector2/3/4 & Quaternion & Color as math userdata
//       - value types (structs) as boxed Object wrappers: read/write their
//         fields; modifications are written back before the call continues
//       - out/ref parameters as Ref wrappers (get()/set())
//     ctx.this                  - receiver object (nil for static methods)
//     ctx.skip_original = true  - do not call the original method
//     ctx.return_value = v      - override the return value
//     (returning a non-nil value also overrides the result)
//   h:unhook()   unhook_all()   hooks()
//
// The bridge (src/support/ffi_bridge.cpp) calls RunHookCallback() from game
// threads with the raw libffi argument slots; everything is serialized by
// the engine's recursive Lua mutex.
// ---------------------------------------------------------------------------
#include "bindings.hpp"
#include "support/bnm_all.hpp"
#include "support/ffi_bridge.hpp"

#include <android/log.h>
#include <cstdlib>
#include <cstring>

#define TAG "UnityLua"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace ule::bindings {

using il2cpp::Il2CppObject;
using il2cpp::Il2CppClass;
using il2cpp::Il2CppString;

// ---------------------------------------------------------------------------
// LuaRef: by-ref (out/ref) argument wrapper
// ---------------------------------------------------------------------------

sol::object MakeRef(sol::state_view lua, void* addr, const ParamSig& elem) {
    LuaRef r;
    r.addr = addr;
    r.elem = elem;
    return sol::make_object(lua, r);
}

static void RegisterLuaRefType(sol::state& lua) {
    auto t = lua.new_usertype<LuaRef>("Ref");
    t.set_function("get", [](sol::this_state ts, LuaRef& r) -> sol::object {
        sol::state_view lua2(ts);
        if (!r.addr) return sol::lua_nil;
        if (r.elem.pres == Pres::Object || r.elem.pres == Pres::String) {
            void* p = *(void**) r.addr;
            if (!p) return sol::lua_nil;
            if (r.elem.pres == Pres::String)
                return sol::make_object(lua2, il2cpp::ToUtf8((Il2CppString*) p));
            return MakeObject(lua2, (Il2CppObject*) p);
        }
        if (r.elem.pres == Pres::Struct) {
            // box a copy of the pointed-to struct
            Il2CppClass* k = r.elem.structKlass;
            if (!k) return sol::lua_nil;
            Il2CppObject* boxed = il2cpp::api.value_box(k, r.addr);
            return boxed ? MakeObject(lua2, boxed) : sol::lua_nil;
        }
        return ReadFieldBySig(lua2, r.elem, r.addr);
    });
    t.set_function("set", [](LuaRef& r, sol::object value) {
        if (!r.addr) throw std::runtime_error("dead ref");
        if (r.elem.pres == Pres::Object || r.elem.pres == Pres::String) {
            void* p = nullptr;
            if (r.elem.pres == Pres::String && value.get_type() == sol::type::string)
                p = il2cpp::NewString(value.as<std::string>());
            else if (value.is<LuaObject>())
                p = il2cpp::api.gchandle_get_target(value.as<LuaObject>().handle);
            else if (value.get_type() != sol::type::nil)
                throw std::runtime_error("expected object/string/nil");
            *(void**) r.addr = p;
            return;
        }
        std::string err;
        WriteFieldBySig(r.elem, r.addr, value, err);
        if (!err.empty()) throw std::runtime_error(err);
    });
    // box the pointed-to value: works for ANY value type (e.g. RaycastHit)
    t.set_function("get_object", [](sol::this_state ts, LuaRef& r) -> sol::object {
        sol::state_view lua2(ts);
        if (!r.addr || !r.elem.typeInfo) return sol::lua_nil;
        Il2CppClass* k = il2cpp::api.class_from_il2cpp_type(r.elem.typeInfo);
        if (!k) return sol::lua_nil;
        Il2CppObject* boxed = il2cpp::api.value_box(k, r.addr);
        if (!boxed) return sol::lua_nil;
        return MakeObject(lua2, boxed);
    });
    t.set_function("set_object", [](LuaRef& r, LuaObject* lo) {
        if (!r.addr || !r.elem.typeInfo) throw std::runtime_error("dead ref");
        Il2CppObject* t = lo ? il2cpp::api.gchandle_get_target(lo->handle) : nullptr;
        if (!t) throw std::runtime_error("null object");
        void* data = il2cpp::api.object_unbox(t);
        if (!data) throw std::runtime_error("object is not a boxed value");
        Il2CppClass* k = il2cpp::api.class_from_il2cpp_type(r.elem.typeInfo);
        uint32_t align = 0;
        int32_t sz = k ? il2cpp::api.class_value_size(k, &align) : 0;
        if (sz <= 0 || sz > 4096) throw std::runtime_error("bad value size");
        memcpy(r.addr, data, (size_t) sz);
    });
    t.set_function("address", [](LuaRef& r) { return (intptr_t) r.addr; });
}

// user-constructible ref slots for out-parameters in method calls
static LuaRef NewUserRef(sol::object init) {
    LuaRef r;
    r.addr = calloc(1, 24);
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
        *(void**) r.addr = il2cpp::api.gchandle_get_target(init.as<LuaObject>().handle);
        r.elem.pres = Pres::Object;
        r.elem.typeName = "object";
    }
    // note: slots are 24 bytes; dropping a ref leaks it by design
    return r;
}

// ---------------------------------------------------------------------------
// Slot readers/writers (ffi argument slots are packed: sized access only!)
// ---------------------------------------------------------------------------

namespace {

int64_t ReadSlotIntegral(const ParamSig& p, void* slot) {
    uint64_t raw = 0;
    memcpy(&raw, slot, p.width <= 8 ? p.width : 8);
    if (p.isUnsigned) return (int64_t) raw;
    switch (p.width) {
        case 1: return (int64_t) (int8_t) raw;
        case 2: return (int64_t) (int16_t) raw;
        case 4: return (int64_t) (int32_t) raw;
        default: return (int64_t) raw;
    }
}

void WriteSlotIntegral(const ParamSig& p, void* slot, int64_t v) {
    memcpy(slot, &v, p.width <= 8 ? p.width : 8);
}

} // namespace

} // namespace ule::bindings

// bridge entry point, declared in support/ffi_bridge.hpp as ule::RunHookCallback
namespace ule {
using bindings::Il2CppObject;
using bindings::Il2CppString;
using bindings::MakeObject;
using bindings::MakeRef;
using bindings::MakeV2;
using bindings::MakeV3;
using bindings::MakeV4;
using bindings::ToVariant;

// Validity check for a boxed value passed for a struct slot: value types are
// sealed, so the boxed class must match the parameter class exactly.
static bool BoxedMatchesStruct(Il2CppObject* t, const ParamSig& ps) {
    return t && t->klass && t->klass == ps.structKlass &&
           il2cpp::api.object_unbox(t) != nullptr;
}

static bool BoxedMatchesRetStruct(Il2CppObject* t, const SigInfo& sig) {
    return t && t->klass && t->klass == sig.retStructKlass &&
           il2cpp::api.object_unbox(t) != nullptr;
}

HookOutcome RunHookCallback(HookData* hd, void** avalue) {
    HookOutcome out;
    Engine& e = Engine::Get();

    std::lock_guard<std::recursive_mutex> guard(e.LuaMutex());
    if (!e.IsReady() || e.IsReloading()) return out;
    lua_State* L = e.Lua().lua_state();
    if (!L || !hd->active.load(std::memory_order_acquire) ||
        hd->callbackRef == LUA_NOREF)
        return out;

    const SigInfo& sig = hd->sig;
    size_t argBase = sig.hasThis ? 1 : 0;
    size_t declCount = sig.params.size();
    if (argBase + declCount + (sig.hiddenMethodInfo ? 1 : 0) != hd->cif.nargs)
        return out;  // layout mismatch: forward untouched (should not happen)

    // --- prepare (or reuse) the ctx table -----------------------------------
    lua_rawgeti(L, LUA_REGISTRYINDEX, hd->ctxRef);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_createtable(L, 4, 5);
        if (hd->ctxRef != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, hd->ctxRef);
        lua_pushvalue(L, -1);
        hd->ctxRef = luaL_ref(L, LUA_REGISTRYINDEX);
    }
    int ctx = lua_gettop(L);

    // ctx.this
    if (sig.hasThis && avalue[0] && *(void**) avalue[0]) {
        MakeObject(sol::state_view(L), (Il2CppObject*) *(void**) avalue[0]).push();
    } else {
        lua_pushnil(L);
    }
    lua_setfield(L, ctx, "this");

    // ctx.args (typed; struct arguments are boxed)
    lua_createtable(L, (int) declCount, 0);
    for (size_t i = 0; i < declCount; ++i) {
        const ParamSig& ps = sig.params[i];
        void* slot = avalue[argBase + i];
        switch (ps.pres) {
            case Pres::Number:
                if (ps.k == Kind::F) {
                    float f; memcpy(&f, slot, 4);
                    lua_pushnumber(L, (lua_Number) f);
                } else if (ps.k == Kind::D) {
                    double d; memcpy(&d, slot, 8);
                    lua_pushnumber(L, d);
                } else {
                    lua_pushinteger(L, (lua_Integer) bindings::ReadSlotIntegral(ps, slot));
                }
                break;
            case Pres::String: {
                void* p = slot ? *(void**) slot : nullptr;
                if (!p) lua_pushnil(L);
                else {
                    std::string s = il2cpp::ToUtf8((Il2CppString*) p);
                    lua_pushlstring(L, s.data(), s.size());
                }
                break;
            }
            case Pres::Object: {
                void* p = slot ? *(void**) slot : nullptr;
                if (p) MakeObject(sol::state_view(L), (Il2CppObject*) p).push();
                else lua_pushnil(L);
                break;
            }
            case Pres::Ref:
                MakeRef(sol::state_view(L), slot ? *(void**) slot : nullptr, ps).push();
                break;
            case Pres::MathV2: {
                V2 v; memcpy(&v, slot, sizeof(V2));
                MakeV2(sol::state_view(L), v).push();
                break;
            }
            case Pres::MathV3: {
                V3 v; memcpy(&v, slot, sizeof(V3));
                MakeV3(sol::state_view(L), v).push();
                break;
            }
            case Pres::MathV4: {
                V4 v; memcpy(&v, slot, sizeof(V4));
                MakeV4(sol::state_view(L), v, ps.typeName).push();
                break;
            }
            case Pres::Struct: {
                Il2CppObject* boxed = ps.structKlass && slot
                                          ? il2cpp::api.value_box(ps.structKlass, slot)
                                          : nullptr;
                if (boxed) MakeObject(sol::state_view(L), boxed).push();
                else lua_pushnil(L);
                break;
            }
        }
        lua_seti(L, -2, (int) i + 1);
    }
    lua_setfield(L, ctx, "args");

    lua_pushboolean(L, 0);
    lua_setfield(L, ctx, "skip_original");
    lua_pushnil(L);
    lua_setfield(L, ctx, "return_value");
    lua_pushinteger(L, (lua_Integer) hd->id);
    lua_setfield(L, ctx, "id");

    // --- run the callback ----------------------------------------------------
    lua_rawgeti(L, LUA_REGISTRYINDEX, hd->callbackRef);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 2);  // callback + ctx
        return out;
    }
    lua_pushvalue(L, ctx);   // pass ctx as the single argument
    if (lua_pcall(L, 1, 1, 0) != LUA_OK) {
        const char* err = lua_tostring(L, -1);
        ++hd->errCount;
        if (hd->errCount <= 3 || hd->errCount % 100 == 0)
            LOGE("[hook #%llu] callback error (%llu so far): %s",
                 (unsigned long long) hd->id, (unsigned long long) hd->errCount,
                 err ? err : "?");
        lua_pop(L, 2);  // error + ctx
        return out;     // forward to the original untouched
    }
    ++hd->callCount;
    int retIdx = lua_gettop(L);          // callback return value
    bool hasCallbackRet = !lua_isnil(L, retIdx);

    // --- read the outcomes ---------------------------------------------------
    lua_getfield(L, ctx, "skip_original");
    bool skip = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);

    lua_getfield(L, ctx, "return_value");
    bool hasCtxRet = !lua_isnil(L, -1);

    sol::state_view lua2(L);
    bool hasOverride = hasCtxRet || hasCallbackRet;
    // ctx.return_value wins over the callback's return value
    int overrideIdx = hasCtxRet ? lua_gettop(L) : retIdx;

    out.ran = true;
    out.skipOriginal = skip;
    out.overrideReturn = hasOverride && sig.ret != Kind::Void;

    if (out.overrideReturn) {
        sol::object overrideValue(L, overrideIdx);
        ParamSig retSig;
        retSig.k = sig.ret;
        retSig.pres = sig.retPres;
        retSig.typeName = sig.retTypeName;
        retSig.typeInfo = sig.retTypeInfo;
        retSig.width = sig.retWidth;
        retSig.isUnsigned = false;
        retSig.structKlass = sig.retStructKlass;
        retSig.structSize = sig.retStructSize;
        std::string err;
        if (!ToVariant(lua2, overrideValue, retSig, out.ret, err)) {
            ++hd->errCount;
            if (hd->errCount <= 3)
                LOGE("[hook #%llu] bad return override: %s",
                     (unsigned long long) hd->id, err.c_str());
            out.overrideReturn = false;
        } else if (sig.ret == Kind::Struct) {
            // ToVariant stored the boxed object pointer in ret.i
            Il2CppObject* boxed = (Il2CppObject*) out.ret.i;
            if (!BoxedMatchesRetStruct(boxed, sig)) {
                ++hd->errCount;
                if (hd->errCount <= 3)
                    LOGE("[hook #%llu] return override: expected a boxed %s",
                         (unsigned long long) hd->id, sig.retTypeName.c_str());
                out.overrideReturn = false;
            } else {
                out.retBoxed = boxed;
            }
        }
    }

    // --- write back modified arguments --------------------------------------
    lua_getfield(L, ctx, "args");
    if (lua_istable(L, -1)) {
        int argsTable = lua_gettop(L);
        for (size_t i = 0; i < declCount; ++i) {
            const ParamSig& ps = sig.params[i];
            void* slot = avalue[argBase + i];
            lua_geti(L, argsTable, (int) i + 1);
            if (!slot || lua_isnil(L, -1)) {   // untouched argument
                lua_pop(L, 1);
                continue;
            }
            sol::object arg(L, -1);
            Variant nv;
            std::string err;
            bool ok = ToVariant(lua2, arg, ps, nv, err);
            if (ok) {
                switch (ps.pres) {
                    case Pres::Number:
                        if (ps.k == Kind::F) {
                            float f = nv.f; memcpy(slot, &f, 4);
                        } else if (ps.k == Kind::D) {
                            memcpy(slot, &nv.d, 8);
                        } else {
                            bindings::WriteSlotIntegral(ps, slot, nv.i);
                        }
                        break;
                    case Pres::String:
                    case Pres::Object:
                        *(void**) slot = (void*) nv.i;
                        break;
                    case Pres::Ref:
                        if (arg.is<LuaRef>())
                            *(void**) slot = arg.as<LuaRef>().addr;
                        else if (ps.byref)
                            *(void**) slot = (void*) nv.i;
                        break;
                    case Pres::MathV2: {
                        V2 v = nv.v2; memcpy(slot, &v, sizeof(V2));
                        break;
                    }
                    case Pres::MathV3: {
                        V3 v = nv.v3; memcpy(slot, &v, sizeof(V3));
                        break;
                    }
                    case Pres::MathV4: {
                        V4 v = nv.v4; memcpy(slot, &v, sizeof(V4));
                        break;
                    }
                    case Pres::Struct: {
                        Il2CppObject* boxed = (Il2CppObject*) nv.i;
                        if (BoxedMatchesStruct(boxed, ps)) {
                            memcpy(slot, il2cpp::api.object_unbox(boxed), ps.structSize);
                        } else {
                            ++hd->errCount;
                            if (hd->errCount <= 3)
                                LOGE("[hook #%llu] arg #%zu: expected a boxed %s, "
                                     "keeping the original value",
                                     (unsigned long long) hd->id, i + 1,
                                     ps.typeName.c_str());
                        }
                        break;
                    }
                }
            } else {
                // a replaced argument of the wrong type: keep the original
                ++hd->errCount;
                if (hd->errCount <= 3)
                    LOGE("[hook #%llu] arg #%zu not written back: %s",
                         (unsigned long long) hd->id, i + 1, err.c_str());
            }
            lua_pop(L, 1);
        }
    }

    // stack: [ctx][callbackRet][maybe ctxRet][maybe argsTable]
    lua_settop(L, ctx - 1);   // pop everything above (and including) ctx
    return out;
}
} // namespace ule

namespace ule::bindings {

// ---------------------------------------------------------------------------
// Lua API
// ---------------------------------------------------------------------------

static void RegisterHookApi(sol::state& lua) {
    lua.set_function("hook", [](sol::this_state ts, LuaMethod& lm, sol::function cb) {
        sol::state_view lua2(ts);
        (void) lua2;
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
            if (hd->active.load()) e.UnhookById(hd->id);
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
            t[t.size() + 1] = row;
        }
        return t;
    });
}

void OpenHooking(sol::state& lua) {
    RegisterLuaRefType(lua);
    RegisterHookApi(lua);
    lua.set_function("ref", &NewUserRef);
    lua.set_function("new_ref", &NewUserRef);
}

} // namespace ule::bindings
