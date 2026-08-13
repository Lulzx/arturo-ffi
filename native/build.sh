#!/usr/bin/env bash
# Build the arturo-ffi native adapter.
#
# Requires libffi (static) and a C compiler. On macOS:
#     brew install libffi
# On Debian/Ubuntu:
#     apt install libffi-dev
#
# Usage: ./build.sh [output-dir]
set -euo pipefail

cd "$(dirname "$0")"

OUT="${1:-.}"

UNAME=$(uname -s)

LIBFFI_INC=""
LIBFFI_LIB=""

# --- locate libffi -------------------------------------------------------
if [ -d /opt/homebrew/opt/libffi ]; then
    LIBFFI_INC=/opt/homebrew/opt/libffi/include
    LIBFFI_LIB=/opt/homebrew/opt/libffi/lib/libffi.a
elif [ -d /usr/local/opt/libffi ]; then
    LIBFFI_INC=/usr/local/opt/libffi/include
    LIBFFI_LIB=/usr/local/opt/libffi/lib/libffi.a
elif pkg-config --exists libffi 2>/dev/null; then
    # On Debian/Ubuntu libffi.h lives in the default include path, so
    # --cflags-only-I is empty and LIBFFI_INC must stay empty (no -I flag).
    LIBFFI_INC=$(pkg-config --cflags-only-I libffi | sed 's/-I//')
    LIBFFI_LIB=$(pkg-config --libs-only-L libffi | sed 's/-L//')/libffi.a
    if [ ! -f "$LIBFFI_LIB" ]; then
        # e.g. "-lffi " (strip the trailing space pkg-config adds)
        LIBFFI_LIB=$(pkg-config --libs libffi | tr -d ' \t\n')
    fi
fi

if [ -z "$LIBFFI_LIB" ]; then
    echo "libffi not found. Install it first (brew install libffi / apt install libffi-dev)." >&2
    exit 1
fi

LIBFFI_INC_FLAG=""
if [ -n "$LIBFFI_INC" ]; then
    LIBFFI_INC_FLAG="-I$LIBFFI_INC"
fi

case "$UNAME" in
    Darwin)
        CC="${CC:-cc}"
        "$CC" -O2 -dynamiclib -o "$OUT/libarturo_ffi.dylib" ffi_adapter.c \
            $LIBFFI_INC_FLAG "$LIBFFI_LIB"
        ;;
    Linux)
        CC="${CC:-cc}"
        "$CC" -O2 -shared -fPIC -o "$OUT/libarturo_ffi.so" ffi_adapter.c \
            $LIBFFI_INC_FLAG "$LIBFFI_LIB" -ldl
        ;;
    *)
        echo "Unsupported platform: $UNAME" >&2
        exit 1
        ;;
esac

echo "Built $OUT/libarturo_ffi.*"
