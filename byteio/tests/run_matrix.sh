#!/usr/bin/env bash
# Reproducible 3x3 dynamic matrix for the ByteIO standard.
# Tested on Windows amd64 (Git Bash, MinGW gcc, Rust, Go) and Debian 11
# amd64 (gcc, Rust, Go). Builds three providers and three consumers, then runs
# the same consumer binary against every provider on the same platform.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TESTS="$ROOT/byteio/tests"
OUT="$TESTS/out"
mkdir -p "$OUT"

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        LIB_EXT="dll"
        EXE_EXT=".exe"
        RUST_PROV="byteio_test_provider.dll"
        RUST_PROV_OUT="provider_rust.dll"
        RUST_CONS="byteio_consumer_rust.exe"
        RUST_CONS_OUT="consumer_rust.exe"
        C_EXTRA=""
        ;;
    Linux*)
        LIB_EXT="so"
        EXE_EXT=""
        RUST_PROV="libbyteio_test_provider.so"
        RUST_PROV_OUT="provider_rust.so"
        RUST_CONS="byteio_consumer_rust"
        RUST_CONS_OUT="consumer_rust"
        C_EXTRA="-pthread -ldl"
        ;;
    *)
        echo "unsupported platform: $(uname -s)" >&2
        exit 2
        ;;
esac

# C provider and consumer.
gcc -std=c11 -Wall -Wextra -Werror -I "$ROOT/byteio/include" \
    -shared -fPIC -o "$OUT/provider_c.$LIB_EXT" "$TESTS/providers/c/provider.c"
gcc -std=c11 -Wall -Wextra -Werror -I "$ROOT/byteio/include" \
    -o "$OUT/consumer_c$EXE_EXT" "$TESTS/consumers/c/main.c" $C_EXTRA

# Rust provider and consumer.
(cd "$ROOT/byteio/rust" && cargo test --offline)
(cd "$TESTS/providers/rust" && cargo build --offline)
cp "$TESTS/providers/rust/target/debug/$RUST_PROV" "$OUT/$RUST_PROV_OUT"
(cd "$TESTS/consumers/rust" && cargo build --offline)
cp "$TESTS/consumers/rust/target/debug/$RUST_CONS" "$OUT/$RUST_CONS_OUT"

# Go provider (c-shared entry only) and consumer (purego binding itself does
# not require cgo).
(cd "$ROOT/byteio" && go test ./...)
(cd "$TESTS/providers/go" && go build -buildmode=c-shared -o "$OUT/provider_go.$LIB_EXT" .)
(cd "$TESTS/consumers/go" && go build -o "$OUT/consumer_go$EXE_EXT" .)

status=0
for consumer in "consumer_c$EXE_EXT" "consumer_rust$EXE_EXT" "consumer_go$EXE_EXT"; do
    for provider in "provider_c.$LIB_EXT" "provider_rust.$LIB_EXT" "provider_go.$LIB_EXT"; do
        echo "=== $consumer <- $provider ==="
        if "$OUT/$consumer" "$OUT/$provider"; then
            echo "RESULT PASS $consumer <- $provider"
        else
            echo "RESULT FAIL $consumer <- $provider"
            status=1
        fi
    done
done
exit "$status"
