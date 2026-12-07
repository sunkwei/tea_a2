# scripts/test-all.ps1 -- run the whole test suite with one command.
#
#   pwsh -File scripts\test-all.ps1
#   pwsh -File scripts\test-all.ps1 -Exe build-mingw\bin\tea_agent.exe
#   pwsh -File scripts\test-all.ps1 -SkipUi
#
# Why a script instead of a long command line:
#
#   * one entry point for humans and for agents - the same command works on
#     Windows, in CI, and from a shell that does not care about quoting;
#   * the binary is picked here, so the caller does not have to repeat (and
#     mistype) a path to a file that is rebuilt anyway;
#   * every test gets the environment it needs (the toolchains' TEMP, CHROME_BIN),
#     which is otherwise a per-command chore;
#   * the summary at the end says what passed, so nobody has to scroll.
#
# Exit code 0 when everything passed, 1 otherwise.  A test that does not
# apply to this machine (a Windows program, a display nobody has) says so
# and leaves with 77 - the automake convention for "skipped".  The summary
# counts those apart from the passes and apart from the failures.

[CmdletBinding()]
param(
    [string]$Exe = "",
    [switch]$SkipUi,
    [switch]$SkipPython,
    [string]$Only = ""
)

$ErrorActionPreference = 'Continue'
$root = Split-Path -Parent $PSScriptRoot

# ---- which binary ------------------------------------------------------------
if (-not $Exe) {
    foreach ($candidate in @(
            'build-mingw\bin\tea_agent.exe',
            'build-gcc\bin\tea_agent.exe',
            'build\bin\tea_agent.exe')) {
        if (Test-Path (Join-Path $root $candidate)) { $Exe = $candidate; break }
    }
}
if (-not $Exe -or -not (Test-Path (Join-Path $root $Exe))) {
    Write-Host "no binary found; build first (scripts\build-mingw.bat)" -ForegroundColor Red
    exit 2
}
# ProviderPath, not Path: on a UNC path .Path carries the
# 'Microsoft.PowerShell.Core\FileSystem::' prefix, and the tests that
# read the path back (find_build and friends) would not recognise it.
$Exe = (Resolve-Path (Join-Path $root $Exe)).ProviderPath
Write-Host "binary: $Exe" -ForegroundColor Cyan

# ---- the environment the tests need -----------------------------------------
# The tests write their temporary files through TEMP/TMP, and some of them
# keep a SQLite database there - which needs a filesystem with real locking.
# A network share (or a repository on one) cannot: the broker then fails
# with 'database is locked'.  So the temp directory is local to the machine.
$tmp = Join-Path $env:LOCALAPPDATA 'tea-suite-tmp'
if (-not $env:LOCALAPPDATA) { $tmp = Join-Path $env:TEMP 'tea-suite-tmp' }
if (-not (Test-Path $tmp)) { New-Item -ItemType Directory -Force -Path $tmp | Out-Null }
$env:TEMP = $tmp
$env:TMP = $tmp
if (-not $env:CHROME_BIN) {
    foreach ($chrome in @(
            "$env:LOCALAPPDATA\Google\Chrome\Application\chrome.exe",
            'C:\Program Files\Google\Chrome\Application\chrome.exe',
            'C:\Program Files (x86)\Google\Chrome\Application\chrome.exe')) {
        if (Test-Path $chrome) { $env:CHROME_BIN = $chrome; break }
    }
}
$hasChrome = [bool]$env:CHROME_BIN

