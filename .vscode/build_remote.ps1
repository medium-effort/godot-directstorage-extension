# Don't use verbose unless an error happened and it requires inspecting
# every build process' output.

param(
    [ValidateSet('x86_64', 'arm64')][string]$Arch = "x86_64",
    [string]$Target = "template_debug",
    [switch]$IncludePdb,
    [switch]$IncludeTests,
    [switch]$Verbose,
    [switch]$ShowWarnings,
    [switch]$SkipVerify,
    [int]$MinFreeCommitMB = 2048,
    [int]$WarnFreeCommitMB = 4096,
    [string]$SyntaxBaseRef = "",
    [switch]$NoPrune,
    [switch]$SkipDocClasses,
    [switch]$Local,
    [switch]$Remote,
    [string]$EncryptionKey = "",
    [string]$EncryptionKeyFile = "",
    [switch]$ResetKeyHeader,
    [switch]$KeepRemoteKeyHeader,
    [switch]$KeepLocalKeyHeader,
    [switch]$RequireManifest,
    [switch]$DeployFromWorktree,
    [switch]$AuditOnly,
    [string[]]$AuditPath = @(),
    [switch]$Json,
    [switch]$SkipPostBuildSync,
    [ValidateSet('', 'none', 'speed', 'speed_trace', 'size', 'debug')][string]$Optimize = ""
)

$ScriptStopwatch = [System.Diagnostics.Stopwatch]::StartNew()

# SCons uses x86_64/arm64; the DirectStorage SDK directories use x64/arm64.
$DsSdkArch = if ($Arch -eq 'arm64') { 'arm64' } else { 'x64' }

# Opt-in compiler-warning summary. The enable expression lives here, in one place,
# because the shared display helper (Write-SconsWarningSummary) is called from both
# the local and the remote build legs and must gate identically for both.
$WarningSummaryEnabled = [bool]$ShowWarnings -and -not [bool]$Verbose

function Get-FormattedElapsed {
    param([System.Diagnostics.Stopwatch]$Stopwatch)
    if (-not $Stopwatch) { return "" }
    $elapsed = $Stopwatch.Elapsed
    if ($elapsed.TotalMinutes -ge 1) {
        $mins = [int][Math]::Floor($elapsed.TotalMinutes)
        return ("{0}m {1:D2}s ({2:F1}s total)" -f $mins, $elapsed.Seconds, $elapsed.TotalSeconds)
    }
    return ("{0:F1}s" -f $elapsed.TotalSeconds)
}

# Snapshot the genuine process environment BEFORE .env is merged into it (R9-02).
# The Godot export plugin reads the OS environment only, so a key declared in .env is not the
# R7-14 hazard and must not abort compiling builds.
$AmbientKeySnapshot = $env:DSPKG_ENCRYPTION_KEY
# Same snapshot for the key FILE variable, so the legacy-build warning below can say whether
# the key came from the shell/IDE environment or from .env. Without this the two are
# indistinguishable after the .env merge, and "I commented the line out" looks like a lie.
$AmbientKeyFileSnapshot = $env:DSPKG_ENCRYPTION_KEY_FILE

function Write-Status {
    param(
        [string]$Message = "",
        [ConsoleColor]$ForegroundColor = [ConsoleColor]::Gray,
        [ConsoleColor]$BackgroundColor
    )
    if ($Json) {
        [Console]::Error.WriteLine($Message)
    }
    else {
        if ($PSBoundParameters.ContainsKey('BackgroundColor')) {
            Write-Host $Message -ForegroundColor $ForegroundColor -BackgroundColor $BackgroundColor
        }
        else {
            Write-Host $Message -ForegroundColor $ForegroundColor
        }
    }
}

function Show-BuildFailure {
    param(
        [string]$Step,
        [string]$Message,
        [int]$Code = 1
    )
    $elapsedStr = Get-FormattedElapsed $ScriptStopwatch
    Write-Status ""
    Write-Status "================================================================================" -ForegroundColor Red
    Write-Status " [BUILD FAILED] $Step " -ForegroundColor White -BackgroundColor DarkRed
    Write-Status "================================================================================" -ForegroundColor Red
    Write-Status " Reason: $Message" -ForegroundColor Red
    if ($Code -ne 0) {
        Write-Status " Exit Code: $Code" -ForegroundColor Yellow
    }
    if ($elapsedStr) {
        Write-Status " Elapsed Time: $elapsedStr" -ForegroundColor DarkGray
    }
    Write-Status " Check the compiler/terminal output above for details." -ForegroundColor DarkGray
    Write-Status "================================================================================" -ForegroundColor Red
    Write-Status ""
    exit $Code
}

function Show-BuildSuccess {
    param(
        [string]$Message = "All steps completed successfully!"
    )
    $elapsedStr = Get-FormattedElapsed $ScriptStopwatch
    Write-Status ""
    Write-Status "================================================================================" -ForegroundColor Green
    Write-Status " [BUILD SUCCESS] $Message " -ForegroundColor White -BackgroundColor DarkGreen
    if ($elapsedStr) {
        Write-Status " Duration: $elapsedStr" -ForegroundColor Green
    }
    Write-Status "================================================================================" -ForegroundColor Green
    Write-Status ""
}

function Write-VerboseHost {
    param(
        [string]$Message,
        [ConsoleColor]$ForegroundColor = [ConsoleColor]::Gray
    )
    if ($Verbose) {
        Write-Status $Message -ForegroundColor $ForegroundColor
    }
}

# SCons output is captured to temp logs in BOTH modes (local and remote) and
# discarded on a green build, so a default run stays quiet: only the step header
# and a 1-minute heartbeat are printed. These two helpers are the shared display
# paths for what is left to say - the failure excerpt and the opt-in warning
# summary - so local and remote builds cannot drift apart in what they show.
function Write-SconsErrorOutput {
    param([string[]]$Lines)
    if (-not $Lines) { return }
    $errorLines = @($Lines | Where-Object { $_ -match "error[:\s]|fatal|failed|exception" })
    if ($errorLines) {
        Write-Status "--- SCons Compilation Errors ---" -ForegroundColor Red
        $errorLines | Select-Object -Last 30 | ForEach-Object { Write-Status $_ }
    }
    else {
        Write-Status "--- SCons Output (tail) ---" -ForegroundColor Red
        $Lines | Select-Object -Last 30 | ForEach-Object { Write-Status $_ }
    }
}

# Cross-platform system memory headroom preflight. The heavy commit consumers
# during a build are MSVC cl.exe processes; when the machine's commit charge is
# already near its limit, compilers fail with C1060/LNK1102 even when physical
# RAM still looks free. tools/system_commit_preflight.py handles Windows
# (GlobalMemoryStatusEx), Linux (/proc/meminfo), and macOS (warn-only
# available-memory proxy).
function Find-BuildPythonLauncher {
    foreach ($name in @('python', 'python3')) {
        $cmd = Get-Command -Name $name -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($cmd -and ($cmd.Source -notmatch 'WindowsApps')) {
            return [pscustomobject]@{ Exe = $cmd.Source; PrefixArgs = @() }
        }
    }
    $pyLauncher = Get-Command -Name 'py' -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($pyLauncher) {
        return [pscustomobject]@{ Exe = $pyLauncher.Source; PrefixArgs = @('-3') }
    }
    return $null
}

function Get-TopMemoryProcessLines {
    param([int]$Count = 6)
    $lines = @()
    try {
        $isWindowsHost = [System.Environment]::OSVersion.Platform -eq [System.PlatformID]::Win32NT
        $property = if ($isWindowsHost) { 'PrivateMemorySize64' } else { 'WorkingSet64' }
        $processes = @(Get-Process -ErrorAction SilentlyContinue |
            Where-Object {
                $_.Id -ne $PID -and
                $null -ne $_.PSObject.Properties[$property] -and
                $_.$property -gt 0
            } |
            Sort-Object -Property $property -Descending |
            Select-Object -First $Count)
        foreach ($proc in $processes) {
            $memoryMb = [math]::Round(([double]$proc.$property) / 1MB)
            $lines += ("{0} ({1}) {2:F0} MiB" -f $proc.ProcessName, $proc.Id, $memoryMb)
        }
    }
    catch {
        $null = $_
    }
    return $lines
}

function Invoke-SystemCommitPreflight {
    param(
        [Parameter(Mandatory = $true)][string]$ScriptPath,
        [int]$MinFreeMB = 2048,
        [int]$WarnFreeMB = 4096
    )
    if (-not (Test-Path -LiteralPath $ScriptPath -PathType Leaf)) { return $null }
    $launcher = Find-BuildPythonLauncher
    if (-not $launcher) { return $null }
    $argsList = @()
    if ($launcher.PrefixArgs) { $argsList += $launcher.PrefixArgs }
    $argsList += @($ScriptPath, '--min-free-mb', [string]$MinFreeMB, '--warn-free-mb', [string]$WarnFreeMB)
    $output = @(& $launcher.Exe @argsList 2>&1)
    $exitCode = $LASTEXITCODE
    $jsonCandidates = @($output | ForEach-Object { $_.ToString().Trim() } | Where-Object { $_.StartsWith('{') })
    if ($jsonCandidates.Count -eq 0) { return $null }
    try {
        $report = $jsonCandidates[-1] | ConvertFrom-Json -ErrorAction Stop
    }
    catch {
        return $null
    }
    return [pscustomobject]@{ Report = $report; ExitCode = $exitCode }
}

function Write-SystemCommitReport {
    param(
        [Parameter(Mandatory = $true)]$Report,
        [string]$Label = "[memory]"
    )
    if ($Report.bypassed -or $Report.skipped) {
        Write-Status ("{0} {1}" -f $Label, $Report.message) -ForegroundColor DarkGray
        return
    }
    $ok = [bool]$Report.ok
    $warn = [bool]$Report.warn
    $color = if (-not $ok) { [ConsoleColor]::Red } elseif ($warn) { [ConsoleColor]::Yellow } else { [ConsoleColor]::Green }
    $tag = if (-not $ok) { "FAIL" } elseif ($warn) { "WARN" } else { "OK" }
    $metricLabel = if ([string]$Report.metric -eq "commit") { "commit" } else { "available memory proxy" }
    $freeMb = if ($null -eq $Report.free_mb) { 0 } else { [double]$Report.free_mb }
    $totalMb = if ($null -eq $Report.total_mb) { 0 } else { [double]$Report.total_mb }
    $physFreeMb = if ($null -eq $Report.physical_free_mb) { 0 } else { [double]$Report.physical_free_mb }
    $physTotalMb = if ($null -eq $Report.physical_total_mb) { 0 } else { [double]$Report.physical_total_mb }
    $usedPct = if ($null -eq $Report.used_pct) { 0.0 } else { [double]$Report.used_pct }
    $summary = "{0} [{1}] System {2} on {3}: {4:F0} MiB free of {5:F0} MiB ({6:F1}% used); physical {7:F0}/{8:F0} MiB free" -f $Label, $tag, $metricLabel, $Report.platform, $freeMb, $totalMb, $usedPct, $physFreeMb, $physTotalMb
    Write-Status $summary -ForegroundColor $color
    if ($warn -or -not $ok) {
        if ($Report.message) {
            Write-Status ("       " + [string]$Report.message) -ForegroundColor $color
        }
        $processLines = @(Get-TopMemoryProcessLines -Count 6)
        if ($processLines.Count -gt 0) {
            Write-Status "       Top memory processes:" -ForegroundColor DarkGray
            foreach ($processLine in $processLines) {
                Write-Status ("       " + $processLine) -ForegroundColor DarkGray
            }
        }
    }
}

function Test-MemoryExhaustionSignatures {
    param([string[]]$Lines)
    if (-not $Lines) { return $false }
    $pattern = 'error C1060|LNK1102|out of heap space|virtual memory exhausted|memory exhausted|out of memory|cc1plus: fatal error: Killed'
    return @($Lines | Where-Object { $_ -match $pattern }).Count -gt 0
}

function Show-MemoryFailureAttribution {
    param([string[]]$Lines)
    if (-not (Test-MemoryExhaustionSignatures -Lines $Lines)) { return $false }
    Write-Status "[memory] Compiler output indicates insufficient system memory/commit headroom. Snapshot after failure:" -ForegroundColor Red
    $scriptPath = Join-Path (Join-Path $WorkspaceRoot "tools") "system_commit_preflight.py"
    $result = Invoke-SystemCommitPreflight -ScriptPath $scriptPath -MinFreeMB 1 -WarnFreeMB $WarnFreeCommitMB
    if ($result) {
        Write-SystemCommitReport -Report $result.Report -Label "[memory]"
    }
    else {
        Write-Status "[memory] Could not collect a post-failure memory snapshot." -ForegroundColor Yellow
    }
    return $true
}

# Compiler-warning summary, OPT-IN via -ShowWarnings. SCons output lives only in
# the two temp logs and is discarded on a successful build, so a green run hides
# every warning unless the caller re-runs with -Verbose. This switch exists for
# that case; the default stays byte-silent so existing logs and monitors see
# exactly what they saw before. Third-party godot-cpp headers are reported as a
# count only (they are not ours to fix); project-sourced warnings are listed.
# ADVISORY ONLY: this never changes the exit code and never fails the build.
function Write-SconsWarningSummary {
    param(
        [string[]]$Lines,
        [string[]]$PathPrefixes = @()
    )
    if (-not ($WarningSummaryEnabled -and $Lines)) { return }
    $rawWarnings = @($Lines | Where-Object { $_ -match 'warning [A-Z]+[0-9]+' })
    if ($rawWarnings.Count -eq 0) { return }
    $thirdPartyWarnings = @($rawWarnings | Where-Object { $_ -match 'godot-cpp[\\/]include[\\/]' })
    $projectWarnings = @($rawWarnings | Where-Object { $_ -notmatch 'godot-cpp[\\/]include[\\/]' })
    Write-Status ("    Compiler warnings: {0} total (project {1}, godot-cpp headers {2}) - advisory only, build continues." -f $rawWarnings.Count, $projectWarnings.Count, $thirdPartyWarnings.Count) -ForegroundColor Yellow
    # Collapse repeats first: one header warning is re-emitted per translation
    # unit that instantiates the template, so raw counts overstate the issue.
    $uniqueProjectWarnings = @($projectWarnings | Select-Object -Unique)
    $shownWarnings = @($uniqueProjectWarnings | Select-Object -First 5)
    foreach ($warningLine in $shownWarnings) {
        $displayLine = [string]$warningLine
        foreach ($prefix in $PathPrefixes) {
            if ($prefix) { $displayLine = $displayLine -replace ([regex]::Escape($prefix) + '\\'), '' }
        }
        Write-Status "      $($displayLine.Trim())" -ForegroundColor DarkYellow
    }
    if ($uniqueProjectWarnings.Count -gt $shownWarnings.Count) {
        Write-Status ("      ... and {0} more unique project warning(s); re-run with -Verbose for the full log." -f ($uniqueProjectWarnings.Count - $shownWarnings.Count)) -ForegroundColor DarkYellow
    }
    if ($thirdPartyWarnings.Count -gt 0) {
        Write-Status "      (godot-cpp header warnings are third-party and listed only under -Verbose.)" -ForegroundColor DarkGray
    }
}

