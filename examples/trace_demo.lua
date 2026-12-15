-- ---------------------------------------------------------------------------
-- trace_demo.lua - call-flow tracing.
--
-- trace() installs hooks that log the call flow WITHOUT a Lua callback in
-- the hot path: the bridge renders arguments, the ORIGINAL's real return
-- value and per-call timing itself (see [trace] lines in logcat / the log
-- file). limit= stops the trace automatically.
--
--   local t = trace(method, { limit = 10 })
--   local t = trace(class, { filter = "Move|Jump", exclude = {"MoveNext"} })
--   t:stop()   /   untrace(t)   /   t.active
-- ---------------------------------------------------------------------------

-- 1) single-method trace with a call budget
local Time = class("UnityEngine", "Time")
local getDt = Time:method("get_deltaTime", 0)
local t1 = trace(getDt, { limit = 5 })
log.i("tracing Time::get_deltaTime (5 calls max; %d method(s))", t1:count())

-- 2) class-level trace: REQUIRES a filter (hooking every method of a class
--    is almost never what you want)
local ok, TC = pcall(class, "UnityEngine", "Transform")
if ok and TC and TC:valid() then
    local okT, tr = pcall(trace, TC, {
        filter = "Rotate|Translate",
        exclude = { "RotateAround" },
        limit = 10,
        log_args = true,     -- default
        log_ret = true,      -- default
        log_timing = true,   -- default (milliseconds per call)
    })
    if okT then
        log.i("class trace armed on %d method(s)", tr:count())
        -- traces auto-stop at their limit; stop early with:
        -- tr:stop()
    else
        log.w("class trace skipped: %s", tostring(tr))
    end
end

-- 3) traces appear in hooks() with trace=true; unhook_all() leaves them
--    alone (use t:stop() / untrace(t) instead)
for _, row in ipairs(hooks()) do
    if row.trace then
        log.d("trace hook #%d active on %s", row.id, row.signature)
    end
end
