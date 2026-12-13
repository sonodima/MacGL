#!/bin/bash
set -euo pipefail

VER=10.6
ARCH=$1
ROOT=$(cd "$(dirname "$0")/.." && pwd)
WORK=$ROOT/work
SDK=$WORK/sdk/$VER/SDKs/MacOSX$VER.sdk
SRC=$WORK/llvm
LLVM_VER=11.1.0
OUT=$WORK/toolchain/$VER/$ARCH
OBJ=$OUT/obj

fetch() {
    local name=$1
    [ -d "$SRC/$name-$LLVM_VER.src" ] && return
    mkdir -p "$SRC"
    curl -fsSL "https://github.com/llvm/llvm-project/releases/download/llvmorg-$LLVM_VER/$name-$LLVM_VER.src.tar.xz" |
        tar -xJ -C "$SRC"
}

fetch libcxx
fetch libcxxabi
fetch compiler-rt
CXX_SRC=$SRC/libcxx-$LLVM_VER.src
ABI_SRC=$SRC/libcxxabi-$LLVM_VER.src

rm -rf "$OBJ"
mkdir -p "$OBJ" "$OUT/lib" "$OUT/include/c++"
cp -R "$CXX_SRC/include" "$OUT/include/c++/v1"
cp "$ABI_SRC/include/"*.h "$OUT/include/c++/v1/"

FLAGS=(
    -target "$ARCH-apple-macosx$VER" -isysroot "$SDK"
    -std=gnu++17 -O2 -fPIC -fvisibility=hidden -fvisibility-inlines-hidden
    -nostdinc++ -isystem "$OUT/include/c++/v1"
    -D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS -D_LIBCXXABI_DISABLE_VISIBILITY_ANNOTATIONS
    -w
)

compile() {
    local src=$1 tag=$2
    shift 2
    clang++ "${FLAGS[@]}" "$@" -c "$src" -o "$OBJ/$tag-$(basename "${src%.cpp}").o"
}

for f in "$CXX_SRC"/src/*.cpp; do
    case $(basename "$f") in
        filesystem*|debug.cpp|chrono.cpp) continue ;;
    esac
    compile "$f" cxx -D_LIBCPP_BUILDING_LIBRARY -DLIBCXX_BUILDING_LIBCXXABI -I"$CXX_SRC/src"
done

compile "$ROOT/toolchain/chrono.cpp" cxx -D_LIBCPP_BUILDING_LIBRARY -I"$CXX_SRC/src"

for f in "$ABI_SRC"/src/*.cpp; do
    case $(basename "$f") in
        cxa_noexception.cpp|cxa_thread_atexit.cpp|stdlib_new_delete.cpp) continue ;;
    esac
    compile "$f" abi -D_LIBCXXABI_BUILDING_LIBRARY -D_LIBCPP_BUILDING_LIBRARY \
        -I"$ABI_SRC/include" -I"$ABI_SRC/src" -I"$CXX_SRC/src"
done

# Mesa needs -latomic on i386 for its 64-bit atomics.
clang -target "$ARCH-apple-macosx$VER" -isysroot "$SDK" -O2 -fPIC -fno-builtin -w \
    -c "$SRC/compiler-rt-$LLVM_VER.src/lib/builtins/atomic.c" -o "$OBJ/atomic.o"

clang -target "$ARCH-apple-macosx$VER" -isysroot "$SDK" -O2 -fPIC -Wall -Werror \
    -c "$ROOT/toolchain/compat.c" -o "$OBJ/compat.o"

rm -f "$OUT/lib/libc++.a" "$OUT/lib/libc++abi.a" "$OUT/lib/libatomic.a" "$OUT/lib/libmacgl_compat.a"
xcrun ar rcs "$OUT/lib/libc++.a" "$OBJ"/cxx-*.o
xcrun ar rcs "$OUT/lib/libc++abi.a" "$OBJ"/abi-*.o
xcrun ar rcs "$OUT/lib/libatomic.a" "$OBJ/atomic.o"
xcrun ar rcs "$OUT/lib/libmacgl_compat.a" "$OBJ/compat.o"
echo "runtime for $VER/$ARCH in $OUT"