# --- Deployed-binary audit (read-only) --------------------------------------
# Compares the files actually present in a deployed addon directory against the
# paths declared by that directory's .gdextension (the only files Godot loads).
# It never deletes, moves, or repairs anything: binaries left behind by an older
# naming scheme, hand copies, or stray experiments are reported so a human or an
# agent can decide what to remove.
#
# One condition is not advisory: every binary a distribution ships (editor,
# template_debug, template_release) must be stamped dspkg-key-id=none. A keyed
# binary carries a baked secret, which makes it a source build, and a source
# build is not distributed. The audit has no archive to inspect - this script
# never exports a project - so it makes no claim about how an archive's key
# reaches the game; the boot sentinel and the pack scan own that pairing.
function Get-DeployBinAudit {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [string]$AddonDir,
        [switch]$RequireManifest,
        # A run with explicit key input (-EncryptionKeyFile/-EncryptionKey) is a
        # source build, so a baked key is expected instead of a defect.
        [switch]$AllowBakedKey
    )

    if (-not (Test-Path -LiteralPath $AddonDir -PathType Container)) {
        $skipStatus = if ($RequireManifest) { 'error' } else { 'skipped' }
        return [pscustomobject]@{ addon_dir = $AddonDir; status = $skipStatus; reason = 'addon directory not found'; expected = @(); missing = @(); undeclared = @(); ignored_foreign = 0; binaries = @(); policy_violations = @() }
    }

    $manifestFiles = @(Get-ChildItem -LiteralPath $AddonDir -Filter '*.gdextension' -File -ErrorAction SilentlyContinue)
    if ($manifestFiles.Count -eq 0) {
        $skipStatus = if ($RequireManifest) { 'error' } else { 'skipped' }
        return [pscustomobject]@{ addon_dir = $AddonDir; status = $skipStatus; reason = 'no .gdextension manifest found'; expected = @(); missing = @(); undeclared = @(); ignored_foreign = 0; binaries = @(); policy_violations = @() }
    }

    # Only [libraries] and [dependencies] declare files that must exist on disk.
    # Everything else in the file (comments, entry_symbol, ...) is ignored.
    # Each declaration key starts with a platform tag (windows./linux./macos.),
    # which lets us ignore foreign-platform entries that cannot exist here.
    $expectedEntries = @()
    foreach ($manifest in $manifestFiles) {
        $section = ''
        foreach ($rawLine in @(Get-Content -LiteralPath $manifest.FullName -ErrorAction SilentlyContinue)) {
            $line = $rawLine.Trim()
            if ($line -match '^\[(?<name>.+)\]$') {
                $section = $matches['name'].ToLowerInvariant()
                continue
            }
            if ($line.StartsWith(';') -or $line.StartsWith('#')) { continue }
            if ($section -ne 'libraries' -and $section -ne 'dependencies') { continue }

            $declared = $line
            $platform = ''
            if ($line -match '^(?<key>[A-Za-z0-9_.]+)\s*=\s*(?<rest>.*)$') {
                $platform = ($matches['key'] -split '\.')[0].ToLowerInvariant()
                $declared = $matches['rest']
            }

            $pattern = '"(?<path>[^"]*\.(?:dll|so|dylib))"'
            foreach ($match in [regex]::Matches($declared, $pattern, [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)) {
                $rel = $match.Groups['path'].Value.Trim()
                $rel = $rel.Replace('/', '\')
                if ($rel.StartsWith('.\')) { $rel = $rel.Substring(2) }
                if (-not $rel) { continue }
                if (@($expectedEntries | Where-Object { $_.rel -eq $rel }).Count -gt 0) { continue }
                $expectedEntries += [pscustomobject]@{ rel = $rel; platform = $platform; section = $section }
            }
        }
    }

    if ($expectedEntries.Count -eq 0) {
        $skipStatus = if ($RequireManifest) { 'error' } else { 'skipped' }
        return [pscustomobject]@{ addon_dir = $AddonDir; status = $skipStatus; reason = 'manifest declares no shared libraries'; expected = @(); missing = @(); undeclared = @(); ignored_foreign = 0; binaries = @() }
    }

    $expectedRel = @($expectedEntries | ForEach-Object { $_.rel })

    # Foreign-platform libraries are declared but intentionally absent on this OS.
    $currentPlatform = 'windows'
    if ($PSVersionTable.PSVersion.Major -ge 6) {
        if ($IsLinux) { $currentPlatform = 'linux' }
        elseif ($IsMacOS) { $currentPlatform = 'macos' }
    }

    $expectedFull = @()
    foreach ($rel in $expectedRel) {
        $expectedFull += [System.IO.Path]::GetFullPath((Join-Path $AddonDir $rel))
    }

    # Audit only the directories that actually hold declared files, so unrelated
    # subfolders (icons/, doc_classes/, scripts/, ...) are never reported.
    $auditDirs = @()
    foreach ($full in $expectedFull) {
        $parent = [System.IO.Path]::GetDirectoryName($full)
        if ($parent -and ($auditDirs -notcontains $parent) -and (Test-Path -LiteralPath $parent -PathType Container)) {
            $auditDirs += $parent
        }
    }
    if ($auditDirs.Count -eq 0) {
        $fallbackDir = Join-Path $AddonDir 'bin'
        if (Test-Path -LiteralPath $fallbackDir -PathType Container) {
            $auditDirs += [System.IO.Path]::GetFullPath($fallbackDir)
        }
    }

    # Files that legitimately live beside the binaries without being declared.
    $allowNames = @('build_manifest.json', '.gitkeep', '.gdignore', 'desktop.ini', 'Thumbs.db')

    $missing = @()
    $ignoredForeign = 0
    foreach ($entry in $expectedEntries) {
        if ($entry.platform -and $entry.platform -ne $currentPlatform) {
            $ignoredForeign += 1
            continue
        }
        $full = [System.IO.Path]::GetFullPath((Join-Path $AddonDir $entry.rel))
        if (-not (Test-Path -LiteralPath $full -PathType Leaf)) {
            $name = [System.IO.Path]::GetFileName($full)
            if ($missing -notcontains $name) { $missing += $name }
        }
    }

    $expectedSet = @{}
    foreach ($full in $expectedFull) { $expectedSet[$full.ToLowerInvariant()] = $true }

    $undeclared = @()
    foreach ($dir in $auditDirs) {
        foreach ($file in @(Get-ChildItem -LiteralPath $dir -File -ErrorAction SilentlyContinue)) {
            if ($expectedSet.ContainsKey($file.FullName.ToLowerInvariant())) { continue }
            if ($allowNames -contains $file.Name) { continue }
            # Symbol files accompany a DLL; .old files are transient swap artifacts.
            if ($file.Name.EndsWith('.pdb', [System.StringComparison]::OrdinalIgnoreCase)) { continue }
            if ($file.Name.EndsWith('.old', [System.StringComparison]::OrdinalIgnoreCase)) { continue }
            $undeclared += [pscustomobject]@{
                name          = $file.Name
                path          = $file.FullName
                size_bytes    = $file.Length
                last_modified = $file.LastWriteTime.ToString('yyyy-MM-dd HH:mm:ss')
            }
        }
    }

    $buildManifestJson = $null
    $manifestPath = Join-Path $AddonDir "bin\build_manifest.json"
    if (Test-Path -LiteralPath $manifestPath) {
        try {
            $buildManifestJson = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
        } catch {}
    }

    $binAudits = @()
    foreach ($entry in $expectedEntries) {
        if ($entry.platform -and $entry.platform -ne $currentPlatform) { continue }
        $full = [System.IO.Path]::GetFullPath((Join-Path $AddonDir $entry.rel))
        if (-not (Test-Path -LiteralPath $full -PathType Leaf)) { continue }

        $targetFileName = [System.IO.Path]::GetFileName($entry.rel)
        if ($entry.section -eq 'libraries') {
            $binaryTag = "<missing>"
            try {
                $rawAscii = [System.Text.Encoding]::ASCII.GetString([System.IO.File]::ReadAllBytes($full))
                if ($rawAscii -match 'dspkg-key-id=(?<id>[0-9a-fA-F]{16}|none)') {
                    $binaryTag = $matches['id'].ToLowerInvariant()
                }
            } catch {}

            $targetProp = if ($buildManifestJson -and $buildManifestJson.targets) { $buildManifestJson.targets.PSObject.Properties[$targetFileName] } else { $null }
            $manifestEnc = if ($targetProp) { $targetProp.Value.encryption } else { $null }
            # encryption.enabled is not a protection claim. A keyless DLL ships beside an
            # archive whose key arrives through the encrypted PCK, so 'enabled' can be true
            # while this binary holds no key at all. Only key_id names the key compiled in.
            $manifestKeyId = "none"
            if ($manifestEnc -and $manifestEnc.key_id) {
                $manifestKeyId = ([string]$manifestEnc.key_id).ToLowerInvariant()
            }

            $manifestKeySource = $null
            if ($manifestEnc -and $manifestEnc.PSObject.Properties['key_source'] -and $manifestEnc.key_source) {
                $manifestKeySource = ([string]$manifestEnc.key_source).ToLowerInvariant()
            }
            elseif ($targetProp -and $targetProp.Value.PSObject.Properties['key_source'] -and $targetProp.Value.key_source) {
                $manifestKeySource = ([string]$targetProp.Value.key_source).ToLowerInvariant()
            }
            $keySourceText = 'undeclared'
            if ($manifestKeySource) { $keySourceText = $manifestKeySource }

            $isKeyed = ($binaryTag -match '^[0-9a-fA-F]{16}$')
            $isKeyless = ($binaryTag -eq 'none')
            $isMatch = ($binaryTag -eq $manifestKeyId)

            # The distribution rule: a distributed binary must be stamped dspkg-key-id=none.
            # Anything else is either a baked key or an unreadable tag, and neither can be
            # shipped. A run with explicit key input is a source build and is exempt.
            $policyReason = ""
            if (-not $AllowBakedKey) {
                if ($isKeyed) {
                    $policyReason = "binary carries a baked key ($binaryTag); distributed binaries must be keyless - rebuild without -EncryptionKeyFile/-EncryptionKey, or use a source build for a baked key"
                }
                elseif (-not $isKeyless) {
                    $policyReason = "no dspkg-key-id tag found; a distributed binary must be stamped dspkg-key-id=none"
                }
            }
            if (-not $policyReason -and $manifestKeySource) {
                if ($manifestKeySource -eq 'none' -and $isKeyed) {
                    $policyReason = "manifest records key_source 'none' but the binary carries a baked key ($binaryTag)"
                }
                elseif ($manifestKeySource -eq 'baked' -and -not $AllowBakedKey) {
                    $policyReason = "manifest records key_source 'baked'; a distributed target must record key_source 'none' and ship a keyless binary"
                }
                elseif ($manifestKeySource -notin @('none', 'baked')) {
                    $policyReason = "manifest records unrecognised key_source '$manifestKeySource'; a distributed target must record 'none'"
                }
            }

            $binAudits += [pscustomobject]@{
                target              = $targetFileName
                path                = $full
                section             = 'libraries'
                tag                 = $binaryTag
                manifest_key_id     = $manifestKeyId
                manifest_key_source = $keySourceText
                isMatch             = $isMatch
                policy_reason       = $policyReason
                verified            = $true
            }
        }
        else {
            $binAudits += [pscustomobject]@{
                target              = $targetFileName
                path                = $full
                section             = 'dependencies'
                tag                 = "not_applicable"
                manifest_key_id     = "not_applicable"
                manifest_key_source = "not_applicable"
                isMatch             = $true
                policy_reason       = ""
                verified            = $true
            }
        }
    }

    $audit = [pscustomobject]@{
        addon_dir         = $AddonDir
        status            = 'clean'
        reason            = ''
        expected          = $expectedRel
        missing           = $missing
        undeclared        = $undeclared
        ignored_foreign   = $ignoredForeign
        binaries          = $binAudits
        policy_violations = @($binAudits | Where-Object { $_.policy_reason })
    }

    if (-not $RequireManifest -and @($binAudits | Where-Object { $_.tag -match '^[0-9a-fA-F]{16}$' }).Count -gt 0) {
        # A keyed binary implies a manifest is expected (R8-13)
        $RequireManifest = $true
    }

    $manifestMissing = ($null -eq $buildManifestJson)
    $mismatchCount = @($binAudits | Where-Object { $_.isMatch -eq $false }).Count
    if ($audit.policy_violations.Count -gt 0) {
        # Not advisory: a distributed binary must be keyless, so this fails the
        # build (or the -AuditOnly exit code) before anything else is reported.
        $audit.status = 'violation'
        $audit.reason = 'a distributed binary must be stamped dspkg-key-id=none'
    }
    elseif ($manifestMissing -and $RequireManifest) {
        $audit.status = 'error'
        $audit.reason = 'build_manifest.json missing from addon bin directory (required for keyed/release build)'
    }
    elseif ($manifestMissing) {
        $audit.status = 'skipped'
        $audit.reason = 'build_manifest.json not present in addon bin directory'
    }
    elseif ($missing.Count -gt 0) {
        $audit.status = 'error'
    }
    elseif ($mismatchCount -gt 0) {
        $audit.status = 'mismatch'
    }
    elseif ($undeclared.Count -gt 0) {
        $audit.status = 'findings'
    }
    else {
        $audit.status = 'clean'
    }

    return $audit
}

function Write-DeployBinAudit {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [pscustomobject]$Audit
    )

    if ($Audit.status -eq 'skipped') {
        # Visible by default: a target that resolves to nothing (wrong subpath,
        # missing directory) must not look like a clean result.
        Write-Host ("[audit] Skipped {0} ({1})" -f $Audit.addon_dir, $Audit.reason) -ForegroundColor DarkGray
        return
    }

    if ($Audit.status -eq 'error') {
        Write-Host ("[audit] {0}: WARNING" -f $Audit.addon_dir) -ForegroundColor Yellow
        if ($Audit.reason) {
            Write-Host ("  {0}" -f $Audit.reason) -ForegroundColor Red
        }
        if ($Audit.missing.Count -gt 0) {
            Write-Host ("  MISSING ({0}) - declared in .gdextension but absent:" -f $Audit.missing.Count) -ForegroundColor Yellow
            foreach ($name in $Audit.missing) {
                Write-Host ("    {0}" -f $name) -ForegroundColor Yellow
            }
        }
        return
    }

    if ($Audit.status -eq 'violation') {
        Write-Host ("[audit] {0}: KEY POLICY VIOLATION - distributed binaries must be keyless" -f $Audit.addon_dir) -ForegroundColor Red
        foreach ($bin in @($Audit.policy_violations)) {
            Write-Host ("  {0}: {1}" -f $bin.target, $bin.policy_reason) -ForegroundColor Red
        }
        Write-Host "  Every editor, template_debug and template_release binary ships keyless." -ForegroundColor Yellow
        Write-Host "  A keyed binary is a source build and is not distributed; use a source build for a baked key." -ForegroundColor Yellow
        return
    }

    if ($Audit.status -eq 'mismatch') {
        Write-Host ("[audit] {0}: MISMATCH - encryption key-id tag does not match build manifest" -f $Audit.addon_dir) -ForegroundColor Red
        foreach ($bin in @($Audit.binaries | Where-Object { $_.isMatch -eq $false })) {
            Write-Host ("  {0}: binary tag '{1}' != manifest key '{2}'" -f $bin.target, $bin.tag, $bin.manifest_key_id) -ForegroundColor Red
        }
        return
    }

    $binSummaries = @($Audit.binaries | Where-Object { $_.tag -ne "not_applicable" } | ForEach-Object {
        $statusText = if ($_.tag -eq "none") { "keyless" } elseif ($_.tag -eq "<missing>") { "unversioned" } else { "keyed ($($_.tag))" }
        "{0}: {1}" -f $_.target, $statusText
    }) -join ", "

    if ($Audit.status -eq 'clean') {
        Write-Host ("[audit] {0}: OK - {1} declared file(s), nothing unexpected" -f $Audit.addon_dir, $Audit.expected.Count) -ForegroundColor Green
        if ($binSummaries) {
            Write-Host ("  [{0}]" -f $binSummaries) -ForegroundColor DarkGray
        }
        if ($Audit.ignored_foreign -gt 0) {
            Write-Host ("  ({0} foreign-platform library entry/entries ignored)" -f $Audit.ignored_foreign) -ForegroundColor DarkGray
        }
        return
    }

    Write-Host ("[audit] {0}" -f $Audit.addon_dir) -ForegroundColor Cyan
    if ($Audit.undeclared.Count -gt 0) {
        Write-Host ("  UNDECLARED ({0}) - on disk but not referenced by .gdextension:" -f $Audit.undeclared.Count) -ForegroundColor Yellow
        foreach ($item in $Audit.undeclared) {
            Write-Host ("    {0}  {1} bytes  {2}" -f $item.name, $item.size_bytes, $item.last_modified) -ForegroundColor Yellow
        }
        Write-Host "  Advisory only - nothing was deleted or moved." -ForegroundColor DarkGray
    }
    if ($binSummaries) {
        Write-Host ("  [{0}]" -f $binSummaries) -ForegroundColor DarkGray
    }
    if ($Audit.ignored_foreign -gt 0) {
        Write-Host ("  ({0} foreign-platform library entry/entries ignored)" -f $Audit.ignored_foreign) -ForegroundColor DarkGray
    }
}

# Deployment destinations are entirely environment-driven (see .env.example and
# SConstruct). Each variable names a different root shape, so the addon
# subdirectory differs per target:
#   SYNC_ADDON_DIR          -> the addon directory itself
#   SYNC_ADDON_COPYABLE_DIR -> <base>\directstorage_accelerator  (+ <base>\src)
#   SYNC_TEST_DIR           -> mirror of project/ -> <base>\addons\directstorage_accelerator
# Nothing here is hardcoded to a specific checkout.
function Get-ConfiguredAddonDir {
    [CmdletBinding()]
    param()

    $dirs = @()
    if (-not [string]::IsNullOrWhiteSpace($env:SYNC_ADDON_DIR)) {
        $dirs += $env:SYNC_ADDON_DIR
    }
    if (-not [string]::IsNullOrWhiteSpace($env:SYNC_ADDON_COPYABLE_DIR)) {
        $dirs += (Join-Path $env:SYNC_ADDON_COPYABLE_DIR 'directstorage_accelerator')
    }
    if (-not [string]::IsNullOrWhiteSpace($env:SYNC_TEST_DIR)) {
        $dirs += (Join-Path $env:SYNC_TEST_DIR 'addons\directstorage_accelerator')
    }
    return $dirs
}

function Invoke-DeployAudit {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [string[]]$AddonDirs,
        [switch]$Json,
        [switch]$RequireManifest,
        [switch]$AllowBakedKey
    )

    $results = @()
    $seen = @()
    foreach ($dir in $AddonDirs) {
        if ([string]::IsNullOrWhiteSpace($dir)) { continue }
        $resolved = $dir
        if (Test-Path -LiteralPath $dir) {
            $resolved = (Resolve-Path -LiteralPath $dir).Path
        }
        $dedupeKey = $resolved.ToLowerInvariant()
        if ($seen -contains $dedupeKey) { continue }
        $seen += $dedupeKey
        $results += Get-DeployBinAudit -AddonDir $resolved -RequireManifest:$RequireManifest -AllowBakedKey:$AllowBakedKey
    }

    $hasError = @($results | Where-Object { $_.status -in @('mismatch', 'error', 'violation') }).Count -gt 0
    $hasPolicyViolation = @($results | Where-Object { $_.status -eq 'violation' }).Count -gt 0

    if ($Json) {
        [Console]::Out.WriteLine((ConvertTo-Json -InputObject @($results) -Depth 5))
    }
    else {
        foreach ($audit in $results) {
            Write-DeployBinAudit -Audit $audit
        }
    }

    return [pscustomobject]@{ HasError = $hasError; HasPolicyViolation = $hasPolicyViolation }
}

# Load configuration from .env file
$EnvFileCandidates = @(
    (Join-Path $PSScriptRoot "..\.env"),
    (Join-Path $PWD ".env"),
    (Join-Path $PSScriptRoot "build_remote.env")
)

$EnvFilePath = $null
foreach ($path in $EnvFileCandidates) {
    if (Test-Path $path) {
        $EnvFilePath = (Resolve-Path $path).Path
        break
    }
}

if (-not $EnvFilePath) {
    Show-BuildFailure -Step "Configuration Error" -Message "Configuration file '.env' not found! Please copy '.env.example' to '.env' and configure REMOTE_HOST and REMOTE_DIR." -Code 1
}

# Variables this script consumes. Anything here that arrives pre-set in the environment is
# reported below when it disagrees with .env, or when .env does not declare it at all:
# ambient > .env remains the rule (R8-06), but a *silent* override is how a stale IDE/CI
# export turned every build into a keyed source build for days without anyone noticing.
$TrackedEnvKeys = @(
    "REMOTE_BUILD", "REMOTE_HOST", "REMOTE_HOST_FALLBACK", "REMOTE_DIR",
    "ENABLE_POST_BUILD_ADDON_SYNC", "SYNC_ADDON_DIR", "SYNC_TEST_DIR",
    "SYNC_ADDON_COPYABLE_DIR", "DSPKG_ENCRYPTION_KEY_FILE", "DSPKG_ENCRYPTION_KEY"
)

# Parse .env without touching the environment yet, so it can be compared with it.
$EnvFileValues = @{}
foreach ($rawLine in @(Get-Content -LiteralPath $EnvFilePath)) {
    $line = $rawLine.Trim()
    if ($line -and -not $line.StartsWith("#")) {
        $key, $value = $line -split '=', 2
        if ($key -and $value) {
            $EnvFileValues[$key.Trim()] = $value.Trim().Trim('"').Trim("'")
        }
    }
}
# Compare every key the file declares too, not just the ones this script reads directly.
foreach ($fileKey in @($EnvFileValues.Keys)) {
    if ($TrackedEnvKeys -notcontains $fileKey) { $TrackedEnvKeys += $fileKey }
}

# Snapshot the genuine process environment before the merge so an override can be detected.
$AmbientEnvSnapshot = @{}
foreach ($k in $TrackedEnvKeys) {
    $AmbientEnvSnapshot[$k] = [Environment]::GetEnvironmentVariable($k, "Process")
}

# Apply the file, preserving pre-existing process variables (ambient > .env, R8-06).
foreach ($k in @($EnvFileValues.Keys)) {
    if ([string]::IsNullOrEmpty([Environment]::GetEnvironmentVariable($k, "Process"))) {
        [Environment]::SetEnvironmentVariable($k, $EnvFileValues[$k], "Process")
    }
}

# Report each divergence once. Matching values stay silent, so a normal run prints nothing.
$EnvOverrideNotes = @()
if (-not $ResetKeyHeader) {
    foreach ($k in $TrackedEnvKeys) {
        $ambient = $AmbientEnvSnapshot[$k]
        $fromFile = $EnvFileValues[$k]
        if ($ambient -and $fromFile -and $ambient -ne $fromFile) {
            $EnvOverrideNotes += ("[Config] {0}: environment value '{1}' overrides .env value '{2}'" -f $k, $ambient, $fromFile)
        }
        elseif ($ambient -and -not $fromFile) {
            $EnvOverrideNotes += ("[Config] {0}: set in the environment ('{1}') but not declared in .env" -f $k, $ambient)
        }
    }
}
if ($EnvOverrideNotes.Count -gt 0) {
    foreach ($note in $EnvOverrideNotes) {
        Write-Status $note -ForegroundColor Yellow
    }
    if (@($EnvOverrideNotes | Where-Object { $_ -match "DSPKG_" }).Count -gt 0) {
        Write-Status "[Config] A DSPKG_* value from the environment changes what this build produces (baked archive key). Expected only if you set it deliberately for this run; otherwise something injected it - unset it, or pass -ResetKeyHeader, and rebuild." -ForegroundColor Yellow
    }
    else {
        Write-Status "[Config] The environment overrides .env for the value(s) above. Expected if you set them for this run; if not, an IDE, extension or CI job injected them." -ForegroundColor DarkYellow
    }
}

# Local-first pipeline mode: default to local SCons unless REMOTE_BUILD=1
# (or -Remote is passed). -Local always forces local mode.
$IsRemote = ($Remote) -or (-not $Local -and ($env:REMOTE_BUILD -in @("1", "true", "yes")))

$WorkspaceRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$IsMultiTarget = ($Target -in @("template_debug_and_release", "all"))
$TestsFlag = if ($IncludeTests) { " tests=true" } else { "" }
$DefaultAddonDir = Join-Path $WorkspaceRoot "project\addons\directstorage_accelerator"

function New-DspkgKeyHeader {
    [CmdletBinding(SupportsShouldProcess = $true)]
    param(
        [string]$KeyHex = "",
        [switch]$Reset
    )
    $outPath = [System.IO.Path]::GetFullPath((Join-Path $WorkspaceRoot "src\gen\dspkg_encryption_key.h"))
    $parentDir = Split-Path -Path $outPath -Parent
    if (-not (Test-Path -LiteralPath $parentDir -PathType Container)) {
        [System.IO.Directory]::CreateDirectory($parentDir) | Out-Null
    }

    if ($Reset -or -not $KeyHex) {
        $content = "// Auto-generated bootstrap fallback. Overwritten when key is provided.`n#pragma once`n`n#define DSPKG_ENCRYPTION_ENABLED 0`n#define DSPKG_KEY_ID_TAG `"dspkg-key-id=none`"`n"
    }
    else {
        $raw = [byte[]]::new(32)
        for ($i = 0; $i -lt 32; $i++) {
            $raw[$i] = [Convert]::ToByte($KeyHex.Substring($i * 2, 2), 16)
        }
        $sha = [System.Security.Cryptography.SHA256]::Create().ComputeHash($raw)
        $mask = $sha[0..31]
        $masked = for ($i = 0; $i -lt 32; $i++) { [byte]($raw[$i] -bxor $mask[$i]) }

        # Pass secret exclusively via stdin anonymous pipe; command-line string is static
        # Filter hex characters to tolerate PowerShell pipeline encoding and UTF-8 BOM (\ufeff)
        $pyCode = "import sys,hashlib; txt = ''.join([c for c in sys.stdin.read() if c in '0123456789abcdefABCDEF']); assert len(txt) == 64; print(hashlib.blake2b(bytes.fromhex(txt), digest_size=8).hexdigest().lower())"

        # Discover Python interpreter without cmd.exe or WindowsApps stub
        $pyExe = $null
        $pyArgs = @()
        $pyCandidate = Get-Command python -ErrorAction SilentlyContinue
        if ($pyCandidate -and $pyCandidate.Source -notmatch 'WindowsApps') {
            $pyExe = $pyCandidate.Source
            $pyArgs = @("-c", $pyCode)
        }
        else {
            $pyLauncher = Get-Command py -ErrorAction SilentlyContinue
            if ($pyLauncher) {
                $pyExe = $pyLauncher.Source
                $pyArgs = @("-3", "-c", $pyCode)
            }
        }
        if (-not $pyExe) {
            Show-BuildFailure -Step "Validation" -Message "Python 3 interpreter not found on PATH. Required for BLAKE2b key ID derivation." -Code 1
        }

        $keyId = ($KeyHex | & $pyExe @pyArgs 2>$null).Trim()
        if ($LASTEXITCODE -ne 0 -or $keyId -notmatch '^[0-9a-f]{16}$') {
            Show-BuildFailure -Step "KeyHeader" -Message "Failed to derive 16-hex key ID via Python stdin pipe." -Code 1
        }

        $maskStr = ($mask | ForEach-Object { "0x{0:x2}" -f $_ }) -join ", "
        $maskedStr = ($masked | ForEach-Object { "0x{0:x2}" -f $_ }) -join ", "

        $content = "// Auto-generated by build pipeline. DO NOT COMMIT OR EDIT MANUALLY.`n#pragma once`n`n#define DSPKG_ENCRYPTION_ENABLED 1`n#define DSPKG_KEY_ID_TAG `"dspkg-key-id=$keyId`"`n`nnamespace dspkg_key {`n    constexpr unsigned char MASK[32] = {`n        $maskStr`n    };`n`n    constexpr unsigned char MASKED_KEY[32] = {`n        $maskedStr`n    };`n`n    static_assert(sizeof(MASK) == 32 && sizeof(MASKED_KEY) == 32, `"Mask and key arrays must be exactly 32 bytes`");`n} // namespace dspkg_key`n"
    }

    # Churn Guard with normalized LF and case-sensitive ordinal match
    if (Test-Path -LiteralPath $outPath -PathType Leaf) {
        $existingContent = [System.IO.File]::ReadAllText($outPath).Replace("`r`n", "`n")
        if ($existingContent -ceq $content) {
            return
        }
    }

    if ($PSCmdlet.ShouldProcess($outPath, "Write DSPKG encryption key header")) {
        $tmpPath = "$outPath.tmp"
        try {
            [System.IO.File]::WriteAllText($tmpPath, $content, [System.Text.UTF8Encoding]::new($false))
            if (Test-Path -LiteralPath $outPath) {
                [System.IO.File]::Replace($tmpPath, $outPath, [NullString]::Value)
            }
            else {
                [System.IO.File]::Move($tmpPath, $outPath)
            }
        }
        finally {
            if (Test-Path -LiteralPath $tmpPath) {
                Remove-Item -LiteralPath $tmpPath -Force -ErrorAction SilentlyContinue
            }
        }
    }
}

if ($EncryptionKeyFile -and $EncryptionKey) {
    Show-BuildFailure -Step "Validation" -Message "Pass either -EncryptionKeyFile or -EncryptionKey, not both." -Code 1
}
if ($ResetKeyHeader -and ($EncryptionKeyFile -or $EncryptionKey)) {
    Show-BuildFailure -Step "Validation" -Message "-ResetKeyHeader cannot be combined with key input arguments." -Code 1
}

# Provenance gate: the vendored crypto must match its pinned upstream release.
# Runs in every mode, including -AuditOnly, because a drift is a property of the checkout rather
# than of the deployed files. There is deliberately no override switch: an intentional local
# patch has to update thirdparty/monocypher/VERSION.txt, which is how the change becomes visible in
# review. The checker's output is captured and re-emitted through Write-Status so that -Json mode
# keeps machine-readable stdout (Write-Status routes to stderr there).
$ProvenanceScript = Join-Path $WorkspaceRoot ".vscode\check_vendored_provenance.ps1"
if (-not (Test-Path -LiteralPath $ProvenanceScript -PathType Leaf)) {
    Show-BuildFailure -Step "Provenance" -Message ("Provenance checker missing: " + $ProvenanceScript + " - the vendored dependency pin would go unchecked.") -Code 1
}
$ProvenanceOutput = @(& $ProvenanceScript -Root $WorkspaceRoot 2>&1)
$ProvenanceExit = $LASTEXITCODE
$ProvenanceOk = ($ProvenanceExit -eq 0) -and (@($ProvenanceOutput | Where-Object { $_.ToString() -like '*match the pinned SHA-256*' }).Count -gt 0)
foreach ($ProvenanceLine in $ProvenanceOutput) {
    $ProvenanceText = $ProvenanceLine.ToString()
    $ProvenanceColor = "DarkGray"
    if ($ProvenanceText -match '^\[provenance\] ERROR:') {
        $ProvenanceColor = "Red"
    }
    elseif ($ProvenanceText -match '^\[provenance\]') {
        $ProvenanceColor = "Green"
    }
    if ($ProvenanceText.Trim()) {
        Write-Status ("  " + $ProvenanceText) -ForegroundColor $ProvenanceColor
    }
}
if (-not $ProvenanceOk) {
    Show-BuildFailure -Step "Provenance" -Message "Vendored dependency provenance check failed (thirdparty/monocypher). Update thirdparty/monocypher/VERSION.txt only after verifying the new bytes against the named upstream tag." -Code 1
}

# Audit-only mode: report deployment contents without compiling or syncing.
if ($AuditOnly) {
    # Ensure fresh checkout has Branch B header even if SCons has not run, or reset header if -ResetKeyHeader (R7-03, R8-10)
    $genHeaderPath = Join-Path $WorkspaceRoot "src\gen\dspkg_encryption_key.h"
    if ($ResetKeyHeader -or -not (Test-Path -LiteralPath $genHeaderPath)) {
        New-DspkgKeyHeader -Reset
    }

    # Audit must not depend on key material: key resolution runs only after this block (R10-09), so the
    # manifest requirement comes from the explicit switch plus per-directory keyed-tag inference (R8-13).
    # A keyed tag is reported as a policy violation without a key file: distributed binaries must be
    # keyless, and audit mode has no way to declare the deployment a source build.
    if ($EncryptionKeyFile -or $EncryptionKey) {
        Write-Status "[AuditOnly] Key arguments are ignored in audit mode; pass -RequireManifest to require build_manifest.json." -ForegroundColor Yellow
    }
    $AuditTargets = @()
    if ($AuditPath.Count -gt 0) {
        $AuditTargets = @($AuditPath)
    }
    else {
        $AuditTargets = @($DefaultAddonDir) + @(Get-ConfiguredAddonDir)
    }
    $auditExpectsManifest = [bool]$RequireManifest
    $auditResult = Invoke-DeployAudit -AddonDirs $AuditTargets -Json:$Json -RequireManifest:$auditExpectsManifest
    if ($auditResult.HasError) { exit 1 } else { exit 0 }
}

# --- Build concurrency guard -------------------------------------------------
# Two build runs against one checkout destroy each other's work: they share the
# SCons object tree and .sconsign on Device A, the single gdextest_scons.ok
# success marker on Device B (one run's marker can satisfy the other run's "did
# SCons succeed?" check), the generated src/gen/dspkg_encryption_key.h that every
# run rewrites and then resets, and verify_remote.ps1 -CleanOrphans, which
# taskkills every cl.exe/link.exe/scons.exe whose command line names the build
# directory - i.e. a second run kills the first one's compiler.
#
# The guard is a workspace-keyed named kernel mutex held for the whole run, so a
# second build (another agent, full_build.ps1, a hand-run script) fails in under
# a second instead of corrupting the first. The kernel releases it when the
# owning process terminates, so there is no lock file to go stale and none to
# clean up by hand. -AuditOnly returns above this block: it only reads deployed
# files and stays runnable while a build is in progress.
function Get-BuildGuardName {
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)][string]$Root)
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $digest = $sha.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($Root.TrimEnd('\', '/').ToLowerInvariant()))
    }
    finally {
        $sha.Dispose()
    }
    return "dsgd_build_" + ([System.BitConverter]::ToString($digest[0..7])).Replace('-', '')
}

