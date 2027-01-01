#!/usr/bin/env bash
# Multi-layer dynamic test:
#   C or Go consumer -> Rust Cache DLL -> Go ByteIO memory provider.
# Covers cached read/write/fill, flush draining to the lower ByteIO, flush
# failure propagation, stop/stale-handle entry checks, GC stress and release
# order. Builds and runs on Windows amd64 and Linux amd64.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$ROOT/cache/tests"
mkdir -p "$OUT"

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        LIB_EXT="dll"
        EXE_EXT=".exe"
        C_CACHE_LIB="$ROOT/cache/target/debug/cache.dll"
        C_EXTRA=""
        ;;
    Linux*)
        LIB_EXT="so"
        EXE_EXT=""
        C_CACHE_LIB="$ROOT/cache/target/debug/libcache.so"
        C_EXTRA="-pthread -ldl"
        ;;
    *)
        echo "unsupported platform: $(uname -s)" >&2
        exit 2
        ;;
esac

# Go provider with the shared ByteIO test component entry.
(cd "$ROOT/byteio/tests/providers/go" && \
    go build -buildmode=c-shared -o "$OUT/provider_go.$LIB_EXT" .)

# Rust Cache dynamic library.
(cd "$ROOT/cache" && cargo build --offline)

# C consumer of the Rust Cache library over the Go provider.
gcc -std=c11 -Wall -Wextra -Werror \
    -I "$ROOT/byteio/include" -I "$ROOT/cache/include" \
    -o "$OUT/c_layer$EXE_EXT" "$ROOT/cache/tests/c_layer.c" $C_EXTRA
"$OUT/c_layer$EXE_EXT" "$OUT/provider_go.$LIB_EXT" "$C_CACHE_LIB"

# Go consumer of the Rust Cache library over the Go provider.
(cd "$ROOT/cache/tests/go_layer" && go build -o "$OUT/go_layer_bin$EXE_EXT" .)
"$OUT/go_layer_bin$EXE_EXT" "$OUT/provider_go.$LIB_EXT" "$C_CACHE_LIB"
