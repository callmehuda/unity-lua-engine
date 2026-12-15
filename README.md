# UnityLua

**A production-ready, universal Lua scripting engine for Unity IL2CPP games on Android.**

One `libunitylua.so` injects a full Lua 5.4 runtime into any IL2CPP game
(`arm64-v8a` + `armeabi-v7a`), exposes reflection over game classes, Unity
primitives and dynamic method hooking to plain Lua scripts, and hot-reloads
them from the device's storage while the game is running — no recompile, no
reinstall, no game patching beyond loading the library.

```
   ┌──────────────────────────────────────────────────────────────────┐
   │ game process                                                     │
   │                                                                  │
   │  loader (Zygisk / injector / System.loadLibrary)                 │
   │      └─▶ libunitylua.so  __attribute__((constructor))            │
   │              └─▶ bootstrap thread (main thread never blocks)    │
   │                     ├─ 1. wait for libil2cpp.so to be mapped    │
   │                     ├─ 2. BNM hooks il2cpp_init via Dobby        │
   │                     ├─ 3. BNM "loaded" event fires (il2cpp thd) │
   │                     ├─ 4. engine attaches + builds the Lua world│
   │                     ├─ 5. runs  .../files/scripts/init.lua      │
   │                     └─ 6. watch loop → hot reload               │
   │                                                                  │
   │  Lua ◀── sol2 ──▶ reflection (BNM) ──▶ il2cpp runtime            │
   │  Lua ◀── typed bridges + Dobby ──▶ native method hooks           │
   └──────────────────────────────────────────────────────────────────┘
```

