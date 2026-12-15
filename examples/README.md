# UnityLua examples

Runnable, self-contained demo modules. `init.lua` loads each one through
`pcall(require, ...)` — delete the entries you do not want, or comment them
out in `init.lua`'s `modules` table.

Deploy ALL of them next to your `init.lua`:

```bash
adb push examples/*.lua /sdcard/Android/data/<pkg>/files/scripts/
adb push examples/webui /sdcard/Android/data/<pkg>/files/scripts/
```

Then watch the engine: `adb logcat -s UnityLua`.

| Module | Shows |
|---|---|
| `logging_demo.lua` | log levels, formatting, file logging, `log.history` / `log.on_log` |
| `reflection_demo.lua` | classes, methods, fields, objects, out-params |
| `unity_demo.lua` | GameObject / Transform sugar, math types |
| `hooking_demo.lua` | inspect args, skip original, override returns, dirty-only write-back |
| `safety_demo.lua` | pcall patterns, guarded lookups, safe hooks |
| `introspection_demo.lua` | assemblies, `find_classes`, class dumps, `il2cpp.array` / `typeof`, RVA math |
| `trace_demo.lua` | call-flow tracing with limits and filters |
| `timers_demo.lua` | `Lua.run_on_main` / `on_update` / `after` / `on_unload` |
| `component_demo.lua` | custom MonoBehaviour via `unity.component()` |
| `webui/` | local WebUI: JNI `java.nio` HTTP server + `json` + `fs` + `log.history` |
| `my_module.lua` | multi-file layout with `require()` + shared state |

## The WebUI starter

`webui/` is a two-file module (`webui/init.lua` + `webui/server.lua`) that
serves `http://<phone-ip>:8080/` from inside the game process:

* settings persisted to `settings.json` next to your scripts (`json` + `fs`),
* a live console tail (`log.history`), refreshed by the page every 2 s,
* an accept/pause toggle round-tripped through the browser,
* `on_update` drives the non-blocking `java.nio` server per frame, with a
  timer-chain fallback while no frame driver exists,
* `Lua.on_unload` closes every socket before a hot reload.

It demonstrates the whole v1.3 feature set working together — use it as the
skeleton for your own in-game panel.
