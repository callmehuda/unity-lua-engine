// ---------------------------------------------------------------------------
// Field memory access by classification: correctly sign-/zero-extended
// integer reads and sized writes into raw instance/static field memory,
// plus the LuaField-level helpers used by the Field usertype.
// ---------------------------------------------------------------------------
#include "common.hpp"

#include <cstring>
#include <vector>

#include "support/bnm_all.hpp"
#include "support/mono_types.hpp"

namespace ule::bindings {

// ---------------------------------------------------------------------------
// Sized scalar access
// ---------------------------------------------------------------------------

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

// ---------------------------------------------------------------------------
// Read by classification
// ---------------------------------------------------------------------------

sol::object ReadFieldBySig(sol::state_view lua, const ParamSig& sig, void* fieldAddr) {
    switch (sig.k) {
        case Kind::I: {
            int64_t raw = ReadIntegralBySig(sig, fieldAddr);
            if (sig.pres == Pres::String) {
                // string fields are Il2CppString* references
                void* p = nullptr;
                memcpy(&p, fieldAddr, sizeof(void*));
                return sol::make_object(lua,
                    p ? il2cpp::ToUtf8((Il2CppString*) p) : std::string());
            }
            if (sig.typeInfo && sig.typeInfo->type == (unsigned) mono::kBoolean)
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

// ---------------------------------------------------------------------------
// Write by classification
// ---------------------------------------------------------------------------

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
// LuaField-level access (instance vs static)
// ---------------------------------------------------------------------------

namespace {

bool IsStaticField(const il2cpp::FieldInfo* f) {
    return f && f->type && (f->type->attrs & mono::kFieldStatic);
}

size_t StaticFieldBufSize(const ParamSig& sig) {
    if (sig.k == Kind::Struct) return sig.structSize ? sig.structSize : 24;
    return 24;
}

} // namespace

sol::object ReadField(sol::state_view lua, LuaField& lf, Il2CppObject* self) {
    if (!lf.f._data) throw std::runtime_error("dead field");
    if (!lf.sigOk) throw std::runtime_error("unsupported field type");
    if (IsStaticField(lf.f._data)) {
        std::vector<uint8_t> buf(StaticFieldBufSize(lf.sig), 0);
        il2cpp::api.field_static_get_value(lf.f._data, buf.data());
        return ReadFieldBySig(lua, lf.sig, buf.data());
    }
    if (!self) throw std::runtime_error("instance field - pass the object: field:get(obj)");
    return ReadFieldBySig(lua, lf.sig, (uint8_t*) self + lf.f._data->offset);
}

void WriteField(LuaField& lf, Il2CppObject* self, sol::object value) {
    if (!lf.f._data) throw std::runtime_error("dead field");
    if (!lf.sigOk) throw std::runtime_error("unsupported field type");
    if (IsStaticField(lf.f._data)) {
        // read-modify-write through the static field buffer
        std::vector<uint8_t> buf(StaticFieldBufSize(lf.sig), 0);
        il2cpp::api.field_static_get_value(lf.f._data, buf.data());
        std::string err;
        WriteFieldBySig(lf.sig, buf.data(), value, err);
        if (!err.empty()) throw std::runtime_error(err);
        il2cpp::api.field_static_set_value(lf.f._data, buf.data());
        return;
    }
    if (!self) throw std::runtime_error("instance field - pass the object: field:set(obj, value)");
    std::string err;
    WriteFieldBySig(lf.sig, (uint8_t*) self + lf.f._data->offset, value, err);
    if (!err.empty()) throw std::runtime_error(err);
}

} // namespace ule::bindings
