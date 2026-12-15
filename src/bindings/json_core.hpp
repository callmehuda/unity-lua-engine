// ---------------------------------------------------------------------------
// json module: a compact, dependency-free encoder/decoder over sol2.
//
//   json.encode(value)            -> string (compact)
//   json.decode(text)             -> value, err   (value is nil on error)
//   json.null                     -- sentinel: JSON null inside ARRAYS keeps
//                                    the sequence intact; object nulls decode
//                                    to nil (dropped keys)
//
// Rules:
//   * tables with sequential 1..n keys -> JSON arrays; everything else ->
//     objects (keys sorted for stable, diff-friendly output)
//   * numbers: Lua integers print without a decimal point, floats via the
//     shortest round-trip repr (%.17g trimmed by Lua's tostring rules)
//   * math userdata (Vector3, ...) and Objects are rejected with a clear
//     error - convert them explicitly first
//
// This file is also compiled by the HOST unit test (tests/json_host_test):
// it must only include <sol/sol.hpp> and the C++ standard library.
// ---------------------------------------------------------------------------
#pragma once

#include <sol/sol.hpp>

namespace ule::json {

// module entry (called by OpenUtilModules); also installs json.null
void Open(sol::state& lua);

// --- pure core (host-testable) ------------------------------------------------
// nullMarker: what to emit for JSON null inside arrays (json.null on the Lua
// side). Encode returns false + err on unsupported values / depth overflow.
bool Encode(sol::object value, std::string& out, std::string& err,
            int maxDepth = 100);
// Decode returns the value; on failure returns nil and fills err.
sol::object Decode(sol::state_view lua, sol::object nullMarker,
                   std::string_view text, std::string& err);

} // namespace ule::json
