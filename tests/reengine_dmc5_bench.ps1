<#
.SYNOPSIS
    Vespera M7 real-world validation on an unmodified Capcom RE Engine game
    (Devil May Cry 5, DevilMayCry5.exe, D3D12 or D3D11).

.DESCRIPTION
    Attaches to an ALREADY RUNNING DevilMayCry5.exe that the user started from Steam
    (renderer chosen by the game's own dmc5config.ini). This script never starts, kills
    or modifies the game, never touches files under the game directory (including a
    third-party REFramework dinput8.dll, which is only REPORTED), and the injected
    adapters only READ game memory. It reuses the engine-agnostic M6 probe
    (ue5_probe.dll / ue5_dx11_probe.lua, main module = GetModuleHandleW(nullptr)), so
    the CSVs have exactly the M6 Jusant columns for a cross-engine comparison.

    Pre-check records where dinput8.dll / dxgi.dll / d3d12.dll / d3d11.dll are mapped
    from (System32 or not); ue5_probe.dll writes the same facts as process,module_*
    rows into the eval CSV.

    Fail-safe: if the injection, the Present hook or the first frame fails in Phase 1
    (e.g. an anti-tamper layer refuses it), the script unloads whatever loaded, prints
    the injector's raw Win32 error and the runtime's error lines, skips Phase 2 and
    exits 4. It never retries with a different technique.

    Configuration: a running game never sees environment variables set by this
    script, so the runtime is staged into <OutDir>\stage (vespera_runtime.dll +
    ue5_probe.dll + ue5_dx11_probe.lua) and the generated vespera.ini is placed next
    to that vespera_runtime.dll copy (lookup rule 2 of RuntimeConfig). The build's
    bin directory is never modified; any pre-existing stage\vespera.ini is backed up
    and restored, and the generated one is removed in `finally`.

    Frames come from hook_mode = dx11, i.e. an inline hook on dxgi.dll's
    IDXGISwapChain::Present. That code is shared by D3D11 and D3D12 swap chains
    (test_runtime checks a D3D12 flip-model swap chain), so it sees the game's D3D12
    frames; native_device is then nullptr (no ID3D11Device). The game may also map
    d3d11.dll; the API reported is D3D12 whenever d3d12.dll is loaded. If REFramework
    is present it hooks the same Present; the two hooks chain (REFramework's
    swap-chain hook calls into dxgi's Present, which carries Vespera's inline hook).

    Phase 1 - hardware DXGI IDXGISwapChain::Present hook + ue5_probe.dll: VAD profile,
              SIMD prologue scan of the main image, read-cache ablation (uncached
              VirtualQuery vs 16-slot cache, 2,000 reads each) and the per-frame
              read-only probe for <ObserveSec> seconds, then Clean Unload.
              -> <OutDir>\reengine_dmc5_eval.csv
    Phase 2 - <Cycles> x (inject -> Present callbacks running -> --unload ->
              --check-loaded says gone -> game alive), alternating ue5_probe.dll and
              ue5_dx11_probe.lua.  -> <OutDir>\reengine_dmc5_clean_unload.csv

    Ablation switches: -NegativeCacheTtlMs 0 (negative cache off) and
    -MaxConsecutiveFailures 0 (probe circuit breaker off) reproduce the first DMC5 run;
    the defaults (100 ms, 3) are written to the generated ini's [memory] section.

    Exit codes: 0 every check passed, 1 a check failed, 2 game not running / no DXGI renderer yet,
    3 missing build outputs, 4 Phase 1 injection / hook refused (stopped safely, Phase 2 skipped).
#>
param(
    [string]$ProcessName = 'DevilMayCry5',
    [int]$Cycles = 15,
    [int]$ObserveSec = 8,
    [string]$OutDir = 'out\bench_m7',
    [ValidateSet('Release', 'Debug')][string]$Config = 'Release',
    [string]$BuildDir = '',
    [int]$Port = 47777,
    [ValidateRange(0, 600000)][int]$NegativeCacheTtlMs = 100,
    [ValidateRange(0, 1000000)][int]$MaxConsecutiveFailures = 3
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3
$inv = [Globalization.CultureInfo]::InvariantCulture
$swTotal = [Diagnostics.Stopwatch]::StartNew()

$root = Split-Path -Parent $PSScriptRoot
if (-not $BuildDir) { $BuildDir = Join-Path $root ("out\build\msvc-x64-" + $Config.ToLowerInvariant()) }
if (-not [IO.Path]::IsPathRooted($OutDir)) { $OutDir = Join-Path $root $OutDir }
$bin = Join-Path $BuildDir "bin\$Config"
$injector = Join-Path $bin 'vespera_injector.exe'
$stage = Join-Path $OutDir 'stage'
$logsDir = Join-Path $OutDir 'logs'
$evalCsv = Join-Path $OutDir 'reengine_dmc5_eval.csv'
$unloadCsv = Join-Path $OutDir 'reengine_dmc5_clean_unload.csv'
$runtimeName = 'vespera_runtime.dll'

$script:abortedPhase1 = $false
$script:failures = New-Object System.Collections.Generic.List[string]
function Write-Step([string]$msg) { Write-Host ("[{0,6:N1}s] {1}" -f $swTotal.Elapsed.TotalSeconds, $msg) }
function Check([bool]$cond, [string]$what) {
    if ($cond) { Write-Host "    PASS  $what" -ForegroundColor Green }
    else { Write-Host "    FAIL  $what" -ForegroundColor Red; $script:failures.Add($what) }
    return $cond
}
function Fmt([double]$v, [string]$f = 'F3') { return $v.ToString($f, $inv) }
function Read-Text([string]$path) {
    if (-not (Test-Path $path)) { return '' }
    $fs = [IO.File]::Open($path, 'Open', 'Read', 'ReadWrite')
    try { $sr = New-Object IO.StreamReader($fs); return $sr.ReadToEnd() } finally { $fs.Dispose() }
}
function Wait-Until([scriptblock]$cond, [int]$timeoutMs) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $timeoutMs) {
        if (& $cond) { return $true }
        Start-Sleep -Milliseconds 50
    }
    return [bool](& $cond)
}
function Invoke-Injector([string[]]$injArgs) {
    $out = & $injector @injArgs 2>&1 | ForEach-Object { "$_" }
    $code = $LASTEXITCODE
    $values = @{}
    foreach ($line in $out) {
        if ($line -match '^RESULT (.*)$') { foreach ($kv in ($Matches[1] -split ' ')) { $k, $v = $kv -split '=', 2; $values[$k] = $v } }
    }
    return [pscustomobject]@{ Code = $code; Output = ($out -join "`n"); Values = $values }
}
function Get-Double($values, [string]$key) {
    if ($values.ContainsKey($key)) { return [double]::Parse($values[$key], $inv) }
    return -1.0
}
function Test-Loaded([int]$procId, [string]$module) {
    return (Invoke-Injector @('--pid', "$procId", '--check-loaded', '--module', $module)).Code -eq 0
}
function Test-Alive([int]$procId) { return $null -ne (Get-Process -Id $procId -ErrorAction SilentlyContinue) }
function Write-Ini([string]$adapterLine, [string]$logName) {
    Set-Content -Path (Join-Path $stage 'vespera.ini') -Encoding ascii -Value @"
; generated by tests/reengine_dmc5_bench.ps1 (removed when the script ends)
[net]
backend = enet
role = host
bind_address = 127.0.0.1
port = $Port
[hook]
hook_mode = dx11
[script]
$adapterLine
[runtime]
log_file = $(Join-Path $stage $logName)
enable_hotkey = false
[memory]
negative_cache_ttl_ms = $NegativeCacheTtlMs
max_consecutive_failures = $MaxConsecutiveFailures
"@
}
# "[unload 5/7] quiescent=true (in_flight=0); frames=N skipped=M callback_us p50=.. p95=.. p99=.. max=.. mean=.."
function Get-UnloadStats([string]$log) {
    $m = [regex]::Match($log, 'quiescent=(\w+) \(in_flight=\d+\); frames=(\d+) skipped=(\d+) callback_us p50=([\d.]+) p95=([\d.]+) p99=([\d.]+) max=([\d.]+) mean=([\d.]+)')
    if (-not $m.Success) { return $null }
    return [pscustomobject]@{
        Quiescent = $m.Groups[1].Value -eq 'true'; Frames = [long]$m.Groups[2].Value; Skipped = [long]$m.Groups[3].Value
        P50 = [double]::Parse($m.Groups[4].Value, $inv); P95 = [double]::Parse($m.Groups[5].Value, $inv)
        P99 = [double]::Parse($m.Groups[6].Value, $inv); Max = [double]::Parse($m.Groups[7].Value, $inv)
        Mean = [double]::Parse($m.Groups[8].Value, $inv)
    }
}
function Copy-Log([string]$path) {
    if (Test-Path $path) { Copy-Item $path (Join-Path $logsDir (Split-Path $path -Leaf)) -Force }
}

