# ---------------------------------------------------------------------------
# Host (x86_64 Linux) unit test for the UnityLua json module.
#
# Compiles the SAME json core the Android build uses (src/bindings/
# json_core.cpp) against host lua + sol2, then round-trips values through
# Encode/Decode and checks the documented corner cases (null sentinel in
# arrays, dropped nulls in objects, escapes, depth guard, number forms).
# ---------------------------------------------------------------------------
cmake_minimum_required(VERSION 3.16)
project(ule_json_host_test C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)

# ---- lua 5.4 (same source the engine links) --------------------------------
FetchContent_Declare(lua
    GIT_REPOSITORY https://github.com/lua/lua.git
    GIT_TAG        v5.4.9
    GIT_SHALLOW    TRUE
)
FetchContent_GetProperties(lua)
if(NOT lua_POPULATED)
    FetchContent_Populate(lua)
    file(GLOB LUA_ALL_C ${lua_SOURCE_DIR}/*.c)
    list(FILTER LUA_ALL_C EXCLUDE REGEX ".*/(lua|luac|onelua|tests)\\.c$")
    add_library(lua_static STATIC ${LUA_ALL_C})
    target_include_directories(lua_static PUBLIC ${lua_SOURCE_DIR})
    target_compile_options(lua_static PRIVATE -w -O2)
endif()

# ---- sol2 (header-only) -----------------------------------------------------
FetchContent_Declare(sol2
    GIT_REPOSITORY https://github.com/ThePhD/sol2.git
    GIT_TAG        v3.5.0
    GIT_SHALLOW    TRUE
)
FetchContent_GetProperties(sol2)
if(NOT sol2_POPULATED)
    FetchContent_Populate(sol2)
    add_library(sol2 INTERFACE)
    target_include_directories(sol2 INTERFACE ${sol2_SOURCE_DIR}/include)
    target_compile_definitions(sol2 INTERFACE SOL_ALL_SAFETIES_ON=1)
    target_link_libraries(sol2 INTERFACE lua_static)
endif()

add_executable(json_host_test
    test_json.cpp
    ${CMAKE_CURRENT_LIST_DIR}/../../src/bindings/json_core.cpp)
target_include_directories(json_host_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../../src/bindings)
target_link_libraries(json_host_test PRIVATE sol2)
