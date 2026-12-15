-- ---------------------------------------------------------------------------
-- safety_demo.lua - error handling patterns for scripts that run in a
-- production process. The engine already:
--   * catches hook callback errors (logs the first 3, then every 100th,
--     and forwards the call to the original untouched),
--   * survives hot reloads and dead object references (LuaObject owns its
--     GC handle; a collected object reads as invalid, not crash),
-- but your init code should still be defensive around game-specific
-- lookups.
-- ---------------------------------------------------------------------------

-- --- 1) Guarded lookup helpers --------------------------------------------
local function try_class(...)
    local ok, c = pcall(class, ...)
    if ok and c and c:valid() then return c end
    log.w("class %s not available in this build/scene", tostring(select(1, ...)))
    return nil
end

local function try_method(cls, name, argc)
    local ok, m = pcall(function() return cls:method(name, argc) end)
    if ok and m then return m end
    return nil
end

local Game = try_class("Game", "GameManager")
if Game then
    -- --- 2) Object validity before use ------------------------------------
    local getInstance = try_method(Game, "get_instance", 0)
    if getInstance then
        local ok, inst = pcall(function() return getInstance:call() end)
        if ok and inst and inst.valid then
            log.i("game manager ready: %s", inst:to_string())

            -- every read can fail if the object died between calls:
            local ok2, score = pcall(function() return inst:get("score") end)
            if ok2 then
                log.i("score = %s", tostring(score))
            else
                log.w("could not read score: %s", tostring(score))
            end
        end
    end
end

-- --- 3) Safe hook wrappers --------------------------------------------------
-- Wrap callbacks so YOUR bugs never disturb the game flow (the engine
-- would forward to the original anyway, but this also silences the error
-- spam and lets you react):
local function safe_hook(method, fn)
    return hook(method, function(ctx)
        local ok, err = pcall(fn, ctx)
        if not ok then
            log.e("hook error: %s", tostring(err))
            -- leave ctx untouched: original runs as-is
        end
    end)
end

-- --- 4) Rate-limited logging in hot paths -----------------------------------
-- A callback that fires every frame should not log every frame:
local logged = 0
local function frame_log(fmt, ...)
    logged = logged + 1
    if logged <= 3 or logged % 600 == 0 then   -- first 3, then every 600th
        log.i("[%d] " .. fmt, logged, ...)
    end
end

-- --- 5) Fail-soft module pattern --------------------------------------------
-- Return a table API from a module; everything that can fail returns nil
-- plus a message instead of throwing across module boundaries.
local M = {}
function M.findPlayer()
    local ok, p = pcall(GameObject.find, "Player")
    if ok and p and p.valid then return p end
    return nil, "player not in scene"
end

return M
