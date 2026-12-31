#!/usr/bin/env bash
# Builds the synth wrapper natively (Linux/WSL, gcc) together with a test program that renders notes and prints pulse
# counts. The same sources (sources.sh) are compiled to WebAssembly by build.js.
# Usage: preview/build-native.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
UD3="$(cd "$HERE/.." && pwd)"
OUT="$HERE/build-native"
mkdir -p "$OUT"
source "$HERE/sources.sh"
CC="${CC:-gcc}"
# Unused firmware code is left out, as in the WebAssembly build: it needs parts that are not compiled here
objs=()
for src in "${SOURCES[@]}"; do
    obj="$OUT/$(echo "$src" | sed 's#[/ ]#_#g').o"
    "$CC" -std=gnu11 -O2 -g -w -ffunction-sections -fdata-sections "${DEFINES[@]}" "${INCLUDES[@]}" -c "$src" -o "$obj"
    objs+=("$obj")
done
"$CC" -std=gnu11 -O2 -g -w "${INCLUDES[@]}" "$HERE/test/test_render.c" "${objs[@]}" -Wl,--gc-sections -lm -o "$OUT/test_render"
echo "built $OUT/test_render"
