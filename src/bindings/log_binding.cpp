#include "bindings.hpp"

#include <android/log.h>
#include <cinttypes>
#include <cstdarg>
#include <cstring>

namespace ule::bindings {

static std::string g_logTag = "UnityLua";

// ---------------------------------------------------------------------------
// %-style formatting with Lua values (log.i("x=%d y=%s", 42, "hi"))
// Supported: %d %i %u %f %g %e %x %p %s %%
// ---------------------------------------------------------------------------
static std::string FormatLua(const char* fmt, sol::variadic_args va,
                             sol::this_state ts) {
    sol::state_view lua(ts);
    std::string out;
    size_t argi = 0;
    for (const char* p = fmt; *p; ++p) {
        if (*p != '%') { out.push_back(*p); continue; }
        const char* q = p + 1;
        if (*q == '%') { out.push_back('%'); p = q; continue; }
        while (*q && strchr("-+ #0123456789.", *q)) ++q;   // flags/width/prec
        char conv = *q;
        if (!conv) break;   // dangling '%'
        p = q;              // outer ++p moves past the conversion
        if (argi >= va.size()) continue;   // more specs than args
        sol::object o = va[argi++];
        switch (conv) {
            case 'd': case 'i': case 'u': {
                if (o.is<bool>()) out += std::to_string(o.as<bool>() ? 1 : 0);
                else if (o.get_type() == sol::type::number)
                    out += std::to_string(o.as<int64_t>());
                else out += lua["tostring"](o).get<std::string>();
                break;
            }
            case 'f': case 'g': case 'e': {
                char buf[64];
                double d = (o.get_type() == sol::type::number) ? o.as<double>() : 0.0;
                snprintf(buf, sizeof(buf),
                         conv == 'f' ? "%f" : (conv == 'g' ? "%g" : "%e"), d);
                out += buf;
                break;
            }
            case 'x': {
                char buf[32];
                snprintf(buf, sizeof(buf), "%" PRIx64,
                         (o.get_type() == sol::type::number) ? o.as<int64_t>() : 0);
                out += buf;
                break;
            }
            case 'p': {
                char buf[32];
                snprintf(buf, sizeof(buf), "%p",
                         (o.get_type() == sol::type::number)
                             ? (void*) (uintptr_t) o.as<int64_t>() : nullptr);
                out += buf;
                break;
            }
            case 's':
            default:
                out += lua["tostring"](o).get<std::string>();
                break;
        }
    }
    return out;
}

#define ULE_LOG_FN(lname, prio)                                                \
    static void Log_##lname(const char* fmt, sol::variadic_args va,             \
                            sol::this_state ts) {                              \
        std::string msg = FormatLua(fmt, va, ts);                              \
        __android_log_print(prio, g_logTag.c_str(), "%s", msg.c_str());        \
    }

ULE_LOG_FN(v, ANDROID_LOG_VERBOSE)
ULE_LOG_FN(d, ANDROID_LOG_DEBUG)
ULE_LOG_FN(i, ANDROID_LOG_INFO)
ULE_LOG_FN(w, ANDROID_LOG_WARN)
ULE_LOG_FN(e, ANDROID_LOG_ERROR)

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
    log.set_function("raw", [](const char* tag, const char* fmt, sol::variadic_args va,
                               sol::this_state ts) {
        std::string msg = FormatLua(fmt, va, ts);
        __android_log_print(ANDROID_LOG_INFO, tag, "%s", msg.c_str());
    });

    // configurable tag (default "UnityLua")
    log.set_function("set_tag", [](const char* t) { g_logTag = t; });
    log.set_function("get_tag", []() { return g_logTag; });
}

void OpenAll(sol::state& lua) {
    OpenMath(lua);
    OpenLog(lua);
    OpenReflection(lua);
    OpenUnity(lua);
    OpenHooking(lua);

    // full multi-arg print -> logcat INFO (tab separated like stock print)
    lua.set_function("print", [](sol::variadic_args va, sol::this_state ts) {
        sol::state_view lua2(ts);
        std::string msg;
        for (size_t i = 0; i < va.size(); ++i) {
            if (i) msg += "\t";
            msg += lua2["tostring"](va[i]).get<std::string>();
        }
        __android_log_print(ANDROID_LOG_INFO, g_logTag.c_str(), "%s", msg.c_str());
    });

    // engine namespace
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
}

} // namespace ule::bindings
