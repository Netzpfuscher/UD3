#!/bin/sh
# Writes common/ud3core/version_gen.h (only when it changed) and version_time.h (every run) from git; both are
# gitignored and read by common/ud3core/version_info.h. gen_version.ps1 is the same for Windows (PSoC Creator
# Pre Build Command); this one is run by the simulator Makefile. Both never fail the build and always exit 0.
#
#   gen_version.sh [--release]
#
# Rules (the same in both scripts):
#   git is used only if it is on PATH and the repository root has its own .git (a zip unpacked inside another
#   repository does not take that repository's information).
#   UD3_FW_VERSION  nearest tag vX.Y.Z (also old tags without "v", like 2.1.0) reachable from HEAD, "v" removed;
#                   common/ud3core/version_base.h when there is no git, no .git or no reachable tag (shallow clone)
#   UD3_FW_COMMIT   git rev-parse --short=7 HEAD, else "unknown"
#   UD3_FW_AHEAD    commits after that tag, "unknown" without git or tag
#   UD3_FW_DIRTY    "1" if tracked files differ from HEAD (git status --porcelain --untracked-files=no): untracked
#                   files and the generated headers (gitignored) don't count. "unknown" without git
#   UD3_FW_BUILD    "release" only if asked (--release, -Release or UD3_RELEASE_BUILD=1, which tools/release.ps1
#                   sets) AND the tree is clean AND HEAD is exactly on a v[0-9]* tag; otherwise "custom" (with a
#                   warning if release was asked for)
#   UD3_FW_DESCRIPTION  "3.1.0 (release, abc1234)", "custom, based on 3.0.1 (+119, 7758c10, modified)",
#                   "custom, based on 3.0.1 (7758c10)" (no tag), "custom, based on 3.0.1 (no git information)"
#   UD3_BUILD_DATE/TIME  local time of the run, like __DATE__ / __TIME__ ("Dec  5 2026", "14:02:07"): one build
#                   time for the whole build. Only the files that include version_info.h (cli_common.c, tsk_cli.c,
#                   tsk_min.c, TTerm.c) are compiled again because of it.
#
# A file common/ud3core/version_gen.keep keeps an existing version_gen.h as it is: tools/release.ps1 writes the
# header before the build and then removes the upload post-build command from its build copy, which so counts as
# modified (version_time.h is still written).
# Test hook for the simulator: UD3_FAKE_VERSION, UD3_FAKE_BUILD, UD3_FAKE_COMMIT, UD3_FAKE_AHEAD, UD3_FAKE_DIRTY
# replace the values from git, UD3_FAKE_TARGET (e.g. TQFP) the simulator's hw_target "SIM" (only in this script;
# a PSoC build ignores UD3_FAKE_HW_TARGET).

ROOT=$(cd "$(dirname "$0")/../.." 2>/dev/null && pwd -P)
[ -n "$ROOT" ] || exit 0
OUT="$ROOT/common/ud3core"

BASE=$(sed -n 's/^#define UD3_FW_BASE_VERSION "\([^"]*\)".*/\1/p' "$OUT/version_base.h" 2>/dev/null | head -n 1)
[ -n "$BASE" ] || BASE=unknown

RELEASE_REQ=0
[ "$1" = "--release" ] && RELEASE_REQ=1
[ "$UD3_RELEASE_BUILD" = "1" ] && RELEASE_REQ=1

is_version() {
    echo "$1" | grep -Eq '^[0-9]+(\.[0-9]+){0,3}$'
}

VERSION=$BASE
BUILD=custom
COMMIT=unknown
AHEAD=unknown
DIRTY=unknown
HAVE_GIT=0
NO_TAG=0

