#!/usr/bin/env bash
# ---------------------------------------------------------------------------
# UnityLua local build script - cross-compiles libunitylua.so for both ABIs.
#
# Usage:
#   ./build.sh                  # build both ABIs into build/<abi>/libs
#   ./build.sh arm64-v8a        # build a single ABI
#   NDK=/path/to/ndk ./build.sh # explicit NDK path
#
# Requirements: Android NDK r27+ (clang), CMake >= 3.22, Ninja
# ---------------------------------------------------------------------------
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
if [[ $# -gt 0 ]]; then
    ABIS=("$@")
else
    ABIS=(arm64-v8a armeabi-v7a)
fi

# locate the NDK
if [[ -z "${NDK:-}" ]]; then
    for CAND in \
        "${ANDROID_NDK_HOME:-}" \
        "${ANDROID_NDK_ROOT:-}" \
        "$HOME/Android/Sdk/ndk/$(ls "$HOME/Android/Sdk/ndk" 2>/dev/null | tail -1)" \
        /opt/android-ndk; do
        if [[ -n "$CAND" && -f "$CAND/source.properties" ]]; then
            NDK="$CAND"
            break
        fi
    done
fi
if [[ -z "${NDK:-}" ]] || [[ ! -f "$NDK/source.properties" ]]; then
    echo "error: Android NDK not found." >&2
    echo "set NDK=/path/to/android-ndk-r27 (or ANDROID_NDK_HOME)" >&2
    exit 1
fi
echo "== using NDK: $NDK"

command -v cmake >/dev/null || { echo "error: cmake not found (pip install cmake)"; exit 1; }
command -v ninja >/dev/null || { echo "error: ninja not found (pip install ninja)"; exit 1; }

UNITY_VER="${ULE_UNITY_VER:-231}"
echo "== il2cpp target UNITY_VER=$UNITY_VER (231=2022.2-6000.x, 213=2021.3, 203=2019.4-2020.x, 184=2018.x)"

for ABI in "${ABIS[@]}"; do
    BUILD="$ROOT/build/$ABI"
    echo ""
    echo "================ configuring $ABI ================"
    cmake -B "$BUILD" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI="$ABI" \
        -DANDROID_PLATFORM=android-21 \
        -DCMAKE_BUILD_TYPE=Release \
        -DULE_UNITY_VER="$UNITY_VER" \
        -S "$ROOT"
    echo "================ building $ABI ================"
    cmake --build "$BUILD" --target unitylua
    echo ""
    ls -la "$BUILD/libunitylua.so"
done

echo ""
echo "== done: build/arm64-v8a/libunitylua.so build/armeabi-v7a/libunitylua.so"
