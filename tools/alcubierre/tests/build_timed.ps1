# Builds the Freespace2 Release target with the standard command and writes the log, the elapsed time and the exe hash.
#   pwsh build_timed.ps1 -OutDir ..\..\..\build\alcubierre-perf-evidence\batch7\build -Tag final [-Incremental] [-NoX64Tools]
# -Incremental sets _LINK_=/LTCG:INCREMENTAL for this process only (intermediate builds; the user's CMake cache is untouched).
# -NoX64Tools leaves out /p:PreferredToolArchitecture=x64 (to time the 32-bit linker host of the cached toolset).
param(
    [Parameter(Mandatory)][string]$OutDir,
    [string]$Tag = 'build',
    [switch]$Incremental,
    [switch]$NoX64Tools
)
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
New-Item -ItemType Directory -Force $OutDir | Out-Null
$OutDir = (Resolve-Path $OutDir).Path
$log = Join-Path $OutDir "$Tag.log"
if ($Incremental) { $env:_LINK_ = '/LTCG:INCREMENTAL' }
$extra = @('/m')
if (-not $NoX64Tools) { $extra += '/p:PreferredToolArchitecture=x64' }
$sw = [Diagnostics.Stopwatch]::StartNew()
Set-Location $repo
cmake --build build --config Release --target Freespace2 -- @extra *> $log
$code = $LASTEXITCODE
$seconds = [int]$sw.Elapsed.TotalSeconds
Remove-Item Env:\_LINK_ -ErrorAction SilentlyContinue
$exe = Join-Path $repo 'build\bin\Release\fs2_open_26_3_0_x64_AVX2.exe'
$hash = if (Test-Path $exe) { (Get-FileHash $exe -Algorithm SHA256).Hash } else { 'none' }
$errors = (Select-String -Path $log -Pattern 'error C|error LNK|fatal error' | Measure-Object).Count
"exit=$code seconds=$seconds incremental=$($Incremental.IsPresent) x64tools=$(-not $NoX64Tools.IsPresent) errors=$errors exe-sha256=$hash" | Set-Content (Join-Path $OutDir "$Tag-result.txt")
Get-Content (Join-Path $OutDir "$Tag-result.txt")
