# One check pass of a batch: every mission on both APIs, the 60 Hz timing with old/new pairs, uncapped timing in Full and
# Adaptive, the governor and tiling switches, the f2/f3 energy captures, the lattice error trace and the stock A/B.
#   pwsh check_pass.ps1 -Batch batch8 -OldExe fs2_open_before_batch8_AVX2.exe [-Sections missions,hz60,uncapped,switches,f23,lattice,stock]
# Evidence goes to build/alcubierre-perf-evidence/<Batch>/; check-pass-elapsed.txt holds the time of every section.
#
# Two tiers:
#   -Quick   about 4 minutes, for use after each change: g2 and g3 uncapped Adaptive, one run per API, plus the f3 energy
#            capture on both APIs. No old exe, no 60 Hz, no stock A/B. Writes <Batch>\quick-<n>\summary.md.
#   default  the full pass, run once at the end of a batch. 'switches' only runs when named in -Sections.
param(
    [Parameter(Mandatory)][string]$Batch,
    [string]$OldExe = '',
    [string]$BaselineExe = 'fs2_open_baseline_AVX2.exe',
    [string]$NewExe = 'fs2_open_26_3_0_x64_AVX2.exe',
    [string[]]$Sections = @('missions', 'hz60', 'uncapped', 'f23', 'lattice', 'stock', 'buffer'),
    [switch]$Quick,
    [string]$OverlayDir = '',
    [int]$Display = 1
)
$ErrorActionPreference = 'Stop'
if ($Quick) { $Sections = @('quick') }
elseif (-not $OldExe) { throw 'The full pass needs -OldExe (or use -Quick).' }
$here = $PSScriptRoot
$repo = (Resolve-Path (Join-Path $here '..\..\..')).Path
$root = Join-Path $repo "build\alcubierre-perf-evidence\$Batch"
New-Item -ItemType Directory -Force $root | Out-Null
$elapsed = Join-Path $root 'check-pass-elapsed.txt'
$total = [Diagnostics.Stopwatch]::StartNew()

function Invoke-Section([string]$name, [scriptblock]$body) {
    if ($Sections -notcontains $name) { return }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    & $body
    Add-Content $elapsed ("{0} {1} s" -f $name, [int]$sw.Elapsed.TotalSeconds)
}

Invoke-Section 'quick' {
    $n = 1
    while (Test-Path (Join-Path $root "quick-$n")) { $n++ }
    $q = Join-Path $root "quick-$n"
    $extra = @{}
    if ($OverlayDir) { $extra.OverlayDir = $OverlayDir }
    & (Join-Path $here 'run_matrix.ps1') -OutRoot (Join-Path $q 'timing') -Cases g2, g3 -Apis opengl, vulkan -Modes adaptive `
        -Repeats 1 -NewExe $NewExe -Uncapped @extra | Out-Null
    & (Join-Path $here 'run_matrix.ps1') -OutRoot (Join-Path $q 'f3') -Cases f3 -Apis opengl, vulkan -Modes adaptive `
        -Repeats 1 -NewExe $NewExe -Capture @extra | Out-Null
    $summary = @("# Quick check $Batch #$n ($NewExe)", '') + (Get-Content (Join-Path $q 'timing\summary.md')) + @('', '## f3 energy') +
        (Get-Content (Join-Path $q 'f3\summary.md'))
    Set-Content (Join-Path $q 'summary.md') $summary
    Write-Host (Join-Path $q 'summary.md')
}
$bufferVisualCases = 'j1:off', 'j1:on', 'j2:off', 'j2:on', 'j3:off', 'j3:on', 'j4:off', 'j4:on', 'j5:on', 'j7:off', 'j7:on',
    'k1:off', 'k1:on', 'k2:off', 'k2:on', 'k3:off', 'k3:on', 'k4:off', 'k4:on', 'k5:off', 'k5:on', 'kf1:off', 'kf1:on', 'kf3:off', 'kf3:on',
    'kb1:off', 'kb1:on', 'kb3:off', 'kb3:on', 'm1:off', 'm1:on', 'm2:on'
