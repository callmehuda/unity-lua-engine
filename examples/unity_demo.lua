-- ---------------------------------------------------------------------------
-- unity_demo.lua - GameObject / Transform sugar and math types.
--
-- All of this works on any object: GameObjects, Components, Transforms -
-- the properties resolve the transform automatically for components.
-- ---------------------------------------------------------------------------

-- --- Find things ----------------------------------------------------------
local player = GameObject.find("Player")                 -- by name
-- local enemy  = GameObject.find_with_tag("Enemy")      -- by tag
-- local go     = GameObject.new("Name")                 -- create one

if not player or not player.valid then
    log.w("no GameObject named 'Player' - skipping unity_demo")
    return
end

log.i("player name=%s active=%s", player.name, tostring(player.active))

-- --- Transforms & math ----------------------------------------------------
-- Read a position (a Vector3 userdata - pure Lua math, no round-trips):
local pos = player.position
log.i("player at %s", tostring(pos))

-- Set it with math userdata or a plain table:
player.position = Vector3(pos.x, pos.y + 10.0, pos.z)
player.local_position = { x = 0, y = 0, z = 0 }     -- table sugar works too

-- Rotation is a Quaternion; scale is a Vector3:
local rot = player.rotation
log.i("rotated by yaw-ish 90 degrees: %s", tostring(Quaternion(0, 1, 0, 1)))
player.local_scale = player.local_scale * 2.0        -- operator sugar

-- --- Hierarchy ------------------------------------------------------------
local parent = player.parent
if parent then
    log.i("parent=%s with %d children", parent.name, parent.child_count)
    local first = parent:child(0)
    if first then log.i("first child: %s", first.name) end
end
-- Re-parent (worldStays defaults to true):
-- player:set_parent(otherTransform, false)
-- player.parent = otherTransform

-- --- Components -----------------------------------------------------------
local transform = player.transform
log.i("transform component: %s", transform:to_string())

-- By class, by short name, or by full name:
local rb = player:get_component("Rigidbody")
-- local rb  = player:get_component(class("UnityEngine", "Rigidbody"))
-- local rb  = player:get_component("UnityEngine.Rigidbody")
if rb and rb.valid then
    log.i("rigidbody found: %s", rb:to_string())
    -- anything the component exposes works through the generic API:
    -- rb:set("mass", 0.5)
end
-- player:add_component("AudioSource")

-- --- Math helpers (all offline, no il2cpp calls) --------------------------
local a, b = Vector3(1, 2, 3), Vector3(4, 5, 6)
log.i("a+b=%s |a|=%.2f a.b=%d dist=%.2f lerp=%s",
      tostring(a + b), a:length(), Vector3.dot(a, b),
      Vector3.distance(a, b), tostring(Vector3.lerp(a, b, 0.5)))

local dir = (b - a):normalized()
log.i("normalized direction: %s", tostring(dir))
