<#
.SYNOPSIS
    Check whether a build or a gdextest run is active in a workspace before landing.

.DESCRIPTION
    git wt step push advances the target ref and rewrites files in the worktree
    where that branch is checked out. If a build or a gdextest run is active there,
    the landing changes sources, SConstruct, fixtures or generated headers under
    the running process, producing a mixed-tree result or stale build state.

    Both producers hold workspace-keyed named kernel mutexes for their whole run:
      dsgd_build_*  .vscode/build_remote.ps1
      dsgd_run_*    tools/run_guard.ps1 (run_gdextest_local.ps1, run_d3d12_windowed.ps1)

    This tool opens those mutexes read-only and reports which are held. It never
    holds a guard itself and never kills a process. If the guard cannot be probed,
    it exits 2 with a warning rather than claiming the workspace is free.

    Deliberately limited to the two existing guards. Other runnable tools
    (check_scripts.ps1, ensure_project_imported.ps1, the export-contract gate,
    run_gut.py, scons_cache.ps1) currently expose no mutex, so this check cannot
    see them. Treat that as a known gap, not as proof that no tool is running.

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

$guards = @(
    [pscustomobject]@{ Label = 'build'; Name = Get-GuardName -Prefix 'dsgd_build_' -Workspace $workspaceRoot },
    [pscustomobject]@{ Label = 'gdextest run'; Name = Get-GuardName -Prefix 'dsgd_run_' -Workspace $workspaceRoot }
)

$busy = @()
$unknown = @()
foreach ($guard in $guards) {
    $held = Test-GuardHeld -Name $guard.Name
    if ($null -eq $held) {
        $unknown += $guard.Label
    }
    elseif ($held) {
        $busy += $guard.Label
    }
}

if ($busy.Count -gt 0) {
    Write-Host "[wt] BUSY: $($busy -join ', ') active in $workspaceRoot" -ForegroundColor Red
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
