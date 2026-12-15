# ---------------------------------------------------------------------------
# libffi 3.4.7 for Android (arm64-v8a + armeabi-v7a) - CMake port
#
# Upstream libffi is autotools-only. This module builds the small subset of
# sources needed for ARM/AArch64 Android with correct flags, and replaces
# src/closures.c with the Android-patched copy vendored at
# cmake/libffi-android/closures.c (runtime memfd_create + /dev/ashmem
# fallbacks so closures still work under the Android 10+ W^X policy).
#
# The release tarball is pinned by SHA256 for reproducible builds.
# ---------------------------------------------------------------------------
include(FetchContent)

set(LIBFFI_VERSION "3.4.7")
set(LIBFFI_SHA256 "138607dee268bdecf374adf9144c00e839e38541f75f24a1fcf18b78fda48b2d")

FetchContent_Declare(libffi
    URL      https://github.com/libffi/libffi/releases/download/v${LIBFFI_VERSION}/libffi-${LIBFFI_VERSION}.tar.gz
    URL_HASH SHA256=${LIBFFI_SHA256}
)
FetchContent_GetProperties(libffi)
if(NOT libffi_POPULATED)
    FetchContent_Populate(libffi)

    set(_ffi_src ${libffi_SOURCE_DIR})
    set(_ffi_bin ${libffi_BINARY_DIR})

    # ---- generated headers -------------------------------------------------
    # ffi.h comes from include/ffi.h.in via four @VAR@ substitutions.
    file(READ ${_ffi_src}/include/ffi.h.in _FFI_H_TEMPLATE)
    if(ANDROID_ABI STREQUAL "arm64-v8a")
        set(_FFI_TARGET AARCH64)     # header guard in ffi.h (matches configure.ac)
        set(_FFI_TARGETDIR aarch64)  # source dir
    elseif(ANDROID_ABI STREQUAL "armeabi-v7a")
        set(_FFI_TARGET ARM)
        set(_FFI_TARGETDIR arm)
    else()
        message(FATAL_ERROR "libffi port supports arm64-v8a / armeabi-v7a only (got ${ANDROID_ABI})")
    endif()
    string(REPLACE "@TARGET@"                  "${_FFI_TARGET}" _FFI_H_TEMPLATE "${_FFI_H_TEMPLATE}")
    string(REPLACE "@VERSION@"                 "${LIBFFI_VERSION}" _FFI_H_TEMPLATE "${_FFI_H_TEMPLATE}")
    string(REPLACE "@FFI_EXEC_TRAMPOLINE_TABLE@" "0" _FFI_H_TEMPLATE "${_FFI_H_TEMPLATE}")
    string(REPLACE "@HAVE_LONG_DOUBLE@"        "0" _FFI_H_TEMPLATE "${_FFI_H_TEMPLATE}")
    file(WRITE ${_ffi_bin}/include/ffi.h "${_FFI_H_TEMPLATE}")

    file(COPY ${_ffi_src}/src/${_FFI_TARGETDIR}/ffitarget.h DESTINATION ${_ffi_bin}/include/)
    file(COPY ${CMAKE_CURRENT_LIST_DIR}/libffi-android/fficonfig.h DESTINATION ${_ffi_bin}/include/)

    # ---- sources ------------------------------------------------------------
    set(_FFI_COMMON
        ${_ffi_src}/src/prep_cif.c
        ${_ffi_src}/src/types.c
        ${_ffi_src}/src/raw_api.c
        ${_ffi_src}/src/java_raw_api.c
        # tramp.c provides the ffi_tramp_* stubs (FFI_EXEC_STATIC_TRAMP is 0)
        ${_ffi_src}/src/tramp.c
        # Android-patched copy (see file header for the exact delta)
        ${CMAKE_CURRENT_LIST_DIR}/libffi-android/closures.c
    )
    if(ANDROID_ABI STREQUAL "arm64-v8a")
        set(_FFI_ARCH_SOURCES ${_ffi_src}/src/aarch64/ffi.c ${_ffi_src}/src/aarch64/sysv.S)
    else()
        set(_FFI_ARCH_SOURCES ${_ffi_src}/src/arm/ffi.c ${_ffi_src}/src/arm/sysv.S)
    endif()
    add_library(ffi_static STATIC ${_FFI_COMMON} ${_FFI_ARCH_SOURCES})

    target_include_directories(ffi_static
        PUBLIC ${_ffi_bin}/include      # generated ffi.h, ffitarget.h, fficonfig.h
        PRIVATE ${_ffi_src}/include     # ffi_common.h
        PRIVATE ${_ffi_src}/src
    )
    target_compile_definitions(ffi_static PRIVATE HAVE_CONFIG_H)
    # Keep the vendored C file warning-free under -Wall; upstream style.
    target_compile_options(ffi_static PRIVATE -w -O2)
    # closures.c/dlmalloc.c need _GNU_SOURCE on bionic (syscall, RTLD_DEFAULT)
    target_compile_definitions(ffi_static PRIVATE _GNU_SOURCE)
    if(ANDROID)
        target_compile_options(ffi_static PRIVATE -fvisibility=hidden)
    endif()
    if(ANDROID_ABI STREQUAL "armeabi-v7a")
        # Match the platform / libil2cpp float ABI (see GlossHook's own
        # example Application.mk: APP_ABI armeabi-v7a builds softfp).
        target_compile_options(ffi_static PRIVATE -mfloat-abi=softfp)
    endif()

    # silence "canonical project name" noise
    set_target_properties(ffi_static PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()
