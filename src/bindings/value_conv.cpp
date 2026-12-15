// ---------------------------------------------------------------------------
// Lua <-> il2cpp value conversion core (plus the shared LuaObject helpers).
//
// Hot-path notes:
//   * MakeObject constructs the LuaObject userdata in place - exactly one
//     il2cpp GC handle per wrapped object (the pre-refactor code built a
//     temporary, copied it into the userdata and freed the temporary's
//     handle: three il2cpp calls instead of one).
//   * PushIl2CppString converts UTF-16 -> UTF-8 straight onto the Lua stack
//     using a stack buffer (no std::string allocation for short strings).
// ---------------------------------------------------------------------------
#include "common.hpp"

#include <cstring>

#include "support/bnm_all.hpp"

namespace ule::bindings {

// ---------------------------------------------------------------------------
// LuaObject helpers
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
    // sol::in_place_type: constructs LuaObject(obj) directly inside the
    // userdata (see common.hpp hot-path notes).
    return sol::make_object<LuaObject>(lua.lua_state(), obj);
}

Il2CppObject* ObjectTarget(LuaObject* lo) {
    if (!lo || !lo->handle) return nullptr;
    Il2CppObject* t = il2cpp::api.gchandle_get_target(lo->handle);
    if (t) lo->obj = t;
    return t;
}

std::string ObjectSummary(LuaObject* lo) {
    Il2CppObject* t = lo ? ObjectTarget(lo) : nullptr;
    if (!t) return "null";
    char b[160];
    snprintf(b, sizeof(b), "%s@%p",
             ClassFullNameOf(BNM::Class(t->klass)).c_str(), (void*) t);
    return b;
}

// ---------------------------------------------------------------------------
// String pushing (allocation-free fast path)
// ---------------------------------------------------------------------------

void PushIl2CppString(lua_State* L, const Il2CppString* s) {
    if (!s || s->length <= 0) { lua_pushlstring(L, "", 0); return; }
    const auto* p = reinterpret_cast<const uint16_t*>(s->chars);
    const size_t n = (size_t) s->length;

    // Fast path: pure ASCII (the overwhelming majority of game strings).
    size_t i = 0;
    for (; i < n; ++i)
        if (p[i] >= 0x80) break;
    if (i == n) {
        char buf[256];
        if (n <= sizeof(buf)) {
            for (size_t j = 0; j < n; ++j) buf[j] = (char) p[j];
            lua_pushlstring(L, buf, n);
            return;
        }
        std::string out;
        out.resize(n);
        for (size_t j = 0; j < n; ++j) out[j] = (char) p[j];
        lua_pushlstring(L, out.data(), out.size());
        return;
    }

    // General path: UTF-16 (incl. surrogate pairs) -> UTF-8. Two passes:
    // compute the exact UTF-8 length, then encode into a stack buffer for
    // short strings or a heap std::string for long ones.
    size_t need = 0;
    for (size_t j = 0; j < n; ++j) {
        uint32_t cp = p[j];
        if (cp >= 0xD800 && cp <= 0xDBFF && j + 1 < n &&
            p[j + 1] >= 0xDC00 && p[j + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (p[j + 1] - 0xDC00);
            ++j;
        }
        need += cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
    }

    char buf[512];
    std::string heap;
    char* out = buf;
    if (need > sizeof(buf)) {
        heap.resize(need);
        out = heap.data();
    }

    size_t w = 0;
    for (size_t j = 0; j < n; ++j) {
        uint32_t cp = p[j];
        if (cp >= 0xD800 && cp <= 0xDBFF && j + 1 < n &&
            p[j + 1] >= 0xDC00 && p[j + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (p[j + 1] - 0xDC00);
            ++j;
        }
        if (cp < 0x80) {
            out[w++] = (char) cp;
        } else if (cp < 0x800) {
            out[w++] = (char) (0xC0 | (cp >> 6));
            out[w++] = (char) (0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out[w++] = (char) (0xE0 | (cp >> 12));
            out[w++] = (char) (0x80 | ((cp >> 6) & 0x3F));
            out[w++] = (char) (0x80 | (cp & 0x3F));
        } else {
            out[w++] = (char) (0xF0 | (cp >> 18));
            out[w++] = (char) (0x80 | ((cp >> 12) & 0x3F));
            out[w++] = (char) (0x80 | ((cp >> 6) & 0x3F));
            out[w++] = (char) (0x80 | (cp & 0x3F));
        }
    }
    lua_pushlstring(L, out, w);
}

// ---------------------------------------------------------------------------
// Push classified values
// ---------------------------------------------------------------------------

void PushValue(lua_State* L, const Variant& v, Pres pres,
               std::string_view typeName) {
    switch (pres) {
        case Pres::Number:
            if (v.k == Kind::I) lua_pushinteger(L, v.i);
            else if (v.k == Kind::F) lua_pushnumber(L, (lua_Number) v.f);
            else if (v.k == Kind::D) lua_pushnumber(L, v.d);
            else lua_pushinteger(L, 0);
            break;
        case Pres::String:
            if (!v.i) lua_pushnil(L);
            else PushIl2CppString(L, (Il2CppString*) v.i);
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

// ---------------------------------------------------------------------------
// Lua -> Variant
// ---------------------------------------------------------------------------

// read x/y/z/w style fields from a table or math userdata
bool ReadXYZW(sol::object o, float* out, int need) {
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

} // namespace ule::bindings
