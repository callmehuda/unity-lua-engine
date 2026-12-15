# ---------------------------------------------------------------------------
# Host (x86_64 Linux) unit test for the UnityLua libffi bridge mechanics.
#
# Validates - without a device - the exact patterns ffi_bridge.cpp relies on:
#   * ffi_type structs synthesized with explicit size/alignment + sint8
#     filler elements for layout gaps (not re-layouted by ffi_prep_cif)
#   * closure -> bind function -> ffi_call(original, ret, avalue) forwarding
#   * argument write-back into the closure's slot array (sized writes)
#   * skip-original + return-override through the return slot
#   * struct arguments (the TouhouChess.CharacterEntry crash case) with
#     field access + modified write-back
#   * arbitrary argument counts (beyond the old 5-arg bridge grid limit)
#
# The Android-specific closure memory patches in cmake/libffi-android/ are
# __ANDROID__-guarded, so the host build exercises stock behaviour.
# ---------------------------------------------------------------------------
cmake_minimum_required(VERSION 3.16)
project(ule_ffi_host_test C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(LIBFFI_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../cmake")

# ---- build libffi for the host from the same tarball the Android build uses
include(FetchContent)
set(LIBFFI_VERSION "3.4.7")
set(LIBFFI_SHA256 "138607dee268bdecf374adf9144c00e839e38541f75f24a1fcf18b78fda48b2d")
FetchContent_Declare(libffi
    URL      https://github.com/libffi/libffi/releases/download/v${LIBFFI_VERSION}/libffi-${LIBFFI_VERSION}.tar.gz
    URL_HASH SHA256=${LIBFFI_SHA256}
)
FetchContent_MakeAvailable(libffi)   # populate only; we compile below

set(_ffi_src ${libffi_SOURCE_DIR})
set(_ffi_bin ${CMAKE_CURRENT_BINARY_DIR}/ffi-include)

file(READ ${_ffi_src}/include/ffi.h.in _FFI_H_TEMPLATE)
string(REPLACE "@TARGET@"                    "X86_64" _FFI_H_TEMPLATE "${_FFI_H_TEMPLATE}")
string(REPLACE "@VERSION@"                   "${LIBFFI_VERSION}" _FFI_H_TEMPLATE "${_FFI_H_TEMPLATE}")
string(REPLACE "@FFI_EXEC_TRAMPOLINE_TABLE@" "0" _FFI_H_TEMPLATE "${_FFI_H_TEMPLATE}")
string(REPLACE "@HAVE_LONG_DOUBLE@"          "0" _FFI_H_TEMPLATE "${_FFI_H_TEMPLATE}")
file(WRITE ${_ffi_bin}/ffi.h "${_FFI_H_TEMPLATE}")
file(COPY ${_ffi_src}/src/x86/ffitarget.h DESTINATION ${_ffi_bin}/)
file(COPY ${LIBFFI_ROOT}/libffi-android/fficonfig.h DESTINATION ${_ffi_bin}/)

add_library(ffi_host STATIC
    ${_ffi_src}/src/prep_cif.c
    ${_ffi_src}/src/types.c
    ${_ffi_src}/src/raw_api.c
    ${_ffi_src}/src/java_raw_api.c
    ${_ffi_src}/src/tramp.c
    ${LIBFFI_ROOT}/libffi-android/closures.c
    ${_ffi_src}/src/x86/ffi64.c
    ${_ffi_src}/src/x86/ffiw64.c
    ${_ffi_src}/src/x86/unix64.S
    ${_ffi_src}/src/x86/win64.S
)
target_include_directories(ffi_host PUBLIC ${_ffi_bin})
target_include_directories(ffi_host PRIVATE ${_ffi_src}/include ${_ffi_src}/src)
target_compile_definitions(ffi_host PRIVATE HAVE_CONFIG_H _GNU_SOURCE HAVE_AS_X86_PCREL)
target_compile_options(ffi_host PRIVATE -w -O1)

# ---- the test itself --------------------------------------------------------
add_executable(ffi_host_test test_ffi.cpp)
target_link_libraries(ffi_host_test PRIVATE ffi_host)
target_compile_options(ffi_host_test PRIVATE -Wall -Wextra -O1)

enable_testing()
add_test(NAME ffi_host COMMAND ffi_host_test)
