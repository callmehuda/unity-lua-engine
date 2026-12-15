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
   │                     ├─ 2. BNM hooks il2cpp_init via GlossHook    │
   │                     ├─ 3. BNM "loaded" event fires (il2cpp thd) │
   │                     ├─ 4. engine attaches + builds the Lua world│
   │                     ├─ 5. runs  .../files/scripts/init.lua      │
   │                     └─ 6. watch loop → hot reload               │
   │                                                                  │
   │  Lua ◀── sol2 ──▶ reflection (BNM) ──▶ il2cpp runtime            │
   │  Lua ◀── libffi closures + GlossHook ──▶ native method hooks     │
   └──────────────────────────────────────────────────────────────────┘
```

| | |
|---|---|
| CI | ![Build](https://github.com/callmehuda/unity-lua-engine/actions/workflows/android-build.yml/badge.svg) |
| License | MIT (deps: BNM MIT, GlossHook MIT, libffi MIT, Lua MIT, sol2 MIT) |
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
- **Dynamic hooking from Lua.** Inline hooks (**GlossHook**) lowered through
  **libffi closures** built from each method's real runtime signature:
  inspect and modify arguments in place — including **value types/structs**
  (boxed objects whose fields you can edit), `Vector2/3/4`, strings and
  objects — skip the original method, override the return value, handle
  by-reference parameters — from a plain Lua function, with **no argument
  count or signature-shape limits**.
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
| Inline hooking | **GlossHook** @ `0647fc8` (MIT) | Production-proven inline/GOT hooking engine (powers AndroidModLoader and its GTA mod ecosystem): thumb/arm/arm64 support, per-hook enable/disable/delete, register-level APIs. Ships prebuilt static libs for ARM/ARM64, so the whole engine links against the exact tested binaries. Replaced Dobby in v1.1. |
| Dynamic FFI | **libffi 3.4.7** (MIT) | Replaces v1.0's pre-generated template bridge grid (~19 000 instantiations, binary bloat, hard 5-argument/signature-shape limits). Each hook now gets one `ffi_closure` whose `ffi_cif` is synthesized from the method's runtime metadata — exact il2cpp AOT ABI for any argument count, integer width, float, and struct (including HFAs such as `Vector3`) on both ABIs, with the same closure slot array reused to call the original via `ffi_call`. | 
| Scripting runtime | **Lua 5.4.9** (MIT) | Modern semantics (integers, generational GC), trivially cross-compiles for both ABIs. LuaJIT was considered, but it pins the language to 5.1, its arm64 story needs `LJ_GC64` tweaks, and modding scripts are not JIT-bound. |
| C++ ↔ Lua bindings | **sol2 v3.5.0** (MIT) | Idiomatic, header-only, full Lua 5.4 support, low-overhead usertypes for the object wrappers and math types. |
| C++ standard | C++20 | Required by BNM. |
| NDK | r27c (clang 18) | Current LTS line; 16 KB-page toolchain support. |

## Architecture

```
src/
├── engine/          startup, lifecycle, script loading, hot reload
│   ├── entry.cpp        constructor / JNI_OnLoad / init() → bootstrap thread
│   ├── engine.cpp       Lua state lifecycle, package + scripts-dir resolution,
│   │                    watch loop (mtime polling, debounce), hook manager,
│   │                    LuaObject GC-handle RAII (copy = fresh handle)
├── support/         the bridge layer (the interesting part)
│   ├── types.hpp        Kind/Variant value model
│   ├── il2cpp_api.*     dlsym-resolved il2cpp C API + UTF-16/8 strings
│   ├── signature.*      runtime signature classification (il2cpp → bridge
│   │                    kinds + scalar widths + struct classes)
│   └── ffi_bridge.*     libffi closure core: ffi_type synthesis from il2cpp
│                        field layouts (cached per class), cif building,
│                        the closure bind function, GlossHook install/enable/
│                        disable
└── bindings/        the Lua-facing API
    ├── log_binding.cpp  log.* (printf-style, custom tag), print, Lua.*
    ├── reflection.cpp   class()/Class/Method/Field/Object + value marshalling
    │                    (boxed struct presentation, sized field access)
    ├── math_types.cpp   Vector2/3/4, Quaternion, Color
    ├── unity.cpp        GameObject/Transform sugar (cached per-class methods)
    └── hooking.cpp      hook()/unhook()/RunHookCallback + Ref (out/ref) type
tests/
└── ffi_host_test/  host (x86_64) unit test of the bridge mechanics: struct
                    fillers, closure→ffi_call forwarding, sized write-back,
                    skip/override, struct mutation (the v1.1 crash case)
