// ---------------------------------------------------------------------------
// Unity sugar on the generic object wrapper:
//   GameObject.find / GameObject.find_with_tag / GameObject.new
//   go.name / go.active / go.transform / go:set_active() / go:destroy()
//   go:get_component(clsOrName) / go:add_component(clsOrName)
//   t.position / t.local_position / t.rotation / t.local_rotation /
//   t.local_scale / t.parent / t.child_count / t:child(i)
// Method lookups are cached per Il2CppClass (all calls run under the Lua
// mutex, and the cache mutex is only held for map access).
// ---------------------------------------------------------------------------
#include "bindings.hpp"
#include "support/bnm_all.hpp"

#include <mutex>
#include <unordered_map>
#include <vector>

namespace ule::bindings {

using il2cpp::Il2CppObject;
using il2cpp::Il2CppClass;
using il2cpp::Il2CppString;

static Il2CppObject* Target(LuaObject* lo) {
    if (!lo || !lo->handle) return nullptr;
    Il2CppObject* t = il2cpp::api.gchandle_get_target(lo->handle);
    if (t) lo->obj = t;
    return t;
}

static sol::state_view EngineLua() {
    return sol::state_view(Engine::Get().Lua().lua_state());
}

// ---------------------------------------------------------------------------
// Per-class method cache
// ---------------------------------------------------------------------------
namespace {

struct Cached {
    BNM::MethodBase get_name, set_name;
    BNM::MethodBase get_activeSelf, set_active;
    BNM::MethodBase get_transform;
    BNM::MethodBase get_position, set_position;
    BNM::MethodBase get_localPosition, set_localPosition;
    BNM::MethodBase get_rotation, set_rotation;
    BNM::MethodBase get_localRotation, set_localRotation;
    BNM::MethodBase get_localScale, set_localScale;
    BNM::MethodBase get_parent, set_parent;
    BNM::MethodBase get_childCount, get_child;
    BNM::MethodBase get_component, add_component;
};

std::mutex g_unityCacheMutex;
std::unordered_map<Il2CppClass*, Cached> g_unityCache;

Cached* CacheFor(Il2CppClass* k) {
    {
        std::lock_guard<std::mutex> g(g_unityCacheMutex);
        auto it = g_unityCache.find(k);
        if (it != g_unityCache.end()) return &it->second;
    }
    BNM::Class cls(k);
    Cached c;
    c.get_name = cls.GetMethod("get_name", 0);
    c.set_name = cls.GetMethod("set_name", 1);
    c.get_activeSelf = cls.GetMethod("get_activeSelf", 0);
    c.set_active = cls.GetMethod("SetActive", 1);
    c.get_transform = cls.GetMethod("get_transform", 0);
    c.get_position = cls.GetMethod("get_position", 0);
    c.set_position = cls.GetMethod("set_position", 1);
    c.get_localPosition = cls.GetMethod("get_localPosition", 0);
    c.set_localPosition = cls.GetMethod("set_localPosition", 1);
    c.get_rotation = cls.GetMethod("get_rotation", 0);
    c.set_rotation = cls.GetMethod("set_rotation", 1);
    c.get_localRotation = cls.GetMethod("get_localRotation", 0);
    c.set_localRotation = cls.GetMethod("set_localRotation", 1);
    c.get_localScale = cls.GetMethod("get_localScale", 0);
    c.set_localScale = cls.GetMethod("set_localScale", 1);
    c.get_parent = cls.GetMethod("get_parent", 0);
    c.set_parent = cls.GetMethod("SetParent", 2);   // (Transform, bool)
    c.get_childCount = cls.GetMethod("get_childCount", 0);
    c.get_child = cls.GetMethod("GetChild", 1);
    c.get_component = FindMethodSmart(cls, "GetComponent", 1, true);
    c.add_component = FindMethodSmart(cls, "AddComponent", 1, true);
    std::lock_guard<std::mutex> g(g_unityCacheMutex);
    return &g_unityCache.emplace(k, c).first->second;
}

sol::object Call(sol::state_view lua, const BNM::MethodBase& m, Il2CppObject* self,
                 const std::vector<sol::object>& args) {
    if (!m.IsValid()) return sol::lua_nil;
    LuaMethod lm;
    lm.m = m;
    return InvokeMethodPub(lua, m, MethodSigOf(lm), self, args);
}

// Resolve the Transform of a GameObject/Component (nil if not available).
Il2CppObject* ResolveTransform(Il2CppObject* t) {
    if (!t) return nullptr;
    Cached* c = CacheFor(t->klass);
    if (c->get_position.IsValid()) return t;   // it already is a Transform
    if (!c->get_transform.IsValid()) return nullptr;
    sol::object tr = Call(EngineLua(), c->get_transform, t, {});
    if (tr.is<LuaObject>())
        return il2cpp::api.gchandle_get_target(tr.as<LuaObject>().handle);
    return nullptr;
}

// generic vector-property getter/setter pair over cached methods
sol::object VecGet(Il2CppObject* t, BNM::MethodBase Cached::*which) {
    Il2CppObject* use = t;
    Cached* c = CacheFor(use->klass);
    if (!(c->*which).IsValid()) {
        use = ResolveTransform(t);
        if (!use) return sol::lua_nil;
        c = CacheFor(use->klass);
    }
    return Call(EngineLua(), c->*which, use, {});
}

void VecSet(Il2CppObject* t, BNM::MethodBase Cached::*which, sol::object value) {
    Il2CppObject* use = t;
    Cached* c = CacheFor(use->klass);
    if (!(c->*which).IsValid()) {
        use = ResolveTransform(t);
        if (!use) throw std::runtime_error("object has no transform-like member");
        c = CacheFor(use->klass);
    }
    if (!(c->*which).IsValid())
        throw std::runtime_error("property not supported on this object");
    Call(EngineLua(), c->*which, use, {value});
}

} // namespace

// ---------------------------------------------------------------------------
// Module open
// ---------------------------------------------------------------------------

void OpenUnity(sol::state& lua) {
    // ---- GameObject free functions ----------------------------------------
    sol::table GO = lua.create_table("GameObject");

    GO.set_function("find", [](const char* name) {
        BNM::Class cls("UnityEngine", "GameObject");
        if (!cls) throw std::runtime_error("UnityEngine.GameObject not found");
        BNM::MethodBase m = cls.GetMethod("Find", 1);
        if (!m.IsValid()) throw std::runtime_error("GameObject::Find not found");
        return Call(EngineLua(), m, nullptr,
                    {sol::make_object(EngineLua(), std::string(name))});
    });

    GO.set_function("find_with_tag", [](const char* tag) {
        BNM::Class cls("UnityEngine", "GameObject");
        if (!cls) throw std::runtime_error("UnityEngine.GameObject not found");
        BNM::MethodBase m = cls.GetMethod("FindWithTag", 1);
        if (!m.IsValid()) m = cls.GetMethod("FindGameObjectWithTag", 1);
        if (!m.IsValid())
            throw std::runtime_error("GameObject::FindWithTag not found");
        return Call(EngineLua(), m, nullptr,
                    {sol::make_object(EngineLua(), std::string(tag))});
    });

    GO.set_function("new", [](sol::variadic_args va) {
        sol::state_view lua2 = EngineLua();
        LuaClass lc{BNM::Class("UnityEngine", "GameObject")};
        if (!lc.c) throw std::runtime_error("UnityEngine.GameObject not found");
        std::vector<sol::object> args = VariadicToVectorPub(va);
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
            InvokeMethodPub(lua2, ctor, MethodSigOf(lm), obj, args);
        }
        return MakeObject(lua2, obj);
    });

