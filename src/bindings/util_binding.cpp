// ---------------------------------------------------------------------------
// Script utility modules:
//
//   fs  - filesystem sugar over the scripts directory & friends:
//         fs.list(path) fs.mkdir(path) fs.exists(path) fs.is_dir(path)
//         fs.read(path) fs.write(path, s) fs.append(path, s) fs.remove(path)
//
//   memory - GlossHook's memory utilities exposed to Lua:
//         memory.base(soname)                -> load bias / 0
//         memory.symbol(soname, name)        -> address or nil
//         memory.section(soname, name)       -> address or nil
//         memory.valid(addr)                 -> readable?
//         memory.read_u8/u16/u32/u64(addr)   -> integer or nil
//         memory.read_bytes(addr, n)         -> string or nil
//         memory.write_u8/u16/u32/u64(addr, v) / write_bytes(addr, s) -> bool
//         memory.fill(addr, v, n)            -> bool
//
// All accesses are checked against /proc/self/maps first (a stale handle can
// never SIGSEGV the engine); writes toggle page protection through
// GlossHook's SetMemoryPermission and restore it afterwards.
// ---------------------------------------------------------------------------
#include "bindings.hpp"

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstring>
#include <dirent.h>
#include <fstream>
#include <sstream>

#include <Gloss.h>

#include "unity_core.hpp"
#include "json_core.hpp"
#include "support/log.hpp"

namespace ule::bindings {

// ---------------------------------------------------------------------------
// fs
// ---------------------------------------------------------------------------

namespace {

bool FsMkdirP(const std::string& path) {
    if (path.empty()) return false;
    std::string cur;
    size_t pos = 0;
    while ((pos = path.find('/', pos + 1)) != std::string::npos) {
        cur = path.substr(0, pos);
        if (cur.empty()) continue;
        mkdir(cur.c_str(), 0770);
    }
    mkdir(path.c_str(), 0770);
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

} // namespace

static void OpenFs(sol::state& lua) {
    sol::table fs = lua.create_table("fs");

    fs.set_function("exists", [](const char* path) {
        struct stat st{};
        return stat(path, &st) == 0;
    });
    fs.set_function("is_dir", [](const char* path) {
        struct stat st{};
        return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
    });
    fs.set_function("mkdir", [](const char* path) { return FsMkdirP(path); });

    fs.set_function("list", [](sol::this_state ts, const char* path) -> sol::object {
        sol::state_view lua2(ts);
        DIR* d = opendir(path);
        if (!d) return sol::lua_nil;
        sol::table t = lua2.create_table();
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            if (e->d_name[0] == '.') continue;
            std::string full = std::string(path) + "/" + e->d_name;
            struct stat st{};
            if (stat(full.c_str(), &st) != 0) continue;
            sol::table row = lua2.create_table();
            row["name"] = e->d_name;
            row["dir"] = S_ISDIR(st.st_mode) != 0;
            row["size"] = (lua_Integer) st.st_size;
            t.add(row);
        }
        closedir(d);
        return t;
    });

    fs.set_function("read", [](const char* path) -> sol::object {
        std::ifstream f(path, std::ios::binary);
        if (!f) return sol::lua_nil;   // missing or unreadable
        std::ostringstream ss;
        ss << f.rdbuf();
        return sol::make_object(EngineLua(), ss.str());
    });
    fs.set_function("write", [](const char* path, std::string_view content) {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(content.data(), (std::streamsize) content.size());
        return (bool) f;
    });
    fs.set_function("append", [](const char* path, std::string_view content) {
        std::ofstream f(path, std::ios::binary | std::ios::app);
        if (!f) return false;
        f.write(content.data(), (std::streamsize) content.size());
        return (bool) f;
    });
    fs.set_function("remove", [](const char* path) {
        struct stat st{};
        if (stat(path, &st) != 0) return false;
        if (S_ISDIR(st.st_mode)) return rmdir(path) == 0;
        return unlink(path) == 0;
    });
}

// ---------------------------------------------------------------------------
// memory
// ---------------------------------------------------------------------------

namespace {

bool AddrReadable(uintptr_t addr, size_t len) {
    // every page of [addr, addr+len) must sit inside a readable mapping
    if (len == 0) len = 1;
    uintptr_t first = addr & ~(uintptr_t) 0xFFF;
    uintptr_t last = (addr + len - 1) & ~(uintptr_t) 0xFFF;
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return false;
    uintptr_t need = first;
    bool ok = false;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        uintptr_t lo = strtoull(line, nullptr, 16);
        char* dash = strchr(line, '-');
        if (!dash) continue;
        uintptr_t hi = strtoull(dash + 1, nullptr, 16);
        // permission field: first token after the range
        char* p = strchr(line, ' ');
        if (!p) continue;
        ++p;
        if (lo <= need && hi > need && p[0] == 'r') {
            if (hi > last) { ok = true; break; }
            need = hi;   // covered up to hi; keep scanning for the rest
        }
    }
    fclose(f);
    return ok;
}

bool WriteWithPermission(uintptr_t addr, const void* data, size_t size) {
    if (!AddrReadable(addr, size)) return false;
    // save + relax + write + restore
    p_flag old{};
    if (!GetMemoryPermission(addr, &old, getpid(), nullptr)) return false;
    p_flag rw = old;
    rw.bWrite = true;
    if (!SetMemoryPermission(addr, size, &rw)) return false;
    memcpy((void*) addr, data, size);
    SetMemoryPermission(addr, size, &old);
    return true;
}

} // namespace

