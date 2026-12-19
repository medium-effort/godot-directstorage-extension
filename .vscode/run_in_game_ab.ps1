<#
.SYNOPSIS
    Runs the in-game loader-path A/B benchmark for DirectStorage decompression.

.DESCRIPTION
    Generates the chunked .dstex fixtures, then runs the same texture-loading
    scene in four separate processes:
      gpu       default GPU path
      gpu_ref   GPU with DisableGpuDecompressionMetacommand
      cpu       disable_gpu_decompression (loader CPU path)
      software  force_software_fallback (software backend)

    Each arm reports loader-path load time, frame-time percentiles, hitches, and
    the loader's GPU/CPU-fallback counters. The process separation is required
    because the DirectStorage configuration is process-global.

    Windowed D3D12 is required. Close other GPU/CPU-heavy applications and keep
    the device on the same power plan for all arms.

.PARAMETER GodotExe
    Godot console executable. Defaults to GODOT_CONSOLE_PATH, then the first
    *console.exe under the per-user Godot versions folder.

.PARAMETER Count
    Number of 2048x2048 fixtures loaded per arm.

.PARAMETER DurationSec
    Frame-time sampling duration per arm, in seconds.

.PARAMETER ChunkKb
    Fixture chunk size in KiB.

.PARAMETER TimeoutSec
    Per-process timeout. The runner kills a process that exceeds it.

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File .vscode/run_in_game_ab.ps1
#>
param(
    [string]$GodotExe = "",
    [int]$Count = 8,
    [int]$DurationSec = 8,
    [int]$ChunkKb = 256,
    [int]$TimeoutSec = 180,
    [int]$StagingMb = 0,
    [string]$WindowPosition = "bottom-right",
    [int]$WindowWidth = 640,
    [int]$WindowHeight = 360,
    [int]$WindowMargin = 8,
    [string[]]$Arms = @("gpu", "gpu_ref", "cpu", "software")
)

$ErrorActionPreference = 'Stop'
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$ProjectPath = Join-Path $RepoRoot "project"
$LogDir = Join-Path $RepoRoot "build/in_game_ab"
New-Item -ItemType Directory -Force -Path $LogDir | Out-Null

function Resolve-GodotConsole {
    param([string]$Explicit)
    if (-not [string]::IsNullOrWhiteSpace($Explicit) -and (Test-Path -LiteralPath $Explicit -PathType Leaf)) {
        return (Resolve-Path -LiteralPath $Explicit).Path
    }
    if (-not [string]::IsNullOrWhiteSpace($env:GODOT_CONSOLE_PATH) -and
            (Test-Path -LiteralPath $env:GODOT_CONSOLE_PATH -PathType Leaf)) {
        return (Resolve-Path -LiteralPath $env:GODOT_CONSOLE_PATH).Path
    }
    $versions = Join-Path $env:APPDATA "Godot/app_userdata/Godots/versions"
    if (Test-Path -LiteralPath $versions -PathType Container) {
        $candidates = @(Get-ChildItem -LiteralPath $versions -Recurse -File -Filter "*console.exe" -ErrorAction SilentlyContinue)
        $preferred = $candidates | Where-Object { $_.Name -match '4\.7' } |
            Sort-Object LastWriteTime -Descending | Select-Object -First 1
        if ($null -ne $preferred) {
            return $preferred.FullName
        }
        $candidate = $candidates | Sort-Object LastWriteTime -Descending | Select-Object -First 1
        if ($null -ne $candidate) {
            return $candidate.FullName
        }
    }
    return ""
}