cmake/
├── deps.cmake          pinned FetchContent for BNM/GlossHook/libffi/Lua/sol2
├── libffi.cmake         CMake port of libffi 3.4.7 for Android
└── libffi-android/      vendored Android closure patches (runtime memfd +
                        ashmem backends) + fficonfig.h
```

### How hooking works

1. **Classification** — the method's `MethodInfo` is inspected at hook time;
   every parameter and the return value are classified into *bridge kinds*
   (`I` integer slot with its true 1/2/4/8-byte width, `F`/`D` float/double,
   `V2`/`V3`/`V4` homogeneous float aggregates, `Struct` arbitrary value
   types) plus a *Lua presentation* (number, string, object, math type,
   boxed struct, by-ref wrapper).
2. **`ffi_type` synthesis** — integer scalars map to sized `ffi_type`
   variants (ABI-critical: on `armeabi-v7a` an `int` takes one core
   register while a `long` takes an aligned register pair); pointers,
   strings and objects map to `ffi_type_pointer`; `Vector2/3/4`,
   `Quaternion`, `Color`, `Rect` map to static float-aggregate types (HFAs
   travel in FP registers on arm64, exactly like the AOT code); every other
   value type is described **dynamically from the il2cpp field layout**:
   instance fields (with value-type header adjustment, the same math BNM
   uses), nested value types inlined recursively, enums as their underlying
   width, reference fields as pointers, and `sint8` filler elements for
   explicit gaps. `ffi_type.size`/`alignment` are set to the real il2cpp
   values, so libffi never re-layouts them — the element list only drives
   register classification. Types are cached per `Il2CppClass`.
3. **Closures + GlossHook** — `ffi_prep_closure_loc` binds the cif to a
   shared bind function (user data = the `HookData*`), and `GlossHook`
   redirects the method's `methodPointer` to the closure's callable. No
   hand-written machine-code stubs, no compile-time signature grid: one
   ~40-line bind function covers every signature.
4. **The bind function** — receives the call with the exact callee ABI:
   argument slots are exposed as `void** avalue` (register spills and stack
   slots alike). It runs the Lua callback with each argument presented per
   its classification (structs are **boxed** — `il2cpp_value_box` — so
   scripts read/write their fields), writes possibly modified values back
   into the slots with **sized** copies, then either skips the original
   (zeroing the return slot, applying any override), or forwards through
   `ffi_call(cif, trampoline, ret, avalue)` — the same cif and slot array,
   which is precisely the symmetry libffi was designed for.
5. **Re-entrancy & threading** — all Lua execution is serialized by a
   *recursive* mutex, so hooks firing on game threads while scripts run is
   safe, and a hook callback may itself call hooked methods. Unhooking uses
   GlossHook's per-hook `Disable` (the trampoline stays valid for in-flight
   calls); soft-unhooked or reloading hooks forward to the original with
   near-zero overhead. Callback errors are caught, throttled, and logged —
   never propagated into the game.

### The v1.1 SIGSEGV fix (struct-parameter crash)

Hooking methods with struct/value-type parameters (for example
`bool Game::IsUnlocked(TouhouChess.CharacterEntry)`) crashed with a
backtrace ending in `UleBridge → RunHookCallback → MakeObject →
~LuaObject → libil2cpp.so`. Root causes, all fixed:

1. **`LuaObject` shared GC handles.** The wrapper owned an il2cpp GC handle
   freed in its destructor, but had implicit copy semantics: every copy
   (one stack local in `MakeObject`, the Lua-side userdata, every sol2
   pass-through) shared the *same* handle. The first destructor freed it,
   the second double-freed it inside `libil2cpp.so`, and any use in between
   dereferenced a dangling handle. `LuaObject` is now a proper RAII type:
   copies allocate their own handle on the same target, moves transfer
   ownership, destruction frees exactly one handle.
2. **Structs were either mis-marshalled or rejected.** The old template
   grid had no true struct representation: ≤ 8-byte structs were pushed
   through integer slots and anything larger was refused. With the libffi
   bridge, structs are described by their real layout (see above) and
   presented to Lua as boxed objects; modified values are unboxed back
   into the exact argument slot bytes.
3. **Oversized write-backs.** The old bridge wrote whole 8-byte `Variant`
   cells; the new one performs width-exact writes (1/2/4/8 bytes for
   scalars, `class_value_size` bytes for structs) into the packed libffi
   slots, so adjacent arguments can no longer be corrupted.

### Unity 6 (6000.x): GC handles are pointer-sized

Unity 6 widened `Il2CppGCHandle` from `uint32_t` to `uintptr_t`, so
`il2cpp_gchandle_new` returns a full 64-bit value on arm64-v8a. v1.1.0
declared the dlsym'd `gchandle_new` / `gchandle_get_target` /
`gchandle_free` entry points — and `LuaObject::handle` — as `uint32_t`, which
silently truncated the upper half of every handle: target lookups returned
garbage and handle frees crashed inside `libil2cpp.so`. Since v1.1.1 all GC
handle storage is `uintptr_t`: the full value is kept on 64-bit, and the
representation stays bit-identical to the old 32-bit handles on older Unity
versions and on armeabi-v7a (where `uintptr_t` *is* 32-bit).

### Calling methods from Lua

Reflection calls go through `il2cpp_runtime_invoke` with automatically
marshalled `params[]` (boxed value types, direct references, `out`/`ref`
slots), which supports *any* signature, including generic instantiations and
by-reference parameters.

## Build from source

Requirements: Android NDK r27+ (older NDKs back to r25 work), CMake ≥ 3.22,
Ninja.

```bash
pip install 'cmake==3.31.6' ninja      # or your distro's cmake/ninja
export NDK=/path/to/android-ndk-r27d

