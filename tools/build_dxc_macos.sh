#!/bin/bash
# Build libdxcompiler with SPIR-V support for macOS (SST_DXC_BUILD).
#
# Usage: tools/build_dxc_macos.sh <out folder> [arm64|x86_64] [native DXC build folder]
#
# Output: <out>/lib/libdxcompiler.dylib and <out>/include/dxc/*.h
# Requires git, CMake, Ninja and Xcode command-line tools.
# Delete _src and _build afterward to save ~3 GB.
#
# Cross-compilation requires native tablegen tools from the optional DXC build folder or a separate host build in <out>/_build_host.

set -euo pipefail

OUT="${1:?usage: build_dxc_macos.sh <out folder> [arm64|x86_64] [native DXC build folder]}"
ARCH="${2:-$(uname -m)}"
ARCH="${ARCH//,/;}"
NATIVE="${3:-}"
TAG="v1.8.2505" # Same DXC version as Windows and Linux

mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
SRC="$OUT/_src"
BUILD="$OUT/_build"

if [ ! -f "$SRC/CMakeLists.txt" ]; then
  rm -rf "$SRC"
  git clone --depth 1 --branch "$TAG" --recurse-submodules --shallow-submodules https://github.com/microsoft/DirectXShaderCompiler.git "$SRC"
fi

# DXC release settings with SPIR-V enabled and tests disabled
COMMON_ARGS=(
  -G Ninja
  -C "$SRC/cmake/caches/PredefinedParams.cmake"
  -DCMAKE_BUILD_TYPE=Release
  -DENABLE_SPIRV_CODEGEN=ON
  -DSPIRV_BUILD_TESTS=OFF
  -DLLVM_INCLUDE_TESTS=OFF
  -DCLANG_INCLUDE_TESTS=OFF
  -DHLSL_INCLUDE_TESTS=OFF
  -DLLVM_ENABLE_WERROR=OFF
)

OSX_ARGS=()
TABLEGEN_ARGS=()
if [ "$(uname -s)" = "Darwin" ]; then
  OSX_ARGS=(-DCMAKE_OSX_ARCHITECTURES="$ARCH" -DCMAKE_OSX_DEPLOYMENT_TARGET=13.3)

  # Use native tablegen tools when cross-compiling
  if [ "$ARCH" != "$(uname -m)" ]; then
    if [ -z "$NATIVE" ] || [ ! -x "$NATIVE/bin/llvm-tblgen" ] || [ ! -x "$NATIVE/bin/clang-tblgen" ]; then
      NATIVE="$OUT/_build_host"
      echo "build_dxc_macos.sh: building DXC's tablegen tools for this Mac ($(uname -m)) first, in $NATIVE"
      cmake -S "$SRC" -B "$NATIVE" "${COMMON_ARGS[@]}" -DCMAKE_OSX_ARCHITECTURES="$(uname -m)" -DCMAKE_OSX_DEPLOYMENT_TARGET=13.3
      cmake --build "$NATIVE" --target llvm-tblgen clang-tblgen
    fi

    echo "build_dxc_macos.sh: $ARCH library with the tablegen tools in $NATIVE/bin"
    TABLEGEN_ARGS=(-DLLVM_TABLEGEN="$NATIVE/bin/llvm-tblgen" -DCLANG_TABLEGEN="$NATIVE/bin/clang-tblgen")
  fi
fi

# Handle empty arrays under Bash 3.2 with set -u
cmake -S "$SRC" -B "$BUILD" "${COMMON_ARGS[@]}" ${OSX_ARGS[@]+"${OSX_ARGS[@]}"} ${TABLEGEN_ARGS[@]+"${TABLEGEN_ARGS[@]}"}

cmake --build "$BUILD" --target dxcompiler

mkdir -p "$OUT/lib" "$OUT/include/dxc"
LIB=""
for candidate in "$BUILD/lib/libdxcompiler.dylib" "$BUILD/lib/libdxcompiler.so"; do
  if [ -e "$candidate" ]; then
    LIB="$candidate"
    break
  fi
done
if [ -z "$LIB" ]; then
  echo "build_dxc_macos.sh: libdxcompiler not found in $BUILD/lib" >&2
  exit 1
fi
cp -L "$LIB" "$OUT/lib/"
cp "$SRC"/include/dxc/*.h "$OUT/include/dxc/"

# Set the install name for runtime loading
if [ "$(uname -s)" = "Darwin" ]; then
  install_name_tool -id @rpath/libdxcompiler.dylib "$OUT/lib/libdxcompiler.dylib"
fi

echo "build_dxc_macos.sh: $(basename "$LIB") and the headers are in $OUT"
