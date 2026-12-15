// ---------------------------------------------------------------------------
// trace() / untrace(): call-flow tracing built on the trace-mode closure
// (ffi_bridge.cpp). Traces log arguments, the ORIGINAL's real return value
// and per-call timing without touching the Lua state:
//
//   local t = trace(class("Game", "Player"),
//                 { filter = "Move|Jump", exclude = {"MoveNext"},
//                   limit = 20, log_args = true, log_ret = true,
//                   log_timing = true })          -- whole class (needs filter)
//   local t = trace(method, { limit = 10 })       -- single method
//   t:stop()   /   untrace(t)   /   t.active
//
// Class traces REQUIRE { filter = ... } (hooking hundreds of methods is
// rarely what anyone wants); single-method traces take the same options.
// ---------------------------------------------------------------------------
#include "bindings.hpp"

#include "support/bnm_all.hpp"
#include "support/log.hpp"

#include <cstring>

namespace ule::bindings {

// handle handed to scripts
struct LuaTraceHandle {
    std::vector<uint64_t> ids;
};

namespace {

bool NameMatches(const char* name, const std::string& filter,
                 const std::vector<std::string>& exclude) {
    for (const auto& x : exclude)
        if (x == name) return false;
    // plain substring by default; treat "A|B" as alternatives
    if (filter.empty()) return true;
    size_t start = 0;
    while (start <= filter.size()) {
        size_t bar = filter.find('|', start);
        std::string alt = filter.substr(start, bar == std::string::npos
                                                ? filter.size() - start
                                                : bar - start);
        if (!alt.empty() && strstr(name, alt.c_str())) return true;
        if (bar == std::string::npos) break;
        start = bar + 1;
    }
    return false;
}

TraceOptions ParseTraceOptions(sol::table opts) {
    TraceOptions o;
    if (!opts.valid()) return o;
    sol::object v;
    v = opts["log_args"];
    if (v.get_type() == sol::type::boolean) o.logArgs = v.as<bool>();
    v = opts["log_ret"];
    if (v.get_type() == sol::type::boolean) o.logRet = v.as<bool>();
    v = opts["log_timing"];
    if (v.get_type() == sol::type::boolean) o.logTiming = v.as<bool>();
    v = opts["limit"];
    if (v.get_type() == sol::type::number) {
        double d = v.as<double>();
        o.limit = d > 0 ? (uint64_t) d : 0;
    }
    return o;
}

std::vector<std::string> ParseStringList(sol::table opts, const char* key) {
    std::vector<std::string> out;
    if (!opts.valid()) return out;
    sol::object list = opts[key];
    if (list.get_type() == sol::type::table)
        for (auto& kv : list.as<sol::table>())
            if (kv.second.get_type() == sol::type::string)
                out.push_back(kv.second.as<std::string>());
    return out;
}

} // namespace

void OpenTrace(sol::state& lua) {
    lua.set_function("trace",
        [](sol::this_state ts, sol::object target, sol::object optsObj)
        -> LuaTraceHandle {
            sol::state_view lua2(ts);
            Engine& e = Engine::Get();
            TraceOptions opts = ParseTraceOptions(
                optsObj.get_type() == sol::type::table ? optsObj : sol::lua_nil);

            LuaTraceHandle h;

            if (target.is<LuaMethod>()) {
                BNM::MethodBase m = target.as<LuaMethod>().m;
                h.ids.push_back(e.InstallTraceHook(m, opts));
                return h;
            }
            if (target.is<LuaClass>()) {
                BNM::Class c = target.as<LuaClass>().c;
                if (!c) throw std::runtime_error("trace: dead class");
                std::string filter;
                std::vector<std::string> exclude =
                    ParseStringList(optsObj, "exclude");
                if (optsObj.get_type() == sol::type::table) {
                    sol::object f = optsObj.as<sol::table>()["filter"];
                    if (f.get_type() == sol::type::string) filter = f.as<std::string>();
                }
                if (filter.empty())
                    throw std::runtime_error(
                        "trace(class) needs { filter = \"Name|...\" } - picking "
                        "every method of a class would install too many hooks");
                size_t installed = 0;
                for (auto& mb : c.GetMethods(/*includeParent*/ false)) {
                    il2cpp::MethodInfo* mi = mb.GetInfo();
                    if (!mi || !mi->name || !mi->methodPointer) continue;
                    if (!NameMatches(mi->name, filter, exclude)) continue;
                    try {
                        h.ids.push_back(e.InstallTraceHook(mb, opts));
                        ++installed;
                    } catch (const std::exception& ex) {
                        LOGW("[trace] %s: %s", mi->name, ex.what());
                    }
                }
                if (installed == 0)
                    throw std::runtime_error(
                        "trace: no method of " + ClassFullNameOf(c) +
                        " matched filter '" + filter + "'");
                LOGI("[trace] tracing %zu method(s) of %s",
                     installed, ClassFullNameOf(c).c_str());
                return h;
            }
            throw std::runtime_error(
                "trace expects a Method or a Class (+ options table)");
        });

    auto t = lua.new_usertype<LuaTraceHandle>("TraceHandle");
    t["count"] = [](LuaTraceHandle& h) { return h.ids.size(); };
    t.set_function("stop", [](LuaTraceHandle& h) {
        int n = 0;
        for (uint64_t id : h.ids)
            if (Engine::Get().UnhookById(id)) ++n;
        h.ids.clear();
        return n;
    });
    t.set_function("active", [](LuaTraceHandle& h) {
        for (uint64_t id : h.ids) {
            HookData* hd = Engine::Get().HookById(id);
            if (hd && hd->active.load()) return true;
        }
        return false;
    });

    lua.set_function("untrace", [](LuaTraceHandle& h) {
        int n = 0;
        for (uint64_t id : h.ids)
            if (Engine::Get().UnhookById(id)) ++n;
        h.ids.clear();
        return n;
    });
}

} // namespace ule::bindings
