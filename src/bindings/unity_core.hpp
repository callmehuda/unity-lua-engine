// ---------------------------------------------------------------------------
// Unity sugar internals: the per-class method cache and shared call helpers
// used by the GameObject/Transform/Object properties (unity.cpp).
// ---------------------------------------------------------------------------
#pragma once

#include "common.hpp"

#include <mutex>
#include <unordered_map>

namespace ule::bindings {

// Cached method lookups per Il2CppClass (built once per class; calls run
// under the engine's Lua mutex, this mutex only guards the map).
struct UnityMethodCache {
    BNM::MethodBase get_name, set_name;
    BNM::MethodBase get_activeSelf, set_active;
    BNM::MethodBase get_transform;
    BNM::MethodBase get_position, set_position;
    BNM::MethodBase get_localPosition, set_localPosition;
    BNM::MethodBase get_rotation, set_rotation;
    BNM::MethodBase get_localRotation, set_localRotation;
    BNM::MethodBase get_localScale, set_localScale;
    BNM::MethodBase get_parent, set_parent;
    BNM::MethodBase get_childCount, get_child;
    BNM::MethodBase get_component, add_component;
};

// The engine's live Lua state (all Unity sugar runs under the Lua mutex).
sol::state_view EngineLua();

UnityMethodCache* UnityCacheFor(Il2CppClass* k);

// Invoke a cached method (argc/args as in InvokeMethod).
sol::object UnityCall(sol::state_view lua, const BNM::MethodBase& m,
                      Il2CppObject* self, size_t argc, const sol::object* args);

// Resolve the Transform of a GameObject/Component (nullptr if unavailable).
Il2CppObject* ResolveTransform(Il2CppObject* t);

// Vector-property get/set over cached getter/setter methods (resolves the
// transform of components transparently).
sol::object UnityVecGet(Il2CppObject* t, BNM::MethodBase UnityMethodCache::*which);
void UnityVecSet(Il2CppObject* t, BNM::MethodBase UnityMethodCache::*which,
                 sol::object value);

// Resolve a class from a LuaClass or a "Name"/"Namespace.Name" string
// (nullptr when unknown). Used by get_component / add_component.
Il2CppClass* ResolveComponentClass(sol::object typeOrName);

} // namespace ule::bindings
