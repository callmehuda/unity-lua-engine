-- ---------------------------------------------------------------------------
-- logging_demo.lua - logcat + file logging.
--
-- While a log file is open (see init.lua), everything below is appended to
-- it as well: log.* calls, print(), script error reports and engine
-- diagnostics. Format per line: "2026-12-16 12:00:00.123 [I][UnityLua] msg"
-- ---------------------------------------------------------------------------

-- Levels (short and long names exist):
log.v("verbose message")
log.d("debug message")
log.i("info message")
log.w("warning")
log.e("error")

-- printf-style formatting with Lua values:
log.i("player %s has %d hp (%.1f%%), ptr=%p", "Hero", 42, 99.9, 0x1234)

-- print() is the same sink (tab-separated, like stock Lua):
print("mixed", "values", 123, true)

-- Custom logcat tag (tag-scoped filtering is a logcat concept, so this one
-- does NOT go through the file sink):
log.raw("MyTag", "hello from MyTag")

-- Change the default tag for log.* / print (affects the file sink too):
-- log.set_tag("MyMod")

-- File control:
if log.has_file() then
    log.i("currently logging to %s", log.file_path())
end
-- log.close_file()                  -- stop file logging
-- log.set_file(Lua.scripts_dir() .. "/other.log", false)  -- file only

-- Script errors are captured too: an error here would appear in the file as
-- an [E] line with the full message (see safety_demo for how to guard).
