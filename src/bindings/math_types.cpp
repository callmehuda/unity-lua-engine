// ---------------------------------------------------------------------------
// Unity math value types as Lua userdatas: Vector2, Vector3, Vector4,
// Quaternion, Color. Pure Lua-side math (no il2cpp round-trips).
// ---------------------------------------------------------------------------
#include "bindings.hpp"

#include <cmath>
#include <cstdio>

namespace ule::bindings {

// clang + libc++ (NDK r26+) rejects sol2's member-object-pointer usertype
// bindings, so member fields go through property lambdas.
#define ULE_PROP(T, field) \
    sol::property([](const T& v) { return v.field; }, \
                  [](T& v, float val) { v.field = val; })

// The usertypes are registered over ule::V2/V3/V4/QuaternionQ/ColorC so the
// bridge layer can hand out math values with zero copies.

sol::object MakeV2(sol::state_view lua, const V2& v) {
    return sol::make_object(lua, v);
}
sol::object MakeV3(sol::state_view lua, const V3& v) {
    return sol::make_object(lua, v);
}
sol::object MakeV4(sol::state_view lua, const V4& v, std::string_view typeName) {
    // V4-kind covers Vector4 / Quaternion / Color / Rect - construct the Lua
    // type that matches the il2cpp type name.
    if (typeName.find("Quaternion") != std::string_view::npos) {
        QuaternionQ q{v.x, v.y, v.z, v.w};
        return sol::make_object(lua, q);
    }
    if (typeName.find("Color") != std::string_view::npos) {
        ColorC c{v.x, v.y, v.z, v.w};
        return sol::make_object(lua, c);
    }
    return sol::make_object(lua, v);
}

void OpenMath(sol::state& lua) {
    // ---- Vector2 ----------------------------------------------------------
    {
        auto t = lua.new_usertype<V2>(
            "Vector2",
            sol::constructors<V2(), V2(float, float)>());
        t["x"] = ULE_PROP(V2, x);
        t["y"] = ULE_PROP(V2, y);
        t.set_function(sol::meta_function::addition,
            [](const V2& a, const V2& b) { return V2{a.x + b.x, a.y + b.y}; });
        t.set_function(sol::meta_function::subtraction,
            [](const V2& a, const V2& b) { return V2{a.x - b.x, a.y - b.y}; });
        t.set_function(sol::meta_function::multiplication,
            sol::overload(
                [](const V2& a, float s) { return V2{a.x * s, a.y * s}; },
                [](float s, const V2& a) { return V2{a.x * s, a.y * s}; }));
        t.set_function(sol::meta_function::division,
            [](const V2& a, float s) { return V2{a.x / s, a.y / s}; });
        t.set_function(sol::meta_function::unary_minus,
            [](const V2& a) { return V2{-a.x, -a.y}; });
        t.set_function(sol::meta_function::equal_to,
            [](const V2& a, const V2& b) {
                return a.x == b.x && a.y == b.y;
            });
        t.set_function(sol::meta_function::to_string,
            [](const V2& a) {
                char b[96];
                snprintf(b, sizeof(b), "(%.3f, %.3f)", a.x, a.y);
                return std::string(b);
            });
        t.set_function("length", [](const V2& a) { return sqrtf(a.x * a.x + a.y * a.y); });
        t.set_function("sqr_length", [](const V2& a) { return a.x * a.x + a.y * a.y; });
        t.set_function("normalized", [](const V2& a) {
            float l = sqrtf(a.x * a.x + a.y * a.y);
            return l > 0 ? V2{a.x / l, a.y / l} : V2{};
        });
        t["dot"] = [](const V2& a, const V2& b) { return a.x * b.x + a.y * b.y; };
        t["distance"] = [](const V2& a, const V2& b) {
            return sqrtf((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y));
        };
        t["lerp"] = [](const V2& a, const V2& b, float t) {
            return V2{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
        };
        sol::table V2s = lua["Vector2"];
        V2s["zero"] = V2{0, 0};
        V2s["one"] = V2{1, 1};
        V2s["up"] = V2{0, 1};
        V2s["down"] = V2{0, -1};
        V2s["left"] = V2{-1, 0};
        V2s["right"] = V2{1, 0};
    }

    // ---- Vector3 ----------------------------------------------------------
    {
        auto t = lua.new_usertype<V3>(
            "Vector3",
            sol::constructors<V3(), V3(float, float, float)>());
        t["x"] = ULE_PROP(V3, x);
        t["y"] = ULE_PROP(V3, y);
        t["z"] = ULE_PROP(V3, z);
        t.set_function(sol::meta_function::addition,
            [](const V3& a, const V3& b) { return V3{a.x + b.x, a.y + b.y, a.z + b.z}; });
        t.set_function(sol::meta_function::subtraction,
            [](const V3& a, const V3& b) { return V3{a.x - b.x, a.y - b.y, a.z - b.z}; });
        t.set_function(sol::meta_function::multiplication,
            sol::overload(
                [](const V3& a, float s) { return V3{a.x * s, a.y * s, a.z * s}; },
                [](float s, const V3& a) { return V3{a.x * s, a.y * s, a.z * s}; }));
        t.set_function(sol::meta_function::division,
            [](const V3& a, float s) { return V3{a.x / s, a.y / s, a.z / s}; });
        t.set_function(sol::meta_function::unary_minus,
            [](const V3& a) { return V3{-a.x, -a.y, -a.z}; });
        t.set_function(sol::meta_function::equal_to,
            [](const V3& a, const V3& b) {
                return a.x == b.x && a.y == b.y && a.z == b.z;
            });
        t.set_function(sol::meta_function::to_string,
            [](const V3& a) {
                char b[128];
                snprintf(b, sizeof(b), "(%.3f, %.3f, %.3f)", a.x, a.y, a.z);
                return std::string(b);
            });
        t.set_function("length", [](const V3& a) {
            return sqrtf(a.x * a.x + a.y * a.y + a.z * a.z);
        });
        t.set_function("sqr_length", [](const V3& a) {
            return a.x * a.x + a.y * a.y + a.z * a.z;
        });
        t.set_function("normalized", [](const V3& a) {
            float l = sqrtf(a.x * a.x + a.y * a.y + a.z * a.z);
            return l > 0 ? V3{a.x / l, a.y / l, a.z / l} : V3{};
        });
        t["dot"] = [](const V3& a, const V3& b) {
            return a.x * b.x + a.y * b.y + a.z * b.z;
        };
        t["cross"] = [](const V3& a, const V3& b) {
            return V3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z,
                      a.x * b.y - a.y * b.x};
        };
        t["distance"] = [](const V3& a, const V3& b) {
            float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
            return sqrtf(dx * dx + dy * dy + dz * dz);
        };
        t["lerp"] = [](const V3& a, const V3& b, float t) {
            return V3{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                      a.z + (b.z - a.z) * t};
        };
        t["move_towards"] = [](const V3& a, const V3& b, float maxDelta) {
            V3 d{b.x - a.x, b.y - a.y, b.z - a.z};
            float l = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
            if (l <= maxDelta || l == 0) return b;
            return V3{a.x + d.x / l * maxDelta, a.y + d.y / l * maxDelta,
                      a.z + d.z / l * maxDelta};
        };
        sol::table V3s = lua["Vector3"];
        V3s["zero"] = V3{0, 0, 0};
        V3s["one"] = V3{1, 1, 1};
        V3s["up"] = V3{0, 1, 0};
        V3s["down"] = V3{0, -1, 0};
        V3s["left"] = V3{-1, 0, 0};
        V3s["right"] = V3{1, 0, 0};
        V3s["forward"] = V3{0, 0, 1};
        V3s["back"] = V3{0, 0, -1};
        V3s["positive_infinity"] = V3{INFINITY, INFINITY, INFINITY};
        V3s["negative_infinity"] = V3{-INFINITY, -INFINITY, -INFINITY};
    }

    // ---- Vector4 / Quaternion / Color (all V4-kind) ------------------------
    {
        auto t = lua.new_usertype<V4>(
            "Vector4",
            sol::constructors<V4(), V4(float, float, float, float)>());
        t["x"] = ULE_PROP(V4, x); t["y"] = ULE_PROP(V4, y);
        t["z"] = ULE_PROP(V4, z); t["w"] = ULE_PROP(V4, w);
        t.set_function(sol::meta_function::to_string,
            [](const V4& a) {
                char b[160];
                snprintf(b, sizeof(b), "(%.3f, %.3f, %.3f, %.3f)", a.x, a.y, a.z, a.w);
                return std::string(b);
            });
        t.set_function(sol::meta_function::addition,
            [](const V4& a, const V4& b) {
                return V4{a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w};
            });
        t.set_function(sol::meta_function::subtraction,
            [](const V4& a, const V4& b) {
                return V4{a.x - b.x, a.y - b.y, a.z - b.z, a.w - b.w};
            });
    }

    // Quaternion mirrors the V4 layout but is its own Lua type.
    {
        auto t = lua.new_usertype<QuaternionQ>(
            "Quaternion",
            sol::constructors<QuaternionQ(), QuaternionQ(float, float, float, float)>());
        t["x"] = ULE_PROP(QuaternionQ, x); t["y"] = ULE_PROP(QuaternionQ, y);
        t["z"] = ULE_PROP(QuaternionQ, z); t["w"] = ULE_PROP(QuaternionQ, w);
        t.set_function(sol::meta_function::to_string,
            [](const QuaternionQ& a) {
                char b[160];
                snprintf(b, sizeof(b), "(%.3f, %.3f, %.3f, %.3f)", a.x, a.y, a.z, a.w);
                return std::string(b);
            });
        t.set_function(sol::meta_function::multiplication,
            [](const QuaternionQ& a, const QuaternionQ& b) {
                return QuaternionQ{
                    a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
                    a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                    a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
                    a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
            });
        t.set_function("euler_angles", [](const QuaternionQ& q) {
            // standard quaternion -> euler (ZYX) like UnityEngine.Quaternion
            float sy = -2 * (q.y * q.z - q.w * q.x);
            bool gimbal = fabsf(sy) >= 0.99999f;
            V3 e;
            if (gimbal) {
                e.x = atan2f(-2 * (q.x * q.z - q.w * q.y), 1 - 2 * (q.y * q.y + q.x * q.x));
                e.y = copysignf((float) M_PI / 2, sy);
                e.z = 0;
            } else {
                e.x = atan2f(2 * (q.x * q.w - q.y * q.z), 1 - 2 * (q.x * q.x + q.y * q.y));
                e.y = asinf(sy);
                e.z = atan2f(2 * (q.y * q.w + q.x * q.z), 1 - 2 * (q.x * q.x + q.y * q.y));
            }
            e.x *= 180 / (float) M_PI; e.y *= 180 / (float) M_PI; e.z *= 180 / (float) M_PI;
            return e;
        });
        sol::table Q = lua["Quaternion"];
        Q["identity"] = QuaternionQ{0, 0, 0, 1};
        Q.set_function("euler", [](float x, float y, float z) {
            // UnityEngine.Quaternion.Euler (degrees, ZYX order)
            float cx = cosf(x * (float) M_PI / 360), sx = sinf(x * (float) M_PI / 360);
            float cy = cosf(y * (float) M_PI / 360), sy = sinf(y * (float) M_PI / 360);
            float cz = cosf(z * (float) M_PI / 360), sz = sinf(z * (float) M_PI / 360);
            QuaternionQ q{
                sx * cy * cz + cx * sy * sz,
                cx * sy * cz - sx * cy * sz,
                cx * cy * sz - sx * sy * cz,
                cx * cy * cz + sx * sy * sz};
            return q;
        });
        Q.set_function("angle_between", [](const QuaternionQ& a, const QuaternionQ& b) {
            float d = fabsf(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
            return 2 * acosf(fminf(1.0f, d)) * 180 / (float) M_PI;
        });
        Q.set_function("slerp", [](const QuaternionQ& a, const QuaternionQ& b, float t) {
            float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
            QuaternionQ bb = b;
            if (dot < 0) {
                bb.x = -bb.x; bb.y = -bb.y; bb.z = -bb.z; bb.w = -bb.w;
                dot = -dot;
            }
            if (dot > 0.9995f) {
                QuaternionQ r{a.x + t * (bb.x - a.x), a.y + t * (bb.y - a.y),
                              a.z + t * (bb.z - a.z), a.w + t * (bb.w - a.w)};
                float l = sqrtf(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
                r.x /= l; r.y /= l; r.z /= l; r.w /= l;
                return r;
            }
            float theta0 = acosf(dot), theta = theta0 * t;
            float s0 = cosf(theta) - dot * sinf(theta) / sinf(theta0);
            float s1 = sinf(theta) / sinf(theta0);
            return QuaternionQ{a.x * s0 + bb.x * s1, a.y * s0 + bb.y * s1,
                               a.z * s0 + bb.z * s1, a.w * s0 + bb.w * s1};
        });
    }

    // Color mirrors the V4 layout.
    {
        auto t = lua.new_usertype<ColorC>(
            "Color",
            sol::constructors<ColorC(), ColorC(float, float, float),
                              ColorC(float, float, float, float)>());
        t["r"] = ULE_PROP(ColorC, x); t["g"] = ULE_PROP(ColorC, y);
        t["b"] = ULE_PROP(ColorC, z); t["a"] = ULE_PROP(ColorC, w);
        t.set_function(sol::meta_function::to_string,
            [](const ColorC& c) {
                char b[160];
                snprintf(b, sizeof(b), "(r:%.3f g:%.3f b:%.3f a:%.3f)", c.x, c.y, c.z, c.w);
                return std::string(b);
            });
        t.set_function(sol::meta_function::multiplication,
            [](const ColorC& a, const ColorC& b) {
                return ColorC{a.x * b.x, a.y * b.y, a.z * b.z, a.w * b.w};
            });
        sol::table C = lua["Color"];
        C["white"] = ColorC{1, 1, 1, 1};
        C["black"] = ColorC{0, 0, 0, 1};
        C["red"] = ColorC{1, 0, 0, 1};
        C["green"] = ColorC{0, 1, 0, 1};
        C["blue"] = ColorC{0, 0, 1, 1};
        C["yellow"] = ColorC{1, 0.92f, 0.016f, 1};
        C["cyan"] = ColorC{0, 1, 1, 1};
        C["magenta"] = ColorC{1, 0, 1, 1};
        C["gray"] = ColorC{0.5f, 0.5f, 0.5f, 1};
        C["clear"] = ColorC{0, 0, 0, 0};
    }

    // vector shorthand constructors
    lua.set_function("vec2", [](float x, float y) { return V2{x, y}; });
    lua.set_function("vec3", [](float x, float y, float z) { return V3{x, y, z}; });
    lua.set_function("vec4", [](float x, float y, float z, float w) { return V4{x, y, z, w}; });
    lua.set_function("quat", [](float x, float y, float z, float w) {
        return QuaternionQ{x, y, z, w};
    });
}

#undef ULE_PROP
} // namespace ule::bindings