# ---------------------------------------------------------------- preflight --
foreach ($f in @($injector, (Join-Path $bin $runtimeName), (Join-Path $bin 'ue5_probe.dll'), (Join-Path $bin 'ue5_dx11_probe.lua'))) {
    if (-not (Test-Path $f)) {
        Write-Host "missing build output: $f" -ForegroundColor Red
        Write-Host "build first:  cmake --preset msvc-x64-$($Config.ToLowerInvariant()); cmake --build --preset msvc-x64-$($Config.ToLowerInvariant())"
        exit 3
    }
}

$procs = @(Get-Process -Name $ProcessName -ErrorAction SilentlyContinue)
if ($procs.Count -eq 0) {
    Write-Host "$ProcessName.exe is not running." -ForegroundColor Yellow
    Write-Host "Start Devil May Cry 5 from Steam (renderer as set in dmc5config.ini, e.g. DirectX 12),"
    Write-Host "wait until it renders (main menu or a 3D scene), then run this script again."
    exit 2
}
$game = $procs | Sort-Object -Property @{ Expression = { $_.MainWindowHandle -ne [IntPtr]::Zero }; Descending = $true },
                                       @{ Expression = { $_.WorkingSet64 }; Descending = $true } | Select-Object -First 1
$gamePid = $game.Id
Write-Step "target $ProcessName.exe pid=$gamePid (working set $(Fmt ($game.WorkingSet64 / 1MB) 'F0') MiB)"

