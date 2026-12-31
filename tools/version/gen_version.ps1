# Writes common/ud3core/version_gen.h (only when it changed) and version_time.h (every run) from git.
# Windows PowerShell 5.1 or newer, nothing else needed. The same rules as gen_version.sh (described at its top),
# including common/ud3core/version_gen.keep; the UD3_FAKE_* test hook is only in gen_version.sh (simulator).
# Never fails: without git, a .git folder or tags it falls back to common/ud3core/version_base.h; always exits 0.
#
#   gen_version.ps1 [-Release]       -Release (or UD3_RELEASE_BUILD=1): fw_build=release, if the tree is clean and
#                                    HEAD is exactly on a v[0-9]* tag; otherwise custom (with a warning)
#
# PSoC Creator runs it as the Pre Build Command of UD3_TQFP and UD3_QFN (working directory: the .cydsn folder).
param([switch]$Release)

$ErrorActionPreference = 'Continue'

function Write-Note([string]$text) {
    # stdout: the build output shows it, and nothing looks like an error to PSoC Creator
    [Console]::Out.WriteLine("gen_version: $text")
}

# git with its output; $null when git can't be started
function Invoke-Git([string]$root, [string]$arguments) {
    try {
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = 'git'
        $psi.Arguments = "-C `"$root`" $arguments"
        $psi.UseShellExecute = $false
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.CreateNoWindow = $true
        $p = [System.Diagnostics.Process]::Start($psi)
        $errTask = $p.StandardError.ReadToEndAsync()
        $out = $p.StandardOutput.ReadToEnd()
        $p.WaitForExit()
        $null = $errTask.Result
        return @{ Code = $p.ExitCode; Out = $out.Trim() }
    } catch {
        return $null
    }
}

function Test-Version([string]$v) {
    return $v -match '^[0-9]+(\.[0-9]+){0,3}$'
}

function Get-CleanValue([string]$v) {
    return ($v -replace '["\\\r\n]', '')
}

try {
    $root = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
    $out = Join-Path $root 'common\ud3core'

    $base = 'unknown'
    try {
        foreach ($line in [System.IO.File]::ReadAllLines((Join-Path $out 'version_base.h'))) {
            if ($line -match '^#define UD3_FW_BASE_VERSION "([^"]*)"') { $base = $Matches[1]; break }
        }
    } catch { }

    $releaseReq = $Release.IsPresent -or ($env:UD3_RELEASE_BUILD -eq '1')

    $version = $base
    $build = 'custom'
    $commit = 'unknown'
    $ahead = 'unknown'
    $dirty = 'unknown'
    $haveGit = $false

    # only this repository (.git folder, or .git file of a worktree/submodule): a zip unpacked inside some other
    # repository must not take that repository's information
    if (Test-Path -LiteralPath (Join-Path $root '.git')) {
        $c = Invoke-Git $root 'rev-parse --short=7 HEAD'
        if ($c -and $c.Code -eq 0 -and $c.Out) {
            $haveGit = $true
            $commit = $c.Out
            $s = Invoke-Git $root 'status --porcelain --untracked-files=no'
            if ($s -and $s.Code -eq 0) {
                if ($s.Out -eq '') { $dirty = '0' } else { $dirty = '1' }
            }
            $d = Invoke-Git $root 'describe --tags --long --match "v[0-9]*" --match "[0-9]*" HEAD'
            if ($d -and $d.Code -eq 0 -and $d.Out -match '^(.*)-([0-9]+)-g[0-9a-f]+$') {
                $t = $Matches[1] -replace '^v', ''
                $a = $Matches[2]
                if (Test-Version $t) {
                    $version = $t
                    $ahead = $a
                }
            }
            if ($releaseReq) {
                $x = Invoke-Git $root 'describe --tags --exact-match --match "v[0-9]*" HEAD'
                $xv = ''
                if ($x -and $x.Code -eq 0) { $xv = $x.Out -replace '^v', '' }
                if ($dirty -eq '0' -and $xv -ne '' -and (Test-Version $xv)) {
                    $build = 'release'
                    $version = $xv
                    $ahead = '0'
                } else {
                    Write-Note 'release build requested, but the tree is modified or HEAD is not on a v* tag: custom'
                }
            }
        }
    }
    if ($releaseReq -and -not $haveGit) {
        Write-Note 'release build requested, but there is no git information: custom'
    }

    if ($build -eq 'release') {
        $desc = "$version (release, $commit)"
    } else {
        $parts = @()
        if ($haveGit) {
            if ($ahead -ne 'unknown') { $parts += "+$ahead" }
            $parts += $commit
            if ($dirty -eq '1') { $parts += 'modified' }
        } else {
            $parts += 'no git information'
        }
        $desc = "custom, based on $version ($($parts -join ', '))"
    }

    $nl = "`n"
    $gen = '/* Written by tools/version/gen_version at build time from git; not in git. See version_info.h. */' + $nl +
        '#ifndef VERSION_GEN_H' + $nl +
        '#define VERSION_GEN_H' + $nl +
        '#define UD3_FW_VERSION "' + (Get-CleanValue $version) + '"' + $nl +
        '#define UD3_FW_BUILD "' + (Get-CleanValue $build) + '"' + $nl +
        '#define UD3_FW_COMMIT "' + (Get-CleanValue $commit) + '"' + $nl +
        '#define UD3_FW_AHEAD "' + (Get-CleanValue $ahead) + '"' + $nl +
        '#define UD3_FW_DIRTY "' + (Get-CleanValue $dirty) + '"' + $nl +
        '#define UD3_FW_DESCRIPTION "' + (Get-CleanValue $desc) + '"' + $nl +
        '#endif' + $nl

    $utf8 = New-Object System.Text.UTF8Encoding($false)
    $genPath = Join-Path $out 'version_gen.h'
    $old = $null
    try { if (Test-Path -LiteralPath $genPath) { $old = [System.IO.File]::ReadAllText($genPath) } } catch { }
    if ((Test-Path -LiteralPath (Join-Path $out 'version_gen.keep')) -and $null -ne $old) {
        $desc = '(kept: version_gen.keep)'
        if ($old -match '#define UD3_FW_DESCRIPTION "([^"\r\n]*)"') { $desc = "$($Matches[1]) $desc" }
    } elseif ($old -ne $gen) {
        try { [System.IO.File]::WriteAllText($genPath, $gen, $utf8) } catch { Write-Note "cannot write $genPath" }
    }

    $inv = [System.Globalization.CultureInfo]::InvariantCulture
    $now = Get-Date
    $date = $now.ToString('MMM', $inv) + ' ' + ('{0,2}' -f $now.Day) + ' ' + $now.ToString('yyyy', $inv)
    $time = $now.ToString('HH:mm:ss', $inv)
    $tm = '/* Written by tools/version/gen_version at every build: one build time for the whole build. Not in git. */' + $nl +
        '#ifndef VERSION_TIME_H' + $nl +
        '#define VERSION_TIME_H' + $nl +
        '#define UD3_BUILD_DATE "' + $date + '"' + $nl +
        '#define UD3_BUILD_TIME "' + $time + '"' + $nl +
        '#endif' + $nl
    $timePath = Join-Path $out 'version_time.h'
    try { [System.IO.File]::WriteAllText($timePath, $tm, $utf8) } catch { Write-Note "cannot write $timePath" }

    Write-Note "UD3 firmware $desc"
} catch {
    Write-Note "skipped: $($_.Exception.Message)"
}
exit 0
