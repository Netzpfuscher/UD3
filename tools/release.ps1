<#
.SYNOPSIS
    Builds the UD3 release firmware (TQFP and QFN) for the release tag HEAD is on and collects the files to upload.

.DESCRIPTION
    Windows PowerShell 5.1 or newer, git and PSoC Creator 4.3/4.4 (cyprjmgr.exe). Nothing is uploaded, tagged or
    committed; the working tree is not changed (output goes to release\<version>, which is gitignored).

    1. Checks: tracked files unchanged (git status), HEAD exactly on a tag vMAJOR.MINOR.PATCH, and
       common/ud3core/version_base.h says the same version.
    2. Clones the tag into a build folder (default %TEMP%\ud3-release\<version>; short, PSoC Creator has path limits).
    3. Writes the version header there with tools\version\gen_version.ps1 -Release and checks it says "release".
       Then marks it as kept (common\ud3core\version_gen.keep), removes the post-build commands of UD3_TQFP and
       UD3_QFN in the build copy (the TQFP Release one uploads and flashes a coil with ftp.txt) and deletes ftp.txt
       there.
    4. Builds UARTldr_TQFP, UD3_TQFP, UARTldr_QFN, UD3_QFN in Release with cyprjmgr (the bootloaders first: the
       firmware needs their .hex/.elf).
    5. Copies UD3_TQFP.cyacd/.hex and UD3_QFN.cyacd/.hex to release\<version>\ and writes manifest.json (version,
       tag, commit; per file the target, the chip ID from the .cyacd header, size and sha256), plus the build logs.

    If the command-line build fails, the build folder stays: open its UD31.cywrk in PSoC Creator, build the four
    projects in Release there, then run this script again with -CollectOnly -BuildDir <that folder>.

.PARAMETER BuildDir
    Build folder (deleted and created again unless -CollectOnly). Default %TEMP%\ud3-release\<version>.

.PARAMETER OutDir
    Output folder. Default <repository>\release\<version>.

.PARAMETER CollectOnly
    Don't clone or build: only check and collect the files from an existing build folder.

.PARAMETER CyPrjMgr
    Path of cyprjmgr.exe. Default: the newest PSoC Creator under Program Files (x86)\Cypress.

.PARAMETER Targets
    Which firmware to build and collect: TQFP, QFN or both (default). For a release without the other one while it
    does not build (UD3_QFN does not link at 7758c10).

.PARAMETER TestOldTag
    Only for testing this script on a tag from before version info (e.g. v3.0.1): copies tools\version and
    version_base.h of this checkout into the build copy. That firmware does not report its version.

.EXAMPLE
    git checkout v3.1.0
    powershell -NoProfile -ExecutionPolicy Bypass -File tools\release.ps1
#>
param(
    [string]$BuildDir,
    [string]$OutDir,
    [switch]$CollectOnly,
    [string]$CyPrjMgr,
    [switch]$TestOldTag,
    [string[]]$Targets = @('TQFP', 'QFN')
)

$ErrorActionPreference = 'Stop'

function Stop-Release([string]$text) {
    Write-Host ''
    Write-Host "release: $text" -ForegroundColor Red
    exit 1
}

function Invoke-Git([string]$dir, [string[]]$gitArgs) {
    $old = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $out = & git -C $dir @gitArgs 2>$null
        return @{ Code = $LASTEXITCODE; Out = (($out | Out-String).Trim()) }
    } finally {
        $ErrorActionPreference = $old
    }
}

function Get-Sha256([string]$path) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    $fs = [System.IO.File]::OpenRead($path)
    try { return (($sha.ComputeHash($fs) | ForEach-Object { $_.ToString('x2') }) -join '') } finally { $fs.Dispose(); $sha.Dispose() }
}

$root = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
if (-not (Get-Command git -ErrorAction SilentlyContinue)) { Stop-Release 'git is not on PATH.' }
if (-not (Test-Path -LiteralPath (Join-Path $root '.git'))) { Stop-Release "$root is not a git repository." }

