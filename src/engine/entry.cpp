// ---------------------------------------------------------------------------
// Library entry points.
//
// The library is loader-agnostic: whichever way it ends up inside the game
// process (Zygisk, LGL-style injector, System.loadLibrary, LD_PRELOAD via
// wrap.sh, ...) the constructor fires, spawns the bootstrap thread and returns
// immediately - the main thread is never blocked.
//
// Bootstrap sequence (background thread):
//   1. BNM::Loading::AllowLateInitHook()  +  AddOnLoadedEvent()
//   2. wait for libil2cpp.so to be mapped  (dlopen RTLD_NOLOAD polling)
//   3. BNM::Loading::TryLoadByDlfcnHandle(handle)  -> BNM hooks il2cpp_init
//   4. BNM loads itself right after the game's il2cpp_init completes and
//      fires our event (from the il2cpp thread)
//   5. engine attaches to il2cpp, builds the Lua world, runs init.lua and
//      enters the hot-reload watch loop
// ---------------------------------------------------------------------------
#include <android/log.h>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>

#include <atomic>
#include <thread>

#include "support/bnm_all.hpp"
#include "engine/engine.hpp"
#include "support/il2cpp_api.hpp"

#define TAG "UnityLua"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

namespace ule {

static std::atomic<bool> g_il2cppReady{false};

// Called by BNM from the il2cpp thread right after il2cpp (and BNM) finished
// loading. Keep it minimal: just flip the flag; the bootstrap thread does the
// heavy lifting on its own (attached) thread.
static void OnIl2CppLoaded() {
    g_il2cppReady.store(true);
}

static void BootstrapThread() {
    pthread_setname_np(pthread_self(), "unitylua");

    LOGI("UnityLua %s (il2cpp target: %s, %s)", ULE_VERSION,
#if UNITY_VER == 231
         "2022.2-6000.x",
#elif UNITY_VER == 213
         "2021.3.x",
#elif UNITY_VER == 203
         "2019.4-2020.3",
#else
         "custom",
#endif
#if defined(__aarch64__)
         "arm64-v8a"
#elif defined(__arm__)
         "armeabi-v7a"
#else
         "unknown abi"
#endif
    );

    // Register the loaded-event BEFORE wiring BNM so the tiny window between
    // TryLoadByDlfcnHandle() and AddOnLoadedEvent() cannot swallow it.
    BNM::Loading::AllowLateInitHook();
    BNM::Loading::AddOnLoadedEvent(&OnIl2CppLoaded);

    // Wait for libil2cpp.so to appear in the process (games load it long
    // after zygote forks; we must not spin the CPU either).
    const char* soname = "libil2cpp.so";
    void* handle = nullptr;
    uint32_t waited = 0;
    while (!(handle = dlopen(soname, RTLD_LAZY | RTLD_NOLOAD))) {
        usleep(200 * 1000);
        waited += 200;
        if (waited % 10000 == 0)
            LOGI("[boot] waiting for %s ...", soname);
    }
    LOGI("[boot] %s mapped (after ~%us)", soname, waited / 1000);

    if (!BNM::Loading::TryLoadByDlfcnHandle(handle)) {
        // Most likely cause: the game's il2cpp exports are stripped/renamed.
        LOGE("[boot] BNM could not hook il2cpp via dlsym; UnityLua cannot load. "
             "(packed/renamed libil2cpp builds are not supported)");
        return;
    }

    // Wait for il2cpp_init to complete (BNM fires the event from the il2cpp
    // thread; no polling of internals needed).
    uint32_t readyWait = 0;
    while (!g_il2cppReady.load()) {
        usleep(50 * 1000);
        readyWait += 50;
        if (readyWait % 10000 == 0)
            LOGI("[boot] waiting for il2cpp_init ...");
    }
    LOGI("[boot] il2cpp ready (took ~%ums)", readyWait);

    // Resolve the il2cpp API we need and attach this thread.
    if (!il2cpp::Init(handle)) {
        LOGE("[boot] failed to resolve the il2cpp API table; aborting");
        return;
    }
    il2cpp::AttachThread();

    // Build the Lua world, run init.lua, then watch for hot reloads forever.
    Engine::Get().Start();
    Engine::Get().WatchLoop();
}

static void Bootstrap() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread t(BootstrapThread);
        t.detach();
    });
}

} // namespace ule

// ---------------------------------------------------------------------------
// Entry points
// ---------------------------------------------------------------------------
#if defined(__cplusplus)
extern "C" {
#endif

__attribute__((constructor)) static void unitylua_ctor() { ule::Bootstrap(); }

// System.loadLibrary() path
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    ule::Bootstrap();
    return JNI_VERSION_1_6;
}

// Manual entry points for injectors that prefer explicit init
__attribute__((visibility("default"))) void unitylua_init() { ule::Bootstrap(); }
__attribute__((visibility("default"))) void init() { ule::Bootstrap(); }

#if defined(__cplusplus)
}
#endif
