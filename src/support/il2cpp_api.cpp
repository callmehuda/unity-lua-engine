#include "il2cpp_api.hpp"

#include <dlfcn.h>
#include <unistd.h>
#include <cstring>

#include "log.hpp"

namespace ule::il2cpp {

Api api{};
void* libraryHandle = nullptr;

#define ULE_SYM(field, name)                                                    \
    do {                                                                        \
        *(void**) (&api.field) = dlsym(handle, name);                           \
        if (!api.field) {                                                       \
            LOGE("[il2cpp] critical symbol missing: %s", name);                 \
            ok = false;                                                         \
        }                                                                       \
    } while (0)

#define ULE_SYM_OPT(field, name)                                                \
    do {                                                                        \
        *(void**) (&api.field) = dlsym(handle, name);                           \
        if (!api.field) LOGW("[il2cpp] optional symbol missing: %s", name);     \
    } while (0)

bool Init(void* handle) {
    if (handle == nullptr) {
        handle = dlopen("libil2cpp.so", RTLD_LAZY | RTLD_NOLOAD);
        if (handle == nullptr) return false;
    }
    libraryHandle = handle;

    bool ok = true;
    ULE_SYM(domain_get, "il2cpp_domain_get");
    ULE_SYM(thread_current, "il2cpp_thread_current");
    ULE_SYM(thread_attach, "il2cpp_thread_attach");
    ULE_SYM(object_new, "il2cpp_object_new");
    ULE_SYM(gchandle_new, "il2cpp_gchandle_new");
    ULE_SYM(gchandle_get_target, "il2cpp_gchandle_get_target");
    ULE_SYM(gchandle_free, "il2cpp_gchandle_free");
    ULE_SYM(string_new, "il2cpp_string_new");
    ULE_SYM(class_from_il2cpp_type, "il2cpp_class_from_il2cpp_type");
    ULE_SYM(class_value_size, "il2cpp_class_value_size");
    ULE_SYM(class_is_valuetype, "il2cpp_class_is_valuetype");
    ULE_SYM(class_is_enum, "il2cpp_class_is_enum");
    ULE_SYM(runtime_invoke, "il2cpp_runtime_invoke");
    ULE_SYM(value_box, "il2cpp_value_box");
    ULE_SYM(object_unbox, "il2cpp_object_unbox");
    ULE_SYM(field_static_get_value, "il2cpp_field_static_get_value");
    ULE_SYM(field_static_set_value, "il2cpp_field_static_set_value");
    ULE_SYM_OPT(type_get_object, "il2cpp_type_get_object");
    ULE_SYM_OPT(method_get_param_name, "il2cpp_method_get_param_name");
    // introspection / arrays (optional; the introspection module degrades
    // gracefully when these are stripped)
    ULE_SYM_OPT(array_new, "il2cpp_array_new");
    ULE_SYM_OPT(array_setref, "il2cpp_array_setref");
    return ok;
}

#undef ULE_SYM
#undef ULE_SYM_OPT

// ---------------------------------------------------------------------------
// Module base (RVA math)
// ---------------------------------------------------------------------------

uintptr_t ModuleBase() {
    static uintptr_t base = []() -> uintptr_t {
        // dladdr on any il2cpp symbol gives the mapping base of libil2cpp.so.
        if (api.domain_get) {
            Dl_info info{};
            if (dladdr((void*) api.domain_get, &info) && info.dli_fbase)
                return (uintptr_t) info.dli_fbase;
        }
        // last resort: parse the first executable mapping of libil2cpp.so
        FILE* f = fopen("/proc/self/maps", "r");
        if (!f) return 0;
        char line[512];
        uintptr_t found = 0;
        while (fgets(line, sizeof(line), f)) {
            if (strstr(line, "libil2cpp.so") && strchr(line, 'r')) {
                found = strtoull(line, nullptr, 16);
                break;
            }
        }
        fclose(f);
        return found;
    }();
    return base;
}

uintptr_t AddressFromRva(uintptr_t rva) {
    uintptr_t base = ModuleBase();
    return base ? base + rva : 0;
}

void* WaitForLibrary(const char* soname, uint32_t timeoutMs) {
    const uint64_t start = 0;  // clock via usleep iterations
    uint64_t waited = 0;
    for (;;) {
        void* h = dlopen(soname, RTLD_LAZY | RTLD_NOLOAD);
        if (h) return h;
        if (timeoutMs && waited >= (uint64_t) timeoutMs) return nullptr;
        usleep(50 * 1000);
        waited += 50;
        (void) start;
    }
}

// ---------------------------------------------------------------------------
// Strings
// ---------------------------------------------------------------------------

// Il2CppChar is UTF-16 code unit (uint16_t). Handle surrogate pairs.
std::string ToUtf8(const Il2CppString* s) {
    if (s == nullptr || s->length <= 0) return {};
    std::string out;
    out.reserve((size_t) s->length);
    const uint16_t* p = reinterpret_cast<const uint16_t*>(s->chars);
    for (int i = 0; i < s->length; ++i) {
        uint32_t cp = p[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < s->length) {
            uint32_t lo = p[i + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                ++i;
            }
        }
        if (cp < 0x80) {
            out.push_back((char) cp);
        } else if (cp < 0x800) {
            out.push_back((char) (0xC0 | (cp >> 6)));
            out.push_back((char) (0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back((char) (0xE0 | (cp >> 12)));
            out.push_back((char) (0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char) (0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char) (0xF0 | (cp >> 18)));
            out.push_back((char) (0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char) (0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char) (0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

Il2CppString* NewString(const std::string& utf8) {
    return api.string_new(utf8.c_str());
}

// ---------------------------------------------------------------------------
// Threading
// ---------------------------------------------------------------------------

bool IsThreadAttached() {
    return api.thread_current != nullptr && api.thread_current() != nullptr;
}

void AttachThread() {
    if (IsThreadAttached()) return;
    Il2CppDomain* d = api.domain_get();
    if (d && api.thread_attach) api.thread_attach(d);
}

void DetachThread() {
    // Intentionally not detaching: the engine keeps a long-lived watcher
    // thread attached; game threads are managed by il2cpp itself.
}

} // namespace ule::il2cpp
