// ---------------------------------------------------------------------------
// Unity sugar on the generic object wrapper:
//   GameObject.find / GameObject.find_with_tag / GameObject.new
//   go.name / go.active / go.transform / go:set_active() / go:destroy()
//   go:get_component(clsOrName) / go:add_component(clsOrName)
//   t.position / t.local_position / t.rotation / t.local_rotation /
//   t.local_scale / t.parent / t.child_count / t:child(i)
// Method lookups are cached per Il2CppClass (see unity_core.cpp).
// ---------------------------------------------------------------------------
#include "bindings.hpp"
#include "unity_core.hpp"

#include "support/bnm_all.hpp"

namespace ule::bindings {

namespace {

// The UnityEngine.GameObject class (games always ship it).
BNM::Class GameObjectClass() {
    BNM::Class cls("UnityEngine", "GameObject");
    if (!cls) throw std::runtime_error("UnityEngine.GameObject not found");
    return cls;
}

// Resolve a class to its System.Type object for GetComponent/AddComponent.
Il2CppObject* TypeObjectOf(Il2CppClass* componentClass) {
    if (!componentClass) throw std::runtime_error("unknown component class");
    if (!il2cpp::api.type_get_object)
        throw std::runtime_error("il2cpp_type_get_object unavailable");
    Il2CppObject* typeObj =
        il2cpp::api.type_get_object(&componentClass->byval_arg);
    if (!typeObj) throw std::runtime_error("cannot build System.Type");
    return typeObj;
}

} // namespace

// ---------------------------------------------------------------------------
// Module open
// ---------------------------------------------------------------------------

void OpenUnity(sol::state& lua) {
    // ---- GameObject free functions ----------------------------------------
    sol::table GO = lua.create_table("GameObject");

    GO.set_function("find", [](const char* name) {
        BNM::MethodBase m = GameObjectClass().GetMethod("Find", 1);
        if (!m.IsValid()) throw std::runtime_error("GameObject::Find not found");
        sol::object arg = sol::make_object(EngineLua(), std::string(name));
        return UnityCall(EngineLua(), m, nullptr, 1, &arg);
    });

    GO.set_function("find_with_tag", [](const char* tag) {
        BNM::Class cls = GameObjectClass();
        BNM::MethodBase m = cls.GetMethod("FindWithTag", 1);
        if (!m.IsValid()) m = cls.GetMethod("FindGameObjectWithTag", 1);
        if (!m.IsValid())
            throw std::runtime_error("GameObject::FindWithTag not found");
        sol::object arg = sol::make_object(EngineLua(), std::string(tag));
        return UnityCall(EngineLua(), m, nullptr, 1, &arg);
    });

    GO.set_function("new", [](sol::variadic_args va) {
        sol::state_view lua2 = EngineLua();
        LuaClass lc{GameObjectClass()};
        ArgsPack args(va);
        Il2CppClass* k = lc.c.GetClass();
        Il2CppObject* obj = il2cpp::api.object_new(k);
        if (!obj) throw std::runtime_error("GameObject allocation failed");
        BNM::MethodBase ctor = lc.c.GetMethod(".ctor", (int) args.size());
        if (args.size() > 0 && !ctor.IsValid())
            throw std::runtime_error("no GameObject .ctor with " +
                                     std::to_string(args.size()) + " argument(s)");
        if (ctor.IsValid()) {
            LuaMethod lm;
            lm.m = ctor;
            InvokeMethod(lua2, ctor, MethodSigOf(lm), obj, args.size(), args.data());
        }
        return MakeObject(lua2, obj);
    });

    // ---- object sugar (extends the Object usertype from reflection.cpp) ----
    sol::usertype<LuaObject> objType = lua["Object"];

    // generic vector-property factory: resolves the transform for components
    auto VecProp = [](BNM::MethodBase UnityMethodCache::*getter,
                      BNM::MethodBase UnityMethodCache::*setter) {
        return sol::property(
            [getter](LuaObject* lo) -> sol::object {
                Il2CppObject* t = ObjectTarget(lo);
                if (!t) return sol::lua_nil;
                return UnityVecGet(t, getter);
            },
            [setter](LuaObject* lo, sol::object v) {
                Il2CppObject* t = ObjectTarget(lo);
                if (!t) throw std::runtime_error("null object");
                UnityVecSet(t, setter, v);
            });
    };

    objType["name"] = sol::property(
        [](LuaObject* lo) -> sol::object {
            Il2CppObject* t = ObjectTarget(lo);
            if (!t) return sol::lua_nil;
            return UnityCall(EngineLua(), UnityCacheFor(t->klass)->get_name, t, 0, nullptr);
        },
        [](LuaObject* lo, const std::string& name) {
            Il2CppObject* t = ObjectTarget(lo);
            if (!t) throw std::runtime_error("null object");
            UnityMethodCache* c = UnityCacheFor(t->klass);
            if (!c->set_name.IsValid())
                throw std::runtime_error("object has no name setter");
            sol::object arg = sol::make_object(EngineLua(), name);
            UnityCall(EngineLua(), c->set_name, t, 1, &arg);
        });

    objType["active"] = sol::property(
        [](LuaObject* lo) -> sol::object {
            Il2CppObject* t = ObjectTarget(lo);
            if (!t) return sol::lua_nil;
            return UnityCall(EngineLua(), UnityCacheFor(t->klass)->get_activeSelf, t, 0, nullptr);
        },
        [](LuaObject* lo, bool on) {
            Il2CppObject* t = ObjectTarget(lo);
            if (!t) throw std::runtime_error("null object");
            UnityMethodCache* c = UnityCacheFor(t->klass);
            if (!c->set_active.IsValid())
                throw std::runtime_error("object is not a GameObject");
            sol::object arg = sol::make_object(EngineLua(), on);
            UnityCall(EngineLua(), c->set_active, t, 1, &arg);
        });

    objType["transform"] = sol::property([](LuaObject* lo) -> sol::object {
        Il2CppObject* t = ObjectTarget(lo);
        if (!t) return sol::lua_nil;
        return UnityCall(EngineLua(), UnityCacheFor(t->klass)->get_transform, t, 0, nullptr);
    });

    objType["position"]        = VecProp(&UnityMethodCache::get_position,        &UnityMethodCache::set_position);
    objType["local_position"]  = VecProp(&UnityMethodCache::get_localPosition,   &UnityMethodCache::set_localPosition);
    objType["rotation"]        = VecProp(&UnityMethodCache::get_rotation,        &UnityMethodCache::set_rotation);
    objType["local_rotation"]  = VecProp(&UnityMethodCache::get_localRotation,   &UnityMethodCache::set_localRotation);
    objType["local_scale"]     = VecProp(&UnityMethodCache::get_localScale,      &UnityMethodCache::set_localScale);

    objType["parent"] = sol::property(
        [](LuaObject* lo) -> sol::object {
            Il2CppObject* t = ObjectTarget(lo);
            if (!t) return sol::lua_nil;
            UnityMethodCache* c = UnityCacheFor(t->klass);
            if (!c->get_parent.IsValid()) return sol::lua_nil;
            return UnityCall(EngineLua(), c->get_parent, t, 0, nullptr);
        },
        [](LuaObject* lo, sol::object parent) {
            Il2CppObject* t = ObjectTarget(lo);
            if (!t) throw std::runtime_error("null object");
            UnityMethodCache* c = UnityCacheFor(t->klass);
            if (!c->set_parent.IsValid())
                throw std::runtime_error("object is not a Transform");
            sol::object args[2] = {parent,
                                   sol::make_object(EngineLua(), true /* worldStays */) };
            UnityCall(EngineLua(), c->set_parent, t, 2, args);
        });

    objType["child_count"] = sol::property([](LuaObject* lo) -> sol::object {
        Il2CppObject* t = ObjectTarget(lo);
        if (!t) return sol::lua_nil;
        UnityMethodCache* c = UnityCacheFor(t->klass);
        if (!c->get_childCount.IsValid()) return sol::lua_nil;
        return UnityCall(EngineLua(), c->get_childCount, t, 0, nullptr);
    });

    objType.set_function("child", [](LuaObject* lo, int index) {
        Il2CppObject* t = ObjectTarget(lo);
        if (!t) throw std::runtime_error("null object");
        UnityMethodCache* c = UnityCacheFor(t->klass);
        if (!c->get_child.IsValid())
            throw std::runtime_error("object is not a Transform");
        sol::object arg = sol::make_object(EngineLua(), index);
        return UnityCall(EngineLua(), c->get_child, t, 1, &arg);
    });

    objType.set_function("set_active", [](LuaObject* lo, bool on) {
        Il2CppObject* t = ObjectTarget(lo);
        if (!t) throw std::runtime_error("null object");
        UnityMethodCache* c = UnityCacheFor(t->klass);
        if (!c->set_active.IsValid())
            throw std::runtime_error("object is not a GameObject");
        sol::object arg = sol::make_object(EngineLua(), on);
        UnityCall(EngineLua(), c->set_active, t, 1, &arg);
    });

    objType.set_function("set_parent", [](LuaObject* lo, sol::object parent,
                                          sol::object worldStays) {
        Il2CppObject* t = ObjectTarget(lo);
        if (!t) throw std::runtime_error("null object");
        UnityMethodCache* c = UnityCacheFor(t->klass);
        if (!c->set_parent.IsValid())
            throw std::runtime_error("object is not a Transform");
        bool ws = worldStays.get_type() != sol::type::boolean || worldStays.as<bool>();
        sol::object args[2] = {parent, sol::make_object(EngineLua(), ws)};
        UnityCall(EngineLua(), c->set_parent, t, 2, args);
    });

    objType.set_function("destroy", [](LuaObject* lo) {
        Il2CppObject* t = ObjectTarget(lo);
        if (!t) return;
        BNM::Class objCls("UnityEngine", "Object");
        if (!objCls) return;
        BNM::MethodBase m = objCls.GetMethod("Destroy", 1);
        if (!m.IsValid()) return;
        sol::object arg = MakeObject(EngineLua(), t);
        UnityCall(EngineLua(), m, nullptr, 1, &arg);
    });

    auto componentQuery = [](LuaObject* lo, sol::object typeOrName,
                             BNM::MethodBase UnityMethodCache::*which,
                             const char* what) -> sol::object {
        Il2CppObject* t = ObjectTarget(lo);
        if (!t) throw std::runtime_error("null object");
        UnityMethodCache* c = UnityCacheFor(t->klass);
        if (!(c->*which).IsValid())
            throw std::runtime_error(std::string(what) +
                                     " not available on this object");
        sol::object arg = MakeObject(EngineLua(), TypeObjectOf(ResolveComponentClass(typeOrName)));
        return UnityCall(EngineLua(), c->*which, t, 1, &arg);
    };

    // capture the helper BY VALUE: the registered lambdas outlive this scope
    objType.set_function("get_component",
        [componentQuery](LuaObject* lo, sol::object typeOrName) {
            return componentQuery(lo, typeOrName, &UnityMethodCache::get_component,
                                  "GetComponent");
        });

    objType.set_function("add_component",
        [componentQuery](LuaObject* lo, sol::object typeOrName) {
            return componentQuery(lo, typeOrName, &UnityMethodCache::add_component,
                                  "AddComponent");
        });
}

} // namespace ule::bindings
