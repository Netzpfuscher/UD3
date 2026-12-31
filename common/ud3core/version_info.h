/*
 * Version of this firmware build and the hardware it is built for (feature strings fw_* / hw_*, "version" command,
 * startup text).
 *
 * The values come from version_gen.h and version_time.h, which tools/version/gen_version.ps1 (PSoC Creator pre-build
 * command) and tools/version/gen_version.sh (simulator Makefile) write at build time from git (not in git themselves).
 * Without them (the generator never ran) the build still works: "custom", based on version_base.h, the compile time.
 *
 * Rules of the generator (in full at the top of tools/version/gen_version.sh):
 *   UD3_FW_VERSION  nearest release tag (vX.Y.Z, also old tags without "v"), "v" removed; version_base.h without git/tags
 *   UD3_FW_BUILD    "release" only for the release script (UD3_RELEASE_BUILD=1) on a clean tree exactly on a v* tag,
 *                   else "custom"
 *   UD3_FW_COMMIT   short commit hash, "unknown" without git
 *   UD3_FW_AHEAD    commits after that tag, "unknown" without git or tags
 *   UD3_FW_DIRTY    "1" if tracked files differ from the commit (untracked files don't count), "0", "unknown"
 *   UD3_FW_DESCRIPTION  the same for people, e.g. "custom, based on 3.0.1 (+119, 7758c10, modified)"
 */
#ifndef VERSION_INFO_H
#define VERSION_INFO_H

#include "version_base.h"
#include "hardware.h"

#if defined(__has_include)
#if __has_include("version_gen.h")
#include "version_gen.h"
#endif
#if __has_include("version_time.h")
#include "version_time.h"
#endif
#endif

#ifndef UD3_FW_VERSION
#define UD3_FW_VERSION UD3_FW_BASE_VERSION
#define UD3_FW_BUILD "custom"
#define UD3_FW_COMMIT "unknown"
#define UD3_FW_AHEAD "unknown"
#define UD3_FW_DIRTY "unknown"
#define UD3_FW_DESCRIPTION "custom, based on " UD3_FW_BASE_VERSION " (built without version information)"
#endif

/* One build time for the whole build (from the generator); without it the compile time of the file */
#ifndef UD3_BUILD_DATE
#define UD3_BUILD_DATE __DATE__
#define UD3_BUILD_TIME __TIME__
#endif

/* Hardware the build is for (hardware.h of each project); the simulator can pretend to be another target for tests
 * (UD3_FAKE_TARGET=TQFP when building it, see gen_version.sh) */
#if defined(UD3_HW_IS_SIM) && defined(UD3_FAKE_HW_TARGET)
#undef UD3_HW_TARGET
#define UD3_HW_TARGET UD3_FAKE_HW_TARGET
#endif
#ifndef UD3_HW_TARGET
#define UD3_HW_TARGET "unknown"
#endif
#ifndef UD3_HW_CHIP
#define UD3_HW_CHIP "unknown"
#endif

#endif
