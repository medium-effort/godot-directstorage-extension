<#
.SYNOPSIS
    Cross-runner concurrency guards: one gdextest run per workspace, plus a
    machine-wide guard for runs whose results depend on shared CPU/GPU time.

.DESCRIPTION
    Two named kernel mutexes are available, both held for the whole run and
    both released by the kernel when the owning process terminates, so neither
    can go stale and neither needs manual cleanup. That matters here because
    both runners are designed to be killed by their own watchdog.

    1. dsgd_run_<workspace hash> (Get-RunGuardName). One run per workspace.
       run_d3d12_windowed.ps1 and run_gdextest_local.ps1 both drive Godot against
       the SAME fixture project (build/gdextest/project) of the same checkout, so
       two concurrent runs destroy each other instead of merely contending:

         * The windowed runner copies bin/libdsgd_tests.dll and dstorage*.dll
           into the fixture addons bin with -Force. A live engine has the test
           library mapped from there, so the copy fails with a bare Win32
           sharing violation under $ErrorActionPreference = "Stop" - an error
           that reads like a broken build, not like "a run is already in flight".
         * Both runners write the same result JSON, and the windowed runner
           writes fixed redirect logs (.vscode/d3d12_stdout.log,
           d3d12_stderr.log) and clears them before launching. The second run
           deletes the first run's artifacts.
         * run_gdextest_local.ps1 regenerates the fixture (generate_fixture.py
           rewrites addons/gdextest/gdextest.gdextension and its bin/), and its
           Stop-OrphanFixtureProcess taskkills every Godot process whose command
           line names this worktree's fixture path - i.e. it kills a live
           windowed run mid-suite.

    2. dsgd_run_global (Get-GlobalRunGuardName). One timing-sensitive run per
       machine, across all worktrees. Different worktrees have separate fixtures,
       so they do not collide on files, but they still share the same CPU cores,
       the same GPU and the same wall clock. Two concurrent full headless suites,
       or two windowed D3D12 suites, oversubscribe the worker pool and distort
       the bounded timing assertions (poll_budget microsecond ceilings, GPU
       readback windows, wait_for_completion tolerance bands). This second mutex
       has no workspace hash, so those runs serialize while unrelated headless
       runs in other worktrees stay parallel. Both runners expose -NoGlobalGuard
       for the legitimate case of separate GPUs or separate machines where that
       contention does not exist.

    Deliberately NOT the build guard (dsgd_build_*, see .vscode/build_remote.ps1):
    a run touches neither the SCons object tree, nor the gdextest_scons.ok
    marker, nor src/gen, nor any compiler process, so a run must not block
    behind a multi-minute remote build.

    Known gaps (the callers keep their existing orphan checks for these):
      * If the runner's PowerShell process is killed while the Godot child
        survives, both mutexes are released while the engine still holds the
        fixture DLLs. Caller-side stale-artifact checks still detect that.
      * A manually opened Godot editor on the fixture project takes no part in
        either guard.
      * The global guard is machine-wide, so it also serializes runs that would
        have been fine on separate hardware. -NoGlobalGuard is the escape hatch.
#>

# Workspace-keyed guard name. Normalization matches build_remote.ps1's
# Get-BuildGuardName so one checkout always maps to one object regardless of how
# the path was spelled (trailing separator, drive-letter case, .. segments).
function Get-RunGuardName {
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)][string]$Root)
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $digest = $sha.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($Root.TrimEnd('\', '/').ToLowerInvariant()))
    }
    finally {
        $sha.Dispose()
    }
    return "dsgd_run_" + ([System.BitConverter]::ToString($digest[0..7])).Replace('-', '')
}

# Machine-wide guard name. Deliberately has NO workspace hash: the contended
# resource (CPU cores, GPU, wall clock) is shared by every worktree on this
# machine, so a run in another checkout can break timing assertions here.
function Get-GlobalRunGuardName {
    [CmdletBinding()]
    param()
    return "dsgd_run_global"
}

# Suites whose assertions depend on wall-clock time, worker-pool sizing or the
# GPU. A full run (empty filter) or a filter that could select one of these
# suites takes the machine-wide guard; other headless runs stay parallel.
# Conservative on purpose: a false positive only costs a wait, a false negative
# lets two contending runs distort each other.
$script:TimingSensitiveSuites = @(
    # Generic tokens cover short wildcard filters such as '*cache*' and
    # '*budget*', which can select a sensitive suite without naming it fully.
    'cache',
    'budget',
    'timing',
    'perf',
    'concurren',
    'poll_budget',
    'compression',
    'gdeflate',
    'gpu_',
    'win32_',
    'fallback_backend',
    'context_lifecycle',
    'frame_window',
    'cpu_budget',
    'queue_capacity_concurrency',
    'batch_slot_pipelining',
    'stream_',
    'cache_budget',
    'cache_vram_budget',
    'preloader_budget',
    'render_handoff_queue'
)

function Test-TimingSensitiveFilter {
    [CmdletBinding()]
    param([string]$Filter)
    if ([string]::IsNullOrWhiteSpace($Filter)) { return $true }
    if ($Filter.Trim() -eq '*') { return $true }
    foreach ($needle in $script:TimingSensitiveSuites) {
        if ($Filter.IndexOf($needle, [System.StringComparison]::OrdinalIgnoreCase) -ge 0) {
            return $true
        }
    }
    return $false
}

# Returns Owned = $true (acquired), $false (held by another run), or $null (the
# guard object could not be created at all - the caller warns instead of
# bricking test runs on a policy quirk).
function Enter-RunGuard {
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)][string]$Name)
    # Global\ also covers a run started in another Windows session; the
    # per-session namespace is the fallback when policy denies Global objects.
    foreach ($prefix in @('Global\', '')) {
        $mutex = $null
        try {
            $mutex = New-Object System.Threading.Mutex($false, ($prefix + $Name)) -ErrorAction Stop
        }
        catch {
            continue
        }
        $owned = $false
        try {
            $owned = $mutex.WaitOne(0)
        }
        catch [System.Threading.AbandonedMutexException] {
            # The previous owner died mid-run; the kernel already released it.
            $owned = $true
        }
        if ($owned) {
            return [pscustomobject]@{ Owned = $true; Mutex = $mutex; FullName = ($prefix + $Name) }
        }
        $mutex.Dispose()
        return [pscustomobject]@{ Owned = $false; Mutex = $null; FullName = ($prefix + $Name) }
    }
    return [pscustomobject]@{ Owned = $null; Mutex = $null; FullName = $Name }
}
