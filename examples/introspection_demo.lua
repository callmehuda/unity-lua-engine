-- ---------------------------------------------------------------------------
-- introspection_demo.lua - full IL2CPP introspection at runtime.
--
--   il2cpp.assemblies()               list loaded images
--   il2cpp.class_count([image])       count classes (all / one image)
--   il2cpp.classes(image)             list full class names of an image
--   il2cpp.find_classes(pat, opts)    search classes (substring match)
--   cls:dump() / cls:dump_to(path)    Il2CppDumper-style class text
--   cls:methods_detail()/fields_detail()
--   il2cpp.dump(path, {images=})      dump classes to a file
--   il2cpp.stubs(path, {only=})       EmmyLua/LuaLS .d.lua stubs
--   il2cpp.array(cls, tbl)            typed array for C# calls
--   il2cpp.typeof(cls)                System.Type object
--   il2cpp.base_address() / m:rva()   RVA math
-- ---------------------------------------------------------------------------

-- 1) what is loaded?
local images = il2cpp.assemblies()
log.i("%d image(s) loaded", #images)
for _, n in ipairs(images) do
    if n:find("Assembly%-CSharp") or n:find("Game") then
        log.i("  game image: %s (%d classes)", n, il2cpp.class_count(n))
    end
end
log.i("non-system classes in total: %d", il2cpp.class_count())

-- 2) find classes by name (substring; use { image = ... } to scope)
local found = il2cpp.find_classes("Player", { limit = 10 })
for _, cls in ipairs(found) do
    log.i("found %s", cls:full_name())
end

-- 3) detail view of one class (guarded: games differ)
local ok, TC = pcall(class, "UnityEngine", "Transform")
if ok and TC and TC:valid() then
    local m = TC:method("Rotate", 0)
    log.i("Transform::Rotate rva=0x%x address=0x%x",
          m:rva(), m:address())

    -- methods with RVAs; fields with offsets
    local mds = TC:methods_detail()
    log.i("Transform declares %d method(s)", #mds)
    local fds = TC:fields_detail()
    for _, f in ipairs(fds) do
        log.d("  field %s %s @0x%x", f.type, f.name, f.offset)
    end

    -- full dump of the class
    log.d("%s", TC:dump())
end

-- 4) arrays + System.Type for calling C# APIs that need them
local okGO, GO = pcall(class, "UnityEngine", "GameObject")
if okGO and GO and GO:valid() then
    -- a Lua table becomes a typed Il2Cpp array (element class from `cls`)
    local names = il2cpp.array(class("System", "String"), { "Alpha", "Beta" })
    log.i("array length = %d, [2] = %s", names:array_length(),
          tostring(names:array_get(2)))
    names:array_set(1, "Gamma")           -- write back through the GC barrier

    -- FindObjectsOfTypeAll wants a System.Type:
    local okF, findAll = pcall(function() return GO:method("FindObjectsOfTypeAll", 1) end)
    if okF and findAll then
        local t = il2cpp.typeof(GO)
        local objs = findAll:call(t)
        if objs and objs:is_array() then
            log.i("%d GameObject-ish object(s) alive", objs:array_length())
        end
    end
end

-- 5) whole-game dumps (heavy: run once, not per hot-reload)
--    Uncomment on demand:
-- local n = il2cpp.dump(Lua.scripts_dir() .. "/dump.cs",
--                       { images = { "Assembly-CSharp" } })
-- log.i("dumped %d classes", n)
-- il2cpp.stubs(Lua.scripts_dir() .. "/stubs.d.lua",
--              { only = "Player" })
