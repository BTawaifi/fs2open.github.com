# Runs one case of the Alcubierre test mod (tools/alcubierre/tests/mod) unattended and collects the evidence.
#
#   pwsh run_case.ps1 -Case g3 -Backend opengl -Tag g3-gl-full-1 -LensRes full
#
# The mod is copied to build/alcubierre-run/alcubierre-tests first (files are added or replaced, nothing is removed, so
# the shader caches stay). Evidence goes to a new build/alcubierre-perf-evidence/batch5/runs/<Tag>.
# -Display N writes [Video] Display=N to build/alcubierre-run/fs2_open.ini for the run (the engine's own display
# selection; Windows display settings are never touched) and removes that file afterwards.
param(
    [Parameter(Mandatory)][string]$Case,
    [ValidateSet('opengl', 'vulkan')][string]$Backend = 'opengl',
    [string]$Tag = '',
    [string]$Exe = 'fs2_open_26_3_0_x64_AVX2.exe',
    [string]$LensRes = '',
    [switch]$Uncapped,
    [switch]$NoVsync,
    [int]$FpsCap = 0,
    [switch]$Capture,
    [switch]$Dense,
    [string]$Mode = '',
    [int]$Display = -1,
    [switch]$Sound,
    [switch]$Fullscreen,
    [switch]$ColdCache,
    [switch]$ColdGlCache,
    [string]$Res = '1920x1080',
    [ValidateRange(1, 86400)][int]$TimeoutSec = 150,
    [string[]]$EnvPairs = @(),
    [string[]]$Extra = @('-stdout_log'),
    [string]$OutRoot = '',
    [string]$ModName = 'alcubierre-tests',
    [string]$OverlayDir = '',
    [switch]$OldTables,
    [string]$RdcOut = '',
    [string]$RdcAtMissionS = ''
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'runner_process.ps1')
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$build = Join-Path $repo 'build'
$run = Join-Path $build 'alcubierre-run'
$mod = $ModName
$modDir = Join-Path $run $mod
$data = Join-Path $modDir 'data'
if (-not $Tag) { $Tag = "$Case-$Backend" }
if (-not $OutRoot) { $OutRoot = Join-Path $build 'alcubierre-perf-evidence\batch5\runs' }
$OutRoot = [IO.Path]::GetFullPath($OutRoot, (Get-Location).Path)
if ($Tag -notmatch '^[A-Za-z0-9][A-Za-z0-9_.-]*$') { throw 'Tag must be a single folder name' }
$dest = Join-Path $OutRoot $Tag
New-Item -ItemType Directory -Force -Path $OutRoot | Out-Null
if (Test-Path -LiteralPath $dest) { throw "Run already exists: $dest. Choose a fresh Tag or OutRoot." }
New-Item -ItemType Directory -Path $dest | Out-Null

