param(
    [Parameter(Mandatory = $true)]
    [string]$StagingProofPath,
    [Parameter(Mandatory = $true)]
    [string]$ResultsPath,
    [string]$SummaryPath = $env:GITHUB_STEP_SUMMARY
)

# Proves a D3D12 WARP smoke actually ran instead of silently skipping because
# the DirectStorage runtime was not staged, and publishes the verdict to the
# GitHub job summary even when the smoke fails.

$ErrorActionPreference = 'Stop'

$summaryLines = [System.Collections.Generic.List[string]]::new()

function Add-SummaryLine {
    param([string]$Text)
    if ($SummaryPath) { $summaryLines.Add($Text) }
}

function Write-Summary {
    if (-not $SummaryPath -or $summaryLines.Count -eq 0) { return }
    $text = ($summaryLines -join "`n") + "`n"
    [System.IO.File]::AppendAllText($SummaryPath, $text, [System.Text.UTF8Encoding]::new($false))
}

function Fail-WithSummary {
    param([string]$Message)
    Write-Host "ERROR: $Message" -ForegroundColor Red
    Add-SummaryLine "### D3D12 WARP smoke"
    Add-SummaryLine ""
    Add-SummaryLine "**Result: FAILED**"
    Add-SummaryLine ""
    Add-SummaryLine ("- Reason: $Message")
    Add-SummaryLine ("- Staging proof: $StagingProofPath")
    Add-SummaryLine ("- Results: $ResultsPath")
    Add-SummaryLine ""
    Write-Summary
    exit 1
}

if (-not (Test-Path -LiteralPath $StagingProofPath)) {
    Fail-WithSummary "staging proof not found"
}
$proof = Get-Content -LiteralPath $StagingProofPath -Raw
if ($proof -match 'no dstorage\*\.dll') {
    Fail-WithSummary "the runner reported no dstorage*.dll; the smoke did not stage a runtime"
}
$stagedMatch = [regex]::Match($proof, 'Staged (\d+) DirectStorage runtime DLL\(s\) into fixture')
if (-not $stagedMatch.Success) {
    Fail-WithSummary "the staging proof has no 'Staged N DirectStorage runtime DLL(s)' line"
}
$stagedCount = $stagedMatch.Groups[1].Value

if (-not (Test-Path -LiteralPath $ResultsPath)) {
    Fail-WithSummary "results JSON not found"
}
try {
    $results = Get-Content -LiteralPath $ResultsPath -Raw | ConvertFrom-Json
} catch {
    Fail-WithSummary "results JSON could not be parsed: $($_.Exception.Message)"
}
$cases = @($results.results)
$gpuCases = @($cases | Where-Object {
    $_.suite -eq 'gpu_warp_smoke' -or $_.suite -like 'gpu_*' -or $_.name -like 'gpu_*'
})
if ($gpuCases.Count -eq 0) {
    Fail-WithSummary "results JSON has no GPU cases; the filter did not select the smoke"
}
$smoke = @($gpuCases | Where-Object { $_.suite -eq 'gpu_warp_smoke' -and $_.name -eq 'win32_backend_active' })
if ($smoke.Count -ne 1) {
    Fail-WithSummary "expected exactly one gpu_warp_smoke.win32_backend_active result, found $($smoke.Count)"
}
if ($smoke[0].status -ne 'pass') {
    $detail = ''
    if ($smoke[0].failures -and $smoke[0].failures.Count -gt 0) {
        $detail = ' (' + (($smoke[0].failures | ForEach-Object { $_.message }) -join '; ') + ')'
    }
    Fail-WithSummary "gpu_warp_smoke.win32_backend_active status is '$($smoke[0].status)', expected 'pass'$detail"
}
$skipped = @($gpuCases | Where-Object { $_.status -eq 'skip' })
if ($skipped.Count -eq $gpuCases.Count) {
    Fail-WithSummary "every GPU case skipped; the WARP smoke did not run"
}

$passCount = @($gpuCases | Where-Object { $_.status -eq 'pass' }).Count
$failCount = @($gpuCases | Where-Object { $_.status -eq 'fail' }).Count
$skipCount = $skipped.Count

Add-SummaryLine "### D3D12 WARP smoke"
Add-SummaryLine ""
Add-SummaryLine "**Result: PASSED**"
Add-SummaryLine ""
Add-SummaryLine ("- DirectStorage runtime DLLs staged: $stagedCount")
Add-SummaryLine ("- GPU cases: $passCount passed, $failCount failed, $skipCount skipped")
Add-SummaryLine ("- Backend assertion (gpu_warp_smoke.win32_backend_active): $($smoke[0].status)")
Add-SummaryLine ""
Write-Summary

Write-Host ("WARP smoke verified: runtime DLLs staged, {0} GPU case(s), backend assertion {1}." -f $gpuCases.Count, $smoke[0].status) -ForegroundColor Green
