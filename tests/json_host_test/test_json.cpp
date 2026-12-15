// ---------------------------------------------------------------------------
// Host unit test for the UnityLua json core (see the CMakeLists comment).
// ---------------------------------------------------------------------------
#include <sol/sol.hpp>

#include <cstdio>
#include <cstring>
#include <string>

#include "json_core.hpp"

static int g_failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            ++g_failures;                                                    \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                    \
    } while (0)

using ule::json::Decode;
using ule::json::Encode;

int main() {
    sol::state lua;
    lua.open_libraries(sol::lib::base, sol::lib::string, sol::lib::math);

    // the module entry installs json.encode/decode/null (engine behaviour)
    ule::json::Open(lua);

    // ---- encode basics
    {
        std::string out, err;
        lua.script("t = {1, 2, 3}");
        CHECK(Encode(lua["t"], out, err));
        CHECK(out == "[1,2,3]");
    }
    {
        std::string out, err;
        lua.script("t = { name = 'unity\"lua\\n', ok = true, n = 42, f = 0.5 }");
        CHECK(Encode(lua["t"], out, err));
        // keys sorted: f, n, name, ok
        CHECK(out == "{\"f\":0.5,\"n\":42,\"name\":\"unity\\\"lua\\n\",\"ok\":true}");
    }
    {
        std::string out, err;
        CHECK(!Encode(lua["print"], out, err));          // functions rejected
        CHECK(!err.empty());
    }

    // ---- decode + round-trip
    {
        std::string err;
        sol::object nullMarker = lua["json"]["null"];
        sol::object v = Decode(lua, nullMarker,
                               "{\"a\":[1,null,3],\"b\":\"x\\u00e9\",\"c\":-2.5e2}", err);
        CHECK(err.empty());
        sol::table t = v;
        sol::object b = t["b"];
        CHECK(b.get_type() == sol::type::string);
        CHECK(b.as<std::string>() == "x\xc3\xa9");   // UTF-8 for U+00E9
        sol::object aObj = t["a"];
        sol::table a = aObj;
        sol::object e1 = a[1];
        CHECK(e1.as<lua_Integer>() == 1);
        sol::object e2 = a[2];
        CHECK(e2 == lua["json"]["null"]);   // sentinel preserved in arrays
        CHECK(e2.get_type() == sol::type::table);
        sol::object e3 = a[3];
        CHECK(e3.as<lua_Integer>() == 3);
        sol::object c = t["c"];
        CHECK(c.as<double>() == -250.0);
        // object null drops the key
        sol::object d = Decode(lua, nullMarker, "{\"k\":null,\"j\":1}", err);
        sol::table dt = d;
        sol::object j = dt["j"];
        CHECK(j.as<lua_Integer>() == 1);
        sol::object k = dt["k"];
        CHECK(k.get_type() == sol::type::lua_nil);
    }
    {
        // integers stay integers; floats round-trip
        std::string err;
        sol::object nullMarker = lua["json"]["null"];
        sol::object v = Decode(lua, nullMarker, "[1, 2.0, 1e3, 0.1]", err);
        sol::table t = v;

        sol::object n1 = t[1];
        CHECK(n1.is<lua_Integer>());
        CHECK(n1.as<lua_Integer>() == 1);
        sol::object n2 = t[2];
        CHECK(n2.as<double>() == 2.0);
        sol::object n3 = t[3];
        CHECK(n3.as<double>() == 1000.0);
        sol::object n4 = t[4];
        CHECK(n4.as<double>() == 0.1);   // within double precision
        std::string out;
        CHECK(Encode(t, out, err));
        CHECK(out == "[1,2,1000,0.1]");
    }

    // ---- errors
    {
        std::string err;
        sol::object nullMarker = lua["json"]["null"];
        CHECK(Decode(lua, nullMarker, "{bad", err).get_type() == sol::type::lua_nil);
        CHECK(!err.empty());
        err.clear();
        CHECK(Decode(lua, nullMarker, "[1] trailing", err).get_type() == sol::type::lua_nil);
        CHECK(!err.empty());
        err.clear();
        CHECK(Decode(lua, nullMarker, "", err).get_type() == sol::type::lua_nil);
        CHECK(!err.empty());
    }

    // ---- nested + depth
    {
        std::string err;
        sol::object nullMarker = lua["json"]["null"];
        sol::object v = Decode(lua, nullMarker,
            "{\"menu\":{\"items\":[{\"id\":\"open\"},{\"id\":\"close\"}]}}", err);
        CHECK(err.empty());
        sol::object menuObj = v;
        sol::table menu = menuObj;
        sol::object itemsObj = menu["menu"]["items"];
        sol::table items = itemsObj;
        CHECK(items.size() == 2);
        sol::object id2 = items[2]["id"];
        CHECK(id2.as<std::string>() == "close");
        std::string out;
        CHECK(Encode(v, out, err));
        sol::object again = Decode(lua, nullMarker, out, err);
        CHECK(err.empty());
        sol::object againItems = again.as<sol::table>()["menu"]["items"];
        CHECK(againItems.as<sol::table>().size() == 2);
    }
    {
        // depth guard: 120-deep nested arrays must fail (max 100)
        std::string deep = "[";
        for (int i = 0; i < 120; ++i) deep += '[';
        for (int i = 0; i < 120; ++i) deep += ']';
        deep += ']';
        std::string err;
        sol::object nullMarker = lua["json"]["null"];
        CHECK(Decode(lua, nullMarker, deep, err).get_type() == sol::type::lua_nil);
        CHECK(!err.empty());
    }

    // ---- Lua-level
    {
        lua.script(R"(
            local enc = json.encode({ values = {1, 2, 3}, label = "demo" })
            assert(enc == '{"label":"demo","values":[1,2,3]}', tostring(enc))
        )");
        lua.script(R"(
            local v, err = json.decode('{"port": 8080, "on": true}')
            assert(err == nil, tostring(err))
            assert(v.port == 8080 and v.on == true)
            local arr = json.decode('[1, null, 3]')
            assert(#arr == 3, "array length must survive nulls")
            assert(arr[2] == json.null, "nulls keep the sentinel")
            local bad, why = json.decode('oops')
            assert(bad == nil and why ~= nil)
        )");
    }

    if (g_failures == 0) printf("ALL JSON TESTS PASSED\n");
    return g_failures == 0 ? 0 : 1;
}