    // ---- object sugar (extends the Object usertype from reflection.cpp) ----
    sol::usertype<LuaObject> objType = lua["Object"];

    objType["name"] = sol::property(
        [](LuaObject* lo) -> sol::object {
            Il2CppObject* t = Target(lo);
            if (!t) return sol::lua_nil;
            return Call(EngineLua(), CacheFor(t->klass)->get_name, t, {});
        },
        [](LuaObject* lo, const std::string& name) {
            Il2CppObject* t = Target(lo);
            if (!t) throw std::runtime_error("null object");
            Cached* c = CacheFor(t->klass);
            if (!c->set_name.IsValid())
                throw std::runtime_error("object has no name setter");
            Call(EngineLua(), c->set_name, t,
                 {sol::make_object(EngineLua(), name)});
        });

    objType["active"] = sol::property(
        [](LuaObject* lo) -> sol::object {
            Il2CppObject* t = Target(lo);
            if (!t) return sol::lua_nil;
            return Call(EngineLua(), CacheFor(t->klass)->get_activeSelf, t, {});
        },
        [](LuaObject* lo, bool on) {
            Il2CppObject* t = Target(lo);
            if (!t) throw std::runtime_error("null object");
            Cached* c = CacheFor(t->klass);
            if (!c->set_active.IsValid())
                throw std::runtime_error("object is not a GameObject");
            Call(EngineLua(), c->set_active, t, {sol::make_object(EngineLua(), on)});
        });

