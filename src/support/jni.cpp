// ---------------------------------------------------------------------------
// JNI support implementation (see support/jni.hpp).
// ---------------------------------------------------------------------------
#include "jni.hpp"

#include <dlfcn.h>

#include <mutex>

#include "log.hpp"

namespace ule::jni {

namespace {

std::mutex g_jvmMu;
JavaVM* g_jvm = nullptr;
bool g_jvmResolved = false;

typedef jint (*GetCreatedJavaVMsFn)(JavaVM**, jsize, jsize*);

JavaVM* ResolveVM() {
    // 1) the runtime gave us one via JNI_OnLoad
    if (g_jvm) return g_jvm;
    // 2) ask libart for the VMs created in this process
    void* fn = dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs");
    if (!fn) return nullptr;
    auto getVMs = (GetCreatedJavaVMsFn) fn;
    JavaVM* vms[2] = {};
    jsize n = 0;
    if (getVMs(vms, 2, &n) == JNI_OK && n > 0) {
        g_jvm = vms[0];
        LOGI("[jni] JavaVM captured via JNI_GetCreatedJavaVMs (%d VM%s)",
             (int) n, n > 1 ? "s" : "");
    }
    return g_jvm;
}

// --- app classloader bootstrap ------------------------------------------------
//
// android.app.ActivityThread is a framework (boot) class; from there:
//   currentActivityThread() -> ActivityThread
//   .getApplication()        -> android.app.Application
//   .getClassLoader()        -> the app's PathClassLoader
std::mutex g_loaderMu;
jobject g_appLoaderGlobal = nullptr;   // process-wide global ref
bool g_appLoaderFailed = false;

jobject ResolveAppClassLoader(JNIEnv* env) {
    {
        std::lock_guard<std::mutex> g(g_loaderMu);
        if (g_appLoaderGlobal) return env->NewLocalRef(g_appLoaderGlobal);
        if (g_appLoaderFailed) return nullptr;
    }

    LocalRef atClass(env, env->FindClass("android/app/ActivityThread"));
    if (!atClass.get()) {
        env->ExceptionClear();
        std::lock_guard<std::mutex> g(g_loaderMu);
        g_appLoaderFailed = true;
        LOGW("[jni] android.app.ActivityThread not found; app classes unavailable");
        return nullptr;
    }
    jclass atc = (jclass) atClass.get();
    jmethodID current =
        env->GetStaticMethodID(atc, "currentActivityThread",
                                "()Landroid/app/ActivityThread;");
    if (!current) { env->ExceptionClear(); return nullptr; }
    LocalRef thread(env, env->CallStaticObjectMethod(atc, current));
    if (env->ExceptionCheck()) { env->ExceptionClear(); return nullptr; }
    if (!thread.get()) { return nullptr; }

    jmethodID getApplication = env->GetMethodID(
        env->GetObjectClass(thread.get()), "getApplication",
        "()Landroid/app/Application;");
    if (!getApplication) { env->ExceptionClear(); return nullptr; }
    LocalRef application(env,
                          env->CallObjectMethod(thread.get(), getApplication));
    if (env->ExceptionCheck()) { env->ExceptionClear(); return nullptr; }
    if (!application.get()) return nullptr;   // too early: app not created yet

    jmethodID getClassLoader = env->GetMethodID(
        env->GetObjectClass(application.get()), "getClassLoader",
        "()Ljava/lang/ClassLoader;");
    if (!getClassLoader) { env->ExceptionClear(); return nullptr; }
    LocalRef loader(env,
                    env->CallObjectMethod(application.get(), getClassLoader));
    if (env->ExceptionCheck()) { env->ExceptionClear(); return nullptr; }
    if (!loader.get()) return nullptr;

    std::lock_guard<std::mutex> g(g_loaderMu);
    g_appLoaderGlobal = env->NewGlobalRef(loader.get());
    LOGI("[jni] app classloader resolved (ActivityThread path)");
    return env->NewLocalRef(g_appLoaderGlobal);
}

} // namespace

// ---------------------------------------------------------------------------
// JavaVM
// ---------------------------------------------------------------------------

void SetJavaVM(JavaVM* vm) {
    std::lock_guard<std::mutex> g(g_jvmMu);
    if (g_jvm || !vm) return;
    g_jvm = vm;
    g_jvmResolved = true;
    LOGI("[jni] JavaVM captured from JNI_OnLoad");
}

JavaVM* GetJavaVM() {
    std::lock_guard<std::mutex> g(g_jvmMu);
    if (!g_jvmResolved) {
        g_jvmResolved = true;
        g_jvm = ResolveVM();
        if (g_jvm) LOGI("[jni] JavaVM ready");
    }
    return g_jvm;
}

bool Available() { return GetJavaVM() != nullptr; }

// ---------------------------------------------------------------------------
// EnvScope
// ---------------------------------------------------------------------------

namespace {
thread_local int t_attachedHere = 0;   // >0: this scope attached the thread
}

EnvScope::EnvScope() {
    JavaVM* vm = GetJavaVM();
    if (!vm) return;
    JNIEnv* e = nullptr;
    jint st = vm->GetEnv((void**) &e, JNI_VERSION_1_6);
    if (st == JNI_OK && e) { env = e; return; }
    if (vm->AttachCurrentThread(&e, nullptr) == JNI_OK && e) {
        env = e;
        ++t_attachedHere;   // stay attached; the engine owns long-lived threads
    }
}

EnvScope::~EnvScope() {
    // no DetachCurrentThread by design (see jni.hpp)
}

// ---------------------------------------------------------------------------
// RAII refs
// ---------------------------------------------------------------------------

GlobalRef::GlobalRef(JNIEnv* e, jobject r) : env(e), ref(r) {
    if (env && ref) ref = env->NewGlobalRef(ref);
}
GlobalRef::~GlobalRef() {
    if (env && ref) env->DeleteGlobalRef(ref);
}
GlobalRef::GlobalRef(GlobalRef&& o) noexcept : env(o.env), ref(o.ref) {
    o.env = nullptr; o.ref = nullptr;
}
GlobalRef& GlobalRef::operator=(GlobalRef&& o) noexcept {
    if (this != &o) {
        if (env && ref) env->DeleteGlobalRef(ref);
        env = o.env; ref = o.ref;
        o.env = nullptr; o.ref = nullptr;
    }
    return *this;
}

// ---------------------------------------------------------------------------
// Class resolution
// ---------------------------------------------------------------------------

jclass FindClassAny(JNIEnv* env, const char* name) {
    if (!env || !name) return nullptr;
    // boot classpath
    jclass c = env->FindClass(name);
    if (c) return c;
    if (env->ExceptionCheck()) env->ExceptionClear();
    // app classloader
    LocalRef loader(env, AppClassLoader(env));
    if (!loader.get()) return nullptr;
    // "a/b/C" -> "a.b.C"
    std::string dotted = name;
    for (auto& ch : dotted) if (ch == '/') ch = '.';
    jmethodID loadClass = env->GetMethodID(
        env->GetObjectClass(loader.get()), "loadClass",
        "(Ljava/lang/String;)Ljava/lang/Class;");
    if (!loadClass) { env->ExceptionClear(); return nullptr; }
    LocalRef jname(env, NewUtf8String(env, dotted));
    LocalRef found(env, env->CallObjectMethod(loader.get(), loadClass, jname.get()));
    if (env->ExceptionCheck()) { env->ExceptionClear(); return nullptr; }
    return (jclass) found.release();   // caller owns the local ref
}

jobject AppClassLoader(JNIEnv* env) {
    return ResolveAppClassLoader(env);
}

// ---------------------------------------------------------------------------
// Strings
// ---------------------------------------------------------------------------

std::string JStringToUtf8(JNIEnv* env, jstring s) {
    if (!env || !s) return {};
    const char* p = env->GetStringUTFChars(s, nullptr);
    std::string out = p ? p : "";
    if (p) env->ReleaseStringUTFChars(s, p);
    return out;
}

jstring NewUtf8String(JNIEnv* env, const std::string& utf8) {
    if (!env) return nullptr;
    return env->NewStringUTF(utf8.c_str());
}

} // namespace ule::jni
