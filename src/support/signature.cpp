#include "signature.hpp"

#include <stdexcept>
#include <cstring>

namespace ule {

using il2cpp::Il2CppClass;
using il2cpp::Il2CppType;
using il2cpp::MethodInfo;

// il2cpp type enums (stable values across all supported Unity versions).
enum : unsigned int {
    kMonoEnd = 0x00, kMonoVoid = 0x01, kMonoBoolean = 0x02, kMonoChar = 0x03,
    kMonoI1 = 0x04, kMonoU1 = 0x05, kMonoI2 = 0x06, kMonoU2 = 0x07,
    kMonoI4 = 0x08, kMonoU4 = 0x09, kMonoI8 = 0x0a, kMonoU8 = 0x0b,
    kMonoR4 = 0x0c, kMonoR8 = 0x0d, kMonoString = 0x0e, kMonoPtr = 0x0f,
    kMonoByRef = 0x10, kMonoValueType = 0x11, kMonoClass = 0x12,
    kMonoVar = 0x13, kMonoArray = 0x14, kMonoGenericInst = 0x15,
    kMonoTypeByRef = 0x16, kMonoI = 0x18, kMonoU = 0x19,
    kMonoFnPtr = 0x1b, kMonoObject = 0x1c, kMonoSzArray = 0x1d,
    kMonoMVar = 0x1e, kMonoCModReqD = 0x1f, kMonoInternal = 0x21,
    kMonoModifier = 0x40, kMonoSentinel = 0x41, kMonoPinned = 0x45,
};

// Struct args/returns beyond this are refused (protects the ffi stack
// staging); real game types stay far below it.
static constexpr uint32_t kMaxStructBytes = 1024;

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
    switch (type->type) {
        case kMonoVoid: return "void";
        case kMonoBoolean: return "bool";
        case kMonoChar: return "char";
        case kMonoI1: return "sbyte";
        case kMonoU1: return "byte";
        case kMonoI2: return "short";
        case kMonoU2: return "ushort";
        case kMonoI4: return "int";
        case kMonoU4: return "uint";
        case kMonoI8: return "long";
        case kMonoU8: return "ulong";
        case kMonoR4: return "float";
        case kMonoR8: return "double";
        case kMonoString: return "string";
        case kMonoI: return "IntPtr";
        case kMonoU: return "UIntPtr";
        case kMonoObject: return "object";
        default: break;
    }
    Il2CppClass* k = il2cpp::api.class_from_il2cpp_type(type);
    return k ? ClassFullName(k) : "<unknown>";
}

// Scalar width + signedness of an il2cpp integer-ish type.
static bool IntegralTraits(const Il2CppType* t, uint8_t& width, bool& isUnsigned) {
    if (!t) { width = 8; isUnsigned = false; return true; }
    switch (t->type) {
        case kMonoBoolean: width = 1; isUnsigned = true;  return true;
        case kMonoChar:    width = 2; isUnsigned = true;  return true;
        case kMonoI1:      width = 1; isUnsigned = false; return true;
        case kMonoU1:      width = 1; isUnsigned = true;  return true;
        case kMonoI2:      width = 2; isUnsigned = false; return true;
        case kMonoU2:      width = 2; isUnsigned = true;  return true;
        case kMonoI4:      width = 4; isUnsigned = false; return true;
        case kMonoU4:      width = 4; isUnsigned = true;  return true;
        case kMonoI8:      width = 8; isUnsigned = false; return true;
        case kMonoU8:      width = 8; isUnsigned = true;  return true;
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

    switch (type->type) {
        case kMonoVoid:
            p.k = Kind::Void; p.pres = Pres::Number; p.typeName = "void"; return p;
        case kMonoBoolean:
        case kMonoChar:
        case kMonoI1: case kMonoU1: case kMonoI2: case kMonoU2:
        case kMonoI4: case kMonoU4: case kMonoI8: case kMonoU8:
        case kMonoI:  case kMonoU:
            p.k = Kind::I; p.pres = Pres::Number;
            IntegralTraits(type, p.width, p.isUnsigned);
            p.typeName = TypeNameOf(type);
            return p;
        case kMonoPtr:
        case kMonoFnPtr:
        case kMonoSentinel:
            p.k = Kind::I; p.pres = Pres::Number;
            p.width = (uint8_t) sizeof(void*);
            p.typeName = TypeNameOf(type);
            return p;
        case kMonoR4:
            p.k = Kind::F; p.pres = Pres::Number; p.width = 4; p.typeName = "float"; return p;
        case kMonoR8:
            p.k = Kind::D; p.pres = Pres::Number; p.width = 8; p.typeName = "double"; return p;
        case kMonoString:
            p.k = Kind::I; p.pres = Pres::String;
            p.width = (uint8_t) sizeof(void*);
            p.typeName = "string"; return p;
        case kMonoObject:
        case kMonoClass:
        case kMonoSzArray: case kMonoArray:
        case kMonoGenericInst:
            p.k = Kind::I; p.pres = Pres::Object;
            p.width = (uint8_t) sizeof(void*);
            p.typeName = TypeNameOf(type); return p;
        case kMonoValueType: {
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
        case kMonoVar:
        case kMonoMVar:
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