# Returns Owned = $true (acquired), $false (held by another process), or $null
# (the guard object could not be created at all - the caller warns instead of
# bricking builds on a policy quirk).
function Enter-BuildGuard {
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)][string]$Name)
    # Global\ also covers a build started in another Windows session; the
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
            # The previous owner died mid-build; the kernel already released it.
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

# $BuildGuard (and the Mutex it references) must stay referenced for the rest of
# the run: dropping the last reference would let the GC release the mutex early.
$BuildGuardName = Get-BuildGuardName -Root $WorkspaceRoot
$BuildGuard = Enter-BuildGuard -Name $BuildGuardName
if ($BuildGuard.Owned -eq $false) {
    Show-BuildFailure -Step "Build Concurrency Guard" -Message ("Another build is already running for this workspace, so this run stopped before touching SCons, Device B, or the generated key header. Workspace: {0}. Guard: {1}. Concurrent runs would share the SCons object tree, the gdextest_scons.ok marker on Device B and src/gen/dspkg_encryption_key.h, and verify_remote.ps1 -CleanOrphans would kill this run's cl.exe/scons.exe. Retry once the other run finishes - the OS releases the lock when that process exits, so it can never go stale. Read-only audits (-AuditOnly) are not blocked." -f $WorkspaceRoot, $BuildGuard.FullName) -Code 2
}
elseif ($null -eq $BuildGuard.Owned) {
    Write-Status "[Guard] Warning: could not create build guard '$BuildGuardName'; continuing without concurrency protection." -ForegroundColor Yellow
}

# --- System memory/commit preflight ------------------------------------------
# Low system commit causes MSVC C1060/LNK1102 even with free physical RAM, and
# the runtime message names a standard library header instead of the cause.
# Check headroom before the hardening and release-syntax steps so a low-memory
# machine fails early with an actionable snapshot. The helper is cross-platform
# (Windows commit limit, Linux CommitLimit/Committed_AS, macOS warn-only
# available-memory proxy). -MinFreeCommitMB 0 bypasses the guard.
if (-not $AuditOnly) {
    if ($MinFreeCommitMB -le 0) {
        Write-Status "[memory] System commit preflight bypassed (-MinFreeCommitMB 0)." -ForegroundColor DarkGray
    }
    else {
        $CommitPreflightScript = Join-Path (Join-Path $WorkspaceRoot "tools") "system_commit_preflight.py"
        if (-not (Test-Path -LiteralPath $CommitPreflightScript -PathType Leaf)) {
            Show-BuildFailure -Step "System Memory Preflight" -Message ("System commit preflight helper missing: " + $CommitPreflightScript) -Code 1
        }
        $CommitPreflight = Invoke-SystemCommitPreflight -ScriptPath $CommitPreflightScript -MinFreeMB $MinFreeCommitMB -WarnFreeMB $WarnFreeCommitMB
        if ($null -eq $CommitPreflight) {
            Write-Status "[memory] Warning: system commit preflight could not run (Python 3 unavailable or helper returned no JSON); continuing without the guard." -ForegroundColor Yellow
        }
        else {
            Write-SystemCommitReport -Report $CommitPreflight.Report -Label "[memory]"
            if (-not $CommitPreflight.Report.ok) {
                Show-BuildFailure -Step "System Memory Preflight" -Message $CommitPreflight.Report.message -Code 1
            }
        }
    }
}

# --- SCons shared-cache footprint -------------------------------------------
# The shared object cache never evicts: SCons only ever adds entries, and a new
# worktree, a flag/target change or a different dev_build each appends a whole
# generation (~0.4 GiB measured for template_debug + tests). Left alone it grew
# to 5.5 GiB on a drive with 2.2 GiB free. Sweeping costs about half a second
# over a few thousand entries, so this runs BEFORE the compile rather than after:
# a warning after a four minute build is too late to prevent a full disk. Every
# local build runs TrimOrphans -QuietIfBusy because expired handover pins,
# superseded live keys, dead worktree ledgers and untracked orphans are the normal
# result of a worktree landing, and waiting for the soft limit leaves them sitting
# under it indefinitely. -CapAtLimit adds an LRU cap only when the cache is over
# the soft limit, evicting unused entries before live ones. Check then prints a
# warning if the cache is still over limit. Local mode only - a remote build fills
# Device B's cache, not this one - and never in -Json mode, where stdout must stay
# machine-readable. Advisory by design: exit codes are ignored so a full cache
# can never fail a build.
if (-not $AuditOnly -and -not $IsRemote -and -not $Json) {
    $CacheTool = Join-Path $WorkspaceRoot "tools\scons_cache.ps1"
    if (Test-Path -LiteralPath $CacheTool -PathType Leaf) {
        try {
            & powershell -NoProfile -ExecutionPolicy Bypass -File $CacheTool -Action TrimOrphans -QuietIfBusy -CapAtLimit
            & powershell -NoProfile -ExecutionPolicy Bypass -File $CacheTool -Action Check
        }
        catch {
            Write-Status ("[cache] Warning: could not maintain the SCons cache: " + $_.Exception.Message) -ForegroundColor Yellow
        }
    }
}

# Hardening gate: every translation unit - C as well as C++ - must be compiled with /guard:cf
# and /Qspectre. Its output is re-emitted through Write-Status so -Json stdout stays
# machine-readable. Placement matters and this block must stay BELOW Enter-BuildGuard: the gate
# runs SCons ('scons platform=windows compiledb') and rewrites compile_commands.json at the repo
# root, which is shared build state, so it has to serialize with any other build of this
# workspace - invoked above the guard, two runs deleted each other's database between the scons
# write and the read and failed a correct checkout with 'the compilation database is unavailable'.
# Sitting after the -AuditOnly early exit above also keeps audit mode read-only and runnable
# while a build is in progress, which is where .sconsign and the shared godot-cpp tree are held.
# There is deliberately no override switch; the flags live in one place in SConstruct.
#
# -KeepDb: the gate deletes the database BEFORE running SCons (a stale file must not answer for
# this run), so whatever it leaves behind is freshly generated and keeping it cannot mask a
# regression. Without it every build deletes the clangd index the developer generated with
# .vscode/generate_compile_commands.ps1 and leaves the IDE without one until they re-run it.
if (-not $AuditOnly) {
    $HardeningScript = Join-Path $WorkspaceRoot ".vscode\check_build_flags.ps1"
    if (-not (Test-Path -LiteralPath $HardeningScript -PathType Leaf)) {
        Show-BuildFailure -Step "Hardening" -Message ("Hardening-flag gate missing: " + $HardeningScript + " - C translation units could compile uninstrumented.") -Code 1
    }
    $HardeningOutput = @(& $HardeningScript -Root $WorkspaceRoot -Arch $Arch -KeepDb 2>&1)
    $HardeningExit = $LASTEXITCODE
    $HardeningOk = ($HardeningExit -eq 0) -and (@($HardeningOutput | Where-Object { $_.ToString() -like '*compile with /guard:cf and /Qspectre*' }).Count -gt 0)
    foreach ($HardeningLine in $HardeningOutput) {
        $HardeningText = $HardeningLine.ToString()
        $HardeningColor = "DarkGray"
        if ($HardeningText -match '^\[hardening\] ERROR:') {
            $HardeningColor = "Red"
        }
        elseif ($HardeningText -match '^\[hardening\]') {
            $HardeningColor = "Green"
        }
        if ($HardeningText.Trim()) {
            Write-Status ("  " + $HardeningText) -ForegroundColor $HardeningColor
        }
    }
    if ($HardeningExit -eq 2) {
        Show-BuildFailure -Step "Hardening" -Message "The hardening-flag gate could not run (see [hardening] ERROR above: the compilation database is unavailable, which is an environment failure, not a flag regression)." -Code 1
    }
    if (-not $HardeningOk) {
        Show-BuildFailure -Step "Hardening" -Message "At least one translation unit compiles without /guard:cf or /Qspectre, or carries a flag twice. Fix the Windows/MSVC flag block in SConstruct (CCFLAGS) - do not weaken this gate." -Code 1
    }
}

