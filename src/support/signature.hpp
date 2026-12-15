// ---------------------------------------------------------------------------
// Runtime signature classification: turns an il2cpp MethodInfo into a SigInfo
// (bridge kinds + Lua presentations) or a human-readable error explaining why
// the method cannot be bridged.
// ---------------------------------------------------------------------------
#pragma once

#include <string>
#include "types.hpp"
#include "il2cpp_api.hpp"

namespace ule {

// How a parameter / return value is presented to Lua scripts.
enum class Pres : uint8_t {
    Number = 0,  // plain Lua number (integers, floats, enums, pointers)
    Object,      // Il2CppObject* wrapper (classes, arrays, generic instances)
    String,      // Il2CppString* <-> Lua string (UTF-16 <-> UTF-8 converted)
    MathV2,      // Vector2 userdata
    MathV3,      // Vector3 userdata
    MathV4,      // Vector4 / Quaternion / Color userdata
    Struct,      // value type boxed into an Object wrapper (fields get/set)
    Ref,         // by-ref (out/ref) argument: wrapper with get()/set()
};

// A classified parameter (or return).
struct ParamSig {
    Kind k{Kind::Void};      // bridge slot kind
    Pres pres{Pres::Number}; // Lua presentation
    std::string typeName;    // il2cpp type name for errors / docs
    bool byref{false};       // byref argument (out/ref)

    // il2cpp type of this parameter (for byref: the element type)
    const il2cpp::Il2CppType* typeInfo{};

    // Kind::I scalar width (1/2/4/8). Pointer-ish presentations use the
    // platform pointer size. ABI-critical: on armeabi-v7a a 4-byte int and
    // an 8-byte long occupy different register patterns.
    uint8_t width{8};
    bool isUnsigned{false};  // zero-extend instead of sign-extend on read

    // Kind::Struct: the value-type class (ffi_type synthesized & cached)
    il2cpp::Il2CppClass* structKlass{};
    uint32_t structSize{};

    // for byref params: element classification
    Kind elemK{Kind::I};
    Pres elemPres{Pres::Number};
    std::string elemTypeName;
};

// Full runtime signature of an il2cpp method, resolved for the ffi bridge.
struct SigInfo {
    Kind ret{Kind::Void};
    Pres retPres{Pres::Number};
    std::string retTypeName;
    const il2cpp::Il2CppType* retTypeInfo{};
    uint8_t retWidth{8};             // Kind::I scalar width / F:4 / D:8 / V*:sizeof
    il2cpp::Il2CppClass* retStructKlass{};
    uint32_t retStructSize{};
    bool hasThis{false};           // instance method (this in arg slot 0)
    bool hiddenMethodInfo{false};  // inflated/generic: trailing MethodInfo*
    std::vector<ParamSig> params;  // declared parameters only
    std::string pretty;            // "RetType Method(Type a, Type b)"
};

inline std::string DescribeKinds(const SigInfo& sig) {
    std::string s = KindName(sig.ret);
    s += " (";
    if (sig.hasThis) s += "this, ";
    for (size_t i = 0; i < sig.params.size(); ++i) {
        if (i) s += ", ";
        s += KindName(sig.params[i].k);
        if (sig.params[i].byref) s += "&";
    }
    if (sig.hiddenMethodInfo) s += ", MethodInfo*";
    s += ")";
    return s;
}

// Throws std::runtime_error with a script-friendly message when the signature
// cannot be expressed through the bridge grid.
SigInfo ClassifyMethod(const il2cpp::MethodInfo* info);

// Classified view of a method's return value (used by hook overrides / call
// marshalling to reuse the ParamSig-based conversion helpers).
ParamSig ReturnSigOf(const SigInfo& sig);

// Classify a single type. Used for fields as well.
// `ctx` is used for error messages.
ParamSig ClassifyType(const il2cpp::Il2CppType* type, const std::string& ctx);

// Field kind (value size + kind) for raw memory access; returns false when
// the field type is not directly representable.
bool ClassifyField(const il2cpp::FieldInfo* field, ParamSig& out);

// il2cpp type enum name ("int", "float", "System.String", class name...).
std::string TypeNameOf(const il2cpp::Il2CppType* type);

// true when the (integer-ish) type must be presented to Lua as unsigned.
bool IsUnsignedType(const il2cpp::Il2CppType* t);

// e.g. "Single MoveTowards(Vector3 current, Vector3 target, Single maxDelta)"
std::string PrettySignature(const il2cpp::MethodInfo* info);

} // namespace ule
