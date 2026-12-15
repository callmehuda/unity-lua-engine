// ---------------------------------------------------------------------------
// Bridge core: registry key, micro-stub writer, hook installation.
// The typed-bridge templates live in bridges_grid.hpp; the per-return-kind
// TUs (bridges_*.cpp) instantiate the signature grid.
// ---------------------------------------------------------------------------
#include "bridges.hpp"
#include "bridges_grid.hpp"

#include <android/log.h>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

#include <dobby.h>

#define TAG "UnityLua"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace ule {

// ---------------------------------------------------------------------------
// Key: [40] hidden | [39] this | [38..36] ret kind | [35..10] arg kinds
//      (3 bits each, up to 8) | [9..0] argc
// ---------------------------------------------------------------------------
static constexpr uint64_t PackKind(Kind k) { return (uint64_t) k & 0x7; }

uint64_t MakeKey(Kind ret, const Kind* args, size_t n, bool hasThis, bool hidden) {
    uint64_t key = 0;
    key |= PackKind(ret) << 36;
    key |= (hasThis ? 1ull : 0ull) << 39;
    key |= (hidden ? 1ull : 0ull) << 40;
    size_t argc = n > 9 ? 9 : n;
    key |= (uint64_t) argc;
    for (size_t i = 0; i < argc; ++i)
        key |= PackKind(args[i]) << (10 + i * 3);
    return key;
}

std::unordered_map<uint64_t, BridgeEntry>& BridgeRegistry() {
    static std::unordered_map<uint64_t, BridgeEntry> reg;
    return reg;
}

void* FindBridge(const SigInfo& sig, uint64_t* keyOut) {
    if (sig.params.size() > 5) return nullptr;   // grid limit: 5 declared params
    Kind kinds[10];
    size_t n = 0;
    if (sig.hasThis) kinds[n++] = Kind::I;
    for (auto& p : sig.params) kinds[n++] = p.k;
    if (sig.hiddenMethodInfo) kinds[n++] = Kind::I;

    uint64_t key = MakeKey(sig.ret, kinds, n, sig.hasThis, sig.hiddenMethodInfo);
    if (keyOut) *keyOut = key;
    auto it = BridgeRegistry().find(key);
    return it == BridgeRegistry().end() ? nullptr : it->second.bridge;
}

Variant* BridgeArgBuffer() {
    static thread_local Variant buf[kMaxBridgeArgs];
    return buf;
}

// ---------------------------------------------------------------------------
// Micro-stubs
// ---------------------------------------------------------------------------
// arm64 (28 bytes):
//   +0:  ldr x16, [pc, #12]   ; HookData*
//   +4:  ldr x17, [pc, #16]   ; bridge
//   +8:  br  x17
//   +12: .quad HookData
//   +20: .quad bridge
//
// arm32, ARM mode (16 bytes; the whole 32-bit build is compiled with -marm):
//   +0:  ldr ip, [pc, #0]     ; reads [8]  = HookData
//   +4:  ldr pc, [pc, #0]     ; reads [12] = bridge
//   +8:  .word HookData
//   +12: .word bridge
// ---------------------------------------------------------------------------
size_t WriteStub(uint8_t* out, HookData* hd) {
#if defined(__aarch64__)
    uint32_t* code = reinterpret_cast<uint32_t*>(out);
    code[0] = 0x58000000u | ((12u / 4u) << 5) | 16u;  // ldr x16, [pc, #12]
    code[1] = 0x58000000u | ((16u / 4u) << 5) | 17u;  // ldr x17, [pc, #16]
    code[2] = 0xD61F0220u;                            // br  x17
    memcpy(out + 12, &hd, sizeof(void*));
    memcpy(out + 20, &hd->bridge, sizeof(void*));
    return 28;
#elif defined(__arm__)
    uint32_t* code = reinterpret_cast<uint32_t*>(out);
    code[0] = 0xE59FC000u;  // ldr ip, [pc, #0]
    code[1] = 0xE59FF000u;  // ldr pc, [pc, #0]
    uint32_t hookWord = (uint32_t) (uintptr_t) hd;
    uint32_t bridgeWord = (uint32_t) (uintptr_t) hd->bridge;
    memcpy(out + 8, &hookWord, 4);
    memcpy(out + 12, &bridgeWord, 4);
    return 16;
#else
#   error "UnityLua supports arm64-v8a and armeabi-v7a only"
#endif
}

// ---------------------------------------------------------------------------
// Stub pages: anonymous mappings flipped RW (write) / RX (execute).
// ---------------------------------------------------------------------------
namespace {
struct StubPage {
    void* base{};
    size_t used{};
};
std::mutex g_stubMutex;
std::vector<StubPage> g_stubPages;

constexpr size_t kStubSpacing = 32;      // largest stub = 28 bytes
constexpr size_t kStubPageSize = 4096;

void PageProtect(void* page, bool executable) {
    uintptr_t start = (uintptr_t) page & ~uintptr_t(4095);
    uintptr_t end = ((uintptr_t) page + 4095 + kStubSpacing) & ~uintptr_t(4095);
    mprotect((void*) start, end - start,
             executable ? (PROT_READ | PROT_EXEC) : (PROT_READ | PROT_WRITE));
}
} // namespace

bool InstallHook(HookData* hd, const std::string& what) {
    std::lock_guard<std::mutex> g(g_stubMutex);

    StubPage* page = nullptr;
    for (auto& p : g_stubPages)
        if (p.used + kStubSpacing <= kStubPageSize) { page = &p; break; }
    if (!page) {
        void* base = mmap(nullptr, kStubPageSize, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) {
            LOGE("[hook] stub page mmap failed for %s", what.c_str());
            return false;
        }
        g_stubPages.push_back({base, 0});
        page = &g_stubPages.back();
    }

    uint8_t* stub = (uint8_t*) page->base + page->used;
    hd->stub = stub;
    size_t len = WriteStub(stub, hd);
    page->used += kStubSpacing;

    PageProtect(stub, true);
    __builtin___clear_cache((char*) stub, (char*) stub + len);

    int r = DobbyHook((dobby_dummy_func_t) hd->target,
                      (dobby_dummy_func_t) hd->stub,
                      (dobby_dummy_func_t*) &hd->orig);
    if (r != 0 || hd->orig == nullptr) {
        LOGE("[hook] DobbyHook failed (code %d) for %s", r, what.c_str());
        PageProtect(stub, false);
        hd->stub = nullptr;
        return false;
    }
    return true;
}

} // namespace ule
