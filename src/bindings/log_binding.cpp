// ---------------------------------------------------------------------------
// Logging bindings:
//   log.i/w/e/d/v(fmt, ...)   printf-style formatting with Lua values
//   log.raw(tag, fmt, ...)    explicit logcat tag
//   log.set_tag(t)            change the default tag ("UnityLua")
//   log.set_file(path, also_logcat)  append everything to a file
//   log.close_file() / log.file_path() / log.has_file()
//   print(...)                -> logcat (and file, when open)
//   Lua namespace             engine info & reload control
// When a file is open, log.*, print(), script error reports and engine
// diagnostics all land in the file (mirrored to logcat unless
// also_logcat = false).
// ---------------------------------------------------------------------------
#include "bindings.hpp"

#include <cinttypes>
#include <cstdarg>
#include <cstring>

#include "support/log.hpp"

namespace ule::bindings {

namespace {

std::string g_logTag = "UnityLua";

// ---------------------------------------------------------------------------
// %-style formatting with Lua values (log.i("x=%d y=%s", 42, "hi"))
// Supported: %d %i %u %f %g %e %x %p %s %%
// ---------------------------------------------------------------------------
std::string FormatLua(const char* fmt, sol::variadic_args va, sol::this_state ts) {
    sol::state_view lua(ts);
    auto tostring = [&](sol::object o) {
        return lua["tostring"](o).get<std::string>();
    };
    std::string out;
    size_t argi = 0;
    for (const char* p = fmt; *p; ++p) {
        if (*p != '%') { out.push_back(*p); continue; }
        const char* q = p + 1;
        if (*q == '%') { out.push_back('%'); p = q; continue; }
        while (*q && strchr("-+ #0123456789.", *q)) ++q;   // flags/width/prec
        const char conv = *q;
        if (!conv) break;   // dangling '%'
        p = q;              // outer ++p moves past the conversion
        if (argi >= va.size()) continue;   // more specs than args
        sol::object o = va[argi++];
        char buf[64];
        switch (conv) {
            case 'd': case 'i': case 'u':
                if (o.is<bool>()) out += std::to_string(o.as<bool>() ? 1 : 0);
                else if (o.get_type() == sol::type::number)
                    out += std::to_string(o.as<int64_t>());
                else out += tostring(o);
                break;
            case 'f': case 'g': case 'e': {
                double d = (o.get_type() == sol::type::number) ? o.as<double>() : 0.0;
                snprintf(buf, sizeof(buf),
                         conv == 'f' ? "%f" : (conv == 'g' ? "%g" : "%e"), d);
                out += buf;
                break;
            }
            case 'x':
                snprintf(buf, sizeof(buf), "%" PRIx64,
                         (o.get_type() == sol::type::number) ? o.as<int64_t>() : 0);
                out += buf;
                break;
            case 'p':
                snprintf(buf, sizeof(buf), "%p",
                         (o.get_type() == sol::type::number)
                             ? (void*) (uintptr_t) o.as<int64_t>() : nullptr);
                out += buf;
                break;
            case 's':
            default:
                out += tostring(o);
                break;
        }
    }
    return out;
}

void WriteTagged(int prio, const std::string& msg) {
    if (g_logTag == ULE_LOG_TAG) {
        ule::log::WriteLine(prio, msg.c_str());   // unified sink (file aware)
    } else {
        // custom tag: logcat directly (per-tag filtering is a logcat concept)
        __android_log_print(prio, g_logTag.c_str(), "%s", msg.c_str());
    }
}

#define ULE_LOG_FN(lname, prio)                                                \
    void Log_##lname(const char* fmt, sol::variadic_args va, sol::this_state ts) { \
        WriteTagged(prio, FormatLua(fmt, va, ts));                             \
    }

ULE_LOG_FN(v, ANDROID_LOG_VERBOSE)
ULE_LOG_FN(d, ANDROID_LOG_DEBUG)
ULE_LOG_FN(i, ANDROID_LOG_INFO)
ULE_LOG_FN(w, ANDROID_LOG_WARN)
ULE_LOG_FN(e, ANDROID_LOG_ERROR)

} // namespace