# Script scope: a function that does `$results += ...` would otherwise assign to a
# *local* copy and the summary would come out empty.
$script:results = @()
function Run-Step([string]$name, [scriptblock]$action) {
    if ($Only -and $name -notlike "*$Only*") { return }
    Write-Host ""
    Write-Host "== $name ==" -ForegroundColor Cyan
    $sw = [Diagnostics.Stopwatch]::StartNew()
    # $LASTEXITCODE holds the exit code of the last *native* command, so
    # a step that is not one (a .ps1 script) would inherit it - a skipped
    # test would then make the next step look skipped too.  Reset it.
    $global:LASTEXITCODE = 0
    $out = & $action 2>&1 | Out-String
    $code = $LASTEXITCODE
    $sw.Stop()
    $bad = @($out -split "`n" | Where-Object { $_ -match '^\s*FAIL\b' -or $_ -match 'CHECKS FAILED' })
    $passed = [regex]::Match($out, '(\d+)/(\d+) checks passed')
    $summary = if ($passed.Success) { "$($passed.Groups[1].Value)/$($passed.Groups[2].Value) checks" }
               elseif ($out -match 'ALL PASS') { 'all passed' }
               else { '' }
    # 77 is the skip code: the test does not apply to this machine.  That is
    # neither a pass nor a failure, and the summary says so.
    if ($code -eq 77) {
        $script:results += [pscustomobject]@{ name = $name; ok = $true; skipped = $true; note = 'skipped'; seconds = [int]$sw.Elapsed.TotalSeconds }
        Write-Host "  skipped ($([int]$sw.Elapsed.TotalSeconds)s) $name" -ForegroundColor Yellow
        return
    }
    if ($bad.Count -gt 0) {
        $script:results += [pscustomobject]@{ name = $name; ok = $false; skipped = $false; note = $summary; seconds = [int]$sw.Elapsed.TotalSeconds }
        Write-Host "  FAILED ($([int]$sw.Elapsed.TotalSeconds)s) $summary" -ForegroundColor Red
        $bad | Select-Object -First 8 | ForEach-Object { Write-Host "    $($_.Trim())" -ForegroundColor Red }
    } else {
        $script:results += [pscustomobject]@{ name = $name; ok = $true; skipped = $false; note = $summary; seconds = [int]$sw.Elapsed.TotalSeconds }
        Write-Host "  ok ($([int]$sw.Elapsed.TotalSeconds)s) $summary" -ForegroundColor Green
    }
}

# ---- the suite ----------------------------------------------------------------
Run-Step 'end-to-end (tests/e2e.ps1)' {
    & pwsh -NoProfile -File (Join-Path $root 'tests\e2e.ps1') -Exe $Exe
}

# The same globs the Linux runner walks (scripts/test-all.sh): every
# smoke_*.py, every smoke_*.mjs and every browser test.  A hand-written
# list goes stale - it did, and it named a test that no longer exists.
if (-not $SkipPython) {
    foreach ($s in (Get-ChildItem (Join-Path $root 'tests') -Filter 'smoke_*.py' | Sort-Object Name)) {
        if ($Only -and $s.Name -notlike "*$Only*") { continue }
        Run-Step $s.Name { & python $s.FullName $Exe }
    }
    # The node-only tests: the VT engine of the web terminal, the turn that
    # outlives the connection.  No browser, no account.
    foreach ($m in (Get-ChildItem (Join-Path $root 'tests') -Filter 'smoke_*.mjs' | Sort-Object Name)) {
        if ($Only -and $m.Name -notlike "*$Only*") { continue }
        Run-Step $m.Name { & node $m.FullName $Exe }
    }
}

Run-Step 'windows autostart (tests/autostart.ps1)' {
    & pwsh -NoProfile -File (Join-Path $root 'tests\autostart.ps1') -Exe $Exe
}
Run-Step 'relink while running (tests/relink-while-running.ps1)' {
    & pwsh -NoProfile -File (Join-Path $root 'tests\relink-while-running.ps1') -Exe $Exe
}

if (-not $SkipUi) {
    if ($hasChrome) {
        foreach ($u in (Get-ChildItem (Join-Path $root 'tests') -Filter 'ui_*.mjs' | Sort-Object Name)) {
            if ($Only -and $u.Name -notlike "*$Only*") { continue }
            Run-Step $u.Name { & node $u.FullName $Exe }
        }
    } else {
        Write-Host ""
        Write-Host "== browser tests skipped (no chrome) ==" -ForegroundColor Yellow
    }
}

# ---- summary -----------------------------------------------------------------
Write-Host ""
$failed = @($results | Where-Object { -not $_.ok })
$skipped = @($results | Where-Object { $_.skipped })
$color = if ($failed.Count -eq 0) { 'Green' } else { 'Red' }
Write-Host ("{0}/{1} steps passed" -f ($results.Count - $failed.Count - $skipped.Count), $results.Count) -ForegroundColor $color
if ($skipped.Count -gt 0) {
    Write-Host ("{0} skipped (not applicable to this machine)" -f $skipped.Count) -ForegroundColor Yellow
}
$results | ForEach-Object {
    $mark = if ($_.skipped) { 'skip' } elseif ($_.ok) { 'ok' } else { 'FAIL' }
    Write-Host ("  {0,-5} {1,-46} {2,4}s {3}" -f $mark, $_.name, $_.seconds, $_.note)
}
if ($failed.Count -gt 0) { exit 1 }
exit 0
