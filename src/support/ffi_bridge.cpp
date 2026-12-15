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

#include <chrono>
#include <cstring>
#include <string>

#include <Gloss.h>

#include "il2cpp_api.hpp"
#include "log.hpp"
#include "mono_types.hpp"

namespace ule {

using il2cpp::Il2CppObject;
using il2cpp::Il2CppClass;
using il2cpp::Il2CppType;
using il2cpp::Il2CppString;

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
// Trace rendering (no Lua involvement): compact single-line summaries of
// argument and return slots for the trace mode / trace().
// ---------------------------------------------------------------------------

void AppendBool(std::string& out, bool b) { out += b ? "true" : "false"; }

void AppendFloat(std::string& out, float f) {
    char b[48];
    snprintf(b, sizeof(b), "%g", (double) f);
    out += b;
}

void AppendPtr(std::string& out, const void* p) {
    char b[32];
    snprintf(b, sizeof(b), "%p", p);
    out += b;
}

void AppendKlassName(std::string& out, const Il2CppClass* k) {
    if (!k || !k->name) { out += "null"; return; }
    if (k->namespaze && *k->namespaze) { out += k->namespaze; out += '.'; }
    out += k->name;
}

void AppendQuotedUtf16(std::string& out, const Il2CppString* s, size_t cap) {
    if (!s) { out += "null"; return; }
    std::string utf8 = il2cpp::ToUtf8(s);
    if (utf8.size() > cap) {
        utf8.resize(cap);
        utf8 += "...";
    }
    out += '"';
    out += utf8;
    out += '"';
}

void AppendObject(std::string& out, const Il2CppObject* o) {
    if (!o) { out += "null"; return; }
    AppendKlassName(out, o->klass);
    out += '@';
    AppendPtr(out, o);
}

// sized / sign-aware integer read for a parameter slot
int64_t ReadTraceIntegral(const ParamSig& ps, void* slot) {
    uint8_t w = ps.width ? ps.width : 8;
    if (w > 8) w = 8;
    uint64_t raw = 0;
    memcpy(&raw, slot, w);
    if (ps.isUnsigned) return (int64_t) raw;
    switch (w) {
        case 1: return (int64_t) (int8_t) raw;
        case 2: return (int64_t) (int16_t) raw;
        case 4: return (int64_t) (int32_t) raw;
        default: return (int64_t) raw;
    }
}

const char* TraceTypeName(const ParamSig& ps) {
    return ps.typeName.empty() ? "?" : ps.typeName.c_str();
}

bool IsBooleanType(const Il2CppType* t) {
    return t && t->type == (unsigned) mono::kBoolean;
}

} // namespace

namespace trace {

void FormatSlot(const ParamSig& ps, void* slot, std::string& out) {
    if (!slot) { out += "null"; return; }
    constexpr size_t kStrCap = 48;
    switch (ps.pres) {
        case Pres::Number:
            switch (ps.k) {
                case Kind::F: { float f; memcpy(&f, slot, 4); AppendFloat(out, f); break; }
                case Kind::D: { double d; memcpy(&d, slot, 8); AppendFloat(out, (float) d); break; }
                default: {
                    int64_t v = ReadTraceIntegral(ps, slot);
                    if (IsBooleanType(ps.typeInfo)) AppendBool(out, v != 0);
                    else out += std::to_string(v);
                    break;
                }
            }
            break;
        case Pres::String: {
            void* p = *(void**) slot;
            if (!p) out += "null";
            else AppendQuotedUtf16(out, (Il2CppString*) p, kStrCap);
            break;
        }
        case Pres::Object: {
            void* p = *(void**) slot;
            if (!p) out += "null";
            else AppendObject(out, (Il2CppObject*) p);
            break;
        }
        case Pres::Ref:
            out += "ref<";
            out += TraceTypeName(ps);
            out += '>';
            break;
        case Pres::MathV2: { V2 v; memcpy(&v, slot, sizeof(V2)); out += "V2("; AppendFloat(out, v.x); out += ", "; AppendFloat(out, v.y); out += ')'; break; }
        case Pres::MathV3: { V3 v; memcpy(&v, slot, sizeof(V3)); out += "V3("; AppendFloat(out, v.x); out += ", "; AppendFloat(out, v.y); out += ", "; AppendFloat(out, v.z); out += ')'; break; }
        case Pres::MathV4: {
            V4 v; memcpy(&v, slot, sizeof(V4));
            out += TraceTypeName(ps); out += '(';
            AppendFloat(out, v.x); out += ", "; AppendFloat(out, v.y);
            out += ", "; AppendFloat(out, v.z); out += ", "; AppendFloat(out, v.w);
            out += ')';
            break;
        }
        case Pres::Struct:
            out += TraceTypeName(ps);
            out += "{..}";
            break;
    }
}

void FormatRetSlot(const SigInfo& sig, void* ret, std::string& out) {
    if (!ret || sig.ret == Kind::Void) { out += "void"; return; }
    switch (sig.ret) {
        case Kind::I: {
            int64_t v = 0;
            memcpy(&v, ret, sig.retWidth ? sig.retWidth : 8);
            if (sig.retPres == Pres::String) {
                if (!v) out += "null";
                else AppendQuotedUtf16(out, (Il2CppString*) (intptr_t) v, 48);
            } else if (IsBooleanType(sig.retTypeInfo)) {
                AppendBool(out, v != 0);
            } else {
                out += std::to_string(v);
            }
            break;
        }
        case Kind::F: { float f; memcpy(&f, ret, 4); AppendFloat(out, f); break; }
        case Kind::D: { double d; memcpy(&d, ret, 8); AppendFloat(out, (float) d); break; }
        case Kind::V2: { V2 v; memcpy(&v, ret, sizeof(V2)); out += "V2("; AppendFloat(out, v.x); out += ", "; AppendFloat(out, v.y); out += ')'; break; }
        case Kind::V3: { V3 v; memcpy(&v, ret, sizeof(V3)); out += "V3("; AppendFloat(out, v.x); out += ", "; AppendFloat(out, v.y); out += ", "; AppendFloat(out, v.z); out += ')'; break; }
        case Kind::V4: {
            V4 v; memcpy(&v, ret, sizeof(V4));
            out += sig.retTypeName; out += '(';
            AppendFloat(out, v.x); out += ", "; AppendFloat(out, v.y);
            out += ", "; AppendFloat(out, v.z); out += ", "; AppendFloat(out, v.w);
            out += ')';
            break;
        }
        case Kind::Struct: out += sig.retTypeName; out += "{..}"; break;
        default: out += "?"; break;
    }
}

} // namespace trace
// ---------------------------------------------------------------------------
// The closure bind function: entered with the exact callee ABI.
// ---------------------------------------------------------------------------

