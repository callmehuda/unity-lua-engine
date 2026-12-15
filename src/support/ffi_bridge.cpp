// ---------------------------------------------------------------------------
// libffi bridge core: ffi_type synthesis from il2cpp metadata, cif building,
// the shared closure bind function and GlossHook installation.
//
// ABI notes
// ---------
// * il2cpp AOT (2018.1+) calling convention: instance methods take
//   (this, params..., const MethodInfo*); statics take (params..., const
//   MethodInfo*). Unity 2017.x and older pass a dummy pointer for statics -
//   handled by ClassifyMethod().
// * Scalar widths must match the C# parameter type exactly: on armeabi-v7a
//   an `int` travels in one core register while a `long` takes an aligned
//   register pair, so describing every integer as 64-bit would misroute the
//   whole call. ParamSig::width carries the true size.
// * Value types/structs are described as ffi_type aggregates built from the
//   il2cpp field layout. Because ffi_type.size/alignment are set to the
//   real il2cpp values (non-zero), libffi does not re-layout them; the
//   element list only drives register classification:
//     - arm64: all-float aggregates (HFAs, e.g. Vector3) travel in v
//       registers, mixed/integer composites in x registers or on the
//       stack - identical to what clang generates for the AOT code.
//     - arm32: composites are copied word-by-word into consecutive core
//       registers (AAPCS), which is what the softfp il2cpp codegen uses.
// * The hidden MethodInfo* is forwarded as a plain pointer argument so the
//   original receives the same value the caller passed.
// ---------------------------------------------------------------------------
#include "ffi_bridge.hpp"

#include <android/log.h>
#include <algorithm>
#include <cstring>
#include <unordered_map>

#include <Gloss.h>

#include "il2cpp_api.hpp"

#define TAG "UnityLua"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

namespace ule {

using il2cpp::Il2CppClass;
using il2cpp::Il2CppObject;
using il2cpp::Il2CppType;
using il2cpp::MethodInfo;

// ---------------------------------------------------------------------------
// Static math types (must mirror the il2cpp layout: packed floats)
// ---------------------------------------------------------------------------
namespace {

ffi_type* kMathElemsV2[] = { &ffi_type_float, &ffi_type_float, nullptr };
ffi_type* kMathElemsV3[] = { &ffi_type_float, &ffi_type_float, &ffi_type_float, nullptr };
ffi_type* kMathElemsV4[] = { &ffi_type_float, &ffi_type_float, &ffi_type_float,
                             &ffi_type_float, nullptr };

ffi_type kFfiV2{};
ffi_type kFfiV3{};
ffi_type kFfiV4{};

struct MathTypesInit {
    MathTypesInit() {
        kFfiV2.type = FFI_TYPE_STRUCT; kFfiV2.elements = kMathElemsV2;
        kFfiV2.size = sizeof(V2); kFfiV2.alignment = alignof(float);
        kFfiV3.type = FFI_TYPE_STRUCT; kFfiV3.elements = kMathElemsV3;
        kFfiV3.size = sizeof(V3); kFfiV3.alignment = alignof(float);
        kFfiV4.type = FFI_TYPE_STRUCT; kFfiV4.elements = kMathElemsV4;
        kFfiV4.size = sizeof(V4); kFfiV4.alignment = alignof(float);
    }
} g_mathTypesInit;

// Guard against absurdly large struct args (stack blow-up protection);
// il2cpp types that big are pathological (fixed buffers in structs etc.).
constexpr uint32_t kMaxStructSize = 1024;

} // namespace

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
    switch (t->type) {
        // mono type enum (stable, see signature.cpp)
        case 0x02: *sizeOut = 1; return &ffi_type_sint8;    // bool
        case 0x03: *sizeOut = 2; return &ffi_type_sint16;   // char (UTF-16)
        case 0x04: *sizeOut = 1; return &ffi_type_sint8;    // i1
        case 0x05: *sizeOut = 1; return &ffi_type_uint8;    // u1
        case 0x06: *sizeOut = 2; return &ffi_type_sint16;   // i2
        case 0x07: *sizeOut = 2; return &ffi_type_uint16;   // u2
        case 0x08: *sizeOut = 4; return &ffi_type_sint32;   // i4
        case 0x09: *sizeOut = 4; return &ffi_type_uint32;   // u4
        case 0x0a: *sizeOut = 8; return &ffi_type_sint64;   // i8
        case 0x0b: *sizeOut = 8; return &ffi_type_uint64;   // u8
        case 0x0c: *sizeOut = 4; return &ffi_type_float;    // r4
        case 0x0d: *sizeOut = 8; return &ffi_type_double;   // r8
        case 0x0f: case 0x1b: case 0x18: case 0x19:         // ptr / fnptr / I / U
        case 0x0e: case 0x12: case 0x14: case 0x15:         // string/class/array/generic
        case 0x1c: case 0x1d:                               // object / szarray
            *sizeOut = sizeof(void*);
            return &ffi_type_pointer;
        default: return nullptr;
    }
}