# 1. checks in the repository
$status = Invoke-Git $root @('status', '--porcelain', '--untracked-files=no')
if ($status.Code -ne 0) { Stop-Release 'git status failed.' }
if ($status.Out -ne '') { Stop-Release "tracked files are modified; a release is built only from a clean tree:`n$($status.Out)" }
$tagRes = Invoke-Git $root @('describe', '--tags', '--exact-match', '--match', 'v[0-9]*', 'HEAD')
if ($tagRes.Code -ne 0 -or $tagRes.Out -eq '') {
    Stop-Release 'HEAD is not on a release tag (vMAJOR.MINOR.PATCH). Tag the release commit first, e.g. git tag -a v3.1.0 -m "UD3 firmware 3.1.0".'
}
$tag = ($tagRes.Out -split "`r?`n")[0]
if ($tag -notmatch '^v([0-9]+\.[0-9]+\.[0-9]+)$') { Stop-Release "tag $tag is not vMAJOR.MINOR.PATCH." }
$version = $Matches[1]
$base = $null
foreach ($line in [System.IO.File]::ReadAllLines((Join-Path $root 'common\ud3core\version_base.h'))) {
    if ($line -match '^#define UD3_FW_BASE_VERSION "([^"]*)"') { $base = $Matches[1]; break }
}
if ($base -ne $version) {
    Stop-Release "common/ud3core/version_base.h says `"$base`", the tag says $version. Set UD3_FW_BASE_VERSION to `"$version`" in the release commit (and move the tag to it)."
}
$commit = (Invoke-Git $root @('rev-parse', 'HEAD')).Out
Write-Host "release: UD3 firmware $version, tag $tag, commit $commit"

if (-not $BuildDir) { $BuildDir = Join-Path $env:TEMP "ud3-release\$version" }
if (-not $OutDir) { $OutDir = Join-Path $root "release\$version" }
$BuildDir = [System.IO.Path]::GetFullPath($BuildDir)
$OutDir = [System.IO.Path]::GetFullPath($OutDir)
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$projects = @(
    @{ Name = 'UARTldr_TQFP'; Dir = 'UARTldr_TQFP.cydsn'; For = 'TQFP' },
    @{ Name = 'UD3_TQFP'; Dir = 'UD3_TQFP.cydsn'; Target = 'TQFP'; For = 'TQFP' },
    @{ Name = 'UARTldr_QFN'; Dir = 'UARTldr_QFN.cydsn'; For = 'QFN' },
    @{ Name = 'UD3_QFN'; Dir = 'UD3_QFN.cydsn'; Target = 'QFN'; For = 'QFN' }
) | Where-Object { $Targets -contains $_.For }
if (-not $projects) { Stop-Release '-Targets must name TQFP and/or QFN.' }
$genH = Join-Path $BuildDir 'common\ud3core\version_gen.h'