// Defined in engine.cpp (main-thread dispatcher tick); forward-declared here
// so the support layer does not depend on engine headers.
void RunDispatchTick();

namespace {

// instance-filter check: false -> this call belongs to another instance of
// the same (borrowed) class and must be forwarded untouched.
bool InstanceMatches(HookData* hd, void** avalue) {
    if (!hd->instanceFilter || !hd->sig.hasThis) return true;
    void* self = avalue[0] ? *(void**) avalue[0] : nullptr;
    return self == hd->instanceFilter;
}

constexpr size_t kTraceLineCap = 500;

// trace-mode path: render args, forward to the original (timed), render the
// real return value. No Lua state involved - tracing keeps working even
// while the Lua world is being torn down.
void TraceAndForward(HookData* hd, void* ret, void** avalue) {
    const SigInfo& sig = hd->sig;
    const size_t argBase = sig.hasThis ? 1 : 0;

    std::string line;
    line.reserve(160);
    line += "[trace] ";
    // pretty signature without its parameter list: "RetType Class::Method"
    size_t cut = sig.pretty.find('(');
    line += cut == std::string::npos ? sig.pretty : sig.pretty.substr(0, cut);
    line += '(';
    if (hd->traceArgs) {
        bool overflowed = false;
        for (size_t i = 0; i < sig.params.size(); ++i) {
            if (line.size() > kTraceLineCap - 32) { overflowed = true; break; }
            if (i) line += ", ";
            trace::FormatSlot(sig.params[i], avalue[argBase + i], line);
        }
        if (overflowed) line += ", ...";
    } else {
        line += "...";   // args disabled
    }
    line += ')';

    // forward (timed)
    auto t0 = std::chrono::steady_clock::now();
    ffi_call(&hd->cif, FFI_FN(hd->orig), ret, avalue);
    auto t1 = std::chrono::steady_clock::now();
    ++hd->callCount;

    if (hd->traceRet) {
        line += " -> ";
        trace::FormatRetSlot(sig, ret, line);
    }
    if (hd->traceTiming) {
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        char tb[40];
        snprintf(tb, sizeof(tb), " (%.3f ms)", ms);
        line += tb;
    }
    if (line.size() > kTraceLineCap) line.resize(kTraceLineCap);
    LOGI("%s [#%llu]", line.c_str(),
         (unsigned long long) hd->callCount);

    if (hd->traceLimit && hd->callCount >= hd->traceLimit) {
        hd->active.store(false, std::memory_order_release);
        HookDisableGloss(hd);
        LOGI("[trace] %s stopped after %llu call(s) (limit reached)",
             sig.pretty.c_str(), (unsigned long long) hd->callCount);
    }
}

} // namespace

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

        // Another instance of the same borrowed class: not our call.
        if (!InstanceMatches(hd, avalue)) {
            ffi_call(&hd->cif, FFI_FN(hd->orig), ret, avalue);
            return;
        }

        if (hd->traceMode) {
            TraceAndForward(hd, ret, avalue);
            return;
        }

        if (hd->dispatchMode) {
            // main-thread dispatcher tick (frame driver). The borrowed
            // class's own method must NOT run for the driver instance.
            RunDispatchTick();
            if (hd->retType->size) memset(ret, 0, hd->retType->size);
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
