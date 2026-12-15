-- ===========================================================================
-- UnityLua example init.lua
-- ---------------------------------------------------------------------------
-- Deploy to:
--   /sdcard/Android/data/<package.name>/files/scripts/init.lua
--
-- This file is executed once the game's il2cpp runtime is fully initialized.
-- Edit it and save - the engine hot-reloads automatically (~1 s debounce):
-- the Lua world is rebuilt from scratch and init.lua runs again.
--
-- IMPORTANT: at il2cpp-ready time the first scene may not be loaded yet, so
-- GameObject lookups can legitimately return nil early on. Hook a Unity
-- message (Update/Start/Awake) or re-run on a timer if you need scene state.
-- Wrap risky sections in pcall() so a single failure cannot kill the rest.
-- ===========================================================================

-- --------------------------------------------------------------------------
-- 0. banner + environment
-- --------------------------------------------------------------------------
log.set_tag("MyMod")                       -- logcat tag (default "UnityLua")

log.i("==================================================");
log.i("  UnityLua %s injected into %s", Lua.version, Lua.package_name())
log.i("  Unity: %s  |  ABI: %s", Lua.info().unity or "?", Lua.info().abi)
log.i("  scripts dir: %s", Lua.scripts_dir())
log.i("==================================================");

-- print() is routed to logcat as well (INFO level)
print("hello from Lua! 1 + 1 =", 1 + 1)

-- --------------------------------------------------------------------------
-- 1. math types
-- --------------------------------------------------------------------------
local pos = Vector3.new(0, 10, 0)
local dir = (Vector3.forward + Vector3.up):normalized()
log.d("dist=%.2f  dir=%s", Vector3.distance(pos, Vector3.zero), tostring(dir))

local spin = Quaternion.euler(0, 45, 0)     -- degrees
log.d("spin=%s  euler=%s", tostring(spin), tostring(spin:euler_angles()))

-- --------------------------------------------------------------------------
-- 2. reflection: classes, fields, statics, method calls
-- --------------------------------------------------------------------------
-- find a class (any of the three forms works)
local Application = class("UnityEngine.Application")
-- local Application = class("UnityEngine", "Application")
-- local Application = class("UnityEngine.CoreModule", "UnityEngine", "Application")

-- static property via its getter method (statics need no instance)
local get_version = Application:method("get_version")
log.i("Application.version = %s", get_version:call(nil))

-- static field read/write through the reflection API
-- (example: UnityEngine.Time.timeScale lives as a static field)
local Time = class("UnityEngine.Time")
local timeScale = Time:field("timeScale")
log.i("timeScale = %.3f", timeScale:get(nil))
-- timeScale:set(nil, 2.0)   -- uncomment for 2x game speed

-- --------------------------------------------------------------------------
-- 3. scene objects (guard against "scene not loaded yet")
-- --------------------------------------------------------------------------
local function dump_object(name)
    local go = GameObject.find(name)
    if not go then
        log.w("GameObject.Find(%q) -> null (scene not ready?)", name)
        return
    end
    log.i("found %s  active=%s", name, tostring(go.active))
    local tr = go.transform
    if tr then
        log.i("  position = %s", tostring(tr.position))
        log.i("  local_scale = %s", tostring(tr.local_scale))
        log.i("  children = %s", tostring(tr.child_count))
    end
end

pcall(dump_object, "Player")          -- replace with a name from YOUR game
pcall(dump_object, "Main Camera")

-- generic object reflection works on ANY instance you get hold of:
--   obj:call("MethodName", args...)
--   obj:get("propertyName")
--   obj:field("fieldName"):get()

-- --------------------------------------------------------------------------
-- 4. hooking game logic
-- --------------------------------------------------------------------------
-- Example A: UnityEngine.Time.get_time - a safe, universal demo target.
--   * ctx.args[1..n]  are the declared arguments (typed!)
--   * ctx.this        is the receiver (nil for static methods)
--   * ctx.skip_original = true  -> original is not called
--   * ctx.return_value  = v     -> override what the caller receives
--   * returning a non-nil value also overrides the result
local TimeCls = class("UnityEngine.Time")

local hTime = hook(TimeCls:method("get_time"), function(ctx)
    -- call through untouched 10 times, then freeze time for one frame
    ctx.calls = (ctx.calls or 0) + 1
    if ctx.calls % 10 == 0 then
        ctx.return_value = 999.0          -- override the return value
    end
end)
log.i("hook installed: %s", hTime.id)

-- Example B: the classic "god mode" pattern for YOUR game (adjust names!):
--
-- local Player = class("Assembly-CSharp", "Game.Player")
-- local takeDamage = Player:method("TakeDamage")          -- (float amount)
--
-- local hGod = hook(takeDamage, function(ctx)
--     local amount = ctx.args[1]
--     log.d("TakeDamage blocked: %.1f", amount)
--     ctx.args[1] = 0.0        -- modify the argument in place
--     -- ctx.skip_original = true        -- or skip the original entirely
--     -- ctx.return_value = 0            -- ...and decide the result
-- end)

-- Example C: struct / value-type parameters (the v1.1 headline feature).
-- Struct args arrive as boxed objects: read/write their fields, and the
-- modified value is written back before the original runs. This exact
-- pattern used to SIGSEGV in v1.0 (bool Game::IsUnlocked(SomeStruct)):
--
-- local Game = class("Assembly-CSharp", "Game")
-- hook(Game:method("IsUnlocked"), function(ctx)
--     local entry = ctx.args[1]            -- boxed TouhouChess.CharacterEntry
--     log.i("entry.id=%d hp=%d unlocked=%s",
--           entry:get("id"), entry:get("hp"), tostring(entry:get("unlocked")))
--     entry:set("hp", 999)                 -- modify a struct field in place
--     -- ctx.skip_original = true          -- or bypass the game's logic
--     -- ctx.return_value = true           -- ...and force the result
-- end)

-- Example D: out/ref parameters arrive as ref() wrappers:
--
-- local Physics = class("UnityEngine.Physics")
-- local rb = ... -- a Rigidbody wrapper
-- local hit = ref()                          -- out RaycastHit slot
-- if Physics:method("Linecast"):call(nil, from, to, hit) then
--     local point = hit:get_object():field("point"):get()
--     log.i("hit at %s", tostring(point))
-- end

-- --------------------------------------------------------------------------
-- 5. hook inspection + teardown helpers
-- --------------------------------------------------------------------------
for _, info in ipairs(hooks()) do
    log.i("hook #%d active=%s calls=%d  %s",
          info.id, tostring(info.active), info.calls, info.signature)
end

-- hTime:unhook()     -- remove a single hook (soft unhook)
-- unhook_all()       -- remove every hook installed by this script

-- --------------------------------------------------------------------------
-- 6. hot reload
-- --------------------------------------------------------------------------
-- Save this file (or any module it requires) and the engine rebuilds the
-- whole Lua world within about a second: hooks installed by the previous
-- run are released and init.lua runs again from the top.
-- You can also request a reload programmatically (deferred, safe):
-- Lua.reload()

-- multi-file mods: sibling .lua files are require()-able
-- local config = require("config")   -- loads scripts/config.lua