    objType["transform"] = sol::property([](LuaObject* lo) -> sol::object {
        Il2CppObject* t = Target(lo);
        if (!t) return sol::lua_nil;
        return Call(EngineLua(), CacheFor(t->klass)->get_transform, t, {});
    });

    objType["position"] = sol::property(
        [](LuaObject* lo) -> sol::object {
            Il2CppObject* t = Target(lo);
            if (!t) return sol::lua_nil;
            return VecGet(t, &Cached::get_position);
        },
        [](LuaObject* lo, sol::object v) {
            Il2CppObject* t = Target(lo);
            if (!t) throw std::runtime_error("null object");
            VecSet(t, &Cached::set_position, v);
        });

    objType["local_position"] = sol::property(
        [](LuaObject* lo) -> sol::object {
            Il2CppObject* t = Target(lo);
            if (!t) return sol::lua_nil;
            return VecGet(t, &Cached::get_localPosition);
        },
        [](LuaObject* lo, sol::object v) {
            Il2CppObject* t = Target(lo);
            if (!t) throw std::runtime_error("null object");
            VecSet(t, &Cached::set_localPosition, v);
        });

    objType["rotation"] = sol::property(
        [](LuaObject* lo) -> sol::object {
            Il2CppObject* t = Target(lo);
            if (!t) return sol::lua_nil;
            return VecGet(t, &Cached::get_rotation);
        },
        [](LuaObject* lo, sol::object v) {
            Il2CppObject* t = Target(lo);
            if (!t) throw std::runtime_error("null object");
            VecSet(t, &Cached::set_rotation, v);
        });

    objType["local_rotation"] = sol::property(
        [](LuaObject* lo) -> sol::object {
            Il2CppObject* t = Target(lo);
            if (!t) return sol::lua_nil;
            return VecGet(t, &Cached::get_localRotation);
        },
        [](LuaObject* lo, sol::object v) {
            Il2CppObject* t = Target(lo);
            if (!t) throw std::runtime_error("null object");
            VecSet(t, &Cached::set_localRotation, v);
        });

    objType["local_scale"] = sol::property(
        [](LuaObject* lo) -> sol::object {
            Il2CppObject* t = Target(lo);
            if (!t) return sol::lua_nil;
            return VecGet(t, &Cached::get_localScale);
        },
        [](LuaObject* lo, sol::object v) {
            Il2CppObject* t = Target(lo);
            if (!t) throw std::runtime_error("null object");
            VecSet(t, &Cached::set_localScale, v);
        });

    objType["parent"] = sol::property(
        [](LuaObject* lo) -> sol::object {
            Il2CppObject* t = Target(lo);
            if (!t) return sol::lua_nil;
            Cached* c = CacheFor(t->klass);
            if (!c->get_parent.IsValid()) return sol::lua_nil;
            return Call(EngineLua(), c->get_parent, t, {});
        },
        [](LuaObject* lo, sol::object parent) {
            Il2CppObject* t = Target(lo);
            if (!t) throw std::runtime_error("null object");
            Cached* c = CacheFor(t->klass);
            if (!c->set_parent.IsValid())
                throw std::runtime_error("object is not a Transform");
            bool worldStays = true;
            Call(EngineLua(), c->set_parent, t,
                 {parent, sol::make_object(EngineLua(), worldStays)});
        });

    objType["child_count"] = sol::property([](LuaObject* lo) -> sol::object {
        Il2CppObject* t = Target(lo);
        if (!t) return sol::lua_nil;
        Cached* c = CacheFor(t->klass);
        if (!c->get_childCount.IsValid()) return sol::lua_nil;
        return Call(EngineLua(), c->get_childCount, t, {});
    });

    objType.set_function("child", [](LuaObject* lo, int index) {
        Il2CppObject* t = Target(lo);
        if (!t) throw std::runtime_error("null object");
        Cached* c = CacheFor(t->klass);
        if (!c->get_child.IsValid())
            throw std::runtime_error("object is not a Transform");
        return Call(EngineLua(), c->get_child, t,
                    {sol::make_object(EngineLua(), index)});
    });