function Get-BenchmarkWindowArgs {
    $result = @("--windowed", "--resolution", "$WindowWidth`x$WindowHeight")
    if ($WindowPosition -eq "bottom-right") {
        try {
            Add-Type -AssemblyName System.Windows.Forms
            $work = [System.Windows.Forms.Screen]::PrimaryScreen.WorkingArea
            $x = [Math]::Max($work.Left, $work.Right - $WindowWidth - $WindowMargin)
            $y = [Math]::Max($work.Top, $work.Bottom - $WindowHeight - $WindowMargin)
            $result += @("--position", "$x,$y")
        } catch {
            Write-Host "[in-game-ab] Could not resolve the screen work area; using the default window position." -ForegroundColor Yellow
        }
    }
    return $result
}

function Invoke-Godot {
    param(
        [string[]]$Arguments,
        [string]$LogName
    )
    $outLog = Join-Path $LogDir "$LogName.out.log"
    $errLog = Join-Path $LogDir "$LogName.err.log"
    Remove-Item -LiteralPath $outLog, $errLog -Force -ErrorAction SilentlyContinue
    $quoted = @($Arguments | ForEach-Object {
        if ($_ -match '[\s"]') { '"' + ($_ -replace '"', '\"') + '"' } else { $_ }
    })
    $argString = $quoted -join ' '
    $proc = Start-Process -FilePath $GodotExe -ArgumentList $argString -NoNewWindow -PassThru `
        -RedirectStandardOutput $outLog -RedirectStandardError $errLog
    $finished = $proc.WaitForExit($TimeoutSec * 1000)
    if (-not $finished) {
        try { $proc.Kill() } catch { }
        Write-Host "[in-game-ab] TIMEOUT after ${TimeoutSec}s: $LogName" -ForegroundColor Red
        if (Test-Path -LiteralPath $outLog) { Get-Content -LiteralPath $outLog -Tail 40 }
        if (Test-Path -LiteralPath $errLog) { Get-Content -LiteralPath $errLog -Tail 40 }
        return 124
    }
    # The timed overload can return before the process object publishes ExitCode;
    # the parameterless overload flushes it.
    $proc.WaitForExit()
    $exitCode = if ($null -eq $proc.ExitCode) { 0 } else { [int]$proc.ExitCode }
    if ($exitCode -ne 0) {
        Write-Host "[in-game-ab] FAILED ($exitCode): $LogName" -ForegroundColor Red
        if (Test-Path -LiteralPath $outLog) { Get-Content -LiteralPath $outLog -Tail 80 }
        if (Test-Path -LiteralPath $errLog) { Get-Content -LiteralPath $errLog -Tail 80 }
    }
    return $exitCode
}

$GodotExe = Resolve-GodotConsole -Explicit $GodotExe
if ([string]::IsNullOrWhiteSpace($GodotExe)) {
    Write-Error "No Godot console executable found. Pass -GodotExe or set GODOT_CONSOLE_PATH."
    exit 1
}
$version = (& $GodotExe --version 2>$null | Select-Object -First 1)
if ($version -notmatch '^4\.') {
    Write-Error "Expected a Godot 4 console executable, got '$version' from $GodotExe"
    exit 1
}
Write-Host "[in-game-ab] Godot: $GodotExe ($version)"
$windowArgs = Get-BenchmarkWindowArgs
Write-Host "[in-game-ab] Window: $WindowPosition ${WindowWidth}x${WindowHeight} args=$($windowArgs -join ' ')"

$extCfg = Join-Path $ProjectPath ".godot/extension_list.cfg"
if (-not (Test-Path -LiteralPath $extCfg -PathType Leaf)) {
    Write-Host "[in-game-ab] Project not imported; warming .godot/extension_list.cfg..." -ForegroundColor Yellow
    & (Join-Path $RepoRoot "tools/ensure_project_imported.ps1")
    if ($LASTEXITCODE -ne 0) {
        Write-Error "Project import failed; run tools/ensure_project_imported.ps1."
        exit 1
    }
}

Write-Host "[in-game-ab] Generating fixtures: chunk=${ChunkKb}KiB count=$Count" -ForegroundColor Cyan
foreach ($codec in @("gdeflate", "zstd")) {
    $genExit = Invoke-Godot -LogName "generate-$codec" -Arguments (@(
        "--path", $ProjectPath,
        "--rendering-driver", "d3d12"
    ) + $windowArgs + @(
        "-s", "res://benchmark/bench_chunked_upload.gd",
        "--",
        "--generate",
        "--chunk-list=$ChunkKb",
        "--count=$Count",
        "--codec=$codec"
    ))
    if ($genExit -ne 0) {
        Write-Error "Fixture generation ($codec) failed. See $LogDir/generate-$codec.*.log"
        exit $genExit
    }
}

$validArms = @("gpu", "gpu_ref", "cpu", "software", "zstd", "zstd_ref", "zstd_cpu")
# -File passes "-Arms a,b" as ONE string, so split the comma form here.
$arms = @($Arms | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
$results = @()
foreach ($arm in $arms) {
    if ($arm -notin $validArms) {
        Write-Error "Unknown arm '$arm'. Use $($validArms -join ', ')."
        exit 1
    }
    $fixturesRel = "res://.godot/bench_tmp/chunk_$ChunkKb"
    if ($arm -like "zstd*") {
        $fixturesRel = "$fixturesRel/zstd"
    }
    $outRel = "res://.godot/bench_in_game_$arm.json"
    $outAbs = Join-Path $ProjectPath ".godot/bench_in_game_$arm.json"
    Remove-Item -LiteralPath $outAbs -Force -ErrorAction SilentlyContinue
    Write-Host "[in-game-ab] Running arm '$arm'..." -ForegroundColor Cyan
    $exitCode = Invoke-Godot -LogName $arm -Arguments (@(
        "--path", $ProjectPath,
        "--rendering-driver", "d3d12"
    ) + $windowArgs + @(
        "-s", "res://benchmark/bench_in_game_ab.gd",
        "--",
        "--arm=$arm",
        "--count=$Count",
        "--chunk-kb=$ChunkKb",
        "--duration=$DurationSec",
        "--fixtures=$fixturesRel",
        "--staging-mb=$StagingMb",
        "--out=$outRel"
    ))
    if ($exitCode -ne 0) {
        Write-Error "Arm '$arm' failed. See $LogDir/$arm.*.log"
        exit $exitCode
    }
    if (-not (Test-Path -LiteralPath $outAbs -PathType Leaf)) {
        Write-Error "Arm '$arm' produced no result JSON at $outAbs"
        exit 1
    }
    $results += (Get-Content -LiteralPath $outAbs -Raw | ConvertFrom-Json)
}

$summary = $results | ForEach-Object {
    [pscustomobject]@{
        Arm = $_.arm
        Codec = $_.codec
        Backend = $_.backend
        D3D12 = $_.d3d12
        GPUEnabled = $_.gpu_decompression_enabled
        GDeflateTier = $_.gdeflate_tier
        LoadMs = [math]::Round([double]$_.load_ms, 2)
        LoadMiBps = [math]::Round([double]$_.load_mib_s, 2)
        P50ms = [math]::Round([double]$_.p50_ms, 2)
        P95ms = [math]::Round([double]$_.p95_ms, 2)
        P99ms = [math]::Round([double]$_.p99_ms, 2)
        OnePctLowFPS = [math]::Round([double]$_.one_percent_low_fps, 1)
        Hitches33ms = $_.hitches_over_33ms
        GpuLoads = $_.loader_gpu_loads
        CpuFallbacks = ($_.loader_cpu_fallbacks | ConvertTo-Json -Compress)
    }
}

Write-Host ""
Write-Host "[in-game-ab] Results" -ForegroundColor Green
$summary | Format-Table -AutoSize | Out-String -Width 260 | Write-Host
Write-Host "[in-game-ab] Logs: $LogDir"
Write-Host "[in-game-ab] Please keep the device idle during the whole sequence; the arms are separate processes and must share the same machine state."
