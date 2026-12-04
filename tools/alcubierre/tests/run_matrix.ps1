# Runs a whole check matrix unattended (cases x APIs x lens modes x repeats, new and old exe interleaved), validates every
# run, and writes OutRoot\summary.md through matrix_summary.py.
#
#   pwsh run_matrix.ps1 -OutRoot ..\..\..\build\alcubierre-perf-evidence\batch7\check -Cases g2,g3,g6,g8 -Modes full,adaptive `
#        -Repeats 3 -OldExe fs2_open_before_batch7_AVX2.exe [-Display 1 -FpsCap 60] [-OverlayDir path] [-Capture]
#
# Run tags are t-<case>-<mode>-<api>[-old]-r<n>. Within one repeat every (case, api, mode) runs the new exe and then the old
# one, so a slow stretch of the machine hits both. A run is marked INVALID (valid.txt, excluded from the medians) when the
# exe did not exit 0, the perf file is empty, the engine's log does not show the requested diagnostic variables or overlay
# shaders as active (new exe only: the old one has no such log line), or shaders of an overlay are loaded without one.
# Every scenario must also report completion in its test log.
param(
    [Parameter(Mandatory)][string]$OutRoot,
    [ValidatePattern('^[a-z0-9]+$')][string[]]$Cases = @('g2', 'g3', 'g6', 'g8'),
    [ValidateSet('opengl', 'vulkan')][string[]]$Apis = @('opengl', 'vulkan'),
    [ValidatePattern('^[a-z]+$')][string[]]$Modes = @('full', 'adaptive'),
    [ValidateRange(1, 1000)][int]$Repeats = 3,
    [string]$NewExe = 'fs2_open_26_3_0_x64_AVX2.exe',
    [string]$OldExe = '',
    [int]$Display = -1,
    [int]$FpsCap = 0,
    [switch]$Uncapped,
    [switch]$Capture,
    [string[]]$EnvPairs = @(),
    [string]$OverlayDir = '',
    [int]$TimeoutSec = 150,
    [ValidatePattern('^[a-z0-9]+$')][string]$Prefix = 't'
)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$repo = (Resolve-Path (Join-Path $here '..\..\..')).Path
$OutRoot = [IO.Path]::GetFullPath($OutRoot, (Get-Location).Path)
New-Item -ItemType Directory -Force -Path $OutRoot | Out-Null
if (Get-ChildItem -LiteralPath $OutRoot -Force | Select-Object -First 1) {
    throw "Matrix output is not empty: $OutRoot. Choose a fresh OutRoot."
}
$runCase = Join-Path $here 'run_case.ps1'
$modData = Join-Path $repo 'build\alcubierre-run\alcubierre-tests\data'
$started = Get-Date

function Test-RunValid([string]$dir, [string]$exeKind, [string[]]$wantedEnv, [bool]$overlay) {
    $why = @()
    $run = Join-Path $dir 'run.txt'
    if (-not (Test-Path -LiteralPath $run)) { return 'INVALID: no run.txt' }
    $text = Get-Content -LiteralPath $run -Raw
    if ($text -notmatch '\bexit=0 killed=False\b' -or $text -match '\btimed_out=True\b') { $why += 'exit status, killed or timeout' }
    $perf = Join-Path $dir 'perf.csv'
    if (-not (Test-Path -LiteralPath $perf) -or (Get-Content -LiteralPath $perf | Measure-Object).Count -lt 100) { $why += 'perf.csv missing or short' }
    # The test script exits 0 after both a successful scene and its own timeout.
    $caseLog = Get-Content -LiteralPath (Join-Path $dir 'test-log.txt') -Raw -ErrorAction SilentlyContinue
    if ($caseLog -notmatch '(?m)^[\d.]+ f\d+ quit [^\r\n]+ finished\r?$') {
        $why += 'no successful scene completion in test-log.txt'
    }
    if ($caseLog -match '(?m)^[\d.]+ f\d+ (quit scene timeout|update error)\b') {
        $why += 'scene timeout or script error'
    }
    if ($exeKind -eq 'new') {
        $out = Get-Content -LiteralPath (Join-Path $dir 'stdout.txt') -Raw -ErrorAction SilentlyContinue
        if ($out -notmatch 'Alcubierre lens config:') { $why += 'no lens config log line' }
        else {
            $line = ($out -split "`n" | Where-Object { $_ -match 'Alcubierre lens config:' } | Select-Object -First 1)
            foreach ($w in $wantedEnv) { if ($line -notmatch [regex]::Escape($w)) { $why += "env not active: $w" } }
        }
        $hasExternal = $out -match 'Shader: external source'
        if ($overlay -and -not $hasExternal) { $why += 'overlay shaders not loaded' }
        if (-not $overlay -and $hasExternal) { $why += 'external shaders loaded without overlay' }
    }
    if ($why.Count) { return 'INVALID: ' + ($why -join '; ') }
    return 'valid'
}