if (-not $CollectOnly) {
    # 2. build copy of the tag
    if (Test-Path -LiteralPath $BuildDir) { Remove-Item -LiteralPath $BuildDir -Recurse -Force }
    New-Item -ItemType Directory -Force -Path (Split-Path $BuildDir) | Out-Null
    $clone = Invoke-Git $root @('clone', '--quiet', '--no-hardlinks', '--branch', $tag, $root, $BuildDir)
    if ($clone.Code -ne 0) { Stop-Release "git clone of $tag into $BuildDir failed." }
    # submodules (common/Modules/*): from the checked-out ones of this repository if there, else from their URL
    $subs = Invoke-Git $BuildDir @('config', '--file', '.gitmodules', '--get-regexp', '^submodule\..*\.path$')
    foreach ($line in ($subs.Out -split "`r?`n" | Where-Object { $_ })) {
        $name = ($line -split ' ', 2)[0] -replace '^submodule\.', '' -replace '\.path$', ''
        $path = ($line -split ' ', 2)[1]
        $local = Join-Path $root $path
        if (Test-Path -LiteralPath (Join-Path $local '.git')) {
            Invoke-Git $BuildDir @('config', "submodule.$name.url", $local) | Out-Null
        }
    }
    $sub = Invoke-Git $BuildDir @('-c', 'protocol.file.allow=always', 'submodule', 'update', '--init', '--recursive')
    if ($sub.Code -ne 0) {
        # the local checkout may not have the commit: the URLs from .gitmodules
        Invoke-Git $BuildDir @('submodule', 'sync', '--recursive') | Out-Null
        $sub = Invoke-Git $BuildDir @('submodule', 'update', '--init', '--recursive')
        if ($sub.Code -ne 0) { Stop-Release "git submodule update in $BuildDir failed." }
    }

    # 3. version header (release), kept during the build; no upload post-build in the build copy
    if (-not (Test-Path -LiteralPath (Join-Path $BuildDir 'tools\version\gen_version.ps1'))) {
        if (-not $TestOldTag) { Stop-Release "$tag has no tools\version\gen_version.ps1: it is from before version info and can't be released with this script." }
        Write-Host "release: -TestOldTag: copying tools\version and version_base.h into the build copy (this firmware does not report its version)" -ForegroundColor Yellow
        Copy-Item -LiteralPath (Join-Path $root 'tools\version') -Destination (Join-Path $BuildDir 'tools\version') -Recurse -Force
        Copy-Item -LiteralPath (Join-Path $root 'common\ud3core\version_base.h') -Destination (Join-Path $BuildDir 'common\ud3core\') -Force
    }
    $env:UD3_RELEASE_BUILD = '1'
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $BuildDir 'tools\version\gen_version.ps1') -Release
    if (-not (Test-Path -LiteralPath $genH)) { Stop-Release "the generator wrote no $genH." }
    $gen = [System.IO.File]::ReadAllText($genH)
    if ($gen -notmatch '#define UD3_FW_BUILD "release"' -or $gen -notmatch "#define UD3_FW_VERSION `"$([regex]::Escape($version))`"") {
        Stop-Release "the generator did not confirm a release build:`n$gen"
    }
    [System.IO.File]::WriteAllText((Join-Path $BuildDir 'common\ud3core\version_gen.keep'), "written by tools/release.ps1`n")
    $latin1 = [System.Text.Encoding]::GetEncoding(28591)
    $cyprjs = Get-ChildItem -LiteralPath $BuildDir -Recurse -Include '*.cyprj', '*.cyprj.*' -File | Where-Object { $_.FullName -notlike '*\.git\*' }
    foreach ($f in $cyprjs) {
        $text = [System.IO.File]::ReadAllText($f.FullName, $latin1)
        $n = ([regex]::Matches($text, 'Post Build Commands" v="[^"]+"')).Count
        if ($n -gt 0) {
            $text = [regex]::Replace($text, '(Post Build Commands" v=")[^"]+(")', '$1$2')
            [System.IO.File]::WriteAllText($f.FullName, $text, $latin1)
            Write-Host "release: removed $n post-build command(s) of $($f.Name) in the build copy"
        }
        if ([regex]::IsMatch([System.IO.File]::ReadAllText($f.FullName, $latin1), 'Post Build Commands" v="[^"]+"')) {
            Stop-Release "a post-build command is left in $($f.FullName); not building."
        }
    }
    Get-ChildItem -LiteralPath $BuildDir -Recurse -Filter 'ftp.txt' -File | Where-Object { $_.FullName -notlike '*\.git\*' } | Remove-Item -Force

    # 4. build
    if (-not $CyPrjMgr) {
        $found = Get-ChildItem -Path "${env:ProgramFiles(x86)}\Cypress\PSoC Creator\*\PSoC Creator\bin\cyprjmgr.exe" -ErrorAction SilentlyContinue |
            Sort-Object { [version]($_.FullName -replace '.*\\PSoC Creator\\([0-9.]+)\\.*', '$1') } -Descending | Select-Object -First 1
        if ($found) { $CyPrjMgr = $found.FullName }
    }
    $manual = "Build by hand: open $BuildDir\UD31.cywrk in PSoC Creator, choose Release, build UARTldr_TQFP, UD3_TQFP, UARTldr_QFN and UD3_QFN (the build copy has no upload post-build), then run`n  powershell -NoProfile -ExecutionPolicy Bypass -File tools\release.ps1 -CollectOnly -BuildDir `"$BuildDir`""
    if (-not $CyPrjMgr -or -not (Test-Path -LiteralPath $CyPrjMgr)) { Stop-Release "cyprjmgr.exe of PSoC Creator not found (use -CyPrjMgr).`n$manual" }
    foreach ($p in $projects) {
        $log = Join-Path $OutDir "build-$($p.Name).log"
        Write-Host "release: building $($p.Name) (Release), log $log"
        $old = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        & $CyPrjMgr -wrk (Join-Path $BuildDir 'UD31.cywrk') -prj $p.Name -c Release -rebuild *> $log
        $code = $LASTEXITCODE
        $ErrorActionPreference = $old
        if ($code -ne 0) {
            Get-Content -LiteralPath $log | Select-String -Pattern 'error' | Select-Object -First 15 | ForEach-Object { Write-Host "  $($_.Line)" }
            Stop-Release "cyprjmgr failed for $($p.Name) (exit $code, log $log).`n$manual"
        }
    }
}

