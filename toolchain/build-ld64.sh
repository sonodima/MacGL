#!/bin/bash
# ld64-711 is the last ld64 that still links i386.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
WORK=$ROOT/work
COMMIT=dd9075d5a93b3c993aea197536c6356a0abe3029
SRC=$WORK/ld64-src/cctools-port-$COMMIT/cctools
BUILD=$WORK/ld64-src/build
BIN=$WORK/toolchain/bin

if [ ! -d "$SRC" ]; then
    mkdir -p "$WORK/ld64-src"
    curl -fsSL "https://github.com/tpoechtrager/cctools-port/archive/$COMMIT.tar.gz" |
        tar -xz -C "$WORK/ld64-src"
fi

rm -rf "$BUILD"
mkdir -p "$BUILD" "$BIN"
cd "$BUILD"
"$SRC/configure" CC=clang CXX=clang++ \
    --disable-lto-support --disable-xar-support --disable-tapi-support >configure.log
make -C ld64 -j"$(sysctl -n hw.ncpu)" >make.log 2>&1 || { tail -30 make.log; exit 1; }

install -m 755 ld64/src/ld/ld "$BIN/ld"
"$BIN/ld" -v 2>&1 | head -1