if command -v git >/dev/null 2>&1; then
    # only this repository (.git folder, or .git file of a worktree/submodule): a zip unpacked inside some other
    # repository must not take that repository's information
    if [ -e "$ROOT/.git" ]; then
        C=$(git -C "$ROOT" rev-parse --short=7 HEAD 2>/dev/null)
        if [ -n "$C" ]; then
            HAVE_GIT=1
            COMMIT=$C
            if S=$(git -C "$ROOT" status --porcelain --untracked-files=no 2>/dev/null); then
                if [ -z "$S" ]; then DIRTY=0; else DIRTY=1; fi
            fi
            D=$(git -C "$ROOT" describe --tags --long --match 'v[0-9]*' --match '[0-9]*' HEAD 2>/dev/null)
            T=$(echo "$D" | sed -n 's/^\(.*\)-\([0-9][0-9]*\)-g[0-9a-f][0-9a-f]*$/\1/p')
            A=$(echo "$D" | sed -n 's/^\(.*\)-\([0-9][0-9]*\)-g[0-9a-f][0-9a-f]*$/\2/p')
            if [ -n "$T" ] && is_version "${T#v}"; then
                VERSION=${T#v}
                AHEAD=$A
            else
                NO_TAG=1
            fi
            if [ $RELEASE_REQ = 1 ]; then
                X=$(git -C "$ROOT" describe --tags --exact-match --match 'v[0-9]*' HEAD 2>/dev/null)
                if [ "$DIRTY" = 0 ] && [ -n "$X" ] && is_version "${X#v}"; then
                    BUILD=release
                    VERSION=${X#v}
                    AHEAD=0
                else
                    echo "gen_version: release build requested, but the tree is modified or HEAD is not on a v* tag: custom" >&2
                fi
            fi
        fi
    fi
fi
if [ $RELEASE_REQ = 1 ] && [ $HAVE_GIT = 0 ]; then
    echo "gen_version: release build requested, but there is no git information: custom" >&2
fi

[ -n "$UD3_FAKE_VERSION" ] && VERSION=$UD3_FAKE_VERSION
[ -n "$UD3_FAKE_BUILD" ] && BUILD=$UD3_FAKE_BUILD
[ -n "$UD3_FAKE_COMMIT" ] && COMMIT=$UD3_FAKE_COMMIT && HAVE_GIT=1
[ -n "$UD3_FAKE_AHEAD" ] && AHEAD=$UD3_FAKE_AHEAD
[ -n "$UD3_FAKE_DIRTY" ] && DIRTY=$UD3_FAKE_DIRTY

if [ "$BUILD" = release ]; then
    DESC="$VERSION (release, $COMMIT)"
else
    P=""
    add() { if [ -z "$P" ]; then P=$1; else P="$P, $1"; fi; }
    if [ $HAVE_GIT = 1 ]; then
        [ "$AHEAD" != unknown ] && add "+$AHEAD"
        add "$COMMIT"
        [ "$DIRTY" = 1 ] && add "modified"
    else
        add "no git information"
    fi
    DESC="custom, based on $VERSION ($P)"
fi

# values are used inside C strings
clean() { echo "$1" | tr -d '"\\\r\n'; }

NEW=$(printf '%s\n' \
"/* Written by tools/version/gen_version at build time from git; not in git. See version_info.h. */" \
"#ifndef VERSION_GEN_H" \
"#define VERSION_GEN_H" \
"#define UD3_FW_VERSION \"$(clean "$VERSION")\"" \
"#define UD3_FW_BUILD \"$(clean "$BUILD")\"" \
"#define UD3_FW_COMMIT \"$(clean "$COMMIT")\"" \
"#define UD3_FW_AHEAD \"$(clean "$AHEAD")\"" \
"#define UD3_FW_DIRTY \"$(clean "$DIRTY")\"" \
"#define UD3_FW_DESCRIPTION \"$(clean "$DESC")\"" \
${UD3_FAKE_TARGET:+"#define UD3_FAKE_HW_TARGET \"$(clean "$UD3_FAKE_TARGET")\""} \
"#endif")
OLD=$(cat "$OUT/version_gen.h" 2>/dev/null)
if [ -f "$OUT/version_gen.keep" ] && [ -f "$OUT/version_gen.h" ]; then
    DESC="$(sed -n 's/^#define UD3_FW_DESCRIPTION "\(.*\)"$/\1/p' "$OUT/version_gen.h") (kept: version_gen.keep)"
elif [ "$NEW" != "$OLD" ]; then
    printf '%s\n' "$NEW" > "$OUT/version_gen.h.tmp" 2>/dev/null && mv -f "$OUT/version_gen.h.tmp" "$OUT/version_gen.h" 2>/dev/null \
        || echo "gen_version: cannot write $OUT/version_gen.h" >&2
fi

DATE=$(LC_ALL=C date '+%b %e %Y' 2>/dev/null)
TIME=$(LC_ALL=C date '+%H:%M:%S' 2>/dev/null)
printf '%s\n' \
"/* Written by tools/version/gen_version at every build: one build time for the whole build. Not in git. */" \
"#ifndef VERSION_TIME_H" \
"#define VERSION_TIME_H" \
"#define UD3_BUILD_DATE \"$DATE\"" \
"#define UD3_BUILD_TIME \"$TIME\"" \
"#endif" > "$OUT/version_time.h" 2>/dev/null || echo "gen_version: cannot write $OUT/version_time.h" >&2

echo "gen_version: UD3 firmware $DESC" >&2
exit 0
