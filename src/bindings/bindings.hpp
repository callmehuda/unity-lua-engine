// ---------------------------------------------------------------------------
// Lua-facing modules: logcat, reflection, Unity sugar, math types, hooking.
// ---------------------------------------------------------------------------
#pragma once

#include <sol/sol.hpp>

#include "engine/engine.hpp"

namespace ule::bindings {

// entry point called by the engine once the Lua state exists
void OpenAll(sol::state& lua);

// per-module open functions (each in its own TU)
void OpenLog(sol::state& lua);
void OpenMath(sol::state& lua);          // Vector2/3/4, Quaternion, Color
void OpenReflection(sol::state& lua);    // class/object/method/field
void OpenUnity(sol::state& lua);         // GameObject/Transform sugar
void OpenHooking(sol::state& lua);       // hook()/unhook()/RunHookCallback

// ---------------------------------------------------------------------------
// Shared value conversion (implemented in reflection.cpp)
// ---------------------------------------------------------------------------

// Push an il2cpp value (already classified) as a Lua value.
void PushValue(lua_State* L, const Variant& v, Pres pres,
               const std::string& typeName);

// Math type factories (math_types.cpp)
sol::object MakeV2(sol::state_view lua, const V2& v);
sol::object MakeV3(sol::state_view lua, const V3& v);
sol::object MakeV4(sol::state_view lua, const V4& v, const std::string& typeName);

// LuaObject wrapper factory (reflection.cpp). Takes a strong GC handle.
sol::object MakeObject(sol::state_view lua, il2cpp::Il2CppObject* obj);

// LuaRef factory (hooking.cpp): wraps a caller-provided address.
sol::object MakeRef(sol::state_view lua, void* addr, const ParamSig& elem);

// Convert a Lua value into a Variant per the signature. Returns false and
// fills `err` on a type mismatch.
bool ToVariant(sol::state_view lua, sol::object obj, const ParamSig& sig,
               Variant& out, std::string& err);

// Read raw instance/static field memory by classification.
sol::object ReadFieldBySig(sol::state_view lua, const ParamSig& sig,
                           void* fieldAddr);
void WriteFieldBySig(const ParamSig& sig, void* fieldAddr, sol::object value,
                     std::string& err);

// helper: full name "Namespace.Name" of a BNM class
std::string ClassFullNameOf(const BNM::Class& c);

// shared invoke core (defined in reflection.cpp, used by unity.cpp)
const SigInfo& MethodSigOf(LuaMethod& lm);
sol::object InvokeMethodPub(sol::state_view lua, const BNM::MethodBase& m,
                            const SigInfo& sig, il2cpp::Il2CppObject* self,
                            const std::vector<sol::object>& args);
std::vector<sol::object> VariadicToVectorPub(sol::variadic_args va, size_t skip = 0);

// find a method by name + declared parameter count, optionally preferring a
// parameter type that is NOT a string (e.g. GetComponent(Type) over (string))
BNM::MethodBase FindMethodSmart(const BNM::Class& klass, const char* name,
                                 int paramCount, bool preferNonStringParam);

} // namespace ule::bindings
