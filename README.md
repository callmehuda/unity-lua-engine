# UnityLua

[![Build](https://github.com/callmehuda/unity-lua-engine/actions/workflows/android-build.yml/badge.svg)](https://github.com/callmehuda/unity-lua-engine/actions/workflows/android-build.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
[![Lua](https://img.shields.io/badge/Lua-5.4-000080.svg)](https://www.lua.org)
[![ABI](https://img.shields.io/badge/ABI-arm64--v8a%20%7C%20armeabi--v7a-green.svg)](https://developer.android.com/ndk/guides/abis)

**A universal Lua 5.4 scripting engine for Unity IL2CPP Android games.** Drop
`libunitylua.so` into a game process and control it from a single `init.lua`
on your sdcard: inspect and modify live objects, call any method, hook any
method at runtime — no game-specific build, no C# recompile, no signature
grid limits.

```lua
-- /sdcard/Android/data/<package>/files/scripts/init.lua
local Player = class("Game", "PlayerController")
local takeDamage = Player:method("TakeDamage", 1)

hook(takeDamage, function(ctx)
    local dmg = ctx.args[1]
    log.i("player would take %d damage", dmg)
    ctx.args[1] = 0            -- negate it
    ctx.return_value = true    -- and force the result
end)
```

Save the file — the engine hot-reloads within a second. No restart, no
re-attach.

---

## Table of contents

- [Features](#features)
- [Architecture](#architecture)
- [Build from source](#build-from-source)
- [Deploying into a game](#deploying-into-a-game)
- [Quick start](#quick-start)
- [Hot reload](#hot-reload)
- [File logging](#file-logging)
- [Main-thread scheduling & custom MonoBehaviours](#main-thread-scheduling--custom-monobehaviours)
- [Lua API reference](#lua-api-reference)
- [Hooking semantics](#hooking-semantics)
- [Unity version compatibility](#unity-version-compatibility)
- [Troubleshooting](#troubleshooting)
- [Project layout](#project-layout)
- [Legal](#legal)

## Features

- **Full runtime reflection** — find classes by name, read/write fields
  (instance & static), call any method with any signature, including generic
  instantiations and `out`/`ref` parameters.
- **Method hooking** — intercept any compiled method: inspect arguments,
  modify them, skip the original implementation, or override the return value.
  Struct/value-type parameters (e.g. `Vector3`, custom structs like
  `CharacterEntry`) are marshalled by their real layout, not flattened.
- **Unity sugar** — `GameObject.find`, transforms, components, parents and
  children with a compact `obj.position = Vector3(0, 10, 0)` style API.
- **Math types** — `Vector2/3/4`, `Quaternion`, `Color` userdata with
  arithmetic operators, zero il2cpp round-trips.
- **Hot reload, whole directory** — edit ANY `.lua` file under the scripts
  directory (including `require()`'d modules and subdirectories) and the whole
  Lua world restarts cleanly within ~1 second: hooks are quiesced, `on_unload`
  callbacks run, the old state is closed, scripts re-run.
- **File logging + streaming** — mirror everything (`log.*`, `print()`, script
  errors, engine diagnostics) into a file on the sdcard, with or without
  logcat; a bounded in-memory ring (`log.history()`) and push listeners
  (`log.on_log`) feed live consoles (see the WebUI example).
- **Dirty-only write-back** — hook callbacks only marshal the arguments they
  actually assigned back into the call; untouched arguments keep their exact
  original bits (no accidental struct clobbering, less per-call work).
- **Main-thread scheduling** — `Lua.run_on_main(fn)`, per-frame
  `Lua.on_update(fn)`, timers `Lua.after(sec, fn)` — driven by a frame driver
  that borrows a game script class as a MonoBehaviour host, with a watcher
  fallback while no driver exists.
- **Custom MonoBehaviours** — `unity.component({ start=..., update=...,
  fixed_update=..., on_gui=..., on_destroy=... })` attaches Lua lifecycle
  handlers to a hidden `DontDestroyOnLoad` object, instance-filtered so the
  game's own instances of the borrowed class are untouched.
- **Full IL2CPP introspection** — enumerate assemblies/images and classes at
  runtime (`il2cpp.assemblies/classes/find_classes`), inspect methods with
  RVAs/offsets and fields with offsets (`cls:dump()`, `:methods_detail()`),
  dump whole assemblies to a file (`il2cpp.dump()`), generate EmmyLua/LuaLS
  stubs (`il2cpp.stubs()`), plus `il2cpp.array(cls, tbl)` / `il2cpp.typeof(cls)`
  for C# APIs that want arrays or `System.Type`.
- **Call-flow tracing** — `trace(method_or_class, {filter=, limit=})` logs
  arguments, the ORIGINAL's real return value and per-call timing without any
  Lua code in the hot path; auto-stops at the limit.
- **Dynamic JNI** — the `jni` module reaches Java/Android APIs at runtime
  (`java.net.*`, `java.nio.*`, Toast, Activity, ...) through reflection:
  JavaVM capture via `JNI_OnLoad` + `JNI_GetCreatedJavaVMs`, app classloader
  bootstrap through `ActivityThread`, RAII global refs, overload resolution,
  and `jni.current_activity()`.
- **Script utilities** — `json` (host-tested encoder/decoder), `fs`
  (list/mkdir/exists/read/write/...), `memory` (GlossHook memory utilities:
  `base/section/symbol`, checked reads, permission-toggled writes).
- **Loader-agnostic entry** — works via `System.loadLibrary`, Zygisk, LGL-style
  injectors or `LD_PRELOAD`; never blocks the main thread.
- **Production hygiene** — pointer-sized GC handles (Unity 6 ready), RAII
  object ownership, per-hook error throttling, 16 KB page alignment, CI caches
  for the dependency downloads.

## Architecture

```
┌────────────────────────────  game process  ────────────────────────────┐
│                                                                        │
│  libunitylua.so (this project)                                         │
│  ┌──────────────────────────────────────────────────────────────────┐  │
│  │ entry.cpp     constructor/JNI_OnLoad → bootstrap thread           │  │
│  │ engine/       Lua state lifecycle, hook registry, watch loop      │  │
│  │ bindings/     sol2 glue: log, reflection, Unity sugar, hooks      │  │
│  │ support/      il2cpp API table, signature classifier, ffi bridge  │  │
│  └──────────────────────────────────────────────────────────────────┘  │
│        │                 │                      │                       │
│   ┌────▼─────┐    ┌──────▼───────┐      ┌───────▼────────┐              │
│   │ Lua 5.4  │    │ GlossHook    │      │ BNM-Android    │              │
│   │ + sol2   │    │ inline hooks │      │ il2cpp reflection             │
│   └──────────┘    └──────────────┘      └───────┬────────┘              │
│        │                 │                      │ dlsym                 │
│        │           ┌─────▼──────────────────────▼─────┐                 │
│        └──────────►│  libil2cpp.so (the game)         │◄────────────────┘
│                    └──────────────────────────────────┘                 │
└────────────────────────────────────────────────────────────────────────┘
```

| Layer | Role |
|---|---|
| **BNM-Android** | Waits for `il2cpp_init`, then resolves classes/methods/fields by name at runtime (the "reflection without symbols" layer). |
| **GlossHook** | Inline hooking engine (prebuilt ARM/ARM64). Redirects the target method's first instructions to our libffi closure and provides a trampoline back to the original. |
| **libffi 3.4.7** | Builds a `ffi_cif` from the method's real signature and lowers calls with the exact il2cpp AOT ABI — arbitrary argument counts, exact integer widths, floats/doubles, HFAs (`Vector3`) and arbitrary structs, on both ARM ABIs. |
| **Lua 5.4 + sol2** | The script world. The engine owns one `sol::state`; every Lua interaction is serialized by a recursive mutex so hook callbacks fired from arbitrary game threads are safe. |

**How a hook call flows:** game thread calls the hooked method → GlossHook
jumps into the libffi closure → the closure's bind function converts the raw
ABI argument slots into typed Lua values (boxing structs), invokes the
script's callback under the engine mutex, writes any modified arguments back
into the slots with width-exact writes, then either skips the original or
forwards through `ffi_call` to the trampoline — optionally overriding the
return slot afterwards.

**Why libffi instead of generated bridge templates:** the pre-v1.1 design
pre-generated a fixed grid of C++ bridge functions (arity × type
combinations). It rejected signatures that did not fit, mis-marshalled
structs and double-freed GC handles (the infamous
`UleBridge → ~LuaObject → libil2cpp` SIGSEGV). The libffi bridge describes
each signature dynamically — no grid, no binary bloat, no signature limits.

## Build from source

Requirements: **Android NDK r27+** (clang), **CMake ≥ 3.22**, **Ninja**
(`pip install cmake ninja` works). All dependencies (BNM, GlossHook, libffi,
Lua, sol2) are fetched and pinned by CMake — no manual setup.

```bash
git clone https://github.com/callmehuda/unity-lua-engine.git
cd unity-lua-engine

export NDK=/path/to/android-ndk-r27d   # or ANDROID_NDK_HOME
./build.sh                             # both ABIs -> build/<abi>/libunitylua.so
./build.sh arm64-v8a                   # single ABI
```

Build for a specific Unity era (see
[Unity version compatibility](#unity-version-compatibility)):

```bash
ULE_UNITY_VER=213 ./build.sh           # Unity 2021.3 target
```

Host-side unit tests (no device needed) — the libffi bridge mechanics
(struct layout synthesis, closure forwarding, write-back, skip/override) and
the `json` module (round-trips, escapes, the null-sentinel rules):

```bash
cmake -B tests/ffi_host_test/build -S tests/ffi_host_test -G Ninja
cmake --build tests/ffi_host_test/build
./tests/ffi_host_test/build/ffi_host_test

cmake -B tests/json_host_test/build -S tests/json_host_test -G Ninja
cmake --build tests/json_host_test/build
./tests/json_host_test/build/json_host_test
```

CI runs the same tests and builds both ABIs on every push; tags publish a
GitHub release with the binaries.

## Deploying into a game

The library is **loader-agnostic** — any of these works:

| Method | How |
|---|---|
| `System.loadLibrary("unitylua")` | Ship the `.so` inside the APK (`jniLibs/<abi>/`) or load it from Java. `JNI_OnLoad` boots the engine. |
| Zygisk / Riru module | `libunitylua.so` as module payload; the constructor attribute boots it. |
| LGL / injector (`ptrace`, `dlopen`) | Inject and call `dlopen("libunitylua.so")` — or the exported `unitylua_init()` / `init()`. |
| `LD_PRELOAD` (via `wrap.sh`) | Debuggable builds only; the constructor fires at process start. |

On boot the engine (on its own thread):

1. waits for `libil2cpp.so` to be mapped (polls, never blocks the main thread),
2. lets BNM hook `il2cpp_init` and waits for initialization to finish,
3. resolves the host package name (`/proc/self/cmdline` → `Application.identifier`),
4. creates `/sdcard/Android/data/<package>/files/scripts/` (plus internal
   fallbacks) and runs `init.lua` from there,
5. enters the hot-reload watch loop.

## Quick start

```bash
adb push libunitylua-arm64-v8a.so /data/local/tmp/     # or your loader's path
# load it with your injector / Zygisk module, then:

adb shell mkdir -p /sdcard/Android/data/<package>/files/scripts
adb shell 'cat > /sdcard/Android/data/<package>/files/scripts/init.lua' <<'EOF'
print("hello from UnityLua ", Lua.version)

local info = Lua.info()
log.i("package=%s unity=%s abi=%s", info.package, info.unity, info.abi)
EOF
```

Watch it live:

```bash
adb logcat -s UnityLua
```

Then iterate: edit `init.lua` locally, `adb push` it again, and the engine
picks it up within a second (see [Hot reload](#hot-reload)).

Runnable, commented examples for every subsystem live in
[`examples/`](examples/) — start with
[`examples/init.lua`](examples/init.lua).

## Hot reload

The watcher thread polls every candidate scripts directory (~2.5x/second).
Once a world is running it watches **every `.lua` file under the scripts
directory** — `require()`'d modules, subdirectories, newly created files and
deletions all count. When a change stays stable for ~0.8 s:

1. `Lua.on_unload(fn)` callbacks run (scripts close sockets, timers, handles),
2. all hooks are **soft-disabled** (in-flight calls on game threads finish by
   forwarding through the trampoline untouched),
3. the Lua state is closed (finalizers free GC handles safely),
4. a fresh state is created and `init.lua` re-runs.

Hooks are *re-registered* by your script itself — write your `hook(...)` calls
in `init.lua` (or modules it requires) and reload re-arms them automatically.
Scripts can also trigger a reload programmatically:

```lua
Lua.reload()   -- deferred: the watcher performs it, safe to call from hooks

-- cleanup before the state is torn down (sockets, jni handles, ...):
Lua.on_unload(function()
    myServer:close()
    log.i("goodbye from on_unload")
end)
```

The frame driver (see below) survives reloads: its hidden object persists and
the dispatcher hook re-arms itself once the new state is live.

## File logging

Since v1.2 the engine ships a unified log sink. Open a file from Lua:

```lua
-- mirror everything to a file AND logcat (default)
log.set_file(Lua.scripts_dir() .. "/unitylua.log")

-- file only (silence logcat mirroring)
log.set_file(Lua.scripts_dir() .. "/unitylua.log", false)
```

While a file is open, the following are appended (one line each, with
timestamp and level):

- `log.i/d/w/e/v(...)` and `print(...)` from scripts,
- **script error reports** — `init.lua` load/runtime errors and hook callback
  errors (these also keep their per-hook throttling),
- engine diagnostics (boot, hooks installed, reloads, ...).

```lua
log.close_file()          -- back to logcat only
log.has_file()            --> true/false
log.file_path()           --> "/sdcard/.../unitylua.log" or nil
```

The file survives hot reloads (it belongs to the engine, not the Lua state).
The `io` library is enabled, so scripts may read the log back or write their
own files next to it.

### History ring & live streaming

Every written line also lands in a bounded in-memory ring (512 lines) and can
be pushed to listeners — the plumbing a WebUI console needs:

```lua
local tail = log.history(50)      -- oldest-first array of strings
for _, line in ipairs(tail) do print(line) end

local id = log.on_log(function(level, message)
    -- level: "V" "D" "I" "W" "E"; fired from any thread, pcall-protected
    if level == "E" then push_to_my_webui_clients(message) end
end)
log.off_log(id)                  -- stop listening
```

Listeners registered by scripts are dropped automatically when the Lua world
reloads (their closures belong to the dying state). `log.file_path() / FilePath()`
returns by value internally — no dangling `c_str()` after the mutex releases.

## Main-thread scheduling & custom MonoBehaviours

IL2CPP AOT cannot create new types at runtime, so per-frame Lua callbacks are
driven by **borrowing** an existing game script class: a MonoBehaviour-derived
class from the game's own assemblies (auto-picked; pass `class=` to override)
is attached to a hidden `DontDestroyOnLoad` GameObject and its `Update` is
hooked with an *instance filter* — only the engine's instance takes the Lua
path, every other instance of that class forwards to the original untouched.

```lua
Lua.run_on_main(fn)            -- next main-thread tick (safe for Unity APIs)
local id = Lua.on_update(fn)   -- per frame; Lua.off_update(id) removes it
Lua.after(2.5, fn)             -- one-shot timer (fractional ok); cancel_timer(id)
Lua.on_unload(fn)              -- cleanup before a hot reload destroys the state
Lua.frame_driver()             -- is the frame driver running?
```

While no driver exists (game not ready yet, or no borrowable class), the
engine retries from the watcher loop and degrades `run_on_main`/`after` to the
watcher cadence (~400 ms); `on_update` reports an error instead of silently
idling.

Custom components work the same way — lifecycle handlers on a borrowed class:

```lua
local comp = unity.component({
    -- class = "Game.Spinner",        -- optional: force the borrowed class
    start       = function(ctx) log.i("started") end,
    update      = function(ctx) --[[ per frame ]] end,
    fixed_update= function(ctx) --[[ physics rate ]] end,
    on_gui      = function(ctx) --[[ IMGUI pass ]] end,
    on_destroy  = function(ctx) log.i("destroyed") end,
})
comp:active(); comp:stop(); comp:destroy()   -- unhook / unhook + remove object
```

`ctx` is the standard hook ctx; `ctx.this` is the component object. See
`examples/timers_demo.lua`, `examples/component_demo.lua` and the
`examples/webui/` starter for complete, commented usage.

## Lua API reference

### Globals

| Function | Description |
|---|---|
| `class("Ns.Name")` / `class("Ns", "Name")` / `class("Assembly", "Ns", "Name")` | Resolve a class (also `find_class`). Throws when not found. |
| `hook(method, fn) → HookHandle` | Install a runtime hook (see [Hooking semantics](#hooking-semantics)). |
| `unhook_all()` | Unhook every active hook. |
| `hooks() → { {id, signature, active, calls, errors}, ... }` | Hook introspection. |
| `ref(init)` / `new_ref(init)` | Allocate an `out`-parameter slot for method calls (see `Ref`). |
| `print(...)` | To logcat INFO (+ log file when open), tab-separated like stock Lua. |

### `Lua` — engine info & control

| Member | Description |
|---|---|
| `Lua.version` | Engine version string. |
| `Lua.info() → {version, package, unity, scripts_dir, hooks, abi}` | Host environment snapshot. |
| `Lua.reload()` | Request a deferred hot reload. |
| `Lua.run_on_main(fn)` | Run on the next main-thread tick (driver or fallback). |
| `Lua.on_update(fn) → id` / `Lua.off_update(id)` | Per-frame handlers (needs the frame driver). |
| `Lua.after(sec, fn) → id` / `Lua.cancel_timer(id)` | One-shot timers, fractional seconds. |
| `Lua.on_unload(fn)` | Cleanup hook before a hot reload tears the state down. |
| `Lua.frame_driver()` | True while the frame driver ticks. |
| `Lua.package_name()` / `Lua.scripts_dir()` | Quick accessors. |

### `log` — logging

| Function | Description |
|---|---|
| `log.i/d/w/e/v(fmt, ...)` (and long forms `info/debug/...`) | printf-style with Lua values (`%d %f %x %p %s %%`). |
| `log.raw(tag, fmt, ...)` | Write with an explicit logcat tag. |
| `log.set_tag(t)` / `log.get_tag()` | Default tag is `"UnityLua"`. |
| `log.set_file(path, also_logcat=true)` | Open the log file (append). Returns `false` when unwritable. |
| `log.close_file()` | Close it. |
| `log.file_path()` / `log.has_file()` | Introspection. |
| `log.history(limit=50) → {line, ...}` | Most recent lines, oldest-first (512-line ring). |
| `log.on_log(fn) → id` / `log.off_log(id)` | Push listener: `fn(levelLetter, message)`. Dropped on reload. |

### `Class`

```lua
local GO   = class("UnityEngine", "GameObject")
local util = class("Game.Utils")              -- "Ns.Name" also accepted
```

| Member | Description |
|---|---|
| `c.name` / `c.namespace` / `c.full_name` | Names. |
| `c:valid()` | False for failed lookups. |
| `c:method(name, paramCount?) → Method` | Resolve a method (`paramCount` disambiguates overloads, `-1` = any). |
| `c:field(name) → Field` | Resolve a field. |
| `c:new(...)` | Allocate + run a matching `.ctor`. |
| `c:is_a(other)` | Subtype test (walks `parent`). |
| `c:is_valuetype()` / `c:is_enum()` | Kind tests. |
| `c:parent() → Class?` | Base class. |
| `c:methods()` / `c:fields()` | Name arrays. |
| `c:dump() → string` / `c:dump_to(path)` | Il2CppDumper-style class text (fields @offsets, methods @RVAs). |
| `c:methods_detail()` / `c:fields_detail()` | Structured arrays `{name, rva, address, static, ...}`. |

### `Method`

| Member | Description |
|---|---|
| `m.name` / `m.static` / `m.param_count` / `m.signature` / `m.return_type` | Signature info (`m.signature` → `"Single MoveTowards(Vector3, Vector3, Single)"`). |
| `m:call(...)` / `m(...)`) | Invoke. Instance methods take the object first: `m:call(obj, a, b)`. |
| `m:rva()` / `m:address()` / `m:info()` | Code offsets relative to the libil2cpp base / absolute addresses. |
| `hook(m, fn)` / `trace(m, opts)` | Hooks and traces accept the same `Method`. |

Calls marshal: numbers, strings (UTF-8 ↔ UTF-16), objects, enums,
`Vector2/3/4`/`Quaternion`/`Color` (userdata or `{x=..}` tables), boxed
structs, `out`/`ref` via `Ref`. Value-type returns come back as numbers /
math userdata / boxed `Object`s. il2cpp exceptions surface as Lua errors.

### `Field`

```lua
local hp = Player:field("currentHealth")
hp:set(player, 999)        -- instance: pass the object
local s  = SomeClass:field("instance")   -- static field
print(s:get())
```

Reads/writes go through the same typed marshalling as calls; struct fields
box/unbox transparently.

### `Object` (every il2cpp object reference)

| Member | Description |
|---|---|
| `o.valid` / `o:to_string()` / `o:get_class()` / `o:is_a(class)` | Identity. |
| `o:call(name, ...)` | Find-and-call a method on the object's class. |
| `o:method(name)` / `o:field(name)` | Lookups on the object's class. |
| `o:get(name)` / `o:set(name, v)` | Property-style sugar: field first, then `get_X()`/`set_X()`. |
| `o:is_array()` / `o:array_length()` | Array tests (any Il2Cpp array). |
| `o:array_get(i)` / `o:array_set(i, v)` | 1-based typed element access (GC barrier for reference stores). |

Plus Unity sugar on every object (resolves the transform for components):

| Member | Description |
|---|---|
| `o.name` (get/set) / `o.active` (get) / `o.transform` | GameObject basics. |
| `o.position` / `o.local_position` / `o.rotation` / `o.local_rotation` / `o.local_scale` | Transform properties — get and set, math userdata. |
| `o.parent` (get/set) / `o.child_count` / `o:child(i)` | Hierarchy. |
| `o:set_active(bool)` / `o:set_parent(p, worldStays=true)` / `o:destroy()` | Actions. |
| `o:get_component(Class or "Name" or "Ns.Name")` / `o:add_component(...)` | Components. |

### `GameObject` — static helpers

`GameObject.find(name)`, `GameObject.find_with_tag(tag)`, `GameObject.new(...)`.

### Math types

`Vector2(x,y)`, `Vector3(x,y,z)`, `Vector4`, `Quaternion`, `Color` — with
`+ - * / -`(unary) `==`, `tostring`, `:length()`, `:sqr_length()`,
`:normalized()`, `.dot/.distance/.lerp` (as appropriate), and constants
(`Vector3.zero/one/up/...`). Pure userdata math — no il2cpp round-trips.

### `Ref` — by-reference (`out`/`ref`) values

```lua
local outScore = ref(0)                      -- pre-seeded slot
player:call("TryGetScore", outScore)
print(outScore:get())                        -- 42

hook(m, function(ctx)                        -- out params inside hooks:
    local nameRef = ctx.args[1]              -- a Ref
    nameRef:set("modified")
end)
```

| Member | Description |
|---|---|
| `r:get()` / `r:set(v)` | Typed read/write of the pointed-to slot. |
| `r:get_object()` / `r:set_object(obj)` | Box/unbox any value type (e.g. `RaycastHit`). |
| `r.address()` | Raw address (debugging). |

### `il2cpp` — runtime introspection, dumps & arrays

```lua
il2cpp.assemblies()                       -- {"Assembly-CSharp", ...}
il2cpp.class_count([image])               -- all non-system classes / one image
il2cpp.classes("Assembly-CSharp")         -- full class names of an image
il2cpp.find_classes("Player", {limit=50}) -- substring search -> {Class, ...}

il2cpp.dump(scripts_dir .. "/dump.cs", { images = {"Assembly-CSharp"} })
il2cpp.stubs(scripts_dir .. "/stubs.d.lua", { only = "Player" })  -- EmmyLua

local names = il2cpp.array(class("System","String"), { "a", "b" })  -- typed array
local t     = il2cpp.typeof(SomeClass)      -- System.Type object for calls
il2cpp.base_address(); il2cpp.rva_to_address(0x1234)
```

### `trace` — call-flow tracing

```lua
local t = trace(method, { limit = 20 })                     -- single method
local t = trace(class,  { filter = "Move|Jump",             -- class: filter required
                          exclude = {"MoveNext"},
                          log_args = true, log_ret = true,
                          log_timing = true })              -- defaults shown
t:stop(); t:count(); t.active        -- or untrace(t)
```

`[trace]` lines carry the rendered arguments, the original's real return value
and per-call milliseconds — rendered by the bridge itself, so tracing works
even mid-reload and adds no Lua hot-path cost. Traces auto-stop at `limit`.

### `jni` — dynamic Java/Android access

```lua
jni.available()
local ServerSocket = jni.class("java.net.ServerSocket")
local activity = jni.current_activity()          -- UnityPlayer.currentActivity

local sock = ServerSocket:new(8080)              -- ctor overload resolution
sock:call("close")
JavaClass.call_static("name", ...) .get_static("f") .set_static("f", v)
obj:call("name", ...) .get("f") .set("f", v) .to_string() .equals(other)
```

Marshalling: boolean/number/string/nil/JavaObject/JavaClass; Lua tables become
Java arrays for array parameters (element type from the signature). The
JavaVM is captured from `JNI_OnLoad` or `JNI_GetCreatedJavaVMs`; the app
classloader is resolved through `ActivityThread.currentActivityThread()
.getApplication().getClassLoader()` (works on every Android ≥ 5). Lua-held
Java objects are GlobalRefs freed by the userdata's `__gc` — hot reloads
release them automatically. See `examples/webui/` for a complete
`java.nio` HTTP server built on this module.

### `json` / `fs` / `memory` — script utilities

```lua
json.encode({ values = {1, 2, 3}, label = "demo" })  --> '{"label":"demo","values":[1,2,3]}'
local v, err = json.decode('[1, null, 3]')           -- #v == 3, v[2] == json.null
-- object nulls drop the key; array nulls keep the json.null sentinel

fs.list(path) fs.mkdir(path) fs.exists(path) fs.is_dir(path)
fs.read(path) fs.write(path, s) fs.append(path, s) fs.remove(path)

memory.base("libil2cpp.so")            -- load bias
memory.symbol("libunitylua.so", "x")   -- dlsym'd address
memory.section(so, ".text")            -- section address
memory.valid(addr)                     -- maps-checked readability
memory.read_u8/u16/u32/u64(addr)       -- nil when unmapped
memory.read_bytes(addr, n)
memory.write_u8/u16/u32/u64(addr, v)   -- permission-toggled, restored after
memory.write_bytes(addr, s)  memory.fill(addr, v, n)
```

## Hooking semantics

```lua
local h = hook(m, function(ctx) ... end)
```

Inside the callback (runs under the engine's Lua mutex; keep it fast — the
game thread waits):

| Field | Meaning |
|---|---|
| `ctx.this` | Receiver object (`nil` for static methods). |
| `ctx.args[i]` | Typed 1-based arguments — numbers, strings, objects, math userdata, boxed struct `Object`s (edit their fields!), `Ref` for `out`/`ref`. |
| `ctx.skip_original = true` | Do not call the original. Return slot is zeroed unless overridden. |
| `ctx.return_value = v` | Override the result (wins over the callback's own return value). |
| `ctx.id` | Hook id. |

Returning a non-nil value from the callback also overrides the return value.

**Dirty-only write-back (v1.3):** `ctx.args` is a tracked proxy — reading
`ctx.args[i]` never schedules a write; only assignments
(`ctx.args[i] = v`, including `ctx.args[i] = nil` to null an object/string
argument) mark the index dirty, and only dirty indices are marshalled back
into the exact ABI slots **before** the original runs. Unmodified arguments
keep their original bits — no clobbering of untouched struct slots, and
observer-style hooks do zero write-back work. (`Ref:set` on `out`/`ref`
wrappers always writes through, as before.)

```lua
-- skip: make the method do nothing
hook(Player:method("Die", 0), function(ctx) ctx.skip_original = true end)

-- override only
local getInfo = Player:method("GetInfo", 0)
local h2 = hook(getInfo, function(ctx) ctx.return_value = "hacked" end)

-- toggle off / on
h2:unhook()          -- original flow restored (trampoline stays valid)
-- ... re-hook later: hook(m, fn) re-arms the same entry
h:is_active(); h.id
```

Robustness rules baked into the bridge:

- value types are **boxed copies** — mutating `ctx.args[i]:set(...)` fields
  writes back safely; the boxed class must match the parameter exactly,
- write-backs are width-exact (1/2/4/8 bytes, `class_value_size` for structs)
  so adjacent arguments can never be corrupted,
- callback errors are caught: the first 3 are logged, then every 100th, and
  the call forwards to the original untouched,
- struct parameters/returns up to 1 KB; explicit overlapping layouts are
  refused with a clear error (call such methods instead of hooking them).

## Unity version compatibility

The il2cpp *runtime struct layouts* BNM compiles against changed over the
years, so one prebuilt `.so` cannot cover every era. The default build
(`ULE_UNITY_VER=231`) targets **Unity 2022.2 – 6000.x**. The engine logs the
detected `Application.version` at startup; if it does not match the build
target, rebuild with the matching flag:

| `ULE_UNITY_VER` | Unity range |
|---|---|
| `231` (default) | 2022.2 / 2022.3 / 2023.x / Unity 6 (6000.x) |
| `213` | 2021.3.x |
| `203` | 2019.4 – 2020.3 |
| `184` | 2018.1 – 2018.4 |

(Older eras follow BNM's `UNITY_VER` table; see `cmake/BNM_GlobalSettings.hpp.in`.)

## Troubleshooting

| Symptom | Fix |
|---|---|
| `waiting for libil2cpp.so` forever | The game is not IL2CPP (or uses a renamed/packed library — not supported). |
| `BNM could not hook il2cpp via dlsym` | Stripped/obfuscated il2cpp exports; try the JNI loader path (`BNM::Loading::TryLoadByJNI`) from a loader with a `JavaVM`. |
| `no init.lua found yet` | Create `/sdcard/Android/data/<pkg>/files/scripts/init.lua`; on scoped-storage-restricted ROMs use the internal fallback (`/data/data/<pkg>/files/scripts`). |
| Reflection finds nothing / garbage values | Unity version mismatch — check the `Unity version` log line and rebuild with the right `ULE_UNITY_VER`. |
| `hook()` error about a value type | Explicit-layout struct with overlapping/unaligned members or > 1 KB — call instead of hook (still works via runtime invoke). |
| `ffi_closure_alloc failed` in logcat | The device blocks executable closure memory (Android 10 + hardened W^X without memfd/ashmem). Extremely rare on Android 11+; all non-hook features still work. |
| Callback errors flood logcat | The engine throttles to the first 3 then every 100th; fix the script and save to hot-reload. |
| `log.set_file` returns false | The path is unwritable — use `Lua.scripts_dir() .. "/x.log"` (the scripts dir is guaranteed writable). |

## Project layout

```
src/
  engine/    entry.cpp        loader-agnostic bootstrap (+ JavaVM capture)
             engine.cpp       LuaObject RAII, Lua state lifecycle, reload
             hook_registry.cpp hook install/uninstall/introspection (incl. traces)
             dispatcher.cpp   frame driver, main-thread queue, timers, on_unload
             watcher.cpp      whole-directory hot-reload loop, degraded ticks
  bindings/  common.hpp       shared conversion / invoke / stack helpers
             value_conv.cpp   Lua <-> il2cpp value conversion core
             field_access.cpp typed field memory access
             invoke.cpp       runtime_invoke call core
             reflection.cpp   Class/Method/Field/Object usertypes
             unity_core.*     per-class method cache + transform resolution
             unity.cpp        GameObject/Transform sugar
             hooking.cpp      RunHookCallback (hot path) + dirty-only args
             hook_api.cpp     hook()/unhook()/hooks() Lua API
             introspection.cpp il2cpp.* module, dumps, arrays, typeof
             jni_binding.cpp  dynamic JNI reflection module
             trace_api.cpp    trace()/untrace()
             dispatch_binding.cpp Lua scheduling + unity.component()
             json_core.*      json module (host-testable core)
             util_binding.cpp fs + memory modules
             log_binding.cpp  log.*, print, Lua namespace, history/on_log
             math_types.cpp   Vector2/3/4, Quaternion, Color userdata
  support/   il2cpp_api.*     dlsym'd il2cpp C-API table + module base (RVA math)
             signature.*      runtime signature classifier (SigInfo)
             ffi_bridge.*     cif building, closure bind (trace/dispatch modes),
                              GlossHook install
             ffi_types.cpp    struct ffi_type synthesis from il2cpp layout
             jni.*            JavaVM capture, EnvScope, RAII refs, app loader
             log.*            unified logcat + file sink + history ring
             types.hpp        Kind/Variant core value types
             mono_types.hpp   stable mono type constants
tests/       ffi_host_test/   host unit tests for the bridge mechanics
             json_host_test/  host unit tests for the json module
examples/    init.lua + focused, commented example modules (+ webui/ starter)
cmake/       dependency pinning (BNM, GlossHook, libffi, Lua, sol2)
```

## Legal

MIT licensed — see [LICENSE](LICENSE). This is a research/engineering tool
for inspecting and experimenting with software you own or are authorized to
modify. Respect the law and the game publishers' terms.

Third-party components (bundled at build time, all permissively licensed):
[BNM-Android](https://github.com/ByNameModding/BNM-Android) (MIT),
[GlossHook](https://github.com/XMDS/GlossHook) (MIT),
[libffi](https://github.com/libffi/libffi) (MIT),
[Lua](https://github.com/lua/lua) (MIT),
[sol2](https://github.com/ThePhD/sol2) (MIT).
