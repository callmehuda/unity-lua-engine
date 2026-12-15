# ---------------------------------------------------------------------------
# UnityLua dependencies - all pinned for reproducible builds
#   BNM-Android : runtime IL2CPP reflection (MIT)          @ 5029287 (v2.5.2)
#   GlossHook   : inline hooking engine (MIT)              @ master (prebuilt)
#   Lua         : 5.4.9 scripting runtime (MIT)            @ v5.4.9
#   sol2        : C++17/20 Lua bindings (MIT)              @ v3.5.0
#   libffi      : 3.4.7 dynamic FFI closures (MIT)         @ 3.4.7 (tarball)
#                 built through cmake/libffi.cmake with the Android closure
#                 patches vendored in cmake/libffi-android/
# ---------------------------------------------------------------------------
include(FetchContent)

set(FETCHCONTENT_QUIET OFF)

# ------------------------- Lua 5.4 (static lib) ----------------------------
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
    # plain ANSI/ISO C build: bionic (API 21) does not declare fseeko/ftello
    # that LUA_USE_POSIX would pull in
    if(ANDROID)
        target_compile_options(lua_static PRIVATE -fvisibility=hidden)
    endif()
endif()

# ------------------------- sol2 (header-only) ------------------------------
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

# ------------------------- GlossHook (inline hooks) ------------------------
# Ships prebuilt static libs (ARM + ARM64) and a C header; no build needed.
# Pinned by commit for reproducibility.
set(GLOSSHOOK_TAG "0647fc80f919ac6a4fcc3c91a99254789ceab29d" CACHE STRING "GlossHook pin")
FetchContent_Declare(gloshook
    GIT_REPOSITORY https://github.com/XMDS/GlossHook.git
    GIT_TAG        ${GLOSSHOOK_TAG}
    GIT_SHALLOW    TRUE
)
FetchContent_GetProperties(gloshook)
if(NOT gloshook_POPULATED)
    FetchContent_Populate(gloshook)
    if(ANDROID_ABI STREQUAL "arm64-v8a")
        set(GLOSSHOOK_LIBDIR ${gloshook_SOURCE_DIR}/GlossHook/lib/ARM64)
    elseif(ANDROID_ABI STREQUAL "armeabi-v7a")
        set(GLOSSHOOK_LIBDIR ${gloshook_SOURCE_DIR}/GlossHook/lib/ARM)
    else()
        message(FATAL_ERROR "GlossHook supports arm64-v8a / armeabi-v7a only (got ${ANDROID_ABI})")
    endif()
    add_library(gloshook_static STATIC IMPORTED GLOBAL)
    set_target_properties(gloshook_static PROPERTIES
        IMPORTED_LOCATION ${GLOSSHOOK_LIBDIR}/libGlossHook.a)
    # interface include for consumers (BNM GlobalSettings + ffi_bridge)
    add_library(gloshook_headers INTERFACE)
    target_include_directories(gloshook_headers INTERFACE ${gloshook_SOURCE_DIR}/GlossHook/include)
    target_link_libraries(gloshook_headers INTERFACE gloshook_static log)
endif()

# ------------------------- libffi (dynamic FFI closures) -------------------
include(${CMAKE_CURRENT_LIST_DIR}/libffi.cmake)

# ------------------------- BNM-Android (reflection) ------------------------
# BNM ships a UserSettings/GlobalSettings.hpp that MUST be customised with the
# hooking backend + Unity target version before it compiles. We overwrite it at
# configure time from our template (GlossHook backend).
FetchContent_Declare(bnm
    GIT_REPOSITORY https://github.com/ByNameModding/BNM-Android.git
    GIT_TAG        502928771983d29e37f28c78f28823dfb775a3aa
)
FetchContent_GetProperties(bnm)
if(NOT bnm_POPULATED)
    FetchContent_Populate(bnm)
    if(ULE_BNM_LOGS)
        # BNM_LOG_ERR(...) calls reference DBG_BNM_MSG_* strings that only
        # exist when BNM_DEBUG is defined, so the debug strings come along.
        set(ULE_BNM_LOGS_BLOCK "\
#define BNM_DEBUG
#define BNM_INFO
#define BNM_ERROR
#define BNM_WARNING
#define BNM_ALLOW_STR_METHODS
#define BNM_LOG_INFO(...) ((void)__android_log_print(ANDROID_LOG_INFO, BNM_TAG, __VA_ARGS__))
#define BNM_LOG_ERR(...) ((void)__android_log_print(ANDROID_LOG_ERROR, BNM_TAG, __VA_ARGS__))
#define BNM_LOG_ERR_IF(condition, ...) if (condition) ((void)__android_log_print(ANDROID_LOG_ERROR, BNM_TAG, __VA_ARGS__))
#define BNM_LOG_WARN(...) ((void)__android_log_print(ANDROID_LOG_WARN, BNM_TAG, __VA_ARGS__))
#define BNM_LOG_WARN_IF(condition, ...) if (condition) ((void)__android_log_print(ANDROID_LOG_WARN, BNM_TAG, __VA_ARGS__))")
    else()
        set(ULE_BNM_LOGS_BLOCK "\
#define BNM_LOG_INFO(...) ((void)0)
#define BNM_LOG_ERR(...) ((void)0)
#define BNM_LOG_ERR_IF(condition, ...) ((void)0)
#define BNM_LOG_WARN(...) ((void)0)
#define BNM_LOG_WARN_IF(condition, ...) ((void)0)")
    endif()
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/BNM_GlobalSettings.hpp.in
        ${bnm_SOURCE_DIR}/include/BNM/UserSettings/GlobalSettings.hpp
        @ONLY)
    add_subdirectory(${bnm_SOURCE_DIR} ${bnm_BINARY_DIR})
    # BNM's patched settings hook into GlossHook, so it needs its headers
    target_link_libraries(BNM PUBLIC gloshook_headers)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(BNM PRIVATE -Wno-unused-variable -Wno-unused-parameter)
    endif()
endif()
