// ---------------------------------------------------------------------------
// ffi_type synthesis: turn il2cpp value-type metadata into libffi aggregate
// descriptors with the exact ABI-relevant layout.
//
// Because ffi_type.size/alignment are set to the real il2cpp values
// (non-zero), libffi does not re-layout them; the element list only drives
// register classification:
//   * arm64: all-float aggregates (HFAs, e.g. Vector3) travel in v registers,
//     mixed/integer composites in x registers or on the stack - identical to
//     what clang generates for the AOT code.
//   * arm32 (armeabi-v7a): composites are copied word-by-word into
//     consecutive core registers (AAPCS), matching the softfp il2cpp codegen.
//
// Synthesized types are cached per Il2CppClass and live for the process
// lifetime (il2cpp classes are stable once loaded).
// ---------------------------------------------------------------------------
#include "ffi_bridge.hpp"

#include <algorithm>
#include <cstring>
#include <unordered_map>

#include "il2cpp_api.hpp"
#include "mono_types.hpp"

namespace ule {

using il2cpp::Il2CppClass;
using il2cpp::Il2CppObject;
using il2cpp::Il2CppType;

// ---------------------------------------------------------------------------
// Static math types (must mirror the il2cpp layout: packed floats)
// ---------------------------------------------------------------------------
namespace {

ffi_type* kMathElemsV2[] = { &ffi_type_float, &ffi_type_float, nullptr };
ffi_type* kMathElemsV3[] = { &ffi_type_float, &ffi_type_float, &ffi_type_float, nullptr };
ffi_type* kMathElemsV4[] = { &ffi_type_float, &ffi_type_float, &ffi_type_float,
                             &ffi_type_float, nullptr };

struct MathFfiTypes {
    ffi_type v2{}, v3{}, v4{};
    MathFfiTypes() {
        auto init = [](ffi_type& t, ffi_type** elems, size_t size) {
            t.type = FFI_TYPE_STRUCT;
            t.elements = elems;
            t.size = size;
            t.alignment = alignof(float);
        };
        init(v2, kMathElemsV2, sizeof(V2));
        init(v3, kMathElemsV3, sizeof(V3));
        init(v4, kMathElemsV4, sizeof(V4));
    }
};
MathFfiTypes g_mathFfi;   // non-const: ffi_type* is handed to libffi APIs

} // namespace

ffi_type* MathFfiType(Kind k) {
    switch (k) {
        case Kind::V2: return &g_mathFfi.v2;
        case Kind::V3: return &g_mathFfi.v3;
        case Kind::V4: return &g_mathFfi.v4;
        default: return nullptr;
    }
}

// ---------------------------------------------------------------------------
// Struct ffi_type synthesis from il2cpp field layout (cached per class)
// ---------------------------------------------------------------------------
namespace {

struct StructFfiType {
    ffi_type type{};
    std::vector<ffi_type*> elems{};   // stable storage for type.elements
};

std::recursive_mutex g_structMutex;
std::unordered_map<Il2CppClass*, StructFfiType*> g_structTypes;

ffi_type* BuildStructFfiType(Il2CppClass* k);   // fwd

// Scalar ffi_type for a leaf field / parameter type (or nullptr).
ffi_type* ScalarFfiTypeOf(const Il2CppType* t, uint32_t* sizeOut) {
    if (!t) return nullptr;
    using namespace mono;
    switch ((unsigned) t->type) {
        case kBoolean: *sizeOut = 1; return &ffi_type_sint8;
        case kChar:    *sizeOut = 2; return &ffi_type_sint16;   // UTF-16
        case kI1:      *sizeOut = 1; return &ffi_type_sint8;
        case kU1:      *sizeOut = 1; return &ffi_type_uint8;
        case kI2:      *sizeOut = 2; return &ffi_type_sint16;
        case kU2:      *sizeOut = 2; return &ffi_type_uint16;
        case kI4:      *sizeOut = 4; return &ffi_type_sint32;
        case kU4:      *sizeOut = 4; return &ffi_type_uint32;
        case kI8:      *sizeOut = 8; return &ffi_type_sint64;
        case kU8:      *sizeOut = 8; return &ffi_type_uint64;
        case kR4:      *sizeOut = 4; return &ffi_type_float;
        case kR8:      *sizeOut = 8; return &ffi_type_double;
        case kPtr: case kFnPtr: case kI: case kU:              // pointer-ish
        case kString: case kClass: case kArray: case kGenericInst:
        case kObject: case kSzArray:                           // ref-ish
            *sizeOut = sizeof(void*);
            return &ffi_type_pointer;
        default: return nullptr;
    }
}

struct FieldLeaf {
    uint32_t offset{};
    uint32_t size{};
    ffi_type* type{};
};

// Collect the flat leaf layout of a value type. `base` is added to every
// field offset (nested struct expansion). Returns false when the layout
// cannot be expressed (overlaps, misaligned members, unsupported leaves).
bool CollectLeaves(Il2CppClass* k, uint32_t base, uint32_t totalSize,
                   std::vector<FieldLeaf>& out) {
    if (!k || !k->fields) return false;
    const size_t hdr = sizeof(Il2CppObject);

    for (uint16_t i = 0; i < k->field_count; ++i) {
        const il2cpp::FieldInfo* f = &k->fields[i];
        if (!f->type || (f->type->attrs & mono::kFieldStatic)) continue;

        // Value-type instance field offsets are object-relative; the raw
        // data offset subtracts the header (same math as BNM's FieldBase).
        const int32_t objRel = f->offset;
        if (objRel < 0) continue;
        const int64_t rawOff = (int64_t) objRel - (int64_t) hdr;
        if (rawOff < 0) continue;                 // not a data field
        if ((uint64_t) rawOff + base >= totalSize) return false;

        uint32_t leafSize = 0;
        ffi_type* leafType = nullptr;

        if (f->type->type == (unsigned) mono::kValueType) {  // nested value type or enum
            Il2CppClass* fk = il2cpp::api.class_from_il2cpp_type(f->type);
            if (!fk) return false;
            if (il2cpp::api.class_is_enum && il2cpp::api.class_is_enum(fk)) {
                // enums are their underlying integer type
                uint32_t ealign = 0;
                int32_t esz = il2cpp::api.class_value_size(fk, &ealign);
                switch (esz) {
                    case 1: leafType = &ffi_type_sint8;  break;
                    case 2: leafType = &ffi_type_sint16; break;
                    case 4: leafType = &ffi_type_sint32; break;
                    case 8: leafType = &ffi_type_sint64; break;
                    default: return false;
                }
                leafSize = (uint32_t) esz;
            } else {
                // nested value type: keep it as one aggregate element
                // (libffi backends handle nested aggregates).
                leafType = BuildStructFfiType(fk);
                if (!leafType) return false;
                leafSize = (uint32_t) leafType->size;
            }
        } else {
            leafType = ScalarFfiTypeOf(f->type, &leafSize);
            if (!leafType) return false;
        }

        uint32_t align = (uint32_t) leafType->alignment;
        if (align == 0) align = 1;
        const uint32_t off = base + (uint32_t) rawOff;
        if (off % align != 0) return false;       // explicit/packed layout: refuse
        if (off + leafSize > totalSize) return false;

        out.push_back({off, leafSize, leafType});
    }
    return true;
}

bool IsUnityEngineStruct(const Il2CppClass* k, const char* name) {
    return k && k->name && strcmp(k->name, name) == 0 && k->namespaze &&
           strcmp(k->namespaze, "UnityEngine") == 0;
}

ffi_type* BuildStructFfiType(Il2CppClass* k) {
    if (!k) return nullptr;

    std::lock_guard<std::recursive_mutex> g(g_structMutex);
    auto it = g_structTypes.find(k);
    if (it != g_structTypes.end()) return &it->second->type;

    // recursive_mutex: nested value types recurse into this function while
    // the lock is held (value-type cycles are impossible in CLR).
    uint32_t align = 0;
    int32_t size = il2cpp::api.class_value_size(k, &align);
    if (size <= 0) return nullptr;
    uint32_t total = (uint32_t) size;
    if (total > MaxStructSize()) return nullptr;
    if (align == 0) align = 1;
    if (align > 16) align = 16;

    // Known UnityEngine float aggregates are static HFA types.
    if (IsUnityEngineStruct(k, "Vector2")) return MathFfiType(Kind::V2);
    if (IsUnityEngineStruct(k, "Vector3")) return MathFfiType(Kind::V3);
    if (IsUnityEngineStruct(k, "Vector4") || IsUnityEngineStruct(k, "Quaternion") ||
        IsUnityEngineStruct(k, "Color")    || IsUnityEngineStruct(k, "Rect"))
        return MathFfiType(Kind::V4);

    std::vector<FieldLeaf> leaves;
    if (!CollectLeaves(k, 0, total, leaves)) return nullptr;

    // Sort by offset and validate: strictly increasing, non-overlapping.
    std::sort(leaves.begin(), leaves.end(),
              [](const FieldLeaf& a, const FieldLeaf& b) { return a.offset < b.offset; });
    uint32_t cur = 0;
    for (const FieldLeaf& lf : leaves) {
        if (lf.offset < cur) return nullptr;      // overlap (union layout)
        cur = lf.offset + lf.size;
    }
    if (cur > total) return nullptr;

    // Materialise: sint8 fillers express inter-member gaps so that the
    // element walk lands exactly on each member offset.
    auto* st = new StructFfiType();
    st->type.type = FFI_TYPE_STRUCT;
    st->type.size = total;
    st->type.alignment = align;
    cur = 0;
    for (const FieldLeaf& lf : leaves) {
        for (uint32_t p = cur; p < lf.offset; ++p)
            st->elems.push_back(&ffi_type_sint8);
        st->elems.push_back(lf.type);
        cur = lf.offset + lf.size;
    }
    if (st->elems.empty()) {
        // No instance fields (empty struct / weird metadata): describe the
        // payload as bytes; cannot be an HFA, so this is ABI-correct.
        for (uint32_t p = 0; p < total; ++p)
            st->elems.push_back(&ffi_type_sint8);
    }
    st->elems.push_back(nullptr);
    st->type.elements = st->elems.data();

    g_structTypes[k] = st;
    return &st->type;
}

} // namespace

ffi_type* StructFfiTypeFor(Il2CppClass* k) { return BuildStructFfiType(k); }

} // namespace ule