Invoke-Section 'missions' {
    # The full pass gets denser evidence for the same cases in the buffer section.
    $skip = @()
    if ($Sections -contains 'buffer') { $skip = $bufferVisualCases }
    & (Join-Path $here 'run_all_cases.ps1') -Exe $NewExe -Prefix m -OutRoot (Join-Path $root 'missions') -SkipCases $skip | Out-Null
}
Invoke-Section 'hz60' {
    & (Join-Path $here 'run_matrix.ps1') -OutRoot (Join-Path $root 'check-hz60') -Cases g2, g3, g6, g8 -Apis opengl, vulkan -Modes adaptive `
        -Repeats 3 -NewExe $NewExe -OldExe $OldExe -Display $Display -FpsCap 60 | Out-Null
}
Invoke-Section 'uncapped' {
    & (Join-Path $here 'run_matrix.ps1') -OutRoot (Join-Path $root 'check-uncapped') -Cases g2, g3, g6, g8 -Apis opengl, vulkan -Modes full, adaptive `
        -Repeats 2 -NewExe $NewExe -Uncapped | Out-Null
}
Invoke-Section 'switches' {
    & (Join-Path $here 'run_matrix.ps1') -OutRoot (Join-Path $root 'check-gov0') -Cases g2, g3, g8 -Apis opengl, vulkan -Modes adaptive `
        -Repeats 2 -NewExe $NewExe -Uncapped -EnvPairs 'ALCUBIERRE_LENS_GOVERNOR=0' | Out-Null
    & (Join-Path $here 'run_matrix.ps1') -OutRoot (Join-Path $root 'check-tile1') -Cases g2, g3, g8 -Apis opengl, vulkan -Modes adaptive `
        -Repeats 2 -NewExe $NewExe -Uncapped -EnvPairs 'ALCUBIERRE_LENS_TILES=1' | Out-Null
}
Invoke-Section 'f23' {
    & (Join-Path $here 'run_matrix.ps1') -OutRoot (Join-Path $root 'check-f23') -Cases f2, f3 -Apis opengl, vulkan -Modes adaptive `
        -Repeats 1 -NewExe $NewExe -Capture | Out-Null
}
Invoke-Section 'lattice' {
    & (Join-Path $here 'run_case.ps1') -Case g3 -Backend opengl -Tag lattice-g3 -LensRes adaptive -Exe $NewExe -OutRoot (Join-Path $root 'lattice') `
        -EnvPairs 'ALCUBIERRE_NODE_ERROR=1' | Out-Null
}
Invoke-Section 'stock' {
    $stockDir = Join-Path $root 'stock'
    if (Test-Path -LiteralPath $stockDir) { throw "Stock evidence already exists: $stockDir. Choose a fresh Batch." }
    New-Item -ItemType Directory -Path $stockDir | Out-Null
    $lines = @()
    foreach ($rep in 1..3) {
        foreach ($api in 'opengl', 'vulkan') {
            foreach ($pair in @(@('base', $BaselineExe), @('new', $NewExe))) {
                $label = "$($pair[0])-$api-r$rep"
                $lines += & (Join-Path $here 'run_stock.ps1') -Exe $pair[1] -Backend $api -Label $label -FrameOut (Join-Path $stockDir "$label.png")
            }
        }
    }
    Set-Content (Join-Path $root 'stock-summary.txt') $lines
    & python (Join-Path $here 'stock_frame_compare.py') $stockDir *> (Join-Path $root 'stock-frame-compare.txt')
    if ($LASTEXITCODE -ne 0) { throw "Stock A/B comparison failed; see stock-frame-compare.txt in $root." }
}
Invoke-Section 'buffer' {
    # Static metric buffer (MODEL.md section 13): strain, damage, s, demand and shove per crossing with the buffer off and on,
    # and the timing of the g2 lens scene with and without a braced cruiser in its wall (uncapped Adaptive, both APIs, old exe
    # on the plain g2 scene for the same session).
    $bufRoot = Join-Path $root 'buffer'
    & (Join-Path $here 'run_all_cases.ps1') -Exe $NewExe -Prefix j -OutRoot $bufRoot -Dense -Cases $bufferVisualCases | Out-Null
    foreach ($api in 'opengl', 'vulkan') {
        foreach ($rep in 1..2) {
            & (Join-Path $here 'run_case.ps1') -Case g2 -Backend $api -Tag "g2-new-$api-r$rep" -Exe $NewExe -LensRes adaptive -Uncapped -OutRoot $bufRoot | Out-Null
            & (Join-Path $here 'run_case.ps1') -Case g2 -Backend $api -Tag "g2-old-$api-r$rep" -Exe $OldExe -LensRes adaptive -Uncapped -OldTables -OutRoot $bufRoot | Out-Null
            & (Join-Path $here 'run_case.ps1') -Case jg -Mode off -Backend $api -Tag "jg-off-$api-r$rep" -Exe $NewExe -LensRes adaptive -Uncapped -OutRoot $bufRoot | Out-Null
            & (Join-Path $here 'run_case.ps1') -Case jg -Mode on -Backend $api -Tag "jg-on-$api-r$rep" -Exe $NewExe -LensRes adaptive -Uncapped -OutRoot $bufRoot | Out-Null
        }
    }
    & python (Join-Path $here 'buffer_summary.py') (Get-ChildItem $bufRoot -Directory | ForEach-Object FullName) *> (Join-Path $root 'buffer-summary.txt')
    if ($LASTEXITCODE -ne 0) { throw "Buffer summary failed; see buffer-summary.txt in $root." }
}
Add-Content $elapsed ("total {0} s" -f [int]$total.Elapsed.TotalSeconds)
