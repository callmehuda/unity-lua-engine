-- ---------------------------------------------------------------------------
-- hooking_demo.lua - runtime method hooking.
--
--   ctx.this            receiver (nil for statics)
--   ctx.args[i]         typed arguments (1-based)
--   ctx.skip_original   do not call the original
--   ctx.return_value    override the result
--
-- One hook per method: hooking an already-hooked method throws. Unhook
-- first (the entry re-arms on the next hook() call).
-- ---------------------------------------------------------------------------

-- Pick a method that exists in the current game & scene. Time.deltaTime is
-- a safe universal demo (static property getter, 0 args, float return).
local Time = class("UnityEngine", "Time")
local getDt = Time:method("get_deltaTime", 0)

-- --- 1) Inspect: observe every call ---------------------------------------
local inspect = hook(getDt, function(ctx)
    -- static method -> ctx.this is nil. Returning nothing (or nil) means
    -- "run the original normally".
    log.d("get_deltaTime called (hook #%d)", ctx.id)
end)

-- --- 2) Override the return value -----------------------------------------
-- One hook per method: release the inspector first...
inspect:unhook()

-- ...then arm an override. The engine writes the value into the float
-- return slot after the original ran (or instead of it, with skip_original).
local slowed = hook(getDt, function(ctx)
    ctx.return_value = 0.5            -- "slow motion"
end)

-- --- 3) Skip the original entirely ----------------------------------------
-- Game-specific method (guarded - skipped when absent):
local okCls, Player = pcall(class, "Game", "PlayerController")
if okCls and Player and Player:valid() then
    local okDie, die = pcall(function() return Player:method("Die", 0) end)
    if okDie and die then
        hook(die, function(ctx)
            log.i("blocked Die() for %s", tostring(ctx.this))
            ctx.skip_original = true  -- method body never runs
        end)
    end

    -- --- 4) Modify arguments (incl. struct fields) ------------------------
    -- Example signature: void TakeDamage(int amount)
    local okTd, takeDamage = pcall(function()
        return Player:method("TakeDamage", 1)
    end)
    if okTd and takeDamage then
        hook(takeDamage, function(ctx)
            local dmg = ctx.args[1]
            log.i("TakeDamage(%s) on %s -> redirected to 0",
                  tostring(dmg), tostring(ctx.this))
            ctx.args[1] = 0            -- written back into the ABI slot
        end)
    end
end

-- Example with a struct parameter (any value type works, e.g. the
-- TouhouChess.CharacterEntry pattern):
-- local Game = class("Game")
-- hook(Game:method("IsUnlocked", 1), function(ctx)
--     local entry = ctx.args[1]           -- boxed CharacterEntry object
--     log.i("entry hp=%s id=%s",
--           tostring(entry:get("hp")), tostring(entry:get("id")))
--     entry:set("hp", 999)                -- field edits are written back
--     ctx.return_value = true
-- end)

-- --- 5) out / ref parameters arrive as Ref ---------------------------------
-- hook(m, function(ctx)
--     local outRef = ctx.args[2]          -- an out param is a Ref wrapper
--     outRef:set("rewritten")
-- end)

-- --- Introspection & control -------------------------------------------------
for _, h in ipairs(hooks()) do
    log.i("hook #%d %s active=%s calls=%d errors=%d",
          h.id, h.signature, tostring(h.active), h.calls, h.errors)
end

-- slowed:unhook()      -- restore normal time
-- slowed:is_active(); slowed.id
-- unhook_all()

-- Hot reload note: saving any script file soft-disables every hook and
-- re-runs init.lua (which re-installs these hooks).

-- --- 4) Dirty-only write-back (v1.3) --------------------------------------
-- Only arguments the callback ASSIGNS are marshalled back into the call;
-- reads never trigger a write-back. Unmodified args keep their exact
-- original bits (important for structs: no accidental clobbering).
local Player = class("Game", "PlayerController")
local okSpeed, setSpeed = pcall(function()
    return Player:method("SetSpeed", 1)
end)
if okSpeed and setSpeed then
    hook(setSpeed, function(ctx)
        local v = ctx.args[1]        -- read: no write-back implied
        log.d("SetSpeed(%s) called", tostring(v))
        ctx.args[1] = (v or 1) * 2   -- write: ONLY this arg is written back
    end)
end
