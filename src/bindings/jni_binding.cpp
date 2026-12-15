// ---------------------------------------------------------------------------
// Dynamic JNI reflection for Lua (the `jni` module):
//
//   jni.available()
//   jni.class("java.net.ServerSocket")          -> JavaClass
//   jni.current_activity()                       -> JavaObject (UnityPlayer)
//   JavaClass: :new(...) .call_static(name, ...) .get_static(name)
//              .set_static(name, v) :to_string() .name
//   JavaObject: :call(name, ...) .get(name) .set(name, v)
//              :to_string() :equals(other) :is_null()
//
// Overload resolution: public methods are discovered once per class through
// java.lang.reflect (getMethods) and matched against the Lua argument types;
// ties go to the first candidate. Every Lua-held reference is a GlobalRef
// freed by the userdata's __gc (so hot reloads release Java objects too).
//
// Marshalling:
//   Lua boolean <-> java boolean; Lua number <-> int/long/short/byte/char/
//   float/double; Lua string <-> java.lang.String; nil <-> null;
//   JavaObject/JavaClass <-> any object; Lua table <-> Java array
//   (element type taken from the method signature).
// ---------------------------------------------------------------------------
#include "bindings.hpp"

#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "support/jni.hpp"
#include "support/log.hpp"

namespace ule::bindings {

using jni::EnvScope;
using jni::GlobalRef;
using jni::LocalRef;

// ---------------------------------------------------------------------------
// Lua-side wrappers
// ---------------------------------------------------------------------------

// Java object held by Lua (strong global ref, released on __gc)
struct JavaObject {
    JavaVM* vm{};
    jobject ref{};
    JavaObject() = default;
    explicit JavaObject(JavaVM* v, jobject r) : vm(v), ref(r) {}
    JavaObject(const JavaObject&) = delete;
    JavaObject& operator=(const JavaObject&) = delete;
    JavaObject(JavaObject&& o) noexcept : vm(o.vm), ref(o.ref) {
        o.vm = nullptr; o.ref = nullptr;
    }
    ~JavaObject() {
        if (vm && ref) {
            EnvScope env;
            if (env) env->DeleteGlobalRef(ref);
        }
    }
};

// Java class held by Lua (a jclass global ref; also usable as an object)
struct JavaClass {
    JavaVM* vm{};
    jclass ref{};
    JavaClass() = default;
    JavaClass(const JavaClass&) = delete;
    JavaClass& operator=(const JavaClass&) = delete;
    JavaClass(JavaClass&& o) noexcept : vm(o.vm), ref(o.ref) {
        o.vm = nullptr; o.ref = nullptr;
    }
    ~JavaClass() {
        if (vm && ref) {
            EnvScope env;
            if (env) env->DeleteGlobalRef(ref);
        }
    }
};

namespace {

// ---------------------------------------------------------------------------
// Per-class reflection cache (process-wide, survives hot reloads)
// ---------------------------------------------------------------------------

struct JOverload {
    std::string descriptor;      // "(I)Ljava/lang/String;"
    std::vector<std::string> params;   // java type names ("int", "java.lang.String[]")
    std::string retType;         // java type name of the return
    bool isStatic{false};
    bool hasVarArgs{false};
    // lazily resolved
    jmethodID mid{};
    bool midResolved{false};
};

struct JFieldEntry {
    std::string descriptor;      // "I" / "Ljava/lang/String;"
    std::string typeName;        // "int" / "java.lang.String"
    bool isStatic{false};
    jfieldID fid{};
    bool fidResolved{false};
};

struct JConstructor {
    std::string descriptor;
    std::vector<std::string> params;
    jmethodID mid{};
    bool midResolved{false};
};

struct ClassCache {
    std::string dottedName;
    std::unordered_map<std::string, std::vector<JOverload>> methods;
    std::unordered_map<std::string, std::vector<JFieldEntry>> fields;   // by name (any type)
    std::vector<JConstructor> ctors;
};

std::mutex g_cacheMu;
std::unordered_map<std::string, GlobalRef> g_classRefs;   // "java.lang.String" -> global jclass
std::unordered_map<jclass, ClassCache> g_classCaches;

JavaVM* VM() { return jni::GetJavaVM(); }

// ---------------------------------------------------------------------------
// Descriptor helpers
// ---------------------------------------------------------------------------

char PrimDescriptor(const std::string& name) {
    if (name == "void") return 'V';
    if (name == "boolean") return 'Z';
    if (name == "byte") return 'B';
    if (name == "char") return 'C';
    if (name == "short") return 'S';
    if (name == "int") return 'I';
    if (name == "long") return 'J';
    if (name == "float") return 'F';
    if (name == "double") return 'D';
    return 0;
}

// java type name -> JVM descriptor ("int" -> "I", "java.lang.String[]"
// -> "[Ljava/lang/String;", "android.app.Activity" -> "Landroid/app/Activity;")
std::string ToDescriptor(const std::string& name) {
    if (!name.empty() && name[0] == '[') return name;   // arrays: already
    char p = PrimDescriptor(name);
    if (p) return std::string(1, p);
    std::string s = name;
    for (auto& ch : s) if (ch == '.') ch = '/';
    return "L" + s + ";";
}

bool IsPrimitiveType(const std::string& name) {
    return PrimDescriptor(name) != 0 && name != "void";
}

// ---------------------------------------------------------------------------
// Reflection cache building
// ---------------------------------------------------------------------------

// call a no-arg method returning String on a local object (reflection glue)
std::string CallStringMethod(JNIEnv* env, jobject obj, const char* name) {
    LocalRef cls(env, env->GetObjectClass(obj));
    jmethodID m = env->GetMethodID((jclass) cls.get(), name, "()Ljava/lang/String;");
    if (!m) { env->ExceptionClear(); return {}; }
    LocalRef r(env, env->CallObjectMethod(obj, m));
    if (env->ExceptionCheck()) { env->ExceptionClear(); return {}; }
    return jni::JStringToUtf8(env, (jstring) r.get());
}

// read element i of a java object array returned by reflection
jobject ArrayElement(JNIEnv* env, jobjectArray arr, int i) {
    jobject e = env->GetObjectArrayElement(arr, i);
    if (env->ExceptionCheck()) { env->ExceptionClear(); return nullptr; }
    return e;   // local ref (owned by the caller's scope)
}

// full reflection scan of one class (methods/fields/ctors), cached per jclass
ClassCache& CacheFor(JNIEnv* env, jclass globalClass) {
    {
        std::lock_guard<std::mutex> g(g_cacheMu);
        auto it = g_classCaches.find(globalClass);
        if (it != g_classCaches.end()) return it->second;
    }

    ClassCache cc;
    LocalRef cls(env, env->GetObjectClass(globalClass));
    jmethodID getMethods = env->GetMethodID((jclass) cls.get(), "getMethods",
                                            "()[Ljava/lang/reflect/Method;");
    jmethodID getFields = env->GetMethodID((jclass) cls.get(), "getFields",
                                          "()[Ljava/lang/reflect/Field;");
    jmethodID getCtors = env->GetMethodID((jclass) cls.get(), "getConstructors",
                                          "()[Ljava/lang/reflect/Constructor;");
    if (!getMethods || !getFields || !getCtors) {
        env->ExceptionClear();
        std::lock_guard<std::mutex> g(g_cacheMu);
        return g_classCaches.emplace(globalClass, std::move(cc)).first->second;
    }

    // class name (once)
    cc.dottedName = CallStringMethod(env, globalClass, "getName");

    // ---- methods ----
    {
        LocalRef arr(env, (jobjectArray) env->CallObjectMethod(globalClass, getMethods));
        if (env->ExceptionCheck()) env->ExceptionClear();
        jsize n = arr.get() ? env->GetArrayLength((jarray) arr.get()) : 0;
        for (jsize i = 0; i < n; ++i) {
            LocalRef m(env, ArrayElement(env, (jobjectArray) arr.get(), i));
            if (!m.get()) continue;
            std::string name = CallStringMethod(env, m.get(), "getName");
            if (name.empty()) continue;
            JOverload ov;
            ov.isStatic = false;
            // getModifiers() -> static bit 0x8
            {
                LocalRef mc(env, env->GetObjectClass(m.get()));
                jmethodID gm = env->GetMethodID((jclass) mc.get(), "getModifiers", "()I");
                jint mods = gm ? env->CallIntMethod(m.get(), gm) : 0;
                if (env->ExceptionCheck()) { env->ExceptionClear(); mods = 0; }
                ov.isStatic = (mods & 0x8) != 0;
            }
            // parameter types
            {
                LocalRef mc(env, env->GetObjectClass(m.get()));
                jmethodID gp = env->GetMethodID((jclass) mc.get(), "getParameterTypes",
                                                "()[Ljava/lang/Class;");
                LocalRef parr(env, gp
                                  ? (jobjectArray) env->CallObjectMethod(m.get(), gp)
                                  : nullptr);
                if (env->ExceptionCheck()) { env->ExceptionClear(); continue; }
                jsize pn = parr.get() ? env->GetArrayLength((jarray) parr.get()) : 0;
                std::string desc = "(";
                for (jsize j = 0; j < pn; ++j) {
                    LocalRef pt(env, ArrayElement(env, (jobjectArray) parr.get(), j));
                    std::string tn = pt.get()
                                          ? CallStringMethod(env, pt.get(), "getName")
                                          : "java.lang.Object";
                    ov.params.push_back(tn);
                    desc += ToDescriptor(tn);
                }
                desc += ")";
                // return type
                {
                    LocalRef mc2(env, env->GetObjectClass(m.get()));
                    jmethodID gr = env->GetMethodID((jclass) mc2.get(), "getReturnType",
                                                    "()Ljava/lang/Class;");
                    LocalRef rt(env, gr
                                     ? (jobject) env->CallObjectMethod(m.get(), gr)
                                     : nullptr);
                    if (env->ExceptionCheck()) { env->ExceptionClear(); continue; }
                    ov.retType = rt.get()
                                       ? CallStringMethod(env, rt.get(), "getName")
                                       : "void";
                }
                desc += ToDescriptor(ov.retType);
                ov.descriptor = desc;
            }
            cc.methods[name].push_back(std::move(ov));
        }
    }

    // ---- fields ----
    {
        LocalRef arr(env, (jobjectArray) env->CallObjectMethod(globalClass, getFields));
        if (env->ExceptionCheck()) env->ExceptionClear();
        jsize n = arr.get() ? env->GetArrayLength((jarray) arr.get()) : 0;
        for (jsize i = 0; i < n; ++i) {
            LocalRef f(env, ArrayElement(env, (jobjectArray) arr.get(), i));
            if (!f.get()) continue;
            std::string name = CallStringMethod(env, f.get(), "getName");
            if (name.empty()) continue;
            JFieldEntry fe;
            fe.typeName = CallStringMethod(env, f.get(), "getType");
            // getName on a Class object returns "int" style names via getType().getName()
            // (getType returns Class; we called getName on the FIELD by mistake above)
            {
                LocalRef fc(env, env->GetObjectClass(f.get()));
                jmethodID gt = env->GetMethodID((jclass) fc.get(), "getType",
                                                "()Ljava/lang/Class;");
                LocalRef ft(env, gt
                                  ? (jobject) env->CallObjectMethod(f.get(), gt)
                                  : nullptr);
                if (env->ExceptionCheck()) { env->ExceptionClear(); continue; }
                fe.typeName = ft.get()
                       ? CallStringMethod(env, ft.get(), "getName")
                       : "java.lang.Object";
            }
            {
                LocalRef fc(env, env->GetObjectClass(f.get()));
                jmethodID gm = env->GetMethodID((jclass) fc.get(), "getModifiers", "()I");
                jint mods = gm ? env->CallIntMethod(f.get(), gm) : 0;
                if (env->ExceptionCheck()) { env->ExceptionClear(); mods = 0; }
                fe.isStatic = (mods & 0x8) != 0;
            }
            fe.descriptor = ToDescriptor(fe.typeName);
            cc.fields[name].push_back(std::move(fe));
        }
    }

    // ---- constructors ----
    {
        LocalRef arr(env, (jobjectArray) env->CallObjectMethod(globalClass, getCtors));
        if (env->ExceptionCheck()) env->ExceptionClear();
        jsize n = arr.get() ? env->GetArrayLength((jarray) arr.get()) : 0;
        for (jsize i = 0; i < n; ++i) {
            LocalRef c(env, ArrayElement(env, (jobjectArray) arr.get(), i));
            if (!c.get()) continue;
            JConstructor jc;
            LocalRef mc(env, env->GetObjectClass(c.get()));
            jmethodID gp = env->GetMethodID((jclass) mc.get(), "getParameterTypes",
                                            "()[Ljava/lang/Class;");
            LocalRef parr(env, gp
                                  ? (jobjectArray) env->CallObjectMethod(c.get(), gp)
                                  : nullptr);
            if (env->ExceptionCheck()) { env->ExceptionClear(); continue; }
            jsize pn = parr.get() ? env->GetArrayLength((jarray) parr.get()) : 0;
            std::string desc = "(";
            for (jsize j = 0; j < pn; ++j) {
                LocalRef pt(env, ArrayElement(env, (jobjectArray) parr.get(), j));
                std::string tn = pt.get()
                                      ? CallStringMethod(env, pt.get(), "getName")
                                      : "java.lang.Object";
                jc.params.push_back(tn);
                desc += ToDescriptor(tn);
            }
            desc += ")V";
            jc.descriptor = desc;
            cc.ctors.push_back(std::move(jc));
        }
    }

    std::lock_guard<std::mutex> g(g_cacheMu);
    return g_classCaches.emplace(globalClass, std::move(cc)).first->second;
}

// ---------------------------------------------------------------------------
// Argument marshalling (Lua -> jvalue) + overload scoring
// ---------------------------------------------------------------------------

struct MarshalledArg {
    jvalue v{};
    LocalRef keep;   // local refs that must outlive the Call (strings, arrays)
};

// score one (luaValue, javaTypeName) pair; <0 = impossible
int ScoreParam(const sol::object& val, const std::string& tn) {
    const sol::type lt = val.get_type();
    if (tn == "boolean") {
        return lt == sol::type::boolean ? 3 : -1;
    }
    if (tn == "int" || tn == "long" || tn == "short" || tn == "byte") {
        return lt == sol::type::number ? 3 : -1;
    }
    if (tn == "float" || tn == "double") {
        return lt == sol::type::number ? 3 : -1;
    }
    if (tn == "char") {
        return lt == sol::type::number ? 2 : -1;
    }
    if (tn == "java.lang.String" || tn == "java.lang.CharSequence") {
        if (lt == sol::type::string) return 3;
        if (val.is<JavaObject>()) return 2;
        if (lt == sol::type::nil) return 1;
        return -1;
    }
    if (!tn.empty() && tn[0] == '[') {
        // array parameter: table -> build; JavaObject(array) -> pass
        if (lt == sol::type::table) return 3;
        if (val.is<JavaObject>() || val.is<JavaClass>()) return 3;
        if (lt == sol::type::nil) return 1;
        return -1;
    }
    // any other object type
    if (val.is<JavaObject>() || val.is<JavaClass>()) return 3;
    if (lt == sol::type::nil) return 1;
    return -1;
}

// array literal builder (defined below; one nesting level)
jobject BuildJavaArrayFromTable(JNIEnv* env, const sol::object& tbl,
                                 const std::string& compDescriptor, std::string& err);

// convert + store; assumes ScoreParam accepted it. Returns false on a hard
// conversion failure (e.g. building an array from a bad table).
bool ConvertParam(JNIEnv* env, const sol::object& val, const std::string& tn,
                   MarshalledArg& out, std::string& err) {
    const sol::type lt = val.get_type();
    if (lt == sol::type::nil) { out.v.l = nullptr; return true; }
    if (tn == "boolean") { out.v.z = val.as<bool>() ? JNI_TRUE : JNI_FALSE; return true; }
    if (tn == "int") { out.v.i = (jint) val.as<double>(); return true; }
    if (tn == "long") { out.v.j = (jlong) val.as<double>(); return true; }
    if (tn == "short") { out.v.s = (jshort) val.as<double>(); return true; }
    if (tn == "byte") { out.v.b = (jbyte) val.as<double>(); return true; }
    if (tn == "char") { out.v.c = (jchar) val.as<double>(); return true; }
    if (tn == "float") { out.v.f = (jfloat) val.as<double>(); return true; }
    if (tn == "double") { out.v.d = (jdouble) val.as<double>(); return true; }
    if (tn == "java.lang.String" || tn == "java.lang.CharSequence") {
        if (lt == sol::type::string) {
            out.keep = LocalRef(env,
                                jni::NewUtf8String(env, val.as<std::string>()));
            out.v.l = out.keep.get();
            return true;
        }
        if (val.is<JavaObject>()) { out.v.l = val.as<JavaObject>().ref; return true; }
        err = "expected string for " + tn;
        return false;
    }
    if (!tn.empty() && tn[0] == '[') {
        if (lt == sol::type::table) {
            // element descriptor: strip one '['
            std::string comp = tn.substr(1);
            out.keep = LocalRef(env, BuildJavaArrayFromTable(env, val, comp, err));
            out.v.l = out.keep.get();
            return out.v.l != nullptr;
        }
        if (val.is<JavaObject>()) { out.v.l = val.as<JavaObject>().ref; return true; }
        if (val.is<JavaClass>()) { out.v.l = val.as<JavaClass>().ref; return true; }
        err = "expected a table (array literal) or JavaObject";
        return false;
    }
    if (val.is<JavaObject>()) { out.v.l = val.as<JavaObject>().ref; return true; }
    if (val.is<JavaClass>()) { out.v.l = val.as<JavaClass>().ref; return true; }
    err = "cannot convert Lua value to " + tn;
    return false;
}

// ---------------------------------------------------------------------------
// Exceptions
// ---------------------------------------------------------------------------

// after a JNI call: if an exception is pending, clear it and throw a
// script-friendly std::runtime_error carrying getMessage()
void ThrowIfPending(JNIEnv* env, const char* what) {
    if (!env->ExceptionCheck()) return;
    env->ExceptionDescribe();
    LocalRef exc(env, env->ExceptionOccurred());
    env->ExceptionClear();
    std::string msg = "Java exception";
    if (exc.get()) {
        LocalRef cls(env, env->GetObjectClass(exc.get()));
        jmethodID gm = env->GetMethodID((jclass) cls.get(), "getMessage",
                                        "()Ljava/lang/String;");
        if (gm) {
            LocalRef m(env, (jobject) env->CallObjectMethod(exc.get(), gm));
            if (!env->ExceptionCheck() && m.get()) {
                std::string text = jni::JStringToUtf8(env, (jstring) m.get());
                if (!text.empty()) msg += ": " + text;
            }
            env->ExceptionClear();
        } else {
            env->ExceptionClear();
        }
    }
    throw std::runtime_error(std::string(what) + " failed: " + msg);
}

// ---------------------------------------------------------------------------
// Invocation
// ---------------------------------------------------------------------------

// return-value -> Lua
sol::object WrapJavaReturn(sol::state_view lua, JNIEnv* env, jobject val) {
    if (!val) return sol::lua_nil;
    // String -> Lua string
    {
        LocalRef cls(env, env->FindClass("java/lang/String"));
        if (cls.get() && env->IsInstanceOf(val, (jclass) cls.get())) {
            if (env->ExceptionCheck()) env->ExceptionClear();
            return sol::make_object(lua, jni::JStringToUtf8(env, (jstring) val));
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    // everything else -> a Lua-owned JavaObject (global ref)
    JavaObject jo(VM(), env->NewGlobalRef(val));
    if (env->ExceptionCheck()) { env->ExceptionClear(); return sol::lua_nil; }
    return sol::make_object(lua, std::move(jo));
}

// (BuildJavaArrayFromTable lives in the same anonymous namespace
jobject BuildJavaArrayFromTable(JNIEnv* env, const sol::object& tbl,
                                 const std::string& compDescriptor, std::string& err) {
    sol::table t = tbl;
    jsize n = (jsize) t.size();
    // primitive arrays via typed JNI calls
    if (compDescriptor == "I") {
        LocalRef arr(env, env->NewIntArray(n));
        if (!arr.get()) { env->ExceptionClear(); err = "NewIntArray failed"; return nullptr; }
        std::vector<jint> vals(n);
        for (jsize i = 0; i < n; ++i) {
            sol::object v = t[i + 1];
            if (v.get_type() != sol::type::number) {
                err = "int[] element " + std::to_string(i + 1) + ": expected number";
                return nullptr;
            }
            vals[i] = (jint) v.as<double>();
        }
        env->SetIntArrayRegion((jintArray) arr.get(), 0, n, vals.data());
        if (env->ExceptionCheck()) { env->ExceptionClear(); err = "SetIntArrayRegion failed"; return nullptr; }
        return arr.release();
    }
    if (compDescriptor == "J" || compDescriptor == "D" || compDescriptor == "F" ||
        compDescriptor == "Z" || compDescriptor == "S" || compDescriptor == "B" ||
        compDescriptor == "C") {
        // generic primitive path through boxed reflection would be needed;
        // keep the fast path for the common ones and report clearly otherwise
        err = "array literal for " + compDescriptor + "[] is not supported; pass a JavaObject array";
        return nullptr;
    }
    // object arrays: NewObjectArray + SetObjectArrayElement
    std::string elemDotted = compDescriptor;
    if (!elemDotted.empty() && elemDotted[0] == 'L' && elemDotted.back() == ';')
        elemDotted = elemDotted.substr(1, elemDotted.size() - 2);
    for (auto& ch : elemDotted) if (ch == '/') ch = '.';
    LocalRef elemClass(env, jni::FindClassAny(env, elemDotted.c_str()));
    if (!elemClass.get()) { err = "cannot resolve element class " + elemDotted; return nullptr; }
    LocalRef arr(env, env->NewObjectArray(n, (jclass) elemClass.get(), nullptr));
    if (!arr.get()) { env->ExceptionClear(); err = "NewObjectArray failed"; return nullptr; }
    for (jsize i = 0; i < n; ++i) {
        sol::object v = t[i + 1];
        jobject elem = nullptr;
        if (v.get_type() == sol::type::string) {
            elem = jni::NewUtf8String(env, v.as<std::string>());
        } else if (v.is<JavaObject>()) {
            elem = v.as<JavaObject>().ref;
        } else if (v.is<JavaClass>()) {
            elem = v.as<JavaClass>().ref;
        } else if (v.get_type() != sol::type::nil) {
            err = "object[] element " + std::to_string(i + 1) + ": expected object/string/nil";
            return nullptr;
        }
        env->SetObjectArrayElement((jobjectArray) arr.get(), i, elem);
        if (env->ExceptionCheck()) { env->ExceptionClear(); err = "SetObjectArrayElement failed"; return nullptr; }
    }
    return arr.release();
}

// ---------------------------------------------------------------------------
// High-level entry: find the best overload and call it
// ---------------------------------------------------------------------------

sol::object CallJavaMethod(sol::state_view lua, JNIEnv* env,
                           jclass globalClass, jobject receiver,
                           const std::string& name, size_t argc, const sol::object* args,
                           bool allowStatic, bool allowInstance) {
    ClassCache& cc = CacheFor(env, globalClass);
    auto it = cc.methods.find(name);
    if (it == cc.methods.end() || it->second.empty())
        throw std::runtime_error("no Java method '" + name + "' on " + cc.dottedName);

    // pick the best overload
    JOverload* best = nullptr;
    int bestScore = -1;
    for (JOverload& ov : it->second) {
        if (ov.isStatic ? !allowStatic : !allowInstance) continue;
        if (ov.params.size() != argc) continue;
        int total = 0;
        bool ok = true;
        for (size_t i = 0; i < argc && ok; ++i) {
            int s = ScoreParam(args[i], ov.params[i]);
            if (s < 0) ok = false;
            else total += s;
        }
        if (ok && total > bestScore) { best = &ov; bestScore = total; }
    }
    if (!best)
        throw std::runtime_error("no overload of " + cc.dottedName + "." + name +
                                 " matches " + std::to_string(argc) + " argument(s)");

    // resolve id
    if (!best->midResolved) {
        best->mid = best->isStatic
            ? env->GetStaticMethodID(globalClass, name.c_str(), best->descriptor.c_str())
            : env->GetMethodID(globalClass, name.c_str(), best->descriptor.c_str());
        if (!best->mid) {
            env->ExceptionClear();
            throw std::runtime_error("cannot resolve " + cc.dottedName + "." + name +
                                     best->descriptor);
        }
        best->midResolved = true;
    }

    // convert arguments
    std::vector<MarshalledArg> margs(argc);
    for (size_t i = 0; i < argc; ++i) {
        std::string err;
        if (!ConvertParam(env, args[i], best->params[i], margs[i], err))
            throw std::runtime_error("argument " + std::to_string(i + 1) + " of " +
                                     cc.dottedName + "." + name + ": " + err);
    }
    std::vector<jvalue> jargs(argc);
    for (size_t i = 0; i < argc; ++i) jargs[i] = margs[i].v;

    // call by return kind
    const std::string& rt = best->retType;
    if (rt == "void") {
        if (best->isStatic) env->CallStaticVoidMethodA(globalClass, best->mid, jargs.data());
        else env->CallVoidMethodA(receiver, best->mid, jargs.data());
        ThrowIfPending(env, ("call " + cc.dottedName + "." + name).c_str());
        return sol::lua_nil;
    }
    if (rt == "boolean") {
        jboolean r = best->isStatic
            ? env->CallStaticBooleanMethodA(globalClass, best->mid, jargs.data())
            : env->CallBooleanMethodA(receiver, best->mid, jargs.data());
        ThrowIfPending(env, ("call " + cc.dottedName + "." + name).c_str());
        return sol::make_object(lua, r != JNI_FALSE);
    }
    if (rt == "int" || rt == "short" || rt == "byte" || rt == "char") {
        jint r = best->isStatic
            ? env->CallStaticIntMethodA(globalClass, best->mid, jargs.data())
            : env->CallIntMethodA(receiver, best->mid, jargs.data());
        ThrowIfPending(env, ("call " + cc.dottedName + "." + name).c_str());
        return sol::make_object(lua, (lua_Integer) r);
    }
    if (rt == "long") {
        jlong r = best->isStatic
            ? env->CallStaticLongMethodA(globalClass, best->mid, jargs.data())
            : env->CallLongMethodA(receiver, best->mid, jargs.data());
        ThrowIfPending(env, ("call " + cc.dottedName + "." + name).c_str());
        return sol::make_object(lua, (lua_Integer) r);
    }
    if (rt == "float") {
        jfloat r = best->isStatic
            ? env->CallStaticFloatMethodA(globalClass, best->mid, jargs.data())
            : env->CallFloatMethodA(receiver, best->mid, jargs.data());
        ThrowIfPending(env, ("call " + cc.dottedName + "." + name).c_str());
        return sol::make_object(lua, (double) r);
    }
    if (rt == "double") {
        jdouble r = best->isStatic
            ? env->CallStaticDoubleMethodA(globalClass, best->mid, jargs.data())
            : env->CallDoubleMethodA(receiver, best->mid, jargs.data());
        ThrowIfPending(env, ("call " + cc.dottedName + "." + name).c_str());
        return sol::make_object(lua, r);
    }
    // object return
    jobject r = best->isStatic
        ? env->CallStaticObjectMethodA(globalClass, best->mid, jargs.data())
        : env->CallObjectMethodA(receiver, best->mid, jargs.data());
    ThrowIfPending(env, ("call " + cc.dottedName + "." + name).c_str());
    return WrapJavaReturn(lua, env, r);
}

// field get/set
sol::object GetJavaField(sol::state_view lua, JNIEnv* env, jclass globalClass,
                          jobject receiver, const std::string& name,
                          bool allowStatic, bool allowInstance) {
    ClassCache& cc = CacheFor(env, globalClass);
    auto it = cc.fields.find(name);
    if (it == cc.fields.end() || it->second.empty())
        throw std::runtime_error("no Java field '" + name + "' on " + cc.dottedName);
    for (JFieldEntry& fe : it->second) {
        if (fe.isStatic ? !allowStatic : !allowInstance) continue;
        if (!fe.fidResolved) {
            fe.fid = fe.isStatic
                ? env->GetStaticFieldID(globalClass, name.c_str(), fe.descriptor.c_str())
                : env->GetFieldID(globalClass, name.c_str(), fe.descriptor.c_str());
            if (!fe.fid) { env->ExceptionClear(); continue; }
            fe.fidResolved = true;
        }
        const std::string& tn = fe.typeName;
        if (tn == "boolean")
            return sol::make_object(lua, (fe.isStatic
                ? env->GetStaticBooleanField(globalClass, fe.fid)
                : env->GetBooleanField(receiver, fe.fid)) != JNI_FALSE);
        if (tn == "int" || tn == "short" || tn == "byte" || tn == "char")
            return sol::make_object(lua, (lua_Integer) (fe.isStatic
                ? env->GetStaticIntField(globalClass, fe.fid)
                : env->GetIntField(receiver, fe.fid)));
        if (tn == "long")
            return sol::make_object(lua, (lua_Integer) (fe.isStatic
                ? env->GetStaticLongField(globalClass, fe.fid)
                : env->GetLongField(receiver, fe.fid)));
        if (tn == "float")
            return sol::make_object(lua, (double) (fe.isStatic
                ? env->GetStaticFloatField(globalClass, fe.fid)
                : env->GetFloatField(receiver, fe.fid)));
        if (tn == "double")
            return sol::make_object(lua, (double) (fe.isStatic
                ? env->GetStaticDoubleField(globalClass, fe.fid)
                : env->GetDoubleField(receiver, fe.fid)));
        jobject v = fe.isStatic
            ? env->GetStaticObjectField(globalClass, fe.fid)
            : env->GetObjectField(receiver, fe.fid);
        ThrowIfPending(env, ("get field " + cc.dottedName + "." + name).c_str());
        return WrapJavaReturn(lua, env, v);
    }
    throw std::runtime_error("field '" + name + "' not accessible on " + cc.dottedName);
}

void SetJavaField(JNIEnv* env, jclass globalClass, jobject receiver,
                  const std::string& name, sol::object value,
                  bool allowStatic, bool allowInstance) {
    ClassCache& cc = CacheFor(env, globalClass);
    auto it = cc.fields.find(name);
    if (it == cc.fields.end() || it->second.empty())
        throw std::runtime_error("no Java field '" + name + "' on " + cc.dottedName);
    for (JFieldEntry& fe : it->second) {
        if (fe.isStatic ? !allowStatic : !allowInstance) continue;
        if (!fe.fidResolved) {
            fe.fid = fe.isStatic
                ? env->GetStaticFieldID(globalClass, name.c_str(), fe.descriptor.c_str())
                : env->GetFieldID(globalClass, name.c_str(), fe.descriptor.c_str());
            if (!fe.fid) { env->ExceptionClear(); continue; }
            fe.fidResolved = true;
        }
        const std::string& tn = fe.typeName;
        sol::type lt = value.get_type();
        if (tn == "boolean") {
            if (lt != sol::type::boolean) continue;
            if (fe.isStatic) env->SetStaticBooleanField(globalClass, fe.fid, value.as<bool>() ? JNI_TRUE : JNI_FALSE);
            else env->SetBooleanField(receiver, fe.fid, value.as<bool>() ? JNI_TRUE : JNI_FALSE);
            return;
        }
        if (tn == "int" || tn == "short" || tn == "byte" || tn == "char") {
            if (lt != sol::type::number) continue;
            jint v = (jint) value.as<double>();
            if (fe.isStatic) env->SetStaticIntField(globalClass, fe.fid, v);
            else env->SetIntField(receiver, fe.fid, v);
            return;
        }
        if (tn == "long") {
            if (lt != sol::type::number) continue;
            jlong v = (jlong) value.as<double>();
            if (fe.isStatic) env->SetStaticLongField(globalClass, fe.fid, v);
            else env->SetLongField(receiver, fe.fid, v);
            return;
        }
        if (tn == "float") {
            if (lt != sol::type::number) continue;
            if (fe.isStatic) env->SetStaticFloatField(globalClass, fe.fid, (jfloat) value.as<double>());
            else env->SetFloatField(receiver, fe.fid, (jfloat) value.as<double>());
            return;
        }
        if (tn == "double") {
            if (lt != sol::type::number) continue;
            if (fe.isStatic) env->SetStaticDoubleField(globalClass, fe.fid, value.as<double>());
            else env->SetDoubleField(receiver, fe.fid, value.as<double>());
            return;
        }
        // object field
        jobject v = nullptr;
        if (lt == sol::type::string) {
            v = jni::NewUtf8String(env, value.as<std::string>());
        } else if (value.is<JavaObject>()) {
            v = value.as<JavaObject>().ref;
        } else if (value.is<JavaClass>()) {
            v = value.as<JavaClass>().ref;
        } else if (lt == sol::type::nil) {
            v = nullptr;
        } else continue;
        if (fe.isStatic) env->SetStaticObjectField(globalClass, fe.fid, v);
        else env->SetObjectField(receiver, fe.fid, v);
        ThrowIfPending(env, ("set field " + cc.dottedName + "." + name).c_str());
        return;
    }
    throw std::runtime_error("field '" + name + "': no matching setter on " + cc.dottedName);
}

// ---------------------------------------------------------------------------
// Class lookup (cached global refs)
// ---------------------------------------------------------------------------

jclass LookupJavaClass(JNIEnv* env, const char* name) {
    {
        std::lock_guard<std::mutex> g(g_cacheMu);
        std::string dotted = name;
        for (auto& ch : dotted) if (ch == '/') ch = '.';
        auto it = g_classRefs.find(dotted);
        if (it != g_classRefs.end()) return (jclass) it->second.get();
    }
    LocalRef found(env, jni::FindClassAny(env, name));
    if (!found.get())
        throw std::runtime_error(std::string("Java class not found: ") + name);
    std::string dotted = name;
    for (auto& ch : dotted) if (ch == '/') ch = '.';
    GlobalRef global(env, found.get());
    jclass raw = (jclass) global.get();
    std::lock_guard<std::mutex> g(g_cacheMu);
    g_classRefs.emplace(dotted, std::move(global));
    return raw;
}

// runtime class of a Java object as a cached global (name-keyed); used for
// instance method/field resolution
jclass ResolveObjectClass(JNIEnv* env, jobject obj) {
    if (!obj) throw std::runtime_error("null Java object");
    LocalRef lc(env, env->GetObjectClass(obj));
    if (!lc.get()) { env->ExceptionClear(); throw std::runtime_error("no class"); }
    std::string dotted = CallStringMethod(env, lc.get(), "getName");
    if (dotted.empty()) throw std::runtime_error("cannot name the object's class");
    std::string slashed = dotted;
    for (auto& ch : slashed) if (ch == '.') ch = '/';
    return LookupJavaClass(env, slashed.c_str());
}

} // namespace

// ---------------------------------------------------------------------------
// Module open
// ---------------------------------------------------------------------------

void OpenJni(sol::state& lua) {
    sol::table j = lua.create_table("jni");

    j.set_function("available", []() { return jni::Available(); });

    j.set_function("class", [](const char* name) -> JavaClass {
        EnvScope env;
        if (!env) throw std::runtime_error("JNI is unavailable (no JavaVM)");
        jclass global = LookupJavaClass(env.get(), name);
        JavaClass out;
        out.vm = VM();
        // take one more global ref for the Lua wrapper (class cache holds one)
        out.ref = (jclass) env->NewGlobalRef(global);
        return out;
    });

    j.set_function("current_activity", [](sol::this_state ts) -> sol::object {
        sol::state_view lua2(ts);
        EnvScope env;
        if (!env) throw std::runtime_error("JNI is unavailable (no JavaVM)");
        jclass up = LookupJavaClass(env.get(), "com/unity3d/player/UnityPlayer");
        return GetJavaField(lua2, env.get(), up, nullptr, "currentActivity",
                            /*allowStatic*/ true, /*allowInstance*/ false);
    });

    // ---- JavaClass usertype -------------------------------------------------
    auto jc = lua.new_usertype<JavaClass>("JavaClass");
    jc["name"] = [](JavaClass& c) {
        EnvScope env;
        if (!env || !c.ref) return std::string();
        return CallStringMethod(env.get(), c.ref, "getName");
    };
    jc.set_function("to_string", [](JavaClass& c) {
        EnvScope env;
        if (!env || !c.ref) return std::string("null");
        return CallStringMethod(env.get(), c.ref, "toString");
    });
    jc.set_function("new", [](sol::this_state ts, JavaClass& c, sol::variadic_args va) -> sol::object {
        sol::state_view lua2(ts);
        EnvScope env;
        if (!env) throw std::runtime_error("JNI is unavailable");
        ClassCache& cc = CacheFor(env.get(), c.ref);
        size_t argc = va.size();
        // pick ctor
        JConstructor* best = nullptr;
        int bestScore = -1;
        for (JConstructor& ctor : cc.ctors) {
            if (ctor.params.size() != argc) continue;
            int total = 0;
            bool ok = true;
            for (size_t i = 0; i < argc && ok; ++i) {
                sol::object a = va[i];
                int s = ScoreParam(a, ctor.params[i]);
                if (s < 0) ok = false;
                else total += s;
            }
            if (ok && total > bestScore) { best = &ctor; bestScore = total; }
        }
        if (!best)
            throw std::runtime_error("no constructor of " + cc.dottedName +
                                     " matches " + std::to_string(argc) + " argument(s)");
        if (!best->midResolved) {
            best->mid = env->GetMethodID(c.ref, "<init>", best->descriptor.c_str());
            if (!best->mid) {
                env->ExceptionClear();
                throw std::runtime_error("cannot resolve <init>" + best->descriptor);
            }
            best->midResolved = true;
        }
        std::vector<MarshalledArg> margs(argc);
        std::vector<jvalue> jargs(argc);
        for (size_t i = 0; i < argc; ++i) {
            sol::object a = va[i];
            std::string err;
            if (!ConvertParam(env.get(), a, best->params[i], margs[i], err))
                throw std::runtime_error("ctor argument " + std::to_string(i + 1) + ": " + err);
            jargs[i] = margs[i].v;
        }
        jobject obj = env->NewObjectA(c.ref, best->mid, jargs.data());
        ThrowIfPending(env.get(), ("new " + cc.dottedName).c_str());
        if (!obj) return sol::lua_nil;
        JavaObject jo(VM(), env->NewGlobalRef(obj));
        env->DeleteLocalRef(obj);
        return sol::make_object(lua2, std::move(jo));
    });
    jc.set_function("call_static", [](sol::this_state ts, JavaClass& c,
                                      const char* name, sol::variadic_args va) {
        sol::state_view lua2(ts);
        EnvScope env;
        if (!env) throw std::runtime_error("JNI is unavailable");
        ArgsPack jargs(va);
        return CallJavaMethod(lua2, env.get(), c.ref, nullptr, name, jargs.size(),
                              jargs.data(),
                              /*allowStatic*/ true, /*allowInstance*/ false);
    });
    jc.set_function("get_static", [](sol::this_state ts, JavaClass& c,
                                     const char* name) {
        sol::state_view lua2(ts);
        EnvScope env;
        if (!env) throw std::runtime_error("JNI is unavailable");
        return GetJavaField(lua2, env.get(), c.ref, nullptr, name, true, false);
    });
    jc.set_function("set_static", [](JavaClass& c, const char* name, sol::object v) {
        EnvScope env;
        if (!env) throw std::runtime_error("JNI is unavailable");
        SetJavaField(env.get(), c.ref, nullptr, name, v, true, false);
    });

    // ---- JavaObject usertype ------------------------------------------------
    auto jo = lua.new_usertype<JavaObject>("JavaObject");
    jo.set_function("is_null", [](JavaObject& o) { return o.ref == nullptr; });
    jo.set_function("to_string", [](JavaObject& o) {
        EnvScope env;
        if (!env || !o.ref) return std::string("null");
        return CallStringMethod(env.get(), o.ref, "toString");
    });
    jo.set_function("equals", [](JavaObject& a, JavaObject& b) {
        EnvScope env;
        if (!env) return false;
        return env->IsSameObject(a.ref, b.ref) == JNI_TRUE;
    });
    jo.set_function("call", [](sol::this_state ts, JavaObject& o,
                               const char* name, sol::variadic_args va) {
        sol::state_view lua2(ts);
        EnvScope env;
        if (!env) throw std::runtime_error("JNI is unavailable");
        if (!o.ref) throw std::runtime_error("null Java object");
        jclass decl = ResolveObjectClass(env.get(), o.ref);
        ArgsPack jargs(va);
        return CallJavaMethod(lua2, env.get(), decl, o.ref, name, jargs.size(),
                              jargs.data(),
                              /*allowStatic*/ false, /*allowInstance*/ true);
    });
    jo.set_function("get", [](sol::this_state ts, JavaObject& o, const char* name) {
        sol::state_view lua2(ts);
        EnvScope env;
        if (!env) throw std::runtime_error("JNI is unavailable");
        if (!o.ref) throw std::runtime_error("null Java object");
        jclass decl = ResolveObjectClass(env.get(), o.ref);
        return GetJavaField(lua2, env.get(), decl, o.ref, name, false, true);
    });
    jo.set_function("set", [](JavaObject& o, const char* name, sol::object v) {
        EnvScope env;
        if (!env) throw std::runtime_error("JNI is unavailable");
        if (!o.ref) throw std::runtime_error("null Java object");
        jclass decl = ResolveObjectClass(env.get(), o.ref);
        SetJavaField(env.get(), decl, o.ref, name, v, false, true);
    });
}

} // namespace ule::bindings
