// ---------------------------------------------------------------------------
// Reflection call core: signature caching, method lookup and invocation
// through il2cpp_runtime_invoke (supports any signature, including generic
// instantiations and out/ref parameters).
//
// Hot-path notes: argument staging uses stack buffers for up to 8 parameters
// (no per-call heap allocation for the common case).
// ---------------------------------------------------------------------------
#include "common.hpp"

#include <cstring>
#include <mutex>
#include <unordered_map>

#include "support/bnm_all.hpp"
#include "support/mono_types.hpp"

namespace ule::bindings {

// ---------------------------------------------------------------------------
// Method lookups
// ---------------------------------------------------------------------------

namespace {

const SigInfo& MethodSig(LuaMethod& lm) {
    if (!lm.sigOk) {
        lm.sig = ClassifyMethod(lm.m.GetInfo());
        lm.sigOk = true;
    }
    return lm.sig;
}

} // namespace

const SigInfo& MethodSigOf(LuaMethod& lm) { return MethodSig(lm); }

// ---------------------------------------------------------------------------
// Process-wide signature cache (Unity sugar resolves methods implicitly on
// every property access; classification must not repeat per call).
// ---------------------------------------------------------------------------

namespace {

std::mutex g_sigCacheMutex;
std::unordered_map<il2cpp::MethodInfo*, SigInfo> g_sigCache;

} // namespace

const SigInfo& CachedMethodSig(const BNM::MethodBase& m) {
    il2cpp::MethodInfo* info = m.GetInfo();
    {
        std::lock_guard<std::mutex> g(g_sigCacheMutex);
        auto it = g_sigCache.find(info);
        if (it != g_sigCache.end()) return it->second;
    }
    SigInfo sig = ClassifyMethod(info);   // may throw (bad signature)
    std::lock_guard<std::mutex> g(g_sigCacheMutex);
    // unordered_map nodes are stable: the reference stays valid
    return g_sigCache.emplace(info, std::move(sig)).first->second;
}

// find by name + param count, optionally preferring a non-string first param
BNM::MethodBase FindMethodSmart(const BNM::Class& klass, const char* name,
                                int paramCount, bool preferNonStringParam) {
    BNM::MethodBase any = klass.GetMethod(name, paramCount);
    if (!any.IsValid() || !preferNonStringParam) return any;
    for (auto& m : klass.GetMethods()) {
        il2cpp::MethodInfo* i = m.GetInfo();
        if (!i || !i->name || strcmp(i->name, name) != 0) continue;
        if ((int) i->parameters_count != paramCount) continue;
        bool firstIsString = false;
        if (paramCount > 0) {
#if UNITY_VER < 212
            const il2cpp::Il2CppType* pt = i->parameters[0].parameter_type;
#else
            const il2cpp::Il2CppType* pt = i->parameters[0];
#endif
            firstIsString = pt && pt->type == (unsigned) mono::kString;
        }
        if (!firstIsString) return m;
    }
    return any;
}

// ---------------------------------------------------------------------------
// Invocation
// ---------------------------------------------------------------------------

namespace {

constexpr size_t kInlineParams = 8;

// Pointers fed to runtime_invoke: value types -> pointer to raw data,
// reference types -> the object pointer itself. Derived from a Variant.
void* VariantSlot(const ParamSig& ps, const Variant& v) {
    switch (ps.k) {
        case Kind::F:  return (void*) &v.f;
        case Kind::D:  return (void*) &v.d;
        case Kind::V2: return (void*) &v.v2;
        case Kind::V3: return (void*) &v.v3;
        case Kind::V4: return (void*) &v.v4;
        default:       return (void*) &v.i;  // I: numbers/enums/ptrs/strings/objects/refs
    }
}

sol::object InvokeReturn(sol::state_view lua, const SigInfo& sig, Il2CppObject* ret) {
    if (sig.ret == Kind::Void || !ret) return sol::lua_nil;
    switch (sig.retPres) {
        case Pres::Number: {
            void* data = il2cpp::api.object_unbox(ret);
            if (!data) return sol::lua_nil;
            if (sig.ret == Kind::F) {
                float f; memcpy(&f, data, 4);
                return sol::make_object(lua, f);
            }
            if (sig.ret == Kind::D) {
                double d; memcpy(&d, data, 8);
                return sol::make_object(lua, d);
            }
            // sign-/zero-extend by the declared width
            ParamSig rs;
            rs.k = Kind::I;
            rs.typeInfo = sig.retTypeInfo;
            rs.width = sig.retWidth;
            rs.isUnsigned = IsUnsignedType(sig.retTypeInfo);
            return sol::make_object(lua, ReadIntegralBySig(rs, data));
        }
        case Pres::String: {
            lua_State* L = lua.lua_state();
            PushIl2CppString(L, (Il2CppString*) ret);
            sol::object o(L, -1);
            lua_pop(L, 1);   // drop the pushed original; o owns a ref
            return o;
        }
        case Pres::Object:
        case Pres::Struct:
            // runtime_invoke boxes value-type returns: wrap as-is
            return MakeObject(lua, ret);
        case Pres::MathV2: {
            void* d = il2cpp::api.object_unbox(ret); V2 v; memcpy(&v, d, sizeof(v));
            return MakeV2(lua, v);
        }
        case Pres::MathV3: {
            void* d = il2cpp::api.object_unbox(ret); V3 v; memcpy(&v, d, sizeof(v));
            return MakeV3(lua, v);
        }
        case Pres::MathV4: {
            void* d = il2cpp::api.object_unbox(ret); V4 v; memcpy(&v, d, sizeof(v));
            return MakeV4(lua, v, sig.retTypeName);
        }
        default:
            return sol::lua_nil;
    }
}

} // namespace

sol::object InvokeMethod(sol::state_view lua, const BNM::MethodBase& m,
                         const SigInfo& sig, Il2CppObject* self,
                         size_t argc, const sol::object* args) {
    il2cpp::MethodInfo* info = m.GetInfo();

    if (argc < sig.params.size())
        throw std::runtime_error(
            "method expects " + std::to_string(sig.params.size()) +
            " argument(s), got " + std::to_string(argc) + ": " + sig.pretty);
    if (argc > sig.params.size())
        throw std::runtime_error("too many arguments for " + sig.pretty);

    const size_t n = sig.params.size();

    // Argument staging (stack buffers for <= 8 params).
    Variant tmpInline[kInlineParams];
    std::vector<Variant> tmpHeap;
    Variant* tmp = tmpInline;
    if (n > kInlineParams) {
        tmpHeap.resize(n);
        tmp = tmpHeap.data();
    }

    // runtime_invoke params[] (see VariantSlot for the semantics)
    void* paInline[kInlineParams];
    std::vector<void*> paHeap;
    void** pa = paInline;
    if (n > kInlineParams) {
        paHeap.resize(n);
        pa = paHeap.data();
    }

    for (size_t i = 0; i < n; ++i) {
        const ParamSig& ps = sig.params[i];
        std::string err;
        if (!ToVariant(lua, args[i], ps, tmp[i], err))
            throw std::runtime_error("argument " + std::to_string(i + 1) + ": " + err);
        if (ps.k == Kind::Struct) {
            // ToVariant stored the boxed object pointer in v.i;
            // runtime_invoke wants a pointer to the raw value data.
            Il2CppObject* boxed = (Il2CppObject*) tmp[i].i;
            if (!boxed || boxed->klass != ps.structKlass)
                throw std::runtime_error(
                    "argument " + std::to_string(i + 1) +
                    ": expected a boxed " + ps.typeName);
            pa[i] = il2cpp::api.object_unbox(boxed);
        } else {
            pa[i] = VariantSlot(ps, tmp[i]);
        }
    }

    il2cpp::Il2CppException* exc = nullptr;
    Il2CppObject* ret = il2cpp::api.runtime_invoke(
        info, self, n ? pa : nullptr, &exc);
    if (exc) {
        std::string msg = "il2cpp exception";
        if (exc->message) msg += ": " + il2cpp::ToUtf8(exc->message);
        throw std::runtime_error(msg);
    }

    return InvokeReturn(lua, sig, ret);
}

} // namespace ule::bindings
