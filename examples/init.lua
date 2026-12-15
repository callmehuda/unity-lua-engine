-- ---------------------------------------------------------------------------
-- UnityLua example: init.lua (entry point)
--
-- The engine runs this file on boot and on every hot reload. This example
-- wires up file logging, prints the environment, then loads each example
-- module with pcall so one broken module never kills the rest.
--
-- Deploy: push ALL example .lua files next to this one:
--   adb push examples/*.lua /sdcard/Android/data/<pkg>/files/scripts/
-- ---------------------------------------------------------------------------

-- 1) Mirror everything (log.*, print, script errors) into a log file next to
--    the scripts. Pass `false` as the 2nd arg to stop mirroring to logcat.
log.set_file(Lua.scripts_dir() .. "/unitylua.log")

-- 2) Say hello (goes to logcat AND the file now).
print("UnityLua", Lua.version, "is up")

local info = Lua.info()
log.i("package=%s unity=%s abi=%s hooks=%d",
      info.package, info.unity, tostring(info.abi), info.hooks)

-- 3) Load the example modules. Each is self-contained and guarded, so you
--    can delete the ones you do not need.
--
-- Tip: watch logcat with   adb logcat -s UnityLua
local modules = {
    "logging_demo",      -- log levels, formatting, file logging, history/on_log
    "reflection_demo",   -- classes, methods, fields, objects, out-params
    "unity_demo",        -- GameObject / Transform sugar, math types
    "hooking_demo",      -- inspect args, skip original, override returns,
                         -- dirty-only write-back
    "safety_demo",       -- pcall patterns, guarded lookups, safe hooks
    "introspection_demo",-- assemblies, find_classes, dumps, arrays, typeof
    "trace_demo",        -- call-flow tracing (args/returns/timing)
    "timers_demo",       -- run_on_main / on_update / after / on_unload
    "component_demo",    -- custom MonoBehaviour via unity.component()
    "webui",             -- local WebUI (JNI nio server + json + fs + console)
    "my_module",         -- multi-file layout with require() + shared state
}

for _, name in ipairs(modules) do
    local ok, err = pcall(require, name)
    if ok then
        log.i("module %s loaded", name)
    else
        log.e("module %s failed: %s", name, tostring(err))
    end
end

-- 4) Everything below runs again on hot reload (save any file to try it).
--    Request a reload from Lua at any time with: Lua.reload()

-- Un-hook everything before a manual reload? Not needed - the engine
-- soft-disables all hooks itself. Your hook() calls above simply re-run.
log.i("init.lua finished; edit any script file to hot-reload")
