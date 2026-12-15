// ---------------------------------------------------------------------------
// Shared helpers for the Lua bindings: object wrappers, Lua <-> il2cpp value
// conversion, field memory access and the reflection call core.
//
// Implementations:
//   value_conv.cpp  - MakeObject / ObjectTarget / PushValue / ToVariant
//   field_access.cpp- ReadFieldBySig / WriteFieldBySig (+ LuaField helpers)
//   invoke.cpp      - InvokeMethod / MethodSigOf / FindMethodSmart
//   math_types.cpp  - MakeV2 / MakeV3 / MakeV4
//   hooking.cpp     - MakeRef (Ref needs the hook layer's usertype)
// ---------------------------------------------------------------------------
#pragma once

#include <array>
#include <string>
#include <string_view>
#include <vector>

#include <sol/sol.hpp>

#include "engine/engine.hpp"

namespace ule::bindings {

using il2cpp::Il2CppObject;
using il2cpp::Il2CppClass;
using il2cpp::Il2CppString;

// ---------------------------------------------------------------------------
// LuaObject helpers (value_conv.cpp)
// ---------------------------------------------------------------------------

// Wrap an il2cpp object reference as a Lua Object userdata.
// In-place construction: exactly ONE GC handle is created per call (the
// sol2 copy path of the v1.1 code created and freed a second one).
sol::object MakeObject(sol::state_view lua, Il2CppObject* obj);

// Resolve the current Il2CppObject* of a Lua-side wrapper (nil-safe,
// refreshes the cached pointer). Shared by reflection / unity / hooks.
Il2CppObject* ObjectTarget(LuaObject* lo);

// "Namespace.Name" of a BNM class.
std::string ClassFullNameOf(const BNM::Class& c);

// Short human-readable summary "Namespace.Name@0x...".
std::string ObjectSummary(LuaObject* lo);

// ---------------------------------------------------------------------------
// Value conversion (value_conv.cpp)
// ---------------------------------------------------------------------------

// Push an il2cpp value (already classified) as a Lua value.
void PushValue(lua_State* L, const Variant& v, Pres pres,
               std::string_view typeName);

// Push an il2cpp UTF-16 string directly as a Lua string (UTF-8), without a
// heap-allocated intermediate (hot path for hook arguments / returns).
void PushIl2CppString(lua_State* L, const Il2CppString* s);

// Convert a Lua value into a Variant per the signature. Returns false and
// fills `err` on a type mismatch.
bool ToVariant(sol::state_view lua, sol::object obj, const ParamSig& sig,
               Variant& out, std::string& err);

// Read x/y/z/w components from a table or math userdata (need = 2/3/4).
bool ReadXYZW(sol::object o, float* out, int need);

// ---------------------------------------------------------------------------
// Math type factories (math_types.cpp)
// ---------------------------------------------------------------------------

sol::object MakeV2(sol::state_view lua, const V2& v);
sol::object MakeV3(sol::state_view lua, const V3& v);
sol::object MakeV4(sol::state_view lua, const V4& v, std::string_view typeName);

// ---------------------------------------------------------------------------
// By-ref wrappers (hooking.cpp)
// ---------------------------------------------------------------------------

sol::object MakeRef(sol::state_view lua, void* addr, const ParamSig& elem);

// Registers the Ref usertype (get/set/get_object/set_object/address).
void RegisterRefType(sol::state& lua);

// ---------------------------------------------------------------------------
// Field memory access (field_access.cpp)
// ---------------------------------------------------------------------------

// Sized / sign-aware scalar read+write by classification.
int64_t ReadIntegralBySig(const ParamSig& sig, void* addr);
void WriteIntegralBySig(const ParamSig& sig, void* addr, int64_t v);

// Read/write raw instance or static field memory by classification.
sol::object ReadFieldBySig(sol::state_view lua, const ParamSig& sig,
                           void* fieldAddr);
void WriteFieldBySig(const ParamSig& sig, void* fieldAddr, sol::object value,
                     std::string& err);

// LuaField-level access (resolves instance vs static + the field offset).
// `self` is required for instance fields and ignored for static ones.
sol::object ReadField(sol::state_view lua, LuaField& lf, Il2CppObject* self);
void WriteField(LuaField& lf, Il2CppObject* self, sol::object value);

// ---------------------------------------------------------------------------
// Reflection call core (invoke.cpp)
// ---------------------------------------------------------------------------

// Classified signature of a LuaMethod (classified once, then cached).
const SigInfo& MethodSigOf(LuaMethod& lm);

// Process-wide classified signature, keyed by MethodInfo (thread-safe).
// Use for repeated implicit lookups (Unity sugar fires per frame); the
// returned reference stays valid for the process lifetime.
const SigInfo& CachedMethodSig(const BNM::MethodBase& m);

// find a method by name + declared parameter count, optionally preferring a
// parameter type that is NOT a string (e.g. GetComponent(Type) over (string))
BNM::MethodBase FindMethodSmart(const BNM::Class& klass, const char* name,
                                int paramCount, bool preferNonStringParam);

// Invoke through il2cpp_runtime_invoke (supports any signature, including
// generic instantiations). `args` may be null when argc is 0. Throws
// std::runtime_error with a script-friendly message.
sol::object InvokeMethod(sol::state_view lua, const BNM::MethodBase& m,
                         const SigInfo& sig, Il2CppObject* self,
                         size_t argc, const sol::object* args);

// ---------------------------------------------------------------------------
// ArgsPack: stack-backed argument list (no heap for <= 8 arguments)
// ---------------------------------------------------------------------------

class ArgsPack {
public:
    ArgsPack() = default;

    // Materialize the variadic tail (skip leading `skip` values).
    explicit ArgsPack(const sol::variadic_args& va, size_t skip = 0) {
        reserve(va.size() > skip ? va.size() - skip : 0);
        for (size_t i = skip; i < va.size(); ++i)
            push(va[i].get<sol::object>());
    }

    void push(sol::object o) {
        if (n_ < kInline) {
            buf_[n_++] = std::move(o);
        } else {
            if (!spilled_) {
                heap_.reserve(n_ + 4);
                for (size_t i = 0; i < n_; ++i) heap_.push_back(std::move(buf_[i]));
                spilled_ = true;
            }
            heap_.push_back(std::move(o));
            ++n_;
        }
    }

    size_t size() const { return n_; }
    const sol::object* data() const { return spilled_ ? heap_.data() : buf_.data(); }

private:
    static constexpr size_t kInline = 8;
    void reserve(size_t total) {
        if (total > kInline) heap_.reserve(total);
    }
    std::array<sol::object, kInline> buf_{};
    std::vector<sol::object> heap_{};
    size_t n_{0};
    bool spilled_{false};
};

// ---------------------------------------------------------------------------
// Small Lua stack utilities
// ---------------------------------------------------------------------------

// RAII: restores the Lua stack top on scope exit (hook callbacks must never
// leak stack slots, no matter which path they take).
struct StackTopGuard {
    lua_State* L;
    int top;
    explicit StackTopGuard(lua_State* s) : L(s), top(lua_gettop(s)) {}
    ~StackTopGuard() { lua_settop(L, top); }
};

// Raw (metamethod-free) field access for engine-owned tables.
inline void RawGetField(lua_State* L, int idx, const char* k) {
    lua_pushstring(L, k);
    lua_rawget(L, idx);
}
inline void RawSetField(lua_State* L, int idx, const char* k) {
    lua_pushstring(L, k);
    lua_insert(L, -2);
    lua_rawset(L, idx);
}

} // namespace ule::bindings
