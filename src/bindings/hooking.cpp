// ---------------------------------------------------------------------------
// Runtime hook callback core (called from game threads through the libffi
// closure, see support/ffi_bridge.cpp).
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
//
// Hot-path notes (v1.2):
//   * a StackTopGuard restores the Lua stack on every exit path
//   * the ctx table is reused across calls (registry ref)
//   * ctx fields are accessed raw (the table is engine-owned)
//   * the return ParamSig is precomputed at install time (hd->retSig)
//   * strings push straight from UTF-16 (no std::string intermediate)
//   * object wrappers are constructed in place (one GC handle per object)
// ---------------------------------------------------------------------------
#include "bindings.hpp"
#include "support/bnm_all.hpp"
#include "support/ffi_bridge.hpp"
#include "support/log.hpp"

#include <cstdarg>
#include <cstdlib>
#include <cstring>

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
    return sol::make_object(lua, std::move(r));
}

void RegisterRefType(sol::state& lua) {
    auto t = lua.new_usertype<LuaRef>("Ref");
    t.set_function("get", [](sol::this_state ts, LuaRef& r) -> sol::object {
        sol::state_view lua2(ts);
        if (!r.addr) return sol::lua_nil;
        if (r.elem.pres == Pres::Object || r.elem.pres == Pres::String) {
            void* p = *(void**) r.addr;
            if (!p) return sol::lua_nil;
            if (r.elem.pres == Pres::String) {
                lua_State* L = lua2.lua_state();
                PushIl2CppString(L, (Il2CppString*) p);
                sol::object o(L, -1);
                lua_pop(L, 1);   // drop the pushed original; o owns a ref
                return o;
            }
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
                p = ObjectTarget(&value.as<LuaObject>());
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
        Il2CppObject* t = lo ? ObjectTarget(lo) : nullptr;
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

// ---------------------------------------------------------------------------
// ctx.args proxy machinery (v1.3): the table handed to Lua scripts is EMPTY;
// reads/writes/length go through metamethod closures over an internal values
// table, and writes additionally mark the touched index in a dirty table.
// The write-back later marshals ONLY dirty indices - unmodified arguments
// skip ToVariant/WriteBackSlot entirely (hot-path win for hooks that just
// observe, and no accidental clobbering of untouched struct slots).
// ---------------------------------------------------------------------------
namespace {

int ArgsIndex(lua_State* L) {
    // t[k] -> values[k]        (upvalue 1: values table)
    lua_pushvalue(L, 2);                              // k
    lua_rawget(L, lua_upvalueindex(1));
    return 1;
}

int ArgsNewindex(lua_State* L) {
    // t[k] = v -> values[k] = v; dirty[k] = true
    // upvalue 1: values table, upvalue 2: dirty table
    lua_rawset(L, lua_upvalueindex(1));               // pops v
    lua_pushvalue(L, 2);                              // k (still on stack)
    lua_pushboolean(L, 1);
    lua_rawset(L, lua_upvalueindex(2));
    return 0;
}

int ArgsLen(lua_State* L) {
    lua_pushinteger(L, (lua_Integer) lua_rawlen(L, lua_upvalueindex(1)));
    return 1;
}

// Build (once per Lua state per hook) the proxy/values/dirty trio + refs.
void EnsureArgsTables(HookData* hd, lua_State* L) {
    if (hd->argsRef != LUA_NOREF && hd->valuesRef != LUA_NOREF &&
        hd->dirtyRef != LUA_NOREF)
        return;
    // values
    lua_createtable(L, 8, 0);
    hd->valuesRef = luaL_ref(L, LUA_REGISTRYINDEX);
    // dirty
    lua_createtable(L, 0, 4);
    hd->dirtyRef = luaL_ref(L, LUA_REGISTRYINDEX);
    // proxy (empty) + metatable
    lua_createtable(L, 0, 2);
    lua_newtable(L);                                    // mt
    lua_rawgeti(L, LUA_REGISTRYINDEX, hd->valuesRef);
    lua_pushcclosure(L, &ArgsIndex, 1);
    lua_setfield(L, -2, "__index");
    lua_rawgeti(L, LUA_REGISTRYINDEX, hd->valuesRef);
    lua_rawgeti(L, LUA_REGISTRYINDEX, hd->dirtyRef);
    lua_pushcclosure(L, &ArgsNewindex, 2);
    lua_setfield(L, -2, "__newindex");
    lua_rawgeti(L, LUA_REGISTRYINDEX, hd->valuesRef);
    lua_pushcclosure(L, &ArgsLen, 1);
    lua_setfield(L, -2, "__len");
    lua_setmetatable(L, -2);
    hd->argsRef = luaL_ref(L, LUA_REGISTRYINDEX);
}

// Clear the dirty table for the next call. Removing the CURRENT key during
// traversal is allowed by lua_next semantics ("may clear existing fields").
void ClearDirtyTable(lua_State* L, int dirtyIdx) {
    lua_pushnil(L);
    while (lua_next(L, dirtyIdx)) {
        lua_pop(L, 1);                    // drop the value; key on top
        lua_pushvalue(L, -1);             // copy of the key
        lua_pushnil(L);
        lua_rawset(L, dirtyIdx);          // dirty[k] = nil
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Slot marshalling (ffi argument slots are packed: sized access only!)
// ---------------------------------------------------------------------------

namespace {

// Error throttling: report the first few, then (optionally) every 100th,
// so a broken callback cannot flood logcat / the log file.
void CountError(HookData* hd, bool periodic, const char* fmt, ...) {
    const uint64_t n = ++hd->errCount;
    if (n > 3 && (!periodic || n % 100 != 0)) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    LOGE("%s", buf);
}

} // namespace

// Push a typed argument (ffi slot -> Lua value) into the Lua stack.
void PushSlotArg(sol::state_view lua, const ParamSig& ps, void* slot) {
    lua_State* L = lua.lua_state();
    switch (ps.pres) {
        case Pres::Number:
            if (ps.k == Kind::F) {
                float f; memcpy(&f, slot, 4);
                lua_pushnumber(L, (lua_Number) f);
            } else if (ps.k == Kind::D) {
                double d; memcpy(&d, slot, 8);
                lua_pushnumber(L, d);
            } else {
                lua_pushinteger(L, (lua_Integer) ReadIntegralBySig(ps, slot));
            }
            break;
        case Pres::String: {
            void* p = slot ? *(void**) slot : nullptr;
            if (!p) lua_pushnil(L);
            else PushIl2CppString(L, (Il2CppString*) p);
            break;
        }
        case Pres::Object: {
            void* p = slot ? *(void**) slot : nullptr;
            if (p) MakeObject(lua, (Il2CppObject*) p).push();
            else lua_pushnil(L);
            break;
        }
        case Pres::Ref:
            MakeRef(lua, slot ? *(void**) slot : nullptr, ps).push();
            break;
        case Pres::MathV2: {
            V2 v; memcpy(&v, slot, sizeof(V2));
            MakeV2(lua, v).push();
            break;
        }
        case Pres::MathV3: {
            V3 v; memcpy(&v, slot, sizeof(V3));
            MakeV3(lua, v).push();
            break;
        }
        case Pres::MathV4: {
            V4 v; memcpy(&v, slot, sizeof(V4));
            MakeV4(lua, v, ps.typeName).push();
            break;
        }
        case Pres::Struct: {
            Il2CppObject* boxed = ps.structKlass && slot
                                      ? il2cpp::api.value_box(ps.structKlass, slot)
                                      : nullptr;
            if (boxed) MakeObject(lua, boxed).push();
            else lua_pushnil(L);
            break;
        }
    }
}

// Validity check for a boxed value passed for a struct slot: value types are
// sealed, so the boxed class must match the parameter class exactly.
bool BoxedMatchesStruct(Il2CppObject* t, const ParamSig& ps) {
    return t && t->klass && t->klass == ps.structKlass &&
           il2cpp::api.object_unbox(t) != nullptr;
}

bool BoxedMatchesRetStruct(Il2CppObject* t, const SigInfo& sig) {
    return t && t->klass && t->klass == sig.retStructKlass &&
           il2cpp::api.object_unbox(t) != nullptr;
}

// Write a (possibly modified) Lua value back into its packed ffi slot.
// Returns false when the value did not match the parameter type.
bool WriteBackSlot(HookData* hd, sol::state_view lua, const ParamSig& ps,
                   void* slot, sol::object arg, size_t index1based) {
    Variant nv;
    std::string err;
    if (!ToVariant(lua, arg, ps, nv, err)) {
        CountError(hd, false,
                   "[hook #%llu] arg #%zu not written back: %s",
                   (unsigned long long) hd->id, index1based, err.c_str());
        return false;
    }
    switch (ps.pres) {
        case Pres::Number:
            if (ps.k == Kind::F) {
                float f = nv.f; memcpy(slot, &f, 4);
            } else if (ps.k == Kind::D) {
                memcpy(slot, &nv.d, 8);
            } else {
                WriteIntegralBySig(ps, slot, nv.i);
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
                CountError(hd, false,
                           "[hook #%llu] arg #%zu: expected a boxed %s, "
                           "keeping the original value",
                           (unsigned long long) hd->id, index1based,
                           ps.typeName.c_str());
                return false;
            }
            break;
        }
    }
    return true;
}


} // namespace ule::bindings

// ---------------------------------------------------------------------------
// Bridge entry point (declared in support/ffi_bridge.hpp as ule::RunHookCallback)
// ---------------------------------------------------------------------------
namespace ule {

using bindings::Il2CppObject;

using bindings::MakeObject;
using bindings::MakeRef;
using bindings::ReadIntegralBySig;
using bindings::WriteIntegralBySig;

HookOutcome RunHookCallback(HookData* hd, void** avalue) {
    using namespace bindings;

    HookOutcome out;
    Engine& e = Engine::Get();

    std::lock_guard<std::recursive_mutex> guard(e.LuaMutex());
    if (!e.IsReady() || e.IsReloading()) return out;
    lua_State* L = e.Lua().lua_state();
    if (!L || !hd->active.load(std::memory_order_acquire) ||
        hd->callbackRef == LUA_NOREF)
        return out;
    // special modes are handled entirely by the closure (trace logging /
    // dispatcher tick); they never run a Lua callback
    if (hd->traceMode || hd->dispatchMode) return out;

    const SigInfo& sig = hd->sig;
    const size_t argBase = sig.hasThis ? 1 : 0;
    const size_t declCount = sig.params.size();
    if (argBase + declCount + (sig.hiddenMethodInfo ? 1 : 0) != hd->cif.nargs)
        return out;  // layout mismatch: forward untouched (should not happen)

    // Everything pushed from here on is cleaned up on every exit path.
    StackTopGuard stackGuard(L);
    sol::state_view lua(L);

    // --- prepare (or reuse) the ctx table -----------------------------------
    lua_rawgeti(L, LUA_REGISTRYINDEX, hd->ctxRef);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_createtable(L, 4, 5);
        if (hd->ctxRef != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, hd->ctxRef);
        lua_pushvalue(L, -1);
        hd->ctxRef = luaL_ref(L, LUA_REGISTRYINDEX);
    }
    const int ctx = lua_gettop(L);

    // ctx.this
    if (sig.hasThis && avalue[0] && *(void**) avalue[0]) {
        MakeObject(lua, (Il2CppObject*) *(void**) avalue[0]).push();
    } else {
        lua_pushnil(L);
    }
    RawSetField(L, ctx, "this");

    // ctx.args: reusable proxy/values/dirty trio (see the proxy machinery
    // block above). Values are refreshed raw; reads inside the callback go
    // through __index, writes through __newindex (which marks dirty).
    EnsureArgsTables(hd, L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, hd->valuesRef);
    const int valuesIdx = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, hd->dirtyRef);
    const int dirtyIdx = lua_gettop(L);
    ClearDirtyTable(L, dirtyIdx);
    for (size_t i = 0; i < declCount; ++i) {
        PushSlotArg(lua, sig.params[i], avalue[argBase + i]);
        lua_rawseti(L, valuesIdx, (int) i + 1);
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, hd->argsRef);
    RawSetField(L, ctx, "args");

    lua_pushboolean(L, 0);
    RawSetField(L, ctx, "skip_original");
    lua_pushnil(L);
    RawSetField(L, ctx, "return_value");
    lua_pushinteger(L, (lua_Integer) hd->id);
    RawSetField(L, ctx, "id");

    // --- run the callback ----------------------------------------------------
    lua_rawgeti(L, LUA_REGISTRYINDEX, hd->callbackRef);
    if (!lua_isfunction(L, -1)) return out;   // guard cleans the stack
    lua_pushvalue(L, ctx);   // pass ctx as the single argument
    if (lua_pcall(L, 1, 1, 0) != LUA_OK) {
        CountError(hd, true, "[hook #%llu] callback error (%llu so far): %s",
                   (unsigned long long) hd->id,
                   (unsigned long long) hd->errCount + 1,
                   lua_tostring(L, -1) ? lua_tostring(L, -1) : "?");
        return out;          // forward to the original untouched
    }
    ++hd->callCount;
    const int retIdx = lua_gettop(L);       // callback return value
    const bool hasCallbackRet = !lua_isnil(L, retIdx);

    // --- read the outcomes ---------------------------------------------------
    RawGetField(L, ctx, "skip_original");
    const bool skip = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);

    RawGetField(L, ctx, "return_value");
    const bool hasCtxRet = !lua_isnil(L, -1);
    // ctx.return_value (top of stack) wins over the callback's return value
    const int overrideIdx = hasCtxRet ? lua_gettop(L) : retIdx;
    const bool hasOverride = hasCtxRet || hasCallbackRet;

    out.ran = true;
    out.skipOriginal = skip;
    out.overrideReturn = hasOverride && sig.ret != Kind::Void;

    if (out.overrideReturn) {
        sol::object overrideValue(L, overrideIdx);
        std::string err;
        if (!ToVariant(lua, overrideValue, hd->retSig, out.ret, err)) {
            CountError(hd, false, "[hook #%llu] bad return override: %s",
                       (unsigned long long) hd->id, err.c_str());
            out.overrideReturn = false;
        } else if (sig.ret == Kind::Struct) {
            // ToVariant stored the boxed object pointer in ret.i
            Il2CppObject* boxed = (Il2CppObject*) out.ret.i;
            if (!BoxedMatchesRetStruct(boxed, sig)) {
                CountError(hd, false,
                           "[hook #%llu] return override: expected a boxed %s",
                           (unsigned long long) hd->id,
                           sig.retTypeName.c_str());
                out.overrideReturn = false;
            } else {
                out.retBoxed = boxed;
            }
        }
    }

    // --- write back modified arguments --------------------------------------
    //
    // Dirty-only: when ctx.args is still our proxy table, marshal ONLY the
    // indices the callback actually wrote (lua __newindex marks them). If a
    // script replaced ctx.args with its own table (legacy path), fall back
    // to the old write-back-everything-non-nil behaviour.
    RawGetField(L, ctx, "args");
    if (lua_istable(L, -1)) {
        const int argsTable = lua_gettop(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, hd->argsRef);
        const bool proxyIntact = lua_rawequal(L, -1, argsTable) == 1;
        lua_pop(L, 1);
        if (proxyIntact) {
            for (size_t i = 0; i < declCount; ++i) {
                const ParamSig& ps = sig.params[i];
                void* slot = avalue[argBase + i];
                // modified during this call?
                lua_rawgeti(L, dirtyIdx, (int) i + 1);
                const bool dirty = !lua_isnil(L, -1);
                lua_pop(L, 1);
                if (!dirty || !slot) continue;
                lua_rawgeti(L, valuesIdx, (int) i + 1);
                // note: a dirty nil is intentional (nulling an object/string
                // argument) - WriteBackSlot marshals it; ToVariant reports a
                // clear error for parameters that cannot be nil
                sol::object arg(L, -1);
                WriteBackSlot(hd, lua, ps, slot, arg, i + 1);
                lua_pop(L, 1);
            }
        } else {
            for (size_t i = 0; i < declCount; ++i) {
                const ParamSig& ps = sig.params[i];
                void* slot = avalue[argBase + i];
                lua_geti(L, argsTable, (int) i + 1);
                if (!slot || lua_isnil(L, -1)) {   // untouched argument
                    lua_pop(L, 1);
                    continue;
                }
                sol::object arg(L, -1);
                WriteBackSlot(hd, lua, ps, slot, arg, i + 1);
                lua_pop(L, 1);
            }
        }
    }

    // Stack (ctx, return value, ...) is restored by the guard.
    return out;
}

} // namespace ule
