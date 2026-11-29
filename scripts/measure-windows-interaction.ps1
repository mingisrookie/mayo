# SPDX-License-Identifier: BSD-2-Clause
# Local-only measurements of the user's own model. No file upload or network calls.
# Compatible with Windows PowerShell 5.1 and PowerShell 7.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$ModelPath,
    [string]$MayoPath = (Join-Path $PSScriptRoot 'mayo.exe'),
    [string]$BaselinePath,
    [ValidateSet('Interactive', 'LoadOnly')][string]$Mode = 'Interactive',
    [ValidateRange(1, 10)][int]$Runs = 1,
    [string]$DisplayMode = 'existing Mayo display settings; keep identical in both versions',
    [string]$OutputDirectory
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if ($env:OS -ne 'Windows_NT') { throw 'This measurement helper requires Windows.' }
$model = (Resolve-Path -LiteralPath $ModelPath).Path
if (!(Test-Path -LiteralPath $model -PathType Leaf)) { throw 'ModelPath must identify a file.' }
$modelBefore = Get-Item -LiteralPath $model
if ([string]::IsNullOrWhiteSpace($OutputDirectory)) {
    $OutputDirectory = Join-Path ([Environment]::GetFolderPath('MyDocuments')) `
        ('MayoMeasurements/' + (Get-Date -Format 'yyyyMMdd-HHmmss') + '-' + $PID)
}
if (Test-Path -LiteralPath $OutputDirectory) { throw 'Use a new output directory so previous measurements cannot be overwritten.' }
New-Item $OutputDirectory -ItemType Directory -Force | Out-Null
$output = (Resolve-Path -LiteralPath $OutputDirectory).Path

function Resolve-Mayo([string]$Path) {
    $resolved = (Resolve-Path -LiteralPath $Path).Path
    if (Test-Path -LiteralPath $resolved -PathType Container) { $resolved = Join-Path $resolved 'mayo.exe' }
    if (!(Test-Path -LiteralPath $resolved -PathType Leaf)) { throw "Mayo executable not found: $resolved" }
    return $resolved
}

function Quote-NativeArgument([string]$Value) {
    # Windows CommandLineToArgvW quoting, without a command shell or evaluation.
    return '"' + [regex]::Replace([regex]::Replace($Value, '(\\*)"', '$1$1\"'), '(\\+)$', '$1$1') + '"'
}

function Get-Median([double[]]$Values) {
    if ($Values.Count -eq 0) { return $null }
    $sorted = @($Values | Sort-Object)
    $middle = [int][Math]::Floor($sorted.Count / 2)
    if ($sorted.Count % 2 -eq 1) { return $sorted[$middle] }
    return ($sorted[$middle - 1] + $sorted[$middle]) / 2.0
}

function Get-InteractionSummary([string]$TracePath) {
    if ($Mode -ne 'Interactive') {
        return [pscustomobject]@{ status = 'not-requested'; groups = @(); invalid_lines = 0 }
    }
    if (!(Test-Path -LiteralPath $TracePath)) {
        return [pscustomobject]@{
            status = 'not-supported-or-trace-unavailable'; groups = @(); invalid_lines = 0
            note = 'No interaction timings are substituted. Older releases, including progressive.3, do not support this trace.'
        }
    }
    $events = @()
    $invalid = 0
    foreach ($line in Get-Content -LiteralPath $TracePath) {
        if ([string]::IsNullOrWhiteSpace($line)) { continue }
        try { $events += $line | ConvertFrom-Json }
        catch { ++$invalid }
    }
    $endpoints = @('frame_rendered', 'tree_synchronized', 'tree_paint_processed', 'tree_paint_not_required')
    $navigationActions = @('rotate', 'zoom', 'zoom_window', 'pan', 'cube_rotate')
    $samples = @($events | Where-Object {
        $_.event -in $endpoints -and $_.PSObject.Properties['latency_ms'] -and $_.latency_ms -ge 0 `
            -and (($_.event -eq 'frame_rendered' -and $_.action -in $navigationActions) `
                -or ($_.event -ne 'frame_rendered' -and $_.PSObject.Properties['matched'] -and $_.matched))
    })
    $groups = @()
    foreach ($group in $samples | Group-Object -Property phase, action, event) {
        $first = $group.Group[0]
        $values = @($group.Group | ForEach-Object { [double]$_.latency_ms } | Sort-Object)
        $groups += [pscustomobject]@{
            phase = $first.phase; action = $first.action; endpoint = $first.event
            samples = $values.Count; median_ms = Get-Median $values
            p95_ms = $values[[Math]::Max(0, [int][Math]::Ceiling(0.95 * $values.Count) - 1)]
            max_ms = $values[-1]
            matched_samples = @($group.Group | Where-Object { $_.PSObject.Properties['matched'] -and $_.matched }).Count
        }
    }
    $coverage = @()
    foreach ($required in @(
        @{ phase = 'loading'; action = 'rotate'; endpoint = 'frame_rendered' },
        @{ phase = 'loading'; action = 'zoom'; endpoint = 'frame_rendered' },
        @{ phase = 'ready'; action = 'rotate'; endpoint = 'frame_rendered' },
        @{ phase = 'ready'; action = 'view_click'; endpoint = 'tree_synchronized' },
        @{ phase = 'ready'; action = 'view_click'; endpoint = 'tree_paint_processed' }
    )) {
        $matching = @($samples | Where-Object {
            $_.phase -eq $required.phase -and $_.action -eq $required.action -and $_.event -eq $required.endpoint
        })
        $coverage += [pscustomobject]@{
            phase = $required.phase; action = $required.action; endpoint = $required.endpoint
            status = $(if ($matching.Count -gt 0) { 'measured' } else { 'not-measured' })
            samples = $matching.Count
        }
    }
    return [pscustomobject]@{
        status = $(if ($samples.Count -gt 0) { 'measured' } else { 'trace-present-without-measured-input' })
        groups = $groups; endpoint_coverage = $coverage; invalid_lines = $invalid
        unobserved_frames = @($events | Where-Object event -eq 'frame_not_observed').Count
        unmatched_tree_events = @($events | Where-Object {
            $_.event -eq 'tree_synchronized' -and $_.PSObject.Properties['matched'] -and !$_.matched
        }).Count
        boundary = 'Qt handler dispatch to OCCT redraw, tree logical synchronization, or queued-after-Qt-paint callback; not physical screen presentation.'
    }
}

$executables = @([pscustomobject]@{ label = 'current'; path = Resolve-Mayo $MayoPath })
if (![string]::IsNullOrWhiteSpace($BaselinePath)) {
    $executables = @([pscustomobject]@{ label = 'baseline'; path = Resolve-Mayo $BaselinePath }) + $executables
}
$versions = @()
foreach ($entry in $executables) {
    $infoPath = Join-Path (Split-Path $entry.path) 'BUILD-INFO.json'
    $buildInfo = if (Test-Path -LiteralPath $infoPath) { Get-Content -LiteralPath $infoPath -Raw | ConvertFrom-Json } else { $null }
    $versions += [pscustomobject]@{
        label = $entry.label; executable = $entry.path
        executable_sha256 = (Get-FileHash -LiteralPath $entry.path -Algorithm SHA256).Hash.ToLowerInvariant()
        build_info = $buildInfo
    }
}
$hardware = @{ logical_processors = [Environment]::ProcessorCount; os = [Environment]::OSVersion.VersionString }
try {
    $hardware['cpu'] = @(Get-CimInstance Win32_Processor | Select-Object Name, NumberOfCores, NumberOfLogicalProcessors)
    $hardware['gpu'] = @(Get-CimInstance Win32_VideoController | Select-Object Name, DriverVersion, CurrentHorizontalResolution, CurrentVerticalResolution)
    $hardware['physical_memory_bytes'] = (Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory
}
catch { $hardware['optional_hardware_query'] = $_.Exception.Message }
@{
    schema = 1; started_utc = [DateTime]::UtcNow.ToString('o'); mode = $Mode; rounds = $Runs
    model = @{ path = $model; bytes = $modelBefore.Length; last_write_utc = $modelBefore.LastWriteTimeUtc.ToString('o') }
    display_mode = $DisplayMode; display_mode_verification = 'User-declared; use the same monitor, window size and display mode in both versions.'
    hardware = $hardware; executables = $versions
    cache_policy = 'Fresh independent preview cache for every run; OS filesystem cache is not cleared.'
    interaction_comparison = 'Only compare matching measured endpoints. Missing older-version traces are unavailable, never zero milliseconds.'
} | ConvertTo-Json -Depth 10 | Set-Content (Join-Path $output 'session.json') -Encoding UTF8

Write-Host "Results stay on this computer: $output"
Write-Host "Display mode recorded as: $DisplayMode"
Write-Host 'Keep the same monitor, window size, navigation style and display mode for every run.'
if ($Mode -eq 'Interactive') {
    Write-Host 'While loading: rotate the visible model, scroll to zoom, and use the navigation cube.'
    Write-Host 'After the complete-model notice: rotate again, then click at least 10 different parts and check tree highlighting.'
    Write-Host 'Close Mayo after sampling. The script then writes the summary and opens the next requested run.'
}
else {
    Write-Host 'LoadOnly runs close automatically. Do not interact while measuring loading time.'
}

$results = @()
for ($round = 1; $round -le $Runs; ++$round) {
    $order = @($executables)
    if ($round % 2 -eq 0) { [Array]::Reverse($order) }
    foreach ($entry in $order) {
        $id = "$($entry.label)-$round"
        $runDir = Join-Path $output $id
        New-Item $runDir -ItemType Directory | Out-Null
        $cache = Join-Path $runDir 'preview-cache'
        New-Item $cache -ItemType Directory | Out-Null
        $reportPath = Join-Path $runDir 'loading.json'
        $tracePath = Join-Path $runDir 'interaction.jsonl'
        $arguments = @('--loading-report', $reportPath)
        if ($Mode -eq 'LoadOnly') { $arguments += '--quit-after-load' }
        $arguments += $model
        $start = New-Object System.Diagnostics.ProcessStartInfo
        $start.FileName = $entry.path
        $start.WorkingDirectory = Split-Path $entry.path
        $start.UseShellExecute = $false
        $start.Arguments = ($arguments | ForEach-Object { Quote-NativeArgument $_ }) -join ' '
        $start.RedirectStandardOutput = $true
        $start.RedirectStandardError = $true
        $start.EnvironmentVariables['MAYO_PROGRESSIVE_LOADING'] = '1'
        $start.EnvironmentVariables['MAYO_PREVIEW_CACHE'] = '1'
        $start.EnvironmentVariables['MAYO_PREVIEW_CACHE_DIR'] = $cache
        $start.EnvironmentVariables.Remove('MAYO_PREVIEW_WORKERS')
        $start.EnvironmentVariables.Remove('MAYO_LOADING_REPORT')
        $start.EnvironmentVariables.Remove('MAYO_QUIT_AFTER_LOAD')
        $start.EnvironmentVariables.Remove('MAYO_INTERACTION_TRACE_FILE')
        if ($Mode -eq 'Interactive') { $start.EnvironmentVariables['MAYO_INTERACTION_TRACE_FILE'] = $tracePath }
        $process = New-Object System.Diagnostics.Process
        $process.StartInfo = $start
        $exitCode = $null
        try {
            Write-Host "Starting $id..."
            if (!$process.Start()) { throw "Could not start $($entry.path)." }
            $stdout = $process.StandardOutput.ReadToEndAsync()
            $stderr = $process.StandardError.ReadToEndAsync()
            $announcedReady = $false
            while (!$process.WaitForExit(500)) {
                if ($Mode -eq 'Interactive' -and !$announcedReady -and (Test-Path -LiteralPath $reportPath)) {
                    $load = Get-Content -LiteralPath $reportPath -Raw | ConvertFrom-Json
                    if ($load.status -eq 'complete') {
                        Write-Host ('Complete model ready ({0:N2} ms). Now sample rotation and part-to-tree selection, then close Mayo.' -f $load.ready_ms)
                        $announcedReady = $true
                    }
                }
            }
            $exitCode = $process.ExitCode
            ($stdout.GetAwaiter().GetResult() + "`n" + $stderr.GetAwaiter().GetResult()) |
                Set-Content (Join-Path $runDir 'process.log') -Encoding UTF8
        }
        finally { $process.Dispose() }

        $load = if (Test-Path -LiteralPath $reportPath) { Get-Content -LiteralPath $reportPath -Raw | ConvertFrom-Json } else { $null }
        $interactions = Get-InteractionSummary $tracePath
        $result = [pscustomobject]@{
            version = $entry.label; round = $round; exit_code = $exitCode
            loading = $load; interactions = $interactions
        }
        $results += $result
        $result | ConvertTo-Json -Depth 12 | Set-Content (Join-Path $runDir 'summary.json') -Encoding UTF8
        if ($interactions.groups.Count -gt 0) {
            $interactions.groups | Export-Csv (Join-Path $runDir 'interaction-summary.csv') -NoTypeInformation -Encoding UTF8
            $interactions.groups | Format-Table phase, action, endpoint, samples, median_ms, p95_ms -AutoSize
        }
        elseif ($Mode -eq 'Interactive') {
            Write-Host "Interaction status: $($interactions.status). No missing timing is replaced with zero."
        }
        if ($null -eq $load -or $load.status -ne 'complete' -or $exitCode -ne 0) {
            Write-Warning "Run $id did not complete successfully; retained evidence is excluded from loading medians."
        }
    }
}

