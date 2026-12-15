#include "signature.hpp"

#include <stdexcept>
#include <cstring>

#include "mono_types.hpp"

namespace ule {

using il2cpp::Il2CppClass;
using il2cpp::Il2CppType;
using il2cpp::MethodInfo;

using enum mono::Type;   // kVoid, kBoolean, ... constants (mono_types.hpp)

// Struct args/returns beyond this are refused (protects the ffi stack
// staging); real game types stay far below it.
static constexpr uint32_t kMaxStructBytes = kMaxStructSize;

static bool IsUnityEngineStruct(const Il2CppClass* k, const char* wantName) {
    return k && std::strcmp(k->namespaze, "UnityEngine") == 0 &&
           std::strcmp(k->name, wantName) == 0;
}

static std::string ClassFullName(const Il2CppClass* k) {
    if (!k) return "<null>";
    if (k->namespaze && *k->namespaze)
        return std::string(k->namespaze) + "." + k->name;
    return k->name;
}

std::string TypeNameOf(const Il2CppType* type) {
    if (!type) return "<null>";
    switch ((unsigned) type->type) {
        case mono::kVoid: return "void";
        case mono::kBoolean: return "bool";
        case mono::kChar: return "char";
        case mono::kI1: return "sbyte";
        case mono::kU1: return "byte";
        case mono::kI2: return "short";
        case mono::kU2: return "ushort";
        case mono::kI4: return "int";
        case mono::kU4: return "uint";
        case mono::kI8: return "long";
        case mono::kU8: return "ulong";
        case mono::kR4: return "float";
        case mono::kR8: return "double";
        case mono::kString: return "string";
        case mono::kI: return "IntPtr";
        case mono::kU: return "UIntPtr";
        case mono::kObject: return "object";
        default: break;
    }
    Il2CppClass* k = il2cpp::api.class_from_il2cpp_type(type);
    return k ? ClassFullName(k) : "<unknown>";
}

// Scalar width + signedness of an il2cpp integer-ish type.
static bool IntegralTraits(const Il2CppType* t, uint8_t& width, bool& isUnsigned) {
    if (!t) { width = 8; isUnsigned = false; return true; }
    switch ((unsigned) t->type) {
        case mono::kBoolean: width = 1; isUnsigned = true;  return true;
        case mono::kChar:    width = 2; isUnsigned = true;  return true;
        case mono::kI1:      width = 1; isUnsigned = false; return true;
        case mono::kU1:      width = 1; isUnsigned = true;  return true;
        case mono::kI2:      width = 2; isUnsigned = false; return true;
        case mono::kU2:      width = 2; isUnsigned = true;  return true;
        case mono::kI4:      width = 4; isUnsigned = false; return true;
        case mono::kU4:      width = 4; isUnsigned = true;  return true;
        case mono::kI8:      width = 8; isUnsigned = false; return true;
        case mono::kU8:      width = 8; isUnsigned = true;  return true;
        default:
            width = (uint8_t) sizeof(void*); isUnsigned = false; return true;
    }
}

bool IsUnsignedType(const Il2CppType* t) {
    uint8_t w; bool u;
    IntegralTraits(t, w, u);
    return u;
}

static ParamSig ClassifyValueClass(const Il2CppClass* k, const std::string& ctx) {
    ParamSig p;
    p.typeName = ClassFullName(k);

    // Well-known UnityEngine float aggregates (HFA) map to math kinds.
    if (IsUnityEngineStruct(k, "Vector2")) { p.k = Kind::V2; p.pres = Pres::MathV2; p.width = sizeof(V2); return p; }
    if (IsUnityEngineStruct(k, "Vector3")) { p.k = Kind::V3; p.pres = Pres::MathV3; p.width = sizeof(V3); return p; }
    if (IsUnityEngineStruct(k, "Vector4") || IsUnityEngineStruct(k, "Quaternion") ||
        IsUnityEngineStruct(k, "Color")    || IsUnityEngineStruct(k, "Rect")) {
        p.k = Kind::V4; p.pres = Pres::MathV4; p.width = sizeof(V4); return p;
    }

    uint32_t align = 0;
    int32_t size = il2cpp::api.class_value_size((Il2CppClass*) k, &align);
    (void) align;
    if (size <= 0 || (uint32_t) size > kMaxStructBytes)
        throw std::runtime_error(
            "value type '" + p.typeName + "' (" + std::to_string(size) +
            " bytes) is too large to marshal in " + ctx);

    // Every other value type rides as a dynamically described struct:
    // libffi lowers it with the exact ABI, Lua gets a boxed object whose
    // fields are readable/writable, and modified values are written back.
    p.k = Kind::Struct;
    p.pres = Pres::Struct;
    p.width = (uint8_t) (size > 255 ? 255 : size);   // informational
    p.structKlass = (Il2CppClass*) k;
    p.structSize = (uint32_t) size;
    return p;
}

ParamSig ClassifyType(const Il2CppType* type, const std::string& ctx) {
    ParamSig p;
    if (!type) throw std::runtime_error("null type in " + ctx);

    if (type->byref) {
        // out/ref argument: pointer slot + Ref presentation. The pointed-to
        // element type is classified with the byref bit cleared; class lookups
        // through typeInfo resolve to the element class.
        p.k = Kind::I;
        p.pres = Pres::Ref;
        p.byref = true;
        p.width = (uint8_t) sizeof(void*);
        p.typeName = TypeNameOf(type);
        p.typeInfo = type;   // metadata-owned pointer (stable)
        Il2CppType tmp = *type;
        tmp.byref = 0;
        try {
            ParamSig elem = ClassifyType(&tmp, ctx);
            p.elemK = elem.k;
            p.elemPres = elem.pres;
            p.elemTypeName = elem.typeName;
            // full element classification so Ref wrappers can box/convert
            p.structKlass = elem.structKlass;
            p.structSize = elem.structSize;
            p.isUnsigned = elem.isUnsigned;
            p.width = elem.width;
        } catch (...) {
            p.elemK = Kind::I;
            p.elemPres = Pres::Number;
            p.elemTypeName = TypeNameOf(&tmp);
        }
        return p;
    }

    p.typeInfo = type;

    switch ((unsigned) type->type) {
        case mono::kVoid:
            p.k = Kind::Void; p.pres = Pres::Number; p.typeName = "void"; return p;
        case mono::kBoolean:
        case mono::kChar:
        case mono::kI1: case mono::kU1: case mono::kI2: case mono::kU2:
        case mono::kI4: case mono::kU4: case mono::kI8: case mono::kU8:
        case mono::kI:  case mono::kU:
            p.k = Kind::I; p.pres = Pres::Number;
            IntegralTraits(type, p.width, p.isUnsigned);
            p.typeName = TypeNameOf(type);
            return p;
        case mono::kPtr:
        case mono::kFnPtr:
        case mono::kSentinel:
            p.k = Kind::I; p.pres = Pres::Number;
            p.width = (uint8_t) sizeof(void*);
            p.typeName = TypeNameOf(type);
            return p;
        case mono::kR4:
            p.k = Kind::F; p.pres = Pres::Number; p.width = 4; p.typeName = "float"; return p;
        case mono::kR8:
            p.k = Kind::D; p.pres = Pres::Number; p.width = 8; p.typeName = "double"; return p;
        case mono::kString:
            p.k = Kind::I; p.pres = Pres::String;
            p.width = (uint8_t) sizeof(void*);
            p.typeName = "string"; return p;
        case mono::kObject:
        case mono::kClass:
        case mono::kSzArray: case mono::kArray:
        case mono::kGenericInst:
            p.k = Kind::I; p.pres = Pres::Object;
            p.width = (uint8_t) sizeof(void*);
            p.typeName = TypeNameOf(type); return p;
        case mono::kValueType: {
            Il2CppClass* k = il2cpp::api.class_from_il2cpp_type(type);
            if (k == nullptr)
                throw std::runtime_error("cannot resolve value type class in " + ctx);
            if (il2cpp::api.class_is_enum && il2cpp::api.class_is_enum(k)) {
                // enums ride in integer slots of their underlying width
                ParamSig ep = ClassifyValueClass(k, ctx);
                // enums are classified by value size; keep the scalar path
                uint32_t align = 0;
                int32_t size = il2cpp::api.class_value_size(k, &align);
                p.k = Kind::I; p.pres = Pres::Number;
                p.width = size <= 0 ? 4 : (uint8_t) size;
                if (p.width > 8) p.width = 8;
                p.isUnsigned = false;
                p.typeName = ClassFullName(k);
                (void) ep;
                return p;
            }
            return ClassifyValueClass(k, ctx);
        }
        case mono::kVar:
        case mono::kMVar:
            throw std::runtime_error(
                "unresolved generic parameter in " + ctx +
                " (use the method of a concrete generic type)");
        default:
            throw std::runtime_error(
                "unsupported parameter kind " + std::to_string(type->type) +
                " (" + TypeNameOf(type) + ") in " + ctx);
    }
}

bool ClassifyField(const il2cpp::FieldInfo* field, ParamSig& out) {
    if (!field || !field->type) return false;
    try {
        out = ClassifyType(field->type, std::string("field '") + field->name + "'");
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

std::string PrettySignature(const MethodInfo* info) {
    if (!info) return "<null method>";
    std::string s = TypeNameOf(info->return_type);
    s += " ";
    s += il2cpp::ClassName(info->klass);
    s += "::";
    s += info->name ? info->name : "?";
    s += "(";
    for (uint8_t i = 0; i < info->parameters_count; ++i) {
#if UNITY_VER < 212
        const Il2CppType* pt = info->parameters[i].parameter_type;
#else
        const Il2CppType* pt = info->parameters[i];
#endif
        if (i) s += ", ";
        s += TypeNameOf(pt);
    }
    s += ")";
    return s;
}

ParamSig ReturnSigOf(const SigInfo& sig) {
    ParamSig r;
    r.k = sig.ret;
    r.pres = sig.retPres;
    r.typeName = sig.retTypeName;
    r.typeInfo = sig.retTypeInfo;
    r.width = sig.retWidth;
    r.isUnsigned = false;
    r.structKlass = sig.retStructKlass;
    r.structSize = sig.retStructSize;
    return r;
}

SigInfo ClassifyMethod(const MethodInfo* info) {
    if (!info || !info->methodPointer)
        throw std::runtime_error("method is not compiled (no code pointer)");

    SigInfo sig;
    sig.pretty = PrettySignature(info);

    // il2cpp AOT calling convention (Unity 2018.1+):
    //   instance: (this, params..., const MethodInfo*)
    //   static:   (params..., const MethodInfo*)
    // Unity 2017.x and older used a dummy leading pointer for statics instead.
#if UNITY_VER > 174
    sig.hasThis = (info->flags & 0x0010) == 0;   // METHOD_ATTRIBUTE_STATIC
    sig.hiddenMethodInfo = true;
#else
    sig.hasThis = true;                          // dummy void* even for statics
    sig.hiddenMethodInfo = false;
#endif

    if (info->return_type) {
        ParamSig r = ClassifyType(info->return_type, "return value of " + sig.pretty);
        if (r.byref)
            throw std::runtime_error("by-ref return type in " + sig.pretty + " is not supported");
        if (r.k == Kind::Void) {
            sig.ret = Kind::Void;
            sig.retPres = Pres::Number;
            sig.retTypeName = "void";
            sig.retWidth = 0;
        } else {
            sig.ret = r.k;
            sig.retPres = r.pres;
            sig.retTypeName = r.typeName;
            sig.retWidth = r.width;
            sig.retStructKlass = r.structKlass;
            sig.retStructSize = r.structSize;
        }
        sig.retTypeInfo = info->return_type;
    }

    if (info->parameters_count > 32)
        throw std::runtime_error("method has too many parameters: " + sig.pretty);

    for (uint8_t i = 0; i < info->parameters_count; ++i) {
#if UNITY_VER < 212
        // Unity 2019.4 / 2020.x: parameters is ParameterInfo* (name, type, token)
        const Il2CppType* pt = info->parameters[i].parameter_type;
#else
        // Unity 2021.2+: parameters is a plain Il2CppType** array
        const Il2CppType* pt = info->parameters[i];
#endif
        ParamSig p = ClassifyType(pt,
            "argument #" + std::to_string((int) i + 1) + " of " + sig.pretty);
        sig.params.push_back(p);
    }
    return sig;
}

} // namespace ule
