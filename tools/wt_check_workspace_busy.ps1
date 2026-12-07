<#
.SYNOPSIS
    Check whether a build or a gdextest run is active in a workspace before landing.

.DESCRIPTION
    git wt step push advances the target ref and rewrites files in the worktree
    where that branch is checked out. If a build or a gdextest run is active there,
    the landing changes sources, SConstruct, fixtures or generated headers under
    the running process, producing a mixed-tree result or stale build state.

    The producers hold named kernel mutexes for their whole run:
      dsgd_build_*     .vscode/build_remote.ps1 (workspace-keyed)
      dsgd_run_<hash>  tools/run_guard.ps1 (workspace-keyed, both test runners)
      dsgd_run_global  tools/run_guard.ps1 (machine-wide, timing-sensitive runs)

    This tool opens those mutexes read-only and reports which are held. It never
    holds a guard itself and never kills a process. If the guard cannot be probed,
    it exits 2 with a warning rather than claiming the workspace is free.

    A held guard is reported with the owner process from the receipt that
    Enter-RunGuard writes at acquisition. The receipt is advisory: the kernel
    mutex is authoritative, so a receipt whose PID exited or was reused is
    labelled stale and never makes a free workspace look busy.

    The machine-wide guard is a conservative addition: a landing into workspace A
    is artifact-safe while a guarded test runs in workspace B, but this check
    reports BUSY for any machine-wide guard so a landing waits until no guarded
    test is active anywhere. Other runnable tools (check_scripts.ps1,
    ensure_project_imported.ps1, the export-contract gate, run_gut.py,
    scons_cache.ps1) expose no mutex, so this check cannot see them. Treat that
    as a known gap, not as proof that no tool is running.

.PARAMETER Root
    The workspace to check, normally the worktree where the landing target is
    checked out. Defaults to the repository root containing this script.

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File tools/wt_check_workspace_busy.ps1 -Root .worktrees/<branch>

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File tools/wt_check_workspace_busy.ps1
#>
[Diagnostics.CodeAnalysis.SuppressMessageAttribute('PSAvoidUsingWriteHost', '', Justification = 'Pre-landing check; console output is the interface.')]
[CmdletBinding()]
param(
    [string]$Root
)

$ErrorActionPreference = 'Stop'

# Some 5.1 hosts leave PSScriptRoot empty; MyInvocation is reliable for -File.
if ([string]::IsNullOrWhiteSpace($Root)) {
    $scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
    $Root = Split-Path -Parent $scriptDir
}

if (-not (Test-Path -LiteralPath $Root -PathType Container)) {
    Write-Host "ERROR: workspace not found: $Root" -ForegroundColor Red
    exit 2
}
$workspaceRoot = (Resolve-Path -LiteralPath $Root).Path.TrimEnd('\', '/')

function Get-GuardName {
    param(
        [Parameter(Mandatory = $true)][string]$Prefix,
        [Parameter(Mandatory = $true)][string]$Workspace
    )

    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $digest = $sha.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($Workspace.ToLowerInvariant()))
    }
    finally {
        $sha.Dispose()
    }
    return $Prefix + ([System.BitConverter]::ToString($digest[0..7])).Replace('-', '')
}