    objType.set_function("set_active", [](LuaObject* lo, bool on) {
        Il2CppObject* t = Target(lo);
        if (!t) throw std::runtime_error("null object");
        Cached* c = CacheFor(t->klass);
        if (!c->set_active.IsValid())
            throw std::runtime_error("object is not a GameObject");
        Call(EngineLua(), c->set_active, t, {sol::make_object(EngineLua(), on)});
    });

    objType.set_function("set_parent", [](LuaObject* lo, sol::object parent,
                                          sol::object worldStays) {
        Il2CppObject* t = Target(lo);
        if (!t) throw std::runtime_error("null object");
        Cached* c = CacheFor(t->klass);
        if (!c->set_parent.IsValid())
            throw std::runtime_error("object is not a Transform");
        bool ws = true;
        if (worldStays.get_type() == sol::type::boolean) ws = worldStays.as<bool>();
        Call(EngineLua(), c->set_parent, t,
             {parent, sol::make_object(EngineLua(), ws)});
    });

    objType.set_function("destroy", [](LuaObject* lo) {
        Il2CppObject* t = Target(lo);
        if (!t) return;
        BNM::Class objCls("UnityEngine", "Object");
        if (!objCls) return;
        BNM::MethodBase m = objCls.GetMethod("Destroy", 1);
        if (!m.IsValid()) return;
        Call(EngineLua(), m, nullptr, {MakeObject(EngineLua(), t)});
    });

    objType.set_function("get_component", [](LuaObject* lo, sol::object typeOrName) {
        Il2CppObject* t = Target(lo);
        if (!t) throw std::runtime_error("null object");
        Cached* c = CacheFor(t->klass);
        if (!c->get_component.IsValid())
            throw std::runtime_error("GetComponent not available on this object");

        Il2CppClass* componentClass = nullptr;
        if (typeOrName.is<LuaClass>()) {
            componentClass = typeOrName.as<LuaClass>().c.GetClass();
        } else if (typeOrName.get_type() == sol::type::string) {
            std::string n = typeOrName.as<std::string>();
            auto dot = n.find_last_of('.');
            BNM::Class k(dot == std::string::npos ? "UnityEngine"
                                                  : n.substr(0, dot),
                         dot == std::string::npos ? n : n.substr(dot + 1));
            if (k) componentClass = k.GetClass();
        }
        if (!componentClass) throw std::runtime_error("unknown component class");

        if (!il2cpp::api.type_get_object)
            throw std::runtime_error("il2cpp_type_get_object unavailable");
        Il2CppObject* typeObj =
            il2cpp::api.type_get_object(&componentClass->byval_arg);
        if (!typeObj) throw std::runtime_error("cannot build System.Type");
        return Call(EngineLua(), c->get_component, t, {MakeObject(EngineLua(), typeObj)});
    });

    objType.set_function("add_component", [](LuaObject* lo, sol::object typeOrName) {
        Il2CppObject* t = Target(lo);
        if (!t) throw std::runtime_error("null object");
        Cached* c = CacheFor(t->klass);
        if (!c->add_component.IsValid())
            throw std::runtime_error("AddComponent not available on this object");

        Il2CppClass* componentClass = nullptr;
        if (typeOrName.is<LuaClass>()) {
            componentClass = typeOrName.as<LuaClass>().c.GetClass();
        } else if (typeOrName.get_type() == sol::type::string) {
            std::string n = typeOrName.as<std::string>();
            auto dot = n.find_last_of('.');
            BNM::Class k(dot == std::string::npos ? "UnityEngine"
                                                  : n.substr(0, dot),
                         dot == std::string::npos ? n : n.substr(dot + 1));
            if (k) componentClass = k.GetClass();
        }
        if (!componentClass) throw std::runtime_error("unknown component class");
        if (!il2cpp::api.type_get_object)
            throw std::runtime_error("il2cpp_type_get_object unavailable");
        Il2CppObject* typeObj =
            il2cpp::api.type_get_object(&componentClass->byval_arg);
        if (!typeObj) throw std::runtime_error("cannot build System.Type");
        return Call(EngineLua(), c->add_component, t, {MakeObject(EngineLua(), typeObj)});
    });
}

} // namespace ule::bindings
