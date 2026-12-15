// ---------------------------------------------------------------------------
// Full IL2CPP introspection for Lua:
//   il2cpp.assemblies()              -> { "Assembly-CSharp", ... }
//   il2cpp.classes(image)            -> { "Ns.Name", ... } (full names)
//   il2cpp.find_classes(pattern, {image=, limit=}) -> { LuaClass, ... }
//   il2cpp.class_count(image?)
//   il2cpp.dump(path, {images=})     -> Il2CppDumper-style dump; returns count
//   il2cpp.stubs(path, {images=, only=}) -> EmmyLua/LuaLS .d.lua stubs
//   il2cpp.array(cls, tbl)           -> typed Il2Cpp array object
//   il2cpp.typeof(cls_or_name)       -> System.Type object
//   il2cpp.base_address() / il2cpp.rva_to_address(rva)
// LuaClass:  :dump() :dump_to(path) :methods_detail() :fields_detail()
// LuaMethod: :rva() :address() :info()
// LuaObject: :array_length() :array_get(i) :array_set(i, v) :is_array()
// ---------------------------------------------------------------------------
#include "bindings.hpp"

#include <cctype>
#include <cstring>
#include <fstream>

#include "unity_core.hpp"
#include "support/bnm_all.hpp"
#include "support/log.hpp"
#include "support/mono_types.hpp"

