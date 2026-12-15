-- ---------------------------------------------------------------------------
-- my_module.lua - multi-file layout with require() and shared state.
--
-- Put your own modules next to init.lua; the engine's package.path covers
-- the scripts directory, so a plain require("my_module") works:
--
--     local M = require("my_module")
--
-- Modules are plain Lua: state survives until the next hot reload, when
-- the whole Lua world restarts (so persist anything important to disk via
-- the io library, or rebuild it lazily after reload).
-- ---------------------------------------------------------------------------

local M = {}

local state = {
    loadedAt = nil,       -- filled on first use
    seenScenes = {},
}

--- Return (and lazily build) something expensive, e.g. a resolved class.
local Player = nil
function M.playerClass()
    if Player == nil then
        local ok, c = pcall(class, "Game", "PlayerController")
        Player = (ok and c and c:valid()) and c or false
    end
    return Player or nil
end

--- Count unique scene names the module has observed.
function M.noteScene(name)
    if not state.seenScenes[name] then
        state.seenScenes[name] = true
        state.loadedAt = state.loadedAt or os.time()
        log.i("my_module: first time in scene '%s' (loaded at %s)",
              name, tostring(state.loadedAt))
    end
    local n = 0
    for _ in pairs(state.seenScenes) do n = n + 1 end
    return n
end

--- Persist across hot reloads using the io library (enabled since v1.2).
--- Data is written next to the scripts, in the engine-guaranteed dir.
function M.saveCounter(n)
    local path = Lua.scripts_dir() .. "/my_module_counter.txt"
    local f = io.open(path, "w")
    if not f then
        log.w("cannot open %s for writing", path)
        return false
    end
    f:write(tostring(n), "\n")
    f:close()
    return true
end

function M.loadCounter()
    local path = Lua.scripts_dir() .. "/my_module_counter.txt"
    local f = io.open(path, "r")
    if not f then return 0 end
    local n = tonumber(f:read("*l") or "0") or 0
    f:close()
    return n
end

--- Example: a hook installed by the module (re-armed on every reload by
--- re-requiring this module from init.lua).
function M.installSampleHook()
    local cls = M.playerClass()
    if not cls then return false end
    local ok, m = pcall(function() return cls:method("TakeDamage", 1) end)
    if not ok or not m then return false end
    local counter = M.loadCounter()
    hook(m, function(ctx)
        counter = counter + 1
        M.saveCounter(counter)                    -- survives reloads
        log.i("my_module: damage event #%d (amount %d)",
              counter, ctx.args[1] or -1)
    end)
    return true
end

return M
