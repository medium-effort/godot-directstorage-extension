param(
    [Parameter(Mandatory = $true)]
    [string]$StagingProofPath,
    [Parameter(Mandatory = $true)]
    [string]$ResultsPath
)

# Proves a D3D12 WARP smoke actually ran instead of silently skipping because
# the DirectStorage runtime was not staged. The runner writes its staging proof
# to a dedicated file; Godot's redirected stdout does not contain runner lines.

$ErrorActionPreference = 'Stop'

if (-not (Test-Path -LiteralPath $StagingProofPath)) {
    Write-Host "ERROR: staging proof not found: $StagingProofPath" -ForegroundColor Red
    exit 1
}
$proof = Get-Content -LiteralPath $StagingProofPath -Raw
if ($proof -match 'no dstorage\*\.dll') {
    Write-Host "ERROR: the runner reported no dstorage*.dll; the smoke did not stage a runtime." -ForegroundColor Red
    exit 1
}
if ($proof -notmatch 'Staged \d+ DirectStorage runtime DLL\(s\) into fixture') {
    Write-Host "ERROR: the staging proof has no 'Staged N DirectStorage runtime DLL(s)' line." -ForegroundColor Red
    exit 1
}

if (-not (Test-Path -LiteralPath $ResultsPath)) {
    Write-Host "ERROR: results JSON not found: $ResultsPath" -ForegroundColor Red
    exit 1
}
$results = Get-Content -LiteralPath $ResultsPath -Raw | ConvertFrom-Json
$cases = @($results.results)
$gpuCases = @($cases | Where-Object {
    $_.suite -eq 'gpu_warp_smoke' -or $_.suite -like 'gpu_*' -or $_.name -like 'gpu_*'
})
if ($gpuCases.Count -eq 0) {
    Write-Host "ERROR: results JSON has no GPU cases; the filter did not select the smoke." -ForegroundColor Red
    exit 1
}
$smoke = @($gpuCases | Where-Object { $_.suite -eq 'gpu_warp_smoke' -and $_.name -eq 'win32_backend_active' })
if ($smoke.Count -ne 1) {
    Write-Host "ERROR: expected exactly one gpu_warp_smoke.win32_backend_active result, found $($smoke.Count)." -ForegroundColor Red
    exit 1
}
if ($smoke[0].status -ne 'pass') {
    Write-Host "ERROR: gpu_warp_smoke.win32_backend_active status is '$($smoke[0].status)', expected 'pass'." -ForegroundColor Red
    exit 1
}
$skipped = @($gpuCases | Where-Object { $_.status -eq 'skip' })
if ($skipped.Count -eq $gpuCases.Count) {
    Write-Host "ERROR: every GPU case skipped; the WARP smoke did not run." -ForegroundColor Red
    exit 1
}

Write-Host ("WARP smoke verified: runtime DLLs staged, {0} GPU case(s), backend assertion {1}." -f $gpuCases.Count, $smoke[0].status) -ForegroundColor Green
