// ---------------------------------------------------------------------------
// Unity sugar internals (see unity_core.hpp).
// ---------------------------------------------------------------------------
#include "unity_core.hpp"

#include <mutex>
#include <unordered_map>

#include "support/bnm_all.hpp"

namespace ule::bindings {

sol::state_view EngineLua() {
    return sol::state_view(Engine::Get().Lua().lua_state());
}

// ---------------------------------------------------------------------------
// Per-class method cache
// ---------------------------------------------------------------------------

namespace {

std::mutex g_unityCacheMutex;
std::unordered_map<Il2CppClass*, UnityMethodCache> g_unityCache;

} // namespace

UnityMethodCache* UnityCacheFor(Il2CppClass* k) {
    {
        std::lock_guard<std::mutex> g(g_unityCacheMutex);
        auto it = g_unityCache.find(k);
        if (it != g_unityCache.end()) return &it->second;
    }
    BNM::Class cls(k);
    UnityMethodCache c;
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

sol::object UnityCall(sol::state_view lua, const BNM::MethodBase& m,
                      Il2CppObject* self, size_t argc, const sol::object* args) {
    if (!m.IsValid()) return sol::lua_nil;
    // cached classification: Unity sugar fires per frame, so the signature
    // must be classified exactly once per method
    return InvokeMethod(lua, m, CachedMethodSig(m), self, argc, args);
}

Il2CppObject* ResolveTransform(Il2CppObject* t) {
    if (!t) return nullptr;
    UnityMethodCache* c = UnityCacheFor(t->klass);
    if (c->get_position.IsValid()) return t;   // it already is a Transform
    if (!c->get_transform.IsValid()) return nullptr;
    sol::object tr = UnityCall(EngineLua(), c->get_transform, t, 0, nullptr);
    if (tr.is<LuaObject>())
        return ObjectTarget(&tr.as<LuaObject>());
    return nullptr;
}

sol::object UnityVecGet(Il2CppObject* t, BNM::MethodBase UnityMethodCache::*which) {
    Il2CppObject* use = t;
    UnityMethodCache* c = UnityCacheFor(use->klass);
    if (!(c->*which).IsValid()) {
        use = ResolveTransform(t);
        if (!use) return sol::lua_nil;
        c = UnityCacheFor(use->klass);
    }
    return UnityCall(EngineLua(), c->*which, use, 0, nullptr);
}

void UnityVecSet(Il2CppObject* t, BNM::MethodBase UnityMethodCache::*which,
                 sol::object value) {
    Il2CppObject* use = t;
    UnityMethodCache* c = UnityCacheFor(use->klass);
    if (!(c->*which).IsValid()) {
        use = ResolveTransform(t);
        if (!use) throw std::runtime_error("object has no transform-like member");
        c = UnityCacheFor(use->klass);
    }
    if (!(c->*which).IsValid())
        throw std::runtime_error("property not supported on this object");
    UnityCall(EngineLua(), c->*which, use, 1, &value);
}

Il2CppClass* ResolveComponentClass(sol::object typeOrName) {
    if (typeOrName.is<LuaClass>())
        return typeOrName.as<LuaClass>().c.GetClass();
    if (typeOrName.get_type() == sol::type::string) {
        std::string n = typeOrName.as<std::string>();
        auto dot = n.find_last_of('.');
        BNM::Class k(dot == std::string::npos ? "UnityEngine" : n.substr(0, dot),
                     dot == std::string::npos ? n : n.substr(dot + 1));
        if (k) return k.GetClass();
    }
    return nullptr;
}

} // namespace ule::bindings