# Release-config compile preflight: catch identifiers declared only under
# DEBUG_ENABLED/DEV_ENABLED but used unconditionally. It runs in every verified
# build, including template_debug, and compiles just the changed translation
# units as template_release objects through SCons instead of a full release build.
# It must stay below Enter-BuildGuard because that SCons invocation shares the
# object tree with the main build, and inside -not $AuditOnly so read-only audits
# stay read-only. -SkipVerify keeps fast compile loops fast. -SyntaxBaseRef
# widens the changed-file window on a multi-commit worktree branch.
if (-not $AuditOnly -and -not $SkipVerify) {
    $SyntaxScript = Join-Path $WorkspaceRoot "tools\check_release_syntax.py"
    if (-not (Test-Path -LiteralPath $SyntaxScript -PathType Leaf)) {
        Show-BuildFailure -Step "Release Syntax" -Message ("Release-syntax gate missing: " + $SyntaxScript + " - release-only compile errors would go undetected.") -Code 1
    }
    $SyntaxArgs = @($SyntaxScript, "--root", $WorkspaceRoot, "--arch", $Arch)
    if ($SyntaxBaseRef) { $SyntaxArgs += @("--base-ref", $SyntaxBaseRef) }
    $SyntaxOutput = @(& python @SyntaxArgs 2>&1)
    $SyntaxExit = $LASTEXITCODE
    foreach ($SyntaxLine in $SyntaxOutput) {
        $SyntaxText = $SyntaxLine.ToString()
        $SyntaxColor = "DarkGray"
        if ($SyntaxText -match '^\[release-syntax\] (ERROR|FAIL|FAILED):|error C[0-9]+|error LNK[0-9]+') { $SyntaxColor = "Red" }
        if ($SyntaxText.Trim()) {
            Write-Status ("  " + $SyntaxText) -ForegroundColor $SyntaxColor
        }
    }
    if ($SyntaxExit -eq 2) {
        Show-BuildFailure -Step "Release Syntax" -Message "The release-syntax gate could not run; see the [release-syntax] ERROR above (for example a transient generated-header failure from the shared godot-cpp/gen cache). This is an environment failure, not a compile regression; retry after other builds settle." -Code 1
    }
    $SyntaxMemoryFailure = Test-MemoryExhaustionSignatures -Lines $SyntaxOutput
    if ($SyntaxMemoryFailure) {
        $null = Show-MemoryFailureAttribution -Lines $SyntaxOutput
    }
    if ($SyntaxExit -eq 1) {
        if ($SyntaxMemoryFailure) {
            Show-BuildFailure -Step "Release Syntax" -Message "Changed translation units failed under template_release because the compiler ran out of memory/commit headroom (see [memory] snapshot above). This is an environment failure, not a source regression. Free memory or increase system virtual memory/pagefile and retry." -Code 1
        }
        Show-BuildFailure -Step "Release Syntax" -Message "One or more changed translation units fail to compile under template_release. Aborting before sync." -Code 1
    }
}

# DirectStorage SDK gate: the import library is EULA-bound (the package's
# distributable_files.txt lists only dstorage.dll and dstoragecore.dll) and is no
# longer committed. SConstruct checks it too, but this runs before the remote tar
# so Device B is never handed a tree that cannot link. It deliberately never
# downloads and never accepts the license: the VS Code fetch task is the
# interactive path, CI passes -Decision Accept explicitly, and a build script that
# accepted a EULA on the user's behalf would be both surprising and unauditable.
# In a linked worktree git cannot supply the file either, and the repair is the copy
# bootstrap that the worktrunk pre-start hook runs - not another fetch, which would
# download the package per worktree and ask for the license a second time.
if (-not $AuditOnly) {
    $DirectStorageLib = Join-Path $WorkspaceRoot "thirdparty\directstorage\lib\$DsSdkArch\dstorage.lib"
    if (-not (Test-Path -LiteralPath $DirectStorageLib -PathType Leaf)) {
        $DirectStorageHint = "It is EULA-bound and is not committed to this repository. Fetch the pinned SDK first:`n  python tools/fetch_directstorage.py`n(or run the VS Code task 'Fetch DirectStorage Runtime'). This build script never downloads or accepts the license for you."
        # A linked worktree's .git is a file ("gitdir: <primary>/.git/worktrees/<name>"), and the SDK is
        # gitignored, so the checkout can never inherit it from git: name the copy bootstrap instead.
        $GitEntry = Join-Path $WorkspaceRoot ".git"
        if (Test-Path -LiteralPath $GitEntry -PathType Leaf) {
            $PrimaryWorktree = '<primary worktree>'
            try {
                $gitDirLine = [System.IO.File]::ReadAllLines($GitEntry, [System.Text.UTF8Encoding]::new($false))[0]
                if ($gitDirLine -match '(?i)^\s*gitdir:\s*(.+?)[\\/]\.git[\\/]worktrees[\\/]') {
                    $PrimaryWorktree = $Matches[1] -replace '/', '\'
                }
            }
            catch {
                Write-Status "[Warning] Could not read $GitEntry to resolve the primary worktree path." -ForegroundColor DarkYellow
            }
            $DirectStorageHint = ("This workspace is a linked worktree, so git cannot supply it. Seed it from the primary before building - do not fetch here, which would download the package again and ask for the license a second time:`n  powershell -NoProfile -ExecutionPolicy Bypass -File tools\wt_bootstrap_directstorage.ps1 '" + $PrimaryWorktree + "' '" + $WorkspaceRoot + "'`nThe worktrunk pre-start hooks run this when 'git wt switch --create' creates the tree; a plain 'git worktree add' (or a hook that did not run) skips it. The fetch belongs to the primary checkout only.")
        }
        Show-BuildFailure -Step "DirectStorage SDK" -Message ("DirectStorage import library is missing: " + $DirectStorageLib + ". " + $DirectStorageHint) -Code 1
    }
}

