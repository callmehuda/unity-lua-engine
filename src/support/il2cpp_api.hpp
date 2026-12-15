// ---------------------------------------------------------------------------
// Minimal il2cpp C-API surface used directly by UnityLua, resolved with dlsym
// from the game's libil2cpp.so at runtime. Struct layouts come from BNM's
// headers (same il2cpp struct definitions).
// ---------------------------------------------------------------------------
#pragma once

#include <cstdint>
#include <string>
#include "types.hpp"

// BNM provides the il2cpp struct definitions (Il2CppObject, Il2CppClass, ...)
// through the patched GlobalSettings + Il2CppHeaders chain.
#include "BNM/UserSettings/GlobalSettings.hpp"
#include "BNM/Il2CppHeaders.hpp"

namespace ule::il2cpp {

#define ULE_IL2CPP_TYPES                               \
    using Il2CppObject     = BNM::IL2CPP::Il2CppObject;    \
    using Il2CppClass      = BNM::IL2CPP::Il2CppClass;     \
    using Il2CppType       = BNM::IL2CPP::Il2CppType;      \
    using MethodInfo       = BNM::IL2CPP::MethodInfo;      \
    using FieldInfo        = BNM::IL2CPP::FieldInfo;       \
    using Il2CppDomain     = BNM::IL2CPP::Il2CppDomain;    \
    using Il2CppException  = BNM::IL2CPP::Il2CppException; \
    using Il2CppString     = BNM::IL2CPP::Il2CppString;    \
    using Il2CppThread     = BNM::IL2CPP::Il2CppThread;    \
    using Il2CppArray      = BNM::IL2CPP::Il2CppArray;     \
    using Il2CppArraySize  = BNM::IL2CPP::Il2CppArraySize; \
    using Il2CppImage      = BNM::IL2CPP::Il2CppImage;     \
    using Il2CppAssembly   = BNM::IL2CPP::Il2CppAssembly;

ULE_IL2CPP_TYPES
#undef ULE_IL2CPP_TYPES

// Function-pointer table. Populated once by Init().
struct Api {
    // runtime / threading
    Il2CppDomain* (*domain_get)();
    Il2CppThread* (*thread_current)();
    Il2CppThread* (*thread_attach)(Il2CppDomain*);
    // objects & GC handles
    // GC handle width: Unity 6 (6000.x) made Il2CppGCHandle pointer-sized
    // (typedef uintptr_t) - il2cpp_gchandle_new returns a full 64-bit value on
    // arm64-v8a. Declaring these uint32_t truncated the upper half, so every
    // gchandle_get_target / gchandle_free call after the first LuaObject copy
    // crashed inside libil2cpp. uintptr_t keeps the full value on 64-bit and
    // stays bit-compatible with the 32-bit handles of older Unity versions
    // and armeabi-v7a.
    Il2CppObject* (*object_new)(Il2CppClass*);
    uintptr_t     (*gchandle_new)(Il2CppObject*, int32_t pinned);
    Il2CppObject* (*gchandle_get_target)(uintptr_t);
    void          (*gchandle_free)(uintptr_t);
    // strings
    Il2CppString* (*string_new)(const char*);
    // types / classes
    Il2CppClass*  (*class_from_il2cpp_type)(const Il2CppType*);
    Il2CppObject* (*type_get_object)(const Il2CppType*);
    int32_t       (*class_value_size)(Il2CppClass*, uint32_t* align);
    bool          (*class_is_valuetype)(Il2CppClass*);
    bool          (*class_is_enum)(Il2CppClass*);
    // methods
    const char*   (*method_get_param_name)(const MethodInfo*, uint32_t);
    // reflection invoke
    Il2CppObject* (*runtime_invoke)(const MethodInfo*, void*, void**, Il2CppException**);
    Il2CppObject* (*value_box)(Il2CppClass*, void*);
    void*         (*object_unbox)(Il2CppObject*);
    // static fields
    void          (*field_static_get_value)(const FieldInfo*, void*);
    void          (*field_static_set_value)(const FieldInfo*, void*);
    // ---- introspection / arrays (optional; resolved with ULE_SYM_OPT) ----
    // arrays of a single element class (int[], string[], SomeClass[] ...)
    Il2CppArray*  (*array_new)(Il2CppClass* elementClass, size_t length);
    // GC write barrier for object array element stores; may be null on
    // builds that do not export it (callers fall back to a plain store)
    void          (*array_setref)(Il2CppArray*, size_t index, void* value);
};

extern Api api;
extern void* libraryHandle;   // dlopen handle of libil2cpp.so (NOLOAD ref)

// Resolve the API from `handle` (a libil2cpp dlopen handle, may be null to
// search the default soname). Returns false when a critical symbol is missing.
bool Init(void* handle);

// Wait (polling, no main-thread blocking) until libil2cpp.so is mapped into
// the process; returns the handle or nullptr on timeout (0 = forever).
void* WaitForLibrary(const char* soname, uint32_t timeoutMs);

// UTF-16 (il2cpp) <-> UTF-8 string conversion.
std::string ToUtf8(const Il2CppString* s);
Il2CppString* NewString(const std::string& utf8);

// Load base of libil2cpp.so in this process (for RVA <-> address math).
// Resolved lazily via dladdr on a known symbol; 0 until Init() ran.
uintptr_t ModuleBase();
// Turn an RVA (as printed by dumpers) back into a live address.
uintptr_t AddressFromRva(uintptr_t rva);

// True when the current thread is attached to the il2cpp runtime.
bool IsThreadAttached();
void AttachThread();   // idempotent
void DetachThread();

// Class helpers (struct field access, layout-verified for UNITY_VER targets).
inline const char* ClassName(const Il2CppClass* k) { return k ? k->name : "null"; }
inline const char* ClassNamespace(const Il2CppClass* k) { return k ? k->namespaze : ""; }

} // namespace ule::il2cpp
