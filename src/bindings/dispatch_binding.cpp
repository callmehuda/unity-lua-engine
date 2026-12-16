// ---------------------------------------------------------------------------
// Main-thread scheduling + custom MonoBehaviour bridge (Lua-facing side):
//
//   Lua.run_on_main(fn)          run fn on the next main-thread tick
//   Lua.on_update(fn) -> id      per-frame handler (needs the frame driver)
//   Lua.off_update(id)
//   Lua.after(sec, fn) -> id     one-shot timer (seconds, fractional ok)
//   Lua.cancel_timer(id)
//   Lua.on_unload(fn)            cleanup hook before a hot reload tears the
//                                 Lua state down (close sockets / handles)
//   Lua.frame_driver()           true when the frame driver is running
//
//   unity.component({
//       class = "Game.Spinner",      -- optional: force the borrowed class
//       game_object = go,            -- optional: attach to an existing GO
//       start = function(ctx) end,
//       update = function(ctx) end,
//       fixed_update = function(ctx) end,
//       on_gui = function(ctx) end,
//       on_destroy = function(ctx) end,
//   }) -> component handle
//
// The component is a BORROWED game script class added to a hidden
// DontDestroyOnLoad GameObject; each requested lifecycle method is hooked
// with an instance filter, so the game's own instances of that class are
// untouched. ctx is the standard hook ctx (ctx.this is the component).
// ---------------------------------------------------------------------------
#include "bindings.hpp"

#include "unity_core.hpp"
#include "support/bnm_all.hpp"
#include "support/log.hpp"

