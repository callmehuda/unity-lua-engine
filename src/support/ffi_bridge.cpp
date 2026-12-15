// ---------------------------------------------------------------------------
// libffi bridge core: cif building, the shared closure bind function and
// GlossHook installation. (ffi_type synthesis lives in ffi_types.cpp.)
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
// * The hidden MethodInfo* is forwarded as a plain pointer argument so the
//   original receives the same value the caller passed.
// ---------------------------------------------------------------------------
#include "ffi_bridge.hpp"

#include <cstring>

#include <Gloss.h>

#include "il2cpp_api.hpp"
#include "log.hpp"
#include "mono_types.hpp"

namespace ule {

using il2cpp::Il2CppObject;

// ---------------------------------------------------------------------------
// ParamSig -> ffi_type
// ---------------------------------------------------------------------------

namespace {

// Integer slots: by-ref / object / string / raw pointers ride as pointers.
ffi_type* ScalarSlotType(uint8_t width) {
    switch (width) {
        case 1: return &ffi_type_sint8;
        case 2: return &ffi_type_sint16;
        case 4: return &ffi_type_sint32;
        case 8: return &ffi_type_sint64;
        default: return &ffi_type_pointer;
    }
}

ffi_type* KindSlotType(Kind k, Pres pres, uint8_t width,
                       il2cpp::Il2CppClass* structKlass) {
    switch (k) {
        case Kind::Void:  return &ffi_type_void;
        case Kind::I:
            if (pres == Pres::Object || pres == Pres::String || pres == Pres::Ref)
                return &ffi_type_pointer;
            return ScalarSlotType(width);
        case Kind::F:     return &ffi_type_float;
        case Kind::D:     return &ffi_type_double;
        case Kind::V2:
        case Kind::V3:
        case Kind::V4:    return MathFfiType(k);
        case Kind::Struct: return structKlass ? StructFfiTypeFor(structKlass) : nullptr;
    }
    return nullptr;
}

} // namespace

ffi_type* FfiTypeOfParam(const ParamSig& p) {
    return KindSlotType(p.k, p.pres, p.width, p.structKlass);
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

    hd->retType = KindSlotType(sig.ret, sig.retPres, sig.retWidth, sig.retStructKlass);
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
                if (data && sig.retStructSize > 0 && sig.retStructSize <= MaxStructSize())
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