# Module provenance (read-only): where dinput8 / dxgi / d3d12 / d3d11 were mapped from.
$sysDir = [Environment]::SystemDirectory
$moduleInfo = [ordered]@{}
$moduleList = $null
try { $moduleList = @($game.Modules) } catch { $moduleList = $null } # access denied -> fall back to --check-loaded
foreach ($m in @('dinput8.dll', 'dxgi.dll', 'd3d12.dll', 'd3d11.dll')) {
    $path = ''
    if ($null -ne $moduleList) {
        $hit = $moduleList | Where-Object { $_.ModuleName -ieq $m } | Select-Object -First 1
        $loaded = $null -ne $hit
        if ($loaded) { $path = $hit.FileName }
    } else {
        $loaded = Test-Loaded $gamePid $m
    }
    $system = $loaded -and $path -and ([IO.Path]::GetDirectoryName($path) -ieq $sysDir)
    $thirdParty = $loaded -and $path -and -not $system
    $moduleInfo[$m] = [pscustomobject]@{ Loaded = $loaded; Path = $path; System = [bool]$system; ThirdParty = [bool]$thirdParty }
    $where = if (-not $loaded) { 'not loaded' } elseif ($path) { $path } else { 'loaded (path unavailable)' }
    $tag = if ($thirdParty) { '  <- non-system (third-party)' } else { '' }
    Write-Step ("module {0,-12} {1}{2}" -f $m, $where, $tag)
}
if ($moduleInfo['dinput8.dll'].ThirdParty) {
    Write-Host '    note: a non-system dinput8.dll (e.g. REFramework) is loaded. It is left untouched and recorded in the CSV.' -ForegroundColor Yellow
}