| | |
|---|---|
| CI | ![Build](https://github.com/OWNER/unity-lua-engine/actions/workflows/android-build.yml/badge.svg) |
| License | MIT (deps: BNM MIT, Dobby Apache-2.0, Lua MIT, sol2 MIT) |
| Targets | `arm64-v8a`, `armeabi-v7a`, Android 5.0+ (API 21), 16 KB-page ready |
| Unity | 2022.2 – 6000.x out of the box; rebuild flags for 2018.4 – 2021.3 |

---

## Table of contents

1. [Features](#features)
2. [Stack choices (and why)](#stack-choices-and-why)
3. [Architecture](#architecture)
4. [Build from source](#build-from-source)
5. [Deploying into a game](#deploying-into-a-game)
6. [Quick start](#quick-start)
7. [Lua API reference](#lua-api-reference)
8. [Hooking semantics](#hooking-semantics)
9. [Hot reload](#hot-reload)
10. [Unity version compatibility](#unity-version-compatibility)
11. [Troubleshooting](#troubleshooting)
12. [Project layout](#project-layout)
13. [Legal](#legal)

---

## Features

- **Loader-agnostic, non-blocking bootstrap.** The library's constructor
  (or `JNI_OnLoad`, or an explicit `init()` export) spawns a detached thread
  that waits for `libil2cpp.so` and for `il2cpp_init` to complete. The main
  thread is never blocked, and injection before or after engine startup both
  work (BNM's late-init hook covers late attachment).
- **Runtime package detection.** The host package name is resolved from
  `/proc/self/cmdline` (with `UnityEngine.Application.identifier` and an
  override file as fallbacks) to locate the per-game scripts directory.
- **Script execution without crash risk.** Scripts run inside a protected
  Lua world; every error — syntax, runtime, bad reflection calls, hook
  callback failures — is routed to `logcat` (tag `UnityLua`) with a Lua
  traceback instead of crashing the game.
- **Hot reload.** Editing `init.lua` (or any module it `require`s) rebuilds
  the whole Lua world within about a second: hooks are released, the state
  is recreated, `init.lua` runs again from the top.
- **Full reflection.** Find classes/methods/fields by name across all game
  assemblies, read/write static and instance fields, allocate objects and
  call constructors, invoke any method with automatically marshalled
  arguments (objects, strings, enums, `out`/`ref` parameters, Vector
  types…).
- **Dynamic hooking from Lua.** Inline hooks (Dobby) with compile-time typed
  bridges: inspect and modify arguments in place, skip the original method,
  override the return value, handle by-reference parameters — from a plain
  Lua function.
- **Unity sugar.** `GameObject.find`, `go.transform.position`,
  `t.local_scale`, `get_component`, `destroy`, cached method lookups, plus
  pure-Lua `Vector2/3/4`, `Quaternion` and `Color` math types with the usual
  operators and helpers.
- **Production build.** Pinned dependencies, reproducible FetchContent
  builds, GitHub Actions CI building both ABIs and publishing them to
  GitHub Releases, 16 KB page alignment (Android 15+), stripped release
  artifacts.

## Stack choices (and why)

| Concern | Choice | Rationale |
|---|---|---|
| IL2CPP reflection | **BNM-Android v2.5.2** (MIT) | The most complete runtime IL2CPP reflection library for Android: class/method/field lookup by name across all images, GC-safe object handling, `il2cpp_init` hooking with late-init support, Unity 5.6–6000.x metadata support. |
| Inline hooking | **Dobby** @ `e9fe7fb` (Apache-2.0) | Battle-tested in the Android modding ecosystem, ARM + ARM64 relocation/trampoline support, `DobbyDestroy` (needed by BNM's late-init unhook). Pinned to the last pre-refactor commit (2023-04) because upstream master is mid-refactor and does not build for `armeabi-v7a`; two small configure-time patches keep the pinned commit linking on modern NDKs (see `cmake/deps.cmake`). |
| Scripting runtime | **Lua 5.4.9** (MIT) | Modern semantics (integers, generational GC), trivially cross-compiles for both ABIs. LuaJIT was considered, but it pins the language to 5.1, its arm64 story needs `LJ_GC64` tweaks, and modding scripts are not JIT-bound. |
| C++ ↔ Lua bindings | **sol2 v3.5.0** (MIT) | Idiomatic, header-only, full Lua 5.4 support, low-overhead usertypes for the object wrappers and math types. |
| C++ standard | C++20 | Required by BNM. |
| NDK | r27d (clang 18) | Current LTS line; 16 KB-page toolchain support. |

## Architecture

```
src/
├── engine/          startup, lifecycle, script loading, hot reload
│   ├── entry.cpp        constructor / JNI_OnLoad / init() → bootstrap thread
│   ├── engine.cpp       Lua state lifecycle, package + scripts-dir resolution,
│   │                    watch loop (mtime polling, debounce), hook manager
├── support/         the bridge layer (the interesting part)
│   ├── types.hpp        Kind/Variant value model
│   ├── il2cpp_api.*     dlsym-resolved il2cpp C API + UTF-16/8 strings
│   ├── signature.*      runtime signature classification (il2cpp → bridge kinds)
│   ├── bridges_core.cpp micro-stub writer, hook installation, registry keys
│   ├── bridges_grid.hpp the typed bridge template + grid builder
│   └── bridges_*.cpp    one TU per return kind instantiating the grid
└── bindings/        the Lua-facing API
    ├── log_binding.cpp  log.* (printf-style, custom tag), print, Lua.*
    ├── reflection.cpp   class()/Class/Method/Field/Object + value marshalling
    ├── math_types.cpp   Vector2/3/4, Quaternion, Color
    ├── unity.cpp        GameObject/Transform sugar (cached per-class methods)
    └── hooking.cpp      hook()/unhook()/RunHookCallback + Ref (out/ref) type
```

### How hooking works

1. **Classification** — the method's `MethodInfo` is inspected at hook time;
   every parameter and the return value are classified into a small set of
   *bridge kinds* (`I` integer/pointer slot, `F`/`D` float/double,
   `V2`/`V3`/`V4` homogeneous float aggregates) plus a *Lua presentation*
   (number, string, object, math type, by-ref wrapper).
2. **Typed bridges** — a compile-time grid of ~19 000 tiny template functions
   covers the practical signature space. The bridge for a signature receives
   the call with the exact C ABI of the original method (the il2cpp AOT
   convention appends a trailing `const MethodInfo*`, which the grid accounts
   for), converts register arguments into `Variant` cells, and runs the Lua
   callback.
3. **Micro-stubs** — `DobbyHook` needs a per-hook replacement function, so
   each hook gets a 28-byte (arm64) / 16-byte (arm32) hand-assembled stub
   that loads its `HookData*` into the scratch register (`x16`/`ip`) and
   tail-jumps to the typed bridge. The bridge captures that register with an
   inline `asm` before anything else can clobber it (the whole 32-bit build
   is compiled in ARM mode to keep the stub/bridge boundary simple).
4. **Re-entrancy & threading** — all Lua execution is serialized by a
   *recursive* mutex, so hooks firing on game threads while scripts run is
   safe, and a hook callback may itself call hooked methods. Soft-unhooked or
   reloading hooks forward to the original with near-zero overhead. Callback
   errors are caught, throttled, and logged — never propagated into the game.

### Calling methods from Lua

Reflection calls go through `il2cpp_runtime_invoke` with automatically
marshalled `params[]` (boxed value types, direct references, `out`/`ref`
slots), which supports *any* signature, including generic instantiations and
by-reference parameters — no bridge grid needed for calls.

## Build from source

Requirements: Android NDK r27+ (older NDKs back to r25 work with the same
patches), CMake ≥ 3.22, Ninja.

```bash
pip install 'cmake==3.31.6' ninja      # or your distro's cmake/ninja
export NDK=/path/to/android-ndk-r27d

./build.sh                            # both ABIs → build/<abi>/libunitylua.so
./build.sh arm64-v8a                  # single ABI
ULE_UNITY_VER=213 ./build.sh          # target Unity 2021.3 games
```

Dependencies (BNM, Dobby, Lua, sol2) are fetched and patched automatically at
configure time — exact pinned commits, no submodules, fully reproducible.

Manual CMake equivalent:

```bash
cmake -B build/arm64-v8a -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-21 \
    -DCMAKE_BUILD_TYPE=Release -DULE_UNITY_VER=231
cmake --build build/arm64-v8a --target unitylua
```

CMake options:

| Option | Default | Meaning |
|---|---|---|
| `ULE_UNITY_VER` | `231` | il2cpp struct-layout target (see [compatibility](#unity-version-compatibility)) |
| `ULE_BNM_LOGS` | `ON` | Route BNM's error/warning logs to logcat (tag `UnityLua/BNM`) |

After building, `tools/check_bridges.py <path/to/libunitylua.so>` disassembles
every generated bridge and verifies the ABI contract (the `x16`/`ip` context
register is captured before anything else can clobber it). CI runs it on both
ABIs; it needs the NDK's `llvm-objdump`/`llvm-nm` on `PATH` or
`NDK_TOOLCHAIN_BIN` set.

## Deploying into a game

The engine is loader-agnostic. Any mechanism that gets `libunitylua.so`
loaded into the game process works:

- **Zygisk module** (recommended; no APK modification): place the library for
  the device's ABI in your module and `dlopen` it from
  `preAppSpecialize`/`postAppSpecialize`, or use an existing generic loader.
- **LGL mod menu / Cube / etc.**: add `libunitylua.so` to the loader's lib
  set — the constructor bootstraps itself.
- **APK edit**: add the `.so` to `lib/<abi>/` and load it (e.g. via a smali
  `System.loadLibrary("unitylua")` in the application class).
- **Debug builds**: `LD_PRELOAD` through `wrap.sh`.

Script placement (resolved automatically at runtime):

```
/sdcard/Android/data/<package.name>/files/scripts/init.lua     ← primary
/data/data/<package.name>/files/scripts/init.lua               ← fallback
$UNITY_LUA_SCRIPTS_DIR                                          ← override
```

## Quick start

```bash
adb shell mkdir -p /sdcard/Android/data/com.example.game/files/scripts
adb push examples/init.lua /sdcard/Android/data/com.example.game/files/scripts/
adb logcat -s UnityLua MyMod
```

A minimal mod:

```lua
-- freeze the game's timescale
local Time = class("UnityEngine.Time")
Time:field("timeScale"):set(nil, 0.0)

-- block all damage
local Player = class("Assembly-CSharp", "Player")
hook(Player:method("TakeDamage"), function(ctx)
    ctx.args[1] = 0.0
end)
```

Save the file — the engine notices within about a second and rebuilds.

## Lua API reference

### Globals

| API | Description |
|---|---|
| `class("Ns.Name")` / `class("Ns", "Name")` / `class("Assembly", "Ns", "Name")` | Find a class (throws with a readable error when not found). `find_class` is an alias. |
| `hook(method, fn)` → `HookHandle` | Install a runtime hook (see below). |
| `unhook_all()`, `hooks()` | Manage/inspect hooks. |
| `ref([init])` / `new_ref([init])` | Create an `out`/`ref` slot for method calls. |
| `print(...)` | Goes to logcat (INFO). |
| `vec2/vec3/vec4/quat(...)` | Shorthand constructors. |

### `Lua` — engine info & control

| API | Description |
|---|---|
| `Lua.info()` | Table: `version`, `package`, `unity`, `abi`, `scripts_dir`, `hooks`. |
| `Lua.reload()` | Request a hot reload (performed safely by the watcher thread). |
| `Lua.package_name()`, `Lua.scripts_dir()` | Environment shortcuts. |

### `log` — logcat

| API | Description |
|---|---|
| `log.v/d/i/w/e(fmt, ...)` | printf-style logging (`%d %f %s %x %p %%`). |
| `log.raw(tag, fmt, ...)` | Log with an explicit tag. |
| `log.set_tag(t)` / `log.get_tag()` | Default tag is `UnityLua`. |

### `Class`

| API | Description |
|---|---|
| `c.name`, `c.namespace`, `c.full_name`, `c.valid` | Metadata. |
| `c:method("Name"[, paramCount])` → `Method` | Lookup (throws when missing). |
| `c:field("name")` → `Field` | Lookup (throws when missing). |
| `c:methods()`, `c:fields()` | Name lists. |
| `c:new(...)` | Allocate + run the matching `.ctor`. |
| `c:is_a(other)`, `c:is_valuetype()`, `c:is_enum()`, `c:parent()` | Type relations. |

### `Method`

| API | Description |
|---|---|
| `m.name`, `m.static`, `m.param_count`, `m.return_type`, `m.signature` | Metadata. |
| `m:call(obj, ...)` / `m(...)` | Invoke. Instance methods take the object first; statics pass `nil`. Any signature works (runtime invoke). |

### `Field`

| API | Description |
|---|---|
| `f.name`, `f.static` | Metadata. |
| `f:get(obj)` / `f:set(obj, value)` | Read/write instance (pass the object) or static (pass `nil`) fields, including enum constants. |

### `Object` (every il2cpp object reference)

| API | Description |
|---|---|
| `o.valid`, `o:to_string()` | Basics. |
| `o:get_class()`, `o:is_a(class)` | Type info. |
| `o:call("Method", ...)` | Invoke a method by name on the object. |
| `o:get("prop")` / `o:set("prop", v)` | Field-or-property get/set (`get_X`/`set_X` fallback). |
| `o:field("name")` / `o:method("name")` | Typed lookups on the object's class. |
| `o.name` | `UnityEngine.Object` name (read/write). |
| `o.active` | `activeSelf` (read) / `SetActive(bool)` (write). |
| `o.transform` | The `Transform` (works on GameObjects and Components). |
| `o.position`, `o.local_position` | `Vector3` get/set (auto-resolves the transform). |
| `o.rotation`, `o.local_rotation` | `Quaternion` get/set. |
| `o.local_scale` | `Vector3` get/set. |
| `o.parent` (get/set), `o.child_count`, `o:child(i)` | Hierarchy. |
| `o:set_active(bool)`, `o:destroy()` | Actions. |
| `o:get_component(classOrName)`, `o:add_component(classOrName)` | Components (by `Class` or `"Rigidbody"`-style name). |

### `GameObject`

| API | Description |
|---|---|
| `GameObject.find(name)` | `GameObject.Find`. |
| `GameObject.find_with_tag(tag)` | `FindWithTag`. |
| `GameObject.new([name])` | Create a `GameObject`. |

### Math types

`Vector2` (`x`,`y`), `Vector3` (`x`,`y`,`z`), `Vector4`/`Quaternion`
(`x`,`y`,`z`,`w`), `Color` (`r`,`g`,`b`,`a`) with `+`, `-`, `*`, unary `-`,
`==`, `tostring`, and members: `length`, `sqr_length`, `normalized`,
`Vector3.dot/cross/distance/lerp/move_towards`, `Quaternion.euler/slerp/
angle_between`, `Quaternion:euler_angles()`, color constants, axis/one/zero
constants. Where a `Vector3` is expected you may also pass a table
`{x=…,y=…,z=…}`.

### `Ref` — by-reference (`out`/`ref`) values

Hook callbacks receive `out`/`ref` arguments as `Ref` objects; `ref()` makes
new slots for calls:

| API | Description |
|---|---|
| `r:get()` / `r:set(v)` | Read/write the slot (typed by the parameter). |
| `r:get_object()` | **Box** the pointed-to value (works for *any* struct, e.g. `RaycastHit`) into an `Object` you can reflect over. |
| `r:set_object(boxed)` | Unbox a boxed value back into the slot. |
| `r:address()` | Raw address (advanced). |

## Hooking semantics

```lua
local h = hook(SomeClass:method("TakeDamage"), function(ctx)
    -- ctx.args[i]     typed arguments (1-based), assignable in place
    -- ctx.this        receiver object (nil for static methods)
    -- ctx.skip_original = true      -- don't call the original
    -- ctx.return_value = v          -- override the result
    -- returning a non-nil value also overrides the result
end)

h:unhook()          -- soft unhook (original behaviour restored)
h:is_active()
```

Decision table:

| Callback action | Original called? | Caller receives |
|---|---|---|
| nothing | yes (with possibly modified args) | original result |
| `ctx.args[k] = v` | yes, with the new value | original result |
| `ctx.return_value = v` | yes | `v` |
| `return v` | yes | `v` |
| `ctx.skip_original = true` | no | type default (0/false/null) |
| `ctx.skip_original = true` + `return v` | no | `v` |

Signature coverage (per method, excluding `this` and the hidden
`MethodInfo*`):

- **0–3 arguments, any supported type** (`int`/`bool`/enum/pointer/object/
  string/`float`/`double`/`Vector2`/`Vector3`/`Vector4`/`Quaternion`/`Color`)
- **4 arguments**: primitives, or primitives + exactly one struct argument
- **5 arguments**: primitives only

Returns of the same type set are supported. Outside the grid, `hook()`
raises a descriptive Lua error (use `method:call` instead — it supports any
signature). The grid is trivially extendable in `bridges_grid.hpp`; each
return kind lives in its own TU to keep build memory sane.

Notes:

- Unity messages (`Update`, `Start`, …) are ordinary methods here — the
  inline hook catches every call site, not only il2cpp-dispatched ones.
- Calling a hooked method from Lua routes through the hook (expected; guard
  with a flag if you need the raw behaviour).
- `out`/`ref` parameters are presented as `Ref` objects (see above).
- Hook callbacks serialize on a global Lua mutex — keep them fast.

## Hot reload

The watcher thread polls `init.lua` in every scripts directory (~2.5×/s,
mtime+size based, ~0.8 s debounce). On change (or `Lua.reload()`):

1. hooks are released (soft-unhooked),
2. the Lua state is closed (finalizers free il2cpp GC handles),
3. a fresh state is created and `init.lua` runs again.

Multi-file mods: sibling `.lua` files are `require()`-able
(`package.path` is set to the scripts directory).

## Unity version compatibility

The il2cpp *runtime struct layouts* BNM compiles against changed over the
years, so one prebuilt `.so` cannot cover every era. The default build
(`ULE_UNITY_VER=231`) targets **Unity 2022.2 – 6000.x**. The engine logs the
detected `Application.version` at startup; if it does not match the build
target, rebuild with the matching flag:

| `ULE_UNITY_VER` | Unity range |
|---|---|
| `231` (default) | 2022.2 / 2022.3 / 2023.x / Unity 6 |
| `213` | 2021.3.x |
| `203` | 2019.4 – 2020.3 |
| `184` | 2018.1 – 2018.4 |

(Older eras follow BNM's `UNITY_VER` table; see `cmake/BNM_GlobalSettings.hpp.in`.)

## Troubleshooting

| Symptom | Fix |
|---|---|
| `waiting for libil2cpp.so` forever | The game is not IL2CPP (or uses a renamed/packed library — not supported). |
| `BNM could not hook il2cpp via dlsym` | Stripped/obfuscated il2cpp exports; try the JNI loader path (`BNM::Loading::TryLoadByJNI`) from a loader with a `JavaVM`. |
| `no init.lua found yet` | Create `/sdcard/Android/data/<pkg>/files/scripts/init.lua`; on scoped-storage-restricted ROMs use the internal fallback or `UNITY_LUA_SCRIPTS_DIR`. |
| Reflection finds nothing / garbage values | Unity version mismatch — check the `Unity version` log line and rebuild with the right `ULE_UNITY_VER`. |
| `unsupported hook signature` | Signature outside the bridge grid (see above) — call instead of hook, or extend the grid and rebuild. |
| Callback errors flood logcat | The engine throttles to the first 3 then every 100th; fix the script and save to hot-reload. |

## Project layout

```
unity-lua-engine/
├── .github/workflows/android-build.yml   CI: both ABIs → GitHub Releases
├── cmake/            deps.cmake (pinned FetchContent + patches),
│                     BNM_GlobalSettings.hpp.in (Dobby-wired BNM config)
├── examples/init.lua rich, commented example mod
├── src/engine/       bootstrap, lifecycle, watch loop
├── src/support/      bridge layer (stubs, grid, classification, il2cpp API)
└── src/bindings/     Lua API modules
```

## Legal

MIT licensed. Intended for modding games you own, research, education and
prototyping. Respect each game's terms of service — especially in
multiplayer titles, using this engine can and will get accounts banned. The
authors take no responsibility for misuse.
