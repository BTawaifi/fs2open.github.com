# Runs the stock heavy mission (no Alcubierre content; build/alcubierre-run/warp-stockperf-ab) once and prints one result line.
#   pwsh run_stock.ps1 -Exe fs2_open_baseline_AVX2.exe -Backend opengl -Label base-opengl-rep1
# The mod's own script writes data/stockperf.txt (frame statistics of mission seconds 3 to 18) and quits.
param(
    [Parameter(Mandatory)][string]$Exe,
    [ValidateSet('opengl', 'vulkan')][string]$Backend = 'opengl',
    [string]$Label = '',
    [ValidateRange(1, 86400)][int]$TimeoutSec = 120,
    [switch]$Fullscreen,
    [string]$FrameOut = ''
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'runner_process.ps1')
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$build = Join-Path $repo 'build'
$run = Join-Path $build 'alcubierre-run'
# Dedicated stock test mod, separate from the Alcubierre case tables and shader overlays.
$fixture = Join-Path $run 'warp-stockperf-ab'
$source = Join-Path $PSScriptRoot 'stock/data'
foreach ($asset in 'missions/stockheavy.fs2', 'tables/stockheavy-sct.tbm') {
    $target = Join-Path $fixture ('data/' + $asset)
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $target) | Out-Null
    Copy-Item -LiteralPath (Join-Path $source $asset) -Destination $target -Force
}
$result = Join-Path $fixture 'data/stockperf.txt'
if (Test-Path -LiteralPath $result) { Remove-Item -LiteralPath $result }
$frame = Join-Path $fixture 'data/frame.txt'
if (Test-Path -LiteralPath $frame) { Remove-Item -LiteralPath $frame }
$argList = @("-$Backend", '-soft_particles', '-portable_mode', '-render_res', '1920x1080', '-window_res', '1920x1080',
    '-no_unfocused_pause', '-noninteractive', '-nomovies', '-pilot', 'Alver', '-mod', 'warp-stockperf-ab', '-start_mission', 'stockheavy',
    '-nosound', '-no_vsync', '-no_fps_capping')
if (-not $Fullscreen) { $argList += '-window' }
$savedEnv = @{}
$p = $null
try {
    foreach ($key in [Environment]::GetEnvironmentVariables('Process').Keys) {
        if ($key -like 'ALCUBIERRE_*') {
            $savedEnv[$key] = [Environment]::GetEnvironmentVariable($key, 'Process')
            [Environment]::SetEnvironmentVariable($key, $null, 'Process')
        }
    }
    $p = Start-Process -FilePath (Join-Path $build "bin\Release\$Exe") -PassThru -WindowStyle Normal -WorkingDirectory $run -ArgumentList $argList
    if (-not $p.WaitForExit($TimeoutSec * 1000)) {
        throw "Stock A/B timed out: $Label exe=$Exe"
    }
    if ($p.ExitCode -ne 0) {
        throw "Stock A/B failed: $Label exe=$Exe exit=$($p.ExitCode)"
    }
} finally {
    try {
        if ($p) { Stop-AlcOwnedProcess $p }
    } finally {
        foreach ($key in $savedEnv.Keys) { [Environment]::SetEnvironmentVariable($key, $savedEnv[$key], 'Process') }
        if ($p) { $p.Dispose() }
    }
}
$line = if (Test-Path -LiteralPath $result -PathType Leaf) { (Get-Content -LiteralPath $result -Raw).Trim() }
if ($line -notmatch '^frames=[1-9]\d* p50_ms=[\d.]+ p99_ms=[\d.]+ max_ms=[\d.]+$') {
    throw "Missing or malformed stock timing evidence: $result"
}
if ($FrameOut) {
    if (-not (Test-Path -LiteralPath $frame -PathType Leaf)) { throw "Stock capture missing: $frame" }
    Copy-Item -LiteralPath $frame -Destination $FrameOut -Force
}
"$Label exe=$Exe exit=0 killed=False $line"

