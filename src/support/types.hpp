// ---------------------------------------------------------------------------
// UnityLua core value types shared by the bridge layer and the Lua bindings.
// ---------------------------------------------------------------------------
#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

namespace ule {

// POD mirrors of the corresponding UnityEngine value types. Their memory
// layout must (and does) match the il2cpp layout: packed floats, no vtables.
struct V2 { float x{}, y{}; };
struct V3 { float x{}, y{}, z{}; };
struct V4 { float x{}, y{}, z{}, w{}; };

// V4-layout types with distinct Lua identities (Quaternion / Color).
struct QuaternionQ { float x{}, y{}, z{}, w{}; };
struct ColorC      { float x{}, y{}, z{}, w{}; };
static_assert(sizeof(QuaternionQ) == sizeof(V4), "Quaternion must mirror V4");
static_assert(sizeof(ColorC) == sizeof(V4), "Color must mirror V4");

// Bridge-level value kinds. `I` covers every integer/pointer/reference-sized
// slot (with the true scalar width in ParamSig::width), `F`/`D` the float/
// double slots, `V2/V3/V4` homogeneous float aggregates that travel in FP
// registers on arm64, `Struct` arbitrary value types described dynamically
// through libffi (boxed for Lua).
enum class Kind : uint8_t {
    Void = 0,
    I,    // integer slot (1/2/4/8 bytes) or pointer
    F,    // 32-bit float
    D,    // 64-bit double
    V2,   // Vector2  (8 bytes, HFA)
    V3,   // Vector3  (12 bytes, HFA)
    V4,   // Vector4 / Quaternion / Color / Rect (16 bytes, HFA)
    Struct, // arbitrary value type (ffi_type built from il2cpp layout)
};

constexpr const char* KindName(Kind k) {
    switch (k) {
        case Kind::Void: return "void";
        case Kind::I:    return "int/ptr";
        case Kind::F:    return "float";
        case Kind::D:    return "double";
        case Kind::V2:   return "Vector2";
        case Kind::V3:   return "Vector3";
        case Kind::V4:   return "Vector4/Quat/Color";
        case Kind::Struct: return "struct";
    }
    return "?";
}

// Guard against absurdly large struct args/returns (stack blow-up
// protection); real game value types stay far below this.
inline constexpr uint32_t kMaxStructSize = 1024;
inline constexpr uint32_t MaxStructSize() { return kMaxStructSize; }

// Untyped argument/return cell used between the (compile-time typed) bridges
// and the (runtime typed) Lua layer.
struct Variant {
    Kind k{Kind::Void};
    union {
        int64_t i{};
        float   f;
        double  d;
        V2      v2;
        V3      v3;
        V4      v4;
    };
    Variant() = default;
    explicit Variant(int64_t v)   : k(Kind::I), i(v) {}
    explicit Variant(float v)     : k(Kind::F), f(v) {}
    explicit Variant(double v)    : k(Kind::D), d(v) {}
    explicit Variant(const V2& v) : k(Kind::V2), v2(v) {}
    explicit Variant(const V3& v) : k(Kind::V3), v3(v) {}
    explicit Variant(const V4& v) : k(Kind::V4), v4(v) {}
};

// Lua presentations (Pres), ParamSig and SigInfo live in signature.hpp
// because they carry il2cpp type pointers.

} // namespace ule
