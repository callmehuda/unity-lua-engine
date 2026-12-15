-- ---------------------------------------------------------------------------
-- component_demo.lua - custom MonoBehaviour from Lua.
--
-- IL2CPP AOT cannot create new types at runtime, so unity.component()
-- BORROWS an existing game script class (a MonoBehaviour-derived class from
-- the game's own assemblies), attaches it to a hidden DontDestroyOnLoad
-- GameObject and hooks the lifecycle methods with an instance filter:
-- only OUR instance runs the Lua handlers, the game's own instances of
-- that class are untouched.
--
-- The ctx is the standard hook ctx (ctx.this is the component object).
-- ---------------------------------------------------------------------------

local okUp = Lua.frame_driver()
if not okUp then
    -- the driver start doubles as the "can we borrow a class" probe
    Lua.run_on_main(function() end)   -- triggers a lazy driver start
end

-- A component with an update loop. Pass class = "Ns.Name" to force a
-- specific game class (one with the lifecycle methods you need).
local ok, comp = pcall(unity.component, {
    -- class = "Game.Spinner",   -- uncomment to force a borrow class
    start = function(ctx)
        log.i("component start: %s on %s",
              tostring(ctx.this), tostring(ctx.this:get_class()))
    end,
    update = function(ctx)
        -- per-frame work for OUR component only
        spins = (spins or 0) + 1
        if spins % 300 == 0 then
            log.d("component update alive (%d spins)", spins)
        end
    end,
    fixed_update = function(ctx)
        -- physics-rate work (50 Hz by default)
    end,
    on_destroy = function(ctx)
        log.i("component destroyed (scene change or :destroy())")
    end,
})

if ok then
    log.i("unity.component attached: borrowed %s", comp.class)
    log.i("  instance = %s", tostring(comp.instance))
    log.i("  active=%s  (comp:stop() unhooks, comp:destroy() removes the object)",
          tostring(comp.active()))
    -- comp:destroy()   -- when done
else
    log.w("unity.component unavailable: %s", tostring(comp))
    log.w("(no borrowable MonoBehaviour class in this game yet - try again "
          .. "after the first scene loaded, or pass class= manually)")
end

-- on_unload: clean the component up on hot reload
Lua.on_unload(function()
    if ok and comp and comp.active() then
        comp:destroy()
        log.i("component destroyed by on_unload")
    end
end)