namespace ule::bindings {

using il2cpp::Il2CppObject;
using il2cpp::Il2CppClass;
using il2cpp::Il2CppArray;

namespace {

// resolved AddComponent(Type) / DontDestroyOnLoad(obj) / Destroy(obj)
BNM::MethodBase GoAddComponent() {
    BNM::Class goCls("UnityEngine", "GameObject");
    if (!goCls) return {};
    return FindMethodSmart(goCls, "AddComponent", 1, true);
}
BNM::MethodBase ObjectDontDestroy() {
    BNM::Class objCls("UnityEngine", "Object");
    if (!objCls) return {};
    return objCls.GetMethod("DontDestroyOnLoad", 1);
}
BNM::MethodBase ObjectDestroy() {
    BNM::Class objCls("UnityEngine", "Object");
    if (!objCls) return {};
    return objCls.GetMethod("Destroy", 1);
}

} // namespace

// ---------------------------------------------------------------------------
// LuaObject/GO helpers for component creation
// ---------------------------------------------------------------------------

namespace {

Il2CppObject* CreateHiddenGameObject(const char* name) {
    BNM::Class goCls("UnityEngine", "GameObject");
    if (!goCls) throw std::runtime_error("UnityEngine.GameObject missing");
    Il2CppObject* go = il2cpp::api.object_new(goCls.GetClass());
    if (!go) throw std::runtime_error("GameObject allocation failed");
    BNM::MethodBase ctor = goCls.GetMethod(".ctor", 0);
    if (ctor.IsValid()) {
        il2cpp::Il2CppException* exc = nullptr;
        il2cpp::api.runtime_invoke(ctor.GetInfo(), go, nullptr, &exc);
        if (exc) throw std::runtime_error("GameObject ctor threw");
    }
    sol::state_view lua = EngineLua();
    // name it (best effort)
    BNM::MethodBase setName = goCls.GetMethod("set_name", 1);
    if (setName.IsValid()) {
        sol::object a[1] = {sol::make_object(lua, std::string(name))};
        InvokeMethod(lua, setName, CachedMethodSig(setName), go, 1, a);
    }
    return go;
}

} // namespace

// ---------------------------------------------------------------------------
// Module open
// ---------------------------------------------------------------------------

void OpenDispatchBinding(sol::state& lua) {
    // --- extend the Lua namespace (created in log_binding.cpp) ---------------
    // Guard: binding a nil global to sol::table raises a Lua error outside
    // any protected call and aborts the process at boot. If "Lua" is missing
    // or not a table (module opened standalone, OpenAll order regressed),
    // create it so this module still opens cleanly.
    sol::object existingNS = lua["Lua"];
    sol::table LuaNS = existingNS.is<sol::table>()
                           ? existingNS.as<sol::table>()
                           : lua.create_table("Lua");

    LuaNS.set_function("run_on_main", [](sol::function fn) {
        Engine& e = Engine::Get();
        e.RequestDriverStart();          // best effort; degrades if unavailable
        e.QueueMain(std::move(fn));
    });
    LuaNS.set_function("on_update", [](sol::function fn) -> size_t {
        Engine& e = Engine::Get();
        if (!e.HasFrameDriver()) {
            e.RequestDriverStart();
            if (!e.HasFrameDriver())
                throw std::runtime_error(
                    "on_update needs the frame driver and no borrowable "
                    "MonoBehaviour class was found (see the [driver] log line; "
                    "try again after the game finished loading)");
        }
        return e.AddUpdateHandler(std::move(fn));
    });
    LuaNS.set_function("off_update", [](size_t id) {
        return Engine::Get().RemoveUpdateHandler(id);
    });
    LuaNS.set_function("after", [](double seconds, sol::function fn) -> uint64_t {
        Engine& e = Engine::Get();
        e.RequestDriverStart();
        return e.AddTimer(seconds, std::move(fn));
    });
    LuaNS.set_function("cancel_timer", [](uint64_t id) {
        return Engine::Get().CancelTimer(id);
    });
    LuaNS.set_function("on_unload", [](sol::function fn) {
        Engine::Get().AddUnloadCallback(std::move(fn));
    });
    LuaNS.set_function("frame_driver", []() {
        return Engine::Get().HasFrameDriver();
    });

    // ---- unity.component ----------------------------------------------------
    sol::table unityNS = lua.create_table("unity");

    unityNS.set_function("component",
        [](sol::this_state ts, sol::table spec) {
            sol::state_view lua2(ts);
            Engine& e = Engine::Get();

            // handlers (the ctx is the standard hook ctx; ctx.this = component)
            struct Want { const char* lua; const char* cs; };
            static const Want kLifecycle[] = {
                {"start",       "Start"},
                {"update",      "Update"},
                {"fixed_update","FixedUpdate"},
                {"on_gui",      "OnGUI"},
                {"on_destroy",  "OnDestroy"},
            };
            int wantCount = 0;
            for (const Want& w : kLifecycle) {
                sol::object h = spec[w.lua];
                if (h.get_type() == sol::type::function) ++wantCount;
            }
            if (wantCount == 0)
                throw std::runtime_error(
                    "unity.component: pass at least one of start/update/"
                    "fixed_update/on_gui/on_destroy");

            // class = "Ns.Name" (optional)
            std::string requested;
            sol::object cls = spec["class"];
            if (cls.get_type() == sol::type::string) requested = cls.as<std::string>();

            // borrow a class (avoid the frame driver's class)
            std::string avoid = DriverClassName();
            BNM::Class borrow = FindBorrowClass(
                requested, avoid.empty() ? nullptr : avoid.c_str());
            if (!borrow)
                throw std::runtime_error(
                    "unity.component: no borrowable MonoBehaviour class found" +
                    (requested.empty() ? std::string()
                                       : " for class='" + requested + "'") +
                    "; pass class= with a game script class that has the "
                    "lifecycle methods you need");

            // host object: existing game_object or a fresh hidden one
            Il2CppObject* host = nullptr;
            sol::object goArg = spec["game_object"];
            if (goArg.is<LuaObject>()) host = ObjectTarget(&goArg.as<LuaObject>());
            if (!host) host = CreateHiddenGameObject("ule_component");

            // DontDestroyOnLoad for our own hidden objects
            if (!goArg.is<LuaObject>()) {
                BNM::MethodBase ddl = ObjectDontDestroy();
                if (ddl.IsValid()) {
                    sol::object a[1] = {MakeObject(EngineLua(), host)};
                    InvokeMethod(EngineLua(), ddl, CachedMethodSig(ddl), nullptr, 1, a);
                }
            }

            // AddComponent(typeof borrow)
            BNM::MethodBase addC = GoAddComponent();
            Il2CppClass* borrowK = borrow.GetClass();
            if (!addC.IsValid() || !borrowK ||
                !il2cpp::api.type_get_object)
                throw std::runtime_error("AddComponent unavailable");
            sol::object targ = MakeObject(EngineLua(),
                                          il2cpp::api.type_get_object(&borrowK->byval_arg));
            sol::object comp = InvokeMethod(EngineLua(), addC,
                                            CachedMethodSig(addC), host, 1, &targ);
            Il2CppObject* instance =
                comp.is<LuaObject>() ? ObjectTarget(&comp.as<LuaObject>()) : nullptr;
            if (!instance)
                throw std::runtime_error("AddComponent returned nothing");

            // hook each requested lifecycle method with an instance filter
            sol::table handle = lua2.create_table();
            std::vector<uint64_t> ids;
            int installed = 0;
            for (const Want& w : kLifecycle) {
                sol::object h = spec[w.lua];
                if (h.get_type() != sol::type::function) continue;
                BNM::MethodBase m = borrow.GetMethod(w.cs, 0);
                if (!m.IsValid() || !m.GetInfo() || !m.GetInfo()->methodPointer) {
                    LOGW("[component] %s has no %s method; handler ignored",
                         ClassFullNameOf(borrow).c_str(), w.cs);
                    continue;
                }
                uint64_t id = e.InstallLuaHook(m, h.as<sol::function>(), instance);
                ids.push_back(id);
                handle[w.lua] = id;
                ++installed;
            }
            if (installed == 0)
                throw std::runtime_error(
                    "unity.component: the borrowed class has none of the "
                    "requested lifecycle methods");

            handle["instance"] = comp;
            handle["class"] = ClassFullNameOf(borrow);
            handle.set_function("stop", [ids]() {
                int n = 0;
                for (uint64_t id : ids)
                    if (Engine::Get().UnhookById(id)) ++n;
                return n;
            });
            handle.set_function("active", [ids]() {
                for (uint64_t id : ids) {
                    HookData* hd = Engine::Get().HookById(id);
                    if (hd && hd->active.load()) return true;
                }
                return false;
            });
            handle.set_function("destroy", [ids, instance, host]() {
                int n = 0;
                for (uint64_t id : ids)
                    if (Engine::Get().UnhookById(id)) ++n;
                BNM::MethodBase destroy = ObjectDestroy();
                if (destroy.IsValid() && host) {
                    sol::object a[1] = {MakeObject(EngineLua(), host)};
                    InvokeMethod(EngineLua(), destroy, CachedMethodSig(destroy),
                                 nullptr, 1, a);
                }
                (void) instance;
                return n;
            });
            return handle;
        });

    // --- unity inspection helpers ---------------------------------------------
    unityNS.set_function("roots", [](sol::this_state ts) -> sol::object {
        sol::state_view lua2(ts);
        BNM::Class sm("UnityEngine.SceneManagement", "SceneManager");
        if (!sm) return sol::lua_nil;
        BNM::MethodBase active = sm.GetMethod("GetActiveScene", 0);
        if (!active.IsValid()) return sol::lua_nil;
        sol::object scene = InvokeMethod(lua2, active, CachedMethodSig(active),
                                         nullptr, 0, nullptr);
        if (!scene.is<LuaObject>()) return sol::lua_nil;
        Il2CppObject* s = ObjectTarget(&scene.as<LuaObject>());
        BNM::MethodBase roots = BNM::Class(s->klass).GetMethod("GetRootGameObjects", 0);
        if (!roots.IsValid()) return sol::lua_nil;
        sol::object arr = InvokeMethod(lua2, roots, CachedMethodSig(roots), s, 0, nullptr);
        if (!arr.is<LuaObject>()) return sol::lua_nil;
        Il2CppArray* a = (Il2CppArray*) ObjectTarget(&arr.as<LuaObject>());
        if (!a) return sol::lua_nil;
        sol::table t = lua2.create_table();
        for (size_t i = 0; i < (size_t) a->max_length; ++i) {
            void* p = ((void**) ((char*) a + offsetof(il2cpp::Il2CppArraySize, vector)))[i];
            if (p) t.add(MakeObject(lua2, (Il2CppObject*) p));
        }
        return t;
    });
}

} // namespace ule::bindings