static void OpenMemory(sol::state& lua) {
    sol::table mem = lua.create_table("memory");

    mem.set_function("base", [](const char* soname) -> sol::object {
        uintptr_t bias = GlossGetLibBias(soname);
        return bias ? sol::make_object(EngineLua(), (lua_Integer) bias)
                     : sol::lua_nil;
    });
    mem.set_function("symbol", [](const char* soname, const char* name) -> sol::object {
        GHandle h = GlossOpen(soname);
        if (!h) return sol::lua_nil;
        size_t sz = 0;
        uintptr_t a = GlossSymbol(h, name, &sz);
        GlossClose(h, false);
        return a ? sol::make_object(EngineLua(), (lua_Integer) a) : sol::lua_nil;
    });
    mem.set_function("section", [](const char* soname, const char* name) -> sol::object {
        size_t sz = 0;
        uintptr_t a = GlossGetLibSection(soname, name, &sz);
        return a ? sol::make_object(EngineLua(), (lua_Integer) a) : sol::lua_nil;
    });

    mem.set_function("valid", [](lua_Integer addr) {
        return AddrReadable((uintptr_t) addr, 1);
    });

#define ULE_MEM_READ(bits)                                                   \
    mem.set_function("read_u" #bits, [](lua_Integer addr) -> sol::object {    \
        if (!AddrReadable((uintptr_t) addr, bits / 8)) return sol::lua_nil;   \
        uint##bits##_t v;                                                    \
        memcpy(&v, (const void*) (uintptr_t) addr, sizeof(v));                 \
        return sol::make_object(EngineLua(), (lua_Integer) v);                \
    })
    ULE_MEM_READ(8);
    ULE_MEM_READ(16);
    ULE_MEM_READ(32);
    ULE_MEM_READ(64);
#undef ULE_MEM_READ

    mem.set_function("read_bytes", [](lua_Integer addr, lua_Integer n) -> sol::object {
        if (n <= 0 || n > 4096) return sol::lua_nil;
        if (!AddrReadable((uintptr_t) addr, (size_t) n)) return sol::lua_nil;
        std::string s((size_t) n, '\0');
        memcpy(s.data(), (const void*) (uintptr_t) addr, (size_t) n);
        return sol::make_object(EngineLua(), std::move(s));
    });

#define ULE_MEM_WRITE(bits)                                                  \
    mem.set_function("write_u" #bits, [](lua_Integer addr, lua_Integer v) {   \
        uint##bits##_t x = (uint##bits##_t) v;                                \
        return WriteWithPermission((uintptr_t) addr, &x, sizeof(x));           \
    })
    ULE_MEM_WRITE(8);
    ULE_MEM_WRITE(16);
    ULE_MEM_WRITE(32);
    ULE_MEM_WRITE(64);
#undef ULE_MEM_WRITE

    mem.set_function("write_bytes", [](lua_Integer addr, std::string_view bytes) {
        if (bytes.empty()) return false;
        return WriteWithPermission((uintptr_t) addr, bytes.data(), bytes.size());
    });
    mem.set_function("fill", [](lua_Integer addr, lua_Integer value, lua_Integer n) {
        if (n <= 0 || n > 65536) return false;
        if (!AddrReadable((uintptr_t) addr, (size_t) n)) return false;
        p_flag old{};
        if (!GetMemoryPermission((uintptr_t) addr, &old, getpid(), nullptr))
            return false;
        p_flag rw = old;
        rw.bWrite = true;
        if (!SetMemoryPermission((uintptr_t) addr, (size_t) n, &rw)) return false;
        memset((void*) (uintptr_t) addr, (int) (value & 0xFF), (size_t) n);
        SetMemoryPermission((uintptr_t) addr, (size_t) n, &old);
        return true;
    });
}

// ---------------------------------------------------------------------------
// Entry
// ---------------------------------------------------------------------------

void OpenUtilModules(sol::state& lua) {
    ule::json::Open(lua);   // json
    OpenFs(lua);            // fs
    OpenMemory(lua);        // memory
}

} // namespace ule::bindings
