#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
case $(uname -s) in
    MINGW*|MSYS*|CYGWIN*) ext=dll; libs=() ;;
    Linux*) ext=so; libs=(-ldl) ;;
    *) echo 'Use Linux or Windows with Git Bash.' >&2; exit 2 ;;
esac
cc=${CC:-gcc}
"$cc" -std=c11 -Iinclude examples/host.c -o "$out/host" "${libs[@]}"
"$cc" -std=c11 -Iinclude -shared -fPIC examples/memory.c -o "$out/c.$ext"
cargo build --manifest-path rust/Cargo.toml --offline --locked --target-dir "$out/rust"
rustc --edition 2024 --crate-type cdylib examples/memory.rs \
    --extern byteio="$out/rust/debug/libbyteio.rlib" -o "$out/rust.$ext"
CGO_ENABLED=1 GOWORK=off go -C go build -mod=readonly -buildmode=c-shared -o "$out/go.$ext" ../examples/memory.go
for provider in c rust go; do
    for consumer in c rust go; do
        "$out/host" "$out/$provider.$ext" "$out/$consumer.$ext" || {
            echo "FAIL $provider -> $consumer" >&2; exit 1
        }
        echo "PASS $provider -> $consumer"
    done
done