void OpenLog(sol::state& lua) {
    sol::table log = lua.create_table("log");

    log.set_function("verbose", &Log_v);
    log.set_function("debug", &Log_d);
    log.set_function("info", &Log_i);
    log.set_function("warn", &Log_w);
    log.set_function("error", &Log_e);
    // short aliases
    log.set_function("v", &Log_v);
    log.set_function("d", &Log_d);
    log.set_function("i", &Log_i);
    log.set_function("w", &Log_w);
    log.set_function("e", &Log_e);
    // explicit tag + printf style
    log.set_function("raw", [](const char* tag, const char* fmt,
                               sol::variadic_args va, sol::this_state ts) {
        __android_log_print(ANDROID_LOG_INFO, tag, "%s",
                            FormatLua(fmt, va, ts).c_str());
    });

    // configurable tag (default "UnityLua")
    log.set_function("set_tag", [](const char* t) { g_logTag = t; });
    log.set_function("get_tag", []() { return g_logTag; });

    // ---- file logging ------------------------------------------------------
    log.set_function("set_file", [](const char* path, std::optional<bool> alsoLogcat) {
        return ule::log::SetFile(path, alsoLogcat.value_or(true));
    });
    log.set_function("close_file", []() { ule::log::CloseFile(); });
    log.set_function("file_path", [](sol::this_state ts) -> sol::object {
        sol::state_view lua2(ts);
        std::string p = ule::log::FilePath();   // by value (thread-safe)
        return p.empty() ? sol::lua_nil : sol::make_object(lua2, p);
    });
    log.set_function("has_file", []() { return ule::log::FileOpen(); });

    // ---- in-memory history + listeners --------------------------------------
    // log.history(limit) -> array of the most recent lines (oldest first)
    log.set_function("history", [](sol::this_state ts,
                                    std::optional<lua_Integer> limit) {
        sol::state_view lua2(ts);
        std::vector<std::string> lines =
            ule::log::History((size_t) limit.value_or(50));
        sol::table t = lua2.create_table();
        for (auto& l : lines) t.add(std::move(l));
        return t;
    });
    // log.on_log(function(level_letter, message) ... end) -> listener id (or nil)
    log.set_function("on_log", [](sol::function fn) -> sol::object {
        sol::this_state ts = fn.lua_state();
        sol::state_view lua2(ts);
        uint64_t id = ule::log::AddListener(
            [fn](char level, const std::string& msg) mutable {
                sol::protected_function pfn = fn;
                auto res = pfn(std::string(1, level), msg);
                if (!res.valid()) {
                    sol::error err = res;
                    LOGE("[log.on_log] listener error: %s", err.what());
                }
            });
        return id ? sol::make_object(lua2, (lua_Integer) id) : sol::lua_nil;
    });
    // log.off_log(id) -> bool
    log.set_function("off_log", [](lua_Integer id) {
        return ule::log::RemoveListener((uint64_t) id);
    });
}

void OpenAll(sol::state& lua) {
    OpenMath(lua);
    OpenLog(lua);
    OpenReflection(lua);
    OpenUnity(lua);
    OpenHooking(lua);
    OpenIntrospection(lua);
    OpenJni(lua);
    OpenTrace(lua);
    OpenUtilModules(lua);

    // full multi-arg print -> logcat INFO (tab separated like stock print),
    // appended to the log file when one is open
    lua.set_function("print", [](sol::variadic_args va, sol::this_state ts) {
        sol::state_view lua2(ts);
        std::string msg;
        for (size_t i = 0; i < va.size(); ++i) {
            if (i) msg += "\t";
            msg += lua2["tostring"](va[i]).get<std::string>();
        }
        ule::log::WriteLine(ANDROID_LOG_INFO, msg.c_str());
    });

    // engine namespace -- created BEFORE OpenDispatchBinding below: that
    // module extends it (Lua.run_on_main / on_update / after / on_unload).
    // It reads the global as sol::table; doing that before the table exists
    // raises a Lua error outside any protected call and aborts at boot.
    sol::table Lua = lua.create_table("Lua");
    Lua["version"] = ULE_VERSION;
    Lua.set_function("info", [](sol::this_state ts) {
        sol::state_view lua3(ts);
        Engine& e = Engine::Get();
        sol::table t = lua3.create_table();
        t["version"] = ULE_VERSION;
        t["package"] = e.packageName;
        t["unity"] = e.detectedUnityVersion;
        t["scripts_dir"] = e.scriptsDir;
        t["hooks"] = e.HookCount();
#if defined(__aarch64__)
        t["abi"] = "arm64-v8a";
#elif defined(__arm__)
        t["abi"] = "armeabi-v7a";
#endif
        return t;
    });
    Lua.set_function("reload", []() {
        // deferred: the watcher thread performs the reload so a script can
        // request it without destroying the state it is running in
        Engine::Get().pendingReload.store(true);
    });
    Lua.set_function("package_name", []() { return Engine::Get().packageName; });
    Lua.set_function("scripts_dir", []() { return Engine::Get().scriptsDir; });

    // extends the Lua namespace above (main-thread scheduling, on_unload,
    // unity.component) -- must open AFTER the "Lua" table is populated.
    OpenDispatchBinding(lua);
}

} // namespace ule::bindings
