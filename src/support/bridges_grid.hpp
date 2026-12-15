// ---------------------------------------------------------------------------
// Bridge grid templates (included by bridges_<ret>.cpp TUs and bridges_core).
// Keep this header free of Lua/sol2 code: bridge TUs are compiled with
// -Oz/-fno-exceptions and the bridge body must stay tiny.
// ---------------------------------------------------------------------------
#pragma once

#include "bridges.hpp"
#include <cstring>
#include <type_traits>

namespace ule {

// ---------------------------------------------------------------------------
// Variant <-> typed conversion
// ---------------------------------------------------------------------------
template <typename T>
inline T VariantTo(const Variant& v, T*) {
    if constexpr (std::is_same_v<T, float>) return v.f;
    else if constexpr (std::is_same_v<T, double>) return v.d;
    else if constexpr (std::is_same_v<T, V2>) return v.v2;
    else if constexpr (std::is_same_v<T, V3>) return v.v3;
    else if constexpr (std::is_same_v<T, V4>) return v.v4;
    else return (T) v.i;
}

template <typename... Args, size_t... Is>
inline void CallOrigVoid(void* fn, Variant* v, std::index_sequence<Is...>) {
    ((void (*)(Args...)) fn)(VariantTo(v[Is], (Args*) nullptr)...);
}

template <typename Ret, typename... Args, size_t... Is>
inline Ret CallOrigRet(void* fn, Variant* v, std::index_sequence<Is...>) {
    return ((Ret (*)(Args...)) fn)(VariantTo(v[Is], (Args*) nullptr)...);
}

// ---------------------------------------------------------------------------
// The typed bridge. Argument layout matches the il2cpp ABI exactly:
//   instance: (this, params..., [MethodInfo*])   static: (params..., [MethodInfo*])
// HookData* arrives in the platform scratch register (x16 / ip) from the
// micro-stub and is captured before anything else can clobber it.
// ---------------------------------------------------------------------------
template <typename Ret, typename... Args>
Ret UleBridge(Args... args) {
    HookData* hd;
#if defined(__aarch64__)
    asm volatile("mov %0, x16" : "=r"(hd));
#elif defined(__arm__)
    asm volatile("mov %0, ip" : "=r"(hd));
#else
#   error unsupported arch
#endif
    if (hd == nullptr) {  // stray entry without a stub: forward safely
        if constexpr (std::is_void_v<Ret>) return; else return Ret{};
    }

    // Fast path: soft-unhooked or the Lua world is being reloaded.
    if (!hd->active) {
        if constexpr (std::is_void_v<Ret>)
            ((void (*)(Args...)) hd->orig)(args...);
        else
            return ((Ret (*)(Args...)) hd->orig)(args...);
    }

    constexpr size_t N = sizeof...(Args);
    Variant* v = N ? BridgeArgBuffer() : nullptr;
    if constexpr (N > 0) {
        const Variant tmp[N] = { Variant(args)... };
        memcpy(v, tmp, sizeof(tmp));
    }

    // Runs the Lua callback (engine's recursive Lua mutex; nested hooks on the
    // same thread are re-entrant). Never throws.
    HookOutcome out = RunHookCallback(hd, v, N);

    if (out.skipOriginal) {
        if constexpr (std::is_void_v<Ret>) return;
        else return VariantTo(out.overrideReturn ? out.ret : Variant{}, (Ret*) nullptr);
    }

    if constexpr (std::is_void_v<Ret>) {
        if constexpr (N > 0)
            CallOrigVoid<Args...>(hd->orig, v, std::index_sequence_for<Args...>{});
        else
            ((void (*)()) hd->orig)();
        return;
    } else {
        Ret r = N ? CallOrigRet<Ret, Args...>(hd->orig, v, std::index_sequence_for<Args...>{})
                  : ((Ret (*)()) hd->orig)();
        if (out.overrideReturn) r = VariantTo(out.ret, (Ret*) nullptr);
        return r;
    }
}

// ---------------------------------------------------------------------------
// Grid registration
// ---------------------------------------------------------------------------
template <typename Ret, typename... Args>
void PutBridge(bool hasThis, bool hidden) {
    Kind kinds[10];
    size_t n = 0;
    ((kinds[n++] = KindOfT<Args>::value), ...);
    BridgeEntry e;
    e.bridge = (void*) &UleBridge<Ret, Args...>;
    BridgeRegistry()[MakeKey(KindOfT<Ret>::value, kinds, n, hasThis, hidden)] = e;
}

template <typename Ret, bool This, bool Hidden, typename... Params>
void RegisterCombo() {
    if constexpr (This && Hidden)       PutBridge<Ret, int64_t, Params..., int64_t>(true, true);
    else if constexpr (This)            PutBridge<Ret, int64_t, Params...>(true, false);
    else if constexpr (Hidden)          PutBridge<Ret, Params..., int64_t>(false, true);
    else                                PutBridge<Ret, Params...>(false, false);
}

// Signature grid (declared params, excluding this/hidden):
//   0..3 params : any of {I, F, D, V2, V3, V4}
//   4 params    : {I,F,D}^4 plus sequences with exactly one struct arg
//   5 params    : {I,F,D}^5
// (~900 sequences x 7 return kinds x 4 this/hidden = ~25k bridges)
template <typename Ret, typename... Prefix>
struct BridgeBuilder {
    static void Build() {
        RegisterCombo<Ret, false, false, Prefix...>();
        RegisterCombo<Ret, true, false, Prefix...>();
        RegisterCombo<Ret, false, true, Prefix...>();
        RegisterCombo<Ret, true, true, Prefix...>();
        constexpr size_t n = sizeof...(Prefix);
        constexpr size_t structCount =
            ((std::is_same_v<V2, Prefix> || std::is_same_v<V3, Prefix> ||
              std::is_same_v<V4, Prefix> ? 1 : 0) + ... + 0);
        if constexpr (n < 3) {
            BridgeBuilder<Ret, Prefix..., int64_t>::Build();
            BridgeBuilder<Ret, Prefix..., float>::Build();
            BridgeBuilder<Ret, Prefix..., double>::Build();
            BridgeBuilder<Ret, Prefix..., V2>::Build();
            BridgeBuilder<Ret, Prefix..., V3>::Build();
            BridgeBuilder<Ret, Prefix..., V4>::Build();
        } else if constexpr (n == 3) {
            if constexpr (structCount == 0) {
                // exactly one struct as the 4th argument
                BridgeBuilder<Ret, Prefix..., V2>::Build();
                BridgeBuilder<Ret, Prefix..., V3>::Build();
                BridgeBuilder<Ret, Prefix..., V4>::Build();
            }
            if constexpr (structCount <= 1) {
                BridgeBuilder<Ret, Prefix..., int64_t>::Build();
                BridgeBuilder<Ret, Prefix..., float>::Build();
                BridgeBuilder<Ret, Prefix..., double>::Build();
            }
        } else if constexpr (n == 4) {
            if constexpr (structCount == 0) {
                BridgeBuilder<Ret, Prefix..., int64_t>::Build();
                BridgeBuilder<Ret, Prefix..., float>::Build();
                BridgeBuilder<Ret, Prefix..., double>::Build();
            }
        }
        // n == 5: grid ends
    }
};

} // namespace ule