struct FieldLeaf {
    uint32_t offset{};
    uint32_t size{};
    uint32_t alignment{};
    ffi_type* type{};
};

// Collect the flat leaf layout of a value type. `base` is added to every
// field offset (nested struct expansion). Returns false when the layout
// cannot be expressed (overlaps, misaligned members, unsupported leaves).
bool CollectLeaves(Il2CppClass* k, uint32_t base, uint32_t totalSize,
                   std::vector<FieldLeaf>& out) {
    if (!k || !k->fields) return false;
    const size_t hdr = sizeof(il2cpp::Il2CppObject);

    for (uint16_t i = 0; i < k->field_count; ++i) {
        const il2cpp::FieldInfo* f = &k->fields[i];
        if (!f->type) continue;
        if (f->type->attrs & 0x0010) continue;   // FIELD_ATTRIBUTE_STATIC

        // Value-type instance field offsets are object-relative; the raw
        // data offset subtracts the header (same math as BNM's FieldBase).
        const int32_t objRel = f->offset;
        if (objRel < 0) continue;
        const int64_t rawOff = (int64_t) objRel - (int64_t) hdr;
        if (rawOff < 0) continue;                // not a data field
        if ((uint64_t) rawOff + base >= totalSize) return false;

        uint32_t leafSize = 0;
        ffi_type* leafType = nullptr;

        if (f->type->type == 0x11) {             // VALUETYPE: nested or enum
            Il2CppClass* fk = il2cpp::api.class_from_il2cpp_type(f->type);
            if (!fk) return false;
            if (il2cpp::api.class_is_enum && il2cpp::api.class_is_enum(fk)) {
                // enums are their underlying integer type
                uint32_t ealign = 0;
                int32_t esz = il2cpp::api.class_value_size(fk, &ealign);
                if (esz == 1) leafType = &ffi_type_sint8;
                else if (esz == 2) leafType = &ffi_type_sint16;
                else if (esz == 4) leafType = &ffi_type_sint32;
                else if (esz == 8) leafType = &ffi_type_sint64;
                else return false;
                leafSize = (uint32_t) esz;
            } else {
                // nested value type: recurse and keep it as one aggregate
                // element (libffi backends handle nested aggregates).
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
        if (off % align != 0) return false;      // explicit/packed layout: refuse
        if (off + leafSize > totalSize) return false;

        out.push_back({off, leafSize, align, leafType});
    }
    return true;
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
    if (total > kMaxStructSize) return nullptr;
    if (align == 0) align = 1;
    if (align > 16) align = 16;

    // Known UnityEngine float aggregates are static HFA types.
    if (k->namespaze && strcmp(k->namespaze, "UnityEngine") == 0) {
        if (strcmp(k->name, "Vector2") == 0) return &kFfiV2;
        if (strcmp(k->name, "Vector3") == 0) return &kFfiV3;
        if (strcmp(k->name, "Vector4") == 0 ||
            strcmp(k->name, "Quaternion") == 0 ||
            strcmp(k->name, "Color") == 0 ||
            strcmp(k->name, "Rect") == 0)
            return &kFfiV4;
    }

    std::vector<FieldLeaf> leaves;
    if (!CollectLeaves(k, 0, total, leaves)) return nullptr;

    // Sort by offset and validate: strictly increasing, non-overlapping.
    std::sort(leaves.begin(), leaves.end(),
              [](const FieldLeaf& a, const FieldLeaf& b) { return a.offset < b.offset; });
    uint32_t cur = 0;
    for (size_t i = 0; i < leaves.size(); ++i) {
        if (leaves[i].offset < cur) return nullptr;   // overlap (union)
        cur = leaves[i].offset + leaves[i].size;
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

// ---------------------------------------------------------------------------
// ParamSig -> ffi_type
// ---------------------------------------------------------------------------

ffi_type* FfiTypeOfParam(const ParamSig& p) {
    switch (p.k) {
        case Kind::Void:  return &ffi_type_void;
        case Kind::I: {
            // by-ref / object / string / raw pointers ride as pointers
            switch (p.pres) {
                case Pres::Object:
                case Pres::String:
                case Pres::Ref:
                    return &ffi_type_pointer;
                default: break;
            }
            switch (p.width) {
                case 1: return &ffi_type_sint8;
                case 2: return &ffi_type_sint16;
                case 4: return &ffi_type_sint32;
                case 8: return &ffi_type_sint64;
                default: return &ffi_type_pointer;
            }
        }
        case Kind::F:  return &ffi_type_float;
        case Kind::D:  return &ffi_type_double;
        case Kind::V2: return &kFfiV2;
        case Kind::V3: return &kFfiV3;
        case Kind::V4: return &kFfiV4;
        case Kind::Struct:
            return p.structKlass ? BuildStructFfiType(p.structKlass) : nullptr;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// cif building
// ---------------------------------------------------------------------------

bool BuildCif(HookData* hd) {
    const SigInfo& sig = hd->sig;

    hd->argTypes.clear();
    if (sig.hasThis)
        hd->argTypes.push_back(&ffi_type_pointer);
    for (const ParamSig& p : sig.params) {
        ffi_type* t = FfiTypeOfParam(p);
        if (!t) {
            LOGE("[ffi] unsupported argument type '%s' in %s",
                 p.typeName.c_str(), sig.pretty.c_str());
            return false;
        }
        hd->argTypes.push_back(t);
    }
    if (sig.hiddenMethodInfo)
        hd->argTypes.push_back(&ffi_type_pointer);

    hd->retType = [&]() -> ffi_type* {
        switch (sig.ret) {
            case Kind::Void:  return &ffi_type_void;
            case Kind::I: {
                switch (sig.retPres) {
                    case Pres::Object:
                    case Pres::String:
                    case Pres::Ref:
                        return &ffi_type_pointer;
                    default: break;
                }
                switch (sig.retWidth) {
                    case 1: return &ffi_type_sint8;
                    case 2: return &ffi_type_sint16;
                    case 4: return &ffi_type_sint32;
                    case 8: return &ffi_type_sint64;
                    default: return &ffi_type_pointer;
                }
            }
            case Kind::F:  return &ffi_type_float;
            case Kind::D:  return &ffi_type_double;
            case Kind::V2: return &kFfiV2;
            case Kind::V3: return &kFfiV3;
            case Kind::V4: return &kFfiV4;
            case Kind::Struct:
                return sig.retStructKlass ? BuildStructFfiType(sig.retStructKlass) : nullptr;
        }
        return nullptr;
    }();

    if (!hd->retType) {
        LOGE("[ffi] unsupported return type '%s' in %s",
             sig.retTypeName.c_str(), sig.pretty.c_str());
        return false;
    }

    ffi_status st = ffi_prep_cif(&hd->cif, FFI_DEFAULT_ABI,
                                 (unsigned) hd->argTypes.size(),
                                 hd->retType, hd->argTypes.data());
    if (st != FFI_OK) {
        LOGE("[ffi] ffi_prep_cif failed (%d) for %s", (int) st, sig.pretty.c_str());
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Return slot writing (override / skip default)
// ---------------------------------------------------------------------------

namespace {

void WriteRetSlot(const SigInfo& sig, void* ret, const HookOutcome& out) {
    switch (sig.ret) {
        case Kind::Void: break;
        case Kind::I: {
            int64_t v = out.ret.i;
            memcpy(ret, &v, sig.retWidth ? sig.retWidth : 8);
            break;
        }
        case Kind::F: { float f = out.ret.f; memcpy(ret, &f, 4); break; }
        case Kind::D: { double d = out.ret.d; memcpy(ret, &d, 8); break; }
        case Kind::V2: memcpy(ret, &out.ret.v2, sizeof(V2)); break;
        case Kind::V3: memcpy(ret, &out.ret.v3, sizeof(V3)); break;
        case Kind::V4: memcpy(ret, &out.ret.v4, sizeof(V4)); break;
        case Kind::Struct: {
            Il2CppObject* boxed = (Il2CppObject*) out.retBoxed;
            if (boxed) {
                void* data = il2cpp::api.object_unbox(boxed);
                if (data && sig.retStructSize > 0 && sig.retStructSize <= kMaxStructSize)
                    memcpy(ret, data, sig.retStructSize);
            }
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// The closure bind function: entered with the exact callee ABI.
// ---------------------------------------------------------------------------
void FfiClosureBind(ffi_cif* cif, void* ret, void** avalue, void* ud) {
    (void) cif;
    HookData* hd = (HookData*) ud;
    if (!hd) return;

    // Never let exceptions escape through the libffi trampoline.
    try {
        // Fast path: soft-unhooked (Lua world reloading, hook disabled from
        // Lua, or a re-hook in progress) - forward untouched.
        if (!hd->active.load(std::memory_order_acquire)) {
            ffi_call(&hd->cif, FFI_FN(hd->orig), ret, avalue);
            return;
        }

        HookOutcome out = RunHookCallback(hd, avalue);

        if (out.skipOriginal) {
            // default(T): zero the return slot, then apply the override
            if (hd->retType->size)
                memset(ret, 0, hd->retType->size);
            if (out.overrideReturn)
                WriteRetSlot(hd->sig, ret, out);
            return;
        }

        // Forward (with possibly modified arguments), then override on top.
        ffi_call(&hd->cif, FFI_FN(hd->orig), ret, avalue);
        if (out.overrideReturn)
            WriteRetSlot(hd->sig, ret, out);
    } catch (...) {
        // Should be unreachable (RunHookCallback never throws); forward.
        static std::atomic<uint64_t> s_swallow{0};
        if (s_swallow.fetch_add(1) < 3)
            LOGE("[ffi] unexpected exception in hook #%llu - forwarding",
                 (unsigned long long) hd->id);
        try {
            ffi_call(&hd->cif, FFI_FN(hd->orig), ret, avalue);
        } catch (...) {
            if (hd->retType->size) memset(ret, 0, hd->retType->size);
        }
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Installation (libffi closure + GlossHook)
// ---------------------------------------------------------------------------

bool InstallHook(HookData* hd, const std::string& what) {
    if (!BuildCif(hd)) return false;

    hd->closure = (ffi_closure*) ffi_closure_alloc(sizeof(ffi_closure), &hd->callable);
    if (!hd->closure || !hd->callable) {
        LOGE("[hook] ffi_closure_alloc failed for %s - the device blocks "
             "executable memory for closures (W^X policy without memfd/ashmem)",
             what.c_str());
        return false;
    }

    ffi_status st = ffi_prep_closure_loc(hd->closure, &hd->cif, &FfiClosureBind,
                                         (void*) hd, hd->callable);
    if (st != FFI_OK) {
        LOGE("[hook] ffi_prep_closure_loc failed (%d) for %s", (int) st, what.c_str());
        ffi_closure_free(hd->closure);
        hd->closure = nullptr;
        hd->callable = nullptr;
        return false;
    }

    // GlossHook: on armeabi-v7a the target address carries the Thumb bit
    // (il2cpp armv7 codegen is Thumb-2); GlossHook() differentiates by it.
    hd->glossHandle = (void*) GlossHook(hd->target, hd->callable, &hd->orig);
    if (!hd->glossHandle || !hd->orig) {
        LOGE("[hook] GlossHook failed for %s (target %p)", what.c_str(), hd->target);
        ffi_closure_free(hd->closure);
        hd->closure = nullptr;
        hd->callable = nullptr;
        hd->orig = nullptr;
        return false;
    }
    return true;
}

void HookEnableGloss(HookData* hd) {
    if (hd && hd->glossHandle) GlossHookEnable((GHook) hd->glossHandle);
}

void HookDisableGloss(HookData* hd) {
    if (hd && hd->glossHandle) GlossHookDisable((GHook) hd->glossHandle);
}

} // namespace ule