# 5. collect
if (-not (Test-Path -LiteralPath $genH)) { Stop-Release "no ${genH}: was $BuildDir built by this script?" }
$gen = [System.IO.File]::ReadAllText($genH)
if ($gen -notmatch '#define UD3_FW_BUILD "release"' -or $gen -notmatch "#define UD3_FW_VERSION `"$([regex]::Escape($version))`"") {
    Stop-Release "the version header in the build folder does not say release $version :`n$gen"
}
$buildCommit = (Invoke-Git $BuildDir @('rev-parse', 'HEAD')).Out
if ($buildCommit -ne $commit) { Stop-Release "the build folder is commit $buildCommit, the tag is $commit." }

$assets = @()
foreach ($p in $projects | Where-Object { $_.Target }) {
    $cyacd = Get-ChildItem -LiteralPath (Join-Path $BuildDir "$($p.Dir)\CortexM3") -Recurse -Filter "$($p.Name).cyacd" -File -ErrorAction SilentlyContinue |
        Where-Object { $_.Directory.Name -eq 'Release' } | Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not $cyacd) { Stop-Release "$($p.Name).cyacd (Release) not found under $BuildDir\$($p.Dir)\CortexM3." }
    $hex = Join-Path $cyacd.DirectoryName "$($p.Name).hex"
    if (-not (Test-Path -LiteralPath $hex)) { Stop-Release "$hex not found." }
    $header = (Get-Content -LiteralPath $cyacd.FullName -TotalCount 1).Trim()
    if ($header -notmatch '^[0-9A-Fa-f]{12}$') { Stop-Release "unexpected .cyacd header '$header' in $($cyacd.FullName)." }
    $chipId = $header.Substring(0, 8).ToUpperInvariant()
    foreach ($f in @($cyacd.FullName, $hex)) {
        $name = Split-Path $f -Leaf
        Copy-Item -LiteralPath $f -Destination (Join-Path $OutDir $name) -Force
        $assets += [ordered]@{
            name = $name
            target = $p.Target
            chip_id = $chipId
            size = (Get-Item -LiteralPath $f).Length
            sha256 = Get-Sha256 $f
        }
    }
}
$buildTime = ''
$timeH = Join-Path $BuildDir 'common\ud3core\version_time.h'
if (Test-Path -LiteralPath $timeH) {
    $t = [System.IO.File]::ReadAllText($timeH)
    if ($t -match 'UD3_BUILD_DATE "([^"]*)"') { $buildTime = $Matches[1] }
    if ($t -match 'UD3_BUILD_TIME "([^"]*)"') { $buildTime = "$buildTime $($Matches[1])" }
}
$manifest = [ordered]@{
    version = $version
    tag = $tag
    commit = $commit
    build_time = $buildTime
    assets = $assets
}
$json = $manifest | ConvertTo-Json -Depth 5
[System.IO.File]::WriteAllText((Join-Path $OutDir 'manifest.json'), $json + "`n", (New-Object System.Text.UTF8Encoding($false)))

Write-Host ''
Write-Host "release: UD3 firmware $version ready in $OutDir"
Get-ChildItem -LiteralPath $OutDir -File | Where-Object { $_.Name -notlike 'build-*.log' } | ForEach-Object { Write-Host "  $($_.Name)" }
Write-Host ''
Write-Host "Next (by hand): git push origin $tag, then on GitHub (Netzpfuscher/UD3) create the release for $tag and"
Write-Host 'attach the files listed above (.cyacd, .hex, manifest.json); publish it as a normal release (not a prerelease).'
exit 0