$hasDxgi = $moduleInfo['dxgi.dll'].Loaded
$hasD3d12 = $moduleInfo['d3d12.dll'].Loaded
$hasD3d11 = $moduleInfo['d3d11.dll'].Loaded
if (-not $hasDxgi -or (-not $hasD3d12 -and -not $hasD3d11)) {
    Write-Host "dxgi.dll + d3d12.dll / d3d11.dll are not all loaded in pid $gamePid yet (dxgi=$hasDxgi d3d12=$hasD3d12 d3d11=$hasD3d11)." -ForegroundColor Yellow
    Write-Host 'Wait until Devil May Cry 5 renders (main menu or a 3D scene), then run this script again.'
    exit 2
}
$graphicsApi = if ($hasD3d12) { 'D3D12' } else { 'D3D11' }
Write-Step "renderer: $graphicsApi (d3d12.dll=$hasD3d12, d3d11.dll=$hasD3d11); frames via the shared DXGI Present"

New-Item -ItemType Directory -Force -Path $OutDir, $stage, $logsDir | Out-Null
if (Test-Loaded $gamePid $runtimeName) {
    Write-Step "a $runtimeName from an earlier run is still loaded: requesting Clean Unload first"
    $pre = Invoke-Injector @('--pid', "$gamePid", '--unload', '--timeout-ms', '15000')
    if ($pre.Code -ne 0 -or (Test-Loaded $gamePid $runtimeName)) {
        Write-Host "could not unload the stale runtime (injector exit $($pre.Code)); not touching the game further." -ForegroundColor Red
        exit 1
    }
}

$iniPath = Join-Path $stage 'vespera.ini'
$iniBackup = Join-Path $stage 'vespera.ini.bak'
$hadIni = Test-Path $iniPath
if ($hadIni) { Copy-Item $iniPath $iniBackup -Force }
foreach ($f in @($runtimeName, 'ue5_probe.dll', 'ue5_dx11_probe.lua')) { Copy-Item (Join-Path $bin $f) (Join-Path $stage $f) -Force }
Get-ChildItem $stage -Filter '*.log' -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
Get-ChildItem $stage -Filter 'ue5_probe_*.csv' -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
$stagedRuntime = Join-Path $stage $runtimeName
$probeCsv = Join-Path $stage "ue5_probe_$gamePid.csv"
$evalHeader = 'record,case,backend,iterations,median_ms,throughput_gib_s,speedup_vs_scalar,hits,p50_ns,p95_ns,p99_ns,mean_ns,value,unit,note'