if (-not $OverlayDir) { Remove-Item -Recurse -Force (Join-Path $modData 'effects') -ErrorAction SilentlyContinue }
$rows = 0
foreach ($rep in 1..$Repeats) {
    foreach ($case in $Cases) {
        foreach ($api in $Apis) {
            foreach ($mode in $Modes) {
                $kinds = @(, @('new', $NewExe))
                if ($OldExe) { $kinds += , @('old', $OldExe) }
                foreach ($k in $kinds) {
                    $suffix = ''
                    if ($k[0] -eq 'old') { $suffix = '-old' }
                    $tag = "$Prefix-$case-$mode-$api$suffix-r$rep"
                    $p = @{ Case = $case; Backend = $api; Tag = $tag; Exe = $k[1]; LensRes = $mode; OutRoot = $OutRoot; TimeoutSec = $TimeoutSec }
                    if ($Display -ge 0) { $p.Display = $Display }
                    if ($FpsCap -gt 0) { $p.FpsCap = $FpsCap }
                    if ($Uncapped) { $p.Uncapped = $true }
                    if ($Capture) { $p.Capture = $true }
                    if ($EnvPairs.Count) { $p.EnvPairs = $EnvPairs }
                    if ($OverlayDir) { $p.OverlayDir = $OverlayDir }
                    if ($k[0] -eq 'old') { $p.OldTables = $true }
                    $dir = Join-Path $OutRoot $tag
                    $runnerError = $null
                    try {
                        $null = & $runCase @p
                    } catch {
                        $runnerError = $_
                        Set-Content -LiteralPath (Join-Path $OutRoot "$tag.error.txt") -Value $_.Exception.Message
                    }
                    $wanted = @("ALCUBIERRE_LENS_RES=$mode") + @($EnvPairs)
                    $v = 'INVALID: no run directory'
                    if ($runnerError) {
                        $v = 'INVALID: runner error (see error.txt)'
                    } elseif (Test-Path -LiteralPath $dir) {
                        $v = Test-RunValid $dir $k[0] $wanted ([bool]$OverlayDir)
                    }
                    New-Item -ItemType Directory -Force -Path $dir | Out-Null
                    Set-Content -LiteralPath (Join-Path $dir 'valid.txt') -Value $v
                    Write-Host "$tag $v"
                    $rows++
                    if ($runnerError -and $runnerError.Exception.Data['AlcOwnedProcessStillRunning']) {
                        throw $runnerError
                    }
                }
            }
        }
    }
}
$elapsed = [int]((Get-Date) - $started).TotalSeconds
Set-Content -LiteralPath (Join-Path $OutRoot 'matrix-elapsed.txt') -Value "runs=$rows elapsed_s=$elapsed"
& python (Join-Path $here 'matrix_summary.py') $OutRoot --target 16.7
if ($LASTEXITCODE -ne 0) { throw "matrix_summary.py failed: $LASTEXITCODE" }
