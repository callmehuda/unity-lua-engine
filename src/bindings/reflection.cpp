// ---------------------------------------------------------------------------
// BNM reflection exposed to Lua:
//   class(...) / find_class(...)   -> LuaClass
//   LuaClass  : method(), field(), methods(), fields(), new(), ...
//   LuaMethod : call(), signature info, __call sugar
//   LuaField  : get()/set() (instance + static)
//   LuaObject : generic object wrapper (call/get/field/is_a/to_string/...)
// Plus the shared Lua<->il2cpp value conversion core.
// ---------------------------------------------------------------------------
#include "bindings.hpp"
#include "support/bnm_all.hpp"

#include <android/log.h>
#include <cstring>
#include <vector>

#define TAG "UnityLua"

namespace ule::bindings {

using il2cpp::Il2CppObject;
using il2cpp::Il2CppClass;
using il2cpp::Il2CppString;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

std::string ClassFullNameOf(const BNM::Class& c) {
    Il2CppClass* k = c.GetClass();
    if (!k || !k->name) return "<null>";
    if (k->namespaze && *k->namespaze)
        return std::string(k->namespaze) + "." + k->name;
    return k->name;
}

sol::object MakeObject(sol::state_view lua, Il2CppObject* obj) {
    if (!obj) return sol::lua_nil;
    // v1.1: constructs the LuaObject in place (explicit ctor takes a fresh
    // GC handle); even when sol2 copies the value internally, the copy
    // constructor allocates its own handle - no shared/dangling handles.
    return sol::make_object(lua, LuaObject(obj));
}

static Il2CppObject* ObjectTarget(LuaObject* lo) {
    if (!lo || !lo->handle) return nullptr;
    Il2CppObject* t = il2cpp::api.gchandle_get_target(lo->handle);
    if (t) lo->obj = t;
    return t;
}

static std::string ObjectSummary(LuaObject* lo) {
    Il2CppObject* t = lo ? ObjectTarget(lo) : nullptr;
    if (!t) return "null";
    char b[160];
    snprintf(b, sizeof(b), "%s@%p",
             ClassFullNameOf(BNM::Class(t->klass)).c_str(), (void*) t);
    return b;
}

// ---------------------------------------------------------------------------
// Value conversion core
// ---------------------------------------------------------------------------

void PushValue(lua_State* L, const Variant& v, Pres pres,
               const std::string& typeName) {
    switch (pres) {
        case Pres::Number:
            if (v.k == Kind::I) lua_pushinteger(L, v.i);
            else if (v.k == Kind::F) lua_pushnumber(L, (lua_Number) v.f);
            else if (v.k == Kind::D) lua_pushnumber(L, v.d);
            else lua_pushinteger(L, 0);
            break;
        case Pres::String:
            if (!v.i) lua_pushnil(L);
            else {
                std::string s = il2cpp::ToUtf8((Il2CppString*) v.i);
                lua_pushlstring(L, s.data(), s.size());
            }
            break;
        case Pres::Object:
        case Pres::Struct:
            // Struct: v.i carries a boxed Il2CppObject* (created by the
            // hook layer or ToVariant) - wrap it like a normal object.
            if (!v.i) lua_pushnil(L);
            else MakeObject(sol::state_view(L), (Il2CppObject*) v.i).push();
            break;
        case Pres::MathV2: MakeV2(sol::state_view(L), v.v2).push(); break;
        case Pres::MathV3: MakeV3(sol::state_view(L), v.v3).push(); break;
        case Pres::MathV4: MakeV4(sol::state_view(L), v.v4, typeName).push(); break;
        case Pres::Ref:
            // Ref wrappers are created by the hook layer (needs element sig)
            lua_pushinteger(L, (lua_Integer) (intptr_t) v.i);
            break;
    }
}

// read x/y/z/w style fields from a table or math userdata
static bool ReadXYZW(sol::object o, float* out, int need) {
    if (o.get_type() == sol::type::table) {
        sol::table t = o;
        const char* names[4] = {"x", "y", "z", "w"};
        for (int i = 0; i < need; ++i) {
            sol::object f = t[names[i]];
            if (!f.valid() || f.get_type() != sol::type::number) return false;
            out[i] = f.as<float>();
        }
        return true;
    }
    if (o.is<V2>()) { V2 v = o.as<V2>(); out[0]=v.x; out[1]=v.y; return need <= 2; }
    if (o.is<V3>()) { V3 v = o.as<V3>(); out[0]=v.x; out[1]=v.y; out[2]=v.z; return need <= 3; }
    if (o.is<V4>()) { V4 v = o.as<V4>(); out[0]=v.x; out[1]=v.y; out[2]=v.z; out[3]=v.w; return true; }
    if (o.is<QuaternionQ>()) {
        QuaternionQ v = o.as<QuaternionQ>();
        out[0]=v.x; out[1]=v.y; out[2]=v.z; out[3]=v.w; return true;
    }
    if (o.is<ColorC>()) {
        ColorC v = o.as<ColorC>();
        out[0]=v.x; out[1]=v.y; out[2]=v.z; out[3]=v.w; return true;
    }
    return false;
}

bool ToVariant(sol::state_view lua, sol::object obj, const ParamSig& sig,
               Variant& out, std::string& err) {
    switch (sig.pres) {
        case Pres::Number: {
            if (obj.get_type() == sol::type::number) {
                if (sig.k == Kind::F) out = Variant((float) obj.as<double>());
                else if (sig.k == Kind::D) out = Variant(obj.as<double>());
                else out = Variant(obj.as<int64_t>());
                return true;
            }
            if (obj.is<bool>()) {
                out = Variant((int64_t) (obj.as<bool>() ? 1 : 0));
                return true;
            }
            err = "expected a number for '" + sig.typeName + "' parameter";
            return false;
        }
        case Pres::String: {
            if (obj.get_type() == sol::type::nil) { out = Variant((int64_t) 0); return true; }
            if (obj.get_type() == sol::type::string) {
                out = Variant((int64_t) il2cpp::NewString(obj.as<std::string>()));
                return true;
            }
            err = "expected a string (or nil) for '" + sig.typeName + "' parameter";
            return false;
        }
        case Pres::Object: {
            if (obj.get_type() == sol::type::nil) { out = Variant((int64_t) 0); return true; }
            if (obj.is<LuaObject>()) {
                out = Variant((int64_t) ObjectTarget(&obj.as<LuaObject>()));
                return true;
            }
            err = "expected an object (or nil) for '" + sig.typeName + "' parameter";
            return false;
        }
        case Pres::Struct: {
            // boxed value type: keep the object pointer in v.i with the
            // Struct kind marker; the hook layer validates the class and
            // unboxes for the write-back / return slot.
            if (obj.is<LuaObject>()) {
                Il2CppObject* t = ObjectTarget(&obj.as<LuaObject>());
                if (t) {
                    out = Variant((int64_t) t);
                    out.k = Kind::Struct;
                    return true;
                }
            }
            err = "expected a (boxed) struct object for '" + sig.typeName + "' parameter";
            return false;
        }
        case Pres::MathV2: {
            float f[4];
            if (ReadXYZW(obj, f, 2)) { out = Variant(V2{f[0], f[1]}); return true; }
            err = "expected a Vector2/table {x=,y=} for '" + sig.typeName + "' parameter";
            return false;
        }
        case Pres::MathV3: {
            float f[4];
            if (ReadXYZW(obj, f, 3)) { out = Variant(V3{f[0], f[1], f[2]}); return true; }
            err = "expected a Vector3/table {x=,y=,z=} for '" + sig.typeName + "' parameter";
            return false;
        }
        case Pres::MathV4: {
            float f[4];
            if (ReadXYZW(obj, f, 4)) { out = Variant(V4{f[0], f[1], f[2], f[3]}); return true; }
            err = "expected a " + sig.typeName + "/table {x=,y=,z=,w=} parameter";
            return false;
        }
        case Pres::Ref: {
            if (obj.is<LuaRef>()) {
                out = Variant((int64_t) obj.as<LuaRef>().addr);
                return true;
            }
            if (obj.get_type() == sol::type::nil) {
                out = Variant((int64_t) 0);
                return true;
            }
            err = "expected a ref() value for the out/ref '" + sig.typeName +
                  "' parameter";
            return false;
        }
    }
    err = "unsupported presentation";
    return false;
}

// ---------------------------------------------------------------------------
// Field memory access
// ---------------------------------------------------------------------------

// helpers: correctly sign-/zero-extended integer reads and sized writes
static size_t StaticFieldBufSize(const ParamSig& sig) {
    if (sig.k == Kind::Struct) return sig.structSize ? sig.structSize : 24;
    return 24;
}

int64_t ReadIntegralBySig(const ParamSig& sig, void* addr) {
    uint8_t w = sig.width ? sig.width : 8;
    if (w > 8) w = 8;
    uint64_t raw = 0;
    memcpy(&raw, addr, w);
    if (sig.isUnsigned) return (int64_t) raw;
    switch (w) {
        case 1: return (int64_t) (int8_t) raw;
        case 2: return (int64_t) (int16_t) raw;
        case 4: return (int64_t) (int32_t) raw;
        default: return (int64_t) raw;
    }
}

void WriteIntegralBySig(const ParamSig& sig, void* addr, int64_t v) {
    uint8_t w = sig.width ? sig.width : 8;
    if (w > 8) w = 8;
    memcpy(addr, &v, w);
}

sol::object ReadFieldBySig(sol::state_view lua, const ParamSig& sig, void* fieldAddr) {
    switch (sig.k) {
        case Kind::I: {
            int64_t raw = ReadIntegralBySig(sig, fieldAddr);
            if (sig.pres == Pres::String)
                return sol::make_object(lua, il2cpp::ToUtf8((Il2CppString*) raw));
            if (sig.typeInfo && sig.typeInfo->type == 0x02)
                return sol::make_object(lua, raw != 0);
            return sol::make_object(lua, raw);
        }
        case Kind::F: { float f; memcpy(&f, fieldAddr, 4); return sol::make_object(lua, f); }
        case Kind::D: { double d; memcpy(&d, fieldAddr, 8); return sol::make_object(lua, d); }
        case Kind::V2: { V2 v; memcpy(&v, fieldAddr, sizeof(V2)); return MakeV2(lua, v); }
        case Kind::V3: { V3 v; memcpy(&v, fieldAddr, sizeof(V3)); return MakeV3(lua, v); }
        case Kind::V4: { V4 v; memcpy(&v, fieldAddr, sizeof(V4)); return MakeV4(lua, v, sig.typeName); }
        case Kind::Struct: {
            // box a copy so scripts can read/write nested fields
            if (!sig.structKlass || !fieldAddr) return sol::lua_nil;
            Il2CppObject* boxed = il2cpp::api.value_box(sig.structKlass, fieldAddr);
            return boxed ? MakeObject(lua, boxed) : sol::lua_nil;
        }
        default: return sol::lua_nil;
    }
}

void WriteFieldBySig(const ParamSig& sig, void* fieldAddr, sol::object value,
                     std::string& err) {
    switch (sig.k) {
        case Kind::I: {
            if (sig.pres == Pres::String) {
                if (value.get_type() == sol::type::string) {
                    void* s = il2cpp::NewString(value.as<std::string>());
                    memcpy(fieldAddr, &s, sizeof(void*));
                } else if (value.get_type() == sol::type::nil) {
                    void* nul = nullptr;
                    memcpy(fieldAddr, &nul, sizeof(void*));
                } else err = "expected a string value";
                return;
            }
            if (value.is<bool>()) {
                uint8_t b = value.as<bool>() ? 1 : 0;
                memcpy(fieldAddr, &b, 1);
                return;
            }
            if (value.get_type() == sol::type::number) {
                WriteIntegralBySig(sig, fieldAddr, value.as<int64_t>());
                return;
            }
            if (value.is<LuaObject>()) {
                void* t = ObjectTarget(&value.as<LuaObject>());
                memcpy(fieldAddr, &t, sizeof(void*));
                return;
            }
            if (value.get_type() == sol::type::nil) {
                void* nul = nullptr;
                memcpy(fieldAddr, &nul, sizeof(void*));
                return;
            }
            err = "expected a number/bool/object value";
            return;
        }
        case Kind::F: {
            if (value.get_type() == sol::type::number) {
                float f = (float) value.as<double>();
                memcpy(fieldAddr, &f, 4);
            } else err = "expected a number";
            return;
        }
        case Kind::D: {
            if (value.get_type() == sol::type::number) {
                double d = value.as<double>();
                memcpy(fieldAddr, &d, 8);
            } else err = "expected a number";
            return;
        }
        case Kind::V2: case Kind::V3: case Kind::V4: {
            float f[4];
            int n = sig.k == Kind::V2 ? 2 : (sig.k == Kind::V3 ? 3 : 4);
            if (ReadXYZW(value, f, n)) {
                memcpy(fieldAddr, f, n * sizeof(float));
            } else err = "expected a " + sig.typeName + " value";
            return;
        }
        case Kind::Struct: {
            if (value.is<LuaObject>()) {
                Il2CppObject* t = ObjectTarget(&value.as<LuaObject>());
                if (!t) { err = "null object"; return; }
                if (t->klass != sig.structKlass) {
                    err = "expected a boxed " + sig.typeName +
                          " (got a different value type)";
                    return;
                }
                void* data = il2cpp::api.object_unbox(t);
                if (!data) { err = "object is not a boxed value"; return; }
                memcpy(fieldAddr, data, sig.structSize);
            } else if (value.get_type() == sol::type::nil) {
                memset(fieldAddr, 0, sig.structSize);
            } else {
                err = "expected a (boxed) " + sig.typeName + " value";
            }
            return;
        }
        default: err = "unsupported field kind";
    }
}

// ---------------------------------------------------------------------------
// Method invocation through il2cpp_runtime_invoke (any signature)
// ---------------------------------------------------------------------------

static sol::object InvokeMethod(sol::state_view lua, const BNM::MethodBase& m,
                                const SigInfo& sig, Il2CppObject* self,
                                const std::vector<sol::object>& args) {
    il2cpp::MethodInfo* info = m.GetInfo();

    if (args.size() < sig.params.size())
        throw std::runtime_error(
            "method expects " + std::to_string(sig.params.size()) +
            " argument(s), got " + std::to_string(args.size()) + ": " + sig.pretty);
    if (args.size() > sig.params.size())
        throw std::runtime_error("too many arguments for " + sig.pretty);

    // runtime_invoke params[]: value types -> pointer to raw data,
    // reference types -> the object pointer itself
    std::vector<Variant> tmp(sig.params.size());
    std::vector<void*> pa(sig.params.size(), nullptr);
    for (size_t i = 0; i < sig.params.size(); ++i) {
        const ParamSig& ps = sig.params[i];
        std::string err;
        if (!ToVariant(lua, args[i], ps, tmp[i], err))
            throw std::runtime_error("argument " + std::to_string(i + 1) + ": " + err);
        const Variant& v = tmp[i];
        switch (ps.k) {
            case Kind::F:  pa[i] = (void*) &tmp[i].f; break;
            case Kind::D:  pa[i] = (void*) &tmp[i].d; break;
            case Kind::V2: pa[i] = (void*) &tmp[i].v2; break;
            case Kind::V3: pa[i] = (void*) &tmp[i].v3; break;
            case Kind::V4: pa[i] = (void*) &tmp[i].v4; break;
            case Kind::Struct: {
                // ToVariant stored the boxed object pointer in v.i;
                // runtime_invoke wants a pointer to the raw value data.
                Il2CppObject* boxed = (Il2CppObject*) v.i;
                if (!boxed || boxed->klass != ps.structKlass)
                    throw std::runtime_error(
                        "argument " + std::to_string(i + 1) +
                        ": expected a boxed " + ps.typeName);
                pa[i] = il2cpp::api.object_unbox(boxed);
                break;
            }
            default:       pa[i] = (void*) &tmp[i].i; break;  // I: numbers/enums/ptrs/strings/objects/refs
        }
    }

    il2cpp::Il2CppException* exc = nullptr;
    Il2CppObject* ret = il2cpp::api.runtime_invoke(
        info, self, sig.params.empty() ? nullptr : pa.data(), &exc);
    if (exc) {
        std::string msg = "il2cpp exception";
        if (exc->message) msg += ": " + il2cpp::ToUtf8(exc->message);
        throw std::runtime_error(msg);
    }

    if (sig.ret == Kind::Void || !ret) return sol::lua_nil;

    switch (sig.retPres) {
        case Pres::Number: {
            void* data = il2cpp::api.object_unbox(ret);
            if (!data) return sol::lua_nil;
            if (sig.ret == Kind::F) {
                float f; memcpy(&f, data, 4);
                return sol::make_object(lua, f);
            }
            if (sig.ret == Kind::D) {
                double d; memcpy(&d, data, 8);
                return sol::make_object(lua, d);
            }
            // sign-/zero-extend by the declared width
            ParamSig rs;
            rs.k = Kind::I; rs.typeInfo = sig.retTypeInfo;
            rs.width = sig.retWidth;
            rs.isUnsigned = IsUnsignedType(sig.retTypeInfo);
            return sol::make_object(lua, ReadIntegralBySig(rs, data));
        }
        case Pres::String:
            return sol::make_object(lua, il2cpp::ToUtf8((Il2CppString*) ret));
        case Pres::Object:
        case Pres::Struct:
            // runtime_invoke boxes value-type returns: wrap as-is
            return MakeObject(lua, ret);
        case Pres::MathV2: {
            void* d = il2cpp::api.object_unbox(ret); V2 v; memcpy(&v, d, sizeof(v));
            return MakeV2(lua, v);
        }
        case Pres::MathV3: {
            void* d = il2cpp::api.object_unbox(ret); V3 v; memcpy(&v, d, sizeof(v));
            return MakeV3(lua, v);
        }
        case Pres::MathV4: {
            void* d = il2cpp::api.object_unbox(ret); V4 v; memcpy(&v, d, sizeof(v));
            return MakeV4(lua, v, sig.retTypeName);
        }
        default:
            return sol::lua_nil;
    }
}

static std::vector<sol::object> VariadicToVector(sol::variadic_args va, size_t skip = 0);

// ---------------------------------------------------------------------------
// Method / field lookups
// ---------------------------------------------------------------------------

static const SigInfo& MethodSig(LuaMethod& lm) {
    if (!lm.sigOk) {
        lm.sig = ClassifyMethod(lm.m.GetInfo());
        lm.sigOk = true;
    }
    return lm.sig;
}

const SigInfo& MethodSigOf(LuaMethod& lm) { return MethodSig(lm); }

sol::object InvokeMethodPub(sol::state_view lua, const BNM::MethodBase& m,
                            const SigInfo& sig, il2cpp::Il2CppObject* self,
                            const std::vector<sol::object>& args) {
    return InvokeMethod(lua, m, sig, self, args);
}

std::vector<sol::object> VariadicToVectorPub(sol::variadic_args va, size_t skip) {
    return VariadicToVector(va, skip);
}

// find by name + param count, optionally preferring a non-string first param
BNM::MethodBase FindMethodSmart(const BNM::Class& klass, const char* name,
                                 int paramCount, bool preferNonStringParam) {
    BNM::MethodBase any = klass.GetMethod(name, paramCount);
    if (!any.IsValid() || !preferNonStringParam) return any;
    for (auto& m : klass.GetMethods()) {
        il2cpp::MethodInfo* i = m.GetInfo();
        if (!i || !i->name || strcmp(i->name, name) != 0) continue;
        if ((int) i->parameters_count != paramCount) continue;
        bool firstIsString = false;
        if (paramCount > 0) {
#if UNITY_VER < 212
            const il2cpp::Il2CppType* pt = i->parameters[0].parameter_type;
#else
            const il2cpp::Il2CppType* pt = i->parameters[0];
#endif
            firstIsString = pt && pt->type == 0x0e;  // IL2CPP_TYPE_STRING
        }
        if (!firstIsString) return m;
    }
    return any;
}

static LuaMethod ClassGetMethod(LuaClass& lc, const char* name, sol::object argc) {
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

static LuaField ClassGetField(LuaClass& lc, const char* name) {
    BNM::FieldBase f = lc.c.GetField(name);
    if (!f.IsValid())
        throw std::runtime_error("field not found: " + ClassFullNameOf(lc.c) +
                                 "." + name);
    LuaField lf;
    lf.f = f;
    lf.sigOk = ClassifyField(f._data, lf.sig);
    return lf;
}

static std::vector<sol::object> VariadicToVector(sol::variadic_args va, size_t skip) {
    std::vector<sol::object> out;
    for (size_t i = skip; i < va.size(); ++i)
        out.push_back(va[i].get<sol::object>());
    return out;
}

static sol::object MethodCallImpl(sol::this_state ts, LuaMethod& lm,
                                  sol::variadic_args va) {
    sol::state_view lua(ts);
    const SigInfo& sig = MethodSig(lm);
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
    return InvokeMethod(lua, lm.m, sig, self, VariadicToVector(va, skip));
}

static sol::object ClassNew(sol::this_state ts, LuaClass& lc, sol::variadic_args va) {
    sol::state_view lua(ts);
    Il2CppClass* k = lc.c.GetClass();
    if (!k) throw std::runtime_error("dead class");
    Il2CppObject* obj = il2cpp::api.object_new(k);
    if (!obj)
        throw std::runtime_error("object allocation failed for " + ClassFullNameOf(lc.c));

    BNM::MethodBase ctor = lc.c.GetMethod(".ctor", (int) va.size());
    if (!ctor.IsValid() && va.size() > 0)
        throw std::runtime_error("no .ctor with " + std::to_string(va.size()) +
                                 " argument(s) on " + ClassFullNameOf(lc.c));
    if (ctor.IsValid()) {
        LuaMethod lm;
        lm.m = ctor;
        const SigInfo& sig = MethodSig(lm);
        InvokeMethod(lua, ctor, sig, obj, VariadicToVector(va, 0));  // throws on ctor errors
    }
    return MakeObject(lua, obj);
}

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
        if (!lf.f._data) throw std::runtime_error("dead field");
        if (!lf.sigOk) throw std::runtime_error("unsupported field type");
        bool isStatic = lf.f._data->type && (lf.f._data->type->attrs & 0x0010);
        if (isStatic) {
            std::vector<uint8_t> buf(StaticFieldBufSize(lf.sig), 0);
            il2cpp::api.field_static_get_value(lf.f._data, buf.data());
            return ReadFieldBySig(lua2, lf.sig, buf.data());
        }
        if (!obj.is<LuaObject>())
            throw std::runtime_error("instance field - pass the object: field:get(obj)");
        Il2CppObject* target = ObjectTarget(&obj.as<LuaObject>());
        if (!target) return sol::lua_nil;
        return ReadFieldBySig(lua2, lf.sig, (uint8_t*) target + lf.f._data->offset);
    });
    fl.set_function("set", [](LuaField& lf, sol::object obj, sol::object value) {
        if (!lf.f._data) throw std::runtime_error("dead field");
        if (!lf.sigOk) throw std::runtime_error("unsupported field type");
        bool isStatic = lf.f._data->type && (lf.f._data->type->attrs & 0x0010);
        if (isStatic) {
            std::vector<uint8_t> buf(StaticFieldBufSize(lf.sig), 0);
            il2cpp::api.field_static_get_value(lf.f._data, buf.data());
            std::string err;
            WriteFieldBySig(lf.sig, buf.data(), value, err);
            if (!err.empty()) throw std::runtime_error(err);
            il2cpp::api.field_static_set_value(lf.f._data, buf.data());
            return;
        }
        if (!obj.is<LuaObject>())
            throw std::runtime_error("instance field - pass the object: field:set(obj, value)");
        Il2CppObject* target = ObjectTarget(&obj.as<LuaObject>());
        if (!target) throw std::runtime_error("null object");
        std::string err;
        WriteFieldBySig(lf.sig, (uint8_t*) target + lf.f._data->offset, value, err);
        if (!err.empty()) throw std::runtime_error(err);
    });

    // ---- LuaObject ---------------------------------------------------------
    auto o = lua.new_usertype<LuaObject>("Object");
    o["valid"] = [](LuaObject* lo) { return ObjectTarget(lo) != nullptr; };
    o.set_function(sol::meta_function::to_string, [](LuaObject* lo) {
        return ObjectSummary(lo);
    });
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
        const SigInfo& sig = MethodSig(lm);
        return InvokeMethod(lua2, lm.m, sig, t, VariadicToVector(va, 0));
    });
    o.set_function("method", [](sol::this_state ts, LuaObject* lo, const char* name) {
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
            ParamSig sig;
            if (ClassifyField(fld._data, sig)) {
                void* addr = (uint8_t*) t + fld._data->offset;
                return ReadFieldBySig(lua2, sig, addr);
            }
        }
        BNM::MethodBase m = k.GetMethod((std::string("get_") + name).c_str(), 0);
        if (m.IsValid()) {
            LuaMethod lm;
            lm.m = m;
            const SigInfo& sig = MethodSig(lm);
            return InvokeMethod(lua2, lm.m, sig, t, {});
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
            ParamSig sig;
            if (ClassifyField(fld._data, sig)) {
                std::string err;
                WriteFieldBySig(sig, (uint8_t*) t + fld._data->offset, value, err);
                if (!err.empty()) throw std::runtime_error(err);
                return;
            }
        }
        BNM::MethodBase m = k.GetMethod((std::string("set_") + name).c_str(), 1);
        if (m.IsValid()) {
            LuaMethod lm;
            lm.m = m;
            const SigInfo& sig = MethodSig(lm);
            InvokeMethod(lua2, lm.m, sig, t, {value});
            return;
        }
        throw std::runtime_error(std::string("no field or writable property '") +
                                 name + "' on " + ClassFullNameOf(k));
    });
}

} // namespace ule::bindings