$null = & robocopy (Join-Path $PSScriptRoot 'mod') $modDir /E /XF gen_missions.py /NFL /NDL /NJH /NJS /NP
if ($LASTEXITCODE -ge 8) { throw "robocopy failed $LASTEXITCODE" }
if ($OverlayDir) {
    $null = & robocopy $OverlayDir (Join-Path $modDir 'data') /E /NFL /NDL /NJH /NJS /NP
    if ($LASTEXITCODE -ge 8) { throw "overlay robocopy failed $LASTEXITCODE" }
}
# Older executables cannot parse the feature opt-ins or qualified warp name. -OldTables overlays the legacy
# ship and mod settings tables for that run. The next run copies the current tables back.
if ($OldTables) {
    $null = & robocopy (Join-Path $PSScriptRoot 'ov_old') (Join-Path $modDir 'data') /E /NFL /NDL /NJH /NJS /NP
    if ($LASTEXITCODE -ge 8) { throw "old tables robocopy failed $LASTEXITCODE" }
}
if ($ColdCache) { Remove-Item -Recurse -Force (Join-Path $data 'cache') -ErrorAction SilentlyContinue }
$glCache = Join-Path $run 'data\cache'
$glSaved = Join-Path $run 'data\cache-saved-by-run-case'
$ini = Join-Path $run 'fs2_open.ini'
$coldGlActive = $false
$iniCreated = $false
$savedEnv = @{}
$p = $null
try {
    if ($ColdGlCache) {
        if (Test-Path -LiteralPath $glSaved) { throw 'a saved GL cache already exists; restore it first' }
        if (Test-Path -LiteralPath $glCache) {
            Rename-Item -LiteralPath $glCache -NewName 'cache-saved-by-run-case'
        }
        $coldGlActive = $true
    }
    Get-ChildItem $data -Filter *.txt -ErrorAction SilentlyContinue | Remove-Item -Force
    if ($Capture) { Set-Content -LiteralPath (Join-Path $data 'test-capture.txt') -Value 'on' -NoNewline }
    if ($FpsCap -gt 0) { Set-Content -LiteralPath (Join-Path $data 'test-fpscap.txt') -Value $FpsCap -NoNewline }
    if ($Mode) { Set-Content -LiteralPath (Join-Path $data 'test-mode.txt') -Value $Mode -NoNewline }
    if ($Dense) { Set-Content -LiteralPath (Join-Path $data 'test-dense.txt') -Value 'on' -NoNewline }

    $perf = Join-Path $dest 'perf.csv'
    $trace = Join-Path $dest 'trace.txt'
    # Restore the caller's environment even when preparation or launch fails.
    $vars = @{
        ALCUBIERRE_PERF_FILE = $perf
        ALCUBIERRE_TRACE_FILE = $trace
    }
    if ($LensRes) { $vars.ALCUBIERRE_LENS_RES = $LensRes }
    foreach ($pair in $EnvPairs) {
        $k, $v = $pair.Split('=', 2)
        if (-not $k -or $null -eq $v) { throw "Invalid environment pair: $pair" }
        if ($k -in @('ALCUBIERRE_PERF_FILE', 'ALCUBIERRE_TRACE_FILE')) {
            throw "$k is reserved by the runner"
        }
        $vars[$k] = $v
    }
    foreach ($stale in [Environment]::GetEnvironmentVariables('Process').Keys) {
        if ($stale -like 'ALCUBIERRE_*') { $savedEnv[$stale] = [Environment]::GetEnvironmentVariable($stale, 'Process') }
    }
    foreach ($k in $vars.Keys) {
        if (-not $savedEnv.ContainsKey($k)) { $savedEnv[$k] = [Environment]::GetEnvironmentVariable($k, 'Process') }
    }
    foreach ($k in $savedEnv.Keys) { [Environment]::SetEnvironmentVariable($k, $null, 'Process') }
    foreach ($k in $vars.Keys) { [Environment]::SetEnvironmentVariable($k, $vars[$k], 'Process') }

    if ($Display -ge 0) {
        if (Test-Path -LiteralPath $ini) { throw 'fs2_open.ini already exists in the run directory; not overwriting it' }
        $iniCreated = $true
        Set-Content -LiteralPath $ini -Value "[Video]`nDisplay=$Display`n" -NoNewline
    }

    $argList = @("-$Backend", '-soft_particles', '-portable_mode', '-render_res', $Res, '-window_res', $Res,
        '-no_unfocused_pause', '-noninteractive', '-nomovies', '-pilot', 'Alver', '-mod', $mod, '-start_mission', "alct-$Case")
    if (-not $Fullscreen) { $argList += '-window' }
    if (-not $Sound) { $argList += '-nosound' }
    if ($Uncapped) { $argList += '-no_vsync'; $argList += '-no_fps_capping' }
    if ($NoVsync) { $argList += '-no_vsync' }
    $argList += $Extra

    Add-Type -ErrorAction SilentlyContinue @'
using System; using System.Runtime.InteropServices;
public static class AlcWin {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)] public struct MONITORINFOEX { public int cb; public RECT mon; public RECT work; public int flags;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst=32)] public string dev; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, int flags, IntPtr extra);
  [DllImport("user32.dll")] public static extern IntPtr MonitorFromWindow(IntPtr h, int flags);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern bool GetMonitorInfoW(IntPtr m, ref MONITORINFOEX i);
}
'@
    function Get-AlcWindowInfo([System.Diagnostics.Process]$p) {
        $p.Refresh()
        if ($p.MainWindowHandle -eq 0) { return $null }
        $r = New-Object AlcWin+RECT
        [void][AlcWin]::GetWindowRect($p.MainWindowHandle, [ref]$r)
        $mi = New-Object AlcWin+MONITORINFOEX
        $mi.cb = [Runtime.InteropServices.Marshal]::SizeOf($mi)
        [void][AlcWin]::GetMonitorInfoW([AlcWin]::MonitorFromWindow($p.MainWindowHandle, 2), [ref]$mi)
        "window ($($r.L),$($r.T))-($($r.R),$($r.B)) on $($mi.dev) monitor ($($mi.mon.L),$($mi.mon.T))-($($mi.mon.R),$($mi.mon.B))"
    }

    function Get-AlcLastMissionTime([string]$file) {
        try {
            $fs = [IO.File]::Open($file, 'Open', 'Read', 'ReadWrite')
            try {
                $len = [Math]::Min(600, $fs.Length)
                [void]$fs.Seek(-$len, 'End')
                $buf = New-Object byte[] $len
                [void]$fs.Read($buf, 0, $len)
            } finally { $fs.Dispose() }
            $lines = [Text.Encoding]::ASCII.GetString($buf).Split("`n") | Where-Object { $_ -match '^\d+,' }
            if ($lines.Count -lt 2) { return -1.0 }
            return [double]($lines[$lines.Count - 2].Split(',')[1])
        } catch { return -1.0 }
    }
    function Send-AlcCaptureKey([string]$exeName) {
        $game = Get-Process -Name ([IO.Path]::GetFileNameWithoutExtension($exeName)) -ErrorAction SilentlyContinue | Select-Object -First 1
        if (-not $game -or $game.MainWindowHandle -eq 0) { return $false }
        [void][AlcWin]::SetForegroundWindow($game.MainWindowHandle)
        Start-Sleep -Milliseconds 150
        [AlcWin]::keybd_event(0x7B, 0, 0, [IntPtr]::Zero)
        Start-Sleep -Milliseconds 60
        [AlcWin]::keybd_event(0x7B, 0, 2, [IntPtr]::Zero)
        return $true
    }

    # CPU load of the whole machine (percent) over two seconds: taken while the game is not running, so it is the load of every other
    # process. run_matrix.ps1 and matrix_summary.py flag runs where it was above 25 percent at the start or the end.
    function Get-AlcMachineLoad {
        try {
            $s = Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 2
            return [int][Math]::Round(($s.CounterSamples | Measure-Object CookedValue -Average).Average)
        } catch { return -1 }
    }
    $loadStart = Get-AlcMachineLoad

    $sw = [Diagnostics.Stopwatch]::StartNew()
    $exePath = Join-Path $build "bin\Release\$Exe"
    $launchPath = $exePath
    if ($RdcOut) {
        New-Item -ItemType Directory -Force (Split-Path -Parent $RdcOut) | Out-Null
        $launchPath = 'C:\Program Files\RenderDoc\renderdoccmd.exe'
        $argList = @('capture', '-w', '-c', $RdcOut, '-d', $run, $exePath) + $argList
    }
    $p = Start-Process -FilePath $launchPath -PassThru -WindowStyle Normal -WorkingDirectory $run `
        -ArgumentList $argList -RedirectStandardOutput (Join-Path $dest 'stdout.txt') -RedirectStandardError (Join-Path $dest 'stderr.txt')
    $winInfo = $null
    $pendingCaptures = @($RdcAtMissionS.Split(',', [StringSplitOptions]::RemoveEmptyEntries) | ForEach-Object { [double]$_ } | Sort-Object)
    $timedOut = $false
    while (-not $p.HasExited) {
        $remainingMs = [int][Math]::Ceiling($TimeoutSec * 1000 - $sw.Elapsed.TotalMilliseconds)
        if ($remainingMs -le 0) { $timedOut = $true; break }
        if ($p.WaitForExit([Math]::Min(250, $remainingMs))) { break }
        if ($sw.Elapsed.TotalSeconds -ge $TimeoutSec) { $timedOut = $true; break }
        if (-not $RdcOut -and $sw.Elapsed.TotalSeconds -gt 6 -and -not $winInfo) { $winInfo = Get-AlcWindowInfo $p }
        if ($pendingCaptures.Count -gt 0 -and (Get-AlcLastMissionTime $perf) -ge $pendingCaptures[0]) {
            $sent = Send-AlcCaptureKey $Exe
            Add-Content -LiteralPath (Join-Path $dest 'rdc-keys.txt') -Value ("target {0} sent {1} wall {2:N1}" -f $pendingCaptures[0], $sent, $sw.Elapsed.TotalSeconds)
            if ($sent) { $pendingCaptures = @($pendingCaptures | Select-Object -Skip 1) }
        }
    }
    # Latch the timeout independently of the child's exit status. Even if it exits 0
    # while being stopped, a timed-out comparison is not valid.
    if ($timedOut) { Stop-AlcOwnedProcess $p }
    $p.WaitForExit()
    $exitCode = $p.ExitCode
    $wall = [int]$sw.Elapsed.TotalSeconds
} finally {
    try {
        # This also runs after any polling/capture failure. If the child is still
        # alive and cannot be stopped, leave its profile/cache alone.
        if ($p) { Stop-AlcOwnedProcess $p }
        if ($iniCreated) { Remove-Item -LiteralPath $ini -ErrorAction SilentlyContinue }
        if ($coldGlActive) {
            Remove-Item -Recurse -Force -LiteralPath $glCache -ErrorAction SilentlyContinue
            if (Test-Path -LiteralPath $glSaved) { Rename-Item -LiteralPath $glSaved -NewName 'cache' }
        }
    } finally {
        foreach ($k in $savedEnv.Keys) { [Environment]::SetEnvironmentVariable($k, $savedEnv[$k], 'Process') }
        if ($p) { $p.Dispose() }
    }
}

$loadEnd = Get-AlcMachineLoad
Set-Content -LiteralPath (Join-Path $dest 'load.txt') -Value "start=$loadStart end=$loadEnd" -NoNewline

foreach ($f in (Get-ChildItem $data -Filter *.txt -ErrorAction SilentlyContinue)) {
    $target = Join-Path $dest $f.Name
    if ($f.Name -match '^alct_.*\.txt$' -and $f.Name -notmatch '(log|summary)') {
        $target = Join-Path $dest ($f.BaseName + '.png')
    }
    if ($target.EndsWith('.png')) {
        $text = [IO.File]::ReadAllText($f.FullName)
        $prefix = 'data:image/png;base64,'
        if ($text.StartsWith($prefix)) {
            [IO.File]::WriteAllBytes($target, [Convert]::FromBase64String($text.Substring($prefix.Length)))
            continue
        }
    }
    Copy-Item -LiteralPath $f.FullName -Destination $target -Force
}
$summary = "$Tag exit=$exitCode killed=$timedOut timed_out=$timedOut wall=${wall}s exe=$Exe backend=$Backend lensres=$LensRes uncapped=$($Uncapped.IsPresent) display=$Display $winInfo"
Set-Content -LiteralPath (Join-Path $dest 'run.txt') -Value $summary
$summary

$problems = @(Get-AlcSceneProblems $dest)
if ($timedOut -or $exitCode -ne 0) { $problems = @("game process exit=$exitCode timed_out=$timedOut") + $problems }
if ($problems.Count) { throw "$Tag failed: $($problems -join '; '). Evidence: $dest" }
