#!/usr/bin/env bash
set -euo pipefail
# Cross-compile static glslang for PS5 (x86_64-sie-ps5) into /out/deps
TC=${TC:-/tc}
OUT=${OUT:-/out/deps}
WORK=${WORK:-/out/glslang-build}
SDK="$TC/deps/ps5-payload-sdk"
VULKAN="$TC/projects/PS5_Vulkan"
GLSLANG_TAG="15.3.0"

mkdir -p "$OUT/include" "$OUT/lib" "$WORK"

if [[ -f "$OUT/.glslang" && "$(cat "$OUT/.glslang")" == "$GLSLANG_TAG" ]]; then
    echo "glslang $GLSLANG_TAG already built in $OUT"
    exit 0
fi

export PATH="$TC/mkw/bin:$SDK/bin:$PATH"
FLAGS="-O2 -march=znver2 -fno-omit-frame-pointer -ffunction-sections -fdata-sections -fPIC"

SRC="$WORK/src"
if [[ ! -d "$SRC/.git" && ! -f "$SRC/CMakeLists.txt" ]]; then
    rm -rf "$SRC"
    mkdir -p "$SRC"
    echo "==> Fetching glslang $GLSLANG_TAG..."
    curl -fsSL --retry 5 "https://github.com/KhronosGroup/glslang/archive/refs/tags/${GLSLANG_TAG}.tar.gz" \
        | tar -xz -C "$SRC" --strip-components=1
fi

echo "==> Configuring glslang for PS5..."
rm -rf "$WORK/build"
cmake -S "$SRC" -B "$WORK/build" -G Ninja \
    -DCMAKE_SYSTEM_NAME=Generic \
    -DCMAKE_SYSTEM_PROCESSOR=x86_64 \
    -DCMAKE_C_COMPILER=ps5cc \
    -DCMAKE_CXX_COMPILER=ps5cxx \
    -DCMAKE_AR="$SDK/bin/llvm-ar" \
    -DCMAKE_RANLIB="$SDK/bin/llvm-ranlib" \
    -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_FLAGS="$FLAGS" \
    -DCMAKE_CXX_FLAGS="$FLAGS -std=c++17 -fno-exceptions -fno-rtti" \
    -DBUILD_SHARED_LIBS=OFF \
    -DBUILD_TESTING=OFF \
    -DENABLE_GLSLANG_BINARIES=OFF \
    -DENABLE_HLSL=OFF \
    -DENABLE_OPT=OFF \
    -DENABLE_PCH=OFF \
    -DENABLE_RTTI=OFF \
    -DENABLE_EXCEPTIONS=OFF \
    -DALLOW_EXTERNAL_SPIRV_TOOLS=OFF \
    -DCMAKE_INSTALL_PREFIX="$OUT"

echo "==> Building glslang ($(nproc) jobs)..."
cmake --build "$WORK/build" -j"$(nproc)" --target install
echo "$GLSLANG_TAG" > "$OUT/.glslang"
ls -lh "$OUT/lib/"
