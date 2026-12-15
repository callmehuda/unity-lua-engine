-- ---------------------------------------------------------------------------
-- reflection_demo.lua - classes, methods, fields, objects and out-params.
--
-- Uses only classes every Unity game ships (plus guarded game-specific
-- examples - replace the names with your game's, from its dump.cs).
-- ---------------------------------------------------------------------------

-- --- Class lookup (three spellings) ---------------------------------------
local Time = class("UnityEngine", "Time")
local GO   = class("UnityEngine.GameObject")     -- "Ns.Name" also works

print("Time class:", Time.full_name, "is valuetype:", Time:is_valuetype())

-- Enumerate members to discover what a class offers:
local names = GO:methods()
log.i("GameObject has %d methods (first 5: %s)",
      #names, table.concat(names, ", ", 1, math.min(5, #names)))

-- --- Static members ---------------------------------------------------------
-- Time.time / Time.frameCount are properties -> call their getters:
local getTime  = Time:method("get_time", 0)
local getFrame = Time:method("get_frameCount", 0)
log.i("time = %.3f, frame = %d", getTime:call(), getFrame:call())

-- --- Static method call with an argument ------------------------------------
-- GameObject.FindGameObjectWithTag(string) -> GameObject
local findByTag = GO:method("FindGameObjectWithTag", 1)
local okFind, player = pcall(function() return findByTag:call("Player") end)
player = (okFind and player) or nil

-- --- Game-specific class (guarded - may not exist in your game) -------------
local okCls, Player = pcall(class, "Game", "PlayerController")
Player = (okCls and Player and Player:valid()) and Player or nil

if player and player.valid then
    log.i("found a 'Player'-tagged object: %s", player:to_string())

    -- property sugar: field first, then get_X()/set_X()
    log.i("active=%s name=%s", tostring(player.active), player.name)

    if Player then
        -- explicit method call with arguments:
        -- Player:method("set_name", 1):call(player, "Renamed")

        -- instance field (guarded: fields are game-specific):
        local okF, hpField = pcall(function() return Player:field("currentHealth") end)
        if okF and hpField then
            log.i("player hp: %s", tostring(hpField:get(player)))
            -- hpField:set(player, 999)
        else
            log.w("no 'currentHealth' field on %s", Player.full_name)
        end
    end
else
    log.w("no 'Player' tag in this scene - skipped the object examples")
end

-- --- Constructors -----------------------------------------------------------
-- GameObject has a ctor GameObject(string name):
local go = GO:new("UnityLua-Example")
if go and go.valid then
    log.i("created %s", go.name)
    go:destroy()          -- UnityEngine.Object.Destroy
end

-- --- out / ref parameters ----------------------------------------------------
-- C#:  bool Int32.TryParse(string s, out int result)
local Int32 = class("System", "Int32")
local slot = ref(0)                       -- pre-seeded out-slot
local okParse, parsed = pcall(function()
    return Int32:method("TryParse", 2):call("12345", slot)
end)
if okParse then
    log.i("TryParse -> %s, value = %s", tostring(parsed), tostring(slot:get()))
end

-- --- Errors are Lua errors ----------------------------------------------------
-- Bad lookups throw readable messages; wrap risky calls in pcall (full
-- patterns in safety_demo.lua):
local ok2, err = pcall(function()
    return class("NoSuch", "Class")
end)
if not ok2 then log.w("expected failure: %s", tostring(err)) end