$phase1 = $null
$cycleRows = New-Object System.Collections.Generic.List[string]
try {
    # ------------------------------------------------------------- phase 1 --
    Write-Step "Phase 1: hardware DXGI Present hook ($graphicsApi) + ue5_probe.dll (observe $ObserveSec s; negative_cache_ttl_ms=$NegativeCacheTtlMs max_consecutive_failures=$MaxConsecutiveFailures)"
    $log1 = Join-Path $stage "phase1_$gamePid.log"
    Write-Ini 'plugin_dll = ue5_probe.dll' 'phase1_{pid}.log'
    $inj = Invoke-Injector @('--pid', "$gamePid", '--dll', $stagedRuntime, '--timeout-ms', '20000')
    $injected = Check ($inj.Code -eq 0) "inject $runtimeName into pid $gamePid ($($inj.Values['inject_ms']) ms)"
    if (-not $injected) { Write-Host $inj.Output }
    $hooked = $false; $firstFrame = $false; $measured = $false
    if ($injected) {
        $hooked = Wait-Until { (Read-Text $log1) -match 'Dx11FrameHost hooked IDXGISwapChain::Present at 0x[0-9a-f]+ \(probe driver: hardware\)' } 20000
        [void](Check $hooked 'Dx11FrameHost hooked IDXGISwapChain::Present (probe driver: hardware)')
        $firstFrame = Wait-Until { (Read-Text $log1) -match '\[frame\] first frame callback' } 20000
        [void](Check $firstFrame 'first Present frame callback delivered')
        if ($hooked -and -not $firstFrame) {
            Write-Host '    note: Present is hooked but no frame arrived; the renderer may present through IDXGISwapChain1::Present1 or be paused (minimised / not rendering).' -ForegroundColor Yellow
        }
        if ($hooked -and $firstFrame) {
            $swObserve = [Diagnostics.Stopwatch]::StartNew()
            $measured = Wait-Until { (Read-Text $log1) -match 'ue5_probe measurements complete' } 120000
            [void](Check $measured 'ue5_probe one-shot measurements (VAD, SIMD scan, read-cache ablation) completed')
            $rest = $ObserveSec * 1000 - $swObserve.ElapsedMilliseconds
            if ($rest -gt 0) { Start-Sleep -Milliseconds $rest }
            [void](Check (Test-Alive $gamePid) "game alive after $ObserveSec s of Present callbacks")
        }
    }
    # Fail-safe: any refusal in Phase 1 stops the run after the Clean Unload below.
    $abort = -not ($injected -and $hooked -and $firstFrame)
    if ($injected) {
        $un = Invoke-Injector @('--pid', "$gamePid", '--unload', '--timeout-ms', '15000')
    } else {
        $un = [pscustomobject]@{ Code = -1; Output = 'not injected'; Values = @{} }
    }
    $gone = -not (Test-Loaded $gamePid $runtimeName)
    $probeGone = -not (Test-Loaded $gamePid 'ue5_probe.dll')
    $alive = Test-Alive $gamePid
    if ($injected) {
        [void](Check ($un.Code -eq 0 -and $gone -and $probeGone -and $alive) "Clean Unload ($($un.Values['unload_ms']) ms): $runtimeName gone=$gone, ue5_probe.dll gone=$probeGone, game alive=$alive")
    }
    [void](Wait-Until { (Read-Text $log1) -match 'subsystems destroyed' } 5000)
    $text1 = Read-Text $log1
    $stats1 = Get-UnloadStats $text1
    [void](Check ($null -ne $stats1 -and $stats1.Quiescent -and $stats1.Frames -gt 0) "runtime reported quiescent unload with frames > 0")
    $probeText = Read-Text $probeCsv
    [void](Check ($probeText -match 'frame,measurements,,,,,,,,,,,1,complete') "ue5_probe CSV complete ($probeCsv)")
    [void](Check (-not ($probeText -match 'consistent=0')) 'scalar / sse2 / avx2 hit counts identical')
    $readFailures = if ($probeText -match '(?m)^frame,probe_16_reads,(?:[^,]*,){10}(\d+),read_failures') { [long]$Matches[1] } else { -1 }
    $retiredAddrs = if ($probeText -match '(?m)^frame,retired_addrs,(?:[^,]*,){10}(\d+),addresses') { [long]$Matches[1] } else { -1 }
    if ($MaxConsecutiveFailures -gt 0) {
        # each dead address costs at most max_consecutive_failures reads before it is retired
        $probeCount = if ($probeText -match '(?m)^frame,retired_addrs,.*active=\d+/(\d+)') { [long]$Matches[1] } else { 0 }
        $bound = $probeCount * $MaxConsecutiveFailures
        [void](Check ($readFailures -ge 0 -and $retiredAddrs -ge 0 -and $readFailures -le $bound) "frame probe read failures $readFailures <= $probeCount probes x max_consecutive_failures $MaxConsecutiveFailures (retired $retiredAddrs)")
    } else {
        Write-Host "    info  circuit breaker off: frame probe read failures = $readFailures (ablation run, not checked)"
    }
    Copy-Log $log1
    if (Test-Path $probeCsv) { Copy-Item $probeCsv (Join-Path $logsDir "phase1_ue5_probe_$gamePid.csv") -Force }

    $rows = New-Object System.Collections.Generic.List[string]
    $rows.Add($evalHeader)
    foreach ($line in ($probeText -split "`r?`n")) {
        if ($line -and -not $line.StartsWith('record,')) { $rows.Add($line) }
    }
    $driver = if ($text1 -match '\(probe driver: (\w+)\)') { $Matches[1] } else { 'unknown' }
    $rows.Add("runtime,inject_ms,,,,,,,,,,,$(Fmt (Get-Double $inj.Values 'inject_ms')),ms,pid=$gamePid")
    $rows.Add("runtime,unload_ms,,,,,,,,,,,$(Fmt (Get-Double $un.Values 'unload_ms')),ms,module_unloaded=$([int]$gone) target_alive=$([int]$alive)")
    $rows.Add("runtime,present_hook,,,,,,,,,,,$([int]$hooked),ok,graphics_api=$graphicsApi probe_driver=$driver first_frame=$([int]$firstFrame)")
    foreach ($k in $moduleInfo.Keys) {
        $mi = $moduleInfo[$k]
        $p = if ($mi.Path) { $mi.Path -replace ',', ';' } else { '-' }
        $rows.Add("precheck,module_$([IO.Path]::GetFileNameWithoutExtension($k)),,,,,,,,,,,$([int]$mi.Loaded),loaded,system=$([int]$mi.System) third_party=$([int]$mi.ThirdParty) path=$p")
    }
    if ($null -ne $stats1) {
        $rows.Add("runtime,frame_callback,,$($stats1.Frames),,,,,$(Fmt ($stats1.P50 * 1000) 'F1'),$(Fmt ($stats1.P95 * 1000) 'F1'),$(Fmt ($stats1.P99 * 1000) 'F1'),$(Fmt ($stats1.Mean * 1000) 'F1'),$(Fmt $stats1.Max 'F2'),max_us,Vespera pipeline per Present (skipped=$($stats1.Skipped))")
    }
    Set-Content -Path $evalCsv -Encoding ascii -Value $rows
    $phase1 = [pscustomobject]@{ Stats = $stats1; Probe = $probeText; Driver = $driver }
    Write-Step "wrote $evalCsv"

    if ($abort) {
        Write-Host ''
        Write-Host 'Phase 1 was refused (injection / Present hook / first frame). Stopping safely: no retry, no bypass, Phase 2 skipped.' -ForegroundColor Red
        Write-Host "injector exit code: $($inj.Code)  (1 failed / 2 timeout / 3 target died / 4 Win32 error)"
        Write-Host '---- injector output (raw) ----'
        Write-Host $inj.Output
        Write-Host "---- runtime log errors ($log1) ----"
        foreach ($line in ($text1 -split "`r?`n")) { if ($line -match '\[(warn|warning|error|critical)\]') { Write-Host $line } }
        Write-Host "game alive: $alive; $runtimeName loaded: $(-not $gone)"
        $script:abortedPhase1 = $true
    }

    # ------------------------------------------------------------- phase 2 --
    if (-not $script:abortedPhase1) {
        Write-Step "Phase 2: $Cycles Clean Unload cycles (alternating ue5_probe.dll / ue5_dx11_probe.lua)"
        $cycleRows.Add('cycle,adapter,inject_ok,first_frame_ok,adapter_ok,unload_ok,module_unloaded,target_alive,inject_ms,first_frame_ms,unload_ms,frames,callback_p50_us,callback_p95_us,callback_mean_us')
        for ($c = 1; $c -le $Cycles; $c++) {
            if (-not (Test-Alive $gamePid)) { [void](Check $false "game still running before cycle $c"); break }
            $isLua = ($c % 2) -eq 0
            $adapter = if ($isLua) { 'lua' } else { 'dll' }
            $logName = "cycle{0:D2}_{1}" -f $c, $adapter
            $logC = Join-Path $stage "$($logName)_$gamePid.log"
            Write-Ini ($(if ($isLua) { 'lua_script = ue5_dx11_probe.lua' } else { 'plugin_dll = ue5_probe.dll' })) "$($logName)_{pid}.log"
            $i = Invoke-Injector @('--pid', "$gamePid", '--dll', $stagedRuntime, '--timeout-ms', '20000')
            $sw = [Diagnostics.Stopwatch]::StartNew()
            $ff = ($i.Code -eq 0) -and (Wait-Until { (Read-Text $logC) -match '\[frame\] first frame callback' } 15000)
            $ffMs = if ($ff) { $sw.Elapsed.TotalMilliseconds } else { -1.0 }
            if ($ff) { Start-Sleep -Milliseconds 1500 } # Present callbacks keep running
            $u = Invoke-Injector @('--pid', "$gamePid", '--unload', '--timeout-ms', '15000')
            $g = (-not (Test-Loaded $gamePid $runtimeName)) -and (-not (Test-Loaded $gamePid 'ue5_probe.dll'))
            $a = Test-Alive $gamePid
            [void](Wait-Until { (Read-Text $logC) -match 'subsystems destroyed' } 5000)
            $t = Read-Text $logC
            $st = Get-UnloadStats $t
            $adapterOk = if ($isLua) { $t -match 'ue5_dx11_probe lua frames=\d+' -and -not ($t -match '\[error\] \[tid \d+\] lua:') } else { $t -match 'ue5_probe detached: frames=[1-9]' }
            $frames = if ($null -ne $st) { $st.Frames } else { 0 }
            $pass = ($i.Code -eq 0) -and $ff -and $adapterOk -and ($u.Code -eq 0) -and $g -and $a -and $frames -gt 0
            [void](Check $pass ("cycle {0,2} ({1}): inject {2} ms, first frame {3} ms, frames {4}, unload {5} ms, gone={6}, alive={7}" -f $c, $adapter, $i.Values['inject_ms'], (Fmt $ffMs 'F0'), $frames, $u.Values['unload_ms'], $g, $a))
            $p50 = if ($null -ne $st) { Fmt $st.P50 } else { '' }
            $p95 = if ($null -ne $st) { Fmt $st.P95 } else { '' }
            $mean = if ($null -ne $st) { Fmt $st.Mean } else { '' }
            $cycleRows.Add(("{0},{1},{2},{3},{4},{5},{6},{7},{8},{9},{10},{11},{12},{13},{14}" -f $c, $adapter, [int]($i.Code -eq 0), [int]$ff,
                [int][bool]$adapterOk, [int]($u.Code -eq 0), [int]$g, [int]$a, (Fmt (Get-Double $i.Values 'inject_ms')), (Fmt $ffMs 'F1'),
                (Fmt (Get-Double $u.Values 'unload_ms')), $frames, $p50, $p95, $mean))
            Copy-Log $logC
            if (-not $g) { Write-Host '    runtime still loaded: stopping the stress loop (game left running)' -ForegroundColor Red; break }
        }
        Set-Content -Path $unloadCsv -Encoding ascii -Value $cycleRows
        Write-Step "wrote $unloadCsv"
    }
}
finally {
    if ((Test-Alive $gamePid) -and (Test-Loaded $gamePid $runtimeName)) {
        Write-Step "cleanup: $runtimeName still loaded, requesting Clean Unload"
        [void](Invoke-Injector @('--pid', "$gamePid", '--unload', '--timeout-ms', '15000'))
    }
    Remove-Item $iniPath -Force -ErrorAction SilentlyContinue
    if ($hadIni) { Move-Item $iniBackup $iniPath -Force }
    Get-ChildItem $stage -Filter 'ue5_probe_*.csv' -ErrorAction SilentlyContinue | ForEach-Object { Copy-Item $_.FullName (Join-Path $logsDir $_.Name) -Force }
}

