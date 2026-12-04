# Stop only a process launched by this runner (including a RenderDoc launch's descendants).
function Stop-AlcOwnedProcess([System.Diagnostics.Process]$Process) {
    if ($Process.HasExited) { return }
    try {
        $Process.Kill($true)
    } catch {
        # A process may exit naturally between the HasExited check and Kill.
        if (-not $Process.HasExited) {
            $_.Exception.Data['AlcOwnedProcessStillRunning'] = $true
            throw
        }
    }
    if (-not $Process.WaitForExit(10000)) {
        $e = [InvalidOperationException]::new("Timed-out runner process $($Process.Id) has not exited; refusing to clean up or continue.")
        $e.Data['AlcOwnedProcessStillRunning'] = $true
        throw $e
    }
}

# A scene may exit 0 on its own timeout. Require its successful completion marker as well.
function Get-AlcSceneProblems([string]$Directory) {
    $log = Get-Content -LiteralPath (Join-Path $Directory 'test-log.txt') -Raw -ErrorAction SilentlyContinue
    if ($log -notmatch '(?m)^[\d.]+ f\d+ quit [^\r\n]+ finished\r?$') {
        'no successful scene completion in test-log.txt'
    }
    if ($log -match '(?m)^[\d.]+ f\d+ (quit scene timeout|update error)\b') {
        'scene timeout or script error'
    }
}
