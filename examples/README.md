# UnityLua examples

Runnable, commented scripts for every subsystem. Push them all into the
game's scripts directory and the engine runs them:

```bash
adb push examples/*.lua /sdcard/Android/data/<package>/files/scripts/
adb logcat -s UnityLua
```

| File | Shows |
|---|---|
| [`init.lua`](init.lua) | Entry point: file logging, guarded module loading, reload notes. |
| [`logging_demo.lua`](logging_demo.lua) | `log.*` levels, printf formatting, `log.set_file` / `close_file`, `print`. |
| [`reflection_demo.lua`](reflection_demo.lua) | `class()`, methods, fields (instance/static), constructors, `out` params. |
| [`unity_demo.lua`](unity_demo.lua) | `GameObject.find`, transforms, components, hierarchy, math types. |
| [`hooking_demo.lua`](hooking_demo.lua) | Inspect args, modify args/struct fields, skip original, override returns, `hooks()`/unhook. |
| [`safety_demo.lua`](safety_demo.lua) | `pcall` patterns, guarded lookups, safe hook wrappers, rate-limited logging. |
| [`my_module.lua`](my_module.lua) | `require()` layout, module state, persistence with `io` across hot reloads. |

Every module is fail-soft: it logs a warning and skips itself when the
game-specific classes it demos are not present, so the set runs on any game.

Edit any file and push it again — the engine hot-reloads within a second.