./build.sh                            # both ABIs → build/<abi>/libunitylua.so
./build.sh arm64-v8a                  # single ABI
ULE_UNITY_VER=213 ./build.sh          # target Unity 2021.3 games
```

Dependencies (BNM, GlossHook, libffi, Lua, sol2) are fetched automatically at
configure time — exact pinned commits/tarballs, no submodules, fully
reproducible.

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

After building, run the host-side bridge unit tests (no device needed):

```bash
(cd tests/ffi_host_test && cmake -B build && cmake --build build && ./build/ffi_host_test)
```

They validate the exact marshalling patterns the engine uses — struct
filler layout, closure→`ffi_call` forwarding, sized write-backs,
skip/override and struct mutation — against the same libffi sources the
Android build compiles. CI runs them on every push.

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

- **Any argument count** (capped at 32 for sanity; il2cpp methods stay well
  below)
- **Any parameter type**: integers of every width (`bool`, `byte`, `char`,
  `short`, `int`, `long`, enums, `IntPtr`…), `float`/`double`, strings,
  objects/arrays, pointers, `Vector2/3/4`, `Quaternion`, `Color`, `Rect`,
  **and arbitrary user structs** — described from their runtime field
  layout, presented as boxed objects with readable/writable fields
- **Returns of the same type set**, including struct returns

`hook()` raises a descriptive Lua error only for genuinely unmarshalleable
signatures (explicit-layout structs with overlapping/unaligned members,
  > 1 KB value types, by-ref returns). Everything else works out of the box;
  `method:call` remains available for any signature at all.

Notes:

- Unity messages (`Update`, `Start`, …) are ordinary methods here — the
  inline hook catches every call site, not only il2cpp-dispatched ones.
- Calling a hooked method from Lua routes through the hook (expected; guard
  with a flag if you need the raw behaviour).
- `out`/`ref` parameters are presented as `Ref` objects (see above).
- Struct arguments arrive **boxed**: `ctx.args[i]:get("hp")`,
  `ctx.args[i]:set("hp", 99)`; modifications are written back before the
  call continues. Returning a boxed struct (`ctx.return_value = obj`)
  overrides struct returns.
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
| Crash inside `libil2cpp.so` when hooking / copying objects on Unity 6 | Fixed in v1.1.1 (pointer-sized `Il2CppGCHandle`); update to a current build. |
| `hook()` error about a value type | Explicit-layout struct with overlapping/unaligned members or > 1 KB — call instead of hook (still works via runtime invoke). |
| `ffi_closure_alloc failed` in logcat | The device blocks executable closure memory (Android 10 + hardened W^X without memfd/ashmem). Extremely rare on Android 11+; all non-hook features still work. |
| Callback errors flood logcat | The engine throttles to the first 3 then every 100th; fix the script and save to hot-reload. |

## Project layout

```
unity-lua-engine/
├── .github/workflows/android-build.yml   CI: host bridge tests + both ABIs
│                                        → GitHub Releases
├── cmake/            deps.cmake (pinned FetchContent), libffi.cmake (Android
│                     port), libffi-android/ (closure patches + config),
│                     BNM_GlobalSettings.hpp.in (GlossHook-wired BNM config)
├── examples/init.lua rich, commented example mod
├── src/engine/       bootstrap, lifecycle, watch loop
├── src/support/      libffi bridge layer (ffi_type synthesis, closures,
│                     classification, il2cpp API)
├── src/bindings/     Lua API modules
└── tests/            host unit tests for the bridge mechanics
```

## Legal

MIT licensed. Intended for modding games you own, research, education and
prototyping. Respect each game's terms of service — especially in
multiplayer titles, using this engine can and will get accounts banned. The
authors take no responsibility for misuse.
