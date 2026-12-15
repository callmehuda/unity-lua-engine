cmake_minimum_required(VERSION 3.22)

project(UnityLua
    VERSION 1.0.0
    DESCRIPTION "Universal Lua scripting engine for Unity IL2CPP Android games"
    LANGUAGES C CXX ASM)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
# il2cpp runtime-struct compatibility target (selects BNM's header set):
#   231 -> Unity 2022.2 / 2022.3 / 2023.x / 6000.x   (default)
#   213 -> Unity 2021.3.x
#   203 -> Unity 2019.4 / 2020.x
#   184 -> Unity 2018.1 - 2018.4
set(ULE_UNITY_VER "231" CACHE STRING "BNM il2cpp header target (Unity version era)")
set(ULE_UNITY_PATCH_VER "32" CACHE STRING "BNM UNITY_PATCH_VER (special cases only)")

option(ULE_BNM_LOGS "Route BNM error/debug logs to logcat" ON)
option(ULE_BUILD_EXAMPLES "Install example scripts" ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type" FORCE)
endif()

if(ANDROID)
    message(STATUS "[UnityLua] ANDROID_ABI   : ${ANDROID_ABI}")
    message(STATUS "[UnityLua] ANDROID_PLATFORM: ${ANDROID_PLATFORM}")
    message(STATUS "[UnityLua] UNITY_VER     : ${ULE_UNITY_VER}")
endif()

# ---------------------------------------------------------------------------
# Dependencies (BNM-Android, Dobby, Lua 5.4, sol2) - fetched & pinned
# ---------------------------------------------------------------------------
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/deps.cmake)

# ---------------------------------------------------------------------------
# Engine library
# ---------------------------------------------------------------------------
add_library(unitylua SHARED
    # support layer
    src/support/types.hpp
    src/support/il2cpp_api.hpp
    src/support/il2cpp_api.cpp
    src/support/signature.hpp
    src/support/signature.cpp
    src/support/bridges.hpp
    src/support/bridges_grid.hpp
    src/support/bridges_core.cpp
    src/support/bridges_void.cpp
    src/support/bridges_int.cpp
    src/support/bridges_float.cpp
    src/support/bridges_double.cpp
    src/support/bridges_v2.cpp
    src/support/bridges_v3.cpp
    src/support/bridges_v4.cpp
    # engine core
    src/engine/engine.hpp
    src/engine/engine.cpp
    src/engine/entry.cpp
    # lua bindings
    src/bindings/bindings.hpp
    src/bindings/log_binding.cpp
    src/bindings/reflection.cpp
    src/bindings/math_types.cpp
    src/bindings/unity.cpp
    src/bindings/hooking.cpp
)

set_target_properties(unitylua PROPERTIES
    OUTPUT_NAME "unitylua"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES
)

target_compile_definitions(unitylua PRIVATE
    ULE_VERSION="${PROJECT_VERSION}"
)

target_include_directories(unitylua PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/support
)

target_link_libraries(unitylua PRIVATE
    BNM
    dobby_static
    lua_static
    sol2
    log
)

# 16 KB page-size alignment (required for Android 15+ devices, harmless below)
target_link_options(unitylua PRIVATE -Wl,-z,max-page-size=16384)

# ---------------------------------------------------------------------------
# Per-ABI / per-TU tuning
# ---------------------------------------------------------------------------
if(ANDROID)
    if(ANDROID_ABI STREQUAL "armeabi-v7a")
        # The whole library is built in ARM mode on 32-bit:
        #  * hook stubs are hand-assembled ARM-mode thunks
        #  * avoids Thumb interworking surprises at bridge boundaries
        set_target_properties(unitylua PROPERTIES ANDROID_ARM_MODE arm)
        target_compile_options(unitylua PRIVATE -marm)
    endif()

    if(ANDROID_ABI STREQUAL "arm64-v8a")
        # Keep frame pointers off in the bridge TU path; stubs rely on x16 being
        # untouched by bridge prologues (verified by scripts/check_bridges.py).
        target_compile_options(unitylua PRIVATE -fno-stack-protector)
    endif()
endif()

# Bridge template TUs: size-optimized + machine outliner (thousands of
# near-identical instantiations), no exceptions/RTTI/unwind tables.
set(BRIDGE_TUS
    src/support/bridges_core.cpp
    src/support/bridges_void.cpp
    src/support/bridges_int.cpp
    src/support/bridges_float.cpp
    src/support/bridges_double.cpp
    src/support/bridges_v2.cpp
    src/support/bridges_v3.cpp
    src/support/bridges_v4.cpp)
foreach(TU IN LISTS BRIDGE_TUS)
    set_source_files_properties(${TU} PROPERTIES
        COMPILE_OPTIONS "-Oz;-fno-exceptions;-fno-rtti;-fno-asynchronous-unwind-tables;-ffunction-sections;-fdata-sections;-mllvm;-enable-machine-outliner")
endforeach()

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
# The NDK toolchain injects -g even for Release; strip debug info from the
# shipped .so (symbol table stays for crash symbolication).
if(CMAKE_STRIP)
    add_custom_command(TARGET unitylua POST_BUILD
        COMMAND ${CMAKE_STRIP} --strip-debug $<TARGET_FILE:unitylua>)
endif()

install(TARGETS unitylua LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
