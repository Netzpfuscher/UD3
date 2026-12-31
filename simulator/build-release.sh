#!/bin/sh
# Builds the simulator as a program to hand out: one file per kind of computer, each with a small description
# (manifest). The workflow .github/workflows/simulator.yml attaches them to a release and Teslaterm downloads them for
# its "Simulated Coil". For your own simulator use "make" as before (README.md).
#
#   simulator/build-release.sh [--release] TARGET...
#     TARGET      x86_64-linux, aarch64-linux, x86_64-macos, aarch64-macos
#     --release   the version is a release if HEAD is a clean checkout of a v* tag (tools/version/gen_version.sh)
#   -> simulator/build/release/ud3sim-TARGET and ud3sim-TARGET.json
#
# Runs on Linux and macOS (Windows: in WSL) and needs make, curl, tar and git. The compiler is Zig ("zig cc"), which
# builds for all the targets on one computer: $ZIG, or Zig 0.13.0, downloaded once into simulator/build/zig/ and checked
# against the SHA-256 below.
#
# The compiler, its version, the targets and the options (the Makefile's, without debug information) are the ones
# Teslaterm builds a simulator with itself (js/main/connection/simulator/SimBuild.ts there), so both behave the same.
# Linux: glibc 2.17 (2012) or newer, which every usual distribution has, but not Alpine (musl). Don't build it for
# musl: that program starts but doesn't answer MIN frames (its threads really get the small FreeRTOS stacks).
set -eu

ZIG_VERSION=0.13.0
HERE=$(cd "$(dirname "$0")" && pwd -P)
UD3=$(dirname "$HERE")
OUT="$HERE/build/release"

fail() { echo "build-release: $*" >&2; exit 1; }

zig_target() {
    case "$1" in
        x86_64-linux) echo x86_64-linux-gnu.2.17 ;;
        aarch64-linux) echo aarch64-linux-gnu.2.17 ;;
        x86_64-macos) echo x86_64-macos ;;
        aarch64-macos) echo aarch64-macos ;;
        *) fail "unknown target \"$1\" (x86_64-linux, aarch64-linux, x86_64-macos, aarch64-macos)" ;;
    esac
}

# Apple Silicon: Zig 0.13's linker stops with "UnexpectedRemainder" at 8-byte accesses the compiler makes to data that is
# only aligned to 4; with this option it makes none
extra_flags() { case "$1" in aarch64-macos) echo -mstrict-align ;; esac; }

sha256() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d ' ' -f 1
}

# Sets ZIG
find_zig() {
    [ -z "${ZIG:-}" ] || return 0
    arch=$(uname -m)
    [ "$arch" != arm64 ] || arch=aarch64
    case "$(uname -s)" in Darwin) system=macos ;; *) system=linux ;; esac
    # From https://ziglang.org/download/index.json (version 0.13.0)
    case "$arch-$system" in
        aarch64-linux) expected=041ac42323837eb5624068acd8b00cd5777dac4cf91179e8dad7a7e90dd0c556 ;;
        aarch64-macos) expected=46fae219656545dfaf4dce12fb4e8685cec5b51d721beee9389ab4194d43394c ;;
        x86_64-linux) expected=d45312e61ebcc48032b77bc4cf7fd6915c11fa16e4aad116b66c9468211230ea ;;
        x86_64-macos) expected=8b06ed1091b2269b700b3b07f8e3be3b833000841bae5aa6a09b1a8b4773effd ;;
        *) fail "no Zig download for $arch-$system; install Zig $ZIG_VERSION and set ZIG" ;;
    esac
    name="zig-$system-$arch-$ZIG_VERSION"
    ZIG="$HERE/build/zig/$name/zig"
    [ ! -x "$ZIG" ] || return 0
    mkdir -p "$HERE/build/zig"
    archive="$HERE/build/zig/$name.tar.xz"
    echo "Downloading Zig $ZIG_VERSION (the C compiler, once) ..."
    curl -fsSL --proto '=https' -o "$archive" "https://ziglang.org/download/$ZIG_VERSION/$name.tar.xz"
    [ "$(sha256 "$archive")" = "$expected" ] || { rm -f "$archive"; fail "$name.tar.xz doesn't match its checksum"; }
    tar -xf "$archive" -C "$HERE/build/zig"
    rm -f "$archive"
}

if [ "${1:-}" = --release ]; then
    UD3_RELEASE_BUILD=1
    export UD3_RELEASE_BUILD
    shift
fi
[ $# -gt 0 ] || fail "name at least one target (see the top of this file)"
for target in "$@"; do zig_target "$target" >/dev/null; done

# Without these it either doesn't compile or can't be started by Teslaterm (--port, --config)
for file in simulator/sim_config.c simulator/sim_config.h tools/version/gen_version.sh common/ud3core/version_base.h \
    common/ud3core/version_info.h common/Modules/utilH/util.c common/Modules/DLL/DLL.c \
    common/Modules/RingBuffer/RingBuffer.c; do
    [ -f "$UD3/$file" ] || fail "$file is missing: it has to be committed (common/Modules: git submodule update --init)"
done
grep -q '{"port",' "$HERE/sim_config.c" || fail "simulator/sim_config.c has no option --port, which Teslaterm needs"

find_zig
mkdir -p "$OUT"
# The Makefile's options without its debug information
without_debug() { sed -n "s/^$1 := //p" "$HERE/Makefile" | tr -d '\r' | tr ' ' '\n' | grep -v '^-g' | tr '\n' ' '; }
cflags=$(without_debug CFLAGS)
ldflags=$(without_debug LDFLAGS)
[ -n "$cflags" ] && [ -n "$ldflags" ] || fail "simulator/Makefile has no CFLAGS or LDFLAGS line"
jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
for target in "$@"; do
    zig=$(zig_target "$target")
    program="ud3sim-$target"
    echo "Building $program ($zig) ..."
    rm -rf "$OUT/$program" "$OUT/$program.json" "$HERE/build/$target"
    # -s: no symbols in the program. -w: warnings are for the normal build
    make -s -C "$HERE" -j "$jobs" CC="$ZIG cc -target $zig -s -w" CFLAGS="$cflags $(extra_flags "$target")" LDFLAGS="$ldflags" \
        BUILD_DIR="build/$target" "build/$target/ud3sim"
    # What the version script found out for this build
    field() { sed -n "s/^#define UD3_FW_$1 \"\(.*\)\"\$/\1/p" "$UD3/common/ud3core/version_gen.h"; }
    cp "$HERE/build/$target/ud3sim" "$OUT/$program"
    chmod 755 "$OUT/$program"
    cat > "$OUT/$program.json" <<END
{
  "target": "$target",
  "zigTarget": "$zig",
  "version": "$(field VERSION)",
  "build": "$(field BUILD)",
  "commit": "$(field COMMIT)",
  "ahead": "$(field AHEAD)",
  "dirty": "$(field DIRTY)",
  "description": "$(field DESCRIPTION)",
  "file": "$program",
  "size": $(wc -c < "$OUT/$program" | tr -d ' '),
  "sha256": "$(sha256 "$OUT/$program")"
}
END
    echo "Built $OUT/$program: UD3 firmware $(field DESCRIPTION)"
done
