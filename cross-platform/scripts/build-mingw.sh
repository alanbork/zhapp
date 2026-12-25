#!/bin/sh
set -eu

# Auxiliary Linux cross-build only. sources/makefile remain the WDK authority.
# This script lives with the portable lane but builds the native sources in the
# repository root. Never copy or promote a host-built executable.
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PROJECT_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)
BUILD_DIR="$PROJECT_ROOT/cross-platform/build/mingw"

mkdir -p "$BUILD_DIR"
python3 "$PROJECT_ROOT/scripts/generate_icon.py"
x86_64-w64-mingw32-windres "$PROJECT_ROOT/zhapp.rc" -O coff -o "$BUILD_DIR/zhapp_res.o"
x86_64-w64-mingw32-gcc-posix \
    -std=c99 -O2 -DMINIZ_NO_TIME -DMINIZ_NO_STDIO \
    -c "$PROJECT_ROOT/miniz.c" -o "$BUILD_DIR/miniz.o"
x86_64-w64-mingw32-g++-posix \
    -std=c++03 -O2 -fms-extensions -D__USE_MINGW_ANSI_STDIO=0 \
    -DMINIZ_NO_TIME -DMINIZ_NO_STDIO \
    -static -static-libgcc -static-libstdc++ -mwindows \
    "$PROJECT_ROOT/zhapp.cpp" "$PROJECT_ROOT/zip_archive.cpp" "$PROJECT_ROOT/fs_gateway.cpp" \
    "$BUILD_DIR/miniz.o" "$BUILD_DIR/zhapp_res.o" \
    -o "$PROJECT_ROOT/zhapp.exe" \
    -lkernel32 -luser32 -lshell32 -lcomdlg32 -ladvapi32 -lws2_32

# -mwindows chooses the WinMain CRT startup; do not select wWinMain or set
# a raw linker entry point, which would bypass CRT initialization.