# OpenExisting does not create the mutex, so this probe cannot itself block a
# producer. WaitOne(0) briefly acquires a free guard; release it immediately.
function Test-GuardHeld {
    param([Parameter(Mandatory = $true)][string]$Name)

    foreach ($namespacePrefix in @('Global\', '')) {
        $fullName = $namespacePrefix + $Name
        $mutex = $null
        try {
            $mutex = [System.Threading.Mutex]::OpenExisting($fullName)
        }
        catch [System.Threading.WaitHandleCannotBeOpenedException] {
            continue
        }
        catch {
            continue
        }

        $acquired = $false
        try {
            $acquired = $mutex.WaitOne(0)
        }
        catch [System.Threading.AbandonedMutexException] {
            # Previous owner died; the kernel released the guard. We own it now.
            $acquired = $true
        }
        catch {
            $mutex.Dispose()
            return $null
        }

        if ($acquired) {
            $mutex.ReleaseMutex()
            $mutex.Dispose()
            return $false
        }

        $mutex.Dispose()
        return $true
    }
    return $false
}

# Resolve the receipt written by Enter-RunGuard for a held guard. Advisory only:
# the mutex decides BUSY, while the receipt only names the holder.
function Get-GuardReceiptInfo {
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)][string]$Name)
    $path = Get-GuardReceiptPath -Name $Name
    if (-not (Test-Path -LiteralPath $path)) {
        return $null
    }
    try {
        $receipt = [System.IO.File]::ReadAllText($path, [System.Text.UTF8Encoding]::new($false)) | ConvertFrom-Json
    }
    catch {
        return [pscustomobject]@{ Stale = $true; Reason = 'unreadable receipt' }
    }
    $pidValue = 0
    if (-not [int]::TryParse([string]$receipt.pid, [ref]$pidValue)) {
        return [pscustomobject]@{ Stale = $true; Reason = 'invalid pid in receipt' }
    }
    $proc = Get-Process -Id $pidValue -ErrorAction SilentlyContinue
    if ($null -eq $proc) {
        return [pscustomobject]@{ Stale = $true; Reason = ('pid {0} is gone' -f $pidValue) }
    }
    $recordedStart = [string]$receipt.process_start
    if (-not [string]::IsNullOrWhiteSpace($recordedStart)) {
        try {
            $currentStart = $proc.StartTime.ToUniversalTime().ToString('o')
            if ($currentStart -ne $recordedStart) {
                return [pscustomobject]@{ Stale = $true; Reason = ('pid {0} was reused' -f $pidValue) }
            }
        }
        catch { Write-Verbose -Message ("guard receipt: start time unavailable: " + $_.Exception.Message) }
    }
    $command = ''
    try {
        $ci = Get-CimInstance Win32_Process -Filter ("ProcessId={0}" -f $pidValue)
        if ($null -ne $ci) { $command = [string]$ci.CommandLine }
    }
    catch { Write-Verbose -Message ("guard receipt: command line unavailable: " + $_.Exception.Message) }
    return [pscustomobject]@{
        Stale = $false
        Pid = $pidValue
        Runner = [string]$receipt.runner
        Acquired = [string]$receipt.acquired
        Command = $command
    }
}

# The machine-wide guard has no workspace hash. Read its name from the same
# helper the runners dot-source so this check cannot drift from the producer.
. (Join-Path $PSScriptRoot "run_guard.ps1")
$globalRunGuardName = Get-GlobalRunGuardName

$guards = @(
    [pscustomobject]@{ Label = 'build'; Name = Get-GuardName -Prefix 'dsgd_build_' -Workspace $workspaceRoot },
    [pscustomobject]@{ Label = 'gdextest run'; Name = Get-GuardName -Prefix 'dsgd_run_' -Workspace $workspaceRoot },
    [pscustomobject]@{ Label = 'gdextest run (machine-wide)'; Name = $globalRunGuardName }
)

$busy = @()
$unknown = @()
$holders = @()
foreach ($guard in $guards) {
    $held = Test-GuardHeld -Name $guard.Name
    if ($null -eq $held) {
        $unknown += $guard.Label
    }
    elseif ($held) {
        $busy += $guard.Label
        $info = Get-GuardReceiptInfo -Name $guard.Name
        if ($null -eq $info) {
            $holders += ("{0}: no receipt (older runner or external holder)" -f $guard.Label)
        }
        elseif ($info.Stale) {
            $holders += ("{0}: stale receipt ({1})" -f $guard.Label, $info.Reason)
        }
        else {
            $command = $info.Command
            if ($command.Length -gt 240) { $command = $command.Substring(0, 240) + '...' }
            $holders += ("{0}: pid {1}, runner '{2}', acquired {3}; command: {4}" -f $guard.Label, $info.Pid, $info.Runner, $info.Acquired, $command)
        }
    }
}

if ($busy.Count -gt 0) {
    Write-Host "[wt] BUSY: $($busy -join ', ') active in $workspaceRoot" -ForegroundColor Red
    foreach ($holder in $holders) {
        Write-Host ("[wt]   holder: " + $holder) -ForegroundColor Yellow
    }
    Write-Host 'Wait for the running process to finish, then re-run this check. Do not kill it to land.' -ForegroundColor Yellow
    exit 1
}
if ($unknown.Count -gt 0) {
    Write-Host "[wt] UNKNOWN: could not probe $($unknown -join ', ') guard(s) in $workspaceRoot" -ForegroundColor Yellow
    Write-Host 'The workspace cannot be confirmed free. Other runnable tools are not covered by this check.' -ForegroundColor Yellow
    exit 2
}

Write-Host "[wt] FREE: no build or gdextest run guard is held for $workspaceRoot"
exit 0
