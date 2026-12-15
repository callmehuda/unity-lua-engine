// ---------------------------------------------------------------------------
// libffi-based dynamic bridge.
//
// Pipeline (replaces the old pre-generated template bridge grid):
//   GlossHook(target, closure_callable) where `closure_callable` is a libffi
//   closure bound to this HookData. libffi lowers the call with the exact
//   il2cpp AOT ABI for the method's real signature - arbitrary argument
//   counts, integer widths, floating point and value types/structs
//   (including HFAs such as Vector3) on both arm64-v8a and armeabi-v7a.
//
//   The closure's bind function converts the incoming argument slots into
//   Lua values (boxing value types), runs the Lua callback, writes possibly
//   modified arguments back into the slots (sized writes), and either
//   skips the original, or forwards through ffi_call() with the same cif
//   and slot array - the symmetry libffi was designed for.
// ---------------------------------------------------------------------------
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include <ffi.h>

#include "types.hpp"
#include "signature.hpp"

namespace ule {

// ---------------------------------------------------------------------------
// ffi_type machinery (implemented in ffi_types.cpp)
// ---------------------------------------------------------------------------

// ffi_type for the static math HFA kinds (V2/V3/V4), nullptr otherwise.
ffi_type* MathFfiType(Kind k);

// Synthesized (and cached) ffi_type for an il2cpp value-type class,
// nullptr when the layout cannot be expressed.
ffi_type* StructFfiTypeFor(il2cpp::Il2CppClass* klass);

// ffi_type for a classified parameter/return (nullptr when the parameter
// cannot be expressed -> the hook/call must be refused).
ffi_type* FfiTypeOfParam(const ParamSig& p);

// ---------------------------------------------------------------------------
// HookData: one entry per installed hook (survives Lua state reloads).
// ---------------------------------------------------------------------------
struct HookData {
    uint64_t id{};
    void* target{};          // hooked address (methodPointer)
    void* orig{};            // GlossHook trampoline back to the original
    void* glossHandle{};     // GHook returned by GlossHook()

    SigInfo sig;
    ParamSig retSig;         // preclassified return (hot-path: overrides)

    // libffi machinery (stable storage, built once at install time)
    ffi_cif cif{};
    ffi_type* retType{};
    std::vector<ffi_type*> argTypes{};   // full args: [this] params... [MethodInfo*]
    void* callable{};                    // closure entry (installed by GlossHook)
    ffi_closure* closure{};

    // Lua side (guarded by the engine's Lua mutex); -1 == LUA_NOREF.
    // All refs are reset whenever the Lua state is (re)built.
    int callbackRef{-1};      // registry ref in the live Lua state
    int ctxRef{-1};           // reusable ctx table ref

    // ctx.args dirty tracking (v1.3): a proxy table with __index/__newindex/
    // __len closures over an internal values table; user writes mark the
    // touched indices in the dirty table so the write-back only marshals
    // arguments the callback actually modified.
    int argsRef{-1};          // proxy table handed out as ctx.args
    int valuesRef{-1};        // real argument values (raw)
    int dirtyRef{-1};         // 1-based index -> true for modified args

    // Special modes (v1.3):
    bool traceMode{false};    // closure logs args/ret/timing itself (no Lua state)
    bool dispatchMode{false}; // closure runs the main-thread dispatcher tick
    void* instanceFilter{};   // when set: only ctx.this == filter takes the
                              // special path; every other instance forwards
                              // to the original untouched (used by the frame
                              // driver and the MonoBehaviour bridge)

    // trace options (traceMode only)
    bool traceArgs{true};
    bool traceRet{true};
    bool traceTiming{true};
    uint64_t traceLimit{0};   // 0 = unlimited

    std::atomic<bool> active{false};
    uint64_t callCount{0};

    // error throttling
    uint64_t errCount{0};
};

// Trace options for InstallTraceHook.
struct TraceOptions {
    bool logArgs{true};
    bool logRet{true};
    bool logTiming{true};
    uint64_t limit{0};        // stop tracing after N calls (0 = unlimited)
};

// Result of running a Lua hook callback.
struct HookOutcome {
    bool ran{false};         // callback executed successfully
    bool skipOriginal{false};
    bool overrideReturn{false};
    Variant ret{};           // primitives / math kinds (see Kind)
    void* retBoxed{};        // boxed Il2CppObject* for Kind::Struct returns
};

// Implemented in the Lua-facing layer (bindings/hooking.cpp); never throws.
HookOutcome RunHookCallback(HookData* hd, void** avalue);

// Builds hd->cif / argTypes / retType from hd->sig. Returns false + logs on
// unsupported signatures (ffi_prep_cif failure, oversized struct, ...).
bool BuildCif(HookData* hd);

// ---------------------------------------------------------------------------
// Slot value formatting / reading for the trace mode (no Lua involved).
// Implemented in ffi_bridge.cpp; used by FfiClosureBind's trace branch.
// ---------------------------------------------------------------------------
namespace trace {
// Append a short, human-readable rendering of one argument slot.
void FormatSlot(const ParamSig& ps, void* slot, std::string& out);
// Append a rendering of the return slot after ffi_call.
void FormatRetSlot(const SigInfo& sig, void* ret, std::string& out);
} // namespace trace

// ---------------------------------------------------------------------------
// Hook installation / removal (GlossHook + closure lifecycle)
// ---------------------------------------------------------------------------

// Creates the closure, prepares the cif and installs the GlossHook.
// Returns false + logs on failure.
bool InstallHook(HookData* hd, const std::string& what);

// Runtime (de)activation through GlossHook - the trampoline stays valid.
void HookEnableGloss(HookData* hd);
void HookDisableGloss(HookData* hd);

} // namespace ule
