-- ---------------------------------------------------------------------------
-- timers_demo.lua - main-thread scheduling + hot-reload cleanup.
--
--   Lua.run_on_main(fn)   run fn on the next main-thread tick
--   Lua.on_update(fn)     per-frame handler (returns an id for off_update)
--   Lua.after(sec, fn)    one-shot timer (fractional seconds ok)
--   Lua.on_unload(fn)     cleanup hook before a hot reload destroys the state
--
-- All of these need the frame driver (a borrowed game MonoBehaviour class
-- ticking on the Unity main thread). The engine starts it lazily and, while
-- it is unavailable, run_on_main/after degrade to the watcher cadence and
-- on_update reports an error - see the [driver] log lines.
-- ---------------------------------------------------------------------------

-- 1) run something on the main thread (safe for Unity APIs)
Lua.run_on_main(function()
    log.i("hello from the Unity main thread (frame driver: %s)",
          tostring(Lua.frame_driver()))
end)

-- 2) per-frame handler with an id; off_update removes it.
--    on_update throws when no frame driver exists - guard with pcall.
local okUp, updateId = pcall(Lua.on_update, function()
    -- keep per-frame work tiny; this fires 30-120 times per second.
    -- Demo: count frames until 300, then remove ourselves.
    frames = (frames or 0) + 1
    if frames % 100 == 0 then
        log.i("%d frames seen", frames)
        if frames >= 300 then
            Lua.off_update(updateId)
            log.i("on_update demo finished")
        end
    end
end)
if okUp then
    log.i("on_update registered as #%d", updateId)
    -- remove it right away instead? Lua.off_update(updateId)
else
    log.w("on_update unavailable: %s", tostring(updateId))
end

-- 3) one-shot timers (fractional seconds); cancel with cancel_timer(id)
Lua.after(0.5, function()
    log.i("0.5s timer fired")
end)
local cancelMe = Lua.after(10, function()
    log.w("this should never run - cancelled below")
end)
Lua.cancel_timer(cancelMe)

-- a chained timer: re-arms itself
local function tick(n)
    Lua.after(1, function()
        log.d("chained timer tick %d", n)
        if n < 3 then tick(n + 1) end
    end)
end
tick(1)

-- 4) on_unload: called right before a hot reload tears the Lua state down.
--    Close sockets, cancel timers, release handles you own here.
Lua.on_unload(function()
    log.i("unloading: timers demo state = %d frame(s)", frames or 0)
end)

log.i("timers demo ready (frame driver: %s)", tostring(Lua.frame_driver()))
