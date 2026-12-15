// ---------------------------------------------------------------------------
// Dynamic Android JNI support: JavaVM capture, thread attachment, RAII
// global/local refs and the app classloader bootstrap.
//
// JavaVM capture:
//   * JNI_OnLoad gives us the VM when the library is System.loadLibrary'd
//   * otherwise JNI_GetCreatedJavaVMs (libart) is resolved lazily
//
// Class loading strategy (FindClass from a native thread only sees the boot
// classpath on modern Android):
//   1. system classes: JNIEnv::FindClass (boot classpath)
//   2. app classes: android.app.ActivityThread.currentActivityThread()
//      .getApplication().getClassLoader() -> PathClassLoader, then loadClass
//      (works on every Android >= 5; resolved once and cached)
//
// Threading: every entry point uses EnvScope, which attaches the calling
// thread on demand. Threads are never detached - the engine keeps long-lived
// threads (watcher, Unity main via the frame driver) attached on purpose.
//
// Local refs: every helper wraps its temporaries in LocalRef and converts
// Lua-owned references to GlobalRef, so nothing leaks across calls on
// threads without a Java frame boundary.
// ---------------------------------------------------------------------------
#pragma once

#include <jni.h>

#include <cstdint>
#include <string>

namespace ule::jni {

// --- JavaVM -----------------------------------------------------------------
void SetJavaVM(JavaVM* vm);           // called from JNI_OnLoad
JavaVM* GetJavaVM();                  // lazy capture via JNI_GetCreatedJavaVMs
bool Available();                     // a VM was captured

// --- env scope ---------------------------------------------------------------
class EnvScope {
public:
    EnvScope();                       // attaches the calling thread if needed
    ~EnvScope();                      // intentionally does NOT detach
    explicit operator bool() const { return env != nullptr; }
    JNIEnv* operator->() const { return env; }
    JNIEnv* get() const { return env; }

private:
    JNIEnv* env{};
};

// --- RAII refs ---------------------------------------------------------------
struct LocalRef {
    JNIEnv* env{};
    jobject ref{};
    LocalRef() = default;
    LocalRef(JNIEnv* e, jobject r) : env(e), ref(r) {}
    ~LocalRef() { if (env && ref) env->DeleteLocalRef(ref); }
    LocalRef(const LocalRef&) = delete;
    LocalRef& operator=(const LocalRef&) = delete;
    LocalRef(LocalRef&& o) noexcept : env(o.env), ref(o.ref) { o.ref = nullptr; }
    LocalRef& operator=(LocalRef&& o) noexcept {
        if (this != &o) {
            if (env && ref) env->DeleteLocalRef(ref);
            env = o.env; ref = o.ref;
            o.env = nullptr; o.ref = nullptr;
        }
        return *this;
    }
    jobject get() const { return ref; }
    jobject release() { jobject r = ref; ref = nullptr; return r; }
};

struct GlobalRef {
    JNIEnv* env{};
    jobject ref{};
    GlobalRef() = default;
    GlobalRef(JNIEnv* e, jobject r);   // creates the global ref
    ~GlobalRef();
    GlobalRef(const GlobalRef&) = delete;
    GlobalRef& operator=(const GlobalRef&) = delete;
    GlobalRef(GlobalRef&& o) noexcept;
    GlobalRef& operator=(GlobalRef&& o) noexcept;
    jobject get() const { return ref; }
};

// --- class resolution --------------------------------------------------------
// FindClass by name: boot classpath first, then the app classloader.
// Returns a LOCAL ref (caller decides global/local lifetime).
jclass FindClassAny(JNIEnv* env, const char* name);

// The app's class loader (java.lang.ClassLoader); local ref, cached process-wide.
jobject AppClassLoader(JNIEnv* env);

// --- misc helpers -------------------------------------------------------------
std::string JStringToUtf8(JNIEnv* env, jstring s);   // null-safe
jstring NewUtf8String(JNIEnv* env, const std::string& utf8);

} // namespace ule::jni
