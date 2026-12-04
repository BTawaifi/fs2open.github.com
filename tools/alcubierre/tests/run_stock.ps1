# Runs the stock heavy mission (no Alcubierre content; build/alcubierre-run/warp-stockperf) once and prints one result line.
#   pwsh run_stock.ps1 -Exe fs2_open_baseline_AVX2.exe -Backend opengl -Label base-opengl-rep1
# The mod's own script writes data/stockperf.txt (frame statistics of mission seconds 3 to 18) and quits.
param(
    [Parameter(Mandatory)][string]$Exe,
    [ValidateSet('opengl', 'vulkan')][string]$Backend = 'opengl',
    [string]$Label = '',
    [int]$TimeoutSec = 120,
    [switch]$Fullscreen,
    [string]$FrameOut = ''
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$build = Join-Path $repo 'build'
$run = Join-Path $build 'alcubierre-run'
$result = Join-Path $run 'warp-stockperf\data\stockperf.txt'
Remove-Item -LiteralPath $result -ErrorAction SilentlyContinue
$frame = Join-Path $run 'warp-stockperf\data\frame.txt'
Remove-Item -LiteralPath $frame -ErrorAction SilentlyContinue
foreach ($stale in [Environment]::GetEnvironmentVariables('Process').Keys) {
    if ($stale -like 'ALCUBIERRE_*') { [Environment]::SetEnvironmentVariable($stale, $null, 'Process') }
}
$argList = @("-$Backend", '-soft_particles', '-portable_mode', '-render_res', '1920x1080', '-window_res', '1920x1080',
    '-no_unfocused_pause', '-noninteractive', '-nomovies', '-pilot', 'Alver', '-mod', 'warp-stockperf', '-start_mission', 'stockheavy',
    '-nosound', '-no_vsync', '-no_fps_capping')
if (-not $Fullscreen) { $argList += '-window' }
$p = Start-Process -FilePath (Join-Path $build "bin\Release\$Exe") -PassThru -WindowStyle Normal -WorkingDirectory $run -ArgumentList $argList
$null = $p.WaitForExit($TimeoutSec * 1000)
$killed = $false
if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(); $killed = $true }
if ($FrameOut -and (Test-Path -LiteralPath $frame)) { Copy-Item -LiteralPath $frame -Destination $FrameOut -Force }
$line = if (Test-Path -LiteralPath $result) { (Get-Content -LiteralPath $result -Raw).Trim() } else { 'no result' }
"$Label exe=$Exe exit=$($p.ExitCode) killed=$killed $line"

