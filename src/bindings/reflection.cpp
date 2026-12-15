// ---------------------------------------------------------------------------
// BNM reflection exposed to Lua:
//   class(...) / find_class(...)   -> LuaClass
//   LuaClass  : method(), field(), methods(), fields(), new(), ...
//   LuaMethod : call(), signature info, __call sugar
//   LuaField  : get()/set() (instance + static)
//   LuaObject : generic object wrapper (call/get/field/is_a/to_string/...)
// Conversion / field access / invocation live in value_conv.cpp,
// field_access.cpp and invoke.cpp.
// ---------------------------------------------------------------------------
#include "bindings.hpp"

#include <cstring>
#include <vector>

#include "support/bnm_all.hpp"

namespace ule::bindings {

// ---------------------------------------------------------------------------
// Lookups
// ---------------------------------------------------------------------------

namespace {

LuaMethod ClassGetMethod(LuaClass& lc, const char* name, sol::object argc) {
    int params = -1;
    if (argc.valid() && argc.get_type() == sol::type::number)
        params = (int) argc.as<int>();
    BNM::MethodBase m = lc.c.GetMethod(name, params);
    if (!m.IsValid())
        throw std::runtime_error("method not found: " + ClassFullNameOf(lc.c) +
                                 "::" + name +
                                 (params >= 0 ? " (" + std::to_string(params) +
                                  " params)" : std::string()));
    LuaMethod lm;
    lm.m = m;
    return lm;
}

LuaField ClassGetField(LuaClass& lc, const char* name) {
    BNM::FieldBase f = lc.c.GetField(name);
    if (!f.IsValid())
        throw std::runtime_error("field not found: " + ClassFullNameOf(lc.c) +
                                 "." + name);
    LuaField lf;
    lf.f = f;
    lf.sigOk = ClassifyField(f._data, lf.sig);
    return lf;
}

// obj:call / m:call shared path
sol::object MethodCallImpl(sol::this_state ts, LuaMethod& lm, sol::variadic_args va) {
    sol::state_view lua(ts);
    const SigInfo& sig = MethodSigOf(lm);
    Il2CppObject* self = nullptr;
    size_t skip = 0;
    if (sig.hasThis) {
        if (va.size() < 1 || !va[0].is<LuaObject>())
            throw std::runtime_error(
                "instance method - pass the object first: m:call(obj, ...): " +
                sig.pretty);
        self = ObjectTarget(&va[0].as<LuaObject>());
        skip = 1;
    }
    ArgsPack args(va, skip);
    return InvokeMethod(lua, lm.m, sig, self, args.size(), args.data());
}

sol::object ClassNew(sol::this_state ts, LuaClass& lc, sol::variadic_args va) {
    sol::state_view lua(ts);
    Il2CppClass* k = lc.c.GetClass();
    if (!k) throw std::runtime_error("dead class");
    Il2CppObject* obj = il2cpp::api.object_new(k);
    if (!obj)
        throw std::runtime_error("object allocation failed for " + ClassFullNameOf(lc.c));

    ArgsPack args(va);
    BNM::MethodBase ctor = lc.c.GetMethod(".ctor", (int) args.size());
    if (!ctor.IsValid() && args.size() > 0)
        throw std::runtime_error("no .ctor with " + std::to_string(args.size()) +
                                 " argument(s) on " + ClassFullNameOf(lc.c));
    if (ctor.IsValid()) {
        LuaMethod lm;
        lm.m = ctor;
        InvokeMethod(lua, ctor, MethodSigOf(lm), obj, args.size(), args.data());
    }
    return MakeObject(lua, obj);
}

} // namespace

// ---------------------------------------------------------------------------
// Module open
// ---------------------------------------------------------------------------

void OpenReflection(sol::state& lua) {
    auto classLookup = [](sol::this_state ts, sol::variadic_args va) -> LuaClass {
        if (va.size() == 1 && va[0].get_type() == sol::type::string) {
            std::string full = va[0].as<std::string>();
            auto dot = full.find_last_of('.');
            std::string ns = dot == std::string::npos ? "" : full.substr(0, dot);
            std::string nm = dot == std::string::npos ? full : full.substr(dot + 1);
            LuaClass lc{BNM::Class(ns, nm)};
            if (!lc.c) throw std::runtime_error("class not found: " + full);
            return lc;
        }
        if (va.size() == 2) {
            LuaClass lc{BNM::Class(va[0].as<std::string>(), va[1].as<std::string>())};
            if (!lc.c) throw std::runtime_error(
                "class not found: " + va[0].as<std::string>() + "." +
                va[1].as<std::string>());
            return lc;
        }
        if (va.size() == 3) {
            BNM::Image img = BNM::Image(va[0].as<std::string>());
            if (!img.IsValid())
                throw std::runtime_error("image not found: " + va[0].as<std::string>());
            LuaClass lc{BNM::Class(va[1].as<std::string>(), va[2].as<std::string>(), img)};
            if (!lc.c) throw std::runtime_error(
                "class not found: " + va[0].as<std::string>() + "::" +
                va[1].as<std::string>() + "." + va[2].as<std::string>());
            return lc;
        }
        throw std::runtime_error(
            "class(...) expects (\"Namespace.Name\"), (\"Namespace\", \"Name\") "
            "or (\"Assembly\", \"Namespace\", \"Name\")");
    };
    lua.set_function("class", classLookup);
    lua.set_function("find_class", classLookup);

    // ---- LuaClass ----------------------------------------------------------
    auto cls = lua.new_usertype<LuaClass>("Class");
    cls["name"] = [](LuaClass& lc) {
        Il2CppClass* k = lc.c.GetClass();
        return k && k->name ? std::string(k->name) : std::string();
    };
    cls["namespace"] = [](LuaClass& lc) {
        Il2CppClass* k = lc.c.GetClass();
        return k && k->namespaze ? std::string(k->namespaze) : std::string();
    };
    cls["full_name"] = [](LuaClass& lc) { return ClassFullNameOf(lc.c); };
    cls["valid"] = [](LuaClass& lc) { return (bool) lc.c; };
    cls.set_function("method", &ClassGetMethod);
    cls.set_function("get_method", &ClassGetMethod);
    cls.set_function("field", &ClassGetField);
    cls.set_function("get_field", &ClassGetField);
    cls.set_function("new", &ClassNew);
    cls.set_function("is_a", [](LuaClass& lc, LuaClass& other) {
        Il2CppClass* a = lc.c.GetClass();
        Il2CppClass* b = other.c.GetClass();
        while (a) {
            if (a == b) return true;
            a = a->parent;
        }
        return false;
    });
    cls.set_function("is_valuetype", [](LuaClass& lc) {
        Il2CppClass* k = lc.c.GetClass();
        return k && il2cpp::api.class_is_valuetype(k);
    });
    cls.set_function("is_enum", [](LuaClass& lc) {
        Il2CppClass* k = lc.c.GetClass();
        return k && il2cpp::api.class_is_enum(k);
    });
    cls.set_function("parent", [](sol::this_state ts, LuaClass& lc) -> sol::object {
        Il2CppClass* k = lc.c.GetClass();
        if (!k || !k->parent) return sol::lua_nil;
        LuaClass p{BNM::Class(k->parent)};
        return sol::make_object(ts, p);
    });
    cls.set_function("methods", [](sol::this_state ts, LuaClass& lc) {
        sol::state_view lua2(ts);
        sol::table t = lua2.create_table();
        for (auto& m : lc.c.GetMethods()) {
            if (m.GetInfo() && m.GetInfo()->name)
                t[t.size() + 1] = std::string(m.GetInfo()->name);
        }
        return t;
    });
    cls.set_function("fields", [](sol::this_state ts, LuaClass& lc) {
        sol::state_view lua2(ts);
        sol::table t = lua2.create_table();
        for (auto& f : lc.c.GetFields()) {
            if (f._data && f._data->name)
                t[t.size() + 1] = std::string(f._data->name);
        }
        return t;
    });

    // ---- LuaMethod ---------------------------------------------------------
    auto m = lua.new_usertype<LuaMethod>("Method");
    m["name"] = [](LuaMethod& lm) {
        return lm.m.GetInfo() && lm.m.GetInfo()->name
                   ? std::string(lm.m.GetInfo()->name) : std::string();
    };
    m["static"] = [](LuaMethod& lm) {
        il2cpp::MethodInfo* i = lm.m.GetInfo();
        return i && (i->flags & 0x0010);
    };
    m["param_count"] = [](LuaMethod& lm) {
        il2cpp::MethodInfo* i = lm.m.GetInfo();
        return i ? (int) i->parameters_count : 0;
    };
    m["signature"] = [](LuaMethod& lm) { return PrettySignature(lm.m.GetInfo()); };
    m["return_type"] = [](LuaMethod& lm) {
        il2cpp::MethodInfo* i = lm.m.GetInfo();
        return i && i->return_type ? TypeNameOf(i->return_type) : std::string("void");
    };
    m.set_function("call", &MethodCallImpl);
    m.set_function("invoke", &MethodCallImpl);
    m.set_function(sol::meta_function::call, &MethodCallImpl);

    // ---- LuaField ----------------------------------------------------------
    auto fl = lua.new_usertype<LuaField>("Field");
    fl["name"] = [](LuaField& lf) {
        return lf.f._data && lf.f._data->name ? std::string(lf.f._data->name)
                                              : std::string();
    };
    fl["static"] = [](LuaField& lf) {
        return lf.f._data && lf.f._data->type &&
               (lf.f._data->type->attrs & 0x0010);   // FIELD_ATTRIBUTE_STATIC
    };
    fl.set_function("get", [](sol::this_state ts, LuaField& lf, sol::object obj) -> sol::object {
        sol::state_view lua2(ts);
        Il2CppObject* self =
            obj.is<LuaObject>() ? ObjectTarget(&obj.as<LuaObject>()) : nullptr;
        return ReadField(lua2, lf, self);
    });
    fl.set_function("set", [](LuaField& lf, sol::object obj, sol::object value) {
        Il2CppObject* self =
            obj.is<LuaObject>() ? ObjectTarget(&obj.as<LuaObject>()) : nullptr;
        WriteField(lf, self, value);
    });

    // ---- LuaObject ---------------------------------------------------------
    auto o = lua.new_usertype<LuaObject>("Object");
    o["valid"] = [](LuaObject* lo) { return ObjectTarget(lo) != nullptr; };
    o.set_function(sol::meta_function::to_string,
                   [](LuaObject* lo) { return ObjectSummary(lo); });
    o.set_function("get_class", [](sol::this_state ts, LuaObject* lo) -> sol::object {
        Il2CppObject* t = ObjectTarget(lo);
        if (!t || !t->klass) return sol::lua_nil;
        LuaClass lc{BNM::Class(t->klass)};
        return sol::make_object(ts, lc);
    });
    o.set_function("is_a", [](LuaObject* lo, LuaClass& other) {
        Il2CppObject* t = ObjectTarget(lo);
        if (!t) return false;
        Il2CppClass* a = t->klass;
        Il2CppClass* b = other.c.GetClass();
        while (a) {
            if (a == b) return true;
            a = a->parent;
        }
        return false;
    });
    o.set_function("to_string", [](LuaObject* lo) -> std::string {
        Il2CppObject* t = ObjectTarget(lo);
        if (!t) return "null";
        BNM::Class k(t->klass);
        BNM::MethodBase m = k.GetMethod("ToString", 0);
        if (m.IsValid()) {
            try {
                auto s = m.cast<Il2CppString*>()[t]();
                return il2cpp::ToUtf8(s);
            } catch (...) { /* fall through to summary */ }
        }
        return ObjectSummary(lo);
    });
    // generic reflection sugar: obj:call("Method", args...)
    o.set_function("call", [](sol::this_state ts, LuaObject* lo, const char* name,
                              sol::variadic_args va) {
        sol::state_view lua2(ts);
        Il2CppObject* t = ObjectTarget(lo);
        if (!t) throw std::runtime_error("null object");
        LuaClass lc{BNM::Class(t->klass)};
        LuaMethod lm = ClassGetMethod(lc, name, sol::lua_nil);
        ArgsPack args(va);
        return InvokeMethod(lua2, lm.m, MethodSigOf(lm), t, args.size(), args.data());
    });
    o.set_function("method", [](LuaObject* lo, const char* name) {
        Il2CppObject* t = ObjectTarget(lo);
        if (!t) throw std::runtime_error("null object");
        LuaClass lc{BNM::Class(t->klass)};
        return ClassGetMethod(lc, name, sol::lua_nil);
    });
    o.set_function("field", [](LuaObject* lo, const char* name) {
        Il2CppObject* t = ObjectTarget(lo);
        if (!t) throw std::runtime_error("null object");
        LuaClass lc{BNM::Class(t->klass)};
        return ClassGetField(lc, name);
    });
    // property-style: field first, then get_<name>() / set_<name>()
    o.set_function("get", [](sol::this_state ts, LuaObject* lo, const char* name) -> sol::object {
        sol::state_view lua2(ts);
        Il2CppObject* t = ObjectTarget(lo);
        if (!t) throw std::runtime_error("null object");
        BNM::Class k(t->klass);
        BNM::FieldBase fld = k.GetField(name);
        if (fld.IsValid()) {
            LuaField lf;
            lf.f = fld;
            if (ClassifyField(fld._data, lf.sig))
                return ReadFieldBySig(lua2, lf.sig, (uint8_t*) t + fld._data->offset);
        }
        BNM::MethodBase m = k.GetMethod((std::string("get_") + name).c_str(), 0);
        if (m.IsValid()) {
            LuaMethod lm;
            lm.m = m;
            return InvokeMethod(lua2, lm.m, MethodSigOf(lm), t, 0, nullptr);
        }
        throw std::runtime_error(std::string("no field or property '") + name +
                                 "' on " + ClassFullNameOf(k));
    });
    o.set_function("set", [](sol::this_state ts, LuaObject* lo, const char* name,
                             sol::object value) {
        sol::state_view lua2(ts);
        Il2CppObject* t = ObjectTarget(lo);
        if (!t) throw std::runtime_error("null object");
        BNM::Class k(t->klass);
        BNM::FieldBase fld = k.GetField(name);
        if (fld.IsValid()) {
            LuaField lf;
            lf.f = fld;
            if (ClassifyField(fld._data, lf.sig)) {
                std::string err;
                WriteFieldBySig(lf.sig, (uint8_t*) t + fld._data->offset, value, err);
                if (!err.empty()) throw std::runtime_error(err);
                return;
            }
        }
        BNM::MethodBase m = k.GetMethod((std::string("set_") + name).c_str(), 1);
        if (m.IsValid()) {
            LuaMethod lm;
            lm.m = m;
            InvokeMethod(lua2, lm.m, MethodSigOf(lm), t, 1, &value);
            return;
        }
        throw std::runtime_error(std::string("no field or writable property '") +
                                 name + "' on " + ClassFullNameOf(k));
    });
}

} // namespace ule::bindings
