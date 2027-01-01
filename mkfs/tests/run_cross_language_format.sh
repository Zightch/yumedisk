#!/usr/bin/env bash
# Build independent C, Rust and Go ByteIO providers from byteio/tests and run
# the same C formatting entry against each provider through the public ABI.
# Usage: bash mkfs/tests/run_cross_language_format.sh <mkfs-build-dir>
# The build directory must contain libmkfs-{format,fs,partition,common}.a from
# the current MinGW or GCC build.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD="${1:-$ROOT/build/mkfs-mingw}"
if [ ! -d "$BUILD" ]; then
    echo "mkfs build directory not found: $BUILD" >&2
    exit 2
fi
LIBDIR="$BUILD/Release"
if [ ! -f "$LIBDIR/libmkfs-format.a" ]; then
    LIBDIR="$BUILD"
fi
for lib in libmkfs-format.a libmkfs-fs.a libmkfs-partition.a libmkfs-common.a; do
    if [ ! -f "$LIBDIR/$lib" ]; then
        echo "missing static library: $LIBDIR/$lib" >&2
        exit 2
    fi
done

OUT="$ROOT/build/byteio-format-matrix"
mkdir -p "$OUT"

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        LIB_EXT="dll"
        EXE_EXT=".exe"
        RUST_PROV="byteio_test_provider.dll"
        C_EXTRA="-static-libgcc"
        ;;
    Linux*)
        LIB_EXT="so"
        EXE_EXT=""
        RUST_PROV="libbyteio_test_provider.so"
        C_EXTRA="-pthread -ldl"
        ;;
    *)
        echo "unsupported platform: $(uname -s)" >&2
        exit 2
        ;;
esac

# C ByteIO provider.
gcc -std=c11 -Wall -Wextra -Werror -I "$ROOT/byteio/include" \
    -shared -fPIC -o "$OUT/provider_c.$LIB_EXT" "$ROOT/byteio/tests/providers/c/provider.c"

# Rust ByteIO provider.
(cd "$ROOT/byteio/tests/providers/rust" && cargo build --offline)
cp "$ROOT/byteio/tests/providers/rust/target/debug/$RUST_PROV" "$OUT/provider_rust.$LIB_EXT"

# Go ByteIO provider (c-shared entry; Go binding itself stays cgo-free).
(cd "$ROOT/byteio/tests/providers/go" && go build -buildmode=c-shared -o "$OUT/provider_go.$LIB_EXT" .)

# One C consumer compiled against mkfs static components only (no loader/CLI).
gcc -std=c11 -Wall -Wextra -Werror \
    -I "$ROOT/byteio/include" \
    -I "$ROOT/mkfs/include" \
    -I "$ROOT/byteio/tests" \
    "$ROOT/mkfs/tests/format_provider_test.c" \
    "$LIBDIR/libmkfs-format.a" \
    "$LIBDIR/libmkfs-fs.a" \
    "$LIBDIR/libmkfs-partition.a" \
    "$LIBDIR/libmkfs-common.a" \
    -o "$OUT/format_provider_c$EXE_EXT" $C_EXTRA

status=0
for provider in "provider_c.$LIB_EXT" "provider_rust.$LIB_EXT" "provider_go.$LIB_EXT"; do
    echo "=== format API <- $provider ==="
    if "$OUT/format_provider_c$EXE_EXT" "$OUT/$provider"; then
        echo "RESULT PASS format-provider <- $provider"
    else
        echo "RESULT FAIL format-provider <- $provider"
        status=1
    fi
done
exit "$status"
