<#
.SYNOPSIS
    Report machine-local paths and skip-based test gates in added lines of a diff.

.DESCRIPTION
    Scans only added lines of a staged diff (--Cached) or a commit range
    (<target>..HEAD) for absolute paths, usernames, worktree and scratch paths,
    and GDEX_SKIP. This is a review aid, not a gate: it always exits 0 so a
    caller can run it without changing commit or landing behaviour.

    A hit is not automatically wrong. Environment gates legitimately use
    GDEX_SKIP, and a documented path constant may be intentional. Every hit
    needs a human or agent judgement before committing or landing.

.PARAMETER Cached
    Scan the staged diff. Mutually exclusive with Range.

.PARAMETER Range
    Scan a git revision range, for example dev/1.1..HEAD. Mutually exclusive
    with Cached.

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File tools/wt_check_added_paths.ps1 -Cached

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File tools/wt_check_added_paths.ps1 -Range dev/1.1..HEAD
#>
[Diagnostics.CodeAnalysis.SuppressMessageAttribute('PSAvoidUsingWriteHost', '', Justification = 'Review helper; console output is the interface.')]
[CmdletBinding()]
param(
    [switch]$Cached,
    [string]$Range
)

$ErrorActionPreference = 'Stop'

if ($Cached -and $Range) {
    Write-Host 'ERROR: choose -Cached or -Range, not both.' -ForegroundColor Red
    exit 1
}
if (-not $Cached -and -not $Range) {
    Write-Host 'ERROR: supply -Cached or -Range <target>..HEAD.' -ForegroundColor Red
    exit 1
}

if ($Cached) {
    $diffArgs = @('diff', '--cached', '--no-color', '-U0')
}
else {
    $diffArgs = @('diff', '--no-color', '-U0', $Range)
}

# Native stderr redirected with 2>&1 becomes a terminating ErrorRecord under
# ErrorActionPreference Stop, so suspend Stop for this one call.
$previousPreference = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
try {
    $diff = @(git @diffArgs 2>&1)
    $diffExit = $LASTEXITCODE
}
finally {
    $ErrorActionPreference = $previousPreference
}

if ($diffExit -ne 0) {
    Write-Host "ERROR: git diff failed with exit $diffExit" -ForegroundColor Red
    $diff | ForEach-Object { Write-Host $_ -ForegroundColor Red }
    exit 0
}

# Added lines only. Skip the +++ file header so a filename containing a path
# does not count as a content hit.
$added = @($diff | Where-Object { $_ -like '+*' -and $_ -notlike '+++*' })

# The drive-letter pattern requires a non-word boundary before the letter so
# Godot scheme paths (res://, user://) are not mistaken for Windows drives.
$patterns = @(
    '(?<![A-Za-z0-9])[A-Za-z]:[\\/]',
    '(?<![A-Za-z0-9])/(Users|home)/',
    '\\Users\\',
    '\.worktrees[\\/]',
    '\.agents[\\/]scratch',
    'GDEX_SKIP'
)

$hits = @($added | Where-Object {
    $line = $_
    @($patterns | Where-Object { $line -match $_ }).Count -gt 0
})

if ($hits.Count -eq 0) {
    Write-Host "[wt] No added-line path or skip hits ($($added.Count) added line(s) scanned)."
    exit 0
}

Write-Host "[wt] Review $($hits.Count) added line(s):" -ForegroundColor Yellow
foreach ($hit in $hits) {
    Write-Host $hit -ForegroundColor Yellow
}
exit 0