$ResolvedKeyFile = ""
$KeyFileRelWin = ""
$EffectiveKey = ""
# Human-readable provenance of the resolved key, filled in below and printed by the legacy warning.
$KeyInputSource = ""
if ($ResetKeyHeader) {
    # Strip ambient key variables from child build environments so child processes cannot re-key (R7-13)
    Remove-Item Env:DSPKG_ENCRYPTION_KEY -ErrorAction SilentlyContinue
    Remove-Item Env:DSPKG_ENCRYPTION_KEY_FILE -ErrorAction SilentlyContinue
}
else {
    $CandidateKeyFile = $EncryptionKeyFile
    $isCliKeyFile = [bool]$CandidateKeyFile
    if (-not $CandidateKeyFile -and $env:DSPKG_ENCRYPTION_KEY_FILE) {
        $CandidateKeyFile = $env:DSPKG_ENCRYPTION_KEY_FILE
        $isCliKeyFile = $false
    }
    if ($CandidateKeyFile) {
        $ResolvedKeyFile = if ([System.IO.Path]::IsPathRooted($CandidateKeyFile)) {
            $CandidateKeyFile
        } elseif ($isCliKeyFile) {
            # CLI argument resolves against caller's current working directory (R7-11)
            [System.IO.Path]::GetFullPath((Join-Path (Get-Location).Path $CandidateKeyFile))
        } else {
            # Ambient .env fallback resolves against repository root (R7-11)
            [System.IO.Path]::GetFullPath((Join-Path $WorkspaceRoot $CandidateKeyFile))
        }
        if (-not (Test-Path -LiteralPath $ResolvedKeyFile -PathType Leaf)) {
            Show-BuildFailure -Step "Validation" -Message "EncryptionKeyFile not found or is not a file: $ResolvedKeyFile" -Code 1
        }
        $fileItem = Get-Item -LiteralPath $ResolvedKeyFile
        if ($fileItem.Length -eq 0) {
            Show-BuildFailure -Step "Validation" -Message "EncryptionKeyFile is empty." -Code 1
        }
        # Strip whitespace and any leading/trailing UTF-8/UTF-16 BOM (R6-09)
        $rawFileContent = [System.IO.File]::ReadAllText($ResolvedKeyFile).Trim().Trim([char]0xFEFF)
        if ($rawFileContent -notmatch '^[0-9a-fA-F]{64}$') {
            Show-BuildFailure -Step "Validation" -Message "EncryptionKeyFile content must be a 64-character hexadecimal string." -Code 1
        }
        $EffectiveKey = $rawFileContent

        # Provenance for the legacy warning: three inputs can reach this point, and after the
        # .env merge the last two are identical in $env:DSPKG_ENCRYPTION_KEY_FILE. The
        # pre-merge snapshot is what tells "your shell/IDE exported it" apart from ".env".
        if ($isCliKeyFile) {
            $KeyInputSource = "-EncryptionKeyFile '$ResolvedKeyFile'"
        }
        elseif ($AmbientKeyFileSnapshot) {
            $KeyInputSource = "DSPKG_ENCRYPTION_KEY_FILE='$CandidateKeyFile' inherited from the process environment (it is exported in the shell or IDE that launched this build, not read from .env)"
        }
        else {
            $KeyInputSource = "DSPKG_ENCRYPTION_KEY_FILE='$CandidateKeyFile' declared in .env"
        }

        # Strip ambient key file variable when CLI key is provided to ensure SCons cannot invert precedence (R7-01)
        if ($isCliKeyFile) {
            Remove-Item Env:DSPKG_ENCRYPTION_KEY_FILE -ErrorAction SilentlyContinue
        }

        # For tar exclusion and remote cleanup
        $rootWithSep = $WorkspaceRoot.TrimEnd('\', '/') + '\'
        if ($ResolvedKeyFile.StartsWith($rootWithSep, [System.StringComparison]::OrdinalIgnoreCase)) {
            $KeyFileRelWin = $ResolvedKeyFile.Substring($rootWithSep.Length)
        }
    }
    elseif ($EncryptionKey) {
        Write-Status "[Security Warning] Passing -EncryptionKey exposes the raw key in process argument vectors, Event 4688, and shell history. Prefer using -EncryptionKeyFile." -ForegroundColor Yellow
        $trimmedKey = $EncryptionKey.Trim().Trim([char]0xFEFF)
        if ($trimmedKey -notmatch '^[0-9a-fA-F]{64}$') {
            Show-BuildFailure -Step "Validation" -Message "EncryptionKey must be a 64-character hexadecimal string." -Code 1
        }
        $EffectiveKey = $trimmedKey
        $KeyInputSource = "-EncryptionKey (raw hex on the command line)"
        Remove-Item Env:DSPKG_ENCRYPTION_KEY_FILE -ErrorAction SilentlyContinue
    }
}

if ($EffectiveKey) {
    # Deprecated shape. The supported model generates a random archive key per
    # export and delivers it inside the encrypted PCK, so nothing about the key
    # belongs in the binary. This warning reaches two audiences - a contributor
    # building the addon's release binaries and a user building the DLL for their
    # own game - so it states the consequence instead of assuming who ships what.
    # Warn once, before the compile, while the user can still abort;
    # DSPKG_BAKE_KEY_WARNED stops a local SCons run repeating it.
    $LegacyKeySource = if ($KeyInputSource) { $KeyInputSource } else { "unknown (no key input recorded)" }
    Write-Status ("[Legacy] DEPRECATED BUILD SHAPE: a fixed archive key is baked into the DLL. The supported path generates a random archive key per export and delivers it inside the encrypted PCK. Whatever you ship from this build carries the key, so rebuild without a key input before releasing. Key input: {0}." -f $LegacyKeySource) -ForegroundColor Yellow
    $env:DSPKG_BAKE_KEY_WARNED = "1"
}

# Guard against a stale exported DSPKG_ENCRYPTION_KEY: no component reads that variable any more, so a build
# that accepted it would misreport where its key came from (R7-14, R8-01, R8-02). Evaluated strictly AFTER
# $CandidateKeyFile / $EffectiveKey resolution (R8-01), strictly for compiling builds (R8-02), and strictly on
# the pre-.env snapshot (R9-02) so a key declared only in .env - which the Godot editor never reads - does not
# abort the build.
if (-not $AuditOnly -and $AmbientKeySnapshot -and -not $EffectiveKey -and -not $ResetKeyHeader) {
    Show-BuildFailure -Step "Validation" -Message "DSPKG_ENCRYPTION_KEY is exported in the process environment, but no component reads it any more: the export plugin generates a random archive key per export and delivers it inside the encrypted PCK. A legacy source build bakes a key only via -EncryptionKeyFile, -EncryptionKey, or DSPKG_ENCRYPTION_KEY_FILE. Unset DSPKG_ENCRYPTION_KEY (or move it to .env, where only build scripts read it), supply -EncryptionKeyFile, or pass -ResetKeyHeader." -Code 1
}

# A DSPKG_ENCRYPTION_KEY that came from .env (i.e. is not in the pre-.env snapshot) is invisible to the
# Godot editor and useless for the build, but would still be inherited by SCons and trip its own gate.
# Drop it from the child environment with a warning so both entry points agree (R9-02).
if ($env:DSPKG_ENCRYPTION_KEY -and -not $AmbientKeySnapshot) {
    Write-Status "[Config] Ignoring DSPKG_ENCRYPTION_KEY declared in .env: the Godot editor cannot read .env, and no component reads this variable any more. This build bakes no key; pass -EncryptionKeyFile for a legacy source build." -ForegroundColor Yellow
    Remove-Item Env:DSPKG_ENCRYPTION_KEY -ErrorAction SilentlyContinue
}

Push-Location $WorkspaceRoot
try {
    # 0b. Verify doc_classes XML against the C++/GDScript bindings (local, read-only).
    # The XML under project/addons/directstorage_accelerator/doc_classes is hand-written, so
    # nothing else in the pipeline notices when it drifts from the real bindings. Running this
    # before the sync costs ~1s locally and surfaces the drift next to the build that caused it.
    # ADVISORY ONLY: this check never fails a build. Each outcome below is a warning; doc drift
    # is reported here and fixed (or not) by a human, never by blocking a compile.
    if (-not $SkipDocClasses) {
        Write-Status "[0/6] Verifying doc_classes XML against code bindings..." -ForegroundColor Cyan
        $DocCheckScript = Join-Path $WorkspaceRoot "tools/check_doc_classes.py"
        $DocSkipReason = ""
        if (-not (Test-Path -LiteralPath $DocCheckScript -PathType Leaf)) {
            $DocSkipReason = "tools/check_doc_classes.py not found"
        }

        # Same interpreter discovery as New-DspkgKeyHeader: never use the WindowsApps stub.
        $DocPyExe = $null
        $DocPyPrefix = @()
        if (-not $DocSkipReason) {
            $DocPyCandidate = Get-Command python -ErrorAction SilentlyContinue
            if ($DocPyCandidate -and $DocPyCandidate.Source -notmatch 'WindowsApps') {
                $DocPyExe = $DocPyCandidate.Source
            }
            else {
                $DocPyLauncher = Get-Command py -ErrorAction SilentlyContinue
                if ($DocPyLauncher) {
                    $DocPyExe = $DocPyLauncher.Source
                    $DocPyPrefix = @("-3")
                }
            }
            if (-not $DocPyExe) {
                $DocSkipReason = "Python 3 not found on PATH"
            }
        }

        if ($DocSkipReason) {
            Write-Status "    Skipped: $DocSkipReason (advisory check, build continues)." -ForegroundColor Yellow
        }
        else {
            $DocCheckArgs = $DocPyPrefix + @($DocCheckScript, "--no-color", "--check-behavior", "--check")
            $DocCheckOutput = & $DocPyExe @DocCheckArgs 2>&1
            $DocCheckExit = $LASTEXITCODE
            $DocErrorCount = 0
            $DocWarnCount = 0
            foreach ($DocLine in $DocCheckOutput) {
                $DocText = $DocLine.ToString()
                $DocColor = "DarkGray"
                if ($DocText -match '^\[ERROR:') {
                    $DocErrorCount++
                    $DocColor = "Red"
                }
                elseif ($DocText -match '^\[WARN:') {
                    $DocWarnCount++
                    $DocColor = "Yellow"
                }
                if ($DocText.Trim()) {
                    Write-Status "    $DocText" -ForegroundColor $DocColor
                }
            }
            # Deliberately never calls Show-BuildFailure: doc drift must not stop a build.
            if ($DocErrorCount -gt 0) {
                Write-Status ("    doc_classes: {0} error(s), {1} warning(s) - ADVISORY ONLY, build continues. Consider fixing the XML before release." -f $DocErrorCount, $DocWarnCount) -ForegroundColor Yellow
            }
            elseif ($DocWarnCount -gt 0) {
                Write-Status ("    doc_classes: 0 errors, {0} warning(s) - advisory only, build continues." -f $DocWarnCount) -ForegroundColor Yellow
            }
            elseif ($DocCheckExit -ne 0) {
                Write-Status ("    doc_classes: check could not run (exit {0}) - advisory only, build continues." -f $DocCheckExit) -ForegroundColor Yellow
            }
            else {
                Write-Status "    doc_classes: OK" -ForegroundColor Green
            }
        }
    }
}
finally {
    Pop-Location
}

if (-not $IsRemote) {
    # --- Local Mode (Default): compile directly with SCons ---
    Write-Status "[Local] Building target=$Target locally with SCons..." -ForegroundColor Cyan
    if ($IncludeTests -and -not (Test-Path -LiteralPath (Join-Path $WorkspaceRoot "extern/gdextest/SConscript"))) {
        Write-Status "extern/gdextest submodule is missing; running 'git submodule update --init -- extern/gdextest'..." -ForegroundColor Yellow
        try {
            $subOut = & git submodule update --init -- extern/gdextest 2>&1
            if ($subOut -and $Verbose) {
                $subOut | ForEach-Object { Write-Status $_ }
            }
        }
        catch {
            $null = $_
        }
        if (-not (Test-Path -LiteralPath (Join-Path $WorkspaceRoot "extern/gdextest/SConscript"))) {
            Show-BuildFailure -Step "Configuration Error" -Message "extern/gdextest is missing and auto-init failed. Run 'git submodule update --init -- extern/gdextest' manually (requires git and network access)." -Code 1
        }
    }
    $LocalVerifier = Join-Path $PSScriptRoot "verify_remote.ps1"
    if (Test-Path -LiteralPath $LocalVerifier) {
        & powershell -NoProfile -ExecutionPolicy Bypass -File $LocalVerifier -RemoteDir $WorkspaceRoot -CleanOrphans -ResetMarker 2>&1 | ForEach-Object {
            $cText = $_.ToString()
            if ($cText.StartsWith("KILLED_ORPHAN:")) {
                Write-Status "    Terminated orphaned build process: $($cText.Substring(14))" -ForegroundColor Yellow
            }
        }
    }
    Push-Location $WorkspaceRoot
    try {
        # Header write is inside the protected region so every exit path (including Show-BuildFailure)
        # runs the finally reset below; see the remote-mode rule in R9-05 (R10-06).
        $genHeaderPath = Join-Path $WorkspaceRoot "src\gen\dspkg_encryption_key.h"
        if ($EffectiveKey) {
            New-DspkgKeyHeader -KeyHex $EffectiveKey
        }
        elseif ($ResetKeyHeader -or -not (Test-Path -LiteralPath $genHeaderPath)) {
            New-DspkgKeyHeader -Reset
        }

        $devOptVal = if ($Optimize) { $Optimize } else { "speed_trace" }
        $targetsToBuild = if ($IsMultiTarget) {
            @(
                @{ Name = "template_release"; DevBuild = "no"; Tests = $false; Optimize = $Optimize },
                @{ Name = "template_debug"; DevBuild = "yes"; Tests = [bool]$IncludeTests; Optimize = $devOptVal }
            )
        } else {
            $devBuildVal = if ($Target -eq "template_release") { "no" } else { "yes" }
            $optVal = if ($devBuildVal -eq "yes") { $devOptVal } else { $Optimize }
            @(
                @{ Name = $Target; DevBuild = $devBuildVal; Tests = [bool]$IncludeTests; Optimize = $optVal }
            )
        }

        $LocalExit = 0
        $LocalSconsLines = @()
        $sconsCommand = Get-Command -Name scons -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        if (-not $sconsCommand) {
            Show-BuildFailure -Step "Local SCons Compilation" -Message "scons was not found on PATH as an application. Install SCons or activate the environment that provides it." -Code 1
        }
        foreach ($tDef in $targetsToBuild) {
            $optLabel = if ($tDef.Optimize) { " optimize=$($tDef.Optimize)" } else { "" }
            Write-Status "[Local] Compiling target=$($tDef.Name) dev_build=$($tDef.DevBuild)$optLabel$(if ($tDef.Tests) { ' tests=true' })..." -ForegroundColor Cyan
            # NOTE: each SCons variable must be a separate process argument.
            $SconsArgs = @("platform=windows", "arch=$Arch", "target=$($tDef.Name)", "dev_build=$($tDef.DevBuild)")
            if ($tDef.Optimize) { $SconsArgs += "optimize=$($tDef.Optimize)" }
            if ($tDef.Tests) { $SconsArgs += "tests=true" }
            if ($EffectiveKey) { $SconsArgs += "KEEP_KEY_HEADER=1" }
            if ($ResetKeyHeader) { $SconsArgs += "DSPKG_KEY_HEADER_RESET=1" }
            $env:DSPKG_KEY_HEADER_ACTIVE = if ($EffectiveKey) { "1" } else { "0" }

            # Output is captured instead of streamed, mirroring the remote path:
            # a default run prints the header above plus a 1-minute heartbeat
            # (so a long build never looks hung), and the full log only on failure
            # or under -Verbose. Start-Process is used for the heartbeat; the
            # redirect files are the same shape the remote leg reads back.
            $sconsOutFile = Join-Path $env:TEMP ("scons_local_out_" + [System.Guid]::NewGuid().ToString() + ".log")
            $sconsErrFile = Join-Path $env:TEMP ("scons_local_err_" + [System.Guid]::NewGuid().ToString() + ".log")
            $sconsLines = @()
            $sconsProc = Start-Process -FilePath $sconsCommand.Source -ArgumentList $SconsArgs -NoNewWindow -PassThru -RedirectStandardOutput $sconsOutFile -RedirectStandardError $sconsErrFile
            $sconsWatch = [System.Diagnostics.Stopwatch]::StartNew()
            $lastHeartbeatMin = 0
            while (-not $sconsProc.WaitForExit(10000)) {
                $elapsedMin = [int][Math]::Floor($sconsWatch.Elapsed.TotalMinutes)
                if ($elapsedMin -gt $lastHeartbeatMin) {
                    $lastHeartbeatMin = $elapsedMin
                    Write-Status "    [Local] Still compiling target=$($tDef.Name)... ($lastHeartbeatMin min elapsed)" -ForegroundColor DarkCyan
                }
            }
            $sconsWatch.Stop()
            if (Test-Path -LiteralPath $sconsOutFile) {
                $sconsLines += @(Get-Content -LiteralPath $sconsOutFile)
                Remove-Item -LiteralPath $sconsOutFile -Force -ErrorAction SilentlyContinue
            }
            if (Test-Path -LiteralPath $sconsErrFile) {
                $sconsLines += @(Get-Content -LiteralPath $sconsErrFile)
                Remove-Item -LiteralPath $sconsErrFile -Force -ErrorAction SilentlyContinue
            }
            if ($Verbose -and $sconsLines) {
                $sconsLines | ForEach-Object { Write-Status $_ }
            }
            $LocalSconsLines += $sconsLines
            $reportedFailure = @($sconsLines | Where-Object { $_ -match "terminated because of errors|scons: \*\*\* \[|error C[0-9]+|error LNK[0-9]+" }).Count -gt 0
            # Start-Process leaves ExitCode unset for a .bat/.cmd SCons shim, so a
            # shim failure would otherwise read as success: fall back to the same
            # error scan the remote path uses.
            $LocalExit = if ($null -ne $sconsProc.ExitCode) { [int]$sconsProc.ExitCode } elseif ($reportedFailure) { 1 } else { 0 }
            if ($LocalExit -ne 0 -or $reportedFailure) {
                Write-SconsErrorOutput -Lines $sconsLines
                $null = Show-MemoryFailureAttribution -Lines $sconsLines
                if ($LocalExit -eq 0) { $LocalExit = 1 }
                break
            }
        }
    }
    finally {
        Pop-Location
        $env:DSPKG_KEY_HEADER_ACTIVE = "0"
        if ($EffectiveKey -and -not $KeepLocalKeyHeader) {
            New-DspkgKeyHeader -Reset
        }
    }
    if ($LocalExit -ne 0) {
        if (Test-MemoryExhaustionSignatures -Lines $LocalSconsLines) {
            Show-BuildFailure -Step "Local SCons Compilation" -Message "Local SCons build failed with compiler memory exhaustion (see [memory] diagnostic above). Free memory or increase system virtual memory/pagefile and retry." -Code $LocalExit
        }
        Show-BuildFailure -Step "Local SCons Compilation" -Message "Local SCons build failed with exit code $LocalExit." -Code $LocalExit
    }
    # A cache-restored test library keeps the mtime it had when it was first built
    # (SCons' CacheDir preserves it), so the runners' mtime freshness check reports
    # "Stale test library" after a revert or a rebase even though SCons has just
    # verified the artifact against the current sources. Stamp it with the build
    # that validated it. The check keeps working for its real purpose: sources
    # changed and nothing rebuilt them, so no run touches the DLL. Only reached on
    # success, because Show-BuildFailure exits above.
    if ($IncludeTests) {
        foreach ($testDll in @(Get-ChildItem -LiteralPath (Join-Path $WorkspaceRoot "bin") -Filter "libdsgd_tests*.dll" -File -ErrorAction SilentlyContinue)) {
            try {
                $testDll.LastWriteTime = Get-Date
            }
            catch {
                $null = $_
            }
        }
    }
    # Same opt-in summary the remote leg prints; it only reports for green builds
    # and never duplicates the -Verbose dump or the failure excerpt above.
    Write-SconsWarningSummary -Lines $LocalSconsLines -PathPrefixes @($WorkspaceRoot)
    $ArtifactLocalDir = "./project/addons/directstorage_accelerator/bin"
    $LocalManifest = Join-Path $WorkspaceRoot "project/addons/directstorage_accelerator/bin/build_manifest.json"
    if (-not (Test-Path -LiteralPath $LocalManifest)) {
        Write-Status "Warning: build_manifest.json not found at $LocalManifest; SCons may have skipped the manifest step." -ForegroundColor Yellow
    }
    Write-VerboseHost "Local artifacts in $ArtifactLocalDir." -ForegroundColor Green
}
else {
    # --- Remote Mode (REMOTE_BUILD=1): SSH/SCP offload below ---

$RemoteHost = $env:REMOTE_HOST
$RemoteHostFallback = $env:REMOTE_HOST_FALLBACK
$RemoteDir = $env:REMOTE_DIR

if (-not $RemoteHost -or -not $RemoteDir) {
    Show-BuildFailure -Step "Configuration Error" -Message "REMOTE_HOST or REMOTE_DIR is missing in $EnvFilePath" -Code 1
}

try {
    # Header write is inside the protected region so every exit path (including Show-BuildFailure)
    # runs the finally reset below (R8-10, R9-05).
    $genHeaderPath = Join-Path $WorkspaceRoot "src\gen\dspkg_encryption_key.h"
    if ($EffectiveKey) {
        New-DspkgKeyHeader -KeyHex $EffectiveKey
    }
    elseif ($ResetKeyHeader -or -not (Test-Path -LiteralPath $genHeaderPath)) {
        New-DspkgKeyHeader -Reset
    }

# Path separator variants: remote cmd.exe treats / as a switch prefix
# (so D:/ssh-tunnel/... parses /ssh-tunnel as a flag), while tar/scp
# expect forward slashes. Use the Win variant for cmd builtins
# (mkdir/cd/del/echo) and the Tar variant for tar -C / scp paths.
# NOTE: use .Replace() (literal); -replace is regex and a lone '\' throws
# "InvalidRegularExpression", leaving the variable empty and breaking tar -C.
$RemoteDirWin = $RemoteDir.Replace('/', '\')
$RemoteDirTar = $RemoteDir.Replace('\', '/')

$ArtifactRemoteDir = "$RemoteDirTar/project/addons/directstorage_accelerator/bin"
$ArtifactLocalDir = "./project/addons/directstorage_accelerator/bin"
$RemoteVerifyTar = "$RemoteDirTar/verify_remote.ps1"
$RemoteVerifyWin = "$RemoteDirWin\verify_remote.ps1"

# Unified DLL naming scheme: product stem for the extension binaries
# (dsgd_64.dll / dsgd_64.debug.dll, see ADDON_BINARY_STEM in SConstruct).
# All tar-exclude / SCP-pull / verify patterns below derive from this.
$AddonBinaryStem = "dsgd"
# gdextest test library name (see [gdextest.output] name in .gdextest.toml).
# Every tar-exclude / pull / verify test-library pattern below derives from this.
$TestLibraryName = "libdsgd_tests"

# Remote artifact hashes (verify_remote.ps1 -Artifacts), fetched at most once per
# run: the [5/6] pull needs them to decide whether a locked file is already in
# sync, and [5b/6] needs the same map, so caching removes a duplicate SSH
# handshake. A failed SSH yields no "ARTIFACT:" lines, which is exactly the
# empty-map condition [5b/6] already reports on.
$script:RemoteArtifactHashCache = $null
$script:RemoteArtifactRawOutput = @()

function Get-RemoteArtifactHashMap {
    if ($null -ne $script:RemoteArtifactHashCache) {
        return $script:RemoteArtifactHashCache
    }
    $artOut = & ssh -n -o BatchMode=yes -o ConnectTimeout=5 $ActiveHost powershell -NoProfile -ExecutionPolicy Bypass -File $RemoteVerifyWin -RemoteDir $RemoteDirWin -Artifacts 2>&1
    $script:RemoteArtifactRawOutput = @($artOut | ForEach-Object { $_.ToString() })
    $hashes = @{}
    foreach ($artText in $script:RemoteArtifactRawOutput) {
        if ($artText.StartsWith("ARTIFACT:")) {
            $artRest = $artText.Substring(9)
            $artSep = $artRest.IndexOf("|")
            if ($artSep -gt 0) {
                $hashes[$artRest.Substring(0, $artSep)] = $artRest.Substring($artSep + 1)
            }
        }
    }
    $script:RemoteArtifactHashCache = $hashes
    return $hashes
}

# Returns "<name> (PID <n>)" of the process mapping $Path, or $null when the file
# can be opened for exclusive write. Only called on a pull failure, so the cost of
# walking process modules (~ms per live process, wrapped against access denied)
# never lands on the success path.
function Get-FileLockingProcess {
    param([string]$Path)
    try {
        $stream = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::ReadWrite, [System.IO.FileShare]::None)
        $stream.Close()
        return $null
    }
    catch {
        $null = $_
    }
    $resolved = $Path
    try {
        $resolved = (Resolve-Path -LiteralPath $Path -ErrorAction Stop).Path
    }
    catch {
        $null = $_
    }
    foreach ($proc in @(Get-Process -ErrorAction SilentlyContinue)) {
        try {
            foreach ($module in $proc.Modules) {
                if ($module.FileName -and [string]::Equals($module.FileName, $resolved, [System.StringComparison]::OrdinalIgnoreCase)) {
                    return ("{0} (PID {1})" -f $proc.ProcessName, $proc.Id)
                }
            }
        }
        catch {
            $null = $_
        }
    }
    return "an unidentified process"
}

# Human-readable lock report for a failed pull, or "" when nothing is locked.
# Without this the failure reads as a Device B copy error: OpenSSH reports a
# local sharing violation as a truncated "open local ...: Broken pipe", because
# a running Godot maps dstorage.dll / dstoragecore.dll from the addon bin dir
# (those are plain LoadLibrary dependencies; only the GDExtension DLLs get the
# hot-reload "~" rename that frees the real filename).
function Get-LockedArtifactReport {
    param(
        [string]$Directory,
        [string]$Pattern
    )
    $lines = New-Object System.Collections.Generic.List[string]
    foreach ($file in @(Get-ChildItem -LiteralPath $Directory -Filter $Pattern -File -ErrorAction SilentlyContinue)) {
        $holder = Get-FileLockingProcess -Path $file.FullName
        if ($holder) {
            $lines.Add(("  {0} is locked by {1}" -f $file.Name, $holder))
        }
    }
    if ($lines.Count -eq 0) {
        return ""
    }
    return ("`n Locked local artifact(s) - scp cannot replace a mapped file:" + "`n" + ($lines -join "`n") + "`n  Close the holding process (normally the Godot editor, or a running game instance that initialized the DirectStorage backend) and rerun.")
}

function Invoke-ScpArtifactWithRetry {
    param(
        [string]$RemotePath,
        [string]$LocalDest,
        [int]$MaxRetries = 3,
        [string]$LocalPattern,
        [switch]$AcceptAlreadyInSync
    )
    for ($attempt = 1; $attempt -le $MaxRetries; $attempt++) {
        & scp -4 -C -o BatchMode=yes -o ConnectTimeout=5 "$ActiveHost`:$RemotePath" $LocalDest
        if ($LASTEXITCODE -eq 0) {
            return $true
        }
        if ($attempt -lt $MaxRetries) {
            Write-VerboseHost "Failed to pull $RemotePath (attempt $attempt of $MaxRetries), retrying in 2s..." -ForegroundColor Yellow
            Start-Sleep -Seconds 2
        }
    }

    if (-not $AcceptAlreadyInSync -or -not $LocalPattern) {
        return $false
    }

    # Opt-in only, and only for the vendored runtime DLLs: those are shipped FROM
    # Device A in step [3/6], so pulling them back is a content no-op and a lock
    # on them cannot lose build output. The pull counts as satisfied only when
    # EVERY artifact the glob covers already exists locally with Device B's exact
    # bytes - a missing file, a stale file, or an unreachable verifier still
    # fails. Build products never pass this switch: a locked dsgd_64.dll means
    # the DLL on disk is not the one just compiled.
    $remoteHashes = Get-RemoteArtifactHashMap
    $remoteNames = @($remoteHashes.Keys | Where-Object { $_ -like $LocalPattern })
    if ($remoteNames.Count -eq 0) {
        return $false
    }
    $lockedNames = New-Object System.Collections.Generic.List[string]
    foreach ($name in $remoteNames) {
        $localFile = Join-Path $LocalDest $name
        if (-not (Test-Path -LiteralPath $localFile)) {
            return $false
        }
        $localHash = (Get-FileHash -LiteralPath $localFile -Algorithm SHA256).Hash
        if ($localHash -ne $remoteHashes[$name]) {
            return $false
        }
        $holder = Get-FileLockingProcess -Path $localFile
        if ($holder) {
            $lockedNames.Add(("{0} held by {1}" -f $name, $holder))
        }
    }
    Write-Status ("  [warn] {0}: pull failed but the local copy is already byte-identical to Device B; not replacing it." -f $LocalPattern) -ForegroundColor Yellow
    if ($lockedNames.Count -gt 0) {
        Write-Status ("         " + ($lockedNames -join "; ")) -ForegroundColor DarkGray
    }
    return $true
}

# 0. Check local disk space on Device A
$LocalDriveLetter = (Split-Path -Qualifier (Resolve-Path ".").Path).TrimEnd(':')
if ($LocalDriveLetter) {
    $localDriveItem = Get-PSDrive $LocalDriveLetter -ErrorAction SilentlyContinue
    if ($localDriveItem -and ($localDriveItem.Free / 1MB) -lt 500) {
        $localFreeGb = [math]::Round($localDriveItem.Free / 1GB, 2)
        Show-BuildFailure -Step "Local Disk Space Check" -Message "Local drive ${LocalDriveLetter}: on Device A has only $localFreeGb GB free space (less than 500 MB). Please free up disk space." -Code 1
    }
}

# 1. Probe connectivity (Local Wi-Fi first, fallback to Tailscale)
Write-Status "[1/6] Checking connectivity to primary host ($RemoteHost)..." -ForegroundColor Cyan
$ActiveHost = $null

# The primary host is pinned to a DHCP address in ~/.ssh/config. If that pin
# goes stale the probe below fails, and without a diagnosis the build would
# silently drop to Tailscale for the rest of the run (slower, no warning).
# Before falling back, ask the LAN name where the box actually is: a DIFFERENT
# address that authenticates means the pin is stale, not that the host is down.
function Find-StaleHostPin {
    param([string]$HostEntry, [string]$PinnedAddress)

    $name = $HostEntry -replace '^[^@]+@', ''
    # A literal IP has no name to re-resolve - nothing to compare against.
    if ($name -match '^\d{1,3}(\.\d{1,3}){3}$') { return $null }

    # mDNS/LLMNR multicast loses queries on a busy Wi-Fi link: retry, and treat
    # "no answer" as unknown rather than as drift.
    $candidates = @()
    for ($i = 0; $i -lt 3 -and $candidates.Count -eq 0; $i++) {
        $candidates = @([System.Net.Dns]::GetHostAddresses($name) |
                Where-Object { $_.AddressFamily -eq 'InterNetwork' } |
                Select-Object -ExpandProperty IPAddressToString -Unique)
        if ($candidates.Count -eq 0) { Start-Sleep -Milliseconds 300 }
    }

    $pinUser = if ($HostEntry -match '^([^@]+)@') { $Matches[1] } else { $null }

    foreach ($candidate in $candidates) {
        if ($candidate -eq $PinnedAddress) { continue }

        # Cheap TCP check first so a dead address costs 1.5s, not an SSH handshake.
        $client = New-Object System.Net.Sockets.TcpClient
        $open = $false
        try {
            $async = $client.BeginConnect($candidate, 22, $null, $null)
            $open = $async.AsyncWaitHandle.WaitOne(1500) -and $client.Connected
        }
        catch { }
        finally { $client.Close() }
        if (-not $open) { continue }

        # Only trust it if we can actually authenticate: a new address with an
        # unknown host key fails here instead of poisoning the whole build.
        $target = if ($pinUser) { "$pinUser@$candidate" } else { $candidate }
        & ssh -4 -n -o BatchMode=yes -o ConnectTimeout=5 $target "exit 0" 2>$null
        if ($LASTEXITCODE -eq 0) { return $candidate }
    }
    return $null
}

# 10s, not 2s: this link's cold handshakes measure 0.7-2.3s, and a 2s cap made a
# healthy host look unreachable (silent Tailscale downgrade). Matches ~/.ssh/config.
& ssh -4 -n -o BatchMode=yes -o ConnectTimeout=10 $RemoteHost "exit 0" 2>$null
$primaryProbeExit = $LASTEXITCODE

if ($primaryProbeExit -eq 0) {
    $ActiveHost = $RemoteHost
    Write-VerboseHost "Connected via local network ($ActiveHost)." -ForegroundColor Green
}
elseif ($RemoteHostFallback) {
    $pinTarget = $RemoteHost -replace '^[^@]+@', ''
    $pinnedAddress = (& ssh -G $pinTarget 2>$null | Where-Object { $_ -match '^hostname ' }) -replace '^hostname ', ''
    # No pin to compare against (no ssh config / -G failed): nothing to diagnose.
    $movedAddress = if ($pinnedAddress) { Find-StaleHostPin -HostEntry $RemoteHost -PinnedAddress $pinnedAddress } else { $null }

    if ($movedAddress) {
        $pinUser = if ($RemoteHost -match '^([^@]+)@') { $Matches[1] } else { $null }
        $ActiveHost = if ($pinUser) { "$pinUser@$movedAddress" } else { $movedAddress }
        Write-Host "  [drift] '$pinTarget' now answers on $movedAddress, but the ssh config pin says $pinnedAddress." -ForegroundColor Yellow
        Write-Host "  [drift] The DHCP reservation may have been lost. Update HostName in ~/.ssh/config" -ForegroundColor Yellow
        Write-Host "  [drift] and re-check the router binding, then re-run. Using $movedAddress for this build." -ForegroundColor Yellow
        Write-VerboseHost "Connected via local network ($ActiveHost)." -ForegroundColor Green
    }
    else {
        Write-VerboseHost "Local host unreachable. Attempting Tailscale fallback ($RemoteHostFallback)..." -ForegroundColor Yellow
        & ssh -n -o BatchMode=yes -o ConnectTimeout=4 $RemoteHostFallback "exit 0" 2>$null
        if ($LASTEXITCODE -eq 0) {
            $ActiveHost = $RemoteHostFallback
            Write-VerboseHost "Connected via Tailscale ($ActiveHost)." -ForegroundColor Green
        }
        else {
            Show-BuildFailure -Step "Step [1/6] Connectivity" -Message "Neither primary host ($RemoteHost) nor fallback ($RemoteHostFallback) could be reached!" -Code 1
        }
    }
}
else {
    Show-BuildFailure -Step "Step [1/6] Connectivity" -Message "Cannot reach primary host ($RemoteHost) and no fallback is configured!" -Code 1
}

# 2. Ensure target directory exists on Device B
Write-Status "[2/6] Ensuring build directory exists on Device B..." -ForegroundColor Cyan
& ssh -4 -n -o BatchMode=yes -o ConnectTimeout=5 $ActiveHost "if not exist `"$RemoteDirWin`" mkdir `"$RemoteDirWin`""
if ($LASTEXITCODE -ne 0) {
    Show-BuildFailure -Step "Step [2/6] Directory Setup" -Message "Failed to ensure remote build directory exists on $ActiveHost." -Code $LASTEXITCODE
}

# Ensure helper script verify_remote.ps1 is always present on Device B early
$LocalVerifier = Join-Path $PSScriptRoot "verify_remote.ps1"
if (-not (Test-Path -LiteralPath $LocalVerifier)) {
    Show-BuildFailure -Step "Step [2/6] Directory Setup" -Message "Helper script verify_remote.ps1 not found locally at $LocalVerifier." -Code 1
}

$uploadSuccess = $false
$uploadErrDetail = ""
for ($uploadAttempt = 1; $uploadAttempt -le 3; $uploadAttempt++) {
    $uploadOut = & scp -4 -o BatchMode=yes -o ConnectTimeout=5 "$LocalVerifier" "$ActiveHost`:$RemoteVerifyTar" 2>&1
    if ($LASTEXITCODE -eq 0) {
        $uploadSuccess = $true
        break
    }
    $uploadErrDetail = ($uploadOut | Out-String).Trim()
    if ($uploadAttempt -lt 3) {
        Write-VerboseHost "Failed to upload helper script (attempt $uploadAttempt of 3), retrying in 2s..." -ForegroundColor Yellow
        Start-Sleep -Seconds 2
    }
}

if (-not $uploadSuccess) {
    $errMessage = "Failed to upload helper script to Device B ($ActiveHost)."
    if ($uploadErrDetail) {
        $errMessage += " SCP Error: $uploadErrDetail"
    }
    Show-BuildFailure -Step "Step [2/6] Directory Setup" -Message $errMessage -Code 1
}

# Check remote disk space on Device B before syncing sources
$RemoteDriveLetter = ($RemoteDirWin -split ':')[0].Trim()
if ($RemoteDriveLetter.Length -eq 1) {
    Write-VerboseHost "Checking remote disk space on drive ${RemoteDriveLetter}: on Device B..." -ForegroundColor Cyan
    $remoteFreeOutput = ssh -4 -n -o BatchMode=yes -o ConnectTimeout=5 $ActiveHost "powershell -NoProfile -Command `"[int64]((Get-PSDrive $RemoteDriveLetter).Free / 1MB)`"" 2>$null
    if ($remoteFreeOutput) {
        $remoteFreeMb = 0
        $parsed = [int64]::TryParse($remoteFreeOutput.Trim(), [ref]$remoteFreeMb)
        if ($parsed -and $remoteFreeMb -gt 0) {
            $remoteFreeGb = [math]::Round($remoteFreeMb / 1024, 2)
            if ($remoteFreeMb -lt 1536) {
                Show-BuildFailure -Step "Step [2/6] Remote Disk Space Check" -Message "Drive ${RemoteDriveLetter}: on Device B ($ActiveHost) has only ${remoteFreeGb} GB free space. SCons compilation requires at least 1.5 GB free space." -Code 1
            }
            elseif ($remoteFreeMb -lt 3072) {
                Write-Status "Warning: Drive ${RemoteDriveLetter}: on Device B ($ActiveHost) has only ${remoteFreeGb} GB free space. Consider cleaning up old build artifacts." -ForegroundColor Yellow
            }
            else {
                Write-VerboseHost "Remote drive ${RemoteDriveLetter}: has ${remoteFreeGb} GB free space." -ForegroundColor Green
            }
        }
    }
}

# Clean orphaned SCons / cl.exe / link.exe processes on Device B BEFORE syncing sources.
# If an earlier build timed out or was interrupted, cl.exe or scons.exe may
# still be running and holding read locks on headers (e.g. ds_profiler.h),
# which causes tar in step [3/6] to fail with "Can't unlink ... Permission denied".
Write-VerboseHost "Cleaning stale build processes on Device B before sync..." -ForegroundColor Cyan
$preSyncOut = & ssh -4 -n -o BatchMode=yes -o ConnectTimeout=5 $ActiveHost powershell -NoProfile -ExecutionPolicy Bypass -File $RemoteVerifyWin -RemoteDir $RemoteDirWin -CleanOrphans 2>&1
foreach ($cLine in @($preSyncOut)) {
    $cText = $cLine.ToString()
    if ($cText.StartsWith("KILLED_ORPHAN:")) {
        Write-Status "    Terminated orphaned build process before sync: $($cText.Substring(14))" -ForegroundColor Yellow
    }
}

# 3. Stream source files via native tar over SSH (using cmd.exe for raw binary piping)
Write-Status "[3/6] Syncing source files to Device B..." -ForegroundColor Cyan
$tarExcludesList = @(
    "--exclude=.git",
    "--exclude=.vscode",
    "--exclude=.codegraph",
    "--exclude=.opencode",
    "--exclude=.agents",
    "--exclude=.crewmate",
    "--exclude=.godot",
    "--exclude=godot-cpp",
    "--exclude=.env*",
    "--exclude=.sconsign*",
    "--exclude=*.obj",
    "--exclude=*.pdb",
    "--exclude=*.exp",
    "--exclude=project/addons/directstorage_accelerator/bin/*.lib",
    "--exclude=*.ilk",
    "--exclude=*.idb",
    "--exclude=project/addons/directstorage_accelerator/bin/$AddonBinaryStem*",
    "--exclude=project/addons/directstorage_accelerator/bin/~*",
    "--exclude=.keys",
    "--exclude=*.key",
    "--exclude=*.key.txt",
    # NOTE: sync_manifest.tmp is deliberately NOT excluded. It is written at
    # repo root just before this tar runs and travels inside the archive, so
    # step [3b/6] verifies the extracted copy instead of paying a second SSH
    # connection (scp) to upload 15 KB. It is deleted locally right after the
    # sync, and nothing on either side compiles or imports it.
    # NOTE: do NOT exclude anything matching gdextest here. Windows bsdtar
    # matches --exclude patterns against every path component, so even an
    # anchored-looking "--exclude=./gdextest" strips extern/gdextest/ from the
    # Device B sync and breaks `scons tests=true` (spike defect #1). The
    # repo-root review clone this was meant for does not exist; if one is
    # ever created, syncing it to B is harmless bulk, never a break.
    "--exclude=./wavexecute_tasks",
    # --- Local build output: Device B produces its own copy. Shipping these
    # was 168 of the old 178 MB payload (measured), for zero benefit.
    # SCons names object files *.os, so the *.obj pattern above never matched
    # them; *.os alone was ~35 MB per sync.
    "--exclude=*.os",
    # .gitignore flags these as generated/untracked; tar does not read it.
    # *.glb is the 47 MB interactive-benchmark model (only
    # test_scenes/test_3d_steampunk_benchmark.gd references it, no suite does).
    "--exclude=*.glb",
    "--exclude=*.pyc",
    "--exclude=__pycache__",
    # WARNING: bsdtar here matches slash patterns loosely -- BOTH
    # "--exclude=./bin" and "--exclude=./bin/*" stripped
    # thirdparty/directstorage/bin/ and project/addons/.../bin/, silently
    # removing dstorage.dll and build_manifest.json from the sync (verified).
    # Root bin/ therefore needs a filename-anchored pattern instead.
    "--exclude=./build/*",
    "--exclude=./bin/$TestLibraryName*",
    "--exclude=./.cache/*",
    "--exclude=./.projectmem/*",
    "--exclude=./logs/*",
    "--exclude=./compile_commands.json",
    "--exclude=./test-results.xml",
    # --- Local test/export output, regenerated on Device A: both trees are gitignored
    # and Device B never reads them (it only compiles), but tar does not read
    # .gitignore. Measured 2026-10-28: leaving them in shipped 1.35 GB and cost 130.6 s
    # in step [3/6] -- one export-contract gate run (1152 MB, 1348 files) plus the local
    # export output (200 MB, 8 files). With both excluded the same archive is 5.4 MB
    # and the transfer takes 0.8 s. out/ also holds per-case project copies that
    # duplicate the addon's GDScript UIDs, which has no business travelling to B.
    # Root-anchored with ./ like ./build/* above; a bare "out" pattern would strip
    # every directory component named out.
    "--exclude=./project/exports/*",
    "--exclude=./project/tests/gates/export_contract/out/*"
)
if ($KeyFileRelWin) {
    $tarExcludesList += ("--exclude=" + $KeyFileRelWin.Replace('\', '/'))
    Write-Status "[Sync] Withholding repo-resident key file '$KeyFileRelWin' from Device B transport." -ForegroundColor DarkGray
}
$tarExcludes = $tarExcludesList -join " "

# [3b/6 prep] Build the sync-verification manifest BEFORE the tar runs so the
# hashes ride inside the same archive. This replaces a separate `scp` upload of
# ~15 KB, and that connection cost a full SSH handshake (~1 s) -- which was
# most of what remained in this step. Hashing first does not weaken the check:
# these are the same local bytes the tar is about to package, and a file
# mutated between the two is reported as a HASH mismatch on Device B exactly
# as it was with the old tar-then-hash order.
if (-not $SkipVerify) {
    $manifestTimer = [System.Diagnostics.Stopwatch]::StartNew()
    $SyncVerifyRoots = @("src", "site_scons", "tests", "thirdparty/gdeflate", "thirdparty/libdeflate", "thirdparty/monocypher", "extern/gdextest/src", "extern/gdextest/tools")
    $SyncVerifyFiles = @("SConstruct", ".gdextest.toml", "extern/gdextest/SConscript")
    # NOTE: "project" was verified here once (it caught a truncated GDScript/asset
    # sync) but it is ~400 of the ~620 entries and costs one file open each on
    # Device B, which is the expensive part of this step. The C++ build inputs are
    # what SCons can silently reuse stale; re-add "project" to $SyncVerifyRoots if
    # that extra coverage is ever worth the round-trip.
    # Anything the tarball deliberately withholds must stay out of the manifest,
    # or verification would report it MISSING on Device B. Keep this in sync with
    # $tarExcludesList. Binaries under the addon bin/ are verified separately in
    # step [5b/6] (and Device B rewrites build_manifest.json during the build).
    $SyncVerifySkip = '^(build|bin|\.cache|\.projectmem|logs)/|^project/addons/directstorage_accelerator/bin/|^project/\.godot/|\.os$|\.glb$|\.pyc$|__pycache__|^compile_commands\.json$|^test-results\.xml$'
    $CwdPath = (Resolve-Path ".").Path
    $ManifestEntries = New-Object System.Collections.Generic.List[string]
    # One SHA256 instance for every file: Get-FileHash costs ~1.3 ms per call in
    # Windows PowerShell 5.1 (cmdlet + provider + FileInfo rebuild), hashing the
    # raw stream ~0.08 ms. Measured on this set: 0.79 s -> 0.05 s.
    $ManifestSha256 = [System.Security.Cryptography.SHA256]::Create()
    try {
        foreach ($syncRoot in $SyncVerifyRoots) {
            if (Test-Path -LiteralPath $syncRoot) {
                foreach ($manifestFile in (Get-ChildItem -LiteralPath $syncRoot -Recurse -File)) {
                    $relPath = ($manifestFile.FullName.Substring($CwdPath.Length).TrimStart("\", "/")).Replace("\", "/")
                    if ($relPath -match $SyncVerifySkip) { continue }
                    $fileStream = [System.IO.File]::Open($manifestFile.FullName, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::Read)
                    try {
                        $fileHash = [System.BitConverter]::ToString($ManifestSha256.ComputeHash($fileStream)).Replace("-", "")
                    } finally {
                        $fileStream.Dispose()
                    }
                    $ManifestEntries.Add($relPath + "|" + $fileHash)
                }
            }
        }
        foreach ($singleFile in $SyncVerifyFiles) {
            if (Test-Path -LiteralPath $singleFile) {
                $singleFullPath = (Resolve-Path -LiteralPath $singleFile).Path
                $fileStream = [System.IO.File]::Open($singleFullPath, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::Read)
                try {
                    $fileHash = [System.BitConverter]::ToString($ManifestSha256.ComputeHash($fileStream)).Replace("-", "")
                } finally {
                    $fileStream.Dispose()
                }
                $ManifestEntries.Add($singleFile.Replace("\", "/") + "|" + $fileHash)
            }
        }
    } finally {
        $ManifestSha256.Dispose()
    }
    if (-not (Test-Path -LiteralPath "thirdparty/monocypher")) {
        Show-BuildFailure -Step "SyncVerify" -Message "Required vendored dependency thirdparty/monocypher is missing on Device A." -Code 1
    }
    if ($ManifestEntries.Count -eq 0) {
        Show-BuildFailure -Step "Step [3/6] Sync Verification" -Message "Sync manifest is empty; nothing was hashed on Device A. Refusing vacuous pass." -Code 1
    }
    $ManifestEntries | Set-Content -LiteralPath "sync_manifest.tmp" -Encoding Ascii
    $manifestTimer.Stop()
}

# gzip is kept on purpose. zstd would save ~0.2 s of CPU, but this bsdtar build
# writes a CORRUPT archive when compressing to stdout: `tar --zstd -cf -`
# reproduces "Truncated tar archive detected while reading data" on extraction
# (verified with a two-file tree), while `--zstd -cf <file>` works fine -- and
# the SSH stream cannot use a file. The payload the excludes leave behind is now
# reported in MB by the [3/6] line below, so a regression shows up as a number
# instead of a hardcoded guess (this comment used to claim ~10 MB, and the real
# payload had grown to 1.35 GB once generated trees escaped the excludes).
#
# Size reporting: bsdtar has no --totals, and the archive goes straight to stdout, so
# the only exact counter available is OpenSSH's own verbose summary ("Transferred:
# sent N, received M bytes"). -v writes it to a temp log that is parsed and deleted
# here: no second payload pass, no temp archive, no extra SSH connection.
$syncSshLog = Join-Path ([System.IO.Path]::GetTempPath()) ("dsgd_sync_ssh_{0}.log" -f $PID)
Remove-Item -LiteralPath $syncSshLog -Force -ErrorAction SilentlyContinue
$tarCmd = "tar -czf - $tarExcludes . | ssh -v -o BatchMode=yes -o ConnectTimeout=5 $ActiveHost ""tar -xzf - -C $RemoteDirTar"" 2> ""$syncSshLog"""
$syncTimer = [System.Diagnostics.Stopwatch]::StartNew()
$syncSuccess = $false
for ($syncAttempt = 1; $syncAttempt -le 2; $syncAttempt++) {
    cmd.exe /c $tarCmd
    if ($LASTEXITCODE -eq 0) {
        $syncSuccess = $true
        break
    }
    if ($syncAttempt -lt 2) {
        Write-VerboseHost "Source sync failed on attempt $syncAttempt, retrying in 2 seconds..." -ForegroundColor Yellow
        Start-Sleep -Seconds 2
    }
}
$syncTimer.Stop()
# Parse the size before anything can exit on failure. The log is kept until after
# the success check: with stderr now redirected, ssh/tar diagnostics would otherwise
# vanish, so a failed sync quotes the tail instead of just "it failed".
$syncSentMb = $null
$syncSshTail = @()
if (Test-Path -LiteralPath $syncSshLog) {
    $syncSshLogLines = @(Get-Content -LiteralPath $syncSshLog -ErrorAction SilentlyContinue)
    $transferredLine = $syncSshLogLines | Select-String -Pattern 'Transferred: sent (\d+), received (\d+) bytes' | Select-Object -Last 1
    if ($transferredLine) {
        $syncSentMb = [math]::Round(([double]$transferredLine.Matches[0].Groups[1].Value) / 1MB, 2)
    }
    $syncSshTail = @($syncSshLogLines | Where-Object { $_ -match '\S' -and $_ -notmatch '^debug1:' } | Select-Object -Last 6)
    if ($syncSshTail.Count -eq 0) {
        $syncSshTail = @($syncSshLogLines | Where-Object { $_ -match '\S' } | Select-Object -Last 6)
    }
}
# The manifest existed only to ride this stream (see [3b/6 prep] above). Delete
# it before any exit path so a failed or interrupted build leaves no stray file
# in the repo root.
Remove-Item "sync_manifest.tmp" -Force -ErrorAction SilentlyContinue

if (-not $syncSuccess) {
    $syncFailureDetail = if ($syncSshTail.Count -gt 0) { "`nssh/tar diagnostics (last $(@($syncSshTail).Count) line(s)):`n" + ($syncSshTail -join "`n") } else { "" }
    Remove-Item -LiteralPath $syncSshLog -Force -ErrorAction SilentlyContinue
    Show-BuildFailure -Step "Step [3/6] Source Sync" -Message ("Failed to sync source files to Device B ($ActiveHost).$syncFailureDetail") -Code 1
}
Remove-Item -LiteralPath $syncSshLog -Force -ErrorAction SilentlyContinue
$SyncSizeText = if ($null -eq $syncSentMb) {
    "size not reported (ssh -v summary missing from the temp log)"
}
elseif ($syncSentMb -lt 1) {
    "{0:N0} KB sent to Device B" -f ($syncSentMb * 1024)
}
else {
    "{0:N2} MB sent to Device B" -f $syncSentMb
}
Write-Status ("    [3/6 Sync] archive+transfer: {0:F1}s (gzip), {1}" -f $syncTimer.Elapsed.TotalSeconds, $SyncSizeText) -ForegroundColor DarkCyan

# [3b/6] Verify the sync end-to-end. The manifest hashed on Device A before the
# tar ran (see [3b/6 prep] above) travelled inside the archive; here it is
# re-hashed on Device B, and any MISSING/HASH entry fails the build. The tar
# stream exit code alone cannot catch a short sync, and SCons plus its cache
# will happily compile stale sources into a "successful" build.
if (-not $SkipVerify) {
    Write-VerboseHost "[3b/6] Verifying source sync integrity on Device B..." -ForegroundColor Cyan
    $verifyTimer = [System.Diagnostics.Stopwatch]::StartNew()
    # One SSH round-trip for three jobs: touch test sources first (SCons has
    # silently skipped recompiling changed/new tests/*.cpp, leaving a stale DLL
    # whose suite runs 0 tests), re-hash the manifest the tar stream just
    # deposited, then prune files that manifest no longer lists (a rename or
    # deletion otherwise leaves a zombie that keeps compiling - observed with a
    # renamed suite). -NoPrune keeps verification and drops only the deletion.
    # Quoteless invocation: no nested quoting.
    $verifyArgs = @("-n", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", $ActiveHost,
        "powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $RemoteVerifyWin,
        "-RemoteDir", $RemoteDirWin, "-ManifestName", "sync_manifest.tmp", "-TouchTests")
    if (-not $NoPrune) {
        $verifyArgs += "-PruneStale"
    }
    $VerifyOut = & ssh @verifyArgs 2>&1
    if ($VerifyOut -notcontains "SYNC_MANIFEST_OK") {
        $detailLines = @($VerifyOut | ForEach-Object { $_.ToString() } | Where-Object { $_.Trim() -ne "" } | Select-Object -First 20) -join "`n"
        Show-BuildFailure -Step "Step [3/6] Sync Verification" -Message "Device B verification failed ($ActiveHost) with no clean OK. Raw remote output:`n$detailLines" -Code 1
    }
    if ($NoPrune) {
        Write-Status "    [3/6 Prune] skipped (-NoPrune): verification kept, stale files left on Device B." -ForegroundColor DarkYellow
    } else {
    # Stale-file prune result. The remote helper aborts without deleting
    # anything when the manifest looks unusable or the delete set is implausibly
    # large; surface that as a build failure rather than continuing on a tree it
    # refused to trust.
    $pruneAbort = @($VerifyOut | ForEach-Object { $_.ToString() } | Where-Object { $_.StartsWith("PRUNE_ABORT=") })
    if ($pruneAbort.Count -gt 0) {
        Show-BuildFailure -Step "Step [3/6] Stale File Prune" -Message ("Device B refused the stale-file prune: " + ($pruneAbort -join "; ") + ". Nothing was deleted; fix the sync scope or manifest and rerun.") -Code 1
    }
    $prunedCount = -1
    $prunedPaths = @()
    foreach ($pruneLine in @($VerifyOut)) {
        $pruneText = $pruneLine.ToString()
        if ($pruneText.StartsWith("PRUNED=")) {
            [int]::TryParse($pruneText.Substring(7), [ref]$prunedCount) | Out-Null
        } elseif ($pruneText.StartsWith("PRUNED_PATH:")) {
            $prunedPaths += $pruneText.Substring(12)
        } elseif ($pruneText.StartsWith("PRUNE_ERROR:")) {
            Show-BuildFailure -Step "Step [3/6] Stale File Prune" -Message ("Device B could not delete a stale file: " + $pruneText.Substring(12) + ". A locked file means an orphaned process; rerun once it exits.") -Code 1
        }
    }
    if ($prunedCount -lt 0) {
        Show-BuildFailure -Step "Step [3/6] Stale File Prune" -Message "Device B did not report PRUNED=<n>, so the prune step did not run. Check that verify_remote.ps1 supports -PruneStale on $ActiveHost." -Code 1
    }
    if ($prunedCount -gt 0) {
        Write-Status ("    [3/6 Prune] removed {0} stale synced file(s) on Device B:" -f $prunedCount) -ForegroundColor DarkCyan
        foreach ($prunedPath in ($prunedPaths | Select-Object -First 20)) {
            Write-Status ("        - " + $prunedPath) -ForegroundColor DarkGray
        }
        if ($prunedPaths.Count -gt 20) {
            Write-Status ("        ... and {0} more" -f ($prunedPaths.Count - 20)) -ForegroundColor DarkGray
        }
    }
    }
    $TouchCount = 0
    foreach ($touchLine in @($VerifyOut)) {
        $touchText = $touchLine.ToString()
        if ($touchText.StartsWith("TOUCHED_TESTS=")) {
            [int]::TryParse($touchText.Substring(14), [ref]$TouchCount) | Out-Null
        }
    }
    if ($TouchCount -eq 0) {
        $touchDetail = @($VerifyOut | ForEach-Object { $_.ToString() } | Where-Object { $_.Trim() -ne "" } | Select-Object -First 10) -join "`n"
        Show-BuildFailure -Step "Step [3/6] Test Source Refresh" -Message "Device B test-source touch reported zero files ($ActiveHost). Raw remote output:`n$touchDetail" -Code 1
    }
    $verifyTimer.Stop()
    # Device B reports its own split (verify_remote.ps1 VERIFY_TIMING). Since the
    # manifest now rides the tar, the two Device A costs are no longer adjacent:
    # $manifestTimer covers the hash pass before the sync, $verifyTimer covers the
    # single ssh round-trip after it (which contains the whole Device B time).
    # Integer milliseconds only: no culture-dependent decimal separator crosses SSH.
    $remoteTotalMs = -1
    $remoteTouchMs = 0
    $remoteHashMs = 0
    foreach ($timingLine in @($VerifyOut)) {
        $timingText = $timingLine.ToString()
        if (-not $timingText.StartsWith("VERIFY_TIMING:")) { continue }
        foreach ($timingPair in $timingText.Substring(14).Split(";")) {
            $timingParts = $timingPair.Split("=")
            if ($timingParts.Count -ne 2) { continue }
            $msValue = 0
            if (-not [int]::TryParse($timingParts[1], [ref]$msValue)) { continue }
            switch ($timingParts[0]) {
                "TOTAL_MS" { $remoteTotalMs = $msValue }
                "TOUCH_MS" { $remoteTouchMs = $msValue }
                "HASH_MS" { $remoteHashMs = $msValue }
            }
        }
    }
    $manifestHashMs = [int][math]::Round($manifestTimer.Elapsed.TotalMilliseconds)
    $sshMs = [int][math]::Round($verifyTimer.Elapsed.TotalMilliseconds)
    $totalMs = $manifestHashMs + $sshMs
    if ($remoteTotalMs -ge 0) {
        $remoteOverheadMs = $remoteTotalMs - $remoteTouchMs - $remoteHashMs
        if ($remoteOverheadMs -lt 0) { $remoteOverheadMs = 0 }
        Write-Status ("    [3b/6 Sync] verify+touch: {0:F1}s = hash {1:F1}s + ssh {2:F1}s (Device B {3:F1}s of that: startup+parse {4:F1}s, touch {5:F1}s, hash {6:F1}s; {7} file(s))" -f ($totalMs / 1000.0), ($manifestHashMs / 1000.0), ($sshMs / 1000.0), ($remoteTotalMs / 1000.0), ($remoteOverheadMs / 1000.0), ($remoteTouchMs / 1000.0), ($remoteHashMs / 1000.0), $ManifestEntries.Count) -ForegroundColor DarkCyan
    } else {
        Write-Status ("    [3b/6 Sync] verify+touch: {0:F1}s = hash {1:F1}s + ssh {2:F1}s ({3} file(s) hashed, {4} test source(s) touched; no Device B timing reported)" -f ($totalMs / 1000.0), ($manifestHashMs / 1000.0), ($sshMs / 1000.0), $ManifestEntries.Count, $TouchCount) -ForegroundColor DarkCyan
    }

    # [3b/6] verified: the keyed header is already on Device B, so scrub Device A now (fast path) (R16-01).
    if ($EffectiveKey -and -not $KeepLocalKeyHeader) {
        New-DspkgKeyHeader -Reset
    }
}

# 4. Prep + SCons build on Device B. Prep (orphan cleanup + marker reset) runs
# FIRST in a single SSH round-trip, and [4/6] Compiling prints only after prep
# finishes, so a slow cleanup is never mistaken for a slow compile.
$TestsFlag = if ($IncludeTests) { " tests=true" } else { "" }
$RemoteMarkerWin = "$RemoteDirWin\gdextest_scons.ok"

# [4a/6] Clean orphaned SCons / cl.exe processes from interrupted runs for this
# project, and reset the success marker in the same remote invocation (saves
# 2 SSH handshakes + 2 powershell cold starts vs. del/type via cmd.exe).
Write-Status "[4/6] Cleaning stale build processes + resetting marker on Device B..." -ForegroundColor Cyan
$prepTimer = [System.Diagnostics.Stopwatch]::StartNew()
$PrepOut = & ssh -n -o BatchMode=yes -o ConnectTimeout=5 $ActiveHost powershell -NoProfile -ExecutionPolicy Bypass -File $RemoteVerifyWin -RemoteDir $RemoteDirWin -CleanOrphans -ResetMarker 2>&1
$prepTimer.Stop()
$prepSecs = [int]$prepTimer.Elapsed.TotalSeconds
$killedCount = 0
$markerOk = $false
foreach ($cLine in @($PrepOut)) {
    $cText = $cLine.ToString()
    if ($cText.StartsWith("KILLED_ORPHAN:")) {
        Write-Status "    Terminated orphaned build process: $($cText.Substring(14))" -ForegroundColor Yellow
    }
    elseif ($cText.StartsWith("CLEANED_ORPHANS_COUNT=")) {
        [int]::TryParse($cText.Substring(22), [ref]$killedCount) | Out-Null
    }
    elseif ($cText -eq "MARKER_RESET_OK") {
        $markerOk = $true
    }
}
if (-not $markerOk) {
    $prepDetail = @($PrepOut | ForEach-Object { $_.ToString() } | Where-Object { $_.Trim() -ne "" } | Select-Object -First 10) -join "`n"
    Show-BuildFailure -Step "Step [4/6] Prep (Clean + Marker Reset)" -Message "Prep on Device B ($ActiveHost) failed after ${prepSecs}s (killed=$killedCount). Raw remote output:`n$prepDetail" -Code 1
}
Write-Status "    [4/6 Prep done in ${prepSecs}s, killed $killedCount orphan(s). Compiling target=$Target...]" -ForegroundColor DarkCyan
if ($MinFreeCommitMB -le 0) {
    Write-Status "[memory][Device B] System commit preflight bypassed (-MinFreeCommitMB 0)." -ForegroundColor DarkGray
}
else {
    $remoteMemoryCmd = "cd /d `"$RemoteDirWin`" && python `"tools\system_commit_preflight.py`" --min-free-mb $MinFreeCommitMB --warn-free-mb $WarnFreeCommitMB"
    $remoteMemoryOut = @(& ssh -n -o BatchMode=yes -o ConnectTimeout=5 $ActiveHost $remoteMemoryCmd 2>&1 | ForEach-Object { $_.ToString() })
    $remoteMemoryJson = @($remoteMemoryOut | ForEach-Object { $_.Trim() } | Where-Object { $_.StartsWith('{') })
    if ($remoteMemoryJson.Count -gt 0) {
        try {
            $remoteMemoryReport = $remoteMemoryJson[-1] | ConvertFrom-Json -ErrorAction Stop
            Write-SystemCommitReport -Report $remoteMemoryReport -Label "[memory][Device B]"
            if (-not $remoteMemoryReport.ok) {
                Show-BuildFailure -Step "Step [4/6] System Memory Preflight (Device B)" -Message $remoteMemoryReport.message -Code 1
            }
        }
        catch {
            Write-Status "[memory][Device B] Warning: system commit preflight output could not be parsed; continuing." -ForegroundColor Yellow
        }
    }
    else {
        Write-Status "[memory][Device B] Warning: system commit preflight did not return JSON (python or helper unavailable on Device B); continuing." -ForegroundColor Yellow
    }
}
# Exit status cannot ride the ssh code: OpenSSH's cmd shell returns 0 even
# when SCons fails, so a marker file written only after a successful scons
# is the reliable signal (reset above, checked below).
# SCons output is captured and monitored. We use temporary output files with
# Start-Process so the script can print a 1-minute heartbeat if compilation
# is still in progress, preventing automated monitors from suspecting a hang.
$sconsOutFile = Join-Path $env:TEMP ("scons_remote_out_" + [System.Guid]::NewGuid().ToString() + ".log")
$sconsErrFile = Join-Path $env:TEMP ("scons_remote_err_" + [System.Guid]::NewGuid().ToString() + ".log")
$keepArg = if ($EffectiveKey) { " KEEP_KEY_HEADER=1" } elseif ($ResetKeyHeader) { " DSPKG_KEY_HEADER_RESET=1" } else { "" }
$devOptVal = if ($Optimize) { $Optimize } else { "speed_trace" }
if ($IsMultiTarget) {
    $testsArgDebug = if ($IncludeTests) { " tests=true" } else { "" }
    $relOptArg = if ($Optimize) { " optimize=$Optimize" } else { "" }
    $dbgOptArg = " optimize=$devOptVal"
    $sconsRelCmd = "call scons platform=windows arch=$Arch target=template_release dev_build=no$relOptArg$keepArg"
    $sconsDbgCmd = "call scons platform=windows arch=$Arch target=template_debug dev_build=yes$dbgOptArg$testsArgDebug$keepArg"
    $remoteCmd = "cd /d `"$RemoteDirWin`" && $sconsRelCmd && $sconsDbgCmd && echo ok> `"$RemoteMarkerWin`""
}
else {
    $devBuildVal = if ($Target -eq "template_release") { "no" } else { "yes" }
    $optVal = if ($devBuildVal -eq "yes") { $devOptVal } else { $Optimize }
    $optArg = if ($optVal) { " optimize=$optVal" } else { "" }
    $remoteCmd = "cd /d `"$RemoteDirWin`" && call scons platform=windows arch=$Arch target=$Target dev_build=$devBuildVal$optArg$TestsFlag$keepArg && echo ok> `"$RemoteMarkerWin`""
}

$sconsArgs = @(
    "-n",
    "-o", "BatchMode=yes",
    "-o", "ConnectTimeout=10",
    "-o", "ServerAliveInterval=5",
    "-o", "ServerAliveCountMax=3",
    $ActiveHost,
    $remoteCmd
)
$sconsProc = Start-Process -FilePath "ssh" -ArgumentList $sconsArgs -NoNewWindow -PassThru -RedirectStandardOutput $sconsOutFile -RedirectStandardError $sconsErrFile

$stopwatch = [System.Diagnostics.Stopwatch]::StartNew()
$lastHeartbeatMin = 0
while (-not $sconsProc.WaitForExit(10000)) {
    $elapsedMin = [int][Math]::Floor($stopwatch.Elapsed.TotalMinutes)
    if ($elapsedMin -gt $lastHeartbeatMin) {
        $lastHeartbeatMin = $elapsedMin
        Write-Status "    [4/6 Still compiling on Device B... ($lastHeartbeatMin min elapsed)]" -ForegroundColor DarkCyan
    }
}
$stopwatch.Stop()

$sconsLines = @()
if (Test-Path -LiteralPath $sconsOutFile) {
    $sconsLines += @(Get-Content -LiteralPath $sconsOutFile)
    Remove-Item -LiteralPath $sconsOutFile -Force -ErrorAction SilentlyContinue
}
if (Test-Path -LiteralPath $sconsErrFile) {
    $sconsLines += @(Get-Content -LiteralPath $sconsErrFile)
    Remove-Item -LiteralPath $sconsErrFile -Force -ErrorAction SilentlyContinue
}
if ($Verbose -and $sconsLines) {
    $sconsLines | ForEach-Object { Write-Status $_ }
}

# Distinguish network/SSH drop (exit code 255 or host unreachable) from actual compilation error
$sshDropped = ($sconsProc.ExitCode -eq 255)
if (-not $sshDropped) {
    & ssh -n -o BatchMode=yes -o ConnectTimeout=3 $ActiveHost "exit 0" 2>$null
    if ($LASTEXITCODE -ne 0) {
        $sshDropped = $true
    }
}

if ($sshDropped) {
    if ($sconsLines) {
        Write-Status "--- SCons Output (before connection was lost) ---" -ForegroundColor Yellow
        $sconsLines | Select-Object -Last 15 | ForEach-Object { Write-Status $_ }
    }
    Show-BuildFailure -Step "Step [4/6] SSH Disconnected" -Message "SSH connection to Device B ($ActiveHost) dropped or timed out during compilation (SSH Exit Code: $($sconsProc.ExitCode))." -Code 255
}

& ssh -n -o BatchMode=yes -o ConnectTimeout=5 $ActiveHost "type `"$RemoteMarkerWin`" >nul 2>nul"
$markerMissing = $LASTEXITCODE -ne 0
$sconsFailed = @($sconsLines | Where-Object { $_ -match "terminated because of errors|scons: \*\*\* \[|error C[0-9]+|error LNK[0-9]+" }).Count -gt 0
if ($markerMissing -or $sconsFailed) {
    Write-SconsErrorOutput -Lines $sconsLines
    if (Test-MemoryExhaustionSignatures -Lines $sconsLines) {
        Write-Status "[memory][Device B] Compiler output indicates memory/commit exhaustion on Device B (C1060/LNK1102/out-of-memory). Free memory on Device B or increase its virtual memory/pagefile, then retry." -ForegroundColor Yellow
    }
    $why = if ($sconsFailed) { "SCons reported compilation errors" } else { "missing success marker (SCons did not complete successfully)" }
    Show-BuildFailure -Step "Step [4/6] SCons Compilation" -Message "Compilation failed on Device B ($ActiveHost). Detected via $why." -Code 1
}

# Compiler-warning summary, OPT-IN via -ShowWarnings (shared helper keeps the
# local leg's output identical). ADVISORY ONLY: never changes the exit code.
Write-SconsWarningSummary -Lines $sconsLines -PathPrefixes @($RemoteDirWin, $WorkspaceRoot)

# 5. Pull back compiled binary and debug symbols to Device A
Write-Status "[5/6] Pulling artifacts back to Device A (compressed)..." -ForegroundColor Cyan
if (!(Test-Path $ArtifactLocalDir)) {
    New-Item -ItemType Directory -Force -Path $ArtifactLocalDir | Out-Null
}

# Clean any remote hot-reload temporary DLLs before pulling
& ssh -n -o BatchMode=yes -o ConnectTimeout=5 $ActiveHost "if exist `"$RemoteDirWin\project\addons\directstorage_accelerator\bin\~*`" del /q `"$RemoteDirWin\project\addons\directstorage_accelerator\bin\~*`"" 2>$null

# Pull runtime DLLs and manifest with on-the-fly compression (-C) and bounded retries
if (-not (Invoke-ScpArtifactWithRetry -RemotePath "$ArtifactRemoteDir/$AddonBinaryStem*.dll" -LocalDest "$ArtifactLocalDir/")) {
    $addonLockReport = Get-LockedArtifactReport -Directory $ArtifactLocalDir -Pattern "$AddonBinaryStem*.dll"
    Show-BuildFailure -Step "Step [5/6] Pull Artifacts" -Message "Failed to copy compiled $AddonBinaryStem*.dll from Device B ($ActiveHost).$addonLockReport" -Code 1
}
# The DirectStorage redistributables are vendored in the repo and shipped TO
# Device B by the tar sync, so pulling them back is a content no-op. A running
# Godot maps them for the life of the process (plain LoadLibrary dependencies get
# no hot-reload "~" rename, unlike the GDExtension DLLs), which is why this line
# used to abort every build on a machine with the editor open. -AcceptAlreadyInSync
# suppresses that only when the local bytes already equal Device B's; a stale,
# missing, or unverifiable file still fails here or in [5b/6].
if (-not (Invoke-ScpArtifactWithRetry -RemotePath "$ArtifactRemoteDir/dstorage*.dll" -LocalDest "$ArtifactLocalDir/" -LocalPattern "dstorage*.dll" -AcceptAlreadyInSync)) {
    $runtimeLockReport = Get-LockedArtifactReport -Directory $ArtifactLocalDir -Pattern "dstorage*.dll"
    Show-BuildFailure -Step "Step [5/6] Pull Artifacts" -Message "Failed to copy dstorage*.dll from Device B ($ActiveHost).$runtimeLockReport" -Code 1
}
if ($IncludeTests) {
    if (!(Test-Path "./bin")) {
        New-Item -ItemType Directory -Force -Path "./bin" | Out-Null
    }
    $targetForTestPattern = if ($IsMultiTarget) { "template_debug" } else { $Target }
    $targetTestPattern = "$TestLibraryName*.$targetForTestPattern*.dll"
    # Delete ALL previous test libraries, not just this target's. A
    # target-scoped pattern leaves artifacts from another configuration (e.g. an
    # *editor* build) in bin/ forever, and a consumer that ranks candidates by
    # name (run_d3d12_windowed.ps1 used to prefer editor*) then runs a stale
    # library against the fresh sources - reported as "0 tests ran". Test
    # libraries are pure build artifacts (multi-target builds only produce the
    # template_debug one), so removing every variant is safe.
    Get-ChildItem -Path "./bin" -Filter "$TestLibraryName*.dll" -File -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
    if (-not (Invoke-ScpArtifactWithRetry -RemotePath "$RemoteDirTar/bin/$targetTestPattern" -LocalDest "./bin/")) {
        $testLockReport = Get-LockedArtifactReport -Directory "./bin" -Pattern "$TestLibraryName*.dll"
        Show-BuildFailure -Step "Step [5/6] Pull Test Artifacts" -Message "Failed to copy test .dll ($targetTestPattern) from Device B ($ActiveHost). The remote test build likely failed.$testLockReport" -Code 1
    }
    # Exactly one test library must exist after the pull. More than one means a
    # leftover variant survived a previous build and can be picked up by a
    # runner; fail here so it cannot silently happen.
    $pulledTestDlls = @(Get-ChildItem -Path "./bin" -Filter "$TestLibraryName*.dll" -File -ErrorAction SilentlyContinue)
    if ($pulledTestDlls.Count -ne 1) {
        $foundNames = ($pulledTestDlls | ForEach-Object { $_.Name }) -join ", "
        Show-BuildFailure -Step "Step [5/6] Pull Test Artifacts" -Message ("Expected exactly one test library in ./bin after the pull, found {0}: {1}. These are build artifacts; delete the extras and rerun." -f $pulledTestDlls.Count, $foundNames) -Code 1
    }
}
& scp -C -o BatchMode=yes -o ConnectTimeout=5 "$ActiveHost`:$ArtifactRemoteDir/build_manifest.json" "$ArtifactLocalDir/" 2>$null
# Provenance record: reported, never swallowed. A failed pull leaves the previous
# manifest next to the freshly built DLLs, so build_freshness.ps1 and the
# -RequireManifest audit would describe a build that is not the one on disk.
if ($LASTEXITCODE -ne 0) {
    $manifestLockReport = Get-LockedArtifactReport -Directory $ArtifactLocalDir -Pattern "build_manifest.json"
    Show-BuildFailure -Step "Step [5/6] Pull Artifacts" -Message "Failed to pull build_manifest.json from Device B ($ActiveHost).$manifestLockReport" -Code 1
}

# [5b/6] Verify pulled artifacts equal the Device B files (transfer
# integrity). A truncated scp must never pass as a fresh build.
if (-not $SkipVerify) {
    Write-VerboseHost "[5b/6] Verifying pulled artifact hashes against Device B..." -ForegroundColor Cyan
    $PullChecks = @(
        @{ Pattern = "$AddonBinaryStem*.dll"; LocalDir = $ArtifactLocalDir; Required = $true },
        @{ Pattern = "dstorage*.dll"; LocalDir = $ArtifactLocalDir; Required = $true },
        @{ Pattern = "build_manifest.json"; LocalDir = $ArtifactLocalDir; Required = $true }   # provenance record: always pulled and hash-verified
    )
    if ($IncludeTests) {
        $targetForTestPattern = if ($IsMultiTarget) { "template_debug" } else { $Target }
        $targetTestPattern = "$TestLibraryName*.$targetForTestPattern*.dll"
        $PullChecks += @{ Pattern = $targetTestPattern; LocalDir = "./bin"; Required = $true }
    }
    # Remote hashes come from the verifier script (quoteless invocation, same
    # as step [3b/6]) so no nested quoting is needed here either. The map is
    # cached per run: the [5/6] pull may already have fetched it to decide
    # whether a locked artifact was in sync.
    $RemoteArtifacts = Get-RemoteArtifactHashMap
    foreach ($pullCheck in $PullChecks) {
        $matchedNames = @($RemoteArtifacts.Keys | Where-Object { $_ -like $pullCheck.Pattern })
        if ($matchedNames.Count -eq 0 -and $pullCheck.Required) {
            $rawRemote = @($script:RemoteArtifactRawOutput | Where-Object { $_.Trim() -ne "" } | Select-Object -First 10) -join "`n"
            Show-BuildFailure -Step "Step [5/6] Artifact Verification" -Message "No artifacts matched on Device B for pattern $($pullCheck.Pattern). Raw remote output:`n$rawRemote" -Code 1
        }
        foreach ($matchedName in $matchedNames) {
            $LocalFile = Join-Path $pullCheck.LocalDir $matchedName
            if (-not (Test-Path -LiteralPath $LocalFile)) {
                Show-BuildFailure -Step "Step [5/6] Artifact Verification" -Message "Pulled artifact missing locally: $matchedName." -Code 1
            }
            $LocalHash = (Get-FileHash -LiteralPath $LocalFile -Algorithm SHA256).Hash
            if ($LocalHash -ne $RemoteArtifacts[$matchedName]) {
                Show-BuildFailure -Step "Step [5/6] Artifact Verification" -Message "Hash mismatch on $matchedName : transfer corrupted." -Code 1
            }
        }
    }
    Write-VerboseHost "Pulled artifacts verified." -ForegroundColor Green
}

# Pull large PDB debug symbols only when explicitly requested
if ($IncludePdb) {
    Write-VerboseHost "Pulling debug symbols (.pdb) with compression..." -ForegroundColor Cyan
    & scp -C -o BatchMode=yes -o ConnectTimeout=5 "$ActiveHost`:$ArtifactRemoteDir/*.pdb" "$ArtifactLocalDir/" 2>$null
    if ($LASTEXITCODE -ne 0) {
        Write-VerboseHost "Warning: Failed to download .pdb debug symbols." -ForegroundColor Yellow
    }
}
else {
    Write-VerboseHost "Skipping .pdb download (use -IncludePdb if attaching a C++ debugger)." -ForegroundColor DarkGray
}

Write-VerboseHost "Artifacts updated on Device A." -ForegroundColor Green
}
finally {
    # Device A: abort-safe reset, covering every termination path that precedes the
    # post-[3b/6] reset (SSH drop, SCons failure, missing marker) (R14-02).
    # -KeepLocalKeyHeader deliberately retains the header at rest.
    $env:DSPKG_KEY_HEADER_ACTIVE = "0"
    if ($EffectiveKey -and -not $KeepLocalKeyHeader) {
        New-DspkgKeyHeader -Reset
    }
    if ($ActiveHost -and -not $KeepRemoteKeyHeader) {
        $headerWin = "$RemoteDirWin\src\gen\dspkg_encryption_key.h"
        $remotePurgeTargets = "`"$headerWin*`" `"$headerWin.tmp*`""
        if ($KeyFileRelWin) { $remotePurgeTargets += " `"$RemoteDirWin\$KeyFileRelWin`"" }
        & ssh -n -o BatchMode=yes -o ConnectTimeout=5 $ActiveHost "del /f /q $remotePurgeTargets 2>nul" 2>&1 | Out-Null
    }
}
} # End Remote Mode (REMOTE_BUILD=1)

# 5b. GDScript Syntax Verification & Scene Load Verification
if (-not $SkipVerify) {
    $debugDllName = if ($Arch -eq 'arm64') { 'dsgd_arm64.debug.dll' } else { 'dsgd_64.debug.dll' }
    $debugDllPath = Join-Path $WorkspaceRoot ("project\addons\directstorage_accelerator\bin\" + $debugDllName)
    $hasDebugDll = Test-Path -LiteralPath $debugDllPath
    $builtDebug = $Target -in @("template_debug", "editor", "template_debug_and_release", "all")

    if (-not $hasDebugDll -and -not $builtDebug) {
        Write-Status "[verify] Skipping GDScript and scene verification (no $debugDllName present for -Target $Target)." -ForegroundColor Yellow
    } else {
        Write-Status "[verify] Validating addon GDScript syntax..." -ForegroundColor Cyan
        $checkScriptPy = Join-Path $PSScriptRoot "..\tools\check_scripts.py"
        if (-not (Test-Path -LiteralPath $checkScriptPy)) {
            Show-BuildFailure -Step "GDScript Verification" -Message "tools/check_scripts.py is missing; cannot validate addon GDScript syntax." -Code 1
        }
        & python $checkScriptPy
        $checkExit = $LASTEXITCODE
        if ($checkExit -ne 0) {
            $reason = if ($checkExit -eq 2) { "the GDExtension editor library has not been built" } else { "one or more addon GDScript files failed syntax validation" }
            Show-BuildFailure -Step "GDScript Verification" -Message "GDScript verification failed (exit $checkExit): $reason. Aborting before sync." -Code 1
        }

        # 5b-2. Authored Scene Load Verification
        Write-Status "[verify] Validating authored project scenes..." -ForegroundColor Cyan
        $checkScenesPy = Join-Path $PSScriptRoot "..\tools\check_scenes.py"
        if (Test-Path -LiteralPath $checkScenesPy) {
            & python $checkScenesPy
            if ($LASTEXITCODE -ne 0) {
                Show-BuildFailure -Step "Scene Verification" -Message "One or more authored scenes failed headless load validation. Aborting before sync." -Code 1
            }
        }
    }

    # 5c. Template Release Startup Smoke Test (opt-in via ENABLE_RELEASE_SMOKE_TEST)
    $enableReleaseSmoke = if ($env:ENABLE_RELEASE_SMOKE_TEST) { $env:ENABLE_RELEASE_SMOKE_TEST.Trim().ToLower() } else { "0" }
    $builtRelease = $Target -in @("template_release", "template_debug_and_release", "all")
    if ($builtRelease -and ($enableReleaseSmoke -in @("1", "true", "yes", "on"))) {
        Write-Status "[verify] Running template_release startup smoke test..." -ForegroundColor Cyan
        $smokeScript = Join-Path $PSScriptRoot "check_release_smoke.ps1"
        if (Test-Path -LiteralPath $smokeScript) {
            & powershell -ExecutionPolicy Bypass -File $smokeScript
            if ($LASTEXITCODE -ne 0) {
                Show-BuildFailure -Step "Release Smoke Verification" -Message "template_release startup smoke test failed. Aborting before sync." -Code 1
            }
        }
    }
}

# CET compatibility gate. The x64 linker flag must reach the PE header of every
# DLL this build produces. This runs after the build even under -SkipVerify;
# arm64 is exempt because CET shadow stacks are an x64-only linker feature.
if ($Arch -eq 'x86_64') {
    $CetGate = Join-Path $PSScriptRoot "check_build_flags.ps1"
    $CetTargets = @()
    if ($Target -in @("template_debug", "editor", "template_debug_and_release", "all")) {
        $CetTargets += "dsgd_64.debug.dll"
    }
    if ($Target -in @("template_release", "template_debug_and_release", "all")) {
        $CetTargets += "dsgd_64.dll"
    }
    foreach ($cetDllName in $CetTargets) {
        $cetDllPath = Join-Path $WorkspaceRoot ("project\addons\directstorage_accelerator\bin\" + $cetDllName)
        if (-not (Test-Path -LiteralPath $cetDllPath -PathType Leaf)) {
            Show-BuildFailure -Step "CET Compat" -Message ("Expected built DLL is missing: " + $cetDllName) -Code 1
        }
        $cetOutput = @(& $CetGate -Root $WorkspaceRoot -DllPath $cetDllPath 2>&1)
        $cetExit = $LASTEXITCODE
        foreach ($cetLine in $cetOutput) {
            $cetText = [string]$cetLine
            if ($cetText.Trim()) { Write-Status ("  " + $cetText) }
        }
        if ($cetExit -ne 0) {
            Show-BuildFailure -Step "CET Compat" -Message ("CET compatible bit check failed for " + $cetDllName + " (exit " + $cetExit + ").") -Code 1
        }
    }
}

# 6. Post-build synchronization (deployment stage).
# The mechanism lives once in tools/sync_artifacts.py: SCons only produces
# artifacts and records build provenance, while this pipeline decides where
# they are deployed. Each target runs only when its SYNC_* path is configured
# (see .env.example) - addon -> SYNC_ADDON_DIR, copyable -> SYNC_ADDON_COPYABLE_DIR,
# test -> SYNC_TEST_DIR. Running `scons` directly never mirrors anything.
$EnableSyncVal = if ($env:ENABLE_POST_BUILD_ADDON_SYNC) { $env:ENABLE_POST_BUILD_ADDON_SYNC } `
    elseif ($env:ENABLE_ADDON_SYNC) { $env:ENABLE_ADDON_SYNC } `
    elseif ($env:DIRECTSTORAGE_ENABLE_EXTERNAL_SYNC) { $env:DIRECTSTORAGE_ENABLE_EXTERNAL_SYNC } `
    else { "1" }

$ShouldSync = ($EnableSyncVal.Trim().ToLower() -notin @("0", "false", "no", "off"))

# A linked worktree (`.git` is a file pointing at the primary's git dir) never
# deploys implicitly. It is a scratch checkout: its HEAD is usually an
# experiment, sometimes a test that is red on purpose, several worktrees can
# build at the same time, and its .env is a copy generated once at creation.
# Any of those publishing to the shared SYNC_* directories is a silent
# last-writer-wins - and the cost is not a wrong DLL, it is a deliberately
# broken build landing in someone else's integration project.
# The .env value therefore stays configuration, not permission: a copied or
# hand-edited .env must not be able to publish. Only the explicit switch can.
$IsLinkedWorktree = Test-Path -LiteralPath (Join-Path $WorkspaceRoot ".git") -PathType Leaf
$SyncEnabledByConfig = $ShouldSync
# In a linked worktree the explicit switch is the only thing that decides: no
# switch, no sync, whatever .env says. In the primary, .env keeps deciding.
if ($IsLinkedWorktree) { $ShouldSync = [bool]$DeployFromWorktree }
if ($SkipPostBuildSync) { $ShouldSync = $false }
$SyncSkippedInWorktree = $IsLinkedWorktree -and -not $ShouldSync
$copiedCount = 0

if ($ShouldSync) {
    $SyncScript = Join-Path $WorkspaceRoot "tools\sync_artifacts.py"
    if (-not (Test-Path -LiteralPath $SyncScript)) {
        Show-BuildFailure -Step "Post-build Sync" -Message "tools/sync_artifacts.py is missing; the deployment step cannot run." -Code 1
    }

    Write-Status "[6/6] Syncing build output to configured targets..." -ForegroundColor Cyan
    $syncArgs = @($SyncScript, "--targets", "all")
    if ($Verbose) { $syncArgs += "--verbose" }
    $syncOutput = & python @syncArgs 2>&1
    $syncExit = $LASTEXITCODE
    $syncOutput | ForEach-Object { Write-Status ([string]$_) }
    foreach ($syncLine in $syncOutput) {
        if ([string]$syncLine -match 'copied=(\d+) src_copied=') { $copiedCount = [int]$Matches[1] }
    }

    if ($syncExit -ne 0) {
        Write-Status "[6/6] WARNING: Post-build sync exited with code $syncExit (see the [sync] lines above). The build itself succeeded; only sync had errors." -ForegroundColor Yellow
    }
}
else {
    if ($SyncSkippedInWorktree) {
        $configuredTargets = @(Get-ConfiguredAddonDir)
        $targetText = if ($configuredTargets.Count -gt 0) { $configuredTargets -join "; " } else { "none configured" }
        $configNote = if ($SyncEnabledByConfig) { " (ENABLE_POST_BUILD_ADDON_SYNC is on in this worktree's .env, which does not grant permission)" } else { "" }
        Write-Status ("[6/6] Post-build sync skipped: linked worktree, never deploys implicitly{0}. Targets left untouched: {1}. A build here is not a deployment: pass -DeployFromWorktree, or run .vscode/sync_addon.ps1, to publish deliberately." -f $configNote, $targetText) -ForegroundColor Yellow
    }
    else {
        Write-VerboseHost "Post-build addon sync is disabled (ENABLE_POST_BUILD_ADDON_SYNC=0)." -ForegroundColor DarkGray
    }
}


# Deployment audit: reports files present in a deployed addon folder
# that its .gdextension does not declare (stale binaries from an older naming
# scheme, hand copies, ...). Read-only - nothing is deleted or moved here.
# The keyless rule is the one fatal condition: every editor, template_debug and
# template_release binary must be stamped dspkg-key-id=none. Only explicit key
# input makes this a source build, where a baked key is expected instead. The
# script never exports a project, so it cannot relate a keyless DLL to an
# archive's key: the boot sentinel and the pack scan own that pairing.
Write-Status "[audit] Scanning deployed addon directories..." -ForegroundColor Cyan
# The addon directory this run produced must carry its provenance record. SCons
# writes build_manifest.json next to the DLLs and copies it to every sync target,
# so a missing one means the build, the artifact pull or the sync dropped it - not
# a legitimate state to ship from. Keyed builds used to imply this requirement;
# now that keyless is the default it has to be explicit. Configured mirror
# directories stay advisory: they can be stale, never synced this run, or absent.
$DefaultManifestPath = Join-Path $DefaultAddonDir "bin\build_manifest.json"
if (-not (Test-Path -LiteralPath $DefaultManifestPath -PathType Leaf)) {
    Show-BuildFailure -Step "Audit" -Message ("build_manifest.json is missing from {0}\bin. It is the only record of the commit and key state behind these DLLs, and every compiling build writes it. Re-run the build; for a remote build, check that step [5/6] pulled it from Device B." -f $DefaultAddonDir) -Code 1
}
$DeployAuditTargets = @($DefaultAddonDir)
# Mirror directories are audited only by a run that can deliver to them. A
# worktree build that skipped sync must not fail on - or report findings about -
# artifacts another checkout deployed: a keyed binary left in the mirror is a
# policy violation, and that verdict belongs to whoever produced it. The primary
# keeps auditing its configured targets whether or not this run synced, which is
# the long-standing behaviour there.
if (-not $IsLinkedWorktree -or $ShouldSync) {
    $DeployAuditTargets += @(Get-ConfiguredAddonDir)
}
$postBuildAudit = Invoke-DeployAudit -AddonDirs $DeployAuditTargets -Json:$Json -RequireManifest:([bool]($EffectiveKey -or $RequireManifest)) -AllowBakedKey:([bool]$EffectiveKey)
if ($postBuildAudit.HasPolicyViolation) {
    Show-BuildFailure -Step "Audit" -Message "A deployed binary is not keyless. Every editor, template_debug and template_release binary must be stamped dspkg-key-id=none: distributed binaries must be keyless, so use a source build (-EncryptionKeyFile/-EncryptionKey) for a baked key." -Code 1
}
if ($postBuildAudit.HasError -and ($EffectiveKey -or $RequireManifest)) {
    Show-BuildFailure -Step "Audit" -Message "Keyed/release build deployment audit failed due to binary/manifest key-id mismatch or error." -Code 1
}

# Persist the build-freshness stamp consumed by build_freshness.ps1. Advisory
# only: a stamping failure must never fail an otherwise successful build, and
# every step above (compile, pull, sync, audit) has already passed.
$freshnessScript = Join-Path $PSScriptRoot "build_freshness.ps1"
if (Test-Path -LiteralPath $freshnessScript) {
    $freshnessArgs = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $freshnessScript, "-Record", "-Target", $Target)
    if ($IncludeTests) { $freshnessArgs += "-IncludeTests" }
    & powershell @freshnessArgs | ForEach-Object { Write-VerboseHost ([string]$_) -ForegroundColor DarkGray }
    if ($LASTEXITCODE -ne 0) {
        Write-Status "Warning: build freshness stamp was not recorded (exit $LASTEXITCODE); the next check reports STALE." -ForegroundColor Yellow
    }
}

$syncMsg = if ($SkipPostBuildSync) { " (post-build sync deferred to full_build)" } `
    elseif ($SyncSkippedInWorktree) { " (sync skipped: worktree build)" } `
    elseif ($ShouldSync -and $copiedCount -gt 0) { " (Synced $copiedCount file(s))" } `
    else { "" }
Show-BuildSuccess -Message "All build steps completed successfully!$syncMsg"


