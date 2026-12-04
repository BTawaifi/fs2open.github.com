# Runs every case of the Alcubierre test mod once on each backend (load check, captures, perf CSV) one after the other.
#   pwsh run_all_cases.ps1 -Exe fs2_open_26_3_0_x64_AVX2.exe -Prefix check -Backends opengl,vulkan
param(
    [string]$Exe = 'fs2_open_26_3_0_x64_AVX2.exe',
    [string]$Prefix = 'check',
    [string[]]$Backends = @('opengl', 'vulkan'),
    [string[]]$Cases = @('a', 'b', 'c:shield', 'c:glass', 'c:fireball', 'd', 'e:move', 'e:ab', 'e:hud-ab', 'f2', 'f3', 'g2', 'g3', 'g6', 'g6t', 'g8', 'h', 'i',
        'j1:off', 'j1:on', 'j1:auto', 'j2:off', 'j2:on', 'j3:off', 'j3:on', 'j4:off', 'j4:on', 'jg:off', 'jg:on'),
    [string[]]$SkipCases = @(),
    [switch]$Uncapped,
    [switch]$Dense,
    [int]$Display = -1,
    [string]$OutRoot = ''
)
$ErrorActionPreference = 'Stop'
$run = Join-Path $PSScriptRoot 'run_case.ps1'
foreach ($api in $Backends) {
    foreach ($entry in $Cases) {
        if ($entry -in $SkipCases) { continue }
        $case, $mode = $entry.Split(':', 2)
        $capture = (-not $case.StartsWith('g') -and $case -ne 'h') -or ($case.StartsWith('j') -and $case -ne 'jg' -and $case -ne 'j6')
        $tag = "$Prefix-$($entry.Replace(':','-'))-$api"
        $params = @{ Case = $case; Backend = $api; Tag = $tag; Exe = $Exe; TimeoutSec = 150; Display = $Display }
        if ($mode) { $params.Mode = $mode }
        if ($capture) { $params.Capture = $true }
        if ($Uncapped) { $params.Uncapped = $true }
        if ($Dense -and $capture) { $params.Dense = $true }
        if ($OutRoot) { $params.OutRoot = $OutRoot }
        & $run @params
    }
}