namespace ule::bindings {

using il2cpp::Il2CppObject;
using il2cpp::Il2CppClass;
using il2cpp::Il2CppArray;

namespace {

// Element data starts here in every Il2CppArray (see Il2CppArraySize::vector).
constexpr size_t kArrayVectorOffset = offsetof(il2cpp::Il2CppArraySize, vector);

bool IsSystemImage(std::string_view name) {
    for (std::string_view p : {"mscorlib", "System", "System.", "Microsoft",
                               "netstandard", "Mono.", "I18N", "Accessibility"}) {
        if (name.size() >= p.size() && name.substr(0, p.size()) == p) return true;
    }
    return false;
}

// element size for array element access: value types -> their size,
// reference types (incl. string) -> pointer size
size_t ElementSizeOf(Il2CppClass* element) {
    if (!element) return sizeof(void*);
    if (il2cpp::api.class_is_valuetype && il2cpp::api.class_is_valuetype(element)) {
        uint32_t align = 0;
        int32_t sz = il2cpp::api.class_value_size(element, &align);
        return sz > 0 ? (size_t) sz : sizeof(void*);
    }
    return sizeof(void*);
}

bool IsRefElement(Il2CppClass* element) {
    return !(element && il2cpp::api.class_is_valuetype &&
             il2cpp::api.class_is_valuetype(element));
}

char* ElementAddr(Il2CppArray* arr, size_t zeroBased, size_t elemSize) {
    return (char*) arr + kArrayVectorOffset + zeroBased * elemSize;
}

// --------------------------------------------------------------------------
// Class dump text (Il2CppDumper-style)
// --------------------------------------------------------------------------

struct DumpFilter {
    bool useImages{false};
    std::vector<std::string> images;   // when empty + useImages: all images
    std::string onlyPattern;           // Lua pattern on the full class name
};

DumpFilter ParseDumpFilter(sol::table opts) {
    DumpFilter f;
    if (!opts.valid()) return f;
    sol::object imgs = opts["images"];
    if (imgs.get_type() == sol::type::table) {
        f.useImages = true;
        for (auto& kv : imgs.as<sol::table>()) {
            if (kv.second.get_type() == sol::type::string)
                f.images.push_back(kv.second.as<std::string>());
        }
    }
    sol::object only = opts["only"];
    if (only.get_type() == sol::type::string)
        f.onlyPattern = only.as<std::string>();
    return f;
}

bool ImageAllowed(const DumpFilter& f, std::string_view imageName) {
    if (!f.useImages) return true;
    for (const auto& want : f.images)
        if (want == imageName) return true;
    return false;
}

bool ClassAllowed(const DumpFilter& f, std::string_view fullName) {
    if (f.onlyPattern.empty()) return true;
    return fullName.find(f.onlyPattern) != std::string_view::npos;  // plain find
}

// one class, Il2CppDumper-ish text
void DumpClassTo(std::ostream& os, const BNM::Class& cls, size_t& outLines) {
    Il2CppClass* k = cls.GetClass();
    if (!k) return;
    std::string full = ClassFullNameOf(cls);
    std::string img = k->image && k->image->name ? k->image->name : "?";
    os << "// " << img << ": " << full;
    if (k->parent && k->parent->name) {
        os << " : ";
        if (k->parent->namespaze && *k->parent->namespaze) os << k->parent->namespaze << '.';
        os << k->parent->name;
    }
    os << "\n";
    ++outLines;

    // fields (declared on this class)
    os << "// Fields\n";
    ++outLines;
    for (auto& fb : cls.GetFields(/*includeParent*/ false)) {
        il2cpp::FieldInfo* fi = fb._data;
        if (!fi || !fi->name) continue;
        bool isStatic = fi->type && (fi->type->attrs & mono::kFieldStatic);
        os << (isStatic ? "  static " : "  ")
           << TypeNameOf(fi->type) << " " << fi->name
           << " // @0x" << std::hex << fi->offset << std::dec << "\n";
        ++outLines;
    }
    // methods (declared on this class)
    os << "// Methods\n";
    ++outLines;
    uintptr_t base = il2cpp::ModuleBase();
    for (auto& mb : cls.GetMethods(/*includeParent*/ false)) {
        il2cpp::MethodInfo* mi = mb.GetInfo();
        if (!mi || !mi->name || !mi->methodPointer) continue;
        uintptr_t rva = base ? (uintptr_t) mi->methodPointer - base : 0;
        os << "  // RVA: 0x" << std::hex << rva << std::dec << " "
           << PrettySignature(mi) << "\n";
        ++outLines;
    }
    os << "\n";
    ++outLines;
}

// --------------------------------------------------------------------------
// Array building / element access
// --------------------------------------------------------------------------

// classify an element class for ReadFieldBySig/WriteFieldBySig reuse
bool ClassifyElement(Il2CppClass* element, ParamSig& out) {
    if (!element) return false;
    try {
        out = ClassifyType(&element->byval_arg, "array element");
        return true;
    } catch (...) {
        return false;
    }
}

sol::object BuildArray(sol::state_view lua, LuaClass& lc, sol::table tbl) {
    Il2CppClass* element = lc.c.GetClass();
    if (!element) throw std::runtime_error("dead class");
    if (!il2cpp::api.array_new)
        throw std::runtime_error("il2cpp_array_new is not exported by this game build");

    size_t n = tbl.size();
    Il2CppArray* arr = il2cpp::api.array_new(element, n ? n : 1);
    if (!arr) throw std::runtime_error("array allocation failed");

    size_t elemSize = ElementSizeOf(element);
    bool refElem = IsRefElement(element);
    ParamSig esig{};
    bool haveSig = ClassifyElement(element, esig);

    for (size_t i = 0; i < n; ++i) {
        sol::object v = tbl[i + 1];
        char* dst = ElementAddr(arr, i, elemSize);
        if (refElem) {
            // pointer-sized store (string/object/nil)
            void* p = nullptr;
            if (v.is<LuaObject>()) p = ObjectTarget(&v.as<LuaObject>());
            else if (v.get_type() == sol::type::string)
                p = il2cpp::NewString(v.as<std::string>());
            else if (v.get_type() == sol::type::nil) p = nullptr;
            else throw std::runtime_error("array element #" + std::to_string(i + 1) +
                                          ": expected object/string/nil");
            if (il2cpp::api.array_setref) {
                il2cpp::api.array_setref(arr, i, p);   // GC write barrier
            } else {
                memcpy(dst, &p, sizeof(void*));
            }
        } else {
            // value-type element (number / math / boxed struct)
            if (!haveSig)
                throw std::runtime_error("array element type cannot be marshalled");
            if (esig.k == Kind::Struct) {
                // boxed value type: copy the unboxed data
                if (!v.is<LuaObject>())
                    throw std::runtime_error("array element #" + std::to_string(i + 1) +
                                             ": expected a boxed " + esig.typeName);
                Il2CppObject* t = ObjectTarget(&v.as<LuaObject>());
                if (!t || t->klass != esig.structKlass)
                    throw std::runtime_error("array element #" + std::to_string(i + 1) +
                                             ": expected a boxed " + esig.typeName);
                void* data = il2cpp::api.object_unbox(t);
                if (data) memcpy(dst, data, esig.structSize);
            } else {
                std::string err;
                WriteFieldBySig(esig, dst, v, err);
                if (!err.empty()) throw std::runtime_error("array element #" +
                                                           std::to_string(i + 1) + ": " + err);
            }
        }
    }
    return MakeObject(lua, (Il2CppObject*) arr);
}

} // namespace

// ---------------------------------------------------------------------------
// Module open
// ---------------------------------------------------------------------------

void OpenIntrospection(sol::state& lua) {
    sol::table ic = lua.create_table("il2cpp");

    ic.set_function("assemblies", [](sol::this_state ts) {
        sol::state_view lua2(ts);
        sol::table t = lua2.create_table();
        for (auto& img : BNM::Image::GetImages()) {
            il2cpp::Il2CppImage* info = img.GetInfo();
            if (info && info->name) t.add(std::string(info->name));
        }
        return t;
    });

    ic.set_function("class_count", [](std::optional<std::string> image) -> size_t {
        if (image) {
            BNM::Image img(*image);
            if (!img.IsValid()) return 0;
            return img.GetClasses(true).size();
        }
        size_t total = 0;
        for (auto& img : BNM::Image::GetImages()) {
            il2cpp::Il2CppImage* info = img.GetInfo();
            if (info && info->name && IsSystemImage(info->name)) continue;
            total += img.GetClasses(true).size();
        }
        return total;
    });

    ic.set_function("classes", [](sol::this_state ts, const char* image) {
        sol::state_view lua2(ts);
        BNM::Image img(image);
        if (!img.IsValid())
            throw std::runtime_error(std::string("image not found: ") + image);
        sol::table t = lua2.create_table();
        for (auto& cls : img.GetClasses(/*includeInner*/ true))
            t.add(ClassFullNameOf(cls));
        return t;
    });

    ic.set_function("find_classes",
        [](sol::this_state ts, const char* pattern, sol::table opts) {
            sol::state_view lua2(ts);
            size_t limit = 100;
            std::string image;
            sol::object lim = opts["limit"];
            if (lim.get_type() == sol::type::number)
                limit = (size_t) lim.as<int>();
            if (limit == 0 || limit > 1000) limit = 1000;
            sol::object img = opts["image"];
            if (img.get_type() == sol::type::string) image = img.as<std::string>();

            sol::table t = lua2.create_table();
            size_t found = 0;
            for (auto& im : BNM::Image::GetImages()) {
                if (found >= limit) break;
                il2cpp::Il2CppImage* info = im.GetInfo();
                if (!info || !info->name) continue;
                if (!image.empty()) {
                    if (image != info->name) continue;
                } else if (IsSystemImage(info->name)) {
                    continue;
                }
                for (auto& cls : im.GetClasses(true)) {
                    if (found >= limit) break;
                    std::string full = ClassFullNameOf(cls);
                    // plain substring by default; set plain=false for Lua patterns?
                    // keep find() semantics: plain find (patterns surprise users here)
                    if (full.find(pattern) == std::string::npos) continue;
                    LuaClass lc{cls};
                    t.add(lc);
                    ++found;
                }
            }
            return t;
        });

    ic.set_function("dump",
        [](const char* path, sol::table opts) -> size_t {
            DumpFilter f = ParseDumpFilter(opts);
            std::ofstream os(path, std::ios::binary);
            if (!os) throw std::runtime_error(std::string("cannot open ") + path);
            os << "// UnityLua runtime dump (v" << ULE_VERSION << ")\n"
               << "// libil2cpp base: 0x" << std::hex << il2cpp::ModuleBase()
               << std::dec << "\n\n";
            size_t classes = 0, lines = 0;
            for (auto& im : BNM::Image::GetImages()) {
                il2cpp::Il2CppImage* info = im.GetInfo();
                if (!info || !info->name) continue;
                if (!ImageAllowed(f, info->name)) continue;
                os << "// ===== image: " << info->name
                   << " (" << im.GetClasses(true).size() << " classes) =====\n\n";
                for (auto& cls : im.GetClasses(true)) {
                    if (!ClassAllowed(f, ClassFullNameOf(cls))) continue;
                    DumpClassTo(os, cls, lines);
                    ++classes;
                }
            }
            LOGI("[il2cpp] dumped %zu classes to %s", classes, path);
            return classes;
        });

    ic.set_function("stubs",
        [](const char* path, sol::table opts) -> size_t {
            DumpFilter f = ParseDumpFilter(opts);
            std::ofstream os(path, std::ios::binary);
            if (!os) throw std::runtime_error(std::string("cannot open ") + path);
            os << "---@diagnostic disable\n"
               << "-- UnityLua EmmyLua/LuaLS stubs generated from RUNTIME metadata\n"
               << "-- (v" << ULE_VERSION << "; regenerate after game updates)\n"
               << "-- Each game class is exposed as a typed LuaClass global:\n"
               << "--   local cls = PlayerController\n"
               << "--   local m = cls:method(\"Move\")\n\n";
            size_t count = 0;
            for (auto& im : BNM::Image::GetImages()) {
                il2cpp::Il2CppImage* info = im.GetInfo();
                if (!info || !info->name) continue;
                if (!ImageAllowed(f, info->name)) continue;
                if (IsSystemImage(info->name) && !f.useImages) continue;
                for (auto& cls : im.GetClasses(true)) {
                    std::string full = ClassFullNameOf(cls);
                    if (!ClassAllowed(f, full)) continue;
                    // Lua identifier: last name segment, digits prefixed
                    std::string ident = full;
                    size_t dot = ident.find_last_of('.');
                    if (dot != std::string::npos) ident = ident.substr(dot + 1);
                    if (ident.empty() || !(isalpha((unsigned char) ident[0]) || ident[0] == '_'))
                        continue;
                    os << "---@type LuaClass\n"
                       << "-- " << full << " [" << info->name << "]\n";
                    for (auto& fb : cls.GetFields(false)) {
                        il2cpp::FieldInfo* fi = fb._data;
                        if (!fi || !fi->name) continue;
                        os << "-- field " << TypeNameOf(fi->type) << " "
                           << fi->name << " @0x" << std::hex
                           << (fi ? fi->offset : 0) << std::dec << "\n";
                    }
                    for (auto& mb : cls.GetMethods(false)) {
                        il2cpp::MethodInfo* mi = mb.GetInfo();
                        if (!mi || !mi->name) continue;
                        os << "-- method " << PrettySignature(mi) << "\n";
                    }
                    os << ident << " = class(\"" << full << "\")\n\n";
                    ++count;
                }
            }
            LOGI("[il2cpp] wrote %zu class stubs to %s", count, path);
            return count;
        });

    ic.set_function("array", [](sol::this_state ts, LuaClass& lc, sol::table tbl) {
        return BuildArray(sol::state_view(ts), lc, tbl);
    });

    ic.set_function("typeof", [](sol::this_state ts, sol::object clsOrName) -> sol::object {
        sol::state_view lua2(ts);
        Il2CppClass* k = nullptr;
        if (clsOrName.is<LuaClass>()) {
            k = clsOrName.as<LuaClass>().c.GetClass();
        } else if (clsOrName.get_type() == sol::type::string) {
            std::string full = clsOrName.as<std::string>();
            auto dot = full.find_last_of('.');
            BNM::Class c(dot == std::string::npos ? "" : full.substr(0, dot),
                         dot == std::string::npos ? full : full.substr(dot + 1));
            k = c.GetClass();
        }
        if (!k) throw std::runtime_error("unknown class for typeof()");
        if (!il2cpp::api.type_get_object)
            throw std::runtime_error("il2cpp_type_get_object unavailable");
        return MakeObject(lua2, il2cpp::api.type_get_object(&k->byval_arg));
    });

    ic.set_function("base_address", []() -> sol::object {
        uintptr_t base = il2cpp::ModuleBase();
        return base ? sol::make_object(EngineLua(), (lua_Integer) base) : sol::lua_nil;
    });
    ic.set_function("rva_to_address", [](lua_Integer rva) -> sol::object {
        uintptr_t a = il2cpp::AddressFromRva((uintptr_t) rva);
        return a ? sol::make_object(EngineLua(), (lua_Integer) a) : sol::lua_nil;
    });

    // ---- LuaClass extensions -----------------------------------------------
    sol::usertype<LuaClass> clsType = lua["Class"];

    clsType.set_function("dump", [](LuaClass& lc) {
        std::ostringstream os;
        size_t lines = 0;
        DumpClassTo(os, lc.c, lines);
        return os.str();
    });
    clsType.set_function("dump_to", [](LuaClass& lc, const char* path) -> size_t {
        std::ofstream os(path, std::ios::binary);
        if (!os) throw std::runtime_error(std::string("cannot open ") + path);
        size_t lines = 0;
        DumpClassTo(os, lc.c, lines);
        return lines;
    });
    clsType.set_function("methods_detail", [](sol::this_state ts, LuaClass& lc) {
        sol::state_view lua2(ts);
        sol::table t = lua2.create_table();
        uintptr_t base = il2cpp::ModuleBase();
        for (auto& mb : lc.c.GetMethods(/*includeParent*/ false)) {
            il2cpp::MethodInfo* mi = mb.GetInfo();
            if (!mi || !mi->name) continue;
            sol::table row = lua2.create_table();
            row["name"] = mi->name;
            row["signature"] = PrettySignature(mi);
            row["static"] = (mi->flags & mono::kMethodStatic) != 0;
            row["param_count"] = (int) mi->parameters_count;
            row["address"] = (lua_Integer)(uintptr_t) mi->methodPointer;
            row["rva"] = base ? (lua_Integer)((uintptr_t) mi->methodPointer - base)
                              : (lua_Integer) 0;
            t.add(row);
        }
        return t;
    });
    clsType.set_function("fields_detail", [](sol::this_state ts, LuaClass& lc) {
        sol::state_view lua2(ts);
        sol::table t = lua2.create_table();
        for (auto& fb : lc.c.GetFields(/*includeParent*/ false)) {
            il2cpp::FieldInfo* fi = fb._data;
            if (!fi || !fi->name) continue;
            sol::table row = lua2.create_table();
            row["name"] = fi->name;
            row["type"] = TypeNameOf(fi->type);
            row["offset"] = (lua_Integer) fi->offset;
            row["static"] = fi->type && (fi->type->attrs & mono::kFieldStatic) ? true : false;
            t.add(row);
        }
        return t;
    });

    // ---- LuaMethod extensions ----------------------------------------------
    sol::usertype<LuaMethod> mType = lua["Method"];
    mType.set_function("rva", [](LuaMethod& lm) -> lua_Integer {
        uintptr_t base = il2cpp::ModuleBase();
        return base && lm.m.GetInfo()
                   ? (lua_Integer)((uintptr_t) lm.m.GetInfo()->methodPointer - base)
                   : (lua_Integer) 0;
    });
    mType.set_function("address", [](LuaMethod& lm) -> lua_Integer {
        return (lua_Integer)(uintptr_t) lm.m.GetInfo()->methodPointer;
    });
    mType.set_function("info", [](sol::this_state ts, LuaMethod& lm) {
        sol::state_view lua2(ts);
        sol::table t = lua2.create_table();
        uintptr_t base = il2cpp::ModuleBase();
        t["signature"] = PrettySignature(lm.m.GetInfo());
        t["rva"] = base ? (lua_Integer)((uintptr_t) lm.m.GetInfo()->methodPointer - base) : 0;
        t["address"] = (lua_Integer)(uintptr_t) lm.m.GetInfo()->methodPointer;
        t["static"] = (lm.m.GetInfo()->flags & mono::kMethodStatic) != 0;
        t["param_count"] = (int) lm.m.GetInfo()->parameters_count;
        return t;
    });

    // ---- LuaObject array helpers -------------------------------------------
    sol::usertype<LuaObject> objType = lua["Object"];
    objType.set_function("is_array", [](LuaObject* lo) {
        Il2CppObject* t = ObjectTarget(lo);
        return t && t->klass && t->klass->element_class != nullptr;
    });
    objType.set_function("array_length", [](LuaObject* lo) -> sol::object {
        Il2CppObject* t = ObjectTarget(lo);
        if (!t || !t->klass || !t->klass->element_class) return sol::lua_nil;
        auto* arr = (Il2CppArray*) t;
        return sol::make_object(EngineLua(), (lua_Integer) arr->max_length);
    });
    objType.set_function("array_get", [](sol::this_state ts, LuaObject* lo,
                                         lua_Integer i) -> sol::object {
        sol::state_view lua2(ts);
        Il2CppObject* t = ObjectTarget(lo);
        if (!t || !t->klass || !t->klass->element_class)
            throw std::runtime_error("object is not an array");
        auto* arr = (Il2CppArray*) t;
        if (i < 1 || (size_t) i > (size_t) arr->max_length)
            throw std::runtime_error("array index out of range");
        Il2CppClass* element = t->klass->element_class;
        size_t elemSize = ElementSizeOf(element);
        char* src = ElementAddr(arr, (size_t) i - 1, elemSize);
        ParamSig esig{};
        if (!ClassifyElement(element, esig))
            throw std::runtime_error("array element type cannot be read");
        return ReadFieldBySig(lua2, esig, src);
    });
    objType.set_function("array_set", [](LuaObject* lo, lua_Integer i, sol::object v) {
        Il2CppObject* t = ObjectTarget(lo);
        if (!t || !t->klass || !t->klass->element_class)
            throw std::runtime_error("object is not an array");
        auto* arr = (Il2CppArray*) t;
        if (i < 1 || (size_t) i > (size_t) arr->max_length)
            throw std::runtime_error("array index out of range");
        Il2CppClass* element = t->klass->element_class;
        size_t elemSize = ElementSizeOf(element);
        char* dst = ElementAddr(arr, (size_t) i - 1, elemSize);
        if (IsRefElement(element)) {
            void* p = nullptr;
            if (v.is<LuaObject>()) p = ObjectTarget(&v.as<LuaObject>());
            else if (v.get_type() == sol::type::string)
                p = il2cpp::NewString(v.as<std::string>());
            else if (v.get_type() == sol::type::nil) p = nullptr;
            else throw std::runtime_error("expected object/string/nil");
            if (il2cpp::api.array_setref) {
                il2cpp::api.array_setref(arr, (size_t) i - 1, p);
            } else {
                memcpy(dst, &p, sizeof(void*));
            }
            return;
        }
        ParamSig esig{};
        if (!ClassifyElement(element, esig))
            throw std::runtime_error("array element type cannot be written");
        if (esig.k == Kind::Struct) {
            if (!v.is<LuaObject>())
                throw std::runtime_error("expected a boxed " + esig.typeName);
            Il2CppObject* bo = ObjectTarget(&v.as<LuaObject>());
            if (!bo || bo->klass != esig.structKlass)
                throw std::runtime_error("expected a boxed " + esig.typeName);
            void* data = il2cpp::api.object_unbox(bo);
            if (data) memcpy(dst, data, esig.structSize);
            return;
        }
        std::string err;
        WriteFieldBySig(esig, dst, v, err);
        if (!err.empty()) throw std::runtime_error(err);
    });
}

} // namespace ule::bindings
