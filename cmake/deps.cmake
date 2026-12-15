# ---------------------------------------------------------------------------
# UnityLua dependencies - all pinned for reproducible builds
#   BNM-Android : runtime IL2CPP reflection (MIT)          @ v2.5.2
#   Dobby       : inline hooking engine (Apache-2.0)       @ e9fe7fb (pre-refactor)
#   Lua         : 5.4.9 scripting runtime (MIT)            @ v5.4.9
#   sol2        : C++17/20 Lua bindings (MIT)              @ v3.5.0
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

# ------------------------- Dobby (inline hooks) ----------------------------
set(DOBBY_DEBUG              OFF CACHE BOOL "" FORCE)
set(DOBBY_BUILD_EXAMPLE      OFF CACHE BOOL "" FORCE)
set(DOBBY_BUILD_TEST         OFF CACHE BOOL "" FORCE)
set(NearBranch               ON  CACHE BOOL "" FORCE)
set(Plugin.SymbolResolver    ON  CACHE BOOL "" FORCE)
set(Plugin.ImportTableReplace OFF CACHE BOOL "" FORCE)
set(Plugin.Android.BionicLinkerUtil OFF CACHE BOOL "" FORCE)
set(Private.Obfuscation      OFF CACHE BOOL "" FORCE)

FetchContent_Declare(dobby
    GIT_REPOSITORY https://github.com/jmpews/Dobby.git
    GIT_TAG        e9fe7fbecae47a2287e761080f8b1133cc22e8fa
)
FetchContent_GetProperties(dobby)
if(NOT dobby_POPULATED)
    # Pinned to the last pre-refactor commit (2023-04): upstream master is
    # mid-refactor with inconsistent file names / APIs and does not build for
    # armeabi-v7a. This commit compiles cleanly for both ABIs with NDK r27.
    # API note: DobbyHook takes dobby_dummy_func_t (void(*)()) function
    # pointers, hence the casts in the BNM settings and in bridges_core.
    FetchContent_Populate(dobby)
    # Logger::Shared() is defined (not inline) in a shared header - newer
    # linkers reject the duplicate symbols at final link. Make it inline.
    set(DOBBY_LOGH ${dobby_SOURCE_DIR}/external/logging/logging/logging.h)
    file(READ ${DOBBY_LOGH} DOBBY_LOGH_TEXT)
    string(REPLACE "Logger *Logger::Shared() {" "inline Logger *Logger::Shared() {"
                   DOBBY_LOGH_TEXT "${DOBBY_LOGH_TEXT}")
    file(WRITE ${DOBBY_LOGH} "${DOBBY_LOGH_TEXT}")
    add_subdirectory(${dobby_SOURCE_DIR} ${dobby_BINARY_DIR} EXCLUDE_FROM_ALL)
endif()

# ------------------------- BNM-Android (reflection) ------------------------
# BNM ships a UserSettings/GlobalSettings.hpp that MUST be customised with the
# hooking backend + Unity target version before it compiles. We overwrite it at
# configure time from our template.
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
    # BNM's patched settings hook into Dobby, so it needs its headers
    target_include_directories(BNM SYSTEM PUBLIC ${dobby_SOURCE_DIR}/include)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(BNM PRIVATE -Wno-unused-variable -Wno-unused-parameter)
    endif()
endif()