$modelAfter = Get-Item -LiteralPath $model
$sourceUnchanged = $modelBefore.Length -eq $modelAfter.Length -and $modelBefore.LastWriteTimeUtc -eq $modelAfter.LastWriteTimeUtc
$medians = @{}
foreach ($entry in $executables) {
    $valid = @($results | Where-Object { $_.version -eq $entry.label -and $_.exit_code -eq 0 -and $null -ne $_.loading -and $_.loading.status -eq 'complete' })
    $metrics = @{ samples = $valid.Count }
    foreach ($field in @('first_frame_ms', 'ready_ms', 'process_cpu_ms', 'process_peak_memory_bytes')) {
        $values = @($valid | Where-Object { $null -ne $_.loading.$field } | ForEach-Object { [double]$_.loading.$field })
        $metrics[$field] = Get-Median $values
    }
    $medians[$entry.label] = $metrics
}
$comparison = @{ status = 'not-comparable'; note = 'Loading percentages require LoadOnly, successful samples from both executables, and an unchanged source.' }
if ($Mode -eq 'LoadOnly' -and $sourceUnchanged -and $medians.ContainsKey('baseline') `
    -and $medians.baseline.samples -gt 0 -and $medians.current.samples -gt 0 `
    -and $medians.baseline.ready_ms -gt 0 -and $medians.current.ready_ms -gt 0) {
    $comparison = @{
        status = 'measured-under-user-declared-matching-display-settings'
        ready_reduction_percent = 100.0 * (1.0 - $medians.current.ready_ms / $medians.baseline.ready_ms)
        note = 'OS filesystem caches are not cleared; order alternates across rounds. This compares the supplied model on this computer only.'
    }
}
@{
    schema = 1; mode = $Mode; results = $results; loading_medians = $medians
    source_size_and_timestamp_unchanged = $sourceUnchanged; loading_comparison = $comparison
    interaction_comparison = 'Raw matching endpoint summaries only; no speedup percentage is inferred from absent or unmatched interaction samples.'
} | ConvertTo-Json -Depth 14 | Set-Content (Join-Path $output 'summary.json') -Encoding UTF8
Write-Host "Finished. Read $output\summary.json and the per-run interaction-summary.csv files."
