# Self-contained timeout and evidence regression checks. Launches only a sleeping PowerShell, never the game.
$ErrorActionPreference = 'Stop'
$work = Join-Path ([IO.Path]::GetTempPath()) ("alc-runner-test-" + [Guid]::NewGuid())
$testScripts = Join-Path $work 'tools/alcubierre/tests'
$modData = Join-Path $work 'build/alcubierre-run/alcubierre-tests/data'
New-Item -ItemType Directory -Path $testScripts, $modData -Force | Out-Null
$oldTrace = [Environment]::GetEnvironmentVariable('ALCUBIERRE_TRACE_FILE', 'Process')
$mock = @{ Child = $null }
try {
    Copy-Item -Path (Join-Path $PSScriptRoot 'run_case.ps1'), (Join-Path $PSScriptRoot 'runner_process.ps1'), (Join-Path $PSScriptRoot 'run_matrix.ps1') -Destination $testScripts
    function robocopy { $global:LASTEXITCODE = 0 }
    function Start-Process {
        param($FilePath, [switch]$PassThru, $WindowStyle, $WorkingDirectory, $ArgumentList,
              $RedirectStandardOutput, $RedirectStandardError)
        $info = [Diagnostics.ProcessStartInfo]::new([Environment]::ProcessPath)
        foreach ($arg in @('-NoLogo', '-NoProfile', '-Command', 'Start-Sleep -Seconds 120')) {
            $info.ArgumentList.Add($arg)
        }
        $mock.Child = [Diagnostics.Process]::Start($info)
        # Keep independent handles so the test can inspect the PID even after the runner disposes its handle.
        [Diagnostics.Process]::GetProcessById($mock.Child.Id)
    }

    $env:ALCUBIERRE_TRACE_FILE = 'sentinel-prior-environment'
    $runRoot = Join-Path $work 'run-output'
    $runCase = Join-Path $testScripts 'run_case.ps1'
    $timeoutError = $null
    try { & $runCase -Case a -Tag timeout -TimeoutSec 1 -Display 0 -OutRoot $runRoot } catch { $timeoutError = $_ }
    $summary = Get-Content -LiteralPath (Join-Path $runRoot 'timeout/run.txt') -Raw
    if ($timeoutError.Exception.Message -notmatch 'game process exit=.*timed_out=True') {
        throw "Timed-out direct runner did not fail: $timeoutError"
    }
    if ($summary -notmatch 'killed=True timed_out=True') { throw "Timeout did not invalidate evidence: $summary" }
    if (-not $mock.Child.WaitForExit(2000)) { throw 'Timed-out child is still running' }
    if (Test-Path (Join-Path $work 'build/alcubierre-run/fs2_open.ini')) { throw 'Transient profile was not cleaned up' }
    if ($env:ALCUBIERRE_TRACE_FILE -ne 'sentinel-prior-environment') { throw 'Environment was not restored' }
    $staleError = $null
    try { & $runCase -Case a -Tag timeout -TimeoutSec 1 -OutRoot $runRoot } catch { $staleError = $_ }
    if ($staleError.Exception.Message -notmatch 'Run already exists') { throw "Reused case destination was accepted: $staleError" }

    . (Join-Path $testScripts 'runner_process.ps1')
    Set-Content (Join-Path $runRoot 'test-log.txt') @('53.0 f4002 quit scene finished', '52.0 f4000 update error bad script')
    $problems = @(Get-AlcSceneProblems $runRoot)
    if ($problems.Count -ne 1 -or $problems[0] -ne 'scene timeout or script error') {
        throw "A script error followed by completion was not rejected: $problems"
    }

    $matrix = Join-Path $testScripts 'run_matrix.ps1'
    $staleError = $null
    try { & $matrix -OutRoot $runRoot -Cases a -Apis opengl -Modes full -Repeats 1 } catch { $staleError = $_ }
    if ($staleError.Exception.Message -notmatch 'Matrix output is not empty') { throw "Reused matrix destination was accepted: $staleError" }

    # A failed runner that managed to write success-looking files must not be counted.
    @'
param($Case, $Backend, $Tag, $Exe, $LensRes, $OutRoot, $TimeoutSec)
$dir = Join-Path $OutRoot $Tag
New-Item -ItemType Directory -Path $dir | Out-Null
Set-Content (Join-Path $dir 'run.txt') 'exit=0 killed=False'
('fake perf' * 100) -replace 'fake perf', "fake perf`n" | Set-Content (Join-Path $dir 'perf.csv')
Set-Content (Join-Path $dir 'stdout.txt') "Alcubierre lens config: ALCUBIERRE_LENS_RES=$LensRes"
if ($Case -eq 'a') { throw 'simulated early runner failure' }
$outcome = if ($Case -eq 'b') { 'scene timeout' } else { 'scene finished' }
Set-Content (Join-Path $dir 'test-log.txt') "52.0000 f4000 quit $outcome"
'@ | Set-Content -LiteralPath $runCase
    # The Python test covers summary status; these fixtures exercise the PowerShell validity gate.
    function python { $global:LASTEXITCODE = 0 }
    $matrixRoot = Join-Path $work 'matrix-output'
    & $matrix -OutRoot $matrixRoot -Cases a,b,c -Apis opengl -Modes full -Repeats 1
    if ((Get-Content (Join-Path $matrixRoot 't-a-full-opengl-r1/valid.txt') -Raw) -notmatch '^INVALID: runner error') {
        throw 'Runner error did not veto success-looking artifacts'
    }
    if ((Get-Content (Join-Path $matrixRoot 't-b-full-opengl-r1/valid.txt') -Raw) -notmatch 'scene timeout or script error') {
        throw 'A scene-level timeout with exit 0 counted as a successful run'
    }
    if ((Get-Content (Join-Path $matrixRoot 't-c-full-opengl-r1/valid.txt') -Raw).Trim() -ne 'valid') {
        throw 'A completed scene with clean artifacts was not accepted'
    }
    'Runner timeout and stale evidence tests passed.'
} finally {
    [Environment]::SetEnvironmentVariable('ALCUBIERRE_TRACE_FILE', $oldTrace, 'Process')
    if ($mock.Child) {
        if (-not $mock.Child.HasExited) { $mock.Child.Kill($true) }
        $mock.Child.Dispose()
    }
    Remove-Item -Recurse -Force -LiteralPath $work
}
