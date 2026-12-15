/* fficonfig.h for the UnityLua Android port of libffi 3.4.7
 * (arm64-v8a and armeabi-v7a, android-21+).
 *
 * Mirrors what libffi's configure would produce for
 * aarch64-unknown-linux-android / armv7a-unknown-linux-android:
 *
 *   - FFI_MMAP_EXEC_WRIT: configure.ac selects this for *-linux-android*
 *     because Android heaps are non-executable.
 *   - HAVE_MEMFD_CREATE: enabled; closures.c resolves the symbol at
 *     runtime on Android (see cmake/libffi-android/closures.c).
 *   - HAVE_LONG_DOUBLE / HAVE_LONG_DOUBLE_VARIANT: 0 - bionic's
 *     long double is plain double on both ABIs.
 *
 * All FFI_CLOSURES / FFI_NATIVE_RAW_API / FFI_GO_CLOSURES decisions live
 * in the per-target ffitarget.h shipped with the libffi sources.
 */
#ifndef LIBFFI_CONFIG_H
#define LIBFFI_CONFIG_H

#define HAVE_STDINT_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_STDDEF_H 1
#define HAVE_STRING_H 1
#define STDC_HEADERS 1

#define FFI_MMAP_EXEC_WRIT 1
#define FFI_EXEC_TRAMPOLINE_TABLE 0
#define FFI_EXEC_STATIC_TRAMP 0

#define HAVE_MEMFD_CREATE 1

#define HAVE_LONG_DOUBLE 0
#define HAVE_LONG_DOUBLE_VARIANT 0

/* hidden visibility for libffi-internal symbols (matches what configure
   would emit for clang/android) */
#ifndef FFI_HIDDEN
#ifdef LIBFFI_ASM
#define FFI_HIDDEN(name) .hidden name
#else
#define FFI_HIDDEN __attribute__ ((visibility ("hidden")))
#endif
#endif

#endif /* LIBFFI_CONFIG_H */