# ----------------------------------------------------------------- summary --
Write-Host ''
Write-Host "==== M7 Devil May Cry 5 (RE Engine, $graphicsApi) summary ====" -ForegroundColor Cyan
foreach ($k in $moduleInfo.Keys) { $mi = $moduleInfo[$k]; Write-Host ("  {0,-12} loaded={1} system={2} third_party={3} {4}" -f $k, [int]$mi.Loaded, [int]$mi.System, [int]$mi.ThirdParty, $mi.Path) }
Write-Host "game pid $gamePid alive: $(Test-Alive $gamePid); $runtimeName loaded: $(if (Test-Alive $gamePid) { Test-Loaded $gamePid $runtimeName } else { 'n/a' })"
if ($null -ne $phase1) {
    foreach ($line in ($phase1.Probe -split "`r?`n")) {
        if ($line -match '^(process|scan|read_cache),') { Write-Host "  $line" }
    }
    foreach ($line in ($phase1.Probe -split "`r?`n")) {
        if ($line -match '^(config,|frame,(fps|native_device_pct|probe_16_reads|adapter_callback|cache_hit_valid|cache_hit_negative|cache_miss_vq|retired_addrs),)') { Write-Host "  $line" }
    }
    if ($null -ne $phase1.Stats) {
        Write-Host ("  runtime frame callback: p50 {0} us, p95 {1} us, mean {2} us over {3} Present frames (probe driver {4})" -f
            (Fmt $phase1.Stats.P50 'F2'), (Fmt $phase1.Stats.P95 'F2'), (Fmt $phase1.Stats.Mean 'F2'), $phase1.Stats.Frames, $phase1.Driver)
        $mspfRow = ($phase1.Probe -split "`r?`n") | Where-Object { $_ -match '^frame,mspf,' } | Select-Object -First 1
        if ($mspfRow) {
            $mspf = [double]::Parse(($mspfRow -split ',')[12], $inv)
            if ($mspf -gt 0) {
                Write-Host ("  frame budget: callback mean {0} us = {1} % of the p50 frame time ({2} ms)" -f
                    (Fmt $phase1.Stats.Mean 'F2'), (Fmt (100.0 * $phase1.Stats.Mean / 1000.0 / $mspf) 'F3'), (Fmt $mspf 'F3'))
            }
        }
    }
}
if ($cycleRows.Count -gt 1) {
    $ok = @($cycleRows | Select-Object -Skip 1 | Where-Object { ($_ -split ',')[2..7] -notcontains '0' }).Count
    Write-Host "  clean unload cycles passed: $ok / $($cycleRows.Count - 1)"
}
Write-Host "  CSVs: $evalCsv"
Write-Host "        $unloadCsv"
Write-Host "  logs: $logsDir"
Write-Host ("total {0:N1} s, failures: {1}" -f $swTotal.Elapsed.TotalSeconds, $script:failures.Count)
foreach ($f in $script:failures) { Write-Host "  FAIL $f" -ForegroundColor Red }
if ($script:abortedPhase1) { Write-Host 'Phase 1 refused: stopped safely (exit 4).' -ForegroundColor Red; exit 4 }
if ($script:failures.Count -gt 0) { exit 1 }
exit 0
