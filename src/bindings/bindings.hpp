// ---------------------------------------------------------------------------
// Lua-facing modules: file/logcat logging, reflection, Unity sugar, math
// types, hooking. Shared conversion & invoke helpers live in common.hpp.
// ---------------------------------------------------------------------------
#pragma once

#include <sol/sol.hpp>

#include "common.hpp"
#include "engine/engine.hpp"

namespace ule::bindings {

// entry point called by the engine once the Lua state exists
void OpenAll(sol::state& lua);

// per-module open functions (each in its own TU)
void OpenLog(sol::state& lua);          // log.* + print + Lua namespace
void OpenMath(sol::state& lua);         // Vector2/3/4, Quaternion, Color
void OpenReflection(sol::state& lua);   // class/object/method/field
void OpenUnity(sol::state& lua);        // GameObject/Transform sugar
void OpenHooking(sol::state& lua);      // Ref + hook()/unhook() API

} // namespace ule::bindings
